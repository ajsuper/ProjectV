#ifndef PROJV_GRAPHICS_GPU_EDIT_H
#define PROJV_GRAPHICS_GPU_EDIT_H

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "core/math.h"
#include "graphics/compute.h"
#include "graphics/gpu/gpu.h"
#include "graphics/gpu_tiles.h"

// A chunk whose voxels compute jobs edit on the GPU, as the CPU edits them (docs/plans/gpu-compute.md, E2-E4,
// G11-G17): anywhere in its cube, a material a voxel, the table re-encoded compactly at the frame's end. Its table
// lives in storage buffers (graphics/gpu_tiles.h) and is copied into the voxel pool after each encode; nothing is
// uploaded. A frame's edits are stages, applied in the order queued, as the CPU's calls would be:
//
//     graphics::GpuEditable chunk(scene, 0, {});                    // before the scene's upload
//     chunk.editBlocks(brushClassify, blocks, brushCells);          // written back: physics and saves see it
//     chunk.editBlocks(animClassify, lo, size, animCells, false);   // shown only
//     chunk.editVoxels(sparks, {count, 1, 1}, false);
//     chunk.finish(scene, gpuData);                                 // after the scene's flush, before the views
//
// **Write-back is a stage's** (G12): the chunk keeps two tables, the *shown* one (every stage: what the pool and the
// renderers get) and the *kept* one (only the written-back stages). The kept one is read back into the blob, a
// frame or more behind, so physics, saves and the CPU see exactly what they would had they made those edits. A block
// stage written back runs its jobs on both tables, so its jobs must have no effect but their edits; a voxel stage's
// job runs once, its edits copied to both. The two are one until they differ: a chunk whose stages are all written
// back (a brush), or none (an animation), keeps one table and runs each stage once.
//
// **Room grows** (G11): an encode that would not fit its table leaves the table as it was and holds the frame's edits,
// to be encoded again with the next frame's; the room grows (to twice what the tables hold, re-encoded on the GPU, the
// pool range moved) when what they are expected to hold -- the sizes read back, and how fast they have grown since --
// passes three quarters of it, or an encode held. An edit can be a few frames late, never lost (unless the frames
// held fill `cellBlocks`: flagged), and the room follows what the chunk holds.
//
// **Release** ends it: once every read has landed, the blob is trimmed to its table (the kept one) and uploaded
// again, and the GPU's state freed. A program editing a large world makes chunks GPU-edited as its edits reach
// them and releases them after.
//
// The jobs' shaders include pjv_gpu_edit.sc (buffers 4-6 are the engine's).
namespace projv {
    struct Scene;
    struct GPUData;
}

namespace projv::graphics {
    struct GpuEditSettings {
        uint32_t leafCapacity = 0;           // leaves to start with, past the chunk's own (16 B each; grows as needed)
        uint32_t byteCapacity = 0;           // material bytes to start with, past the chunk's own (grows as needed)
        uint32_t cellBlocks = 1024;          // blocks the stages may put into cells (8 kB each, a table) by an encode;
                                             // while one is held for room (G11) the frames held add up: give it room
                                             // for a few frames of them
        uint32_t voxelEdits = 1u << 20;      // voxel edits a frame (16 B each)
        uint32_t editMaps = 256;             // blocks a frame's voxel stages may touch (16 kB each)
        uint32_t candidates = 1u << 16;      // candidate blocks a frame's listed block stages may name
    };

    // What the last encode of a table said, read back (a frame or two late).
    struct GpuEditStatus {
        GpuTileSizes sizes;
        bool outOfCells = false, outOfEdits = false, outOfMaps = false;
    };

    class GpuEditable {
    public:
        GpuEditable() = default;
        // Makes chunk `chunk` (alive, resolution 64 to 1024) GPU-edited: its table over the cube, padded to the
        // capacities so the pool reserves them. A blob shared with other chunks is forked first (forkBlob), as a CPU
        // edit forks it: they keep it as it was. Call before the scene's upload, or flush after.
        GpuEditable(Scene& scene, uint32_t chunk, const GpuEditSettings& settings);
        GpuEditable(GpuEditable&& other) noexcept;
        GpuEditable& operator=(GpuEditable&& other) noexcept;
        GpuEditable(const GpuEditable&) = delete;
        GpuEditable& operator=(const GpuEditable&) = delete;
        ~GpuEditable();
        bool valid() const;

        // A block stage: `classify` runs an invocation a candidate (a list, or every block of a box, in 16^3
        // blocks), naming what becomes of each (pjvEditBlockClear / Solid / FillEmpty / Cells); `cells` then runs over the
        // voxels of the Cells ones, its workgroup a tiling of 16^3 (8x8x8, 16x4x4, ...).
        void editBlocks(ComputeJob& classify, std::span<const core::ivec3> candidates, ComputeJob& cells, bool writeBack = true);
        void editBlocks(ComputeJob& classify, core::ivec3 boxOrigin, core::ivec3 boxSize, ComputeJob& cells, bool writeBack = true);
        // A voxel stage: `job` runs once over `invocations`, appending edits (pjvVoxelEdit).
        void editVoxels(ComputeJob& job, core::ivec3 invocations, bool writeBack = true);
        // The CPU's edits, as utils::applyTileEdits takes them (in order; at most 2^23), as a voxel stage written back:
        // how a program edits a GPU-edited chunk from the CPU. (Editing the blob's table directly would be undone by
        // the next readback, and never reach the GPU.)
        void applyEdits(std::span<const utils::TileEdit> edits);
        // (The scene's own CPU edits -- utils::queueVoxelAdd and the rest, through updateScene -- reach it the same way:
        // updateScene leaves them on the blob, GeometryBlob::gpuPendingEdits, and finish applies them after the frame's
        // stages, as many as `candidates` has room for, the rest at the next.)

        // The frame's end: each table its stages touched re-encoded, the shown one copied into the pool, the kept one
        // read back into the blob when the last read has landed; room grown when it runs short. Call after the scene's
        // flush. False, and nothing queued, until the chunk's range is in the pool at full detail.
        bool finish(Scene& scene, const GPUData& gpuData);

        // The shown table now (after the last finish), and the kept one; what their last encodes said.
        const GpuTileTable& table() const { return shown_.tables[shown_.current]; }
        const GpuTileTable& keptTable() const { return mode_ == Mode::Two ? kept_.tables[kept_.current] : shown_.tables[shown_.current]; }
        const GpuEditStatus& status() const { return shown_.status; }
        const GpuEditStatus& keptStatus() const { return mode_ == Mode::Two ? kept_.status : shown_.status; }
        // Whether the kept table is a table of its own (stages of both kinds have run).
        bool split() const { return mode_ == Mode::Two; }
        // Ends the chunk's GPU editing once settled() (false, and nothing done, before): the blob trimmed to the kept
        // table, marked dirty (the pool uploads it; what was shown and not written back is gone) and `gpuEdited`
        // cleared; this object then holds nothing.
        bool release(Scene& scene);
        // Room now: leaves and material bytes each table holds (for a memory budget: 16 B a leaf, four tables, and the
        // pool's range).
        uint32_t leafCapacity() const { return leafCapacity_; }
        uint32_t byteCapacity() const { return byteCapacity_; }

        // Readbacks of the kept table installed into the blob so far, and times the tables grew.
        uint32_t writeBacks() const { return writeBacks_; }
        // Every encode so far read back: status(), keptStatus() and the blob are of the last one.
        bool settled() const { return !shown_.inFlight && !shown_.stale && !kept_.inFlight && !kept_.stale && !keptInFlight_ && !keptStale_; }
        uint32_t grown() const { return grown_; }
        uint32_t chunk() const { return chunk_; }
        int32_t blob() const { return blob_; }
        void destroy();

    private:
        struct Target {
            GpuTileTable tables[2];
            int current = 0;
            GpuTileEncoder encoder;
            gpu::StorageBuffer list;   // voxel edits [0, voxelEdits), then the frame's candidate lists
            gpu::StorageBuffer maps;   // the voxel stages' edit maps
            uint32_t candidateCursor = 0;
            bool staged = false;
            GpuEditStatus status;
            gpu::Pending<std::vector<uint8_t>> pending;
            bool inFlight = false, stale = false;
            uint32_t knownLeaves = 0, knownBytes = 0;   // the last sizes read back
            uint64_t encodes = 0, pendingEncode = 0, knownEncode = 0;   // encodes so far; those the sizes are of
            bool reencode = false;   // encode at the next finish, staged or not (its own sizes, after a split)
            double leafRate = 0.0, byteRate = 0.0;   // what it has grown an encode, lately
        };
        bool makeTarget(Target& t, const utils::TileTable& cube, uint32_t leafCapacity, uint32_t byteCapacity);
        void destroyTarget(Target& t);
        ComputeJob& bindEngine(Target& t, ComputeJob& job);
        void bindUser(Target& t, ComputeJob& job);
        void beginStages(Target& t);
        void stage(Target& t, float candidates, float listBase, core::ivec3 boxOrigin, core::ivec3 boxSize);
        void args(Target& t, float cellsGroupsPerBlock);
        void blockStage(Target& t, ComputeJob& classify, float candidates, float listBase, core::ivec3 boxOrigin,
                        core::ivec3 boxSize, ComputeJob& cells);
        void voxelPasses(Target& t);
        uint32_t uploadCandidates(Target& t, std::span<const core::ivec3> candidates);
        void readStatus(Target& t);
        void grow();
        struct Room { uint64_t leaves = 0, bytes = 0; };
        Room expected(const Target& t) const;
        static Room mostRoom(uint32_t leafStart);
        bool shortOfRoom(const Target& t) const;
        // Where a stage goes, by whether it is written back (G12), the kept target made when the two first differ.
        void route(bool writeBack, bool& toShown, bool& toKept);
        Target* keptSource();   // the table read back into the blob: shown in One, kept in Two, none in KeptLater
        void padBlob(Scene& scene, utils::TileTable table);

        // One: every stage so far written back, the shown table is the kept one. KeptLater: stages shown only, none
        // written back, so the kept table is the blob's as it was (made from it at the first written back). Two: both.
        enum class Mode : uint8_t { One, KeptLater, Two };
        Mode mode_ = Mode::One;
        bool everWrittenBack_ = false;
        uint32_t initialLeaves_ = 0, initialBytes_ = 0;   // the chunk's own table when made
        std::unique_ptr<utils::TileTable> original_;     // that table, until a stage is written back: KeptLater's kept one
        bool padPending_ = false;                          // the blob padded to grown room at the next finish
        uint32_t chunk_ = 0;
        int32_t blob_ = -1;
        GpuEditSettings settings_;
        uint32_t leafCapacity_ = 0, byteCapacity_ = 0;
        Target shown_, kept_;
        ComputeJob reset_, stage_, args_, decode_, fill_, mark_, voxels_, copy_, append_, clone_, rayBoxesJob_;
        // The ray scene's bottom level for the shown table (while a program reads it): a box a block, written here.
        gpu::StorageBuffer rayBoxBuffer_;
        gpu::RayBoxes rayBoxes_;
        void syncRayBoxes(Scene& scene, bool encoded);
        size_t editRoom() const;   // voxel edits applyEdits can take this frame
        // The kept table's readback into the blob, and the pool's copy of the shown table to put back after it.
        gpu::Pending<std::vector<uint8_t>> keptTexels_, keptBytes_, keptSizes_;
        bool keptInFlight_ = false, keptStale_ = false, republish_ = false;
        // What the pool's range was last given: the pool's build, the range, the shown table's encode.
        struct Published {
            uint64_t generation = ~0ull;
            uint32_t geom = 0, mat = 0;
            uint64_t encode = 0;
            bool operator==(const Published&) const = default;
        } published_;
        uint32_t writeBacks_ = 0, grown_ = 0;
        bool atMost_ = false;   // the room is at mostRoom: said once
        std::vector<GpuTileTable> retired_;   // grown out of, freed at the next finish
    };
}

#endif
