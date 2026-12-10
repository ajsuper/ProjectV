// The falling-sand automaton (docs/plans/falling-sand.md): cells of material that fall, flow, rise and splash,
// with a velocity each, swept a 16^3 block at a time. Deterministic: integers only, and every "random" choice a
// hash of the cell and the tick (D3), so the same start gives the same result.
//
// F1: every block is held as a dense working block and runs every tick, on one thread. F2 makes the tile table
// the record and holds only the awake blocks (D1, D5), and runs the phases on the workers (D7).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/math.h"

namespace falling_sand {

    namespace core = projv::core;

    // What a material does (D2). The table is the program's: these are a game's materials, not the automaton's.
    enum class Kind : uint8_t { Empty, Static, Powder, Liquid, Gas };

    struct MaterialProps {
        std::string name;
        Kind kind = Kind::Empty;
        int16_t density = 1;          // a cell moves into a lighter powder, liquid or gas, swapping with it
        uint8_t spread = 0;           // liquids and gases: how far a resting cell looks sideways for somewhere lower
        uint16_t impactSideways = 0;  // /256: the share of a blocked fall turned into sideways speed (a splash)
        uint16_t bounce = 0;          // /256: the share of a blocked sideways move kept, reversed (sloshing)
        uint16_t drag = 0;            // /256: sideways speed lost each tick while resting on something
        uint8_t moveEvery = 1;        // runs one tick in this many (lava: 3)
        uint16_t lifeMin = 0;         // gases: ticks before it is gone (0: forever), drawn between min and max
        uint16_t lifeMax = 0;
        bool emissive = false;        // drawn as light (F3)
    };

    // A cell (D6): 8 bytes.
    struct Cell {
        uint8_t material = 0;          // an index into the material table; 0 is air
        uint8_t state = 0;             // bit 7: the parity of the tick it was last swept; bits 0-6: life (gases),
                                       // restlessness (liquids: the sideways wanders left before it rests)
        int16_t velocity[3] = {0, 0, 0};  // in 1/256 of a cell a tick, y up
    };
    static_assert(sizeof(Cell) == 8);

    constexpr int kBlock = 16;                       // a block is 16^3 cells, a tile-table block
    constexpr int kBlockCells = kBlock * kBlock * kBlock;
    constexpr int kVelocityOne = 256;                // one cell a tick
    constexpr int kMaxSpeed = 8 * kVelocityOne;      // D4: half a block a tick (D7's phases rely on it)
    constexpr int kGravity = 14;                     // 9.8 m/s^2 at 5 cm cells and 60 ticks a second
    constexpr int kBuoyancy = 6;                     // gases' upward pull
    constexpr int kLifeTicks = 4;                    // a gas's life counts down one every four ticks (127 * 4 = 8.5 s)

    struct WorkingBlock {
        std::array<Cell, kBlockCells> cells{};
        bool moved = false;                          // a cell in it moved this tick (F2: what keeps it awake)
    };

    class Automaton {
    public:
        // A world of `blocks` 16^3 blocks, all air. Outside it is a wall.
        Automaton(core::ivec3 blocks, std::vector<MaterialProps> materials);

        core::ivec3 size() const { return size_; }   // in cells
        const std::vector<MaterialProps>& materials() const { return materials_; }
        uint64_t tickCount() const { return tick_; }

        // A cell, or a wall (stone's kind) outside. Material 0 is air.
        const Cell& cell(core::ivec3 p) const;
        // Puts `material` at `p` at rest, its life drawn from its range (by hash). Outside: nothing.
        void set(core::ivec3 p, uint8_t material, core::ivec3 velocity = core::ivec3(0));

        // One tick of 1/60 s: every block, in D7's eight phases.
        void tick();

        // What the world holds: a hash of every cell (for determinism checks) and a count per material.
        uint64_t hash() const;
        std::vector<uint64_t> counts() const;
        // How many cells moved in the last tick.
        uint64_t movedLastTick() const { return moved_; }

    private:
        struct Visit;
        bool inside(core::ivec3 p) const;
        Cell* at(core::ivec3 p);
        void sweepBlock(core::ivec3 block);
        void update(core::ivec3 p);
        bool canEnter(const Cell& mover, core::ivec3 target) const;
        bool restsOn(const Cell& mover, core::ivec3 ahead, int dirY) const;
        bool move(core::ivec3& p, core::ivec3 target);
        bool moveAlongVelocity(core::ivec3& p);
        bool settle(core::ivec3& p);
        uint64_t random(core::ivec3 p, uint32_t salt) const;

        core::ivec3 blocks_;
        core::ivec3 size_;
        std::vector<MaterialProps> materials_;
        std::vector<std::unique_ptr<WorkingBlock>> working_;
        uint64_t tick_ = 0;
        uint64_t moved_ = 0, movedThisTick_ = 0;
        Cell wall_;
    };

    // The demo's materials (D2), indices fixed: 0 air, 1 stone, 2-5 sand (four shades), 6 water, 7 oil, 8 lava,
    // 9 steam, 10 fire.
    namespace mat {
        constexpr uint8_t Air = 0, Stone = 1, Sand = 2, SandShades = 4, Water = 6, Oil = 7, Lava = 8, Steam = 9,
                          Fire = 10;
    }
    std::vector<MaterialProps> demoMaterials();
    // A sand grain's shade, by hash of where it is made, so piles look grainy.
    uint8_t sandAt(core::ivec3 p);

} // namespace falling_sand
