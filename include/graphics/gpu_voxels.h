#ifndef PROJV_GRAPHICS_GPU_VOXELS_H
#define PROJV_GRAPHICS_GPU_VOXELS_H

#include <cstdint>
#include <functional>
#include <vector>

#include "core/math.h"
#include "graphics/compute.h"
#include "graphics/gpu/gpu.h"

// A chunk whose voxels a compute job writes on the GPU (docs/plans/gpu-compute.md, G5): no CPU edit, no upload.
//
// makeGpuVoxels gives the chunk a dense tile table (utils::denseTileTable: every 4^3 brick of a box is a leaf,
// the brick budget reserved up front) and a storage buffer of those leaves, one uvec4 a brick, in
// denseTileLeafIndex order: (voxel mask hi, lo, encodeLeafNode(material offset, uniform), 0). A job rewrites the
// buffer (shaders/include/pjv_gpu_voxels.sc has the layout); publishGpuVoxels copies it into the voxel pool on
// the GPU, after the job. The table's shape never changes, so neither does anything that reads it.
//
//     auto voxels = graphics::makeGpuVoxels(scene, chunk, {32, 32, 32}, slots);   // before the upload
//     job.buffer(0, voxels.leaves);                                                // each frame:
//     job.run({32, 32, 32});
//     graphics::publishGpuVoxels(gpuData, voxels);
//
// What the CPU holds of the chunk is its first shape (G6): physics collides with it and a save keeps it.
namespace projv {
    struct Scene;
    struct GPUData;
}

namespace projv::graphics {
    struct GpuVoxels {
        uint32_t chunk = 0;
        int32_t blob = -1;                  // its geometry pool index
        core::ivec3 bricks{0};              // the box, from the chunk's origin, in bricks (whole blocks)
        uint32_t leafCount = 0;
        gpu::StorageBuffer leaves;          // what a job writes
        bool valid() const { return leaves.valid() && blob >= 0; }
    };

    // Gives chunk `chunk` (alive, with a blob of its own) a dense table of `bricks` (each a multiple of 4, within
    // its resolution), starting as `filled`'s voxels, and the leaves buffer, holding the same. `materials`: the
    // palette slots a leaf's material offset indexes. Call before the scene is uploaded (or flush after).
    // Invalid, logged, when the chunk or the box will not do.
    GpuVoxels makeGpuVoxels(Scene& scene, uint32_t chunk, core::ivec3 bricks, std::vector<uint8_t> materials,
                            const std::function<bool(core::ivec3 voxel)>& filled = nullptr);
    // Copies the leaves into the voxel pool after the jobs run `when` (BeforeViews: the frame draws them). False,
    // and nothing queued, until the chunk's table is in the pool at full detail.
    bool publishGpuVoxels(const GPUData& gpuData, const GpuVoxels& voxels, ComputeWhen when = ComputeWhen::BeforeViews);
    void destroy(GpuVoxels& voxels);
}

#endif
