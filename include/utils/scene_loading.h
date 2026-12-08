#ifndef PROJV_UTILS_SCENE_LOADING_H
#define PROJV_UTILS_SCENE_LOADING_H

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "data_structures/scene.h"
#include "utils/compose_io.h"

// Loading part of a scene: blocks (one chunk, or one grid cell) come into memory and go again, as a
// rule the program writes decides. The plan: docs/plans/world-loading.md.
//
//     utils::SceneLoader loader;
//     loader.open(scene, "scenes/Island");
//     loader.setRule(utils::loadNear(64.0f, 192.0f));      // or loadEverything(), loadInside(box), a lambda
//     // each frame:
//     loader.setViewers({{cameraPosition}});
//     loader.update(scene);
//
// A scene opened here has its whole component tree -- names, transforms, palettes, attachments --
// and no voxels. While a block is out:
//   - a grid cell reads CELL_NOT_LOADED (empty, to everything that draws or collides);
//   - a single-block component's chunkHandle is INVALID_CHUNK_HANDLE;
//   - edits to it are dropped (logged), and saveComposeToDisk and duplicateComponent refuse it.
// A block changed since it was read is kept when unloaded (in memory, then in a session file past a
// limit) and comes back as it was left. Cells an edit makes are blocks too, kept the same way.
//
// The rule can also ask for a block coarse: `lod` levels below full detail, each 4x coarser per axis
// (loadByDistance; docs/plans/scene-optimization.md). A coarse block is for drawing only. Its chunk is
// listed in SceneGrid::coarseCells or Scene::coarseChunks and nowhere else, so to everything but the
// renderer -- physics, edits, picking, saving -- its block is not loaded. Active is always full detail.
//
// No EnTT, no GPU: the renderer and physics see blocks come and go as chunks being made and freed.
namespace projv::utils {
    using BlockId = uint32_t;   // a block's place in SceneBlocks, fixed for as long as it is open

    struct WorldBox {
        core::vec3 min{0.0f};
        core::vec3 max{0.0f};
        bool empty() const { return !(min.x < max.x && min.y < max.y && min.z < max.z); }
    };
    // 0 inside.
    float distanceToBox(const WorldBox& box, core::vec3 point);

    // ---- Blocks ---------------------------------------------------------------------------------

    // A world made as it is needed rather than read: one grid component of `dims` cells, each a block
    // of `resolution` voxels of `voxelScale`, its corner at `origin`. `cells` lists the cells that can
    // hold voxels (empty: all of them); the rest are empty for good. `generate` makes a block's voxels
    // at a level, on the loader's worker threads. The palette is the program's: set it on the
    // component openGenerated returns.
    struct GeneratedGrid {
        std::string              name = "generated";
        core::vec3               origin{0.0f};
        core::ivec3              dims{1};
        uint32_t                 resolution = 64;
        float                    voxelScale = 1.0f;
        std::vector<core::ivec3> cells;
        Mutability               mutability = Mutability::Locked;
        BlockGenerator           generate;
    };

    // The blocks of a scene opened lazily, each loaded or not. The mechanism SceneLoader drives; usable
    // alone to load blocks by hand.
    class SceneBlocks {
    public:
        // Opens the compose folder into `scene`, replacing what it held, with no block loaded.
        // False (and `scene` empty) if the folder did not load.
        bool open(Scene& scene, const std::string& folder);
        // Makes `scene` the generated grid, replacing what it held, with no block loaded; its blocks are
        // made by grid.generate where others are read. Returns the grid's component, or
        // INVALID_COMPONENT_HANDLE (bad resolution or scale, no generator). A generated block is made at
        // each level it is drawn at, never downsampled from another, unless edited; unloaded unedited,
        // it is made again when next wanted.
        ComponentHandle openGenerated(Scene& scene, const GeneratedGrid& grid);

        size_t size() const { return blocks_.size(); }
        // Where the block is on disk. `path` is empty for a block made at runtime (adopt()).
        const SceneBlockSource& source(BlockId id) const { return sources_[id]; }
        bool loaded(BlockId id) const { return blocks_[id].chunk != INVALID_CHUNK_HANDLE; }
        ChunkHandle chunk(BlockId id) const { return blocks_[id].chunk; }   // or INVALID_CHUNK_HANDLE
        // Changed since it was read from disk (or made at runtime), so unloading keeps it.
        bool edited(const Scene& scene, BlockId id) const;
        // The block's whole cube in world space, loaded or not, from its component's transform as it
        // is now. Empty once its component is deleted.
        WorldBox bounds(const Scene& scene, BlockId id) const;

        // Whether loading it reads its .data: not loaded, not kept, not shared with a loaded copy.
        bool needsRead(const Scene& scene, BlockId id) const;

        // ---- Coarse blocks (Chunk::loadLod) ----
        static constexpr uint8_t NOT_LOADED = 0xFF;
        // The level the block is drawn at: 0 when loaded, its coarse level when only a coarse copy is,
        // NOT_LOADED when neither. A block whose full detail has loaded keeps no coarse copy.
        uint8_t loadedLod(BlockId id) const;
        ChunkHandle coarseChunk(BlockId id) const { return blocks_[id].coarse; }   // or INVALID_CHUNK_HANDLE
        // `lod` as it can be: no coarser than a 4^3 block (clampRenderLOD).
        uint8_t clampLod(BlockId id, uint8_t lod) const;
        // Whether a coarse load at `lod` reads its .data: not kept, not loaded at full detail (both are
        // downsampled instead), not shared with another instance at the same level.
        bool needsCoarseRead(const Scene& scene, BlockId id, uint8_t lod) const;
        // Loads the block `lod` levels coarse (0: load()). Reads and downsamples here when it must.
        // `staged`: as installCoarse's.
        bool loadAt(Scene& scene, BlockId id, uint8_t lod, bool staged = false);
        // The coarse copy at clampLod(lod), made from `data` -- what readCoarseBlock gave, already at
        // that level -- or from the kept copy, the loaded block, or a shared one when `data` is null.
        // Replaces a coarse copy at another level; leaves the full-detail block, if loaded, alone.
        // `staged`: made but not listed -- nothing draws it, and what the block draws now stays -- until
        // promoteStaged (LoaderConfig::holdUntilUploaded: once its voxels are on the GPU). A copy staged
        // before is replaced.
        bool installCoarse(Scene& scene, BlockId id, uint8_t lod, DataBlock* data, bool staged = false);
        ChunkHandle stagedChunk(BlockId id) const { return blocks_[id].staged; }   // or INVALID_CHUNK_HANDLE
        uint8_t stagedLod(BlockId id) const { return blocks_[id].stagedLod; }
        // Lists the staged copy in place of the coarse copy (freed). False if none is staged.
        bool promoteStaged(Scene& scene, BlockId id);
        // Frees the staged copy, if any.
        void dropStaged(Scene& scene, BlockId id);
        // Frees the coarse copy and the staged one, if any.
        void unloadCoarse(Scene& scene, BlockId id);
        // Bytes of voxels the block holds at `lod` (clamped): its blob's when it is resident at that level,
        // else its block table's (a v5 level's size; before v5, full detail / 16 a level), else what it
        // held when last made at that level, else the mean of the blocks made at that level, else 0.
        size_t voxelBytesAt(const Scene& scene, BlockId id, uint8_t lod) const;
        // The geometry pool index the block draws from at `lod` (clamped) when it is resident at that
        // level, else -1.
        int32_t residentPool(const Scene& scene, BlockId id, uint8_t lod) const;
        // Frees the coarse copies of blocks whose component was deleted.
        void dropDeadCoarse(Scene& scene);
        // The block read (or generated) `lod` levels coarse, for installCoarse, or at full detail for
        // install when `lod` is 0: what a worker does. A v5 file's stored level is read alone; an older
        // file's block is read whole and downsampled.
        static DataBlock readCoarseBlock(const SceneBlockSource& source, uint8_t lod);
        // Reads the block (or takes back the kept copy) and makes its chunk. True when it is loaded
        // afterwards; false when its component was deleted, its place is taken, or the read failed.
        bool load(Scene& scene, BlockId id);
        // load() with the read done elsewhere (a worker thread): `data` is what readDataBlock gave for
        // source(id), or null when needsRead was false.
        bool install(Scene& scene, BlockId id, DataBlock* data);
        // Frees the block's chunk and its voxels, keeping them first if edited. A block whose
        // component was deleted is forgotten.
        void unload(Scene& scene, BlockId id);
        // The block's voxels as someone else has them now (a server's): in place when it is loaded,
        // kept for its next load when it is not. It counts as edited from then on.
        void replaceContent(Scene& scene, BlockId id, TileTable tiles);
        void loadAll(Scene& scene);

        // Cells of the scene's lazily opened grids that are not blocks yet -- an edit made them --
        // become blocks, kept when they unload. Scans `maxCells` cells from where the last call
        // stopped, so a caller can spread the scan over frames. Returns the blocks added.
        std::vector<BlockId> adopt(const Scene& scene, size_t maxCells = SIZE_MAX);

        // Edited blocks held while unloaded. Past `memoryBytes` the oldest go to files in `folder`
        // (made on demand, removed with this object). Defaults: 256 MB, a folder under the system temp.
        void setKeptLimit(size_t memoryBytes, const std::string& folder = "");
        size_t keptBlocks() const { return kept_.size(); }
        size_t keptBytes() const;        // in memory
        size_t spilledBlocks() const;    // in files

        SceneBlocks() = default;
        SceneBlocks(const SceneBlocks&) = delete;
        SceneBlocks& operator=(const SceneBlocks&) = delete;
        ~SceneBlocks();

    private:
        struct Block {
            ComponentRef component;
            ChunkHandle  chunk = INVALID_CHUNK_HANDLE;
            ChunkHandle  coarse = INVALID_CHUNK_HANDLE;   // the coarse copy, drawing only
            uint8_t      coarseLod = 0;
            ChunkHandle  staged = INVALID_CHUNK_HANDLE;   // a coarse copy made but not listed yet (installCoarse)
            uint8_t      stagedLod = 0;
            uint64_t     readStamp = 0;   // the blob's content stamp as loaded
            bool         edited = false;  // came back from kept_, or made at runtime: stays edited
            uint32_t     seenBytes[8] = {}; // what it held at each level when last made there
        };
        // A block's voxels, already in the pool for another instance of the same source.
        struct Shared {
            int32_t  pool = -1;
            uint64_t stamp = 0;
        };
        struct Kept {
            GeometryBlob blob;   // empty when spilled
            std::string  file;   // the spill file, or empty
            size_t       bytes = 0;
        };

        bool alive(const Scene& scene, BlockId id) const;
        bool takeKept(BlockId id, GeometryBlob& out);
        bool keptTiles(BlockId id, TileTable& out) const;   // the kept copy's voxels, leaving it kept
        void freeCoarseRow(Scene& scene, ChunkHandle handle);
        void keep(BlockId id, GeometryBlob&& blob);
        void spill();

        std::vector<SceneBlockSource>           sources_;
        std::vector<Block>                      blocks_;
        std::unordered_map<std::string, Shared> shared_;
        std::map<BlockId, Kept>                 kept_;
        std::list<BlockId>                      keptOrder_;   // oldest first, the in-memory ones
        std::unordered_map<ChunkHandle, BlockId> byChunk_;
        size_t                                  keptLimit_ = size_t(256) << 20;
        std::string                             spillFolder_;
        bool                                    spillFolderMade_ = false;
        size_t                                  adoptGrid_ = 0, adoptCell_ = 0;
        uint64_t                                levelBytes_[8] = {}, levelBlocks_[8] = {};
        void reset();
        void noteBytes(const Scene& scene, BlockId id, uint8_t lod, ChunkHandle chunk);
        // Lists `handle` as the block's coarse copy at `lod`, where the renderer looks, freeing the one before.
        void listCoarse(Scene& scene, BlockId id, ChunkHandle handle, uint8_t lod);
    };

    // ---- The rule ---------------------------------------------------------------------------------

    // What the rule wants for a block. Without physics, Kept and Active both mean loaded; the runtime
    // gives them their meaning for bodies (world-loading.md).
    enum class Presence : uint8_t { Absent, Kept, Active };

    // The rule's answer: whether the block is wanted, and how coarse. `lod` counts levels below full
    // detail, each 4x coarser per axis, as renderLOD does; a block coarser than 0 is drawn only (see
    // the top of this file). Active is always full detail: the loader reads an Active lod as 0.
    // Implicit from a Presence, so a rule that returns one still compiles.
    struct LoadDecision {
        Presence presence = Presence::Absent;
        uint8_t  lod = 0;
        LoadDecision(Presence p = Presence::Absent, uint8_t l = 0) : presence(p), lod(l) {}
        bool operator==(const LoadDecision&) const = default;
    };

    struct LoadCandidate {
        BlockId         id = 0;
        WorldBox        bounds;
        ComponentHandle component = INVALID_COMPONENT_HANDLE;
        core::ivec3     cell{0};                     // grid coordinate; (0,0,0) for a single block
        Presence        current = Presence::Absent;  // what the rule said last time: for hysteresis
        uint8_t         currentLod = 0;              // and the level it said
        uint32_t        entity = 0xFFFFFFFFu;        // an entity being judged (runtime/loading.h), as its
                                                     // integer id; ~0u for a block
    };
    // Where the world is seen from: a camera, a player, a client. The program numbers them.
    struct Viewer {
        core::vec3 position{0.0f};
        uint32_t   id = 0;
    };

    using LoadRule = std::function<LoadDecision(const LoadCandidate&, std::span<const Viewer>)>;
    // radius > 0: a block farther than this from every viewer is Absent without calling the rule.
    struct LoadHint {
        float radius = 0.0f;
    };
    struct LoadPolicy {
        LoadRule rule;
        LoadHint hint;
    };

    // Everything Active: the default, and what loadComposeFromDisk does.
    LoadPolicy loadEverything();
    // Active within `active` metres of a viewer, Kept within `kept`, Absent beyond. A block keeps what
    // it has until it is `margin` (a fraction) further out, so one on the edge does not flicker.
    LoadPolicy loadNear(float active, float kept, float margin = 0.1f);
    // Blocks touching `box` get `inside`; the rest are Absent.
    LoadPolicy loadInside(WorldBox box, Presence inside = Presence::Active);

    // One band of loadByDistance: blocks within `radius` metres of a viewer (and outside the bands
    // before it) get `presence` at `lod`.
    struct DetailBand {
        float    radius = 0.0f;
        uint8_t  lod = 0;
        Presence presence = Presence::Kept;
    };
    // Detail by distance: { {64, 0, Active}, {256, 0}, {1024, 1}, {4096, 2} } is full detail and
    // physics near, coarser with distance, Absent past the last band. A block keeps its band until it is
    // `margin` (a fraction) past the band's edge, so one on an edge does not flicker between levels.
    LoadPolicy loadByDistance(std::span<const DetailBand> bands, float margin = 0.1f);

    // ---- The loader -------------------------------------------------------------------------------

    struct LoaderConfig {
        uint32_t maxLoadsPerUpdate = 32;     // chunks made per update()
        uint32_t maxUnloadsPerUpdate = 64;   // chunks freed per update()
        uint32_t maxPendingReads = 64;       // reads queued on the worker at once
        uint32_t maxDetailReads = 0;         // full-detail reads queued or running at once (0: half the workers)
        uint32_t recheckUpdates = 30;        // every block is asked again within this many updates
        uint32_t adoptCellsPerUpdate = 4096; // grid cells scanned per update for ones an edit made
        float    viewerMoveRecheck = 2.0f;   // a viewer this far (m) from where blocks were last asked
                                             // from has them all asked again (within the hint)
        float    indexCell = 64.0f;          // the spatial index's cell, metres
        bool     threaded = true;            // reads on worker threads; false: in update()
        uint32_t workerThreads = 1;          // how many: more for a generated world, whose blocks cost
                                             // their making rather than a read
        // The detail budget (D11): bytes of voxels the wanted blocks may hold at the levels they are
        // given (SceneBlocks::voxelBytesAt), 0 for none. Past budgetHigh of it, the farthest Kept blocks
        // go one level coarser at a time until it is under budgetLow; under budgetLow, the nearest
        // coarsened blocks go back toward the rule's level while it stays under. Active blocks never
        // coarsen, so Active ones alone can pass it.
        uint64_t detailBudgetBytes = 0;
        // What the GPU holds for a blob (a scene.geometryPool index), 0 while it holds nothing:
        // graphics::blobPoolBytes. Given, the budget is in those bytes -- a resident block counts what its
        // blob takes of the voxel pool, padding included and packed as the GPU holds it, and any other its
        // voxelBytesAt scaled by what the GPU held per byte at that level so far -- so a program can give
        // the pool's budget as it is. Not given, voxelBytesAt: the table's bytes before the GPU packs it.
        std::function<uint64_t(int32_t)> poolBytes;
        float    budgetHigh = 0.9f;
        float    budgetLow = 0.8f;
        size_t   keptMemoryBytes = size_t(256) << 20;
        std::string spillFolder;             // empty: under the system temp folder
        // Keep what a block draws until the level replacing it is on the GPU: a new coarse copy is staged
        // (SceneBlocks::installCoarse) and listed once its blob is no longer dirty, and a coarse copy stays
        // beside newly loaded full detail until that is uploaded -- the renderer draws the coarse one
        // meanwhile -- so a block changing level never leaves a gap. Only for a program that uploads the
        // scene (graphics::flushSceneUpdates clears a blob's dirty flag): without one, the old level stays.
        bool holdUntilUploaded = false;
    };

    struct LoaderStats {
        size_t blocks = 0;
        size_t loaded = 0;
        size_t wanted = 0;          // the rule says Kept or Active
        size_t pendingReads = 0;
        size_t coarse = 0;          // drawn from a coarse copy only
        size_t budgetCoarsened = 0; // given a coarser level than the rule asked, for the detail budget
        uint64_t plannedBytes = 0;  // what the wanted blocks hold at the levels they are given
        size_t kept = 0, spilled = 0;
        uint64_t ruleCalls = 0;     // since open
    };

    // Runs the rule over the blocks and loads and unloads them, a budget at a time.
    //
    // Which blocks are asked: on the first update after open, setRule or refreshBounds, and whenever
    // a viewer comes or goes or moves viewerMoveRecheck from where they were last asked from, all of
    // them (within the hint); otherwise a slice per update, so each is asked again within
    // recheckUpdates; and with a hint, any block a viewer has just come within range of, at once.
    // Loads go to blocks with nothing drawn first, then nearest a viewer first; the workers take coarse reads
    // before full-detail ones, and full-detail reads hold at most half the workers. A read no longer wanted
    // that has not started is taken off the queue. A block the rule stops wanting is unloaded even if its read is
    // still pending.
    class SceneLoader {
    public:
        explicit SceneLoader(const LoaderConfig& config = {});
        ~SceneLoader();
        SceneLoader(const SceneLoader&) = delete;
        SceneLoader& operator=(const SceneLoader&) = delete;

        bool open(Scene& scene, const std::string& folder);
        // A generated world (SceneBlocks::openGenerated); its component, or INVALID_COMPONENT_HANDLE.
        ComponentHandle openGenerated(Scene& scene, const GeneratedGrid& grid);
        void setRule(LoadPolicy policy);
        void setRule(LoadRule rule, LoadHint hint = {}) { setRule(LoadPolicy{std::move(rule), hint}); }
        void setViewers(std::vector<Viewer> viewers) { viewers_ = std::move(viewers); }
        // Re-reads every block's bounds: after moving components that have blocks.
        void refreshBounds(const Scene& scene);

        // One frame's worth: ask the rule, start reads, make and free chunks within the budget.
        void update(Scene& scene);
        // Updates until every wanted block is loaded and every unwanted one gone (a loading screen,
        // a test). Waits on the worker between updates.
        void settle(Scene& scene);

        Presence presence(BlockId id) const { return want_[id]; }
        // The level the block is given: the rule's (clamped as the block allows), made coarser by the
        // detail budget. See SceneBlocks::loadedLod for the level it is drawn at now.
        uint8_t lod(BlockId id) const { return targetLod_[id]; }
        uint8_t ruleLod(BlockId id) const { return wantLod_[id]; }
        // Changes LoaderConfig::detailBudgetBytes; the next update rebalances.
        void setDetailBudget(uint64_t bytes) { config_.detailBudgetBytes = bytes; }
        LoaderStats stats() const;
        SceneBlocks&       blocks() { return blocks_; }
        const SceneBlocks& blocks() const { return blocks_; }

    private:
        struct Worker;
        void opened(Scene& scene);
        void evaluate(const Scene& scene, BlockId id);
        void index(BlockId id);
        void reindex(const Scene& scene);
        // Blocks within the hint of a viewer, each with whether it was not at the last update.
        void nearBlocks(std::vector<std::pair<BlockId, bool>>& out);
        // Sets targetLod_ from the rule's levels and the detail budget (D11).
        void rebalance(const Scene& scene);

        LoaderConfig            config_;
        SceneBlocks             blocks_;
        LoadPolicy              policy_ = loadEverything();
        std::vector<Viewer>     viewers_;
        std::vector<Viewer>     askedFrom_;   // the viewers at the last full pass
        std::vector<Presence>   want_;
        std::vector<uint8_t>    wantLod_;
        std::vector<uint8_t>    targetLod_;   // wantLod_ made coarser by the budget
        uint64_t                plannedBytes_ = 0;
        // LoaderConfig::poolBytes: GPU bytes per voxelBytesAt byte at each level, from the last rebalance's
        // resident blocks (0: none seen at that level).
        double                  gpuPerByte_[8] = {};
        std::vector<uint8_t>    readingLod_;  // the level the queued read is for
        std::vector<WorldBox>   bounds_;
        std::vector<uint8_t>    reading_;     // a read is queued or done and not installed
        std::vector<uint32_t>   readSerial_;  // bumped when a read is no longer wanted
        std::vector<uint32_t>   nearStamp_;   // the update a block was last found within the hint
        std::vector<uint8_t>    failed_;      // its load failed: not tried again until setRule
        std::vector<BlockId>    prevNear_;    // within the hint at the last update
        std::unordered_map<uint64_t, std::vector<BlockId>> grid_;
        core::ivec3             indexLo_{0}, indexHi_{-1};   // the index's extent, in cells
        uint32_t                updateCount_ = 0;
        size_t                  sliceCursor_ = 0;
        bool                    fullPass_ = true;
        uint64_t                ruleCalls_ = 0;
        std::unique_ptr<Worker> worker_;
    };

    // Bytes of voxel data in the scene's geometry pool (geometry, material ids, envelope): what
    // loading and unloading move.
    size_t residentVoxelBytes(const Scene& scene);
}

#endif
