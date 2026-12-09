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

    namespace {
        const core::ivec3 FACES[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    }

    size_t dilateVoxels(VoxelWindow& window, core::ivec3 low, core::ivec3 high, const CellFilter& within) {
        return applyKernelPass(window, low, high, within, [](const VoxelWindow& w, core::ivec3 c, CellChange& change) {
            if (w.solidAt(c)) return false;
            for (const core::ivec3& step : FACES) {
                const core::ivec3 n = c + step;
                if (!w.contains(n) || !w.solid[w.index(n)]) continue;
                change = {true, w.slot[w.index(n)]};
                return true;
            }
            return false;
        });
    }

    size_t erodeVoxels(VoxelWindow& window, core::ivec3 low, core::ivec3 high, const CellFilter& within) {
        return applyKernelPass(window, low, high, within, [](const VoxelWindow& w, core::ivec3 c, CellChange& change) {
            if (!w.solidAt(c)) return false;
            for (const core::ivec3& step : FACES) {
                const core::ivec3 n = c + step;
                if (!w.contains(n) || w.solid[w.index(n)]) continue;
                change = {false, 0};
                return true;
            }
            return false;
        });
    }

    size_t smoothVoxels(VoxelWindow& window, core::ivec3 low, core::ivec3 high, SmoothSettings s,
                        const CellFilter& within) {
        const int k = s.kernelRadius < 1 ? 1 : s.kernelRadius;
        const int side = 2 * k + 1;
        const int threshold = s.threshold >= 0 ? s.threshold : (side * side * side) / 2;
        const int cutoff = s.minDisagreement < 1 ? 1 : s.minDisagreement;
        return applyKernelPass(window, low, high, within, [&](const VoxelWindow& w, core::ivec3 c, CellChange& change) {
            const bool solid = w.solidAt(c);
            int count = 0;
            for (int z = -k; z <= k; z++)
                for (int y = -k; y <= k; y++)
                    for (int x = -k; x <= k; x++) count += w.solidAt(c + core::ivec3(x, y, z)) ? 1 : 0;
            const bool shouldBeSolid = count > threshold;
            if (shouldBeSolid == solid) return false;
            const int disagreement = solid ? (threshold + 1 - count) : (count - threshold);
            if (disagreement < cutoff) return false;
            if (!shouldBeSolid) {
                change = {false, 0};
                return true;
            }
            uint8_t slots[27];
            int counts[27], seen = 0, best = 0;
            uint8_t bestSlot = 0;
            for (int z = -1; z <= 1; z++)
                for (int y = -1; y <= 1; y++)
                    for (int x = -1; x <= 1; x++) {
                        const core::ivec3 n = c + core::ivec3(x, y, z);
                        if (!w.solidAt(n)) continue;
                        const uint8_t found = w.slot[w.index(n)];
                        int i = 0;
                        while (i < seen && slots[i] != found) i++;
                        if (i == seen) { slots[seen] = found; counts[seen] = 0; seen++; }
                        if (++counts[i] > best) { best = counts[i]; bestSlot = found; }
                    }
            change = {true, bestSlot};
            return true;
        });
    }
}
