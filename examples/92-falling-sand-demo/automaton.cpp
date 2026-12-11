// The falling-sand automaton (docs/plans/falling-sand.md). See automaton.h.
#include "automaton.h"
#include "workers.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

namespace falling_sand {

    namespace {
        // splitmix64: the automaton's one source of chance (D3).
        uint64_t mix(uint64_t x) {
            x += 0x9e3779b97f4a7c15ull;
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
            x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
            return x ^ (x >> 31);
        }
        uint64_t positionKey(core::ivec3 p) {
            return uint64_t(uint32_t(p.x) & 0xfffff) | (uint64_t(uint32_t(p.y) & 0xfffff) << 20) |
                   (uint64_t(uint32_t(p.z) & 0xfffff) << 40);
        }
        int clampSpeed(int v, int limit) { return std::clamp(v, -limit, limit); }

        // The eight horizontal directions, axes first, then corners (a corner's share of a speed is 181/256).
        constexpr int kHorizontal[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {1, -1}, {-1, 1}, {-1, -1}};
        constexpr uint8_t kParity = 0x80, kLife = 0x7f;
        constexpr int kGasMaxSpeed = kVelocityOne;   // steam and fire rise at most a cell a tick (3 m/s)
    }

    Automaton::Automaton(core::ivec3 blocks, std::vector<MaterialProps> materials)
        : blocks_(blocks), size_(blocks * kBlock), materials_(std::move(materials)) {
        working_.resize(size_t(blocks.x) * blocks.y * blocks.z);
        structureChanged_.assign(working_.size(), 0);
        for (auto& block : working_) block = std::make_unique<WorkingBlock>();   // all air, in its own record
        cellsOf_.assign(working_.size(), nullptr);
        wall_.material = mat::Stone;
    }

    bool Automaton::inside(core::ivec3 p) const {
        return p.x >= 0 && p.y >= 0 && p.z >= 0 && p.x < size_.x && p.y < size_.y && p.z < size_.z;
    }

    inline Cell* Automaton::at(core::ivec3 p) {
        if (!inside(p)) return nullptr;
        const uint32_t x = uint32_t(p.x), y = uint32_t(p.y), z = uint32_t(p.z);   // inside: not negative
        const size_t b = size_t(x >> 4) + size_t(blocks_.x) * (size_t(y >> 4) + size_t(blocks_.y) * size_t(z >> 4));
        Cell* cells = cellsOf_[b];
        if (!cells) [[unlikely]] return atRecord(b, p);
        return cells + ((x & 15u) + 16u * ((y & 15u) + 16u * (z & 15u)));
    }

    Cell* Automaton::atRecord(size_t b, core::ivec3 p) {
        if (inTick_) return nullptr;   // not within reach of a running block: tick() made those working
        makeWorking(b);
        const core::ivec3 l = p % kBlock;
        return cellsOf_[b] + (size_t(l.x) + kBlock * (l.y + kBlock * l.z));
    }

    void Automaton::setCells(size_t b, std::unique_ptr<BlockCells> cells) {
        cellsOf_[b] = cells ? cells->data() : nullptr;
        working_[b]->cells = std::move(cells);
    }

    // D17. A cell as the record gives it back: at rest, not yet swept this tick; a life or heat drawn as set() draws
    // them (a block holding one is never put away, but a program's record may hold anything).
    Cell Automaton::normalCell(uint8_t material, core::ivec3 p) const {
        Cell c{};
        c.material = material;
        c.state = uint8_t(((tick_ & 1) ^ 1) << 7);
        const MaterialProps& m = materials_[material];
        if (m.lifeMax > 0) {
            const uint32_t span = uint32_t(m.lifeMax - m.lifeMin) + 1;
            const uint32_t ticks = m.lifeMin + uint32_t(mix(positionKey(p) ^ 0x51f3u) % span);
            c.state |= uint8_t(std::clamp<uint32_t>(ticks / m.lifeTicks, 1, kLife));
        }
        if (m.carriesHeat) c.spare = std::max<uint8_t>(m.heat, 1);
        if (m.kind == Kind::Gas) c.amount = kAmbient;
        return c;
    }

    void Automaton::decode(size_t index, BlockCells& cells) const {
        const WorkingBlock& w = *working_[index];
        projv::utils::TileBlockCells tiles;
        const bool own = w.held || !record_;
        if (own) projv::utils::readTileBlock(w.own, core::ivec3(0), tiles);
        else record_(blockCoord(uint32_t(index)), tiles);
        const core::ivec3 origin = blockCoord(uint32_t(index)) * kBlock;
        for (int i = 0; i < kBlockCells; ++i) {
            const uint16_t t = tiles[size_t(i)];
            const uint8_t material = t == 0 ? mat::Air : own ? uint8_t(t) : materialOfSlot_[size_t(t - 1)];
            cells[size_t(i)] = normalCell(material, origin + core::ivec3(i % kBlock, (i / kBlock) % kBlock, i / (kBlock * kBlock)));
        }
    }

    void Automaton::makeWorking(size_t index) {
        WorkingBlock& w = *working_[index];
        if (w.cells) return;
        auto cells = std::make_unique<BlockCells>();
        decode(index, *cells);
        setCells(index, std::move(cells));
        w.rest = 1;
    }

    void Automaton::setRecord(RecordReader read, const std::array<uint8_t, 256>& materialOfSlot) {
        record_ = std::move(read);
        materialOfSlot_ = materialOfSlot;
    }

    size_t Automaton::workingBlocks() const {
        size_t n = 0;
        for (const auto& w : working_) n += w->cells != nullptr;
        return n;
    }

    size_t Automaton::ownBlocks() const {
        size_t n = 0;
        for (const auto& w : working_) n += !w->cells && w->held && !w->own.texels.empty();
        return n;
    }

    bool Automaton::normalise(size_t index) {
        WorkingBlock& w = *working_[index];
        const core::ivec3 origin = blockCoord(uint32_t(index)) * kBlock;
        bool keep = false, redraw = false;
        for (int i = 0; i < kBlockCells; ++i) {
            Cell& c = (*w.cells)[size_t(i)];
            const MaterialProps& m = materials_[c.material];
            if (m.lifeMax > 0 || m.carriesHeat) {
                keep = true;
                continue;
            }
            Cell n = normalCell(c.material, origin + core::ivec3(i % kBlock, (i / kBlock) % kBlock, i / (kBlock * kBlock)));
            n.state = uint8_t((n.state & kLife) | (c.state & kParity));
            redraw = redraw || rushing(c) != rushing(n);
            c = n;
        }
        if (redraw && w.drawn) {
            w.drawn = false;
            changed_.push_back(uint32_t(index));
        }
        return !keep;
    }

    // D17: working blocks asleep, with no running neighbour, go back to the record: to the program's when it has
    // drawn them (it holds them as they are), else to the automaton's own copy. Own copies of blocks drawn since are
    // dropped.
    void Automaton::putAway() {
        for (size_t i = 0; i < working_.size(); ++i) {
            WorkingBlock& w = *working_[i];
            if (!w.cells) {
                if (w.held && w.drawn && record_) {
                    w.own = projv::utils::TileTable{};
                    w.held = false;
                }
                continue;
            }
            if (w.awake > 0 || w.rest != 1) continue;
            const core::ivec3 b = blockCoord(uint32_t(i));
            bool needed = false;
            for (int z = std::max(0, b.z - 1); z <= std::min(blocks_.z - 1, b.z + 1) && !needed; ++z)
                for (int y = std::max(0, b.y - 1); y <= std::min(blocks_.y - 1, b.y + 1) && !needed; ++y)
                    for (int x = std::max(0, b.x - 1); x <= std::min(blocks_.x - 1, b.x + 1) && !needed; ++x)
                        needed = working_[size_t(x) + size_t(blocks_.x) * (size_t(y) + size_t(blocks_.y) * size_t(z))]->awake > 0;
            if (needed) continue;
            if (w.drawn && record_) {
                w.own = projv::utils::TileTable{};
                w.held = false;
            } else {
                projv::utils::TileBlockCells tiles;
                for (int k = 0; k < kBlockCells; ++k) tiles[size_t(k)] = (*w.cells)[size_t(k)].material;
                projv::utils::TileTableBuilder builder(kBlock);
                builder.add(core::ivec3(0), tiles);
                w.own = builder.finish();
                w.held = true;
            }
            setCells(i, nullptr);
        }
    }

    const Cell& Automaton::cell(core::ivec3 p) const {
        const Cell* c = const_cast<Automaton*>(this)->at(p);
        return c ? *c : wall_;
    }

    void Automaton::peekMaterials(core::ivec3 low, core::ivec3 high, std::vector<uint8_t>& out, uint8_t outside) const {
        const core::ivec3 n = glm::max(high - low, core::ivec3(0));
        out.assign(size_t(n.x) * size_t(n.y) * size_t(n.z), outside);
        if (out.empty()) return;
        const core::ivec3 lo = glm::max(low, core::ivec3(0)), hi = glm::min(high, size_);
        if (glm::any(glm::greaterThanEqual(lo, hi))) return;
        projv::utils::TileBlockCells tiles;
        const core::ivec3 b0 = lo / kBlock, b1 = (hi - 1) / kBlock;
        for (int bz = b0.z; bz <= b1.z; ++bz)
            for (int by = b0.y; by <= b1.y; ++by)
                for (int bx = b0.x; bx <= b1.x; ++bx) {
                    const core::ivec3 origin = core::ivec3(bx, by, bz) * kBlock;
                    const size_t b = blockIndex(origin);
                    const Cell* cells = cellsOf_[b];
                    const WorkingBlock& w = *working_[b];
                    const bool own = w.held || !record_;
                    if (!cells) {
                        if (own) projv::utils::readTileBlock(w.own, core::ivec3(0), tiles);
                        else record_(core::ivec3(bx, by, bz), tiles);
                    }
                    const core::ivec3 a = glm::max(lo, origin), e = glm::min(hi, origin + kBlock);
                    for (int z = a.z; z < e.z; ++z)
                        for (int y = a.y; y < e.y; ++y)
                            for (int x = a.x; x < e.x; ++x) {
                                const size_t k = size_t(x - origin.x) + kBlock * (size_t(y - origin.y) + kBlock * size_t(z - origin.z));
                                uint8_t m;
                                if (cells) m = cells[k].material;
                                else {
                                    const uint16_t t = tiles[k];
                                    m = t == 0 ? mat::Air : own ? uint8_t(t) : materialOfSlot_[size_t(t - 1)];
                                }
                                out[size_t(x - low.x) + size_t(n.x) * (size_t(y - low.y) + size_t(n.y) * size_t(z - low.z))] = m;
                            }
                }
    }

    uint64_t Automaton::random(core::ivec3 p, uint32_t salt) const {
        return mix(positionKey(p) ^ mix(tick_ * 0x2545f4914f6cdd1dull + salt));
    }

    void Automaton::set(core::ivec3 p, uint8_t material, core::ivec3 velocity) {
        Cell* c = at(p);
        if (!c || material >= materials_.size()) return;
        noteStructure(p, c->material, material);
        *c = Cell{};
        c->material = material;
        // Not yet swept in the tick about to run.
        c->state = uint8_t(((tick_ & 1) ^ 1) << 7);
        const MaterialProps& m = materials_[material];
        if (m.kind == Kind::Liquid) c->state |= kLife;   // a new liquid cell is restless (settle)
        if (m.lifeMax > 0) {
            const uint32_t span = uint32_t(m.lifeMax - m.lifeMin) + 1;
            const uint32_t ticks = m.lifeMin + uint32_t(mix(positionKey(p) ^ 0x51f3u) % span);
            c->state |= uint8_t(std::clamp<uint32_t>(ticks / m.lifeTicks, 1, kLife));
        }
        for (int i = 0; i < 3; ++i) c->velocity[i] = int16_t(clampSpeed(velocity[i], kMaxSpeed));
        if (m.carriesHeat) c->spare = std::max<uint8_t>(m.heat, 1);
        if (m.kind == Kind::Gas) c->amount = kAmbient;
        const size_t b = blockIndex(p);
        touched(b, true);
        wake(b);
        WorkingBlock& w = *working_[b];   // outside a tick: listed now
        w.visible = false;
        w.rest = 0;
        if (w.drawn) {
            w.drawn = false;
            changed_.push_back(uint32_t(b));
        }
    }

    void Automaton::touched(size_t block, bool visible) {
        WorkingBlock& w = *working_[block];
        w.active.store(true, std::memory_order_relaxed);
        if (visible) w.visible.store(true, std::memory_order_relaxed);
    }

    void Automaton::wake(size_t block) {
        const core::ivec3 b = blockCoord(uint32_t(block));
        for (int z = std::max(0, b.z - 1); z <= std::min(blocks_.z - 1, b.z + 1); ++z)
            for (int y = std::max(0, b.y - 1); y <= std::min(blocks_.y - 1, b.y + 1); ++y)
                for (int x = std::max(0, b.x - 1); x <= std::min(blocks_.x - 1, b.x + 1); ++x)
                    working_[size_t(x) + size_t(blocks_.x) * (size_t(y) + size_t(blocks_.y) * size_t(z))]->awake =
                        uint8_t(kAwakeTicks);
    }

    std::vector<uint8_t> Automaton::awakeMask() const {
        std::vector<uint8_t> out(working_.size());
        for (size_t i = 0; i < working_.size(); ++i) out[i] = working_[i]->awake > 0;
        return out;
    }

    size_t Automaton::awakeBlocks() const {
        size_t n = 0;
        for (const auto& w : working_) n += w->awake > 0;
        return n;
    }

    std::vector<uint32_t> Automaton::takeChanged(size_t max) {
        const size_t n = std::min(max, changed_.size());
        std::vector<uint32_t> taken(changed_.begin(), changed_.begin() + std::ptrdiff_t(n));
        changed_.erase(changed_.begin(), changed_.begin() + std::ptrdiff_t(n));
        for (uint32_t b : taken) working_[b]->drawn = true;
        return taken;
    }

    void Automaton::markAllChanged() {
        for (size_t i = 0; i < working_.size(); ++i)
            if (working_[i]->drawn) {
                working_[i]->drawn = false;
                changed_.push_back(uint32_t(i));
            }
    }

    bool Automaton::rushing(const Cell& c) const {
        return materials_[c.material].kind == Kind::Liquid &&
               std::abs(c.velocity[0]) + std::abs(c.velocity[1]) + std::abs(c.velocity[2]) >= kRush;
    }

    void Automaton::blockMaterials(uint32_t index, const uint8_t* slotOf, const uint8_t* rushOf, const uint8_t* shadeOf,
                                   uint16_t* out) const {
        const WorkingBlock& w = *working_[index];
        const core::ivec3 origin = blockCoord(index) * kBlock;
        thread_local std::unique_ptr<BlockCells> scratch;
        const BlockCells* cells = w.cells.get();
        if (!cells) {   // in the record: as it gives it back
            if (!scratch) scratch = std::make_unique<BlockCells>();
            decode(index, *scratch);
            cells = scratch.get();
        }
        for (int i = 0; i < kBlockCells; ++i) {
            const Cell& c = (*cells)[size_t(i)];
            if (c.material == mat::Air) { out[i] = 0; continue; }
            if (materials_[c.material].shades > 1) {
                const core::ivec3 p = origin + core::ivec3(i % kBlock, (i / kBlock) % kBlock, i / (kBlock * kBlock));
                out[i] = uint16_t(shadeOf[size_t(c.material) * kMaxShades + size_t(shade(c, p))] + 1);
                continue;
            }
            const uint8_t rush = rushOf[c.material];
            out[i] = uint16_t((rush != 0 && rushing(c) ? rush : slotOf[c.material]) + 1);
        }
        for (const Particle& pa : particles_) {   // D19: what flies through it, drawn where it is now
            const core::ivec3 q(pa.position[0] >> 8, pa.position[1] >> 8, pa.position[2] >> 8);
            if (!inside(q) || blockIndex(q) != index) continue;
            const core::ivec3 l = q - origin;
            uint16_t& o = out[size_t(l.x + kBlock * (l.y + kBlock * l.z))];
            if (o == 0) o = uint16_t(slotOf[pa.cell.material] + 1);
        }
    }

    int Automaton::shade(const Cell& c, core::ivec3 p) const {
        const MaterialProps& m = materials_[c.material];
        const int n = std::min<int>(m.shades, kMaxShades);
        if (n <= 1) return 0;
        const int jitter = int(mix(positionKey(p) ^ 0x7a3du) % 3) - 1;
        if (m.carriesHeat) return std::clamp((255 - int(c.spare)) * n / 256 + jitter, 0, n - 1);   // hotter, brighter
        if (m.lifeMax == 0) return std::clamp(n / 2 + jitter, 0, n - 1);
        const int most = std::max(1, int(m.lifeMax) / m.lifeTicks), life = std::min<int>(c.state & kLife, most);
        return std::clamp((most - life) * n / most + jitter, 0, n - 1);
    }

    bool Automaton::canEnter(const Cell& mover, core::ivec3 target) const {
        if (!inside(target)) return false;
        const Cell& t = cell(target);
        const MaterialProps& tm = materials_[t.material];
        if (tm.kind == Kind::Empty) return true;
        if (tm.kind == Kind::Static) return false;
        // D21: compressed gas and a liquid or powder do not pass through each other: the gas pushes (a plug of water
        // in a pipe), rather than bubbling through.
        const Kind mk = materials_[mover.material].kind;
        if ((tm.kind == Kind::Gas && t.amount > kAmbient + 8 && (mk == Kind::Liquid || mk == Kind::Powder)) ||
            (mk == Kind::Gas && mover.amount > kAmbient + 8 && (tm.kind == Kind::Liquid || tm.kind == Kind::Powder)))
            return false;
        return tm.density < materials_[mover.material].density;
    }

    // Whether the cell ahead (dirY: -1 below, +1 above) stops `mover`: it cannot enter it, and it is not a cell
    // still to be swept this tick that is itself moving away the same way (a falling column at a block seam).
    bool Automaton::restsOn(const Cell& mover, core::ivec3 ahead, int dirY) const {
        if (canEnter(mover, ahead)) return false;
        if (!inside(ahead)) return true;
        const Cell& a = cell(ahead);
        const Kind ak = materials_[a.material].kind;
        if (ak == Kind::Static || ak == Kind::Empty) return true;
        const bool unswept = (a.state >> 7) != (tick_ & 1);
        const bool sameWay = dirY < 0 ? a.velocity[1] < 0 : a.velocity[1] > 0;
        return !(unswept && sameWay);
    }

    // Moves the cell at p to target: into air, or swapping with the lighter cell there, which counts as swept.
    bool Automaton::move(core::ivec3& p, core::ivec3 target) {
        Cell* from = at(p);
        Cell* to = at(target);
        const Cell displaced = *to;
        *to = *from;
        *from = displaced;
        from->state = uint8_t((from->state & kLife) | ((tick_ & 1) << 7));
        // A liquid pushed aside (sand sinking through it) is restless again, as one that falls is: it regroups
        // where it was put rather than standing alone (a settled pool's cells have spent their restlessness).
        if (materials_[from->material].kind == Kind::Liquid) from->state |= kLife;
        touched(blockIndex(p), true);
        touched(blockIndex(target), true);
        working_[blockIndex(p)]->moves.fetch_add(1, std::memory_order_relaxed);
        p = target;
        return true;
    }

    // A smooth field of sideways pushes, in [-256, 256] an axis: value noise over 8-cell lattices, changing over 16
    // ticks, interpolated in space and time -- so neighbouring cells get nearly the same push, and it turns slowly
    // (D3: still a hash of the cell and the tick, but of coarse ones).
    core::ivec3 Automaton::drift(core::ivec3 p) const {
        const int cell = 8, period = 16;
        const core::ivec3 g = p / cell, f = p % cell;
        const int64_t t0 = int64_t(tick_ / period), ft = int64_t(tick_ % period);
        int out[2] = {0, 0};
        for (int corner = 0; corner < 16; ++corner) {
            const core::ivec3 o((corner & 1), (corner >> 1) & 1, (corner >> 2) & 1);
            const int64_t dt = corner >> 3;
            const int64_t w = int64_t(o.x ? f.x : cell - f.x) * (o.y ? f.y : cell - f.y) * (o.z ? f.z : cell - f.z) *
                              (dt ? ft : period - ft);   // of cell^3 * period
            if (w == 0) continue;
            const uint64_t h = mix(positionKey(g + o) ^ mix(uint64_t(t0 + dt) * 0x9e3779b97f4a7c15ull + 0x77));
            out[0] += int(w * (int64_t(h & 0x1ff) - 256) / (cell * cell * cell * period));
            out[1] += int(w * (int64_t((h >> 9) & 0x1ff) - 256) / (cell * cell * cell * period));
        }
        return core::ivec3(out[0], 0, out[1]);
    }

    // Cohesion: the cell's velocity goes some of the way to the mean of its like neighbours' (the same material; any
    // shade of a powder), so a stream, a sheet or a plume moves as one body.
    void Automaton::share(Cell& c, core::ivec3 p) {
        const MaterialProps& m = materials_[c.material];
        if (m.cohesion == 0) return;
        static const core::ivec3 sides[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        int sum[3] = {0, 0, 0}, n = 0;
        for (const core::ivec3& s : sides) {
            const Cell& o = cell(p + s);
            const bool like = o.material == c.material ||
                              (m.kind == Kind::Powder && materials_[o.material].kind == Kind::Powder);
            if (!like || !inside(p + s)) continue;
            for (int i = 0; i < 3; ++i) sum[i] += o.velocity[i];
            ++n;
        }
        if (n == 0) return;
        for (int i = 0; i < 3; ++i) {
            const int mean = sum[i] / n;
            c.velocity[i] = int16_t(c.velocity[i] + (mean - c.velocity[i]) * int(m.cohesion) / 256);
        }
    }

    // Surface tension: a liquid moving sideways at rest stays touching its own liquid -- something of it round or
    // under the cell it goes to, other than where it comes from -- unless liquid above it pushes it on (deeper water
    // spreads; a film one cell thick beads up). Other kinds always may.
    bool Automaton::cohesive(const Cell& c, core::ivec3 from, core::ivec3 target) const {
        if (materials_[c.material].kind != Kind::Liquid) return true;
        if (cell(from + core::ivec3(0, 1, 0)).material == c.material) return true;
        if (cell(target + core::ivec3(0, -1, 0)).material == c.material) return true;
        for (const auto& h : kHorizontal) {
            const core::ivec3 q = target + core::ivec3(h[0], 0, h[1]);
            if (q != from && cell(q).material == c.material) return true;
        }
        return false;
    }

    // A landing: `speed` of a fall turned sideways -- along the cell's own sideways motion if it has one, else the
    // smooth field's, so neighbours splash the same way.
    void Automaton::splash(Cell& c, core::ivec3 p, int speed) {
        const MaterialProps& m = materials_[c.material];
        const int side = speed * m.impactSideways / 256;
        if (side <= 0) return;
        int dx = c.velocity[0], dz = c.velocity[2];
        if (std::abs(dx) + std::abs(dz) < 16) {
            const core::ivec3 f = drift(p);
            dx = f.x;
            dz = f.z;
        }
        const int length = std::max(1, int(std::sqrt(double(dx) * dx + double(dz) * dz)));
        c.velocity[0] = int16_t(clampSpeed(c.velocity[0] + side * dx / length, kMaxSpeed));
        c.velocity[2] = int16_t(clampSpeed(c.velocity[2] + side * dz / length, kMaxSpeed));
    }

    // D4: the cell moves along its velocity, a cell a step, until something stops it; what stops it turns the
    // velocity into something else (a splash, a bounce, a stop). Where in its cell it is carries over, so a slow
    // cell moves every few ticks, on the same ticks as its neighbours moving alike.
    bool Automaton::moveAlongVelocity(core::ivec3& p) {
        Cell* c = at(p);
        const MaterialProps& m = materials_[c->material];
        core::ivec3 d(0);
        uint8_t fraction[3];
        for (int i = 0; i < 3; ++i) {
            const int acc = int(c->fraction[i]) + c->velocity[i];
            d[i] = acc >= 0 ? acc / kVelocityOne : -((kVelocityOne - 1 - acc) / kVelocityOne);
            fraction[i] = uint8_t(acc - d[i] * kVelocityOne);
        }
        const int steps = std::max({std::abs(d.x), std::abs(d.y), std::abs(d.z)});
        if (steps == 0) {
            for (int i = 0; i < 3; ++i) c->fraction[i] = fraction[i];
            return false;
        }

        const core::ivec3 start = p;
        bool moved = false;
        for (int k = 1; k <= steps; ++k) {
            core::ivec3 target;
            for (int i = 0; i < 3; ++i) {
                const int twice = 2 * d[i] * k;
                target[i] = start[i] + (twice + (d[i] >= 0 ? steps : -steps)) / (2 * steps);
            }
            if (target == p) continue;
            if (canEnter(*c, target)) {
                move(p, target);
                c = at(p);
                moved = true;
                continue;
            }
            // Blocked. Which axes: each on its own.
            const core::ivec3 step = target - p;
            bool blocked[3] = {false, false, false};
            bool any = false;
            for (int i = 0; i < 3; ++i) {
                if (step[i] == 0) continue;
                core::ivec3 one = p;
                one[i] += step[i];
                blocked[i] = !canEnter(*c, one);
                any = any || blocked[i];
            }
            if (!any) {   // only the diagonal is shut: stop the vertical (or, moving flat, everything)
                if (step.y != 0) blocked[1] = true;
                else for (int i = 0; i < 3; ++i) blocked[i] = step[i] != 0;
            }
            if (blocked[1]) {
                // A cell ahead that is itself falling (or rising) the same way and not yet swept this tick is not
                // ground: wait behind it rather than landing on it.
                if (restsOn(*c, p + core::ivec3(0, step.y, 0), step.y)) {
                    const int speed = std::abs(c->velocity[1]);
                    c->velocity[1] = 0;
                    splash(*c, p, speed);
                }
            }
            for (int i : {0, 2})
                if (blocked[i]) c->velocity[i] = int16_t(-c->velocity[i] * m.bounce / 256);
            for (int i = 0; i < 3; ++i) fraction[i] = blocked[i] ? 128 : fraction[i];
            break;
        }
        for (int i = 0; i < 3; ++i) c->fraction[i] = fraction[i];
        return moved;
    }

    // Classic falling sand for a cell its velocity did not move: powders roll off diagonally; liquids and gases also
    // glide sideways -- toward a drop if there is one in reach, else along an open side -- with a velocity, so a
    // glide goes on one way until something stops it or drag does, rather than a new direction each tick.
    bool Automaton::settle(core::ivec3& p) {
        Cell& c = *at(p);
        const MaterialProps& m = materials_[c.material];
        const int down = pull(m);

        // The eight cells diagonally below (above, for a gas), from a start by hash.
        const uint32_t first = uint32_t(random(p, 31) & 7);
        for (int i = 0; i < 8; ++i) {
            const auto& h = kHorizontal[(first + i) & 7];
            const core::ivec3 target = p + core::ivec3(h[0], down, h[1]);
            if (canEnter(c, target)) return move(p, target);
        }
        if (m.kind == Kind::Powder || m.spread == 0) return false;
        if (std::abs(c.velocity[0]) + std::abs(c.velocity[2]) >= kGlide / 2) return false;   // gliding already

        // Toward a drop within `spread` cells (at most 8: D7's reach): a step there now, and a glide on.
        const int reach = std::min<int>(m.spread, 8);
        const uint32_t start = uint32_t(random(p, 41) & 7);
        int open = -1;
        for (int i = 0; i < 8; ++i) {
            const int d = int((start + i) & 7);
            const auto& h = kHorizontal[d];
            const core::ivec3 next = p + core::ivec3(h[0], 0, h[1]);
            if (!canEnter(c, next) || !cohesive(c, p, next)) continue;
            if (open < 0) open = d;
            for (int s = 1; s <= reach; ++s) {
                const core::ivec3 target = p + core::ivec3(h[0] * s, 0, h[1] * s);
                if (!canEnter(c, target)) break;
                if (canEnter(c, target + core::ivec3(0, down, 0))) {
                    if (m.kind == Kind::Liquid) c.state |= kLife;
                    c.velocity[0] = int16_t(h[0] * kGlide);
                    c.velocity[2] = int16_t(h[1] * kGlide);
                    return move(p, next);
                }
            }
        }
        if (open < 0) return false;
        // No drop: a glide along an open side, which a liquid pays for from its restlessness (the life bits),
        // refilled when it falls or finds a drop -- so a pool that has found its level comes to rest. A gas glides
        // along the smooth field when it points somewhere open.
        if (m.kind == Kind::Liquid) {
            // A liquid wanders a cell a tick, and it groups: a cell with five or more of its eight sides its own liquid
            // stays (one leaving the middle of a layer left a pinhole -- which the surface rule then filled with new
            // water); one with two to four steps to the open side where it would have the most of them, so scattered
            // cells drift together into patches rather than jittering. Otherwise -- and always for a lone cell, which
            // drawn back to a patch left a pool a cell higher where it was poured -- the way it last went for as long
            // as that is open (Cell::spare keeps it), until a drop is in reach.
            auto likeAround = [&](core::ivec3 q) {
                int n = 0;
                for (const auto& h : kHorizontal) n += cell(q + core::ivec3(h[0], 0, h[1])).material == c.material;
                return n;
            };
            const int here = likeAround(p);
            if (here >= 5) return false;
            const int restless = c.state & kLife;
            if (restless == 0) return false;
            if ((random(p, 61) & 3) == 0)   // one wander in four is paid for: ~500 before it rests
                c.state = uint8_t((c.state & kParity) | (restless - 1));
            int dir = open, best = here;
            if (c.spare > 0) {
                const int last = c.spare - 1;
                const core::ivec3 next = p + core::ivec3(kHorizontal[last][0], 0, kHorizontal[last][1]);
                if (canEnter(c, next) && cohesive(c, p, next)) dir = last;
            }
            for (int i = 0; i < (here >= 2 ? 8 : 0); ++i) {   // from a start by hash, so ties go no one way; a lone cell goes straight on
                const int d = int((start + i) & 7);
                const core::ivec3 next = p + core::ivec3(kHorizontal[d][0], 0, kHorizontal[d][1]);
                if (!canEnter(c, next)) continue;
                const int there = likeAround(next) - 1;   // not counting itself, which it leaves
                if (there > best) best = there, dir = d;
            }
            c.spare = uint8_t(dir + 1);
            return move(p, p + core::ivec3(kHorizontal[dir][0], 0, kHorizontal[dir][1]));
        }
        // A gas glides along the smooth field, when that points somewhere open.
        const core::ivec3 f = drift(p);
        int best = -1, bestDot = 0;
        for (int d = 0; d < 8; ++d) {
            const core::ivec3 next = p + core::ivec3(kHorizontal[d][0], 0, kHorizontal[d][1]);
            const int dot = kHorizontal[d][0] * f.x + kHorizontal[d][1] * f.z;
            if (dot > bestDot && canEnter(c, next)) best = d, bestDot = dot;
        }
        if (best < 0) return false;
        c.velocity[0] = int16_t(kHorizontal[best][0] * kGlide);
        c.velocity[2] = int16_t(kHorizontal[best][1] * kGlide);
        return false;   // the glide moves it, from the next tick
    }

    void Automaton::update(core::ivec3 p) {
        Cell* c = at(p);
        const uint8_t parity = uint8_t(tick_ & 1);
        if ((c->state >> 7) == parity) return;   // swept already this tick (moved here, or displaced)
        c->state = uint8_t((c->state & kLife) | (parity << 7));
        const MaterialProps& m = materials_[c->material];
        if (m.kind == Kind::Empty) return;
        // A static cell does nothing -- unless it has a life or reactions (burning wood): those run, and it stays put.
        if (m.kind == Kind::Static && m.lifeMax == 0 && (!reactionsOn_ || rulesOf_[c->material].empty())) return;
        // Whether it changed without moving (its velocity, its life, where in its cell it is): that keeps its
        // block awake too, and it is drawn again when it starts or stops rushing (white water).
        const Cell before = *c;
        struct Still {
            Automaton& a;
            core::ivec3 p;
            const Cell& before;
            ~Still() {
                const Cell& now = a.cell(p);
                bool same = now.material == before.material && !((now.state ^ before.state) & kLife) &&
                            (!a.materials_[now.material].carriesHeat || now.spare == before.spare);
                for (int i = 0; i < 3; ++i)
                    same = same && now.velocity[i] == before.velocity[i] && now.fraction[i] == before.fraction[i];
                if (!same)
                    a.touched(a.blockIndex(p), now.material != before.material || a.rushing(now) != a.rushing(before) ||
                                                   a.shade(now, p) != a.shade(before, p));
            }
        } still{*this, p, before};

        if (reactionsOn_ && !rulesOf_[c->material].empty() && react(p)) return;   // D14
        if (m.lifeMax > 0) touched(blockIndex(p), false);   // its life counts down, perhaps slower than sleep comes
        if (m.carriesHeat && m.cool > 0) {   // a flame cools as it goes; cold, it is gone
            if (int(c->spare) <= int(m.cool)) {
                const uint16_t amount = c->amount;
                if (m.exhaustAs != 0 && amount > kAmbient) {   // D21: what burnt fuel leaves, its amount and all
                    become(p, m.exhaustAs);
                    at(p)->amount = amount;
                } else become(p, mat::Air);
                return;
            }
            c->spare = uint8_t(c->spare - m.cool);
        }
        if (m.carriesHeat && m.heatRise > 0 && tick_ % m.lifeTicks == 0) {   // burning heats up, its neighbours with it
            const int most = std::max(1, int(m.lifeMax) / m.lifeTicks), life = c->state & kLife;
            static const core::ivec3 sides[6] = {{0, 1, 0}, {0, -1, 0}, {1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
            int like = 0, breathes = 0, wet = 0;
            for (const auto& s : sides) {
                if (!inside(p + s)) continue;
                const uint8_t n = cell(p + s).material;
                like += n == c->material;
                breathes += (materials_[n].kind == Kind::Gas && !materials_[n].smothers) || n == mat::Air || n == mat::Ash;   // air, flame, oxygen; ash is porous
                wet += materials_[n].kind == Kind::Liquid && n != mat::Oil && n != mat::Lava;
            }
            int h = c->spare;
            if (breathes == 0 || wet > 0) {   // smothered or soaked: it cools, and cold it goes out -- wood again
                h -= 24 + 24 * wet;
                if (h <= 20) {
                    become(p, mat::Wood);
                    return;
                }
            } else if (life * 5 < most) h -= 4 * m.heatRise;   // embers
            else {   // a fire feeds on the fire beside it: alone it cools and goes out, in a crowd it heats
                h += m.heatRise * like - m.heatLoss;
                if (h <= 20) {
                    become(p, mat::Wood);
                    return;
                }
            }
            c->spare = uint8_t(std::clamp(h, 1, 255));
        }
        if (m.lifeMax > 0 && tick_ % m.lifeTicks == 0) {
            const int life = c->state & kLife;
            if (life <= 1) {   // gone: to air, or now and then to what it leaves (steam's rain)
                const bool leaves = m.expiresAs != 0 && reactionsOn_ && int(random(p, 81) & 0xff) < int(m.expiresChance);
                const uint16_t amount = c->amount;
                if (!leaves && m.exhaustAs != 0 && amount > kAmbient) {
                    become(p, m.exhaustAs);
                    at(p)->amount = amount;
                } else become(p, leaves ? m.expiresAs : mat::Air);
                return;
            }
            c->state = uint8_t((c->state & kParity) | (life - 1));
        }
        if (m.kind == Kind::Static) return;
        if (m.moveEvery > 1 && tick_ % m.moveEvery != 0) return;

        const bool gas = m.kind == Kind::Gas;
        if (gas) compress(p);   // D21: spreads by amount, pushed by the difference
        const int up = pull(m);   // the way it is pulled: down, or up for a gas lighter than air
        const core::ivec3 next = p + core::ivec3(0, up, 0);
        const bool supported = restsOn(*c, next, up);

        share(*c, p);
        if (supported) {
            // Resting on something (a gas: under a ceiling). A fall that ends here becomes sideways speed;
            // sideways speed is worn down by what it rests on.
            const int into = c->velocity[1] * up;   // > 0: moving into what supports it
            c->velocity[1] = 0;
            if (into > 0) splash(*c, p, into);
            for (int i : {0, 2}) c->velocity[i] = int16_t(c->velocity[i] * (256 - m.drag) / 256);
            // A creep this slow stops, and a liquid out of restlessness takes no sideways speed at all (not even its
            // neighbours', through cohesion): what is at rest stays at rest, and its place in the cell resets.
            const bool spent = m.kind == Kind::Liquid && (c->state & kLife) == 0;
            if (spent || std::abs(c->velocity[0]) + std::abs(c->velocity[2]) < kGlide / 8) {
                c->velocity[0] = c->velocity[2] = 0;
                c->fraction[0] = c->fraction[2] = 128;
            }
        } else {
            if (m.kind == Kind::Liquid) c->state |= kLife;   // falling: restless again
            const int limit = gas ? gasLimit(*c) : kMaxSpeed;
            c->velocity[1] = int16_t(clampSpeed(c->velocity[1] + up * (gas ? std::abs(int(m.buoyancy)) : kGravity), limit));
        }
        if (gas) {
            // The smooth field pushes it sideways: a plume sways and curls rather than fizzing.
            const core::ivec3 f = drift(p);
            for (int i : {0, 2}) {
                const int push = (i == 0 ? f.x : f.z) * int(m.drift) / 256;
                c->velocity[i] = int16_t(clampSpeed(c->velocity[i] + push - c->velocity[i] * int(m.drag) / 512, gasLimit(*c)));
            }
        }

        if (moveAlongVelocity(p)) return;
        if (supported && !settle(p) && m.kind == Kind::Liquid) evaporateLone(p);
    }

    // Surface tension for a settled liquid (out of restlessness, not moving): a lone cell standing on the surface --
    // its own liquid under it, at most one of its eight sides -- evaporates, the leftovers of a surface that has
    // levelled (the user's call that a little water may go for it). Nothing here makes water: a rule that filled
    // holes grew a half-covered layer over the whole scene, layer on layer, and even pinholes alone made more than
    // it took. Moving water is untouched, so a flow keeps exactly what it has.
    void Automaton::evaporateLone(core::ivec3 p) {
        Cell& c = *at(p);
        if ((c.state & kLife) != 0 || c.velocity[0] != 0 || c.velocity[1] != 0 || c.velocity[2] != 0) return;
        auto likeAround = [&](core::ivec3 q) {
            int n = 0;
            for (const auto& h : kHorizontal) n += cell(q + core::ivec3(h[0], 0, h[1])).material == c.material;
            return n;
        };
        const uint8_t parity = uint8_t(tick_ & 1);
        if (cell(p + core::ivec3(0, 1, 0)).material == 0 && cell(p - core::ivec3(0, 1, 0)).material == c.material &&
            likeAround(p) <= 1) {
            c = Cell{};
            c.state = uint8_t(parity << 7);
            touched(blockIndex(p), true);
            working_[blockIndex(p)]->moves.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void Automaton::sweepBlock(core::ivec3 block) {
        // x and z order flipped tick by tick, so nothing drifts one way (D7).
        const bool flipX = (tick_ & 1) != 0, flipZ = (tick_ & 2) != 0;
        const core::ivec3 origin = block * kBlock;
        WorkingBlock& working =
            *working_[size_t(block.x) + size_t(blocks_.x) * (block.y + size_t(blocks_.y) * block.z)];
        auto pass = [&](bool gases) {
            for (int yi = 0; yi < kBlock; ++yi) {
                const int y = gases ? kBlock - 1 - yi : yi;   // bottom up; gases top down
                for (int zi = 0; zi < kBlock; ++zi) {
                    const int z = flipZ ? kBlock - 1 - zi : zi;
                    for (int xi = 0; xi < kBlock; ++xi) {
                        const int x = flipX ? kBlock - 1 - xi : xi;
                        const Cell& c = (*working.cells)[size_t(x) + kBlock * (y + kBlock * z)];
                        if (c.material == mat::Air) continue;
                        if (rises(c.material) != gases) continue;   // heavy gases (D21) bottom up, as what falls
                        update(origin + core::ivec3(x, y, z));
                    }
                }
            }
        };
        pass(false);
        pass(true);
    }

    void Automaton::tick() {
        for (auto& block : working_) block->active = false;
        // Which run is decided before the tick, so the order blocks run in cannot change which do.
        std::vector<uint8_t> runs(working_.size());
        for (size_t i = 0; i < working_.size(); ++i) runs[i] = !sleep_ || working_[i]->awake > 0;
        // D17: every block a running block can reach (its 26 neighbours: a move reaches half a block) is a working
        // block, decoded from the record on the workers.
        {
            std::vector<uint8_t> needed(working_.size(), 0);
            for (size_t i = 0; i < working_.size(); ++i) {
                if (!runs[i]) continue;
                const core::ivec3 b = blockCoord(uint32_t(i));
                for (int z = std::max(0, b.z - 1); z <= std::min(blocks_.z - 1, b.z + 1); ++z)
                    for (int y = std::max(0, b.y - 1); y <= std::min(blocks_.y - 1, b.y + 1); ++y)
                        for (int x = std::max(0, b.x - 1); x <= std::min(blocks_.x - 1, b.x + 1); ++x)
                            needed[size_t(x) + size_t(blocks_.x) * (size_t(y) + size_t(blocks_.y) * size_t(z))] = 1;
            }
            const auto decodeStart = std::chrono::steady_clock::now();
            std::vector<size_t> wake;
            for (size_t i = 0; i < working_.size(); ++i)
                if (needed[i] && !working_[i]->cells) wake.push_back(i);
            std::vector<std::unique_ptr<BlockCells>> decoded(wake.size());
            auto one = [&](size_t k) {
                decoded[k] = std::make_unique<BlockCells>();
                decode(wake[k], *decoded[k]);
            };
            if (workers_ && wake.size() > 1) workers_->forEach(wake.size(), one);
            else for (size_t k = 0; k < wake.size(); ++k) one(k);
            for (size_t k = 0; k < wake.size(); ++k) {
                setCells(wake[k], std::move(decoded[k]));
                working_[wake[k]]->rest = 1;
            }
            stats_.decoded = wake.size();
            stats_.decodeMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - decodeStart).count();
        }
        // A block that did not run last tick has stale parity bits: none of its cells is swept yet this tick.
        for (size_t i = 0; i < working_.size(); ++i) {
            WorkingBlock& w = *working_[i];
            if (runs[i] && !w.ran)
                for (Cell& c : *w.cells) c.state = uint8_t((c.state & kLife) | (((tick_ & 1) ^ 1) << 7));
            w.ran = runs[i] != 0;
        }
        inTick_ = true;
        // D7's eight phases, by the parity of the block coordinates. Within one, no two blocks are nearer than a
        // block apart and nothing reaches past half a block, so they run on any thread, in any order.
        std::vector<core::ivec3> phaseBlocks;
        for (int phase = 0; phase < 8; ++phase) {
            phaseBlocks.clear();
            for (int z = phase >> 2 & 1; z < blocks_.z; z += 2)
                for (int y = phase >> 1 & 1; y < blocks_.y; y += 2)
                    for (int x = phase & 1; x < blocks_.x; x += 2) {
                        const size_t i = size_t(x) + size_t(blocks_.x) * (size_t(y) + size_t(blocks_.y) * size_t(z));
                        if (runs[i]) phaseBlocks.push_back(core::ivec3(x, y, z));
                    }
            using Clock = std::chrono::steady_clock;
            const auto phaseStart = Clock::now();
            std::vector<double> took(measure_ ? phaseBlocks.size() : 0);
            auto run = [&](size_t i) {
                if (!measure_) return sweepBlock(phaseBlocks[i]);
                const auto t0 = Clock::now();
                sweepBlock(phaseBlocks[i]);
                took[i] = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            };
            if (workers_ && phaseBlocks.size() > 1)
                workers_->forEach(phaseBlocks.size(), run);
            else
                for (size_t i = 0; i < phaseBlocks.size(); ++i) run(i);
            if (measure_) {
                stats_.phaseMs[phase] = std::chrono::duration<double, std::milli>(Clock::now() - phaseStart).count();
                stats_.blockSumMs[phase] = stats_.blockMaxMs[phase] = 0.0;
                for (double ms : took) {
                    stats_.blockSumMs[phase] += ms;
                    stats_.blockMaxMs[phase] = std::max(stats_.blockMaxMs[phase], ms);
                }
                stats_.blocks[phase] = phaseBlocks.size();
            }
        }
        inTick_ = false;
        applyBlasts();   // D19, then what is in flight
        stepParticles();
        if (pressureOn_ && tick_ % kPressureEvery == 0) pressure();   // D18, before what changed is counted
        // D5: what changed wakes itself and its neighbours; the rest count down to sleep. What changed visibly is
        // listed for drawing, in block order.
        for (auto& block : working_)
            if (block->awake > 0) --block->awake;
        moved_ = 0;
        for (size_t i = 0; i < working_.size(); ++i) {
            WorkingBlock& w = *working_[i];
            moved_ += w.moves.exchange(0);
            if (w.active) wake(i);
            if (w.visible.exchange(false) && w.drawn) {
                w.drawn = false;
                changed_.push_back(uint32_t(i));
            }
        }
        // D17: a block that has gone to sleep takes its normal form -- with sleep on or off alike, so they agree --
        // and, with sleep on, goes back to the record once nothing near it runs.
        const auto normaliseStart = std::chrono::steady_clock::now();
        for (size_t i = 0; i < working_.size(); ++i) {
            WorkingBlock& w = *working_[i];
            if (w.awake > 0) w.rest = 0;
            else if (w.rest == 0 && w.cells) w.rest = normalise(i) ? 1 : 2;
        }
        const auto putAwayStart = std::chrono::steady_clock::now();
        const size_t before = workingBlocks();
        if (sleep_) putAway();
        stats_.putAway = before - workingBlocks();
        stats_.normaliseMs = std::chrono::duration<double, std::milli>(putAwayStart - normaliseStart).count();
        stats_.putAwayMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - putAwayStart).count();
        ++tick_;
    }

    // D18: pressure, as communicating vessels. A body is a 6-connected set of one liquid's resting cells (moving ones
    // -- a stream, a splash -- join nothing: a waterfall is not a pipe). Each body with a cell in an awake block is
    // found (through blocks in the record too, read without waking them), and while its highest free cell (air
    // above it) stands over its lowest opening (air beside or above a body cell, with something under it), the
    // highest goes and the lowest fills -- leaving the opening at the speed the drop gives it (v^2 = 2gh), away
    // from the body: a pipe below the reservoir's level is a jet. Bodies are found a block at a time, from each
    // block's summary (LiquidSummary): what the pass costs follows the blocks awake, not the cells of a lake.
    // Serial but for the summaries, and in block and cell order: the same on any thread count, and with sleep on
    // or off (which summaries are made again depends only on the awake counts).
    namespace {
        constexpr core::ivec3 kSides[6] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}};
        // A face cell's index: face f (axis f / 2, side f % 2), the cell's two other coordinates in the block.
        size_t faceIndex(int f, core::ivec3 l) {
            const int axis = f / 2;
            const int u = axis == 0 ? l.y : l.x, v = axis == 2 ? l.y : l.z;
            return size_t(f) * kBlock * kBlock + size_t(u) + kBlock * size_t(v);
        }
    }

    template <typename Peek> void Automaton::summarise(size_t index, const Peek& peek, LiquidSummary& out) const {
        out = LiquidSummary{};
        out.valid = true;
        const core::ivec3 origin = blockCoord(uint32_t(index)) * kBlock;
        auto speed = [](const Cell& c) { return std::abs(c.velocity[0]) + std::abs(c.velocity[1]) + std::abs(c.velocity[2]); };
        auto open = [&](const Cell& c) { return materials_[c.material].kind == Kind::Empty; };
        auto resting = [&](const Cell& c) { return materials_[c.material].kind == Kind::Liquid && speed(c) < kResting; };
        auto linear = [&](core::ivec3 p) { return size_t(p.x) + size_t(size_.x) * (size_t(p.y) + size_t(size_.y) * size_t(p.z)); };
        std::array<uint16_t, kBlockCells> label{};
        std::vector<int> stack;
        for (int k = 0; k < kBlockCells; ++k) {
            if (label[size_t(k)]) continue;
            const core::ivec3 l0(k % kBlock, (k / kBlock) % kBlock, k / (kBlock * kBlock));
            const Cell& c0 = peek(origin + l0);
            if (!resting(c0)) continue;
            out.pieces.push_back({c0.material, {}, {}});
            const uint16_t id = uint16_t(out.pieces.size());
            LiquidPiece& piece = out.pieces.back();
            label[size_t(k)] = id;
            stack.assign(1, k);
            while (!stack.empty()) {
                const int q = stack.back();
                stack.pop_back();
                const core::ivec3 l(q % kBlock, (q / kBlock) % kBlock, q / (kBlock * kBlock)), p = origin + l;
                // A top: air over it, or compressed gas pressing on it from any side, its head added (D21).
                int height = open(peek(p + core::ivec3(0, 1, 0))) ? p.y : INT32_MIN;
                for (int f = 0; f < 6; ++f) {
                    const Cell& g = peek(p + kSides[f]);
                    if (materials_[g.material].kind == Kind::Gas && g.amount > kAmbient + 8)
                        height = std::max(height, p.y + (int(g.amount) - kAmbient) * kHeadPerAmount);
                }
                if (height != INT32_MIN) piece.tops.push_back({p, height});
                for (int f = 0; f < 6; ++f) {
                    const core::ivec3 n = l + kSides[f];
                    const bool within = n.x >= 0 && n.y >= 0 && n.z >= 0 && n.x < kBlock && n.y < kBlock && n.z < kBlock;
                    if (!within) out.face[faceIndex(f, l)] = id;
                    const Cell& c = peek(origin + n);
                    if (within && c.material == piece.material && resting(c)) {
                        const int nk = n.x + kBlock * (n.y + kBlock * n.z);
                        if (!label[size_t(nk)]) {
                            label[size_t(nk)] = id;
                            stack.push_back(nk);
                        }
                    } else if (kSides[f].y >= 0 && open(c)) {   // beside or above, with something under it
                        const Cell& under = peek(origin + n + core::ivec3(0, -1, 0));
                        if (!open(under) && materials_[under.material].kind != Kind::Gas) piece.openings.push_back({origin + n, kSides[f]});
                    }
                }
            }
            auto& tops = piece.tops;
            std::sort(tops.begin(), tops.end(), [&](const Top& a, const Top& b) { return a.height != b.height ? a.height > b.height : linear(a.at) < linear(b.at); });
            if (tops.size() > size_t(kPressureMoves)) tops.resize(size_t(kPressureMoves));
            auto& opens = piece.openings;
            std::sort(opens.begin(), opens.end(), [&](const Opening& a, const Opening& b) {
                return a.at.y != b.at.y ? a.at.y < b.at.y : linear(a.at) != linear(b.at) ? linear(a.at) < linear(b.at) : linear(a.away) < linear(b.away);
            });
            opens.erase(std::unique(opens.begin(), opens.end(), [](const Opening& a, const Opening& b) { return a.at == b.at; }), opens.end());
            if (opens.size() > size_t(kPressureMoves)) opens.resize(size_t(kPressureMoves));
        }
        // A face cell counts only where the piece's cell is on that face (set above for every face it touches).
        for (int f = 0; f < 6; ++f)
            for (int v = 0; v < kBlock; ++v)
                for (int u = 0; u < kBlock; ++u) {
                    const int axis = f / 2, edge = (f % 2) ? kBlock - 1 : 0;
                    const core::ivec3 l = axis == 0 ? core::ivec3(edge, u, v) : axis == 1 ? core::ivec3(u, edge, v) : core::ivec3(u, v, edge);
                    out.face[faceIndex(f, l)] = label[size_t(l.x + kBlock * (l.y + kBlock * l.z))];
                }
    }

    void Automaton::pressure() {
        const auto start = std::chrono::steady_clock::now();
        pressureStats_ = {};
        if (liquid_.size() != working_.size()) liquid_.assign(working_.size(), LiquidSummary{});
        // Blocks in the record, decoded for this pass only (they stay in the record unless a cell is moved there).
        std::vector<std::unique_ptr<BlockCells>> peeked(working_.size());
        auto peekSerial = [&](core::ivec3 p) -> const Cell& {
            if (!inside(p)) return wall_;
            const size_t b = blockIndex(p);
            const core::ivec3 l = p % kBlock;
            const size_t k = size_t(l.x) + kBlock * (size_t(l.y) + kBlock * size_t(l.z));
            if (cellsOf_[b]) return cellsOf_[b][k];
            if (!peeked[b]) {
                peeked[b] = std::make_unique<BlockCells>();
                decode(b, *peeked[b]);
            }
            return (*peeked[b])[k];
        };
        // Awake blocks' summaries, made again on the workers: they and their neighbours are working blocks.
        std::vector<size_t> awake;
        for (size_t i = 0; i < working_.size(); ++i)
            if (working_[i]->awake > 0) {
                liquid_[i].valid = false;
                awake.push_back(i);
            }
        auto peekWorking = [&](core::ivec3 p) -> const Cell& {
            if (!inside(p)) return wall_;
            const size_t b = blockIndex(p);
            const core::ivec3 l = p % kBlock;
            return cellsOf_[b] ? cellsOf_[b][size_t(l.x) + kBlock * (size_t(l.y) + kBlock * size_t(l.z))] : wall_;
        };
        bool allWorking = true;
        for (size_t i : awake) allWorking = allWorking && cellsOf_[i] != nullptr;
        auto one = [&](size_t k) { summarise(awake[k], peekWorking, liquid_[awake[k]]); };
        if (allWorking && workers_ && awake.size() > 1) workers_->forEach(awake.size(), one);
        else for (size_t k = 0; k < awake.size(); ++k) summarise(awake[k], peekSerial, liquid_[awake[k]]);
        pressureStats_.summarised = awake.size();
        auto summary = [&](size_t b) -> const LiquidSummary& {
            if (!liquid_[b].valid) {
                summarise(b, peekSerial, liquid_[b]);
                ++pressureStats_.summarised;
            }
            return liquid_[b];
        };
        // The blocks of every body with a piece in an awake block: a flood over blocks, joined where two blocks'
        // face cells are pieces of one liquid. Pieces are numbered in the order their blocks are reached.
        std::vector<int32_t> firstPiece(working_.size(), -1);
        std::vector<size_t> blocks;
        std::vector<int32_t> parent;
        std::vector<uint8_t> fromAwake;
        auto find = [&](int32_t a) {
            while (parent[size_t(a)] != a) a = parent[size_t(a)] = parent[size_t(parent[size_t(a)])];
            return a;
        };
        auto reach = [&](size_t b) {
            if (firstPiece[b] >= 0) return;
            const LiquidSummary& sum = summary(b);
            if (sum.pieces.empty()) return;
            firstPiece[b] = int32_t(parent.size());
            for (size_t k = 0; k < sum.pieces.size(); ++k) {
                parent.push_back(int32_t(parent.size()));
                fromAwake.push_back(working_[b]->awake > 0);
            }
            blocks.push_back(b);
        };
        for (size_t i : awake) reach(i);
        for (size_t q = 0; q < blocks.size(); ++q) {
            const size_t b = blocks[q];
            const core::ivec3 bc = blockCoord(uint32_t(b));
            for (int f = 0; f < 6; ++f) {
                const core::ivec3 nc = bc + kSides[f];
                if (nc.x < 0 || nc.y < 0 || nc.z < 0 || nc.x >= blocks_.x || nc.y >= blocks_.y || nc.z >= blocks_.z) continue;
                const size_t n = size_t(nc.x) + size_t(blocks_.x) * (size_t(nc.y) + size_t(blocks_.y) * size_t(nc.z));
                const LiquidSummary& here = liquid_[b];
                bool touches = false;
                for (size_t k = size_t(f) * kBlock * kBlock; k < size_t(f + 1) * kBlock * kBlock && !touches; ++k) touches = here.face[k] != 0;
                if (!touches) continue;
                reach(n);
                if (firstPiece[n] < 0) continue;
                const LiquidSummary& there = liquid_[n];
                const int g = f ^ 1;   // the opposite face
                for (int k = 0; k < kBlock * kBlock; ++k) {
                    const uint16_t a = here.face[size_t(f) * kBlock * kBlock + size_t(k)], c = there.face[size_t(g) * kBlock * kBlock + size_t(k)];
                    if (!a || !c || here.pieces[a - 1u].material != there.pieces[c - 1u].material) continue;
                    const int32_t ra = find(firstPiece[b] + a - 1), rc = find(firstPiece[n] + c - 1);
                    if (ra != rc) parent[size_t(std::max(ra, rc))] = std::min(ra, rc);
                }
            }
        }
        pressureStats_.blocks = blocks.size();
        // Each body: its pieces' tops and openings merged, the highest to the lowest.
        struct Body {
            bool awake = false;
            std::vector<Top> tops;
            std::vector<Opening> openings;
        };
        std::vector<Body> bodies(parent.size());
        for (size_t b : blocks)
            for (size_t k = 0; k < liquid_[b].pieces.size(); ++k) {
                const int32_t piece = firstPiece[b] + int32_t(k), root = find(piece);
                Body& body = bodies[size_t(root)];
                body.awake = body.awake || fromAwake[size_t(piece)];
                const LiquidPiece& lp = liquid_[b].pieces[k];
                body.tops.insert(body.tops.end(), lp.tops.begin(), lp.tops.end());
                body.openings.insert(body.openings.end(), lp.openings.begin(), lp.openings.end());
            }
        auto linear = [&](core::ivec3 p) { return size_t(p.x) + size_t(size_.x) * (size_t(p.y) + size_t(size_.y) * size_t(p.z)); };
        struct Move {
            core::ivec3 top, at, away;
            int head;
        };
        std::vector<Move> moves;
        for (size_t r = 0; r < bodies.size(); ++r) {
            Body& body = bodies[r];
            if (body.tops.empty()) continue;
            ++pressureStats_.bodies;
            if (!body.awake || body.openings.empty()) continue;
            std::sort(body.tops.begin(), body.tops.end(), [&](const Top& a, const Top& b) { return a.height != b.height ? a.height > b.height : linear(a.at) < linear(b.at); });
            auto& opens = body.openings;
            std::sort(opens.begin(), opens.end(), [&](const Opening& a, const Opening& b) {
                return a.at.y != b.at.y ? a.at.y < b.at.y : linear(a.at) != linear(b.at) ? linear(a.at) < linear(b.at) : linear(a.away) < linear(b.away);
            });
            opens.erase(std::unique(opens.begin(), opens.end(), [](const Opening& a, const Opening& b) { return a.at == b.at; }), opens.end());
            for (size_t i = 0; i < body.tops.size() && i < opens.size() && i < size_t(kPressureMoves); ++i) {
                if (body.tops[i].height <= opens[i].at.y) break;   // an opening is the air over a level: one under the top is level
                if (body.tops[i].at.y < opens[i].at.y && body.tops[i].height == body.tops[i].at.y) break;
                moves.push_back({body.tops[i].at, opens[i].at, opens[i].away, body.tops[i].height - opens[i].at.y});
            }
        }
        for (const Move& mv : moves) {
            const Cell& top = cell(mv.top);
            if (materials_[top.material].kind != Kind::Liquid || cell(mv.at).material != mat::Air) continue;   // taken by another body
            const uint8_t m = top.material;
            become(mv.top, mat::Air);
            become(mv.at, m);
            // v^2 = 2 g h, in 1/256 of a cell a tick: h cells under the top; at most kMaxSpeed.
            const int v = std::min(kMaxSpeed, int(std::sqrt(double(2 * kGravity * kVelocityOne) * double(mv.head))));
            Cell* c = this->at(mv.at);
            for (int a = 0; a < 3; ++a) c->velocity[a] = int16_t(mv.away[a] * v);
            ++pressureStats_.moved;
        }
        pressureStats_.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }

    void Automaton::blast(core::ivec3 centre, int radius, int strength) {
        std::lock_guard<std::mutex> lock(*blastMutex_);
        pendingBlasts_.push_back({centre, std::max(1, radius), std::max(1, strength)});
    }

    // D19: the blasts asked for, in cell order; an explosive inside one goes off with it, in the same pass -- a pile
    // of gunpowder goes up as one. Serial.
    void Automaton::applyBlasts() {
        std::vector<Blast> queue;
        {
            std::lock_guard<std::mutex> lock(*blastMutex_);
            queue.swap(pendingBlasts_);
        }
        if (queue.empty()) return;
        auto linear = [&](core::ivec3 p) { return int64_t(p.x) + int64_t(size_.x) * (int64_t(p.y) + int64_t(size_.y) * p.z); };
        std::sort(queue.begin(), queue.end(), [&](const Blast& a, const Blast& b) {
            return linear(a.centre) != linear(b.centre) ? linear(a.centre) < linear(b.centre)
                   : a.radius != b.radius                ? a.radius < b.radius
                                                         : a.strength < b.strength;
        });
        for (size_t qi = 0; qi < queue.size(); ++qi) {
            const Blast b = queue[qi];
            const int r = b.radius;
            if (const Cell* own = at(b.centre); own && materials_[own->material].blastRadius > 0) become(b.centre, mat::Air);   // spent
            for (int z = -r; z <= r; ++z)
                for (int y = -r; y <= r; ++y)
                    for (int x = -r; x <= r; ++x) {
                        const int d2 = x * x + y * y + z * z;
                        if (d2 > r * r) continue;
                        const core::ivec3 p = b.centre + core::ivec3(x, y, z);
                        Cell* c = at(p);
                        if (!c) continue;
                        const double d = std::sqrt(double(d2));   // IEEE: the same everywhere
                        const int hit = int(double(b.strength) * (double(r) + 0.5 - d) / (double(r) + 0.5) + 0.5);
                        if (hit <= 0) continue;
                        const MaterialProps& m = materials_[c->material];
                        if (m.blastRadius > 0) {   // an explosive: it goes off too
                            queue.push_back({p, int(m.blastRadius), int(m.blastStrength)});
                            become(p, mat::Air);
                            c = at(p);
                        } else if (m.kind == Kind::Static) {
                            if (m.toughness == 0 || hit < m.toughness) continue;
                            const uint8_t to = m.breaksTo == mat::Sand ? sandAt(p) : m.breaksTo;
                            become(p, to);
                            c = at(p);
                        }
                        const MaterialProps& now = materials_[c->material];
                        // Away from the centre (and up a little), faster nearer it.
                        const int speed = hit * 96;
                        int v[3];
                        for (int a = 0; a < 3; ++a) {
                            const int off = a == 0 ? x : a == 1 ? y : z;
                            v[a] = d2 == 0 ? 0 : int(double(off) / d * speed);
                        }
                        v[1] += speed / 3;
                        if (now.kind == Kind::Powder || now.kind == Kind::Liquid) {   // flung
                            if (particles_.size() >= kMaxParticles) {
                                land(particles_.front(), core::ivec3(particles_.front().position[0] >> 8, particles_.front().position[1] >> 8,
                                                                     particles_.front().position[2] >> 8));
                                particles_.erase(particles_.begin());
                            }
                            Particle pa;
                            pa.cell = *c;
                            for (int a = 0; a < 3; ++a) {
                                pa.position[a] = p[a] * kVelocityOne + kVelocityOne / 2;
                                pa.velocity[a] = std::clamp(v[a], -kMaxSpeed, kMaxSpeed);
                            }
                            particles_.push_back(pa);
                            become(p, mat::Air);
                        } else if (now.kind == Kind::Gas) {   // blown away
                            for (int a = 0; a < 3; ++a) c->velocity[a] = int16_t(clampSpeed(c->velocity[a] + v[a], kMaxSpeed));
                        }
                        if (d2 * 9 <= r * r && cell(p).material == mat::Air) {   // the core: a hot burst of gas
                            become(p, mat::Fire, 220);
                            at(p)->amount = uint16_t(kAmbient * 4);
                            for (int a = 0; a < 3; ++a) at(p)->velocity[a] = int16_t(clampSpeed(v[a], kMaxSpeed));
                        }
                    }
        }
    }

    // A particle set down at `at`, or failing that the nearest cell of air or gas round it (nearest first, then the
    // higher, then in cell order), within four cells; false if there is none (it is lost).
    bool Automaton::land(const Particle& pa, core::ivec3 at) {
        static const std::vector<core::ivec3> order = [] {
            std::vector<core::ivec3> o;
            for (int z = -4; z <= 4; ++z)
                for (int y = -4; y <= 4; ++y)
                    for (int x = -4; x <= 4; ++x) o.push_back({x, y, z});
            std::stable_sort(o.begin(), o.end(), [](core::ivec3 a, core::ivec3 b) {
                const int da = a.x * a.x + a.y * a.y + a.z * a.z, db = b.x * b.x + b.y * b.y + b.z * b.z;
                return da != db ? da < db : a.y > b.y;
            });
            return o;
        }();
        for (const core::ivec3& off : order) {
            const core::ivec3 q = at + off;
            Cell* c = this->at(q);
            if (!c) continue;
            const Kind k = materials_[c->material].kind;
            if (k != Kind::Empty && k != Kind::Gas) continue;   // it lands through gas, which it puts out of the way
            noteStructure(q, c->material, pa.cell.material);
            *c = pa.cell;
            c->state = uint8_t((c->state & kLife) | ((tick_ & 1) << 7));   // swept this tick: it runs from the next
            for (int a = 0; a < 3; ++a) c->velocity[a] = int16_t(std::clamp(pa.velocity[a], -kMaxSpeed, kMaxSpeed));
            if (materials_[c->material].kind == Kind::Liquid) c->state |= kLife;
            touched(blockIndex(q), true);
            return true;
        }
        return false;
    }

    // D19: what is in flight falls and moves along its velocity, a cell at a time; meeting anything but air, it is
    // set down in the last air it passed. Serial, in the order flung.
    void Automaton::stepParticles() {
        std::vector<uint32_t> drawn;
        size_t kept = 0;
        for (size_t i = 0; i < particles_.size(); ++i) {
            Particle pa = particles_[i];
            pa.velocity[1] -= kGravity;
            const int most = std::max({std::abs(pa.velocity[0]), std::abs(pa.velocity[1]), std::abs(pa.velocity[2])});
            const int steps = std::max(1, (most + kVelocityOne - 1) / kVelocityOne);
            core::ivec3 here(pa.position[0] >> 8, pa.position[1] >> 8, pa.position[2] >> 8);
            bool landed = false;
            for (int s = 0; s < steps && !landed; ++s) {
                int32_t next[3];
                for (int a = 0; a < 3; ++a) next[a] = pa.position[a] + pa.velocity[a] / steps;
                const core::ivec3 q(next[0] >> 8, next[1] >> 8, next[2] >> 8);
                const bool passable = inside(q) && next[0] >= 0 && next[1] >= 0 && next[2] >= 0 &&
                                      (materials_[cell(q).material].kind == Kind::Empty || materials_[cell(q).material].kind == Kind::Gas);
                if (q != here && !passable) {
                    landed = true;
                    if (!land(pa, here)) {}   // lost: nowhere to go (a sealed pocket filled while it flew)
                    break;
                }
                for (int a = 0; a < 3; ++a) pa.position[a] = next[a];
                here = q;
            }
            if (landed) continue;
            particles_[kept++] = pa;
            if (inside(here)) drawn.push_back(uint32_t(blockIndex(here)));
        }
        particles_.resize(kept);
        // Blocks a particle is drawn in now, or was last tick, are drawn again.
        std::sort(drawn.begin(), drawn.end());
        drawn.erase(std::unique(drawn.begin(), drawn.end()), drawn.end());
        for (uint32_t b : particleBlocks_) touched(b, true);
        for (uint32_t b : drawn) touched(b, true);
        particleBlocks_ = std::move(drawn);
    }

    std::vector<uint32_t> Automaton::takeStructureChanged() {
        std::vector<uint32_t> out;
        for (size_t b = 0; b < structureChanged_.size(); ++b)
            if (structureChanged_[b]) out.push_back(uint32_t(b)), structureChanged_[b] = 0;
        return out;
    }

    Cell Automaton::takeCell(core::ivec3 p) {
        const Cell* c = at(p);
        if (!c) return Cell{};
        const Cell was = *c;
        set(p, mat::Air);
        return was;
    }

    bool Automaton::putCell(core::ivec3 p, const Cell& cell) {
        Cell* c = at(p);
        if (!c) return false;
        Particle pa{};
        pa.cell = cell;
        for (int a = 0; a < 3; ++a) pa.velocity[a] = cell.velocity[a];
        const Kind k = materials_[c->material].kind;
        if (k == Kind::Powder || k == Kind::Liquid) {   // pushed aside to the nearest free cell
            Particle aside{};
            aside.cell = *c;
            set(p, mat::Air);
            land(pa, p);
            const bool ok = land(aside, p);
            wake(blockIndex(p));
            return ok;
        }
        const bool ok = land(pa, p);
        wake(blockIndex(p));
        return ok;
    }

    int Automaton::gasLimit(const Cell& c) const {   // a compressed gas moves faster: a jet
        return std::clamp(kGasMaxSpeed * int(c.amount) / kAmbient, kGasMaxSpeed, kMaxSpeed);
    }

    // D21: a gas cell's amount, at work in the sweep. With air beside it, a cell of two atmospheres or more gives half
    // its amount to a new cell of its gas there (moving away); with its own gas beside it, half the
    // difference flows to the lower. The differences to each side (air: one atmosphere; a wall, or a liquid or
    // powder: none, though a compressed gas pushes those) push it towards the lower. Integers, a neighbour a side:
    // within D7's reach, and the amount kept exactly.
    void Automaton::compress(core::ivec3 p) {
        static const core::ivec3 sides[6] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}};
        Cell* c = at(p);
        int around[6];
        for (int f = 0; f < 6; ++f) {
            const core::ivec3 q = p + sides[f];
            Cell* n = at(q);
            if (!n) { around[f] = c->amount; continue; }
            const Kind nk = materials_[n->material].kind;
            if (nk == Kind::Empty) {
                around[f] = kAmbient;
                if (c->amount >= 2 * kAmbient) {   // into every air side, half the excess each
                    const uint16_t half = uint16_t((c->amount - kAmbient) / 2);
                    const uint8_t material = c->material, heat = c->spare;
                    const Cell from = *c;
                    become(q, material, materials_[material].carriesHeat ? int(heat) : -1);
                    n = at(q);
                    n->amount = half;
                    c->amount = uint16_t(c->amount - half);
                    const int v = gasLimit(from) / 2;
                    for (int a = 0; a < 3; ++a) n->velocity[a] = int16_t(clampSpeed(from.velocity[a] + sides[f][a] * v, kMaxSpeed));
                    around[f] = half;
                }
            } else if (nk == Kind::Gas) {
                around[f] = n->amount;
                if (n->material == c->material && c->amount > n->amount + 1) {
                    const uint16_t give = uint16_t(std::max(1, (c->amount - n->amount) / 2));   // level in a step
                    c->amount = uint16_t(c->amount - give);
                    n->amount = uint16_t(n->amount + give);
                    touched(blockIndex(q), false);
                }
            } else {
                around[f] = c->amount;
                // A powder is pushed away (sand blown out of a pipe); a liquid is D18's: the gas's head raises the
                // body it presses on, which moves the water to its lowest opening.
                if (nk == Kind::Powder && c->amount > kAmbient + 4) {
                    const int axis = f / 2;
                    const int push = kPressurePush * (c->amount - kAmbient) / 2;
                    n->velocity[axis] = int16_t(clampSpeed(n->velocity[axis] + sides[f][axis] * push, kMaxSpeed));
                    touched(blockIndex(q), false);
                }
            }
        }
        const int limit = gasLimit(*c);
        for (int a = 0; a < 3; ++a) {
            const int push = kPressurePush * (around[2 * a] - around[2 * a + 1]);   // higher behind: pushed on
            if (push) c->velocity[a] = int16_t(clampSpeed(c->velocity[a] + push, limit));
        }
    }

    void Automaton::setAmount(core::ivec3 p, int amount) {
        Cell* c = at(p);
        if (!c || materials_[c->material].kind != Kind::Gas) return;
        c->amount = uint16_t(std::clamp(amount, 1, 65535));
        touched(blockIndex(p), true);
        wake(blockIndex(p));
    }

    uint64_t Automaton::amountOf(uint8_t material) const {
        uint64_t total = 0;
        auto scratch = std::make_unique<BlockCells>();
        for (size_t i = 0; i < working_.size(); ++i) {
            const BlockCells* cells = working_[i]->cells.get();
            if (!cells) {
                decode(i, *scratch);
                cells = scratch.get();
            }
            for (const Cell& c : *cells)
                if (c.material == material) total += c.amount;
        }
        return total;
    }

    uint64_t Automaton::hash() const {
        uint64_t h = 0xcbf29ce484222325ull;
        auto add = [&h](uint64_t v) { h = (h ^ v) * 0x100000001b3ull; };
        auto scratch = std::make_unique<BlockCells>();
        for (size_t i = 0; i < working_.size(); ++i) {   // block by block; a block in the record as it gives it back
            const BlockCells* cells = working_[i]->cells.get();
            if (!cells) {
                decode(i, *scratch);
                cells = scratch.get();
            }
            for (const Cell& c : *cells) {
                add(c.material);
                add(c.state & kLife);
                for (int16_t v : c.velocity) add(uint16_t(v));
                for (uint8_t f : c.fraction) add(f);
                add(c.spare);
                add(c.amount);
            }
        }
        for (const Particle& pa : particles_) {   // in flight (D19)
            for (int a = 0; a < 3; ++a) add(uint32_t(pa.position[a])), add(uint32_t(pa.velocity[a]));
            add(pa.cell.material);
        }
        return h;
    }

    std::vector<uint64_t> Automaton::counts() const {
        std::vector<uint64_t> n(materials_.size(), 0);
        auto scratch = std::make_unique<BlockCells>();
        for (size_t i = 0; i < working_.size(); ++i) {
            const BlockCells* cells = working_[i]->cells.get();
            if (!cells) {
                decode(i, *scratch);
                cells = scratch.get();
            }
            for (const Cell& c : *cells) ++n[c.material];
        }
        for (const Particle& pa : particles_) ++n[pa.cell.material];   // in flight, still counted
        return n;
    }

    void Automaton::setReactions(std::vector<Reaction> reactions) {
        reactions_ = std::move(reactions);
        for (auto& list : rulesOf_) list.clear();
        for (size_t i = 0; i < reactions_.size(); ++i) rulesOf_[reactions_[i].material].push_back(uint16_t(i));
    }

    // A cell becomes `material` in the sweep, at rest -- swept already this tick, its life drawn as set() draws it --
    // and its block is drawn again. Within D7's reach of the cell being swept, so safe on the workers.
    int Automaton::heatOf(const Cell& c) const {
        const MaterialProps& m = materials_[c.material];
        return m.carriesHeat ? int(c.spare) : int(m.heat);
    }

    void Automaton::setHeat(core::ivec3 p, int heat) {
        Cell* c = at(p);
        if (!c || !materials_[c->material].carriesHeat) return;
        c->spare = uint8_t(std::clamp(heat, 1, 255));
        touched(blockIndex(p), true);
        wake(blockIndex(p));
    }

    void Automaton::become(core::ivec3 p, uint8_t material, int heat) {
        Cell* c = at(p);
        if (!c) return;
        noteStructure(p, c->material, material);
        *c = Cell{};
        c->material = material;
        c->state = uint8_t((tick_ & 1) << 7);
        const MaterialProps& m = materials_[material];
        if (m.kind == Kind::Liquid) c->state |= kLife;
        if (m.lifeMax > 0) {
            const uint32_t span = uint32_t(m.lifeMax - m.lifeMin) + 1;
            const uint32_t ticks = m.lifeMin + uint32_t(random(p, 91) % span);
            c->state |= uint8_t(std::clamp<uint32_t>(ticks / m.lifeTicks, 1, kLife));
        }
        if (m.carriesHeat) c->spare = uint8_t(std::clamp(heat < 0 ? int(m.heat) : heat, 1, 255));
        if (m.kind == Kind::Gas) c->amount = kAmbient;
        const size_t b = blockIndex(p);
        touched(b, true);
        working_[b]->moves.fetch_add(1, std::memory_order_relaxed);
    }

    // D14: the first of the cell's reactions whose neighbour is there and whose chance comes up (by hash), on that
    // neighbour and itself. Whether the cell itself changed (then it is done this tick).
    bool Automaton::react(core::ivec3 p) {
        static const core::ivec3 sides[6] = {{0, 1, 0}, {0, -1, 0}, {1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
        const uint8_t self = cell(p).material;
        for (uint16_t r : rulesOf_[self]) {
            const Reaction& rule = reactions_[r];
            for (int s = 0; s < 6; ++s) {
                const core::ivec3 q = p + sides[s];
                if (!inside(q) || cell(q).material != rule.meets) continue;
                const int h = std::max(heatOf(cell(p)), heatOf(cell(q)));
                const int chance = int(rule.chance) + (int(rule.hot) - int(rule.chance)) * h * h / (255 * 255);
                if (int(random(p, 101 + uint32_t(r) * 8 + uint32_t(s)) & 0xffff) >= chance) continue;
                if (rule.becomes == kDetonate) {   // D19: the explosive of the two goes off, in the serial part of the tick
                    const bool selfGoes = materials_[self].blastRadius > 0;
                    const MaterialProps& em = materials_[selfGoes ? self : rule.meets];
                    std::lock_guard<std::mutex> lock(*blastMutex_);
                    pendingBlasts_.push_back({selfGoes ? p : q, int(em.blastRadius), int(em.blastStrength)});
                    return true;
                }
                const int to = std::clamp(h + rule.heat, 1, 255);
                // D21: the fuel's amount (a liquid's: one atmosphere's), times the rule's expansion.
                auto fuel = [&](const Cell& was) { return materials_[was.material].kind == Kind::Gas ? int(was.amount) : kAmbient; };
                const int selfFuel = fuel(cell(p)), meetsFuel = fuel(cell(q));
                auto expand = [&](core::ivec3 at, int amount, uint8_t times) {
                    Cell* made = this->at(at);
                    if (times && materials_[made->material].kind == Kind::Gas) made->amount = uint16_t(std::min(amount * times, 65535));
                };
                if (rule.leaves != rule.meets) {
                    become(q, rule.leaves, to);
                    expand(q, meetsFuel, rule.expandMeets);
                }
                if (rule.becomes != self) {
                    become(p, rule.becomes, to);
                    expand(p, selfFuel, rule.expandSelf);
                    return true;
                }
                if (rule.heat > 0 && materials_[self].carriesHeat) {   // fanned
                    Cell* c = at(p);
                    c->spare = uint8_t(std::min(255, int(c->spare) + rule.heat));
                }
                return false;
            }
        }
        return false;
    }

    std::vector<Reaction> demoReactions() {
        using namespace mat;
        // Chances are ticks in 65536 (256: 1 in 256): cold, then at heat 255. The last: the heat given (+ the hotter's).
        std::vector<Reaction> r = {
            {Fire, Oxygen, 32768, 32768, Fire, Fire, 40},           // oxygen: a flame flares into it, hotter,
            {Burning, Oxygen, 32768, 32768, Burning, Fire, 40},     // and burning wood with it, hotter (fanned)
            {Lava, Oxygen, 32768, 32768, Lava, Fire, 0},
            {Fire, FuelGas, 49152, 49152, Fire, Fire, 60, 0, 4},    // fuel gas goes up in hot flame, four times its amount (D21)
            {FuelGas, Fire, 49152, 49152, Fire, Fire, 60, 4, 0},
            {Burning, FuelGas, 49152, 49152, Burning, Fire, 60, 0, 4},
            {Lava, FuelGas, 49152, 49152, Lava, Fire, 0, 0, 4},
            {Fire, Oil, 3072, 12288, Fire, Fire, 10, 0, 4},             // oil burns: lit by the fire,
            {Oil, Fire, 6144, 16384, Fire, Fire, 10, 4, 0},             // and catching from it
            {Fire, Wood, 256, 16384, Fire, Burning, -70},          // wood catches -- a cool flame seldom -- and starts cooler,
            {Burning, Water, 24000, 3000, Wood, Steam, 0},          // is put out by water (a hot fire hardly),
            {Burning, Wood, 4, 900, Burning, Burning, -30},         // spreads to the wood beside it: crawling when cool,
            {Burning, Oil, 4096, 12288, Burning, Fire, 0, 0, 4},        // fast when hot; lights oil,
            {Burning, Air, 200, 4000, Burning, Fire, -40},          // and sends up flames, cooler than it, more as it heats
            {Fire, Water, 16384, 16384, Air, Steam, 0},             // put out
            {Lava, Water, 10752, 10752, Stone, Steam, 0},           // lava and water: stone and steam
            {Lava, Oil, 8192, 8192, Lava, Fire, 0, 0, 4},
            {Gunpowder, Fire, 32768, 65535, kDetonate, Fire},       // gunpowder goes off (D19)
            {Gunpowder, Burning, 32768, 65535, kDetonate, Burning},
            {Gunpowder, Lava, 65535, 65535, kDetonate, Lava},
            {Fire, Gunpowder, 32768, 65535, kDetonate, Gunpowder},  // and from the flame's side, before it rises away
            {Burning, Gunpowder, 32768, 65535, kDetonate, Gunpowder},
            {Lava, Wood, 3328, 3328, Lava, Burning, -120},
        };
        for (uint8_t shade = 0; shade < SandShades; ++shade) r.push_back({Lava, uint8_t(Sand + shade), 256, 256, Lava, Glass});   // melts, slowly
        return r;
    }

    std::vector<MaterialProps> demoMaterials() {
        std::vector<MaterialProps> m(21);
        m[mat::Air] = {.name = "air", .kind = Kind::Empty, .density = 1};
        m[mat::Stone] = {.name = "stone", .kind = Kind::Static, .density = 100};
        for (int i = 0; i < mat::SandShades; ++i)
            m[mat::Sand + i] = {.name = "sand", .kind = Kind::Powder, .density = 16, .impactSideways = 40, .drag = 90,
                                .cohesion = 48};
        m[mat::Water] = {.name = "water", .kind = Kind::Liquid, .density = 10, .spread = 6, .impactSideways = 200,
                         .bounce = 128, .drag = 30, .cohesion = 96};
        m[mat::Oil] = {.name = "oil", .kind = Kind::Liquid, .density = 8, .spread = 4, .impactSideways = 170,
                       .bounce = 96, .drag = 26, .cohesion = 128};
        m[mat::Lava] = {.name = "lava", .kind = Kind::Liquid, .density = 25, .spread = 1, .impactSideways = 60,
                        .bounce = 30, .drag = 150, .moveEvery = 3, .cohesion = 192, .heat = 230, .emissive = true};
        m[mat::Steam] = {.name = "steam", .kind = Kind::Gas, .density = 0, .spread = 4, .drag = 40, .cohesion = 96,
                         .drift = 10, .lifeMin = 240, .lifeMax = 480, .expiresAs = mat::Water, .expiresChance = 64};
        m[mat::Fire] = {.name = "fire", .kind = Kind::Gas, .density = 0, .spread = 1, .drag = 20, .cohesion = 64,
                        .drift = 20, .lifeMin = 30, .lifeMax = 90, .carriesHeat = true, .heat = 110, .cool = 1,
                        .emissive = true, .exhaustAs = mat::Exhaust, .shades = 5};
        m[mat::Wood] = {.name = "wood", .kind = Kind::Static, .density = 100};
        m[mat::Glass] = {.name = "glass", .kind = Kind::Static, .density = 100};
        // Burning wood: still, glowing, 10-20 s; then mostly ash (light enough to float on water).
        m[mat::Burning] = {.name = "burning", .kind = Kind::Static, .density = 100, .lifeMin = 600, .lifeMax = 1200,
                           .lifeTicks = 12, .carriesHeat = true, .heat = 40, .heatRise = 1, .heatLoss = 1, .expiresAs = mat::Ash,
                           .expiresChance = 160, .emissive = true, .shades = 4};
        m[mat::Ash] = {.name = "ash", .kind = Kind::Powder, .density = 8, .impactSideways = 20, .drag = 120, .cohesion = 64};
        // Oxygen: a gas that lasts (20-25 s), drifting up and out; fire flares where it touches it (demoReactions).
        m[mat::Oxygen] = {.name = "oxygen", .kind = Kind::Gas, .density = 0, .spread = 4, .drag = 40, .cohesion = 64,
                          .drift = 12, .lifeMin = 1200, .lifeMax = 1500, .lifeTicks = 12};
        // Fuel gas: lasts 20-25 s, heavier than air (as propane: it pools, and a spark finds it); fire touching it goes up
        // in hot flame of four times its amount (demoReactions, D21).
        m[mat::FuelGas] = {.name = "fuel gas", .kind = Kind::Gas, .density = 2, .spread = 4, .drag = 40, .cohesion = 64,
                           .drift = 12, .lifeMin = 1200, .lifeMax = 1500, .lifeTicks = 12, .buoyancy = -4};
        // Exhaust (D21): what burnt fuel leaves -- heavier than air, it pools, and smothers a fire it surrounds; 10-20 s.
        m[mat::Exhaust] = {.name = "exhaust", .kind = Kind::Gas, .density = 3, .spread = 4, .drag = 40, .cohesion = 64,
                           .drift = 8, .lifeMin = 600, .lifeMax = 1200, .lifeTicks = 12, .buoyancy = -3, .smothers = true};
        // A spawner's block (the window's spawner tool): static; the window pours its material out round it.
        m[mat::Spawner] = {.name = "spawner", .kind = Kind::Static, .density = 100};
        // D19: what blasts break, and into what -- stone to rubble (a coarse powder), wood to ash, glass to sand.
        m[mat::Stone].toughness = 4, m[mat::Stone].breaksTo = mat::Rubble;
        m[mat::Wood].toughness = 2, m[mat::Wood].breaksTo = mat::Ash;
        m[mat::Burning].toughness = 2, m[mat::Burning].breaksTo = mat::Ash;
        m[mat::Glass].toughness = 1, m[mat::Glass].breaksTo = mat::Sand;
        m[mat::Rubble] = {.name = "rubble", .kind = Kind::Powder, .density = 18, .impactSideways = 30, .drag = 140, .cohesion = 32};
        // Gunpowder: a dark powder that goes off when fire, burning wood or lava touches it -- radius 3, and every grain
        // within the blast goes off with it.
        m[mat::Gunpowder] = {.name = "gunpowder", .kind = Kind::Powder, .density = 12, .impactSideways = 40, .drag = 100,
                             .cohesion = 32, .blastRadius = 3, .blastStrength = 6};
        return m;
    }

    uint8_t sandAt(core::ivec3 p) { return uint8_t(mat::Sand + mix(positionKey(p) ^ 0x5a17u) % mat::SandShades); }

} // namespace falling_sand
