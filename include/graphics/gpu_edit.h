#ifndef PROJV_GRAPHICS_GPU_EDIT_H
#define PROJV_GRAPHICS_GPU_EDIT_H

#include <cstdint>
#include <span>

#include "core/math.h"
#include "graphics/compute.h"
#include "graphics/gpu/gpu.h"
#include "graphics/gpu_tiles.h"

// A chunk whose voxels compute jobs edit on the GPU, as the CPU edits them (docs/plans/gpu-compute.md, E2,
// G15-G17): anywhere in its cube, a material a voxel, the table re-encoded compactly at the frame's end. Its table
// lives in storage buffers (graphics/gpu_tiles.h) and is copied into the voxel pool after each encode; nothing is
// uploaded. A frame's edits are stages, applied in the order queued, as the CPU's calls would be:
//
//     graphics::GpuEditable chunk(scene, 0, {});            // before the scene's upload
//     chunk.editBlocks(classify, lo, size, cells);          // a block stage over a box of blocks
//     chunk.editVoxels(sparks, {count, 1, 1});              // a voxel stage
//     chunk.finish(gpuData);                                // encode, into the pool (before the views)
//
// The jobs' shaders include pjv_gpu_edit.sc (buffers 4-6 are the engine's). The CPU's blob keeps the table it had
// (E4 reads the GPU's back).
namespace projv {
    struct Scene;
    struct GPUData;
}

namespace projv::graphics {
    struct GpuEditSettings {
        uint32_t leafCapacity = 1u << 20;    // leaves the table may hold (16 B each, in the pool too)
        uint32_t byteCapacity = 16u << 20;   // material bytes
        uint32_t cellBlocks = 4096;          // blocks a frame's stages may put into cells (8 kB each)
        uint32_t voxelEdits = 1u << 20;      // voxel edits a frame (16 B each)
        uint32_t editMaps = 256;             // blocks a frame's voxel stages may touch (16 kB each)
        uint32_t candidates = 1u << 16;      // candidate blocks a frame's listed block stages may name
    };

    // What the last encode read back said (a frame or two late).
    struct GpuEditStatus {
        GpuTileSizes sizes;
        bool outOfCells = false, outOfEdits = false, outOfMaps = false;
    };

    class GpuEditable {
    public:
        GpuEditable() = default;
        // Makes chunk `chunk` (alive, a blob of its own, resolution 64 to 1024) GPU-edited: its table over the cube,
        // padded to the capacities so the pool reserves them. Call before the scene's upload, or flush after.
        GpuEditable(Scene& scene, uint32_t chunk, const GpuEditSettings& settings);
        GpuEditable(GpuEditable&& other) noexcept;
        GpuEditable& operator=(GpuEditable&& other) noexcept;
        GpuEditable(const GpuEditable&) = delete;
        GpuEditable& operator=(const GpuEditable&) = delete;
        ~GpuEditable();
        bool valid() const;

        // A block stage: `classify` runs an invocation a candidate (a list, or every block of a box, in 16^3
        // blocks), naming what becomes of each (pjvEditBlockClear / Solid / Cells); `cells` then runs over the
        // voxels of the Cells ones, its workgroup a tiling of 16^3 (8x8x8, 16x4x4, ...).
        void editBlocks(ComputeJob& classify, std::span<const core::ivec3> candidates, ComputeJob& cells);
        void editBlocks(ComputeJob& classify, core::ivec3 boxOrigin, core::ivec3 boxSize, ComputeJob& cells);
        // A voxel stage: `job` runs over `invocations`, appending edits (pjvVoxelEdit).
        void editVoxels(ComputeJob& job, core::ivec3 invocations);

        // The frame's end: the stages' blocks re-encoded into the table, and the table copied into the pool. Nothing
        // when no stage ran. False, and nothing queued, until the chunk's range is in the pool at full detail.
        bool finish(const GPUData& gpuData);

        // The table now (after the last finish), and what the last encode said.
        const GpuTileTable& table() const { return tables_[current_]; }
        const GpuEditStatus& status() const { return status_; }
        uint32_t chunk() const { return chunk_; }
        int32_t blob() const { return blob_; }
        void destroy();

    private:
        void beginStages();
        void stage(float candidates, float listBase, core::ivec3 boxOrigin, core::ivec3 boxSize);
        void args(float cellsGroupsPerBlock);
        ComputeJob& bindEngine(ComputeJob& job);
        void bindUser(ComputeJob& job);

        uint32_t chunk_ = 0;
        int32_t blob_ = -1;
        GpuEditSettings settings_;
        GpuTileTable tables_[2];
        int current_ = 0;
        GpuTileEncoder encoder_;
        gpu::StorageBuffer list_;   // voxel edits [0, voxelEdits), then the frame's candidate lists
        gpu::StorageBuffer maps_;   // the voxel stages' edit maps
        uint32_t candidateCursor_ = 0;
        bool staged_ = false;
        GpuEditStatus status_;
        gpu::Pending<std::vector<uint8_t>> pendingStatus_;
        bool statusInFlight_ = false;
        ComputeJob reset_, stage_, args_, decode_, mark_, voxels_;
    };
}

#endif
