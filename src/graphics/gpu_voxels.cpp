#include "graphics/gpu_voxels.h"

#include <algorithm>

#include "core/log.h"
#include "data_structures/gpuData.h"
#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/tile_table.h"

namespace projv::graphics {
    GpuVoxels makeGpuVoxels(Scene& scene, uint32_t chunk, core::ivec3 bricks, std::vector<uint8_t> materials,
                            const std::function<bool(core::ivec3 voxel)>& filled) {
        GpuVoxels out;
        if (chunk >= scene.chunks.size() || !scene.chunks[chunk].alive) {
            core::error("makeGpuVoxels: chunk {} is not alive", chunk);
            return out;
        }
        const int32_t blob = scene.chunks[chunk].geometryPoolIndex;
        if (blob < 0 || size_t(blob) >= scene.geometryPool.size()) {
            core::error("makeGpuVoxels: chunk {} has no blob", chunk);
            return out;
        }
        GeometryBlob& b = scene.geometryPool[size_t(blob)];
        if (b.refCount > 1) {
            core::error("makeGpuVoxels: chunk {}'s blob is shared by {} chunks: give it one of its own", chunk, b.refCount);
            return out;
        }
        const uint32_t resolution = scene.chunks[chunk].header.resolution;
        utils::TileTable table = utils::denseTileTable(resolution, bricks, std::move(materials), filled);
        if (table.texels.empty()) {
            core::error("makeGpuVoxels: {}x{}x{} bricks is not whole blocks within chunk {}'s {}^3", bricks.x, bricks.y, bricks.z,
                        chunk, resolution);
            return out;
        }
        b.renderLOD = 0;   // the pool must hold the table as it is: a job addresses its leaves
        const size_t leafStart = table.leafStart;
        const size_t leafCount = table.texels.size() / 4 - leafStart;
        out.leaves = gpu::createStorageBuffer(leafCount * 16, "gpu voxels");
        if (!out.leaves.valid()) return out;
        gpu::updateStorageBuffer(out.leaves, 0,
                                 {reinterpret_cast<const uint8_t*>(table.texels.data() + leafStart * 4), leafCount * 16});
        utils::setBlobTiles(b, std::move(table));
        out.chunk = chunk;
        out.blob = blob;
        out.bricks = bricks;
        out.leafCount = uint32_t(leafCount);
        return out;
    }

    bool publishGpuVoxels(const GPUData& gpuData, const GpuVoxels& voxels, ComputeWhen when) {
        if (!voxels.valid() || size_t(voxels.blob) >= gpuData.blobRanges.size()) return false;
        const GPUBlobRange& r = gpuData.blobRanges[size_t(voxels.blob)];
        if (!r.uploaded || r.uploadedLOD != 0 || r.geomTexelLen < r.geomLeafStart + voxels.leafCount) return false;
        const gpu::Texture bank = gpuData.voxelBanks[GPU_POOL_GEOMETRY];
        const gpu::ViewId view = when == ComputeWhen::BeforeViews ? gpu::COMPUTE_BEFORE : gpu::COMPUTE_AFTER;
        // The leaves' run of texels in the bank (page << 24 | offset), copied a row piece or a band of whole rows
        // at a time.
        uint32_t index = r.geomTexelOffset + r.geomLeafStart;
        size_t done = 0;
        while (done < voxels.leafCount) {
            const uint32_t page = index >> GPU_POOL_PAGE_SHIFT, local = index & (GPU_POOL_PAGE_TEXELS - 1);
            const uint32_t x = local & (GPU_POOL_WIDTH - 1), y = local >> GPU_POOL_WIDTH_SHIFT;
            const size_t left = voxels.leafCount - done;
            uint32_t width, height;
            if (x == 0 && left >= GPU_POOL_WIDTH) {
                width = GPU_POOL_WIDTH;
                height = uint32_t(std::min<size_t>(left / GPU_POOL_WIDTH, GPU_POOL_PAGE_TEXELS / GPU_POOL_WIDTH - y));
            } else {
                width = uint32_t(std::min<size_t>(left, GPU_POOL_WIDTH - x));
                height = 1;
            }
            gpu::copyBufferToTexture(view, voxels.leaves, done * 16, bank, uint16_t(page), int(x), int(y), int(width), int(height));
            done += size_t(width) * height;
            index += width * height;
        }
        return true;
    }

    void destroy(GpuVoxels& voxels) {
        if (voxels.leaves.valid()) gpu::destroy(voxels.leaves);
        voxels = {};
    }
}
