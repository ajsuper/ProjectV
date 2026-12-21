#ifndef PROJV_GRAPHICS_GPU_TILES_H
#define PROJV_GRAPHICS_GPU_TILES_H

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "core/math.h"
#include "graphics/compute.h"
#include "graphics/gpu/gpu.h"
#include "utils/tile_table.h"

// A chunk's tile table on the GPU, re-encoded there (docs/plans/gpu-compute.md, E1; G8-G10). The table lives in
// storage buffers in the cube's layout (utils::tileCubeLayout), and the encoder makes the next one from it: every
// block re-encoded from its voxels -- from the source table, or, for a block an edit touched, from its cells -- into
// the bytes the CPU gives for the same voxels (utils::tileTableOverCube). Six small compute passes, the engine's
// own shaders (shaders/engine/tile_*.comp, shaders/include/tile_encode.sc).
//
//     auto a = graphics::createGpuTileTable(table, resolution, leaves, bytes);   // uploaded once
//     auto b = graphics::createGpuTileTable({}, resolution, leaves, bytes);
//     graphics::GpuTileEncoder encoder(resolution, 64);
//     encoder.setEditedBlocks(blocks);    // their cells (later: written by a job)
//     encoder.encode(a, b);               // this frame, before the views
//     auto sizes = encoder.readSizes();   // the table's leaves and bytes, a frame or two later
namespace projv::graphics {
    struct GpuTileTable {
        uint32_t resolution = 0;
        utils::TileLayout layout;
        uint32_t leafCapacity = 0, byteCapacity = 0;
        gpu::StorageBuffer table;   // (leafStart + leafCapacity) texels, 16 bytes each
        gpu::StorageBuffer bytes;   // byteCapacity material bytes, rounded up to whole words
        bool valid() const { return table.valid() && bytes.valid(); }
    };

    // `table` (any boxes; empty for none) over the cube of `resolution` (64 to 1024), in buffers with room for
    // `leafCapacity` leaves and `byteCapacity` bytes. Invalid, logged, when it does not fit them.
    GpuTileTable createGpuTileTable(const utils::TileTable& table, uint32_t resolution, uint32_t leafCapacity,
                                    uint32_t byteCapacity);
    void destroy(GpuTileTable& table);

    // The table's sizes, as the encoder wrote them.
    struct GpuTileSizes {
        uint32_t leaves = 0, bytes = 0;
        bool overflowed = false;   // past the destination's capacity: nothing encoded, the destination a copy of the source
    };

    class GpuTileEncoder {
    public:
        GpuTileEncoder() = default;
        // For tables of `resolution`, with room for `maxEditedBlocks` blocks' cells (4 kB each) at once.
        GpuTileEncoder(uint32_t resolution, uint32_t maxEditedBlocks);
        GpuTileEncoder(GpuTileEncoder&& other) noexcept;
        GpuTileEncoder& operator=(GpuTileEncoder&& other) noexcept;
        GpuTileEncoder(const GpuTileEncoder&) = delete;
        GpuTileEncoder& operator=(const GpuTileEncoder&) = delete;
        ~GpuTileEncoder();
        bool valid() const;

        // The blocks the next encodes take from these cells rather than the source table (in 16^3 blocks; at most
        // maxEditedBlocks; a block listed twice, the last). Replaces the last call's. Uploaded.
        void setEditedBlocks(std::span<const std::pair<core::ivec3, utils::TileBlockCells>> blocks);

        // Queues `to` = `from` re-encoded, `when` (both of this encoder's resolution; `to` may not be `from`).
        void encode(const GpuTileTable& from, const GpuTileTable& to, ComputeWhen when = ComputeWhen::BeforeViews);
        // The sizes the last encode wrote, read back (ready a frame or two after it ran).
        gpu::Pending<std::vector<uint8_t>> readSizes() const;
        static GpuTileSizes sizes(const std::vector<uint8_t>& bytes);

        // Its working words (shared with the edit stages: pjv_gpu_edit.sc's header and areas) and the edited blocks' cells.
        gpu::StorageBuffer work() const { return work_; }
        uint32_t maxEditedBlocks() const { return maxEdited_; }
        gpu::StorageBuffer cells() const { return cells_; }
        void destroy();

    private:
        uint32_t resolution_ = 0, maxEdited_ = 0;
        utils::TileLayout layout_;
        uint32_t workTouched_ = 0, workBlockRec_ = 0, workBlockLocal_ = 0, workRegionRec_ = 0, workRegionBase_ = 0, workTriage_ = 0;
        gpu::StorageBuffer work_, cells_;
        std::vector<int> touched_;   // block indices the last setEditedBlocks marked
        ComputeJob triage_, stats_, regions_, scan_, clear_, write_, regionsWrite_;
    };
}

#endif
