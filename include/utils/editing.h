#ifndef PROJECTV_EDITING_H
#define PROJECTV_EDITING_H

#include <array>
#include <memory>
#include <vector>
#include <cstdint>

#include "data_structures/scene.h"
#include "data_structures/color.h"

namespace projv::utils {
    /**
     * Expand a SceneGrid to cover the given cell, in the **absolute** cell space that
     * SceneGrid::originCellCoord is measured in -- the same space floorDiv(voxelPosition, resolution)
     * produces, and that a grid's cells are addressed by everywhere else. NOT an index into the
     * grid's current cellToChunk: a grid covers [originCellCoord, originCellCoord + dims - 1], so
     * handing this an already-rebased index makes it read the grid as though it still started at
     * (0,0,0) and expand on every call.
     *
     * Handles both directions: a cell below the current low corner shifts originCellCoord, and
     * grid.origin by the same number of cells, so every existing chunk keeps its world position.
     * Idempotent -- expanding to a cell the grid already covers changes nothing.
     *
     * @param grid     The grid to expand.
     * @param cellCoord Absolute cell coordinate to include.
     * @param scene    The owning scene (needed to update chunk cellIndex on remap).
     * @param gridIndex Index of this grid in scene.grids.
     */
    void expandGridToInclude(SceneGrid& grid, core::ivec3 cellCoord,
                             Scene& scene, int gridIndex);

    /**
     * Convert a loose Chunk-kind component to a 1-cell Grid. Called automatically by updateScene
     * when an edit overflows the chunk's resolution. The existing chunk becomes grid cell 0.
     * @param scene     The owning scene.
     * @param component The ComponentHandle of the loose chunk to convert.
     */
    void convertChunkToGrid(Scene& scene, ComponentHandle component);

    /**
     * Append add operations to a component's edit queue. Voxel positions are component-space
     * continuous integer coords (NOT Z-order). Accepts both Chunk and Grid components.
     * @param scene The scene owning the component.
     * @param component The ComponentHandle to enqueue ops for.
     * @param voxels The ops to append (their `isAdd` flag is overwritten with true).
     * @return true if the ops were queued; false if component handle is invalid.
     */
    bool queueVoxelAdd(Scene& scene, ComponentHandle component,
                       const std::vector<PendingVoxelOp>& voxels);

    /**
     * Append remove operations to a component's edit queue. Same semantics as queueVoxelAdd but
     * with `isAdd` overwritten to false.
     * @param scene The scene owning the component.
     * @param component The ComponentHandle to enqueue ops for.
     * @param voxels The ops to append.
     * @return true if the ops were queued; false if component handle is invalid.
     */
    bool queueVoxelRemove(Scene& scene, ComponentHandle component,
                          const std::vector<PendingVoxelOp>& voxels);

    /**
     * Removes `voxels` (the component's voxel space) now, not through its queue: what a break cuts away,
     * where every voxel of what fell is named. A 16^3 block all of whose 4096 voxels are named is cleared
     * whole, without being decoded; the rest are cleared cell by cell, a block at a time
     * (editTileBlocks). Shared blobs are forked as an edit forks them. Voxels outside the component's
     * loaded chunks are ignored, as queued removals there are. Queued in the hundreds of thousands, the
     * same removals were ~0.2 us a voxel.
     * @return the voxels named that were in a loaded chunk.
     */
    uint64_t removeVoxelsNow(Scene& scene, ComponentHandle component, const std::vector<core::ivec3>& voxels);

    // Voxels of one 16^3 block of a component, by its low corner (a multiple of 16 on each axis): all 4096 of
    // one slot (`cells` null), or those `cells` names (slot + 1 a cell, x + 16 (y + 16 z); 0 not one of them).
    // What a big break moves without listing its voxels (support-detection.md S4).
    struct VoxelBlock {
        core::ivec3 corner{0};
        uint8_t     slot = 0;      // all 4096's, when `cells` is null
        uint16_t    count = 4096;  // its voxels
        std::shared_ptr<const std::array<uint16_t, 4096>> cells;
    };
    // Every voxel of a VoxelBlock, with its slot.
    template <typename Fn>
    void forEachBlockVoxel(const VoxelBlock& b, Fn&& fn) {
        for (int i = 0; i < 4096; i++) {
            const uint16_t c = b.cells ? (*b.cells)[size_t(i)] : uint16_t(b.slot + 1);
            if (c) fn(b.corner + core::ivec3(i & 15, (i >> 4) & 15, i >> 8), uint8_t(c - 1));
        }
    }

    // ... and `blocks`' voxels, a whole block cleared without being decoded. Counts what they name.
    uint64_t removeVoxelsNow(Scene& scene, ComponentHandle component, const std::vector<core::ivec3>& voxels,
                             const std::vector<VoxelBlock>& blocks);

    /**
     * Places `voxels` (the component's voxel space), each its palette slot in `slots`, now: what a break makes
     * of a piece. The cells they need are made through the queue, one voxel each (the grid grown, a chunk made a
     * grid, as queued adds make them); then every voxel is written a 16^3 block at a time (editTileBlocks), a
     * block all of whose 4096 are named and one slot as a whole tile. A voxel already there is overwritten.
     * @return the voxels placed.
     */
    uint64_t placeVoxelsNow(Scene& scene, ComponentHandle component, const std::vector<core::ivec3>& voxels,
                            const std::vector<uint8_t>& slots);
    // ... and `blocks`' voxels, a whole one made a tile without being decoded (where the block holds nothing yet;
    // else its empty voxels filled). Counts what they name.
    uint64_t placeVoxelsNow(Scene& scene, ComponentHandle component, const std::vector<core::ivec3>& voxels,
                            const std::vector<uint8_t>& slots, const std::vector<VoxelBlock>& blocks);

    /**
     * Drain every component's editQueue, applying COW forks and rebuilding the touched chunks'
     * pool blobs. CPU-only -- the GPU textures still reference the old blob ranges; the caller
     * must invoke rebuildSceneTextures (Phase 4) afterwards to see the edits on screen. Clears
     * every queue. Handles both Chunk (loose) and Grid components with cell bucketing.
     *
     * @param scene The scene to apply queued edits to.
     * @return The number of components whose queues were drained.
     */
    uint32_t updateScene(Scene& scene);
}

#endif