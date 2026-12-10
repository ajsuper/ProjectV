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
        for (auto& block : working_) block = std::make_unique<WorkingBlock>();
        wall_.material = mat::Stone;
    }

    bool Automaton::inside(core::ivec3 p) const {
        return p.x >= 0 && p.y >= 0 && p.z >= 0 && p.x < size_.x && p.y < size_.y && p.z < size_.z;
    }

    Cell* Automaton::at(core::ivec3 p) {
        if (!inside(p)) return nullptr;
        const core::ivec3 b = p / kBlock, l = p % kBlock;
        WorkingBlock& block = *working_[size_t(b.x) + size_t(blocks_.x) * (b.y + size_t(blocks_.y) * b.z)];
        return &block.cells[size_t(l.x) + kBlock * (l.y + kBlock * l.z)];
    }

    const Cell& Automaton::cell(core::ivec3 p) const {
        const Cell* c = const_cast<Automaton*>(this)->at(p);
        return c ? *c : wall_;
    }

    uint64_t Automaton::random(core::ivec3 p, uint32_t salt) const {
        return mix(positionKey(p) ^ mix(tick_ * 0x2545f4914f6cdd1dull + salt));
    }

    void Automaton::set(core::ivec3 p, uint8_t material, core::ivec3 velocity) {
        Cell* c = at(p);
        if (!c || material >= materials_.size()) return;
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
        const size_t b = blockIndex(p);
        touched(b, true);
        wake(b);
        WorkingBlock& w = *working_[b];   // outside a tick: listed now
        w.visible = false;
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
        for (int i = 0; i < kBlockCells; ++i) {
            const Cell& c = w.cells[size_t(i)];
            if (c.material == mat::Air) { out[i] = 0; continue; }
            if (materials_[c.material].shades > 1) {
                const core::ivec3 p = origin + core::ivec3(i % kBlock, (i / kBlock) % kBlock, i / (kBlock * kBlock));
                out[i] = uint16_t(shadeOf[size_t(c.material) * kMaxShades + size_t(shade(c, p))] + 1);
                continue;
            }
            const uint8_t rush = rushOf[c.material];
            out[i] = uint16_t((rush != 0 && rushing(c) ? rush : slotOf[c.material]) + 1);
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
        const int down = m.kind == Kind::Gas ? 1 : -1;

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
                become(p, mat::Air);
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
                breathes += materials_[n].kind == Kind::Gas || n == mat::Air || n == mat::Ash;   // air, flame, oxygen; ash is porous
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
                become(p, leaves ? m.expiresAs : mat::Air);
                return;
            }
            c->state = uint8_t((c->state & kParity) | (life - 1));
        }
        if (m.kind == Kind::Static) return;
        if (m.moveEvery > 1 && tick_ % m.moveEvery != 0) return;

        const bool gas = m.kind == Kind::Gas;
        const int up = gas ? 1 : -1;   // the way it is pulled: down, or up for a gas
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
            const int limit = gas ? kGasMaxSpeed : kMaxSpeed;
            c->velocity[1] = int16_t(clampSpeed(c->velocity[1] + up * (gas ? kBuoyancy : kGravity), limit));
        }
        if (gas) {
            // The smooth field pushes it sideways: a plume sways and curls rather than fizzing.
            const core::ivec3 f = drift(p);
            for (int i : {0, 2}) {
                const int push = (i == 0 ? f.x : f.z) * int(m.drift) / 256;
                c->velocity[i] = int16_t(clampSpeed(c->velocity[i] + push - c->velocity[i] * int(m.drag) / 512, kGasMaxSpeed));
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
                        const Cell& c = working.cells[size_t(x) + kBlock * (y + kBlock * z)];
                        if (c.material == mat::Air) continue;
                        if ((materials_[c.material].kind == Kind::Gas) != gases) continue;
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
        ++tick_;
    }

    uint64_t Automaton::hash() const {
        uint64_t h = 0xcbf29ce484222325ull;
        auto add = [&h](uint64_t v) { h = (h ^ v) * 0x100000001b3ull; };
        for (int z = 0; z < size_.z; ++z)
            for (int y = 0; y < size_.y; ++y)
                for (int x = 0; x < size_.x; ++x) {
                    const Cell& c = cell(core::ivec3(x, y, z));
                    add(c.material);
                    add(c.state & kLife);
                    for (int16_t v : c.velocity) add(uint16_t(v));
                    for (uint8_t f : c.fraction) add(f);
                    add(c.spare);
                }
        return h;
    }

    std::vector<uint64_t> Automaton::counts() const {
        std::vector<uint64_t> n(materials_.size(), 0);
        for (const auto& block : working_)
            for (const Cell& c : block->cells) ++n[c.material];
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
                const int to = std::clamp(h + rule.heat, 1, 255);
                if (rule.leaves != rule.meets) become(q, rule.leaves, to);
                if (rule.becomes != self) {
                    become(p, rule.becomes, to);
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
            {Fire, FuelGas, 49152, 49152, Fire, Fire, 60},          // fuel gas goes up in hot flame
            {FuelGas, Fire, 49152, 49152, Fire, Fire, 60},
            {Burning, FuelGas, 49152, 49152, Burning, Fire, 60},
            {Lava, FuelGas, 49152, 49152, Lava, Fire, 0},
            {Fire, Oil, 3072, 12288, Fire, Fire, 10},               // oil burns: lit by the fire,
            {Oil, Fire, 6144, 16384, Fire, Fire, 10},               // and catching from it
            {Fire, Wood, 256, 16384, Fire, Burning, -70},          // wood catches -- a cool flame seldom -- and starts cooler,
            {Burning, Water, 24000, 3000, Wood, Steam, 0},          // is put out by water (a hot fire hardly),
            {Burning, Wood, 4, 900, Burning, Burning, -30},         // spreads to the wood beside it: crawling when cool,
            {Burning, Oil, 4096, 12288, Burning, Fire, 0},          // fast when hot; lights oil,
            {Burning, Air, 200, 4000, Burning, Fire, -40},          // and sends up flames, cooler than it, more as it heats
            {Fire, Water, 16384, 16384, Air, Steam, 0},             // put out
            {Lava, Water, 10752, 10752, Stone, Steam, 0},           // lava and water: stone and steam
            {Lava, Oil, 8192, 8192, Lava, Fire, 0},
            {Lava, Wood, 3328, 3328, Lava, Burning, -120},
        };
        for (uint8_t shade = 0; shade < SandShades; ++shade) r.push_back({Lava, uint8_t(Sand + shade), 256, 256, Lava, Glass});   // melts, slowly
        return r;
    }

    std::vector<MaterialProps> demoMaterials() {
        std::vector<MaterialProps> m(18);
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
                        .emissive = true, .shades = 5};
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
        // Fuel gas: lasts 20-25 s, rising; fire touching it goes up in hot flame (demoReactions).
        m[mat::FuelGas] = {.name = "fuel gas", .kind = Kind::Gas, .density = 0, .spread = 4, .drag = 40, .cohesion = 64,
                           .drift = 12, .lifeMin = 1200, .lifeMax = 1500, .lifeTicks = 12};
        // A spawner's block (the window's spawner tool): static; the window pours its material out round it.
        m[mat::Spawner] = {.name = "spawner", .kind = Kind::Static, .density = 100};
        return m;
    }

    uint8_t sandAt(core::ivec3 p) { return uint8_t(mat::Sand + mix(positionKey(p) ^ 0x5a17u) % mat::SandShades); }

} // namespace falling_sand
