#include "utils/blob_voxels.h"
#include "utils/editing.h"

#include "core/log.h"
#include "utils/voxel_math.h"
#include "utils/voxel_management.h"
#include "utils/material.h"
#include "utils/scene_query.h"

#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <functional>
#include <limits>
#include <tuple>
#include <glm/gtc/quaternion.hpp>

namespace projv::utils {
    namespace {
        // Lazily allocate Scene.dataReferences[dataRefID] for a component, deduped by
        // (sourcePath, resolution, voxelScale). For a Grid component the resolution and voxelScale
        // are read from the first populated cell of the grid.
        int32_t ensureDataReference(Scene& scene, ComponentRecord& comp) {
            if (comp.dataRefID >= 0) return comp.dataRefID;
            DataReference ref;
            ref.sourceDataPath = comp.sourcePath;
            if (comp.kind == ComponentKind::Chunk) {
                const Chunk& chunk = scene.chunks[comp.chunkHandle];
                ref.resolution     = chunk.header.resolution;
                ref.voxelScale     = chunk.header.voxelScale;
            } else {
                SceneGrid& grid = scene.grids[comp.gridIndex];
                ref.resolution = 256;
                ref.voxelScale = 0.01f;
                for (int32_t ci : grid.cellToChunk) {
                    if (ci >= 0) {
                        const Chunk& chunk = scene.chunks[ci];
                        ref.resolution = chunk.header.resolution;
                        ref.voxelScale = chunk.header.voxelScale;
                        break;
                    }
                }
            }
            for (int32_t i = 0; i < static_cast<int32_t>(scene.dataReferences.size()); ++i) {
                const DataReference& r = scene.dataReferences[i];
                if (r.sourceDataPath == ref.sourceDataPath &&
                    r.resolution == ref.resolution &&
                    r.voxelScale == ref.voxelScale) {
                    comp.dataRefID = i;
                    return i;
                }
            }
            comp.dataRefID = static_cast<int32_t>(scene.dataReferences.size());
            scene.dataReferences.push_back(std::move(ref));
            return comp.dataRefID;
        }

        // A batch of PendingVoxelOps as tile edits. Positions are in continuous component-space coords,
        // wrapped into the chunk's cube; colours are interned into the component's palette, and the local
        // slot is what the edit stores.
        std::vector<TileEdit> tileEditsFor(Scene& scene, uint32_t resolution, const std::vector<PendingVoxelOp>& ops,
                                           ComponentRecord& comp) {
            std::vector<TileEdit> edits;
            edits.reserve(ops.size());
            for (const PendingVoxelOp& op : ops) {
                const int32_t x = static_cast<int32_t>(floorMod(op.position.x, static_cast<int32_t>(resolution)));
                const int32_t y = static_cast<int32_t>(floorMod(op.position.y, static_cast<int32_t>(resolution)));
                const int32_t z = static_cast<int32_t>(floorMod(op.position.z, static_cast<int32_t>(resolution)));
                if (x < 0 || y < 0 || z < 0 || x >= static_cast<int32_t>(resolution) ||
                    y >= static_cast<int32_t>(resolution) || z >= static_cast<int32_t>(resolution)) {
                    continue;
                }
                TileEdit e;
                e.voxel = core::ivec3(x, y, z);
                e.add = op.isAdd;
                if (op.isAdd) e.slot = op.slot != INVALID_MATERIAL ? op.slot : internMaterial(scene, comp, "", op.packedColor);
                edits.push_back(e);
            }
            return edits;
        }

        // Apply edits to a single existing chunk: its tile table, changed in place (applyTileEdits) --
        // only the 16^3 blocks the edits touch are decoded and re-encoded.
void applyEditsToChunk(Scene& scene, Chunk& chunk,
                                const std::vector<PendingVoxelOp>& ops) {
            if (ops.empty()) return;

            int32_t oldIdx = chunk.geometryPoolIndex;
            int32_t newIdx = forkBlob(scene, oldIdx);
            chunk.geometryPoolIndex = newIdx;
            // forkBlob does NOT decrement the source blob's refCount on its fork-away branch (by
            // its own doc comment, that's the caller's job) -- without this, every edit to a shared
            // blob permanently leaks one refcount and that slot's GPU range/pool entry can never be
            // reclaimed. Only fires when a fork actually happened (newIdx != oldIdx); the sole-owner
            // edit-in-place branch returns oldIdx unchanged and must not release anything.
            if (newIdx != oldIdx) releaseBlob(scene, oldIdx);
            core::edit(" applyEditsToChunk: chunkHandle={} oldPool={} newPool={} ops={}",
                       chunk.cellIndex, oldIdx, newIdx, ops.size());

            ComponentHandle compHandle = INVALID_COMPONENT_HANDLE;
            if (chunk.gridIndex >= 0 && static_cast<size_t>(chunk.gridIndex) < scene.grids.size())
                compHandle = scene.grids[chunk.gridIndex].componentHandle;
            else
                compHandle = chunk.componentHandle;
            assert(compHandle < scene.components.size());
            ComponentRecord& comp = scene.components[compHandle];

            GeometryBlob& blob = scene.geometryPool[chunk.geometryPoolIndex];
            uint32_t res = chunk.header.resolution;
            const std::vector<TileEdit> edits = tileEditsFor(scene, res, ops, comp);
            if (blob.gpuEdited) {   // the GPU's to apply (graphics/gpu_edit.h): it writes the table back
                blob.gpuPendingEdits.insert(blob.gpuPendingEdits.end(), edits.begin(), edits.end());
                return;
            }
            TileTable& tiles = editBlobTiles(blob, res);
            applyTileEdits(tiles, edits);
            blob.brickMap.reset();   // an authoring path's; stale now

            core::edit(" applyEditsToChunk: done res={} leaves={} materials={}",
                       chunk.header.resolution, tiles.partialBricks, tiles.materials.size());
        }

        // Drain one component's queue. Handles both Chunk (loose) and Grid components.
        bool applyComponentQueue(Scene& scene, ComponentHandle h) {
            ComponentRecord& comp = scene.components[h];
            if (comp.editQueue.ops.empty()) return true;

            // P6: Asset components should never have edit ops, but be defensive.
            if (comp.kind == ComponentKind::Asset) {
                comp.editQueue.ops.clear();
                return true;
            }

            // A block that is not loaded (utils/scene_loading.h) is not empty: an edit there would
            // overwrite voxels this scene has not read. Its ops are dropped, and said so.
            if (comp.kind == ComponentKind::Chunk && comp.chunkHandle >= scene.chunks.size()) {
                core::warn("updateScene: {} edit(s) to '{}' dropped: its block is not loaded",
                           comp.editQueue.ops.size(), comp.name);
                comp.editQueue.ops.clear();
                return true;
            }

            ensureDataReference(scene, comp);
            uint32_t res = scene.dataReferences[comp.dataRefID].resolution;

            if (comp.kind == ComponentKind::Grid && comp.gridIndex >= 0) {
                const SceneGrid& g = scene.grids[size_t(comp.gridIndex)];
                size_t before = comp.editQueue.ops.size();
                std::erase_if(comp.editQueue.ops, [&](const PendingVoxelOp& op) {
                    core::ivec3 cell(floorDiv(op.position.x, int32_t(res)), floorDiv(op.position.y, int32_t(res)),
                                     floorDiv(op.position.z, int32_t(res)));
                    core::ivec3 local = cell - g.originCellCoord;
                    if (glm::any(glm::lessThan(local, core::ivec3(0))) || glm::any(glm::greaterThanEqual(local, g.dims))) return false;
                    return g.cellToChunk[size_t(local.x + g.dims.x * (local.y + g.dims.y * local.z))] == CELL_NOT_LOADED;
                });
                if (comp.editQueue.ops.size() != before) {
                    core::warn("updateScene: {} edit(s) to '{}' dropped: their cells are not loaded",
                               before - comp.editQueue.ops.size(), comp.name);
                }
            }

            // Removing a voxel where there is no geometry removes nothing, so such ops are dropped
            // here, before anything acts on where they point: outside a chunk's cube they would
            // convert it to a grid, and outside a grid's cells (or in a cell with no chunk) they would
            // grow the grid and create empty cells -- cells with no geometry, which is not a state
            // anything downstream expects. Adds are untouched: placing a voxel is what grows things.
            std::erase_if(comp.editQueue.ops, [&](const PendingVoxelOp& op) {
                if (op.isAdd) return false;
                if (comp.kind == ComponentKind::Chunk)
                    return glm::any(glm::lessThan(op.position, core::ivec3(0))) ||
                           glm::any(glm::greaterThanEqual(op.position, core::ivec3(int32_t(res))));
                if (comp.kind != ComponentKind::Grid || comp.gridIndex < 0) return false;
                const SceneGrid& g = scene.grids[size_t(comp.gridIndex)];
                core::ivec3 cell(floorDiv(op.position.x, int32_t(res)), floorDiv(op.position.y, int32_t(res)),
                                 floorDiv(op.position.z, int32_t(res)));
                core::ivec3 local = cell - g.originCellCoord;
                if (glm::any(glm::lessThan(local, core::ivec3(0))) || glm::any(glm::greaterThanEqual(local, g.dims))) return true;
                return g.cellToChunk[size_t(local.x + g.dims.x * (local.y + g.dims.y * local.z))] < 0;
            });
            if (comp.editQueue.ops.empty()) return true;

            if (comp.kind == ComponentKind::Chunk) {
                Chunk& chunk = scene.chunks[comp.chunkHandle];

                // P3: Check if any op overflows the chunk's resolution. If so, convert to Grid.
                bool overflows = false;
                for (const auto& op : comp.editQueue.ops) {
                    if (op.position.x >= static_cast<int32_t>(res) ||
                        op.position.y >= static_cast<int32_t>(res) ||
                        op.position.z >= static_cast<int32_t>(res) ||
                        op.position.x < 0 || op.position.y < 0 || op.position.z < 0) {
                        overflows = true;
                        break;
                    }
                }

                // A chunk the GPU edits keeps its cube (graphics/gpu_edit.h): what lies outside it is dropped, said so.
                const int32_t pool = chunk.geometryPoolIndex;
                if (overflows && pool >= 0 && size_t(pool) < scene.geometryPool.size() && scene.geometryPool[size_t(pool)].gpuEdited) {
                    const size_t before = comp.editQueue.ops.size();
                    std::erase_if(comp.editQueue.ops, [&](const PendingVoxelOp& op) {
                        return glm::any(glm::lessThan(op.position, core::ivec3(0))) ||
                               glm::any(glm::greaterThanEqual(op.position, core::ivec3(int32_t(res))));
                    });
                    core::warn("updateScene: {} edit(s) to '{}' dropped: outside its cube, which the GPU edits",
                               before - comp.editQueue.ops.size(), comp.name);
                    overflows = false;
                    if (comp.editQueue.ops.empty()) return true;
                }

                if (overflows) {
                    core::edit(" Chunk overflow detected at chunkHandle={} res={} -- converting to Grid",
                               comp.chunkHandle, res);
                    convertChunkToGrid(scene, h);
                    core::edit(" Chunk converted: new gridIndex={} dims=({},{},{})",
                               scene.components[h].gridIndex,
                               scene.grids[scene.components[h].gridIndex].dims.x,
                               scene.grids[scene.components[h].gridIndex].dims.y,
                               scene.grids[scene.components[h].gridIndex].dims.z);
                    // Fall through to Grid path below with the same editQueue.
                } else {
                    core::edit(" Chunk path: processing {} ops on chunkHandle={} res={}",
                               comp.editQueue.ops.size(), comp.chunkHandle, res);
                    applyEditsToChunk(scene, chunk, comp.editQueue.ops);
                    comp.editQueue.ops.clear();
                    return true;
                }
            }

            // --- Grid component path ---
            SceneGrid& grid = scene.grids[comp.gridIndex];

            // 1. Compute overall cell bounds across all ops.
            //
            // Seeded with the grid's *absolute* extent, not with (0, dims-1). An op's cell coordinate
            // comes from floorDiv against the component's continuous voxel space, so it is absolute;
            // the grid's low corner in that space is originCellCoord, which is only (0,0,0) until the
            // first downward expansion moves it. Mixing the two frames made every later edit look
            // like it fell below the grid, so expandGridToInclude grew the grid by another cell every
            // time -- once per frame of a sculpt or extrude drag. See expandGridToInclude below.
            core::ivec3 overallNewMin = grid.originCellCoord;
            core::ivec3 overallNewMax = grid.originCellCoord + grid.dims - core::ivec3(1);
            for (const auto& op : comp.editQueue.ops) {
                core::ivec3 cellCoord(
                    floorDiv(op.position.x, static_cast<int32_t>(res)),
                    floorDiv(op.position.y, static_cast<int32_t>(res)),
                    floorDiv(op.position.z, static_cast<int32_t>(res))
                );
                overallNewMin = core::ivec3(
                    std::min(overallNewMin.x, cellCoord.x),
                    std::min(overallNewMin.y, cellCoord.y),
                    std::min(overallNewMin.z, cellCoord.z)
                );
                overallNewMax = core::ivec3(
                    std::max(overallNewMax.x, cellCoord.x),
                    std::max(overallNewMax.y, cellCoord.y),
                    std::max(overallNewMax.z, cellCoord.z)
                );
            }
            core::edit(" Grid path: comp={} ops={} res={} cellBounds min=({},{},{}) max=({},{},{})",
                       h, comp.editQueue.ops.size(), res,
                       overallNewMin.x, overallNewMin.y, overallNewMin.z,
                       overallNewMax.x, overallNewMax.y, overallNewMax.z);

            // 2. Expand grid to include both extremes.
            expandGridToInclude(grid, overallNewMax, scene, comp.gridIndex);
            expandGridToInclude(grid, overallNewMin, scene, comp.gridIndex);

            // 3. The cell coordinate at grid.origin after expansion.
            core::ivec3 originCell = grid.originCellCoord;

            // 4. Bucket by cell.
            std::unordered_map<int, std::vector<PendingVoxelOp>> perCellOps;
            for (const auto& op : comp.editQueue.ops) {
                core::ivec3 cellCoord(
                    floorDiv(op.position.x, static_cast<int32_t>(res)),
                    floorDiv(op.position.y, static_cast<int32_t>(res)),
                    floorDiv(op.position.z, static_cast<int32_t>(res))
                );
                int lin = (cellCoord.x - originCell.x)
                          + grid.dims.x * ((cellCoord.y - originCell.y)
                                           + grid.dims.y * (cellCoord.z - originCell.z));
                perCellOps[lin].push_back(op);
            }

            // 5. Collect all unique cell indices.
            std::unordered_set<int> allCells;
            for (const auto& pair : perCellOps) allCells.insert(pair.first);

            // 6. Apply per cell.
            for (int lin : allCells) {
                int32_t chunkIdx = grid.cellToChunk[lin];
                const auto& ops = perCellOps[lin];

                core::edit(" Grid path: cell lin={} chunkIdx={} ops={} dims=({},{},{}) originCell=({},{},{})",
                           lin, chunkIdx, ops.size(),
                           grid.dims.x, grid.dims.y, grid.dims.z,
                           originCell.x, originCell.y, originCell.z);

                if (chunkIdx < 0) {
                    // New cell: create an empty chunk and populate from ops.
                    int iz = lin / (grid.dims.x * grid.dims.y);
                    int iy = (lin / grid.dims.x) % grid.dims.y;
                    int ix = lin % grid.dims.x;

                    core::vec3 chunkPos = grid.origin
                        + glm::mat3_cast(grid.rotation) * (core::vec3(ix, iy, iz) * grid.cellSize);

                    ChunkHeader newHdr;
                    newHdr.chunkID    = 0;
                    newHdr.position   = chunkPos;
                    newHdr.scale      = grid.cellSize;
                    newHdr.voxelScale = scene.dataReferences[comp.dataRefID].voxelScale;
                    newHdr.resolution = res;
                    newHdr.rotation   = grid.rotation;

                    Chunk newChunk = createChunk(newHdr);
                    newChunk.gridIndex       = comp.gridIndex;
                    newChunk.cellIndex       = lin;
                    newChunk.componentHandle = h;

                    // Create brick map and apply initial adds.
                    // Wrap op positions to cell-local coordinates (ops are in
                    // global component-space; the cell covers [cellOrigin, cellOrigin+res)).
                    core::ivec3 brickDims = computeBrickDims(res);
                    auto brickMap = createVoxelBrickMap(brickDims);
                    for (const auto& op : ops) {
                        if (op.isAdd) {
                            int32_t lx = static_cast<int32_t>(floorMod(op.position.x, static_cast<int32_t>(res)));
                            int32_t ly = static_cast<int32_t>(floorMod(op.position.y, static_cast<int32_t>(res)));
                            int32_t lz = static_cast<int32_t>(floorMod(op.position.z, static_cast<int32_t>(res)));
                            uint8_t slot = op.slot != INVALID_MATERIAL ? op.slot : internMaterial(scene, comp, "", op.packedColor);
                            brickMapSetVoxel(*brickMap, lx, ly, lz, slot);
                        }
                    }

                    core::edit(" Grid path: creating new chunk lin={} pos=({},{},{}) initRes={} ops={}",
                               lin, chunkPos.x, chunkPos.y, chunkPos.z,
                               newHdr.resolution, ops.size());

                    updateChunkFromBrickMap(newChunk, *brickMap);

                    std::vector<uint8_t> bakedMaterialIDs;
                    bakeMaterialsFromBrickMap(newChunk.geometryData, bakedMaterialIDs, *brickMap);

                    core::edit(" Grid path: after updateChunkFromBrickMap: finalRes={} scale={} geomNodes={} materialIDs={}",
                               newChunk.header.resolution, newChunk.header.scale,
                               newChunk.geometryData.size() / 3,
                               bakedMaterialIDs.size());

                    internChunkGeometry(scene, newChunk);

                    if (newChunk.geometryPoolIndex >= 0) {
                        GeometryBlob& newBlob = scene.geometryPool[newChunk.geometryPoolIndex];
                        setBlobTreeMaterials(newBlob, std::move(bakedMaterialIDs));
                        newBlob.brickMap = std::move(brickMap);
                    }

                    ChunkHandle newHandle = allocateChunkSlot(scene, std::move(newChunk));
                    grid.cellToChunk[lin] = static_cast<int32_t>(newHandle);

                    core::edit(" Grid path: created new chunk handle={} at cell lin={} pos=({},{},{}) res={}",
                               newHandle, lin, chunkPos.x, chunkPos.y, chunkPos.z,
                               newHdr.resolution);
                } else {
                    // Existing cell: COW fork + apply edits via brick map.
                    Chunk& existingChunk = scene.chunks[chunkIdx];
                    core::edit(" Grid path: editing existing chunk handle={} cellLin={} pool={} oldRes={} forcing to {}",
                               chunkIdx, existingChunk.cellIndex,
                               existingChunk.geometryPoolIndex,
                               existingChunk.header.resolution, res);
                    existingChunk.header.resolution = res;
                    applyEditsToChunk(scene, existingChunk, ops);
                }
            }

            comp.editQueue.ops.clear();
            return true;
        }
    } // anon

    void expandGridToInclude(SceneGrid& grid, core::ivec3 cellCoord,
                             Scene& scene, int gridIndex) {
        (void)gridIndex;
        core::ivec3 oldDims = grid.dims;
        core::ivec3 oldOriginCell = grid.originCellCoord;
        // **Absolute cell coordinates throughout, not grid indices.** The grid covers
        // [originCellCoord, originCellCoord + dims - 1]; comparing against [0, dims - 1] instead is
        // only the same thing while originCellCoord is still (0,0,0), and the whole reason this
        // function exists is to move it off (0,0,0). Once it had moved, a cell the grid *already
        // held* still compared as "below the origin", so every call expanded again: one more cell,
        // one more step of originCellCoord, one more cellSize off grid.origin, and every existing
        // cell re-indexed one slot up. A sculpt or extrude drag calls this once a frame, so a couple
        // of seconds of dragging walked a component's geometry tens of thousands of voxels away from
        // its own transform. Written this way the call is idempotent, which is what it always
        // claimed to be: expanding to include a cell already covered now returns without touching
        // anything.
        core::ivec3 oldMaxCell = oldOriginCell + grid.dims - core::ivec3(1);
        core::ivec3 newMin(
            std::min(oldOriginCell.x, cellCoord.x),
            std::min(oldOriginCell.y, cellCoord.y),
            std::min(oldOriginCell.z, cellCoord.z)
        );
        core::ivec3 newMax(
            std::max(oldMaxCell.x, cellCoord.x),
            std::max(oldMaxCell.y, cellCoord.y),
            std::max(oldMaxCell.z, cellCoord.z)
        );
        core::ivec3 newDims = newMax - newMin + core::ivec3(1);
        if (newDims == grid.dims && newMin == oldOriginCell) return;

        core::edit(" expandGridToInclude: cellCoord=({},{},{}) oldDims=({},{},{}) newDims=({},{},{}) newMin=({},{},{}) oldOriginCell=({},{},{})",
                   cellCoord.x, cellCoord.y, cellCoord.z,
                   oldDims.x, oldDims.y, oldDims.z,
                   newDims.x, newDims.y, newDims.z,
                   newMin.x, newMin.y, newMin.z,
                   oldOriginCell.x, oldOriginCell.y, oldOriginCell.z);

        // How far every existing cell slides up the index axis: old index x holds absolute cell
        // oldOriginCell.x + x, whose new index is that minus newMin.x.
        core::ivec3 shift = oldOriginCell - newMin;

        std::vector<int32_t> newMap(newDims.x * newDims.y * newDims.z, -1);
        for (int z = 0; z < grid.dims.z; z++) {
            for (int y = 0; y < grid.dims.y; y++) {
                for (int x = 0; x < grid.dims.x; x++) {
                    int oldLin = x + grid.dims.x * (y + grid.dims.y * z);
                    int newLin = (x + shift.x) + newDims.x * ((y + shift.y) + newDims.y * (z + shift.z));
                    newMap[newLin] = grid.cellToChunk[oldLin];
                    if (grid.cellToChunk[oldLin] >= 0)
                        scene.chunks[grid.cellToChunk[oldLin]].cellIndex = newLin;
                }
            }
        }

        // grid.origin is the corner of cell *index* zero, so it moves with the low corner while every
        // existing cell keeps its world position. The invariant this maintains -- the one
        // rebakeSubtree and dataFileFromComponent both depend on -- is
        //     grid.origin == componentWorldPosition + rotation * (originCellCoord * cellSize)
        grid.origin += glm::mat3_cast(grid.rotation) *
                       (core::vec3(newMin - oldOriginCell) * grid.cellSize);
        grid.originCellCoord = newMin;
        grid.dims = newDims;
        grid.cellToChunk = std::move(newMap);
    }

    void convertChunkToGrid(Scene& scene, ComponentHandle compHandle) {
        ComponentRecord& comp = scene.components[compHandle];
        Chunk& chunk = scene.chunks[comp.chunkHandle];

        core::trace("convertChunkToGrid: comp={} chunkHandle={} position=({},{},{})",
                    compHandle, comp.chunkHandle,
                    chunk.header.position.x, chunk.header.position.y, chunk.header.position.z);

        SceneGrid g;
        g.origin    = chunk.header.position;
        g.cellSize  = chunk.header.scale;
        // Carried over unchanged: the conversion doesn't touch the transform, so the
        // transform-independent size stays what the chunk's was (see Chunk::nativeScale). Left at
        // its default 0 here, a later transform edit's scale extraction would zero this grid's
        // cellSize on the very first rebake.
        g.nativeCellSize = chunk.nativeScale;
        g.rotation  = chunk.header.rotation;
        g.dims      = core::ivec3(1);
        g.cellToChunk = {static_cast<int32_t>(comp.chunkHandle)};
        g.rendered  = comp.rendered;   // a hidden chunk stays hidden as a grid

        int32_t gridIdx = static_cast<int32_t>(scene.grids.size());
        chunk.gridIndex = gridIdx;
        chunk.cellIndex = 0;
        g.componentHandle = compHandle;
        scene.grids.push_back(std::move(g));

        // Remove from loose chunk tracking.
        auto it = std::find(scene.looseChunks.begin(), scene.looseChunks.end(), comp.chunkHandle);
        if (it != scene.looseChunks.end()) {
            scene.looseChunks.erase(it);
            scene.looseChunkCount = static_cast<uint32_t>(scene.looseChunks.size());
        }

        comp.kind = ComponentKind::Grid;
        comp.gridIndex = gridIdx;

        core::trace("convertChunkToGrid: done gridIndex={} looseCount={}",
                    gridIdx, scene.looseChunkCount);
        // chunkHandle stays valid — points at the chunk now resident in grid cell 0.
    }

    bool queueVoxelAdd(Scene& scene, ComponentHandle h,
                       const std::vector<PendingVoxelOp>& voxels) {
        if (h >= scene.components.size()) return false;
        auto& q = scene.components[h].editQueue.ops;
        q.reserve(q.size() + voxels.size());
        for (auto v : voxels) { v.isAdd = true; q.push_back(v); }
        return true;
    }

    bool queueVoxelRemove(Scene& scene, ComponentHandle h,
                          const std::vector<PendingVoxelOp>& voxels) {
        if (h >= scene.components.size()) return false;
        auto& q = scene.components[h].editQueue.ops;
        q.reserve(q.size() + voxels.size());
        for (auto v : voxels) { v.isAdd = false; q.push_back(v); }
        return true;
    }

    uint32_t updateScene(Scene& scene) {
        uint32_t processed = 0;
        for (ComponentHandle h = 0; h < scene.components.size(); ++h) {
            if (scene.components[h].editQueue.ops.empty()) continue;
            core::edit("updateScene: draining queue for component[{}] name=\"{}\" ops={}",
                       h, scene.components[h].name,
                       scene.components[h].editQueue.ops.size());
            if (applyComponentQueue(scene, h)) ++processed;
        }
        if (processed > 0)
            core::edit("updateScene: processed {} component edit queues", processed);
        return processed;
    }

    namespace {
        // A voxel keyed by where it is: chunk 24 bits, its 16^3 block in the chunk 28, its cell 12; and the
        // slot it is given (for placing).
        struct Keyed { uint64_t key; uint8_t slot; };

        // The voxels of `positions` in the component's loaded chunks, keyed and sorted by chunk, block, cell
        // (radix, 16 bits a pass), one of each place (the last named). False if they cannot be keyed (not on
        // the 16^3 grid, or too big to key): the caller goes through the queue.
        // A voxel's key (chunk << 40 | block << 12 | cell), if it is in a loaded chunk of the component. `res`
        // is a multiple of 16 that keyVoxels has checked; a grid component has a grid.
        bool keyOf(const Scene& scene, const ComponentRecord& comp, int32_t res, core::ivec3 p, uint64_t& key) {
            const uint64_t blocksPerAxis = uint64_t(res / 16);
            int32_t chunk = -1;
            core::ivec3 local = p;
            if (comp.kind == ComponentKind::Chunk) {
                if (glm::any(glm::lessThan(p, core::ivec3(0))) || glm::any(glm::greaterThanEqual(p, core::ivec3(res)))) return false;
                chunk = int32_t(comp.chunkHandle);
            } else {
                const SceneGrid& g = scene.grids[size_t(comp.gridIndex)];
                const core::ivec3 cell(floorDiv(p.x, res), floorDiv(p.y, res), floorDiv(p.z, res));
                const core::ivec3 l = cell - g.originCellCoord;
                if (glm::any(glm::lessThan(l, core::ivec3(0))) || glm::any(glm::greaterThanEqual(l, g.dims))) return false;
                chunk = g.cellToChunk[size_t(l.x + g.dims.x * (l.y + g.dims.y * l.z))];
                local = p - cell * res;
            }
            if (chunk < 0 || size_t(chunk) >= scene.chunks.size()) return false;
            const core::ivec3 b = local / 16, c = local % 16;
            const uint64_t block = uint64_t(b.x) + blocksPerAxis * (uint64_t(b.y) + blocksPerAxis * uint64_t(b.z));
            key = (uint64_t(chunk) << 40) | (block << 12) | uint64_t(c.x + 16 * (c.y + 16 * c.z));
            return true;
        }

        bool keyVoxels(Scene& scene, ComponentRecord& comp, int32_t res, const std::vector<core::ivec3>& positions,
                       const std::vector<uint8_t>* slots, std::vector<Keyed>& out) {
            out.clear();
            if (res < 16 || res % 16 != 0) return false;
            const uint64_t blocksPerAxis = uint64_t(res / 16);
            if (blocksPerAxis * blocksPerAxis * blocksPerAxis >= (1ull << 28) || scene.chunks.size() >= (1ull << 24)) return false;
            if (comp.kind != ComponentKind::Chunk && comp.gridIndex < 0) return false;
            out.reserve(positions.size());
            for (size_t i = 0; i < positions.size(); i++) {
                uint64_t key;
                if (keyOf(scene, comp, res, positions[i], key)) out.push_back({key, slots ? (*slots)[i] : uint8_t(0)});
            }
            // Stable radix sort: of one place named twice, the last stays last.
            std::vector<Keyed> spare(out.size());
            std::vector<uint32_t> count(1u << 16);
            for (int shift = 0; shift < 64; shift += 16) {
                std::fill(count.begin(), count.end(), 0u);
                for (const Keyed& k : out) count[(k.key >> shift) & 0xFFFF]++;
                if (!out.empty() && count[(out[0].key >> shift) & 0xFFFF] == out.size()) continue;   // all one digit
                uint32_t sum = 0;
                for (uint32_t& c : count) { const uint32_t n = c; c = sum; sum += n; }
                for (const Keyed& k : out) spare[count[(k.key >> shift) & 0xFFFF]++] = k;
                out.swap(spare);
            }
            size_t w = 0;
            for (size_t i = 0; i < out.size(); i++) {
                if (w > 0 && out[w - 1].key == out[i].key) out[w - 1] = out[i];
                else out[w++] = out[i];
            }
            out.resize(w);
            return true;
        }

        // Edits each chunk the keyed voxels are in, a block at a time: `whole` for a block all of whose 4096
        // are named (`wholeOf` says how, or Cells), else each named cell set to `cellOf(keyed)`.
        // A whole block to edit, keyed as a voxel is with cell 0: Clear or FillEmpty with its slot.
        // A block to edit, keyed as a voxel is with cell 0: Clear or FillEmpty with its slot when whole, else its
        // named cells (slot + 1) set (placing) or cleared.
        struct WholeBlock { uint64_t key; TileBlockOp::Kind kind; uint8_t slot; const std::array<uint16_t, 4096>* cells = nullptr; };

        void editKeyed(Scene& scene, int32_t res, const std::vector<Keyed>& keyed,
                       const std::function<bool(const Keyed* first, const Keyed* last, TileBlockOp& op)>& wholeOf,
                       uint16_t (*cellOf)(const Keyed&), const std::vector<WholeBlock>& whole = {}, bool placing = false) {
            const uint32_t blocksPerAxis = uint32_t(res / 16);
            auto blockOf = [&](uint64_t key) {
                const uint32_t i = uint32_t((key >> 12) & 0xFFFFFFF);
                return core::ivec3(int(i % blocksPerAxis), int(i / blocksPerAxis % blocksPerAxis), int(i / (blocksPerAxis * blocksPerAxis)));
            };
            // Chunk by chunk, in order: those with voxels, those with whole blocks, or both.
            size_t first = 0, wholeAt = 0;
            while (first < keyed.size() || wholeAt < whole.size()) {
                const uint64_t chunkKey = std::min(first < keyed.size() ? keyed[first].key >> 40 : ~0ull,
                                                   wholeAt < whole.size() ? whole[wholeAt].key >> 40 : ~0ull);
                size_t last = first;
                while (last < keyed.size() && keyed[last].key >> 40 == chunkKey) last++;
                Chunk& chunk = scene.chunks[size_t(chunkKey)];
                std::vector<TileBlockOp> ops;
                std::vector<std::pair<uint64_t, const std::array<uint16_t, 4096>*>> partial;   // (block, cells), in block order
                for (; wholeAt < whole.size() && whole[wholeAt].key >> 40 == chunkKey; wholeAt++) {
                    TileBlockOp op;
                    op.block = blockOf(whole[wholeAt].key);
                    op.kind = whole[wholeAt].cells ? TileBlockOp::Cells : whole[wholeAt].kind;
                    op.slot = whole[wholeAt].slot;
                    ops.push_back(op);
                    if (whole[wholeAt].cells) partial.push_back({(whole[wholeAt].key >> 12) & 0xFFFFFFF, whole[wholeAt].cells});
                }
                const size_t wholeOps = ops.size();
                std::vector<std::pair<size_t, size_t>> ranges;   // each block's voxels in `keyed`, in block order
                for (size_t i = first; i < last;) {
                    size_t j = i;
                    while (j < last && keyed[j].key >> 12 == keyed[i].key >> 12) j++;
                    TileBlockOp op;
                    op.block = blockOf(keyed[i].key);
                    op.kind = TileBlockOp::Cells;
                    if (j - i == 4096) wholeOf(&keyed[i], &keyed[j - 1] + 1, op);
                    ops.push_back(op);
                    ranges.push_back({i, j});
                    i = j;
                }
                // As applyEditsToChunk: a shared blob is forked, and the one forked from released.
                const int32_t oldIdx = chunk.geometryPoolIndex;
                const int32_t newIdx = forkBlob(scene, oldIdx);
                chunk.geometryPoolIndex = newIdx;
                if (newIdx != oldIdx) releaseBlob(scene, oldIdx);
                GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
                if (blob.gpuEdited) {
                    // The GPU's to apply (graphics/gpu_edit.h), as applyEditsToChunk hands it the queue's: a voxel an
                    // edit, a whole block its 4096 (placed whole, as through the queue).
                    std::vector<TileEdit>& out = blob.gpuPendingEdits;
                    auto voxelOf = [](core::ivec3 block, size_t c) { return block * 16 + core::ivec3(int(c & 15), int((c >> 4) & 15), int(c >> 8)); };
                    for (size_t i = 0; i < wholeOps; i++) {
                        const TileBlockOp& op = ops[i];
                        if (op.kind == TileBlockOp::Cells) {   // the cells a block names
                            const uint64_t want = uint64_t(op.block.x) + blocksPerAxis * (uint64_t(op.block.y) + blocksPerAxis * uint64_t(op.block.z));
                            for (const auto& [key, named] : partial)
                                if (key == want)
                                    for (size_t c = 0; c < 4096; c++)
                                        if (const uint16_t v = (*named)[c]) out.push_back({voxelOf(op.block, c), placing, uint8_t(placing ? v - 1 : 0)});
                            continue;
                        }
                        const bool add = op.kind != TileBlockOp::Clear;
                        for (size_t c = 0; c < 4096; c++) out.push_back({voxelOf(op.block, c), add, add ? op.slot : uint8_t(0)});
                    }
                    for (const auto& [from, to] : ranges)
                        for (size_t k = from; k < to; k++) {
                            const uint16_t v = cellOf(keyed[k]);
                            out.push_back({voxelOf(blockOf(keyed[k].key), size_t(keyed[k].key & 0xFFF)), v != 0, uint8_t(v ? v - 1 : 0)});
                        }
                    first = last;
                    continue;
                }
                TileTable& tiles = editBlobTiles(blob, uint32_t(res));
                editTileBlocks(tiles, ops, [&](core::ivec3 block, TileBlockCells& cells) {
                    const uint64_t want = uint64_t(block.x) + blocksPerAxis * (uint64_t(block.y) + blocksPerAxis * uint64_t(block.z));
                    // Named by a block (twice if named twice: setting a cell is the same each time).
                    for (auto p = std::lower_bound(partial.begin(), partial.end(), std::make_pair(want, (const std::array<uint16_t, 4096>*)nullptr));
                         p != partial.end() && p->first == want; ++p)
                        for (size_t i = 0; i < 4096; i++)
                            if (const uint16_t c = (*p->second)[i]) cells[i] = placing ? c : uint16_t(0);
                    auto it = std::lower_bound(ranges.begin(), ranges.end(), want, [&](const std::pair<size_t, size_t>& r, uint64_t k) {
                        return ((keyed[r.first].key >> 12) & 0xFFFFFFF) < k;
                    });
                    if (it == ranges.end() || ((keyed[it->first].key >> 12) & 0xFFFFFFF) != want) return;
                    for (size_t k = it->first; k < it->second; k++) cells[keyed[k].key & 0xFFF] = cellOf(keyed[k]);
                });
                blob.brickMap.reset();
                first = last;
            }
        }
    }

    namespace {
        // Whole blocks keyed (cell 0), sorted, one of each; false as keyVoxels.
        bool keyBlocks(Scene& scene, ComponentRecord& comp, int32_t res, const std::vector<VoxelBlock>& blocks,
                       TileBlockOp::Kind kind, std::vector<WholeBlock>& out) {
            out.clear();
            if (blocks.empty()) return true;
            if (res < 16 || res % 16 != 0 || (comp.kind != ComponentKind::Chunk && comp.gridIndex < 0)) return false;
            for (const VoxelBlock& b : blocks) {
                if (b.corner.x % 16 || b.corner.y % 16 || b.corner.z % 16) return false;
                uint64_t key;
                if (keyOf(scene, comp, res, b.corner, key)) out.push_back({key, kind, b.slot, b.cells.get()});
            }
            std::stable_sort(out.begin(), out.end(), [](const WholeBlock& a, const WholeBlock& b) { return a.key < b.key; });
            return true;
        }
        // Each voxel of `blocks`, through the queue.
        void queueBlocks(const ComponentRecord& comp, const std::vector<VoxelBlock>& blocks, bool add, std::vector<PendingVoxelOp>& ops) {
            for (const VoxelBlock& b : blocks)
                forEachBlockVoxel(b, [&](core::ivec3 p, uint8_t s) {
                    ops.push_back({add, p, add && s < comp.materialPalette.size() ? comp.materialPalette[s].packedColor : 0u, s});
                });
        }
    }

    uint64_t removeVoxelsNow(Scene& scene, ComponentHandle h, const std::vector<core::ivec3>& voxels) {
        return removeVoxelsNow(scene, h, voxels, {});
    }

    uint64_t removeVoxelsNow(Scene& scene, ComponentHandle h, const std::vector<core::ivec3>& voxels, const std::vector<VoxelBlock>& blocks) {
        if (h >= scene.components.size() || (voxels.empty() && blocks.empty())) return 0;
        ComponentRecord& comp = scene.components[h];
        if (comp.kind != ComponentKind::Chunk && comp.kind != ComponentKind::Grid) return 0;
        ensureDataReference(scene, comp);
        const int32_t res = int32_t(scene.dataReferences[comp.dataRefID].resolution);
        std::vector<Keyed> keyed;
        std::vector<WholeBlock> whole;
        if (!keyVoxels(scene, comp, res, voxels, nullptr, keyed) || !keyBlocks(scene, comp, res, blocks, TileBlockOp::Clear, whole)) {
            std::vector<PendingVoxelOp> ops;   // through the queue
            for (core::ivec3 p : voxels) ops.push_back({false, p, 0});
            queueBlocks(comp, blocks, false, ops);
            queueVoxelRemove(scene, h, ops);
            updateScene(scene);
            return ops.size();
        }
        editKeyed(scene, res, keyed, [](const Keyed*, const Keyed*, TileBlockOp& op) { op.kind = TileBlockOp::Clear; return true; },
                  [](const Keyed&) { return uint16_t(0); }, whole);
        uint64_t named = keyed.size();
        for (const VoxelBlock& b : blocks) named += b.cells ? b.count : 4096;
        return named;
    }

    uint64_t placeVoxelsNow(Scene& scene, ComponentHandle h, const std::vector<core::ivec3>& voxels, const std::vector<uint8_t>& slots) {
        return placeVoxelsNow(scene, h, voxels, slots, {});
    }

    uint64_t placeVoxelsNow(Scene& scene, ComponentHandle h, const std::vector<core::ivec3>& voxels, const std::vector<uint8_t>& slots,
                            const std::vector<VoxelBlock>& blocks) {
        if (h >= scene.components.size() || (voxels.empty() && blocks.empty()) || slots.size() != voxels.size()) return 0;
        ComponentRecord& comp = scene.components[h];
        if (comp.kind != ComponentKind::Chunk && comp.kind != ComponentKind::Grid) return 0;
        ensureDataReference(scene, comp);
        const int32_t res = int32_t(scene.dataReferences[comp.dataRefID].resolution);
        // Through the queue, one voxel a cell: what makes the cells (a grid grown, a chunk made a grid, a
        // cell's chunk made) is the queue's, and stays so.
        {
            std::vector<std::pair<std::tuple<int, int, int>, size_t>> cells;
            cells.reserve(voxels.size() / 64 + 1);
            std::tuple<int, int, int> lastCell{std::numeric_limits<int>::min(), 0, 0};
            // (cell, index): an index past the voxels is a block's.
            for (size_t i = 0; i < voxels.size() + blocks.size(); i++) {
                const core::ivec3 p = i < voxels.size() ? voxels[i] : blocks[i - voxels.size()].corner;
                const std::tuple<int, int, int> c{floorDiv(p.x, res), floorDiv(p.y, res), floorDiv(p.z, res)};
                if (c == lastCell) continue;
                lastCell = c;
                cells.push_back({c, i});
            }
            std::sort(cells.begin(), cells.end());
            std::vector<PendingVoxelOp> first;
            for (size_t i = 0; i < cells.size(); i++)
                if (i == 0 || cells[i].first != cells[i - 1].first) {
                    const size_t k = cells[i].second;
                    core::ivec3 p = k < voxels.size() ? voxels[k] : blocks[k - voxels.size()].corner;
                    uint8_t slot = k < voxels.size() ? slots[k] : blocks[k - voxels.size()].slot;
                    if (k >= voxels.size() && blocks[k - voxels.size()].cells) {   // one of its voxels, not its corner
                        const auto& named = *blocks[k - voxels.size()].cells;
                        size_t c = 0;
                        while (c < 4096 && !named[c]) c++;
                        if (c == 4096) continue;
                        p += core::ivec3(int(c & 15), int((c >> 4) & 15), int(c >> 8));
                        slot = uint8_t(named[c] - 1);
                    }
                    first.push_back({true, p, slot < comp.materialPalette.size() ? comp.materialPalette[slot].packedColor : 0u, slot});
                }
            queueVoxelAdd(scene, h, first);
            updateScene(scene);
        }
        ComponentRecord& now = scene.components[h];
        const int32_t resNow = int32_t(scene.dataReferences[now.dataRefID].resolution);
        std::vector<Keyed> keyed;
        std::vector<WholeBlock> whole;
        if (!keyVoxels(scene, now, resNow, voxels, &slots, keyed) || !keyBlocks(scene, now, resNow, blocks, TileBlockOp::FillEmpty, whole)) {
            std::vector<PendingVoxelOp> ops;   // through the queue
            auto colour = [&](uint8_t s) { return s < now.materialPalette.size() ? now.materialPalette[s].packedColor : 0u; };
            for (size_t i = 0; i < voxels.size(); i++) ops.push_back({true, voxels[i], colour(slots[i]), slots[i]});
            queueBlocks(now, blocks, true, ops);
            queueVoxelAdd(scene, h, ops);
            updateScene(scene);
            return ops.size();
        }
        editKeyed(scene, resNow, keyed,
                  [](const Keyed* a, const Keyed* b, TileBlockOp& op) {
                      for (const Keyed* k = a; k != b; k++)
                          if (k->slot != a->slot) return false;
                      op.kind = TileBlockOp::FillEmpty;   // a new block all one slot: a tile, never decoded
                      op.slot = a->slot;
                      return true;
                  },
                  [](const Keyed& k) { return uint16_t(k.slot + 1); }, whole, true);
        uint64_t named = keyed.size();
        for (const VoxelBlock& b : blocks) named += b.cells ? b.count : 4096;
        return named;
    }
} // namespace projv::utils