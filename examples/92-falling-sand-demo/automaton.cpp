// The falling-sand automaton (docs/plans/falling-sand.md). See automaton.h.
#include "automaton.h"
#include "workers.h"

#include <algorithm>
#include <cstring>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>

// D23: the cell lookups are the sweep's innermost work (perf: canEnter and at were 40% of a busy tick, called
// rather than inlined).
#if defined(_MSC_VER)
#define SAND_INLINE __forceinline
#else
#define SAND_INLINE inline __attribute__((always_inline))
#endif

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
        for (Flags* f : {&active_, &visible_, &anyDue_[0], &anyDue_[1], &anySwept_}) *f = Flags(working_.size());
        held_.assign(working_.size(), 1);
        drawn_.assign(working_.size(), 1);
        awake_.assign(working_.size(), uint8_t(kAwakeTicks));
        for (auto* v : {&hold_, &rest_, &safe_}) v->assign(working_.size(), 0);
        wall_.material = mat::Stone;
        for (size_t m = 0; m < materials_.size() && m < 256; ++m)
            if (materials_[m].lifeMax == 0) {
                normal_[m] = normalCell(uint8_t(m), core::ivec3(0));
                plainNormal_[m] = 1;
            }
    }

    SAND_INLINE bool Automaton::inside(core::ivec3 p) const {
        return p.x >= 0 && p.y >= 0 && p.z >= 0 && p.x < size_.x && p.y < size_.y && p.z < size_.z;
    }

    // D23: the block this thread is sweeping, so a look within it (most are) goes straight to its cells.
    namespace {
        struct Sweeping {
            core::ivec3 origin{INT32_MIN / 2};
            Cell* cells = nullptr;
            WorkingBlock* block = nullptr;   // written by this thread alone while it sweeps (D7)
        };
        thread_local Sweeping tSweeping;
        // D23: what the cell being updated found, for whether it runs again: it must whatever it reads (a roll of the
        // dice, a tick it skips), and it looked sideways past its neighbours for a drop.
        thread_local bool tAgain = false, tLookedFar = false;
        // Most marks are up already (a change marks 27 cells, and so does the next one along): a look is far cheaper
        // than a locked write.
        SAND_INLINE void addBits(std::atomic<uint16_t>& row, uint16_t bits) {
            if (uint16_t(~row.load(std::memory_order_relaxed)) & bits) row.fetch_or(bits, std::memory_order_relaxed);
        }
    }

    SAND_INLINE Cell* Automaton::at(core::ivec3 p) {
        const uint32_t lx = uint32_t(p.x - tSweeping.origin.x), ly = uint32_t(p.y - tSweeping.origin.y),
                       lz = uint32_t(p.z - tSweeping.origin.z);
        if ((lx | ly | lz) < uint32_t(kBlock)) [[likely]]
            return tSweeping.cells + (lx + uint32_t(kBlock) * (ly + uint32_t(kBlock) * lz));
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
        WorkingBlock& w = *working_[b];
        w.cells = std::move(cells);
        w.summaryStale = true;
        w.mayHoldLiquid.store(true, std::memory_order_relaxed);
        // D23: until a cell has run, a liquid may be one that looks sideways for a drop if a side of it is open -- or
        // may be, in the next block (a gas runs every tick, so never needs to be). One with every side shut reads
        // only its neighbours, and runs when one changes.
        bool any = false;
        for (size_t row = 0; row < size_t(kBlock * kBlock); ++row) {
            uint16_t bits = 0;
            if (w.cells) {
                const int y = int(row / kBlock), z = int(row % kBlock);
                for (int x = 0; x < kBlock; ++x) {
                    const Cell& c = (*w.cells)[size_t(x) + kBlock * (size_t(y) + kBlock * size_t(z))];
                    const MaterialProps& m = materials_[c.material];
                    if (m.kind != Kind::Liquid) continue;
                    bool open = false;
                    for (const auto& h : kHorizontal) {
                        const int nx = x + h[0], nz = z + h[1];
                        if (nx < 0 || nz < 0 || nx >= kBlock || nz >= kBlock) { open = true; break; }
                        const MaterialProps& n = materials_[(*w.cells)[size_t(nx) + kBlock * (size_t(y) + kBlock * size_t(nz))].material];
                        if (n.kind == Kind::Empty || n.kind == Kind::Gas || (n.kind != Kind::Static && n.density < m.density)) { open = true; break; }
                    }
                    if (open) bits = uint16_t(bits | (1u << x));
                }
            }
            w.farReaders[row].store(bits, std::memory_order_relaxed);
            any = any || bits;
        }
        for (int y = 0; y < kBlock; ++y) {
            uint16_t rows = 0;
            for (int z = 0; z < kBlock; ++z)
                if (w.farReaders[size_t(y) * kBlock + size_t(z)].load(std::memory_order_relaxed)) rows = uint16_t(rows | (1u << z));
            w.farRows[size_t(y)].store(rows, std::memory_order_relaxed);
        }
        w.anyFar.store(any, std::memory_order_relaxed);
    }

    // D17. A cell as the record gives it back: at rest, not yet swept this tick; a life or heat drawn as set() draws
    // them (a block holding one is never put away, but a program's record may hold anything).
    Cell Automaton::normalCell(uint8_t material, core::ivec3 p) const {
        Cell c{};
        c.material = material;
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
        const bool own = held_[index] || !record_;
        if (own) projv::utils::readTileBlock(w.own, core::ivec3(0), tiles);
        else record_(blockCoord(uint32_t(index)), tiles);
        const core::ivec3 origin = blockCoord(uint32_t(index)) * kBlock;
        for (int i = 0; i < kBlockCells; ++i) {
            const uint16_t t = tiles[size_t(i)];
            const uint8_t material = t == 0 ? mat::Air : own ? uint8_t(t) : materialOfSlot_[size_t(t - 1)];
            cells[size_t(i)] = plainNormal_[material] ? normal_[material]
                                                      : normalCell(material, origin + core::ivec3(i % kBlock, (i / kBlock) % kBlock, i / (kBlock * kBlock)));
        }
    }

    void Automaton::makeWorking(size_t index) {
        WorkingBlock& w = *working_[index];
        if (w.cells) return;
        auto cells = std::make_unique<BlockCells>();
        decode(index, *cells);
        setCells(index, std::move(cells));
        rest_[index] = 1;
    }

    void Automaton::setRecord(RecordReader read, const std::array<uint8_t, 256>& materialOfSlot) {
        record_ = std::move(read);
        materialOfSlot_ = materialOfSlot;
    }

    size_t Automaton::workingBlocks() const {
        size_t n = 0;
        for (const Cell* cells : cellsOf_) n += cells != nullptr;
        return n;
    }

    size_t Automaton::ownBlocks() const {
        size_t n = 0;
        for (size_t i = 0; i < working_.size(); ++i) n += !cellsOf_[i] && held_[i] && !working_[i]->own.texels.empty();
        return n;
    }

    namespace {
        constexpr uint8_t kNormalKeep = 1, kNormalRedraw = 2, kNormalChanged = 4;
    }

    // D17: a block gone to sleep takes its normal form (a life or a heat stays: kNormalKeep). Its own cells only.
    uint8_t Automaton::normalise(size_t index) {
        WorkingBlock& w = *working_[index];
        uint8_t out = 0;
        for (int i = 0; i < kBlockCells; ++i) {
            Cell& c = (*w.cells)[size_t(i)];
            const MaterialProps& m = materials_[c.material];
            if (m.lifeMax > 0 || m.carriesHeat) {
                out |= kNormalKeep;
                continue;
            }
            const Cell& n = normal_[c.material];   // no life: the same everywhere
            if (std::memcmp(&c, &n, sizeof(Cell)) == 0) continue;
            if (rushing(c) != rushing(n)) out |= kNormalRedraw;
            out |= kNormalChanged;
            c = n;
        }
        return out;
    }

    // D17: working blocks asleep, with no running neighbour, go back to the record: to the program's when it has
    // drawn them (it holds them as they are), else to the automaton's own copy. Own copies of blocks drawn since are
    // dropped.
    void Automaton::putAway() {
        // D23: nor one the next tick decodes again -- within two of a block with cells due.
        const size_t n = working_.size();
        std::vector<uint8_t> soon(n), around(n);
        for (size_t i = 0; i < n; ++i) {
            soon[i] = up(anyDue_[0][i]) || up(anyDue_[1][i]);
            around[i] = awake_[i] > 0;
        }
        dilate(soon);
        dilate(soon);
        dilate(around);
        std::vector<uint32_t> going;
        for (size_t i = 0; i < n; ++i) {
            if (!cellsOf_[i]) {
                if (held_[i] && drawn_[i] && record_) {
                    working_[i]->own = projv::utils::TileTable{};
                    held_[i] = 0;
                }
                continue;
            }
            if (rest_[i] == 1 && hold_[i] == 0 && !soon[i] && !around[i]) going.push_back(uint32_t(i));
        }
        auto one = [&](size_t k) {
            const size_t i = going[k];
            WorkingBlock& w = *working_[i];
            if (drawn_[i] && record_) {
                w.own = projv::utils::TileTable{};
                held_[i] = 0;
            } else {
                projv::utils::TileBlockCells tiles;
                for (int q = 0; q < kBlockCells; ++q) tiles[size_t(q)] = (*w.cells)[size_t(q)].material;
                projv::utils::TileTableBuilder builder(kBlock);
                builder.add(core::ivec3(0), tiles);
                w.own = builder.finish();
                held_[i] = 1;
            }
            setCells(i, nullptr);
        };
        if (workers_ && going.size() > 1) workers_->forEach(going.size(), one);
        else for (size_t k = 0; k < going.size(); ++k) one(k);
    }

    const Cell& Automaton::cell(core::ivec3 p) const { return look(p); }

    SAND_INLINE const Cell& Automaton::look(core::ivec3 p) const {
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
                    const bool own = held_[b] || !record_;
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
        const MaterialProps& m = materials_[material];
        if (m.kind == Kind::Liquid) c->state |= kLife, noteLiquid(p);   // a new liquid cell is restless (settle)
        if (m.lifeMax > 0) {
            const uint32_t span = uint32_t(m.lifeMax - m.lifeMin) + 1;
            const uint32_t ticks = m.lifeMin + uint32_t(mix(positionKey(p) ^ 0x51f3u) % span);
            c->state |= uint8_t(std::clamp<uint32_t>(ticks / m.lifeTicks, 1, kLife));
        }
        for (int i = 0; i < 3; ++i) c->velocity[i] = int16_t(clampSpeed(velocity[i], kMaxSpeed));
        if (m.carriesHeat) c->spare = std::max<uint8_t>(m.heat, 1);
        if (m.kind == Kind::Gas) c->amount = kAmbient;
        const size_t b = blockIndex(p);
        touched(p, true);
        wake(b);
        visible_[b].store(0, std::memory_order_relaxed);   // outside a tick: listed now
        rest_[b] = 0;
        if (drawn_[b]) {
            drawn_[b] = 0;
            changed_.push_back(uint32_t(b));
        }
    }

    void Automaton::touched(core::ivec3 p, bool visible, bool material) {
        if (!inside(p)) return;
        const size_t own = blockIndex(p);
        raise(active_[own]);
        if (visible) raise(visible_[own]);
        // D18: the summaries that read it -- its block's, and a neighbour's whose one-cell shell it is in.
        const core::ivec3 inBlock = p & (kBlock - 1);
        if (((inBlock + 1) & (kBlock - 1)).x > 1 && ((inBlock + 1) & (kBlock - 1)).y > 1 && ((inBlock + 1) & (kBlock - 1)).z > 1) {
            std::atomic<bool>& s = working_[own]->summaryStale;
            if (!s.load(std::memory_order_relaxed)) s.store(true, std::memory_order_relaxed);
        } else {
            const core::ivec3 lo = glm::max(p - 1, core::ivec3(0)) >> 4, hi = glm::min(p + 1, size_ - 1) >> 4;
            for (int bz = lo.z; bz <= hi.z; ++bz)
                for (int by = lo.y; by <= hi.y; ++by)
                    for (int bx = lo.x; bx <= hi.x; ++bx) {
                        std::atomic<bool>& s = working_[size_t(bx) + size_t(blocks_.x) * (size_t(by) + size_t(blocks_.y) * size_t(bz))]->summaryStale;
                        if (!s.load(std::memory_order_relaxed)) s.store(true, std::memory_order_relaxed);
                    }
        }
        // D23: what reads it runs -- the 26 round it; and, if what is there changed, a liquid or gas within 8 sideways
        // (and 1 up or down) that last looked sideways for a drop. All 27 within the block being swept (most often):
        // its thread alone writes its marks, and it runs now.
        const core::ivec3 l = p - tSweeping.origin;
        if (tSweeping.block && l.x >= 1 && l.y >= 1 && l.z >= 1 && l.x <= kBlock - 2 && l.y <= kBlock - 2 && l.z <= kBlock - 2) {
            WorkingBlock& s = *tSweeping.block;
            const int now = int(tick_ & 1), next = now ^ 1;
            const uint16_t bits = uint16_t(7u << (l.x - 1));
            for (int dz = -1; dz <= 1; ++dz)
                for (int dy = -1; dy <= 1; ++dy) {
                    const size_t row = size_t(l.y + dy) * kBlock + size_t(l.z + dz);
                    for (int t : {now, next}) s.due[t][row].store(uint16_t(s.due[t][row].load(std::memory_order_relaxed) | bits), std::memory_order_relaxed);
                }
            raise(anyDue_[now][own]);
            raise(anyDue_[next][own]);
        } else
            for (int dz = -1; dz <= 1; ++dz)
                for (int dy = -1; dy <= 1; ++dy) markRow(p + core::ivec3(-1, dy, dz), p.x + 1);
        if (!material) return;
        // The far readers: by block, only the rows that hold one.
        const core::ivec3 lo = glm::max(p - core::ivec3(8, 1, 8), core::ivec3(0)), hi = glm::min(p + core::ivec3(8, 1, 8), size_ - 1);
        const int now = int(tick_ & 1), next = int((tick_ & 1) ^ (tickRunning_ ? 1u : 0u));
        for (int bz = lo.z >> 4; bz <= hi.z >> 4; ++bz)
            for (int by = lo.y >> 4; by <= hi.y >> 4; ++by)
                for (int bx = lo.x >> 4; bx <= hi.x >> 4; ++bx) {
                    const size_t bi = size_t(bx) + size_t(blocks_.x) * (size_t(by) + size_t(blocks_.y) * size_t(bz));
                    WorkingBlock& b = *working_[bi];
                    if (!b.anyFar.load(std::memory_order_relaxed)) continue;
                    const int x0 = std::max(lo.x - (bx << 4), 0), x1 = std::min(hi.x - (bx << 4), kBlock - 1);
                    const int y0 = std::max(lo.y - (by << 4), 0), y1 = std::min(hi.y - (by << 4), kBlock - 1);
                    const int z0 = std::max(lo.z - (bz << 4), 0), z1 = std::min(hi.z - (bz << 4), kBlock - 1);
                    const uint16_t xs = uint16_t(((1u << (x1 - x0 + 1)) - 1u) << x0), zs = uint16_t(((1u << (z1 - z0 + 1)) - 1u) << z0);
                    const bool alsoNow = inTick_ && ((bx & 1) | (by & 1) << 1 | (bz & 1) << 2) >= phaseNow_ && safe_[bi];
                    for (int y = y0; y <= y1; ++y) {
                        unsigned zMask = b.farRows[size_t(y)].load(std::memory_order_relaxed) & zs;
                        while (zMask) {
                            const int z = std::countr_zero(zMask);
                            zMask &= zMask - 1;
                            const size_t row = size_t(y) * kBlock + size_t(z);
                            const uint16_t bits = uint16_t(b.farReaders[row].load(std::memory_order_relaxed) & xs);
                            if (!bits) continue;
                            addBits(b.due[next][row], bits);
                            raise(anyDue_[next][bi]);
                            if (alsoNow) {
                                addBits(b.due[now][row], bits);
                                raise(anyDue_[now][bi]);
                            }
                        }
                    }
                }
    }

    void Automaton::markRow(core::ivec3 cell, int x1) {
        if (cell.y < 0 || cell.z < 0 || cell.y >= size_.y || cell.z >= size_.z) return;
        int x = std::max(cell.x, 0);
        x1 = std::min(x1, size_.x - 1);
        const size_t row = size_t(cell.y & (kBlock - 1)) * kBlock + size_t(cell.z & (kBlock - 1));
        const int next = int((tick_ & 1) ^ (tickRunning_ ? 1u : 0u)), now = int(tick_ & 1);
        while (x <= x1) {
            const int bx = x >> 4, l0 = x & (kBlock - 1), l1 = std::min(kBlock - 1, x1 - (bx << 4));
            const uint16_t bits = uint16_t(((1u << (l1 - l0 + 1)) - 1u) << l0);
            x = (bx + 1) << 4;
            const size_t bi = size_t(bx) + size_t(blocks_.x) * (size_t(cell.y >> 4) + size_t(blocks_.y) * size_t(cell.z >> 4));
            WorkingBlock& w = *working_[bi];
            addBits(w.due[next][row], bits);
            raise(anyDue_[next][bi]);
            const int phase = (bx & 1) | ((cell.y >> 4) & 1) << 1 | ((cell.z >> 4) & 1) << 2;
            if (inTick_ && phase >= phaseNow_ && safe_[bi]) {   // later in this tick's order: it runs now, as with every cell run
                addBits(w.due[now][row], bits);
                raise(anyDue_[now][bi]);
            }
        }
    }

    void Automaton::markSelf(core::ivec3 p) {
        const size_t b = blockIndex(p);
        const int next = int((tick_ & 1) ^ (tickRunning_ ? 1u : 0u));
        WorkingBlock& w = *working_[b];
        w.due[next][size_t(p.y & (kBlock - 1)) * kBlock + size_t(p.z & (kBlock - 1))].fetch_or(
            uint16_t(1u << (p.x & (kBlock - 1))), std::memory_order_relaxed);
        raise(anyDue_[next][b]);
    }

    bool Automaton::isSwept(core::ivec3 p) const {
        const WorkingBlock& w = *working_[blockIndex(p)];
        return (w.swept[size_t(p.y & (kBlock - 1)) * kBlock + size_t(p.z & (kBlock - 1))].load(std::memory_order_relaxed) >>
                (p.x & (kBlock - 1))) & 1u;
    }

    void Automaton::setSwept(core::ivec3 p) {
        const size_t b = blockIndex(p);
        WorkingBlock& w = *working_[b];
        w.swept[size_t(p.y & (kBlock - 1)) * kBlock + size_t(p.z & (kBlock - 1))].fetch_or(uint16_t(1u << (p.x & (kBlock - 1))),
                                                                                           std::memory_order_relaxed);
        raise(anySwept_[b]);
    }

    void Automaton::setFar(core::ivec3 p, bool on) {
        WorkingBlock& w = *working_[blockIndex(p)];
        auto& row = w.farReaders[size_t(p.y & (kBlock - 1)) * kBlock + size_t(p.z & (kBlock - 1))];
        const uint16_t bit = uint16_t(1u << (p.x & (kBlock - 1)));
        // Set only by the block's own sweep; cleared by moves in its neighbours' too, but never while it sets (D7).
        auto& rows = w.farRows[size_t(p.y & (kBlock - 1))];
        const uint16_t zBit = uint16_t(1u << (p.z & (kBlock - 1)));
        if (on) {
            if (row.load(std::memory_order_relaxed) & bit) return;
            row.fetch_or(bit, std::memory_order_relaxed);
            if (!(rows.load(std::memory_order_relaxed) & zBit)) rows.fetch_or(zBit, std::memory_order_relaxed);
            if (!w.anyFar.load(std::memory_order_relaxed)) w.anyFar.store(true, std::memory_order_relaxed);
        } else if (row.load(std::memory_order_relaxed) & bit) {
            if ((row.fetch_and(uint16_t(~bit), std::memory_order_relaxed) & uint16_t(~bit)) == 0) rows.fetch_and(uint16_t(~zBit), std::memory_order_relaxed);
        }
    }

    void Automaton::noteLiquid(core::ivec3 p) {
        WorkingBlock& w = *working_[blockIndex(p)];
        if (!w.mayHoldLiquid.load(std::memory_order_relaxed)) w.mayHoldLiquid.store(true, std::memory_order_relaxed);
    }

    void Automaton::touchedBlock(size_t block, bool visible) {
        raise(active_[block]);
        if (visible) raise(visible_[block]);
        const core::ivec3 o = blockCoord(uint32_t(block)) * kBlock;
        for (int y = 0; y < kBlock; ++y)
            for (int z = 0; z < kBlock; ++z) markRow(o + core::ivec3(0, y, z), o.x + kBlock - 1);
    }

    void Automaton::wake(size_t block) {
        const core::ivec3 b = blockCoord(uint32_t(block));
        for (int z = std::max(0, b.z - 1); z <= std::min(blocks_.z - 1, b.z + 1); ++z)
            for (int y = std::max(0, b.y - 1); y <= std::min(blocks_.y - 1, b.y + 1); ++y)
                for (int x = std::max(0, b.x - 1); x <= std::min(blocks_.x - 1, b.x + 1); ++x)
                    awake_[size_t(x) + size_t(blocks_.x) * (size_t(y) + size_t(blocks_.y) * size_t(z))] = uint8_t(kAwakeTicks);
    }

    // An axis at a time: the 26 round each block in three passes, whatever is in the mask.
    void Automaton::dilate(std::vector<uint8_t>& mask) const {
        std::vector<uint8_t> from(mask.size());
        const size_t strides[3] = {1, size_t(blocks_.x), size_t(blocks_.x) * size_t(blocks_.y)};
        for (int axis = 0; axis < 3; ++axis) {
            from = mask;
            const size_t step = strides[axis], length = step * size_t(blocks_[axis]);   // `length`: a line of slabs along the axis
            for (size_t line = 0; line < mask.size(); line += length) {
                uint8_t* out = mask.data() + line;
                const uint8_t* in = from.data() + line;
                for (size_t k = step; k < length; ++k) out[k] |= in[k - step];
                for (size_t k = 0; k + step < length; ++k) out[k] |= in[k + step];
            }
        }
    }

    std::vector<uint8_t> Automaton::awakeMask() const {
        std::vector<uint8_t> out(working_.size());
        for (size_t i = 0; i < working_.size(); ++i) out[i] = awake_[i] > 0;
        return out;
    }

    size_t Automaton::awakeBlocks() const {
        size_t n = 0;
        for (uint8_t ticks : awake_) n += ticks > 0;
        return n;
    }

    std::vector<uint32_t> Automaton::takeChanged(size_t max) {
        const size_t n = std::min(max, changed_.size());
        std::vector<uint32_t> taken(changed_.begin(), changed_.begin() + std::ptrdiff_t(n));
        changed_.erase(changed_.begin(), changed_.begin() + std::ptrdiff_t(n));
        for (uint32_t b : taken) drawn_[b] = 1;
        return taken;
    }

    void Automaton::markAllChanged() {
        for (size_t i = 0; i < working_.size(); ++i)
            if (drawn_[i]) {
                drawn_[i] = 0;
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

    SAND_INLINE bool Automaton::canEnter(const Cell& mover, core::ivec3 target) const {
        if (!inside(target)) return false;
        const Cell& t = look(target);
        const MaterialProps &tm = materials_[t.material], &me = materials_[mover.material];
        if (tm.kind == Kind::Empty) return true;
        if (tm.kind == Kind::Static) return false;
        // D21: compressed gas and a liquid or powder do not pass through each other: the gas pushes (a plug of water
        // in a pipe), rather than bubbling through.
        const Kind mk = me.kind;
        if ((tm.kind == Kind::Gas && t.amount > kAmbient + 8 && (mk == Kind::Liquid || mk == Kind::Powder)) ||
            (mk == Kind::Gas && mover.amount > kAmbient + 8 && (tm.kind == Kind::Liquid || tm.kind == Kind::Powder)))
            return false;
        return tm.density < me.density;
    }

    // Whether the cell ahead (dirY: -1 below, +1 above) stops `mover`: it cannot enter it, and it is not a cell
    // still to be swept this tick that is itself moving away the same way (a falling column at a block seam).
    bool Automaton::restsOn(const Cell& mover, core::ivec3 ahead, int dirY) const {
        if (canEnter(mover, ahead)) return false;
        if (!inside(ahead)) return true;
        const Cell& a = look(ahead);
        const Kind ak = materials_[a.material].kind;
        if (ak == Kind::Static || ak == Kind::Empty) return true;
        const bool unswept = !isSwept(ahead);
        const bool sameWay = dirY < 0 ? a.velocity[1] < 0 : a.velocity[1] > 0;
        return !(unswept && sameWay);
    }

    // Moves the cell at p to target: into air, or swapping with the lighter cell there, which counts as swept.
    bool Automaton::move(core::ivec3& p, core::ivec3 target) {
        Cell* from = at(p);
        Cell* to = at(target);
        const Cell displaced = *to;
        if (materials_[from->material].kind == Kind::Liquid || materials_[displaced.material].kind == Kind::Liquid) {
            noteLiquid(p);   // D18: either block may hold liquid now
            noteLiquid(target);
        }
        *to = *from;
        *from = displaced;
        setSwept(p);   // D23: by place -- the mover, swept, is at target; what it displaced, at p
        setSwept(target);
        setFar(p, false);   // what is at either now runs next tick (touched), and finds out again
        setFar(target, false);
        // A liquid pushed aside (sand sinking through it) is restless again, as one that falls is: it regroups
        // where it was put rather than standing alone (a settled pool's cells have spent their restlessness).
        if (materials_[from->material].kind == Kind::Liquid) from->state |= kLife;
        touched(p, true);
        touched(target, true);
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
            const Cell& o = look(p + s);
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
        if (look(from + core::ivec3(0, 1, 0)).material == c.material) return true;
        if (look(target + core::ivec3(0, -1, 0)).material == c.material) return true;
        for (const auto& h : kHorizontal) {
            const core::ivec3 q = target + core::ivec3(h[0], 0, h[1]);
            if (q != from && look(q).material == c.material) return true;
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
            if (!canEnter(c, next)) continue;
            tLookedFar = true;   // D23: it reads past its neighbours now
            if (!cohesive(c, p, next)) continue;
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
                for (const auto& h : kHorizontal) n += look(q + core::ivec3(h[0], 0, h[1])).material == c.material;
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
        Cell* c = at(p);   // not swept yet this tick, and now it is (sweepBlock)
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
                const Cell& now = a.look(p);
                // A gas's amount is read as its material is (whether a liquid may enter it).
                const bool sameMaterial = now.material == before.material && now.amount == before.amount;
                bool same = sameMaterial && !((now.state ^ before.state) & kLife) &&
                            (!a.materials_[now.material].carriesHeat || now.spare == before.spare);
                for (int i = 0; i < 3; ++i)
                    same = same && now.velocity[i] == before.velocity[i] && now.fraction[i] == before.fraction[i];
                if (!same) {
                    a.touched(p, now.material != before.material || a.rushing(now) != a.rushing(before) ||
                                     a.shade(now, p) != a.shade(before, p),
                              !sameMaterial);
                    return;
                }
                // D23: it did nothing, and does nothing again until something it reads changes -- unless it moves on
                // its own (a velocity, a gas's drift) or rolled dice.
                const Kind k = a.materials_[now.material].kind;
                if (tAgain || k == Kind::Gas || now.velocity[0] != 0 || now.velocity[1] != 0 || now.velocity[2] != 0)
                    a.markSelf(p);
                if (k == Kind::Liquid) a.setFar(p, tLookedFar);
            }
        } still{*this, p, before};
        tAgain = tLookedFar = false;

        if (reactionsOn_ && !rulesOf_[c->material].empty() && react(p)) return;   // D14
        if (m.lifeMax > 0) touched(p, false, false);   // its life counts down, perhaps slower than sleep comes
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
                const uint8_t n = look(p + s).material;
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
        if (m.moveEvery > 1 && tick_ % m.moveEvery != 0) {
            tAgain = true;
            return;
        }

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
            for (const auto& h : kHorizontal) n += look(q + core::ivec3(h[0], 0, h[1])).material == c.material;
            return n;
        };
        if (look(p + core::ivec3(0, 1, 0)).material == 0 && look(p - core::ivec3(0, 1, 0)).material == c.material &&
            likeAround(p) <= 1) {
            c = Cell{};
            touched(p, true);
            working_[blockIndex(p)]->moves.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void Automaton::sweepBlock(core::ivec3 block) {
        // x and z order flipped tick by tick, so nothing drifts one way (D7).
        const bool flipX = (tick_ & 1) != 0, flipZ = (tick_ & 2) != 0;
        const core::ivec3 origin = block * kBlock;
        const size_t index = size_t(block.x) + size_t(blocks_.x) * (size_t(block.y) + size_t(blocks_.y) * size_t(block.z));
        WorkingBlock& working = *working_[index];
        struct Within {   // D23: looks within this block go straight to its cells (at())
            Within(core::ivec3 o, Cell* c, WorkingBlock* w) { tSweeping = {o, c, w}; }
            ~Within() { tSweeping = {}; }
        } within(origin, working.cells->data(), &working);
        uint64_t byKind[5] = {};
        // D23: the cells due (all of them, sleep off), in D7's order; due bits are read as it goes, since a cell that
        // changes marks those after it in the order. Falling cells (and heavy gases, D21) bottom up; then the rising
        // gases top down, as a second scan would have met them (by row, then the scan's order within it). A cell
        // swept already (moved here, displaced, made) is passed by. A static cell with no life and no reactions
        // does nothing, and is passed by without update().
        const int now = int(tick_ & 1);
        auto& due = working.due[now];
        auto& swept = working.swept;
        const bool all = !sleep_;
        BlockCells& cells = *working.cells;
        auto run = [&](int x, int y, int z, size_t row, bool gasPass) {
            const uint16_t bit = uint16_t(1u << x);
            const Cell& c = cells[size_t(x + kBlock * (y + kBlock * z))];
            if (c.material == mat::Air || rises(c.material) != gasPass) return;
            const MaterialProps& m = materials_[c.material];
            ++byKind[int(m.kind)];
            if (m.kind == Kind::Static && m.lifeMax == 0 && (!reactionsOn_ || rulesOf_[c.material].empty())) return;
            swept[row].fetch_or(bit, std::memory_order_relaxed);
            raise(anySwept_[index]);
            update(origin + core::ivec3(x, y, z));
        };
        for (int pass = 0; pass < 2; ++pass)
            for (int yi = 0; yi < kBlock; ++yi) {
                const int y = pass == 0 ? yi : kBlock - 1 - yi;
                for (int zi = 0; zi < kBlock; ++zi) {
                    const int z = flipZ ? kBlock - 1 - zi : zi;
                    const size_t row = size_t(y) * kBlock + size_t(z);
                    if (!all && due[row].load(std::memory_order_relaxed) == 0) continue;
                    // The next cell due and not swept, in the row's order, looked up afresh after each: what it
                    // changed may be due now.
                    for (uint32_t ahead = 0xffff;;) {
                        const uint32_t bits = (all ? 0xffffu : uint32_t(due[row].load(std::memory_order_relaxed))) & ahead &
                                              ~uint32_t(swept[row].load(std::memory_order_relaxed));
                        if (!bits) break;
                        const int x = flipX ? std::bit_width(bits) - 1 : std::countr_zero(bits);
                        ahead &= flipX ? (1u << x) - 1u : ~((2u << x) - 1u);
                        run(x, y, z, row, pass == 1);
                    }
                }
            }
        for (int k = 0; k < 5; ++k)
            if (byKind[k]) (*updatedByKind_)[size_t(k)].fetch_add(byKind[k], std::memory_order_relaxed);
    }

    void Automaton::tick() {
        using TickClock = std::chrono::steady_clock;
        auto since = [](TickClock::time_point t) { return std::chrono::duration<double, std::milli>(TickClock::now() - t).count(); };
        const auto tickStart = TickClock::now();
        stats_.blocksRun = 0;
        for (int k = 0; k < 5; ++k) stats_.updated[k] = (*updatedByKind_)[size_t(k)].exchange(0);   // the last tick's
        for (auto& flag : active_) flag.store(0, std::memory_order_relaxed);
        tickRunning_ = true;
        const int now = int(tick_ & 1);
        // D23: the blocks with cells due run; a block a cell's change reaches during the tick runs too, in its phase.
        std::vector<uint8_t> runs(working_.size());
        for (size_t i = 0; i < working_.size(); ++i) runs[i] = !sleep_ || up(anyDue_[now][i]);
        // D17: every block within two of a running block is a working block, decoded from the record on the workers:
        // those a move reaches (its 26 neighbours: a move reaches half a block), and theirs, so a neighbour a change
        // reaches can run in the same tick.
        {
            std::vector<uint8_t>& needed = runs;
            dilate(needed);
            dilate(needed);
            const auto decodeStart = std::chrono::steady_clock::now();
            std::vector<size_t> wake;
            for (size_t i = 0; i < working_.size(); ++i)
                if (needed[i] && !cellsOf_[i]) wake.push_back(i);
            auto one = [&](size_t k) {
                makeWorking(wake[k]);
                hold_[wake[k]] = 120;
            };
            if (workers_ && wake.size() > 1) workers_->forEach(wake.size(), one);
            else for (size_t k = 0; k < wake.size(); ++k) one(k);
            stats_.decoded = wake.size();
            stats_.decodeMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - decodeStart).count();
        }
        // D23: a block may run in this tick when all it reaches is working.
        {
            std::vector<uint8_t> absent(working_.size());
            for (size_t i = 0; i < working_.size(); ++i) absent[i] = cellsOf_[i] == nullptr;
            dilate(absent);
            for (size_t i = 0; i < working_.size(); ++i) safe_[i] = !absent[i];
        }
        stats_.startMs = since(tickStart);
        const auto phasesStart = TickClock::now();
        inTick_ = true;
        // D7's eight phases, by the parity of the block coordinates. Within one, no two blocks are nearer than a
        // block apart and nothing reaches past half a block, so they run on any thread, in any order.
        std::vector<core::ivec3> phaseBlocks;
        for (int phase = 0; phase < 8; ++phase) {
            phaseNow_ = phase;
            phaseBlocks.clear();
            for (int z = phase >> 2 & 1; z < blocks_.z; z += 2)
                for (int y = phase >> 1 & 1; y < blocks_.y; y += 2)
                    for (int x = phase & 1; x < blocks_.x; x += 2) {
                        const size_t i = size_t(x) + size_t(blocks_.x) * (size_t(y) + size_t(blocks_.y) * size_t(z));
                        if (safe_[i] && (!sleep_ || up(anyDue_[now][i]))) phaseBlocks.push_back(core::ivec3(x, y, z));
                    }
            stats_.blocksRun += phaseBlocks.size();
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
        phaseNow_ = 8;
        stats_.phasesMs = since(phasesStart);
        const auto afterStart = TickClock::now();
        applyBlasts();   // D19, then what is in flight
        stepParticles();
        if (pressureOn_ && tick_ % kPressureEvery == 0) pressure();   // D18, before what changed is counted
        // D5: what changed wakes itself and its neighbours; the rest count down to sleep. What changed visibly is
        // listed for drawing, in block order.
        stats_.afterMs = since(afterStart);
        const auto wakeStart = TickClock::now();
        std::vector<uint8_t> stirred(working_.size());   // what changed, and the 26 round it
        for (size_t i = 0; i < working_.size(); ++i) {
            awake_[i] = uint8_t(awake_[i] - (awake_[i] > 0));
            hold_[i] = uint8_t(hold_[i] - (hold_[i] > 0));
            stirred[i] = up(active_[i]);
        }
        dilate(stirred);
        for (size_t i = 0; i < working_.size(); ++i)
            if (stirred[i]) awake_[i] = uint8_t(kAwakeTicks);
        moved_ = 0;
        std::vector<uint32_t> marked;
        for (size_t i = 0; i < working_.size(); ++i) {
            if (up(active_[i])) {
                moved_ += working_[i]->moves.exchange(0);
                active_[i].store(0, std::memory_order_relaxed);
            }
            if (up(anyDue_[now][i]) || up(anySwept_[i])) marked.push_back(uint32_t(i));
            if (up(visible_[i])) {
                visible_[i].store(0, std::memory_order_relaxed);
                if (drawn_[i]) {
                    drawn_[i] = 0;
                    changed_.push_back(uint32_t(i));
                }
            }
        }
        // D23: this tick's due and swept cells are done with.
        auto clear = [&](size_t k) {
            const size_t i = marked[k];
            for (auto& row : working_[i]->due[now]) row.store(0, std::memory_order_relaxed);
            for (auto& row : working_[i]->swept) row.store(0, std::memory_order_relaxed);
            anyDue_[now][i].store(0, std::memory_order_relaxed);
            anySwept_[i].store(0, std::memory_order_relaxed);
        };
        if (workers_ && marked.size() > 64) workers_->forEach(marked.size(), clear);
        else for (size_t k = 0; k < marked.size(); ++k) clear(k);
        // D17: a block that has gone to sleep takes its normal form -- with sleep on or off alike, so they agree --
        // and, with sleep on, goes back to the record once nothing near it runs.
        stats_.wakeMs = since(wakeStart);
        const auto normaliseStart = std::chrono::steady_clock::now();
        {
            std::vector<size_t> sleeping;
            for (size_t i = 0; i < working_.size(); ++i) {
                if (awake_[i] > 0) rest_[i] = 0;
                else if (rest_[i] == 0 && cellsOf_[i]) sleeping.push_back(i);
            }
            std::vector<uint8_t> result(sleeping.size());
            auto one = [&](size_t k) { result[k] = normalise(sleeping[k]); };
            if (workers_ && sleeping.size() > 1) workers_->forEach(sleeping.size(), one);
            else for (size_t k = 0; k < sleeping.size(); ++k) one(k);
            for (size_t k = 0; k < sleeping.size(); ++k) {   // in block order
                const size_t i = sleeping[k];
                rest_[i] = (result[k] & kNormalKeep) ? 2 : 1;
                if ((result[k] & kNormalRedraw) && drawn_[i]) {
                    drawn_[i] = 0;
                    changed_.push_back(uint32_t(i));
                }
                if (result[k] & kNormalChanged) {   // D18: what a summary reads, in it or beside it
                    const core::ivec3 b = blockCoord(uint32_t(i));
                    for (int z = std::max(0, b.z - 1); z <= std::min(blocks_.z - 1, b.z + 1); ++z)
                        for (int y = std::max(0, b.y - 1); y <= std::min(blocks_.y - 1, b.y + 1); ++y)
                            for (int x = std::max(0, b.x - 1); x <= std::min(blocks_.x - 1, b.x + 1); ++x)
                                working_[size_t(x) + size_t(blocks_.x) * (size_t(y) + size_t(blocks_.y) * size_t(z))]->summaryStale = true;
                }
            }
        }
        const auto putAwayStart = std::chrono::steady_clock::now();
        const size_t before = workingBlocks();
        if (sleep_) putAway();
        stats_.putAway = before - workingBlocks();
        stats_.normaliseMs = std::chrono::duration<double, std::milli>(putAwayStart - normaliseStart).count();
        stats_.putAwayMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - putAwayStart).count();
        ++tick_;
        tickRunning_ = false;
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
        // The first kPressureMoves tops (highest first) and openings (lowest first, one a cell), in order: all a pass
        // takes. A partial sort; an opening is in the list at most once a side, so 6 times as many hold enough.
        template <typename V, typename Linear> void firstTops(V& tops, const Linear& linear) {
            const size_t n = std::min(tops.size(), size_t(kPressureMoves));
            std::partial_sort(tops.begin(), tops.begin() + ptrdiff_t(n), tops.end(), [&](const auto& a, const auto& b) {
                return a.height != b.height ? a.height > b.height : linear(a.at) < linear(b.at);
            });
            tops.resize(n);
        }
        template <typename V, typename Linear> void firstOpenings(V& opens, const Linear& linear) {
            const size_t n = std::min(opens.size(), size_t(6 * kPressureMoves));
            std::partial_sort(opens.begin(), opens.begin() + ptrdiff_t(n), opens.end(), [&](const auto& a, const auto& b) {
                return a.at.y != b.at.y ? a.at.y < b.at.y : linear(a.at) != linear(b.at) ? linear(a.at) < linear(b.at) : linear(a.away) < linear(b.away);
            });
            opens.resize(n);
            opens.erase(std::unique(opens.begin(), opens.end(), [](const auto& a, const auto& b) { return a.at == b.at; }), opens.end());
            if (opens.size() > size_t(kPressureMoves)) opens.resize(size_t(kPressureMoves));
        }
        size_t faceIndex(int f, core::ivec3 l) {
            const int axis = f / 2;
            const int u = axis == 0 ? l.y : l.x, v = axis == 2 ? l.y : l.z;
            return size_t(f) * kBlock * kBlock + size_t(u) + kBlock * size_t(v);
        }
    }

    // By rows of 16 cells as bits: a cell's six neighbours are shifts and other rows, so what is inside a body costs a
    // few words a row, and only its surface is looked at cell by cell. A row's runs of one resting liquid are joined to
    // those they touch in the rows under and behind it; a piece is what is joined, numbered by its first cell.
    template <typename Peek> void Automaton::summarise(size_t index, const Peek& peek, LiquidSummary& out) const {
        out.valid = true;
        out.anyLiquid = false;
        out.pieces.clear();
        const core::ivec3 origin = blockCoord(uint32_t(index)) * kBlock;
        auto linear = [&](core::ivec3 p) { return size_t(p.x) + size_t(size_.x) * (size_t(p.y) + size_t(size_.y) * size_t(p.z)); };
        // Each row (y, z), with a cell more on every side: bit x + 1. `open`: air. `floor`: neither air nor gas.
        // `press`: compressed gas (D21). The shell is filled in only where the block's own liquid looks at it.
        struct Rows {
            uint32_t open[kBlock + 2][kBlock + 2], floor[kBlock + 2][kBlock + 2], press[kBlock + 2][kBlock + 2];
        } rows;
        uint16_t rest[kBlock][kBlock];
        const Cell* own = &peek(origin);   // a block's cells lie together
        uint32_t anyRest = 0, anyPress = 0;
        for (int z = 0; z < kBlock; ++z)
            for (int y = 0; y < kBlock; ++y) {
                const Cell* row = own + kBlock * (y + kBlock * z);
                uint32_t open = 0, floor = 0, press = 0, resting = 0;
                for (int x = 0; x < kBlock; ++x) {
                    const Cell& cell = row[x];
                    const Kind k = materials_[cell.material].kind;
                    open |= uint32_t(k == Kind::Empty) << x;
                    floor |= uint32_t(k != Kind::Empty && k != Kind::Gas) << x;
                    press |= uint32_t(k == Kind::Gas && cell.amount > kAmbient + 8) << x;
                    out.anyLiquid = out.anyLiquid || k == Kind::Liquid;
                    resting |= uint32_t(this->resting(cell)) << x;
                }
                rows.open[z + 1][y + 1] = open << 1;
                rows.floor[z + 1][y + 1] = floor << 1;
                rows.press[z + 1][y + 1] = press << 1;
                rest[z][y] = uint16_t(resting);
                anyRest |= resting;
                anyPress |= press;
            }
        out.face.fill(0);
        if (!anyRest) return;
        auto shell = [&](core::ivec3 l) {   // one cell of the shell
            const Cell& c = peek(origin + l);
            const Kind k = materials_[c.material].kind;
            const uint32_t bit = 1u << (l.x + 1);
            uint32_t &open = rows.open[l.z + 1][l.y + 1], &floor = rows.floor[l.z + 1][l.y + 1], &press = rows.press[l.z + 1][l.y + 1];
            open = k == Kind::Empty ? open | bit : open & ~bit;
            floor = k != Kind::Empty && k != Kind::Gas ? floor | bit : floor & ~bit;
            const bool pressed = k == Kind::Gas && c.amount > kAmbient + 8;
            press = pressed ? press | bit : press & ~bit;
            anyPress |= pressed;
            return k == Kind::Empty;
        };
        for (int k = 0; k < kBlock + 2; ++k)
            for (int e : {0, kBlock + 1})
                for (auto* r : {&rows.open, &rows.floor, &rows.press}) (*r)[k][e] = (*r)[e][k] = 0;
        for (int u = 0; u < kBlock; ++u)
            for (int x = 0; x < kBlock; ++x) {
                const uint32_t bit = 1u << x;
                if (rest[u][0] & bit) shell({x, -1, u});
                if (rest[u][kBlock - 1] & bit) shell({x, kBlock, u});
                // Beside the block; and under that, where it is air, for whether it is an opening.
                if ((rest[0][u] & bit) && shell({x, u, -1}) && u == 0) shell({x, -1, -1});
                if ((rest[kBlock - 1][u] & bit) && shell({x, u, kBlock}) && u == 0) shell({x, -1, kBlock});
            }
        for (int z = 0; z < kBlock; ++z)
            for (int y = 0; y < kBlock; ++y) {
                if ((rest[z][y] & 1u) && shell({-1, y, z}) && y == 0) shell({-1, -1, z});
                if ((rest[z][y] >> (kBlock - 1)) && shell({kBlock, y, z}) && y == 0) shell({kBlock, -1, z});
            }
        // What is under an opening, where no liquid looked at it: under the block, for one in its lowest layer; and in
        // the shell beside it.
        for (int z = 0; z < kBlock; ++z) {
            uint32_t need = uint32_t(rest[z][0]) << 1 | uint32_t(rest[z][0]) >> 1;
            if (z > 0) need |= rest[z - 1][0];
            if (z < kBlock - 1) need |= rest[z + 1][0];
            need &= (rows.open[z + 1][1] >> 1) & 0xffffu;
            for (; need; need &= need - 1) shell({std::countr_zero(need), -1, z});
        }
        for (int z = 0; z < kBlock; ++z)
            for (int y = 1; y < kBlock; ++y) {
                if ((rest[z][y] & 1u) && !(rest[z][y - 1] & 1u) && (rows.open[z + 1][y + 1] & 1u)) shell({-1, y - 1, z});
                if ((rest[z][y] >> (kBlock - 1)) && !(rest[z][y - 1] >> (kBlock - 1)) && (rows.open[z + 1][y + 1] >> (kBlock + 1) & 1u))
                    shell({kBlock, y - 1, z});
            }
        for (int e : {0, kBlock - 1})
            for (int y = 1; y < kBlock; ++y) {
                const int s = e == 0 ? -1 : kBlock;
                uint32_t need = rest[e][y] & ~rest[e][y - 1] & (rows.open[s + 1][y + 1] >> 1) & 0xffffu;
                for (; need; need &= need - 1) shell({std::countr_zero(need), y - 1, s});
            }
        // The runs, in scan order, joined to those they touch.
        struct Run {
            uint16_t bits;
            uint8_t y, z, material;
            uint16_t parent;
        };
        std::array<Run, kBlock * kBlock * kBlock> runs;
        std::array<uint16_t, kBlock * kBlock + 1> first;   // by row: its first run
        size_t count = 0;
        auto find = [&](size_t r) {
            while (runs[r].parent != r) r = runs[r].parent = runs[runs[r].parent].parent;
            return r;
        };
        for (int z = 0; z < kBlock; ++z)
            for (int y = 0; y < kBlock; ++y) {
                const size_t row = size_t(y + kBlock * z);
                first[row] = uint16_t(count);
                const Cell* cells = own + kBlock * int(row);
                uint32_t left = rest[z][y];
                while (left) {
                    const int x0 = std::countr_zero(left);
                    const uint8_t m = cells[x0].material;
                    int x1 = x0 + 1;
                    while (x1 < kBlock && (left >> x1 & 1u) && cells[x1].material == m) ++x1;
                    const uint16_t bits = uint16_t(((1u << x1) - 1u) & ~((1u << x0) - 1u));
                    left &= ~uint32_t(bits);
                    const size_t r = count++;
                    runs[r] = {bits, uint8_t(y), uint8_t(z), m, uint16_t(r)};
                    auto join = [&](size_t other) {
                        for (size_t o = first[other]; o < first[other + 1]; ++o)
                            if ((runs[o].bits & bits) && runs[o].material == m) {
                                const size_t a = find(o), b = find(r);
                                if (a != b) runs[std::max(a, b)].parent = uint16_t(std::min(a, b));
                            }
                    };
                    if (y > 0) join(row - 1);
                    if (z > 0) join(row - size_t(kBlock));
                }
                first[row + 1] = uint16_t(count);
            }
        // Each piece's tops and openings, and which piece is on each face.
        std::array<uint16_t, kBlock * kBlock * kBlock> piece;   // by run, + 1
        for (size_t r = 0; r < count; ++r) {
            const Run& run = runs[r];
            const size_t root = find(r);
            if (root == r) {
                out.pieces.push_back({run.material, {}, {}});
                piece[r] = uint16_t(out.pieces.size());
            } else piece[r] = piece[root];
            const uint16_t id = piece[r];
            LiquidPiece& to = out.pieces[id - 1u];
            const int y = run.y, z = run.z;
            const core::ivec3 at = origin + core::ivec3(0, y, z);
            const uint32_t bits = uint32_t(run.bits) << 1;
            auto& open = rows.open;
            auto& press = rows.press;
            uint32_t tops = bits & open[z + 1][y + 2];
            uint32_t pressed = 0;
            if (anyPress)
                pressed = bits & (press[z + 1][y + 1] << 1 | press[z + 1][y + 1] >> 1 | press[z + 1][y] | press[z + 1][y + 2] | press[z][y + 1] | press[z + 2][y + 1]);
            // A top: air over it, or compressed gas pressing on it from any side, its head added (D21).
            for (uint32_t t = tops | pressed; t; t &= t - 1) {
                const core::ivec3 p = at + core::ivec3(std::countr_zero(t) - 1, 0, 0);
                int height = (tops & t & (0u - t)) ? p.y : INT32_MIN;
                if (pressed & t & (0u - t))
                    for (const core::ivec3& s : kSides) {
                        const Cell& g = peek(p + s);
                        if (materials_[g.material].kind == Kind::Gas && g.amount > kAmbient + 8)
                            height = std::max(height, p.y + (int(g.amount) - kAmbient) * kHeadPerAmount);
                    }
                to.tops.push_back({p, height});
            }
            // An opening: air beside or above a cell, with something under it (above one, the cell itself).
            auto openings = [&](uint32_t cells, core::ivec3 away) {   // `cells`: where the air is
                for (; cells; cells &= cells - 1)
                    to.openings.push_back({at + core::ivec3(std::countr_zero(cells) - 1, away.y, away.z), away});
            };
            openings(tops, {0, 1, 0});
            openings(bits << 1 & open[z + 1][y + 1] & rows.floor[z + 1][y], {1, 0, 0});
            openings(bits >> 1 & open[z + 1][y + 1] & rows.floor[z + 1][y], {-1, 0, 0});
            openings(bits & open[z][y + 1] & rows.floor[z][y], {0, 0, -1});
            openings(bits & open[z + 2][y + 1] & rows.floor[z + 2][y], {0, 0, 1});
            if (run.bits & 1u) out.face[faceIndex(0, {0, y, z})] = id;
            if (run.bits >> (kBlock - 1)) out.face[faceIndex(1, {kBlock - 1, y, z})] = id;
            auto face = [&](int f) {
                for (uint32_t b = run.bits; b; b &= b - 1) out.face[faceIndex(f, {std::countr_zero(b), y, z})] = id;
            };
            if (y == 0) face(2);
            if (y == kBlock - 1) face(3);
            if (z == 0) face(4);
            if (z == kBlock - 1) face(5);
        }
        for (LiquidPiece& p : out.pieces) {
            firstTops(p.tops, linear);
            firstOpenings(p.openings, linear);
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
        // Awake blocks' summaries, made again where a cell in them or their one-cell shell changed since (touched(); the
        // rest would come out the same): on the workers where they and their neighbours are working blocks.
        std::vector<size_t> awake, remake, serial;
        for (size_t i = 0; i < working_.size(); ++i) {
            if (awake_[i] == 0) continue;
            WorkingBlock& w = *working_[i];
            awake.push_back(i);
            if (!w.summaryStale && liquid_[i].valid) continue;
            w.summaryStale = false;
            if (!w.mayHoldLiquid.load(std::memory_order_relaxed)) {   // no liquid: an empty summary, whatever is beside it
                liquid_[i] = LiquidSummary{};
                liquid_[i].valid = true;
                continue;
            }
            liquid_[i].valid = false;
            bool around = w.cells != nullptr;
            const core::ivec3 b = blockCoord(uint32_t(i));
            for (int z = std::max(0, b.z - 1); z <= std::min(blocks_.z - 1, b.z + 1) && around; ++z)
                for (int y = std::max(0, b.y - 1); y <= std::min(blocks_.y - 1, b.y + 1) && around; ++y)
                    for (int x = std::max(0, b.x - 1); x <= std::min(blocks_.x - 1, b.x + 1) && around; ++x)
                        around = cellsOf_[size_t(x) + size_t(blocks_.x) * (size_t(y) + size_t(blocks_.y) * size_t(z))] != nullptr;
            (around ? remake : serial).push_back(i);
        }
        auto peekWorking = [&](core::ivec3 p) -> const Cell& {
            if (!inside(p)) return wall_;
            const size_t b = blockIndex(p);
            const core::ivec3 l = p % kBlock;
            return cellsOf_[b] ? cellsOf_[b][size_t(l.x) + kBlock * (size_t(l.y) + kBlock * size_t(l.z))] : wall_;
        };
        auto one = [&](size_t k) { summarise(remake[k], peekWorking, liquid_[remake[k]]); };
        if (workers_ && remake.size() > 1) workers_->forEach(remake.size(), one);
        else for (size_t k = 0; k < remake.size(); ++k) one(k);
        for (size_t i : serial) summarise(i, peekSerial, liquid_[i]);
        for (size_t i : remake) working_[i]->mayHoldLiquid.store(liquid_[i].anyLiquid, std::memory_order_relaxed);
        for (size_t i : serial) working_[i]->mayHoldLiquid.store(liquid_[i].anyLiquid, std::memory_order_relaxed);
        pressureStats_.summarised = remake.size() + serial.size();
        pressureStats_.summariseMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        auto summary = [&](size_t b) -> const LiquidSummary& {
            if (!liquid_[b].valid) {
                summarise(b, peekSerial, liquid_[b]);
                working_[b]->summaryStale = false;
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
                fromAwake.push_back(awake_[b] > 0);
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
                uint16_t lastA = 0, lastC = 0;
                for (int k = 0; k < kBlock * kBlock; ++k) {
                    const uint16_t a = here.face[size_t(f) * kBlock * kBlock + size_t(k)], c = there.face[size_t(g) * kBlock * kBlock + size_t(k)];
                    if (!a || !c || (a == lastA && c == lastC)) continue;   // most of a face is one pair
                    lastA = a, lastC = c;
                    if (here.pieces[a - 1u].material != there.pieces[c - 1u].material) continue;
                    const int32_t ra = find(firstPiece[b] + a - 1), rc = find(firstPiece[n] + c - 1);
                    if (ra != rc) parent[size_t(std::max(ra, rc))] = std::min(ra, rc);
                }
            }
        }
        pressureStats_.blocks = blocks.size();
        pressureStats_.floodMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() - pressureStats_.summariseMs;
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
            firstTops(body.tops, linear);
            firstOpenings(body.openings, linear);
            auto& opens = body.openings;
            for (size_t i = 0; i < body.tops.size() && i < opens.size() && i < size_t(kPressureMoves); ++i) {
                if (body.tops[i].height <= opens[i].at.y) break;   // an opening is the air over a level: one under the top is level
                if (body.tops[i].at.y < opens[i].at.y && body.tops[i].height == body.tops[i].at.y) break;
                moves.push_back({body.tops[i].at, opens[i].at, opens[i].away, body.tops[i].height - opens[i].at.y});
            }
        }
        for (const Move& mv : moves) {
            const Cell& top = look(mv.top);
            if (materials_[top.material].kind != Kind::Liquid || look(mv.at).material != mat::Air) continue;   // taken by another body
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
                        if (d2 * 9 <= r * r && look(p).material == mat::Air) {   // the core: a hot burst of gas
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
            for (int a = 0; a < 3; ++a) c->velocity[a] = int16_t(std::clamp(pa.velocity[a], -kMaxSpeed, kMaxSpeed));
            if (materials_[c->material].kind == Kind::Liquid) c->state |= kLife, noteLiquid(q);
            touched(q, true);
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
                                      (materials_[look(q).material].kind == Kind::Empty || materials_[look(q).material].kind == Kind::Gas);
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
        for (uint32_t b : particleBlocks_) touchedBlock(b, true);
        for (uint32_t b : drawn) touchedBlock(b, true);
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
                    touched(q, false);
                }
            } else {
                around[f] = c->amount;
                // A powder is pushed away (sand blown out of a pipe); a liquid is D18's: the gas's head raises the
                // body it presses on, which moves the water to its lowest opening.
                if (nk == Kind::Powder && c->amount > kAmbient + 4) {
                    const int axis = f / 2;
                    const int push = kPressurePush * (c->amount - kAmbient) / 2;
                    n->velocity[axis] = int16_t(clampSpeed(n->velocity[axis] + sides[f][axis] * push, kMaxSpeed));
                    touched(q, false);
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
        touched(p, true);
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
        touched(p, true);
        wake(blockIndex(p));
    }

    void Automaton::become(core::ivec3 p, uint8_t material, int heat) {
        Cell* c = at(p);
        if (!c) return;
        noteStructure(p, c->material, material);
        *c = Cell{};
        c->material = material;
        setSwept(p);   // swept already this tick
        const MaterialProps& m = materials_[material];
        if (m.kind == Kind::Liquid) c->state |= kLife, noteLiquid(p);
        if (m.lifeMax > 0) {
            const uint32_t span = uint32_t(m.lifeMax - m.lifeMin) + 1;
            const uint32_t ticks = m.lifeMin + uint32_t(random(p, 91) % span);
            c->state |= uint8_t(std::clamp<uint32_t>(ticks / m.lifeTicks, 1, kLife));
        }
        if (m.carriesHeat) c->spare = uint8_t(std::clamp(heat < 0 ? int(m.heat) : heat, 1, 255));
        if (m.kind == Kind::Gas) c->amount = kAmbient;
        const size_t b = blockIndex(p);
        touched(p, true);
        working_[b]->moves.fetch_add(1, std::memory_order_relaxed);
    }

    // D14: the first of the cell's reactions whose neighbour is there and whose chance comes up (by hash), on that
    // neighbour and itself. Whether the cell itself changed (then it is done this tick).
    bool Automaton::react(core::ivec3 p) {
        static const core::ivec3 sides[6] = {{0, 1, 0}, {0, -1, 0}, {1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
        const uint8_t self = look(p).material;
        for (uint16_t r : rulesOf_[self]) {
            const Reaction& rule = reactions_[r];
            for (int s = 0; s < 6; ++s) {
                const core::ivec3 q = p + sides[s];
                if (!inside(q) || look(q).material != rule.meets) continue;
                tAgain = true;   // D23: dice rolled; it rolls again next tick
                const int h = std::max(heatOf(look(p)), heatOf(look(q)));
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
                const int selfFuel = fuel(look(p)), meetsFuel = fuel(look(q));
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
