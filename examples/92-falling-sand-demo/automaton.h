// The falling-sand automaton (docs/plans/falling-sand.md): cells of material that fall, flow, rise and splash,
// with a velocity each, swept a 16^3 block at a time. Deterministic: integers only, and every "random" choice a
// hash of the cell and the tick (D3), so the same start gives the same result.
//
// Only blocks that run, and their neighbours, are dense working blocks; the rest live in the record -- a tile
// table's blocks, the scene's own when the program draws it (D1, D17) -- and are decoded when they wake.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/math.h"
#include "utils/tile_table.h"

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
        uint16_t cohesion = 0;        // /256: how much of the way its velocity goes to its like neighbours' each tick
        uint16_t drift = 0;           // gases: the smooth noise's push sideways, /256 of a cell a tick
        uint16_t lifeMin = 0;         // gases: ticks before it is gone (0: forever), drawn between min and max
        uint16_t lifeMax = 0;
        uint8_t lifeTicks = 4;        // its life counts down one every this many ticks (kLifeTicks; 12: up to 25 s)
        // Heat (fire, burning wood): a cell that carries it keeps it in Cell::spare, 1-255; one that does not has
        // `heat` always (lava). It starts at `heat` when set; each life step it rises by heatRise for each like
        // neighbour and falls by heatLoss (a lone burning cell cools: under 20 it goes out, back to `outAs`), and in
        // the last fifth of its life falls by four times heatRise (embers); falls by `cool` a tick (a flame).
        // At 0 a cell that carries it is gone. Reactions run faster or slower with it (Reaction::hot).
        bool carriesHeat = false;
        uint8_t heat = 0;
        uint8_t heatRise = 0;
        uint8_t heatLoss = 0;
        uint8_t cool = 0;
        uint8_t expiresAs = 0;        // what its life running out leaves, `expiresChance` times in 256 (else air):
        uint8_t expiresChance = 0;    // steam condensing to water
        bool emissive = false;        // drawn as light (F3)
        // Gases (D21): the pull on it, /256 of a cell a tick^2 -- up (steam, fire) or down (fuel gas, exhaust: heavier
        // than air, they pool); what a compressed cell of it leaves when it is gone (a flame: its exhaust, with its
        // amount); and whether it puts out fire it surrounds (not breathable).
        int8_t buoyancy = 6;
        uint8_t exhaustAs = 0;
        bool smothers = false;
        // Blasts (D19): a static cell breaks where a blast hits it at least this hard (0: never), into `breaksTo` (0:
        // air); an explosive (gunpowder) lit goes off as a blast of this radius and strength.
        uint8_t toughness = 0;
        uint8_t breaksTo = 0;
        uint8_t blastRadius = 0;
        uint8_t blastStrength = 0;
        uint8_t shades = 1;           // drawn in this many colours (at most kMaxShades), by age if it has a life: fire
    };

    // A cell (D6): 12 bytes.
    struct Cell {
        uint8_t material = 0;          // an index into the material table; 0 is air
        uint8_t state = 0;             // bit 7: the parity of the tick it was last swept; bits 0-6: life (gases),
                                       // restlessness (liquids: the glides left before it rests)
        int16_t velocity[3] = {0, 0, 0};  // in 1/256 of a cell a tick, y up
        uint8_t fraction[3] = {128, 128, 128};  // where in its cell it is, 1/256 a step: a velocity under a cell a
                                                // tick moves it every so many ticks, the same ones for cells alike
        uint8_t spare = 0;             // liquids: the way it last wandered, + 1 (0: none yet); heat (carriesHeat)
        uint16_t amount = 0;           // gases (D21): how much gas, kAmbient a cell at one atmosphere
    };
    static_assert(sizeof(Cell) == 14);

    constexpr int kBlock = 16;                       // a block is 16^3 cells, a tile-table block
    constexpr int kBlockCells = kBlock * kBlock * kBlock;
    static_assert(kBlock == 16, "at() indexes a block by shifts");
    constexpr int kVelocityOne = 256;                // one cell a tick
    constexpr int kMaxSpeed = 8 * kVelocityOne;      // D4: half a block a tick (D7's phases rely on it)
    constexpr int kGravity = 14;                     // 9.8 m/s^2 at 5 cm cells and 60 ticks a second
    constexpr int kBuoyancy = 6;                     // gases' upward pull
    constexpr int kMaxShades = 8;                    // a material's colours at most (MaterialProps::shades)
    constexpr int kLifeTicks = 4;                    // a gas's life counts down one every four ticks (127 * 4 = 8.5 s)
    constexpr int kRush = 128;                       // a liquid this fast (|vx|+|vy|+|vz|, 0.5 cells a tick: 1.5 m/s)
                                                     // is white water (the user: it should turn white easily)
                                                     // is rushing: a stream, a splash -- drawn as white water
    constexpr int kGlide = 80;                       // a resting liquid's or gas's sideways glide: 0.3 cells a tick, 1 m/s

    constexpr int kAwakeTicks = 6;
    constexpr int kAmbient = 16;                     // D21: a gas cell's amount at one atmosphere (air's, always)
    constexpr int kPressurePush = 3;                 // ... velocity a tick, /256 of a cell, for each 1/16 atm of difference
    constexpr int kHeadPerAmount = 12;               // ... and cells of water it holds up (1 atm: 10 m, 200 cells at 5 cm)
    constexpr int kPressureEvery = 4;                // D18: the pass runs every this many ticks
    constexpr int kPressureMoves = 256;              // ... moving at most this many cells a body
    constexpr int kResting = 64;                     // a liquid this slow (|vx|+|vy|+|vz|) is part of a body                   // a block runs this many ticks after it, or a neighbour, changed

    using BlockCells = std::array<Cell, kBlockCells>;

    struct WorkingBlock {
        // Its cells while it is a working block (D1); null while it lives in the record.
        std::unique_ptr<BlockCells> cells;
        // D17: the automaton's own copy of it, as tile cells, while the program's record (setRecord) does not hold
        // it yet -- a fresh world's blocks until they are drawn, a block put away before it was drawn. `held_`
        // with an empty table: air.
        projv::utils::TileTable own;
        std::atomic<uint32_t> moves{0};              // cells that moved out of it this tick
        // D23: which cells run. A cell runs in a tick when something it reads changed: the 26 round it, for every
        // cell; and for a liquid that last looked sideways for a drop (`farReaders`: it had an open side), any cell within 8
        // sideways and 1 up or down whose material (or gas amount) changed. Otherwise it would do what it did last
        // time -- nothing -- unless it moves by itself (a velocity, a gas) or rolled dice: those run again. Rows of 16
        // cells (x), by y then z. `due` is two ticks' (by tick parity): a change marks the next tick's and, in a
        // block whose phase is still to come, this one's -- so a cell later in the order follows it at once, as it
        // would with every cell run (sleep off). `swept`: the cells run, moved or made this tick.
        std::array<std::atomic<uint16_t>, kBlock * kBlock> due[2];
        std::array<std::atomic<uint16_t>, kBlock * kBlock> swept;
        std::array<std::atomic<uint16_t>, kBlock * kBlock> farReaders;
        std::array<std::atomic<uint16_t>, kBlock> farRows;   // by y: the rows (bit z) with a far reader in them
        std::atomic<bool> anyFar{false};
        std::atomic<bool> summaryStale{true};        // D18: a cell in it or its one-cell shell changed since its summary
        std::atomic<bool> mayHoldLiquid{true};       // D18: liquid came into it since a summary found none
    };

    class Workers;

    // A reaction whose cell `becomes` this goes off as a blast instead (D19): gunpowder touched by fire.
    constexpr uint8_t kDetonate = 255;
    constexpr size_t kMaxParticles = 1 << 16;        // D19: cells in flight at most (past it the oldest land at once)

    // A cell flung by a blast (D19): out of the grid, flying in 1/256 of a cell, until it meets something and is set
    // down in the last air it passed, its velocity and all.
    struct Particle {
        int32_t position[3];
        int32_t velocity[3];
        Cell cell;
    };

    // A reaction (D14): a cell of `material` next to (one of its six sides) a cell of `meets` -- `chance` ticks in 65536
    // when cold, `hot` at heat 255 (by the square of the hotter of the two's heat between), by hash -- becomes
    // `becomes`, and that cell `leaves` (the same material: unchanged). What either becomes that carries heat gets the
    // hotter one's heat plus `heat`; a positive `heat` warms the cell itself too (oxygen fanning a fire).
    struct Reaction {
        uint8_t material, meets;
        uint16_t chance, hot;
        uint8_t becomes, leaves;
        int16_t heat = 0;
        // D21: combustion makes pressure -- the cell that was fuel (the cell itself, or the one it meets) becomes gas
        // of this many times its amount (a liquid's: one atmosphere's).
        uint8_t expandSelf = 0, expandMeets = 0;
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
        // Whether each block runs next tick (D5), in block order: what keeps a world busy, for the bench.
        std::vector<uint8_t> awakeMask() const;
        // The materials of the cells in [low, high), x fastest, read without waking a block or making it working
        // (cell() does): a block in the record is decoded for this call only. Outside the world: `outside`.
        void peekMaterials(core::ivec3 low, core::ivec3 high, std::vector<uint8_t>& out, uint8_t outside) const;
        // Puts `material` at `p` at rest, its life drawn from its range (by hash). Outside: nothing.
        void set(core::ivec3 p, uint8_t material, core::ivec3 velocity = core::ivec3(0));

        // One tick of 1/60 s, in D7's eight phases: the cells something they read changed for (D23); `sleep` false
        // runs every cell (the same result, by design: a check). A block lives kAwakeTicks after a change near it (D5).
        void tick();
        void setSleep(bool on) { sleep_ = on; }
        // The pool a phase's blocks run on (D7); none, the calling thread alone. The same result either way.
        void setWorkers(Workers* workers) { workers_ = workers; }
        // The reactions (D14): the table, and whether it runs.
        void setReactions(std::vector<Reaction> reactions);
        void reactionsOn(bool on) { reactionsOn_ = on; }
        // D18: pressure -- each body of resting liquid with an awake cell finds one level, every kPressureEvery ticks.
        void pressureOn(bool on) { pressureOn_ = on; }
        bool pressureIsOn() const { return pressureOn_; }
        struct PressureStats {
            size_t bodies = 0, blocks = 0, summarised = 0, moved = 0;   // the last pass: blocks visited, summaries made
            double ms = 0.0, summariseMs = 0.0, floodMs = 0.0;   // the pass; its summaries on the workers; the flood
        };
        const PressureStats& lastPressure() const { return pressureStats_; }
        // A cell's heat (Cell::spare, or its material's fixed heat), and setting it (a cell that carries heat).
        int heatOf(const Cell& c) const;
        void setHeat(core::ivec3 p, int heat);
        bool reactionsAreOn() const { return reactionsOn_; }
        // Where a tick's time went, when asked for (a bench): each phase's wall time, and the time its blocks took
        // summed and at most.
        struct TickStats {
            double phaseMs[8] = {}, blockSumMs[8] = {}, blockMaxMs[8] = {};
            size_t blocks[8] = {};
            // D17: blocks decoded from the record before the phases, put away after, and the time each took.
            size_t decoded = 0, putAway = 0;
            double decodeMs = 0.0, putAwayMs = 0.0, normaliseMs = 0.0;
            double startMs = 0.0, phasesMs = 0.0, afterMs = 0.0, wakeMs = 0.0;   // before the phases (decode too); them; blasts to pressure; the wake loop
            // D23: the blocks run, and the cells handed to update() by kind (Kind's order).
            size_t blocksRun = 0;
            uint64_t updated[5] = {};
        };
        void measure(bool on) { measure_ = on; }
        const TickStats& lastTickStats() const { return stats_; }
        size_t awakeBlocks() const;

        // D17: the record -- where a block that is not a working block lives. By default the automaton's own (tile
        // tables of its own, one a block); a program that draws the cells gives its own tables' reader (the scene's
        // chunks) and what material each palette slot is. A block is read from it only once it has been drawn
        // (takeChanged), and is put away to it only then; until then the automaton keeps its own copy. `read`
        // gets a block in the automaton's block coordinates, from the workers at once.
        using RecordReader = std::function<void(core::ivec3 block, projv::utils::TileBlockCells& cells)>;
        void setRecord(RecordReader read, const std::array<uint8_t, 256>& materialOfSlot);
        // Working blocks now (each kBlockCells cells), and blocks only the automaton's own copy holds.
        size_t workingBlocks() const;
        size_t ownBlocks() const;
        size_t workingBytes() const { return workingBlocks() * sizeof(BlockCells); }

        // Blocks (indices, x fastest) whose materials changed since they were last taken, at most `max`, in
        // the order they changed: what the program writes back to the voxels it draws (D8).
        std::vector<uint32_t> takeChanged(size_t max);
        size_t changedWaiting() const { return changed_.size(); }
        // Every block to be drawn again (a fresh scene in place of another).
        void markAllChanged();
        core::ivec3 blocks() const { return blocks_; }
        core::ivec3 blockCoord(uint32_t index) const {
            return core::ivec3(int(index % uint32_t(blocks_.x)), int(index / uint32_t(blocks_.x) % uint32_t(blocks_.y)),
                               int(index / uint32_t(blocks_.x * blocks_.y)));
        }
        // A block's materials as 16-bit cells, x fastest (a tile table's dense block, utils/tile_table.h's
        // TileBlockCells): 0 for air, else the palette slot + 1 -- slotOf[material], or rushOf[material] for a
        // rushing liquid where that is not 0, so a stream or a splash can be drawn as white water.
        // `shadeOf` (kMaxShades a material): the slots of its shades, for a material with more than one.
        void blockMaterials(uint32_t index, const uint8_t* slotOf, const uint8_t* rushOf, const uint8_t* shadeOf,
                            uint16_t* out) const;
        bool rushing(const Cell& c) const;
        // Which of its material's shades a cell is drawn in: by its age (new first) if it has a life, a step either
        // way by where it is, so neighbours differ.
        int shade(const Cell& c, core::ivec3 p) const;

        // What the world holds: a hash of every cell (for determinism checks) and a count per material.
        uint64_t hash() const;
        std::vector<uint64_t> counts() const;
        // D19: a blast at `centre`, applied at the start of the next tick's serial part: cells within `radius` hit by
        // `strength`, falling off to nothing at the edge -- static ones no tougher broken, loose ones flung as particles,
        // the core a hot burst of gas, explosives within it set off as well.
        void blast(core::ivec3 centre, int radius, int strength);
        const std::vector<Particle>& particles() const { return particles_; }
        // D20, the structure: blocks where a static cell came or went (or changed material) since the last call, in
        // block order -- what the program's collider is rewritten from. Outside a tick.
        std::vector<uint32_t> takeStructureChanged();
        // A cell taken out (it leaves air), and one put back: at `p`, a loose cell there moved to the nearest free
        // cell first; at the nearest free cell if `p` holds structure. False if there was no room (it is lost).
        // Outside a tick.
        Cell takeCell(core::ivec3 p);
        bool putCell(core::ivec3 p, const Cell& cell);
        // D21: a gas cell's amount, set (outside a tick), and every cell of one material's amounts summed.
        void setAmount(core::ivec3 p, int amount);
        uint64_t amountOf(uint8_t material) const;
        // How many cells moved in the last tick.
        uint64_t movedLastTick() const { return moved_; }

    private:
        struct Visit;
        bool inside(core::ivec3 p) const;
        // A cell of a working block. Outside a tick a block in the record is decoded first; inside one, every
        // block a running block can reach is a working block already (tick), and anything else is null.
        Cell* at(core::ivec3 p);
        const Cell& look(core::ivec3 p) const;   // cell(), inlined within the automaton (D23)
        Cell* atRecord(size_t block, core::ivec3 p);   // at()'s slow path: a block in the record
        void setCells(size_t block, std::unique_ptr<BlockCells> cells);   // safe on the workers, block by block
        // D17: a block's cells as the record holds them -- each cell at rest, in its normal form.
        void decode(size_t block, BlockCells& cells) const;
        Cell normalCell(uint8_t material, core::ivec3 p) const;
        void makeWorking(size_t block);
        // A block gone to sleep: its cells to their normal form (both with sleep on and off, so the two agree);
        // whether it can be put away (no cell with a life or heat, which the record cannot hold).
        uint8_t normalise(size_t block);   // kNormal* bits; safe on the workers, block by block
        void putAway();
        void sweepBlock(core::ivec3 block);
        void update(core::ivec3 p);
        bool canEnter(const Cell& mover, core::ivec3 target) const;
        bool restsOn(const Cell& mover, core::ivec3 ahead, int dirY) const;
        bool move(core::ivec3& p, core::ivec3 target);
        bool moveAlongVelocity(core::ivec3& p);
        bool settle(core::ivec3& p);
        bool react(core::ivec3 p);
        void compress(core::ivec3 p);
        struct Blast {
            core::ivec3 centre;
            int radius, strength;
        };
        std::unique_ptr<std::mutex> blastMutex_ = std::make_unique<std::mutex>();   // reactions on the workers queue blasts (a pointer: the automaton moves)
        std::vector<Blast> pendingBlasts_;
        std::vector<Particle> particles_;
        std::vector<uint32_t> particleBlocks_;        // blocks particles were drawn in last tick: drawn again
        void applyBlasts();
        void stepParticles();
        bool land(const Particle& particle, core::ivec3 at);
        std::vector<uint8_t> structureChanged_;      // per block (D20); each written by the block's own phase
        void noteStructure(core::ivec3 p, uint8_t was, uint8_t now) {
            if (was != now && (materials_[was].kind == Kind::Static || materials_[now].kind == Kind::Static))
                structureChanged_[blockIndex(p)] = 1;
        }
        bool resting(const Cell& c) const {   // D18: a cell of a body, not a stream or a splash
            auto speed = [&](int i) { return c.velocity[i] < 0 ? -int(c.velocity[i]) : int(c.velocity[i]); };
            return materials_[c.material].kind == Kind::Liquid && speed(0) + speed(1) + speed(2) < kResting;
        }
        bool rises(uint8_t material) const { return materials_[material].kind == Kind::Gas && materials_[material].buoyancy > 0; }
        int pull(const MaterialProps& m) const { return m.kind == Kind::Gas && m.buoyancy > 0 ? 1 : -1; }
        int gasLimit(const Cell& c) const;
        void become(core::ivec3 p, uint8_t material, int heat = -1);
        void evaporateLone(core::ivec3 p);
        uint64_t random(core::ivec3 p, uint32_t salt) const;
        core::ivec3 drift(core::ivec3 p) const;
        void share(Cell& c, core::ivec3 p);
        bool cohesive(const Cell& c, core::ivec3 from, core::ivec3 target) const;
        void splash(Cell& c, core::ivec3 p, int speed);

        core::ivec3 blocks_;
        core::ivec3 size_;
        std::vector<MaterialProps> materials_;
        std::array<Cell, 256> normal_{};             // a material's normal cell, where it does not depend on the place
        std::array<uint8_t, 256> plainNormal_{};
        std::vector<std::unique_ptr<WorkingBlock>> working_;
        // Each block's flags, a dense array a flag: a tick looks at every block's several times over, and a
        // world is mostly blocks where nothing is.
        using Flags = std::vector<std::atomic<uint8_t>>;
        static void raise(std::atomic<uint8_t>& flag) {   // not written again when it is up: the workers share the line
            if (!flag.load(std::memory_order_relaxed)) flag.store(1, std::memory_order_relaxed);
        }
        static bool up(const std::atomic<uint8_t>& flag) { return flag.load(std::memory_order_relaxed) != 0; }
        // Set during a tick, by whichever thread's block changed a cell here: a cell changed (material, velocity or
        // life), what is drawn did; cells due in the ticks of either parity (D23), cells swept in this one.
        Flags active_, visible_, anyDue_[2], anySwept_;
        std::vector<uint8_t> held_;                  // WorkingBlock::own holds it
        std::vector<uint8_t> drawn_;                 // its materials match what was last taken for drawing
        std::vector<uint8_t> awake_;                 // ticks of life left (D5: put away, pressure's bodies): 0 is asleep
        std::vector<uint8_t> hold_;                  // ticks it stays working once decoded, whatever (no churn at the edge)
        std::vector<uint8_t> rest_;                  // asleep and in normal form: 1, and can be put away; 2, must stay (a life)
        std::vector<uint8_t> safe_;                  // its 26 neighbours are working blocks: it may run in this tick
        void dilate(std::vector<uint8_t>& mask) const;   // a mask of blocks (0 or 1) grown by the 26 round each
        std::vector<Cell*> cellsOf_;                 // each block's working cells, or null: at()'s one load
        RecordReader record_;                        // the program's record; none: only the automaton's own
        std::array<uint8_t, 256> materialOfSlot_{};
        bool inTick_ = false;
        uint64_t tick_ = 0;
        uint64_t moved_ = 0;
        Workers* workers_ = nullptr;
        bool measure_ = false;
        bool reactionsOn_ = true;
        bool pressureOn_ = true;
        PressureStats pressureStats_;
        // D18: a block's resting liquid, summarised -- its pieces (6-connected, one liquid), each with its highest free
        // cells and lowest openings (at most kPressureMoves of each, in the order they are taken), and which piece
        // each face cell belongs to. Kept while the block and its neighbours sleep; made again when it is awake.
        struct Opening {
            core::ivec3 at, away;
        };
        struct Top {
            core::ivec3 at;
            int height;   // its y, or more where compressed gas presses on it (D21: its head)
        };
        struct LiquidPiece {
            uint8_t material;
            std::vector<Top> tops;
            std::vector<Opening> openings;
        };
        struct LiquidSummary {
            bool valid = false;
            bool anyLiquid = false;                     // a liquid cell, resting or not
            std::vector<LiquidPiece> pieces;
            std::array<uint16_t, 6 * kBlock * kBlock> face{};   // piece + 1 on each face cell (-x +x -y +y -z +z)
        };
        std::vector<LiquidSummary> liquid_;
        template <typename Peek> void summarise(size_t block, const Peek& peek, LiquidSummary& out) const;
        void pressure();
        std::vector<Reaction> reactions_;
        std::array<std::vector<uint16_t>, 256> rulesOf_;   // by material: its reactions' indices
        TickStats stats_;
        std::unique_ptr<std::array<std::atomic<uint64_t>, 5>> updatedByKind_ = std::make_unique<std::array<std::atomic<uint64_t>, 5>>();
        Cell wall_;
        bool sleep_ = true;
        std::vector<uint32_t> changed_;              // blocks not drawn as they are, in the order they changed
        size_t blockIndex(core::ivec3 p) const {
            const core::ivec3 b = p / kBlock;
            return size_t(b.x) + size_t(blocks_.x) * (size_t(b.y) + size_t(blocks_.y) * size_t(b.z));
        }
        // The cell at p changed this tick: the 26 round it run (D23), and if its material (or a gas's amount) did,
        // the far readers near it; the block lives on (D5).
        void touched(core::ivec3 p, bool visible, bool material = true);
        void touchedBlock(size_t block, bool visible);   // a cell somewhere in it did: all of it runs
        void wake(size_t block);                    // it and its 26 neighbours live for kAwakeTicks (D5)
        // D23: marks cells (cell.x .. x1, cell.y, cell.z) due -- this tick's too, in a block whose phase is to come.
        void markRow(core::ivec3 cell, int x1);
        void markSelf(core::ivec3 p);               // p runs next tick too (a roll that missed, a lava tick skipped)
        bool isSwept(core::ivec3 p) const;
        void setSwept(core::ivec3 p);
        void setFar(core::ivec3 p, bool on);
        void noteLiquid(core::ivec3 p);             // D18: liquid came into p's block
        bool tickRunning_ = false;                  // from tick()'s start to its end: marks are for the next tick
        int phaseNow_ = 8;                          // D7's phase running (8: none): a mark in a later one runs at once
    };

    // The demo's materials (D2), indices fixed: 0 air, 1 stone, 2-5 sand (four shades), 6 water, 7 oil, 8 lava,
    // 9 steam, 10 fire.
    namespace mat {
        constexpr uint8_t Air = 0, Stone = 1, Sand = 2, SandShades = 4, Water = 6, Oil = 7, Lava = 8, Steam = 9,
                          Fire = 10, Wood = 11, Glass = 12, Burning = 13, Ash = 14,
                          Oxygen = 15, Spawner = 16, FuelGas = 17, Exhaust = 18, Rubble = 19, Gunpowder = 20;
    }
    std::vector<MaterialProps> demoMaterials();
    // The demo's chemistry (D14): oxygen makes fire flare; fire burns oil, lights wood -- which burns where it stands, spreading, sending up
    // flames, and crumbles to ash -- water puts fire out, lava and water make stone and steam, lava lights oil and wood
    // and melts sand to glass.
    std::vector<Reaction> demoReactions();
    // A sand grain's shade, by hash of where it is made, so piles look grainy.
    uint8_t sandAt(core::ivec3 p);

} // namespace falling_sand
