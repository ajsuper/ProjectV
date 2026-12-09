#ifndef PROJECTV_COMPONENT_SPACE_H
#define PROJECTV_COMPONENT_SPACE_H

#include <cstdint>
#include <vector>

#include "core/math.h"
#include "data_structures/scene.h"
#include "utils/picking.h"

// A data component's voxels as one continuous lattice, whether it is a loose Chunk or a Grid of
// blocks: the space the edit queue speaks (queueVoxelAdd, queueVoxelRemove), and the one a pick, a
// brush or a resample needs to reach from a world point or a chunk-local voxel.
//
// The mapping is defined everywhere, whether or not a chunk exists there yet: "which voxel would hold
// this point" is a question about the lattice, not about what has been built on it. Additive editing
// depends on that -- a Grid cell is created *because* something was written into it.
//
//     centre(coord) = latticeOrigin + R * ((vec3(coord - coordOrigin) + 0.5) * voxelSize)
//
// For a loose Chunk that is the chunk's own header with coordOrigin zero (the mapping pickVoxel
// inverts). For a Grid it is the grid's frame; coordOrigin is non-zero once the grid has grown
// downward, which moves its origin without moving any voxel.
namespace projv::utils {
    struct ComponentSpace {
        bool            valid = false;
        bool            isGrid = false;
        ComponentHandle component = INVALID_COMPONENT_HANDLE;
        // Voxels per chunk side: the loose chunk's, or the grid's blocks' (all share one). Zero for a
        // mapping-only space (latticeSpace): it answers the world <-> voxel maps and nothing else.
        int32_t         resolution = 0;
        ChunkHandle     chunk = INVALID_CHUNK_HANDLE;   // a loose Chunk's
        int32_t         gridIndex = -1;                 // a Grid's, into Scene::grids

        core::vec3      latticeOrigin{0.0f};
        core::quat      rotation{1.0f, 0.0f, 0.0f, 0.0f};
        float           voxelSize = 0.0f;
        core::ivec3     coordOrigin{0};
    };

    // The lattice of a Chunk or Grid component; invalid for anything else (an Asset owns no voxels),
    // for a dead chunk, and for a grid with no block in memory (its resolution is read off one).
    //
    // **Resolve, use, then mutate.** Applying edits (updateScene) can turn a Chunk into a Grid or grow
    // a grid downward, which moves the lattice under a space resolved before it. Resolve again after
    // every updateScene. Holding the grid's index rather than a pointer keeps a stale space from
    // reading freed memory, not from being stale.
    ComponentSpace componentSpace(const Scene& scene, ComponentHandle component);

    // A mapping-only space (resolution 0) at a world frame: origin, rotation and voxel size. What a
    // caller resamples into when the target lattice is not a component's -- an asset node's frame at a
    // chosen voxel size, say.
    ComponentSpace latticeSpace(core::vec3 origin, core::quat rotation, float voxelSize);

    // Centre of a component voxel, in world space.
    core::vec3 componentVoxelToWorld(const ComponentSpace& space, core::ivec3 coord);
    // The voxel containing a world point: the exact inverse, floor-rounded on each axis.
    core::ivec3 worldToComponentVoxel(const ComponentSpace& space, core::vec3 world);
    // The component axis a world direction most nearly points along, as a signed unit ivec3 (one
    // component +/-1); zero for a zero direction. Carries a pick's face normal into a component turned
    // differently from the one the ray hit.
    core::ivec3 worldDirectionToComponentAxis(const ComponentSpace& space, core::vec3 direction);

    // A chunk-local voxel of one of `component`'s chunks -> the component's voxel space. False when the
    // chunk is not one of the component's (a Grid cell of another grid, a loose chunk of another
    // component) or the component holds no voxels.
    bool chunkVoxelToComponentVoxel(const Scene& scene, ComponentHandle component, ChunkHandle chunk,
                                    core::ivec3 local, core::ivec3& out);
    // A pick's voxel in its component's space: what queueVoxelAdd/Remove take. `pick.voxelCoord +
    // pick.faceNormal` is the empty cell in front of the face, for an additive brush.
    bool pickToComponentVoxel(const Scene& scene, const VoxelPick& pick, core::ivec3& out);

    // The other way: the chunk holding a component voxel, and the voxel within it. False when nothing
    // holds it -- outside a loose chunk's cube, outside a grid's extent, in a grid cell with no block
    // or one not loaded -- all of which read as empty. Needs a space with a resolution.
    bool componentVoxelToChunk(const Scene& scene, const ComponentSpace& space, core::ivec3 coord,
                               ChunkHandle& chunk, core::ivec3& local);
    // Whether a component voxel is solid, and its palette slot. False for empty or not held.
    bool componentVoxel(const Scene& scene, const ComponentSpace& space, core::ivec3 coord,
                        uint8_t* slot = nullptr);

    // One block of a data component in memory: the chunk, and where its voxel (0,0,0) sits in the
    // component's space. A loose Chunk is one block at the origin.
    struct ComponentBlock {
        ChunkHandle chunk = INVALID_CHUNK_HANDLE;
        core::ivec3 origin{0};
    };
    // The component's blocks in memory, a grid's in cell order: what a pass over its voxels walks, at a
    // cost set by its geometry rather than by its grid's box (a voxelised world is mostly empty cells).
    // Skips cells with no block, not loaded, or dead. Empty for anything but a Chunk or a Grid.
    std::vector<ComponentBlock> componentBlocks(const Scene& scene, ComponentHandle component);

    // Content bounds: the box the voxels actually occupy, inclusive, as distinct from the chunk's cube
    // or the grid's extent. Read from each blob's cached bound (blobContentBounds), so a call costs a
    // walk only the first time after an edit. False when there are no voxels.
    //
    // A chunk's, in its own voxel coordinates.
    bool chunkContentBounds(const Scene& scene, ChunkHandle chunk, core::ivec3& minimum, core::ivec3& maximum);
    // A component's, in its voxel space: the union of its blocks' (blocks not in memory are not counted).
    bool componentContentBounds(const Scene& scene, ComponentHandle component, core::ivec3& minimum,
                                core::ivec3& maximum);
    // What a component can address without growing: a loose chunk's cube, a grid's cell extent times its
    // block resolution. False for a space with no resolution.
    bool componentAddressableBox(const Scene& scene, const ComponentSpace& space, core::ivec3& minimum,
                                 core::ivec3& maximum);
}

#endif
