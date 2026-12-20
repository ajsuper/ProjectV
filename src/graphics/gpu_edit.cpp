#include "graphics/gpu_edit.h"

#include <algorithm>
#include <cstring>

#include "core/log.h"
#include "data_structures/gpuData.h"
#include "data_structures/scene.h"
#include "graphics/engine_shaders.h"
#include "utils/blob_voxels.h"

namespace projv::graphics {
    namespace {
        // `texels` texels of `buffer` from byte `srcOffset` into a pool bank from index `index` (page << 24 | offset),
        // a row piece or a band of whole rows a copy.
        void copyToPool(gpu::ViewId view, gpu::StorageBuffer buffer, size_t srcOffset, gpu::Texture bank, uint32_t index,
                        size_t texels) {
            size_t done = 0;
            while (done < texels) {
                const uint32_t page = index >> GPU_POOL_PAGE_SHIFT, local = index & (GPU_POOL_PAGE_TEXELS - 1);
                const uint32_t x = local & (GPU_POOL_WIDTH - 1), y = local >> GPU_POOL_WIDTH_SHIFT;
                const size_t left = texels - done;
                uint32_t width, height;
                if (x == 0 && left >= GPU_POOL_WIDTH) {
                    width = GPU_POOL_WIDTH;
                    height = uint32_t(std::min<size_t>(left / GPU_POOL_WIDTH, GPU_POOL_PAGE_TEXELS / GPU_POOL_WIDTH - y));
                } else {
                    width = uint32_t(std::min<size_t>(left, GPU_POOL_WIDTH - x));
                    height = 1;
                }
                gpu::copyBufferToTexture(view, buffer, srcOffset + done * 16, bank, uint16_t(page), int(x), int(y), int(width),
                                         int(height));
                done += size_t(width) * height;
                index += width * height;
            }
        }
        size_t tableTexels(const GpuTileTable& t) { return t.layout.leafStart + size_t(t.leafCapacity); }
        size_t byteTexels(const GpuTileTable& t) { return (size_t(t.byteCapacity) + 15) / 16; }
    }

    GpuEditable::GpuEditable(Scene& scene, uint32_t chunk, const GpuEditSettings& settings) {
        if (chunk >= scene.chunks.size() || !scene.chunks[chunk].alive) {
            core::error("GpuEditable: chunk {} is not alive", chunk);
            return;
        }
        const int32_t blob = scene.chunks[chunk].geometryPoolIndex;
        if (blob < 0 || size_t(blob) >= scene.geometryPool.size()) {
            core::error("GpuEditable: chunk {} has no blob", chunk);
            return;
        }
        GeometryBlob& b = scene.geometryPool[size_t(blob)];
        if (b.refCount > 1) {
            core::error("GpuEditable: chunk {}'s blob is shared by {} chunks: give it one of its own", chunk, b.refCount);
            return;
        }
        const uint32_t resolution = scene.chunks[chunk].header.resolution;
        if (resolution < 64 || resolution > 1024) {
            core::error("GpuEditable: chunk {} is {}^3; the GPU edits 64^3 to 1024^3", chunk, resolution);
            return;
        }
        settings_ = settings;
        settings_.byteCapacity = (std::max(settings_.byteCapacity, 16u) + 15u) / 16u * 16u;
        settings_.leafCapacity = std::max(settings_.leafCapacity, 1u);
        utils::TileTable cube = utils::tileTableOverCube(utils::blobTiles(b), resolution);
        tables_[0] = createGpuTileTable(cube, resolution, settings_.leafCapacity, settings_.byteCapacity);
        tables_[1] = createGpuTileTable({}, resolution, settings_.leafCapacity, settings_.byteCapacity);
        encoder_ = GpuTileEncoder(resolution, settings_.cellBlocks);
        list_ = gpu::createStorageBuffer((size_t(settings_.voxelEdits) + settings_.candidates) * 16, "gpu edit list");
        maps_ = gpu::createStorageBuffer(std::max<size_t>(1, settings_.editMaps) * 4096 * 4, "gpu edit maps");
        if (!tables_[0].valid() || !tables_[1].valid() || !encoder_.valid() || !list_.valid() || !maps_.valid()) {
            destroy();
            return;
        }
        gpu::updateStorageBuffer(maps_, 0, std::vector<uint8_t>(std::max<size_t>(1, settings_.editMaps) * 4096 * 4, 0));
        // The edit capacities in the encoder's header (pjv_gpu_edit.sc: PJV_EDIT_EDITS_CAP, PJV_EDIT_MAPS_CAP).
        const uint32_t edits = settings_.voxelEdits, maps = settings_.editMaps;
        gpu::updateStorageBuffer(encoder_.work(), 11 * 4, {reinterpret_cast<const uint8_t*>(&edits), 4});
        gpu::updateStorageBuffer(encoder_.work(), 16 * 4, {reinterpret_cast<const uint8_t*>(&maps), 4});
        reset_ = ComputeJob(loadEngineShader("edit_reset"));
        stage_ = ComputeJob(loadEngineShader("edit_stage"));
        args_ = ComputeJob(loadEngineShader("edit_args"));
        decode_ = ComputeJob(loadEngineShader("edit_decode"));
        mark_ = ComputeJob(loadEngineShader("edit_mark"));
        voxels_ = ComputeJob(loadEngineShader("edit_voxels"));
        if (!reset_.valid() || !stage_.valid() || !args_.valid() || !decode_.valid() || !mark_.valid() || !voxels_.valid()) {
            destroy();
            return;
        }
        // The blob: the cube's table, padded to the capacities so its pool range holds what the GPU may write.
        const size_t leaves = cube.texels.size() / 4 - cube.leafStart;
        cube.texels.resize(tableTexels(tables_[0]) * 4, 0u);
        cube.materials.resize(settings_.byteCapacity, 0u);
        (void)leaves;
        utils::setBlobTiles(b, std::move(cube));
        b.gpuEdited = true;
        b.renderLOD = 0;
        b.dirty = true;
        chunk_ = chunk;
        blob_ = blob;
    }

    GpuEditable::GpuEditable(GpuEditable&& other) noexcept { *this = std::move(other); }

    GpuEditable& GpuEditable::operator=(GpuEditable&& other) noexcept {
        if (this == &other) return *this;
        destroy();
        chunk_ = other.chunk_;
        blob_ = other.blob_;
        settings_ = other.settings_;
        tables_[0] = other.tables_[0];
        tables_[1] = other.tables_[1];
        current_ = other.current_;
        encoder_ = std::move(other.encoder_);
        list_ = other.list_;
        maps_ = other.maps_;
        candidateCursor_ = other.candidateCursor_;
        staged_ = other.staged_;
        status_ = other.status_;
        pendingStatus_ = std::move(other.pendingStatus_);
        statusInFlight_ = other.statusInFlight_;
        reset_ = std::move(other.reset_);
        stage_ = std::move(other.stage_);
        args_ = std::move(other.args_);
        decode_ = std::move(other.decode_);
        mark_ = std::move(other.mark_);
        voxels_ = std::move(other.voxels_);
        other.tables_[0] = {};
        other.tables_[1] = {};
        other.list_ = {};
        other.maps_ = {};
        other.blob_ = -1;
        return *this;
    }

    GpuEditable::~GpuEditable() { destroy(); }

    bool GpuEditable::valid() const { return blob_ >= 0 && tables_[0].valid() && tables_[1].valid() && encoder_.valid(); }

    void GpuEditable::destroy() {
        graphics::destroy(tables_[0]);
        graphics::destroy(tables_[1]);
        encoder_.destroy();
        if (list_.valid()) gpu::destroy(list_);
        if (maps_.valid()) gpu::destroy(maps_);
        list_ = {};
        maps_ = {};
        for (ComputeJob* j : {&reset_, &stage_, &args_, &decode_, &mark_, &voxels_}) j->destroy();
        blob_ = -1;
        staged_ = false;
    }

    ComputeJob& GpuEditable::bindEngine(ComputeJob& job) {
        const GpuTileTable& from = tables_[current_];
        const GpuTileTable& to = tables_[1 - current_];
        const utils::TileLayout& L = from.layout;
        const int blocks = int(from.resolution / 16);
        return job.buffer(0, from.table).buffer(1, from.bytes).buffer(2, to.table).buffer(3, to.bytes).buffer(4, encoder_.work())
            .buffer(5, encoder_.cells()).buffer(6, list_).buffer(7, maps_)
            .uniform("tileLayout", {float(L.regionStarts), float(L.blockMasks), float(L.blockStarts), float(L.leafStart)})
            .uniform("tileDims", {float(blocks), float((blocks + 3) / 4), float(to.leafCapacity), float(to.byteCapacity)})
            .uniform("tileWork", {48.0f, 0.0f, 0.0f, 0.0f})
            .uniform("tileWork2", {0.0f, 0.0f, 0.0f, 0.0f});
    }

    void GpuEditable::bindUser(ComputeJob& job) { job.buffer(4, encoder_.work()).buffer(5, encoder_.cells()).buffer(6, list_); }

    void GpuEditable::beginStages() {
        if (staged_) return;
        staged_ = true;
        candidateCursor_ = 0;
        const int blocks = int(tables_[0].resolution / 16);
        bindEngine(reset_).runGroups(core::ivec3(std::min((blocks * blocks * blocks + 255) / 256, 4096), 1, 1));
    }

    void GpuEditable::stage(float candidates, float listBase, core::ivec3 boxOrigin, core::ivec3 boxSize) {
        bindEngine(stage_)
            .uniform("editStageCandidates", {candidates, listBase, 0.0f, 0.0f})
            .uniform("editStageBoxOrigin", {float(boxOrigin.x), float(boxOrigin.y), float(boxOrigin.z), 0.0f})
            .uniform("editStageBoxSize", {float(boxSize.x), float(boxSize.y), float(boxSize.z), 0.0f})
            .runGroups(core::ivec3(1));
    }

    void GpuEditable::args(float cellsGroupsPerBlock) {
        bindEngine(args_).uniform("editArgs", {cellsGroupsPerBlock, 0.0f, 0.0f, 0.0f}).runGroups(core::ivec3(1));
    }

    void GpuEditable::editBlocks(ComputeJob& classify, std::span<const core::ivec3> candidates, ComputeJob& cells) {
        if (!valid() || candidates.empty()) return;
        const size_t room = settings_.candidates - std::min(settings_.candidates, candidateCursor_);
        if (candidates.size() > room) {
            core::error("GpuEditable::editBlocks: {} candidates, room for {} more this frame", candidates.size(), room);
            candidates = candidates.first(room);
            if (candidates.empty()) return;
        }
        beginStages();
        std::vector<int32_t> words(candidates.size() * 4, 0);
        for (size_t i = 0; i < candidates.size(); i++) {
            words[i * 4] = candidates[i].x;
            words[i * 4 + 1] = candidates[i].y;
            words[i * 4 + 2] = candidates[i].z;
        }
        const uint32_t base = settings_.voxelEdits + candidateCursor_;
        gpu::updateStorageBuffer(list_, size_t(base) * 16, {reinterpret_cast<const uint8_t*>(words.data()), words.size() * 4});
        candidateCursor_ += uint32_t(candidates.size());
        stage(float(candidates.size()), float(base), core::ivec3(0), core::ivec3(0));
        bindUser(classify);
        classify.run(core::ivec3(int(candidates.size()), 1, 1));
        const auto g = cells.groupSize();
        const uint32_t perBlock = (16 / std::max(1u, g[0])) * (16 / std::max(1u, g[1])) * (16 / std::max(1u, g[2]));
        args(float(perBlock));
        bindEngine(decode_).runIndirect(encoder_.work(), 40 * 4);
        bindUser(cells);
        cells.runIndirect(encoder_.work(), 44 * 4);
    }

    void GpuEditable::editBlocks(ComputeJob& classify, core::ivec3 boxOrigin, core::ivec3 boxSize, ComputeJob& cells) {
        if (!valid()) return;
        const int n = int(tables_[0].resolution / 16);
        const core::ivec3 lo = glm::clamp(boxOrigin, core::ivec3(0), core::ivec3(n));
        const core::ivec3 hi = glm::clamp(boxOrigin + boxSize, core::ivec3(0), core::ivec3(n));
        const core::ivec3 size = hi - lo;
        if (size.x <= 0 || size.y <= 0 || size.z <= 0) return;
        const auto g = cells.groupSize();
        if (g[0] == 0 || g[1] == 0 || g[2] == 0 || 16 % g[0] || 16 % g[1] || 16 % g[2]) {
            core::error("GpuEditable::editBlocks: the cells job's workgroup {}x{}x{} does not tile 16^3", g[0], g[1], g[2]);
            return;
        }
        beginStages();
        stage(float(size.x * size.y * size.z), -1.0f, lo, size);
        bindUser(classify);
        classify.run(core::ivec3(size.x * size.y * size.z, 1, 1));
        args(float((16 / g[0]) * (16 / g[1]) * (16 / g[2])));
        bindEngine(decode_).runIndirect(encoder_.work(), 40 * 4);
        bindUser(cells);
        cells.runIndirect(encoder_.work(), 44 * 4);
    }

    void GpuEditable::editVoxels(ComputeJob& job, core::ivec3 invocations) {
        if (!valid()) return;
        beginStages();
        stage(0.0f, 0.0f, core::ivec3(0), core::ivec3(0));
        bindUser(job);
        job.run(invocations);
        args(1.0f);
        bindEngine(mark_).runIndirect(encoder_.work(), 20 * 4);
        args(1.0f);   // the slots mark made
        bindEngine(decode_).runIndirect(encoder_.work(), 40 * 4);
        for (int phase = 0; phase < 3; phase++)
            bindEngine(voxels_).uniform("editPhase", {float(phase), 0.0f, 0.0f, 0.0f}).runIndirect(encoder_.work(), 20 * 4);
    }

    bool GpuEditable::finish(const GPUData& gpuData) {
        if (!valid()) return false;
        if (statusInFlight_ && (pendingStatus_.ready() || pendingStatus_.failed())) {
            statusInFlight_ = false;
            if (const auto* bytes = pendingStatus_.get(); bytes && bytes->size() >= 16) {
                status_.sizes = GpuTileEncoder::sizes(*bytes);
                uint32_t overflow = 0;
                std::memcpy(&overflow, bytes->data() + 12, 4);
                status_.outOfCells = overflow & 1u;
                status_.outOfEdits = overflow & 2u;
                status_.outOfMaps = overflow & 4u;
            }
        }
        if (!staged_) return true;
        staged_ = false;
        if (size_t(blob_) >= gpuData.blobRanges.size()) return false;
        const GPUBlobRange& r = gpuData.blobRanges[size_t(blob_)];
        const GpuTileTable& to = tables_[1 - current_];
        if (!r.uploaded || r.uploadedLOD != 0 || r.geomTexelLen < tableTexels(to) || r.matTexelLen < byteTexels(to)) return false;
        encoder_.encode(tables_[current_], to);
        current_ = 1 - current_;
        copyToPool(gpu::COMPUTE_BEFORE, to.table, 0, gpuData.voxelBanks[GPU_POOL_GEOMETRY], r.geomTexelOffset, tableTexels(to));
        copyToPool(gpu::COMPUTE_BEFORE, to.bytes, 0, gpuData.voxelBanks[GPU_POOL_MATERIALS], r.matTexelOffset, byteTexels(to));
        if (!statusInFlight_) {
            pendingStatus_ = gpu::readback(encoder_.work(), 0, 16);
            statusInFlight_ = true;
        }
        return true;
    }
}
