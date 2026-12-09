#include "utils/voxel_window.h"

#include "utils/blob_voxels.h"
#include "utils/component_space.h"
#include "utils/editing.h"
#include "utils/tile_table.h"

namespace projv::utils {
    WindowStatus readVoxelWindow(const Scene& scene, ComponentHandle component, core::ivec3 low, core::ivec3 high,
                                 int margin, VoxelWindow& window, size_t maxCells) {
        window.component = component;
        window.solid.clear();
        window.slot.clear();
        window.readSolid.clear();
        window.readSlot.clear();
        if (margin < 0 || high.x < low.x || high.y < low.y || high.z < low.z) return WindowStatus::Invalid;
        const ComponentSpace space = componentSpace(scene, component);
        if (!space.valid || space.resolution <= 0) return WindowStatus::Invalid;

        window.coreLow = low;
        window.coreHigh = high;
        window.margin = margin;
        window.low = low - core::ivec3(margin);
        window.high = high + core::ivec3(margin);
        window.size = window.high - window.low + core::ivec3(1);
        const size_t cells = size_t(window.size.x) * size_t(window.size.y) * size_t(window.size.z);
        if (cells > maxCells) return WindowStatus::TooLarge;
        window.solid.assign(cells, 0);
        window.slot.assign(cells, 0);

        // Block by block, each block's part of the box at once: the tile table walks only the bricks
        // the box reaches, so a window costs its own volume, not a descent per cell.
        for (const ComponentBlock& block : componentBlocks(scene, component)) {
            const Chunk& chunk = scene.chunks[block.chunk];
            if (chunk.geometryPoolIndex < 0 || size_t(chunk.geometryPoolIndex) >= scene.geometryPool.size()) continue;
            const core::ivec3 blockHigh = block.origin + core::ivec3(int(chunk.header.resolution) - 1);
            const core::ivec3 a = core::max(window.low, block.origin), b = core::min(window.high, blockHigh);
            if (a.x > b.x || a.y > b.y || a.z > b.z) continue;
            const GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
            if (blobEmpty(blob)) continue;
            forEachTileVoxelIn(blobTiles(blob), a - block.origin, b - block.origin,
                               [&](core::ivec3 local, uint8_t slot) {
                                   const size_t i = window.index(local + block.origin);
                                   window.solid[i] = 1;
                                   window.slot[i] = slot;
                               });
        }
        window.readSolid = window.solid;
        window.readSlot = window.slot;
        return WindowStatus::Ok;
    }

    size_t writeVoxelWindow(Scene& scene, const VoxelWindow& window, bool coreOnly) {
        if (window.solid.empty() || window.readSolid.size() != window.solid.size()) return 0;
        std::vector<PendingVoxelOp> adds, removes;
        size_t i = 0;
        for (int z = window.low.z; z <= window.high.z; z++)
            for (int y = window.low.y; y <= window.high.y; y++)
                for (int x = window.low.x; x <= window.high.x; x++, i++) {
                    const bool now = window.solid[i] != 0, was = window.readSolid[i] != 0;
                    if (now == was && (!now || window.slot[i] == window.readSlot[i])) continue;
                    const core::ivec3 coord(x, y, z);
                    if (coreOnly && !window.inCore(coord)) continue;
                    if (now) {
                        PendingVoxelOp op{true, coord, 0u};
                        op.slot = window.slot[i];
                        adds.push_back(op);
                    } else {
                        removes.push_back({false, coord, 0u});
                    }
                }
        if (!removes.empty()) queueVoxelRemove(scene, window.component, removes);
        if (!adds.empty()) queueVoxelAdd(scene, window.component, adds);
        return adds.size() + removes.size();
    }
}
