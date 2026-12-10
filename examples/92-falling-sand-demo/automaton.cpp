// The falling-sand automaton (docs/plans/falling-sand.md). See automaton.h.
#include "automaton.h"

#include <algorithm>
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
            c->state |= uint8_t(std::clamp<uint32_t>(ticks / kLifeTicks, 1, kLife));
        }
        for (int i = 0; i < 3; ++i) c->velocity[i] = int16_t(clampSpeed(velocity[i], kMaxSpeed));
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
        working_[size_t(p.x / kBlock) + size_t(blocks_.x) * (p.y / kBlock + size_t(blocks_.y) * (p.z / kBlock))]->moved = true;
        working_[size_t(target.x / kBlock) +
                 size_t(blocks_.x) * (target.y / kBlock + size_t(blocks_.y) * (target.z / kBlock))]->moved = true;
        p = target;
        ++movedThisTick_;
        return true;
    }

    // D4: the cell moves along its velocity, a cell a step, until something stops it; what stops it turns the
    // velocity into something else (a splash, a bounce, a stop).
    bool Automaton::moveAlongVelocity(core::ivec3& p) {
        Cell* c = at(p);
        const MaterialProps& m = materials_[c->material];
        core::ivec3 d(0);
        for (int i = 0; i < 3; ++i) {
            const int v = c->velocity[i];
            const int whole = v / kVelocityOne, rest = std::abs(v) % kVelocityOne;
            d[i] = whole + ((rest > 0 && int(random(p, 11 + i) & 0xff) < rest) ? (v > 0 ? 1 : -1) : 0);
        }
        const int steps = std::max({std::abs(d.x), std::abs(d.y), std::abs(d.z)});
        if (steps == 0) return false;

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
                    // Landing: the fall becomes sideways speed, in a direction by hash.
                    const int speed = std::abs(c->velocity[1]);
                    c->velocity[1] = 0;
                    const int side = speed * m.impactSideways / 256;
                    if (side > 0) {
                        const auto& h = kHorizontal[random(p, 21) & 7];
                        const int share = (h[0] != 0 && h[1] != 0) ? side * 181 / 256 : side;
                        c->velocity[0] = int16_t(clampSpeed(c->velocity[0] + h[0] * share, kMaxSpeed));
                        c->velocity[2] = int16_t(clampSpeed(c->velocity[2] + h[1] * share, kMaxSpeed));
                    }
                }
            }
            for (int i : {0, 2})
                if (blocked[i]) c->velocity[i] = int16_t(-c->velocity[i] * m.bounce / 256);
            break;
        }
        return moved;
    }

    // Classic falling sand for a cell its velocity did not move: powders roll off diagonally, liquids also
    // spread sideways looking for somewhere lower, gases the same upside down.
    bool Automaton::settle(core::ivec3& p) {
        const Cell& c = cell(p);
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

        // Sideways: one cell a tick at most (3 m/s; anything faster is the velocity's), toward a drop if one is
        // within `spread` cells (at most 8: D7's reach) in some direction. With none, a step to an open side: a
        // surface finds its level by these wanders, which a liquid pays for from its restlessness (the life
        // bits), refilled when it falls or finds a drop -- so a pool that has found its level comes to rest.
        const int reach = std::min<int>(m.spread, 8);
        const uint32_t start = uint32_t(random(p, 41) & 7);
        int open = -1;
        for (int i = 0; i < 8; ++i) {
            const int d = int((start + i) & 7);
            const auto& h = kHorizontal[d];
            for (int s = 1; s <= reach; ++s) {
                const core::ivec3 target = p + core::ivec3(h[0] * s, 0, h[1] * s);
                if (!canEnter(c, target)) break;
                if (s == 1 && open < 0) open = d;
                if (canEnter(c, target + core::ivec3(0, down, 0))) {
                    if (m.kind == Kind::Liquid) at(p)->state |= kLife;
                    return move(p, p + core::ivec3(h[0], 0, h[1]));
                }
            }
        }
        if (open < 0) return false;
        if (m.kind == Kind::Liquid) {
            Cell* self = at(p);
            const int restless = self->state & kLife;
            if (restless == 0) return false;
            if ((random(p, 61) & 3) == 0)   // one wander in four is paid for: ~500 before it rests
                self->state = uint8_t((self->state & kParity) | (restless - 1));
        }
        return move(p, p + core::ivec3(kHorizontal[open][0], 0, kHorizontal[open][1]));
    }

    void Automaton::update(core::ivec3 p) {
        Cell* c = at(p);
        const uint8_t parity = uint8_t(tick_ & 1);
        if ((c->state >> 7) == parity) return;   // swept already this tick (moved here, or displaced)
        c->state = uint8_t((c->state & kLife) | (parity << 7));
        const MaterialProps& m = materials_[c->material];
        if (m.kind == Kind::Empty || m.kind == Kind::Static) return;

        if (m.lifeMax > 0 && tick_ % kLifeTicks == 0) {
            const int life = c->state & kLife;
            if (life <= 1) {   // gone
                *c = Cell{};
                c->state = uint8_t(parity << 7);
                working_[size_t(p.x / kBlock) + size_t(blocks_.x) * (p.y / kBlock + size_t(blocks_.y) * (p.z / kBlock))]->moved = true;
                ++movedThisTick_;
                return;
            }
            c->state = uint8_t((c->state & kParity) | (life - 1));
        }
        if (m.moveEvery > 1 && tick_ % m.moveEvery != 0) return;

        const bool gas = m.kind == Kind::Gas;
        const int up = gas ? 1 : -1;   // the way it is pulled: down, or up for a gas
        const core::ivec3 next = p + core::ivec3(0, up, 0);
        const bool supported = restsOn(*c, next, up);

        if (supported) {
            // Resting on something (a gas: under a ceiling). A fall that ends here becomes sideways speed;
            // sideways speed is worn down by what it rests on.
            const int into = c->velocity[1] * up;   // > 0: moving into what supports it
            if (into > 0) {
                const int side = into * m.impactSideways / 256;
                if (side > 0) {
                    const auto& h = kHorizontal[random(p, 21) & 7];
                    const int share = (h[0] != 0 && h[1] != 0) ? side * 181 / 256 : side;
                    c->velocity[0] = int16_t(clampSpeed(c->velocity[0] + h[0] * share, kMaxSpeed));
                    c->velocity[2] = int16_t(clampSpeed(c->velocity[2] + h[1] * share, kMaxSpeed));
                }
            }
            c->velocity[1] = 0;
            for (int i : {0, 2}) c->velocity[i] = int16_t(c->velocity[i] * (256 - m.drag) / 256);
        } else {
            if (m.kind == Kind::Liquid) c->state |= kLife;   // falling: restless again
            const int limit = gas ? kGasMaxSpeed : kMaxSpeed;
            c->velocity[1] = int16_t(clampSpeed(c->velocity[1] + up * (gas ? kBuoyancy : kGravity), limit));
        }
        if (c->material == mat::Fire) {   // flicker: a small push sideways each tick
            const auto& h = kHorizontal[random(p, 51) & 7];
            c->velocity[0] = int16_t(clampSpeed(c->velocity[0] + h[0] * 48, kGasMaxSpeed));
            c->velocity[2] = int16_t(clampSpeed(c->velocity[2] + h[1] * 48, kGasMaxSpeed));
        }
        if (gas)
            for (int i : {0, 2}) c->velocity[i] = int16_t(clampSpeed(c->velocity[i], kGasMaxSpeed));

        if (moveAlongVelocity(p)) return;
        if (supported) settle(p);   // the classic rules only for a cell at rest on something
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
        movedThisTick_ = 0;
        for (auto& block : working_) block->moved = false;
        // D7's eight phases, by the parity of the block coordinates.
        for (int phase = 0; phase < 8; ++phase)
            for (int z = phase >> 2 & 1; z < blocks_.z; z += 2)
                for (int y = phase >> 1 & 1; y < blocks_.y; y += 2)
                    for (int x = phase & 1; x < blocks_.x; x += 2) sweepBlock(core::ivec3(x, y, z));
        moved_ = movedThisTick_;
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
                }
        return h;
    }

    std::vector<uint64_t> Automaton::counts() const {
        std::vector<uint64_t> n(materials_.size(), 0);
        for (const auto& block : working_)
            for (const Cell& c : block->cells) ++n[c.material];
        return n;
    }

    std::vector<MaterialProps> demoMaterials() {
        std::vector<MaterialProps> m(11);
        m[mat::Air] = {.name = "air", .kind = Kind::Empty, .density = 1};
        m[mat::Stone] = {.name = "stone", .kind = Kind::Static, .density = 100};
        for (int i = 0; i < mat::SandShades; ++i)
            m[mat::Sand + i] = {.name = "sand", .kind = Kind::Powder, .density = 16, .impactSideways = 40, .drag = 90};
        m[mat::Water] = {.name = "water", .kind = Kind::Liquid, .density = 10, .spread = 6, .impactSideways = 200,
                         .bounce = 128, .drag = 12};
        m[mat::Oil] = {.name = "oil", .kind = Kind::Liquid, .density = 8, .spread = 4, .impactSideways = 170,
                       .bounce = 96, .drag = 26};
        m[mat::Lava] = {.name = "lava", .kind = Kind::Liquid, .density = 25, .spread = 1, .impactSideways = 60,
                        .bounce = 30, .drag = 150, .moveEvery = 3, .emissive = true};
        m[mat::Steam] = {.name = "steam", .kind = Kind::Gas, .density = 0, .spread = 4, .drag = 40, .lifeMin = 240,
                         .lifeMax = 480};
        m[mat::Fire] = {.name = "fire", .kind = Kind::Gas, .density = 0, .spread = 1, .drag = 20, .lifeMin = 30,
                        .lifeMax = 90, .emissive = true};
        return m;
    }

    uint8_t sandAt(core::ivec3 p) { return uint8_t(mat::Sand + mix(positionKey(p) ^ 0x5a17u) % mat::SandShades); }

} // namespace falling_sand
