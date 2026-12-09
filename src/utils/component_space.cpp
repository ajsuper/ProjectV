#include "utils/component_space.h"

#include <cmath>

#include <glm/gtc/quaternion.hpp>

#include "utils/loose_bvh.h"
#include "utils/voxel_math.h"

namespace projv::utils {
    ComponentSpace componentSpace(const Scene& scene, ComponentHandle component) {
        ComponentSpace space;
        if (component >= scene.components.size()) return space;
        const ComponentRecord& record = scene.components[component];

        if (record.kind == ComponentKind::Chunk) {
            if (record.chunkHandle >= scene.chunks.size()) return space;
            const Chunk& chunk = scene.chunks[record.chunkHandle];
            if (!chunk.alive || chunk.header.resolution == 0) return space;
            space.valid = true;
            space.component = component;
            space.chunk = record.chunkHandle;
            space.resolution = int32_t(chunk.header.resolution);
            space.latticeOrigin = chunk.header.position;
            space.rotation = chunk.header.rotation;
            space.voxelSize = chunk.header.scale / float(space.resolution);
            return space;
        }

        if (record.kind != ComponentKind::Grid) return space;
        if (record.gridIndex < 0 || size_t(record.gridIndex) >= scene.grids.size()) return space;
        const SceneGrid& grid = scene.grids[size_t(record.gridIndex)];

        // Every block of a grid shares one resolution, and the grid does not record it: the first
        // block in memory says. (A component's DataReference would too, but it is only assigned on the
        // first edit, so a freshly loaded scene has none.)
        for (int32_t chunkIndex : grid.cellToChunk) {
            if (chunkIndex < 0 || size_t(chunkIndex) >= scene.chunks.size()) continue;
            if (!scene.chunks[size_t(chunkIndex)].alive) continue;
            space.resolution = int32_t(scene.chunks[size_t(chunkIndex)].header.resolution);
            break;
        }
        if (space.resolution <= 0) return space;

        space.valid = true;
        space.isGrid = true;
        space.component = component;
        space.gridIndex = record.gridIndex;
        space.latticeOrigin = grid.origin;
        space.rotation = grid.rotation;
        space.voxelSize = grid.cellSize / float(space.resolution);
        space.coordOrigin = grid.originCellCoord * space.resolution;
        return space;
    }

    ComponentSpace latticeSpace(core::vec3 origin, core::quat rotation, float voxelSize) {
        ComponentSpace space;
        if (!(voxelSize > 0.0f)) return space;
        space.valid = true;
        space.latticeOrigin = origin;
        space.rotation = rotation;
        space.voxelSize = voxelSize;
        return space;
    }

    core::vec3 componentVoxelToWorld(const ComponentSpace& space, core::ivec3 coord) {
        core::vec3 local = (core::vec3(coord - space.coordOrigin) + 0.5f) * space.voxelSize;
        return space.latticeOrigin + glm::mat3_cast(space.rotation) * local;
    }

    core::ivec3 worldToComponentVoxel(const ComponentSpace& space, core::vec3 world) {
        core::mat3 inverseRotation = glm::transpose(glm::mat3_cast(space.rotation));
        core::vec3 local = (inverseRotation * (world - space.latticeOrigin)) / space.voxelSize;
        return core::ivec3(int(std::floor(local.x)), int(std::floor(local.y)), int(std::floor(local.z))) +
               space.coordOrigin;
    }

    core::ivec3 worldDirectionToComponentAxis(const ComponentSpace& space, core::vec3 direction) {
        if (!(glm::dot(direction, direction) > 0.0f)) return core::ivec3(0);
        core::vec3 local = glm::transpose(glm::mat3_cast(space.rotation)) * direction;
        int axis = 0;
        for (int candidate = 1; candidate < 3; candidate++) {
            if (std::abs(local[candidate]) > std::abs(local[axis])) axis = candidate;
        }
        core::ivec3 result(0);
        result[axis] = local[axis] >= 0.0f ? 1 : -1;
        return result;
    }

    bool chunkVoxelToComponentVoxel(const Scene& scene, ComponentHandle component, ChunkHandle chunkHandle,
                                    core::ivec3 local, core::ivec3& out) {
        if (component >= scene.components.size() || chunkHandle >= scene.chunks.size()) return false;
        const ComponentRecord& record = scene.components[component];
        const Chunk& chunk = scene.chunks[chunkHandle];

        if (record.kind == ComponentKind::Chunk) {
            if (record.chunkHandle != chunkHandle) return false;
            out = local;
            return true;
        }
        if (record.kind != ComponentKind::Grid) return false;
        if (chunk.gridIndex < 0 || chunk.gridIndex != record.gridIndex) return false;
        if (size_t(chunk.gridIndex) >= scene.grids.size()) return false;

        const SceneGrid& grid = scene.grids[size_t(chunk.gridIndex)];
        if (grid.dims.x <= 0 || grid.dims.y <= 0 || chunk.cellIndex < 0) return false;
        const int32_t resolution = int32_t(chunk.header.resolution);
        if (resolution <= 0) return false;

        // The cell's linear index back to (ix, iy, iz), as the grid lays its cells out.
        const int linear = chunk.cellIndex;
        const core::ivec3 cell(linear % grid.dims.x, (linear / grid.dims.x) % grid.dims.y,
                               linear / (grid.dims.x * grid.dims.y));
        out = (grid.originCellCoord + cell) * resolution + local;
        return true;
    }

    bool pickToComponentVoxel(const Scene& scene, const VoxelPick& pick, core::ivec3& out) {
        if (!pick.hit) return false;
        return chunkVoxelToComponentVoxel(scene, pick.component, pick.chunk, pick.voxelCoord, out);
    }

    bool componentVoxelToChunk(const Scene& scene, const ComponentSpace& space, core::ivec3 coord,
                               ChunkHandle& outChunk, core::ivec3& outLocal) {
        if (!space.valid || space.resolution <= 0) return false;

        if (!space.isGrid) {
            if (coord.x < 0 || coord.y < 0 || coord.z < 0 || coord.x >= space.resolution ||
                coord.y >= space.resolution || coord.z >= space.resolution) {
                return false;
            }
            if (space.chunk >= scene.chunks.size()) return false;
            outChunk = space.chunk;
            outLocal = coord;
            return true;
        }

        if (space.gridIndex < 0 || size_t(space.gridIndex) >= scene.grids.size()) return false;
        const SceneGrid& grid = scene.grids[size_t(space.gridIndex)];
        // The edit queue's bucketing: floorDiv, so a negative coordinate rounds to the cell below it.
        const core::ivec3 cell(floorDiv(coord.x, space.resolution), floorDiv(coord.y, space.resolution),
                               floorDiv(coord.z, space.resolution));
        const core::ivec3 offset = cell - grid.originCellCoord;
        if (offset.x < 0 || offset.y < 0 || offset.z < 0 || offset.x >= grid.dims.x ||
            offset.y >= grid.dims.y || offset.z >= grid.dims.z) {
            return false;
        }
        const size_t linear = size_t(offset.x) + size_t(grid.dims.x) * (size_t(offset.y) + size_t(grid.dims.y) * size_t(offset.z));
        if (linear >= grid.cellToChunk.size()) return false;
        const int32_t chunkIndex = grid.cellToChunk[linear];
        if (chunkIndex < 0 || size_t(chunkIndex) >= scene.chunks.size()) return false;
        if (!scene.chunks[size_t(chunkIndex)].alive) return false;

        outChunk = ChunkHandle(chunkIndex);
        outLocal = core::ivec3(floorMod(coord.x, space.resolution), floorMod(coord.y, space.resolution),
                               floorMod(coord.z, space.resolution));
        return true;
    }

    bool componentVoxel(const Scene& scene, const ComponentSpace& space, core::ivec3 coord, uint8_t* slot) {
        ChunkHandle chunkHandle;
        core::ivec3 local;
        if (!componentVoxelToChunk(scene, space, coord, chunkHandle, local)) return false;
        const Chunk& chunk = scene.chunks[chunkHandle];
        if (chunk.geometryPoolIndex < 0 || size_t(chunk.geometryPoolIndex) >= scene.geometryPool.size()) return false;
        uint8_t found = 0;
        if (!queryVoxelMaterial(scene.geometryPool[size_t(chunk.geometryPoolIndex)], chunk.header.resolution, local,
                                found)) {
            return false;
        }
        if (slot) *slot = found;
        return true;
    }

    std::vector<ComponentBlock> componentBlocks(const Scene& scene, ComponentHandle component) {
        std::vector<ComponentBlock> blocks;
        if (component >= scene.components.size()) return blocks;
        const ComponentRecord& record = scene.components[component];
        if (record.kind == ComponentKind::Chunk) {
            if (record.chunkHandle < scene.chunks.size() && scene.chunks[record.chunkHandle].alive) {
                blocks.push_back({record.chunkHandle, core::ivec3(0)});
            }
            return blocks;
        }
        if (record.kind != ComponentKind::Grid) return blocks;
        if (record.gridIndex < 0 || size_t(record.gridIndex) >= scene.grids.size()) return blocks;
        const SceneGrid& grid = scene.grids[size_t(record.gridIndex)];
        if (grid.dims.x <= 0 || grid.dims.y <= 0 || grid.dims.z <= 0) return blocks;
        const size_t stride = size_t(grid.dims.x), slice = stride * size_t(grid.dims.y);
        for (size_t linear = 0; linear < grid.cellToChunk.size(); linear++) {
            const int32_t chunkIndex = grid.cellToChunk[linear];
            if (chunkIndex < 0 || size_t(chunkIndex) >= scene.chunks.size()) continue;
            const Chunk& chunk = scene.chunks[size_t(chunkIndex)];
            if (!chunk.alive || chunk.header.resolution == 0) continue;
            const core::ivec3 cell(int(linear % stride), int((linear / stride) % size_t(grid.dims.y)), int(linear / slice));
            blocks.push_back({ChunkHandle(chunkIndex), (grid.originCellCoord + cell) * int32_t(chunk.header.resolution)});
        }
        return blocks;
    }

    bool chunkContentBounds(const Scene& scene, ChunkHandle chunkHandle, core::ivec3& minimum, core::ivec3& maximum) {
        if (chunkHandle >= scene.chunks.size()) return false;
        const Chunk& chunk = scene.chunks[chunkHandle];
        if (!chunk.alive) return false;
        const int32_t pool = chunk.geometryPoolIndex;
        if (pool < 0 || size_t(pool) >= scene.geometryPool.size()) return false;
        return blobContentBounds(scene.geometryPool[size_t(pool)], minimum, maximum);
    }

    bool componentContentBounds(const Scene& scene, ComponentHandle component, core::ivec3& minimum,
                                core::ivec3& maximum) {
        bool any = false;
        for (const ComponentBlock& block : componentBlocks(scene, component)) {
            core::ivec3 low(0), high(0);
            if (!chunkContentBounds(scene, block.chunk, low, high)) continue;
            low += block.origin;
            high += block.origin;
            minimum = any ? core::min(minimum, low) : low;
            maximum = any ? core::max(maximum, high) : high;
            any = true;
        }
        return any;
    }

    bool componentAddressableBox(const Scene& scene, const ComponentSpace& space, core::ivec3& minimum,
                                 core::ivec3& maximum) {
        if (!space.valid || space.resolution <= 0) return false;
        if (!space.isGrid) {
            minimum = core::ivec3(0);
            maximum = core::ivec3(space.resolution - 1);
            return true;
        }
        if (space.gridIndex < 0 || size_t(space.gridIndex) >= scene.grids.size()) return false;
        minimum = space.coordOrigin;
        maximum = space.coordOrigin + scene.grids[size_t(space.gridIndex)].dims * space.resolution - core::ivec3(1);
        return true;
    }
}
