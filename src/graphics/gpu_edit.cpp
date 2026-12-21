#include "graphics/gpu_edit.h"

#include <algorithm>
#include <cstring>

#include "core/log.h"
#include "data_structures/gpuData.h"
#include "data_structures/scene.h"
#include "graphics/engine_shaders.h"
#include "utils/blob_voxels.h"

namespace projv::graphics {
    // The most room a GPU-edited chunk's tables take: a blob's geometry and its bytes must each fit in one voxel-pool
    // page (gpuData.h) with the pool's padding (a quarter, gpu_interface.cpp), so three quarters of a page each.
    GpuEditable::Room GpuEditable::mostRoom(uint32_t leafStart) {
        const uint64_t page = uint64_t(GPU_POOL_PAGE_TEXELS) * 3 / 4;
        return {page > leafStart ? page - leafStart : 0, page * 16};
    }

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
        std::span<const uint8_t> bytesOf(const void* data, size_t size) { return {static_cast<const uint8_t*>(data), size}; }
    }

    GpuEditable::GpuEditable(Scene& scene, uint32_t chunk, const GpuEditSettings& settings) {
        if (chunk >= scene.chunks.size() || !scene.chunks[chunk].alive) {
            core::error("GpuEditable: chunk {} is not alive", chunk);
            return;
        }
        int32_t blob = scene.chunks[chunk].geometryPoolIndex;
        if (blob < 0 || size_t(blob) >= scene.geometryPool.size()) {
            core::error("GpuEditable: chunk {} has no blob", chunk);
            return;
        }
        const uint32_t resolution = scene.chunks[chunk].header.resolution;
        if (resolution < 64 || resolution > 1024) {
            core::error("GpuEditable: chunk {} is {}^3; the GPU edits 64^3 to 1024^3", chunk, resolution);
            return;
        }
        if (scene.geometryPool[size_t(blob)].refCount > 1) {   // shared: a copy of its own, as a CPU edit forks it
            const int32_t own = forkBlob(scene, blob);
            scene.chunks[chunk].geometryPoolIndex = own;
            releaseBlob(scene, blob);
            blob = own;
        }
        GeometryBlob& b = scene.geometryPool[size_t(blob)];
        settings_ = settings;
        settings_.cellBlocks = std::max(settings_.cellBlocks, 1u);
        const utils::TileTable cube = utils::tileTableOverCube(utils::blobTiles(b), resolution);
        const uint32_t leaves = uint32_t(cube.texels.size() / 4 - cube.leafStart), bytes = uint32_t(cube.materials.size());
        // Room for what there is, and what was asked for past it; it grows as the chunk does (G11), never past what the
        // voxel pool can place.
        const Room most = mostRoom(uint32_t(cube.leafStart));
        leafCapacity_ = uint32_t(std::min<uint64_t>(uint64_t(leaves) + std::max(settings_.leafCapacity, 64u), most.leaves));
        byteCapacity_ = uint32_t(std::min<uint64_t>((uint64_t(bytes) + std::max(settings_.byteCapacity, 64u) + 15) / 16 * 16, most.bytes));
        reset_ = ComputeJob(loadEngineShader("edit_reset"));
        stage_ = ComputeJob(loadEngineShader("edit_stage"));
        args_ = ComputeJob(loadEngineShader("edit_args"));
        decode_ = ComputeJob(loadEngineShader("edit_decode"));
        fill_ = ComputeJob(loadEngineShader("edit_fill"));
        rayBoxesJob_ = ComputeJob(loadEngineShader("edit_ray_boxes"));
        mark_ = ComputeJob(loadEngineShader("edit_mark"));
        voxels_ = ComputeJob(loadEngineShader("edit_voxels"));
        copy_ = ComputeJob(loadEngineShader("edit_copy"));
        append_ = ComputeJob(loadEngineShader("edit_append"));
        clone_ = ComputeJob(loadEngineShader("edit_clone"));
        initialLeaves_ = leaves;
        initialBytes_ = bytes;
        original_ = std::make_unique<utils::TileTable>(cube);
        if (!makeTarget(shown_, cube, leafCapacity_, byteCapacity_) ||
            !reset_.valid() || !stage_.valid() || !args_.valid() || !decode_.valid() || !fill_.valid() || !rayBoxesJob_.valid() || !mark_.valid() || !voxels_.valid() ||
            !copy_.valid() || !append_.valid() || !clone_.valid()) {
            destroy();
            return;
        }
        chunk_ = chunk;
        blob_ = blob;
        b.gpuEdited = true;
        b.renderLOD = 0;
        padBlob(scene, cube);
    }

    bool GpuEditable::makeTarget(Target& t, const utils::TileTable& cube, uint32_t leafCapacity, uint32_t byteCapacity) {
        const uint32_t resolution = cube.resolution;
        t.tables[0] = createGpuTileTable(cube, resolution, leafCapacity, byteCapacity);
        t.tables[1] = createGpuTileTable({}, resolution, leafCapacity, byteCapacity);
        t.current = 0;
        t.encoder = GpuTileEncoder(resolution, settings_.cellBlocks);
        t.list = gpu::createStorageBuffer((size_t(settings_.voxelEdits) + settings_.candidates) * 16, "gpu edit list");
        const size_t mapBytes = std::max<size_t>(1, settings_.editMaps) * 4096 * 4;
        t.maps = gpu::createStorageBuffer(mapBytes, "gpu edit maps");
        t.knownLeaves = uint32_t(cube.texels.size() / 4 - cube.leafStart);
        t.knownBytes = uint32_t(cube.materials.size());
        if (!t.tables[0].valid() || !t.tables[1].valid() || !t.encoder.valid() || !t.list.valid() || !t.maps.valid()) return false;
        gpu::updateStorageBuffer(t.maps, 0, std::vector<uint8_t>(mapBytes, 0));
        // The edit capacities in the encoder's header (pjv_gpu_edit.sc: PJV_EDIT_EDITS_CAP, PJV_EDIT_MAPS_CAP).
        const uint32_t edits = settings_.voxelEdits, maps = settings_.editMaps;
        gpu::updateStorageBuffer(t.encoder.work(), 11 * 4, bytesOf(&edits, 4));
        gpu::updateStorageBuffer(t.encoder.work(), 16 * 4, bytesOf(&maps, 4));
        return true;
    }

    void GpuEditable::destroyTarget(Target& t) {
        graphics::destroy(t.tables[0]);
        graphics::destroy(t.tables[1]);
        t.encoder.destroy();
        if (t.list.valid()) gpu::destroy(t.list);
        if (t.maps.valid()) gpu::destroy(t.maps);
        t = Target{};
    }

    // The blob's table: `table` (over the cube) padded to the capacities, so its pool range holds what the GPU may
    // write. Not marked dirty: the pool's copy is the GPU's, unless the range must grow.
    void GpuEditable::padBlob(Scene& scene, utils::TileTable table) {
        GeometryBlob& b = scene.geometryPool[size_t(blob_)];
        const size_t texels = shown_.tables[0].layout.leafStart + size_t(leafCapacity_);
        const bool grows = utils::blobTiles(b).texels.size() < texels * 4 || utils::blobTiles(b).materials.size() < byteCapacity_;
        table.texels.resize(texels * 4, 0u);
        table.materials.resize(byteCapacity_, 0u);
        utils::setBlobTiles(b, std::move(table));
        if (grows) {
            b.dirty = true;
            republish_ = true;
        }
    }

    GpuEditable::GpuEditable(GpuEditable&& other) noexcept { *this = std::move(other); }

    GpuEditable& GpuEditable::operator=(GpuEditable&& other) noexcept {
        if (this == &other) return *this;
        destroy();
        chunk_ = other.chunk_;
        blob_ = other.blob_;
        settings_ = other.settings_;
        leafCapacity_ = other.leafCapacity_;
        byteCapacity_ = other.byteCapacity_;
        auto moveTarget = [](Target& to, Target& from) {
            to.tables[0] = from.tables[0];
            to.tables[1] = from.tables[1];
            to.current = from.current;
            to.encoder = std::move(from.encoder);
            to.list = from.list;
            to.maps = from.maps;
            to.candidateCursor = from.candidateCursor;
            to.staged = from.staged;
            to.status = from.status;
            to.pending = std::move(from.pending);
            to.inFlight = from.inFlight;
            to.stale = from.stale;
            to.knownLeaves = from.knownLeaves;
            to.knownBytes = from.knownBytes;
            to.encodes = from.encodes;
            to.pendingEncode = from.pendingEncode;
            to.knownEncode = from.knownEncode;
            to.reencode = from.reencode;
            to.leafRate = from.leafRate;
            to.byteRate = from.byteRate;
            from.tables[0] = {};
            from.tables[1] = {};
            from.list = {};
            from.maps = {};
        };
        moveTarget(shown_, other.shown_);
        moveTarget(kept_, other.kept_);
        reset_ = std::move(other.reset_);
        stage_ = std::move(other.stage_);
        args_ = std::move(other.args_);
        decode_ = std::move(other.decode_);
        fill_ = std::move(other.fill_);
        rayBoxesJob_ = std::move(other.rayBoxesJob_);
        rayBoxBuffer_ = other.rayBoxBuffer_;
        rayBoxes_ = other.rayBoxes_;
        other.rayBoxBuffer_ = {};
        other.rayBoxes_ = {};
        mark_ = std::move(other.mark_);
        voxels_ = std::move(other.voxels_);
        copy_ = std::move(other.copy_);
        append_ = std::move(other.append_);
        clone_ = std::move(other.clone_);
        keptTexels_ = std::move(other.keptTexels_);
        keptBytes_ = std::move(other.keptBytes_);
        keptSizes_ = std::move(other.keptSizes_);
        keptInFlight_ = other.keptInFlight_;
        keptStale_ = other.keptStale_;
        republish_ = other.republish_;
        published_ = other.published_;
        writeBacks_ = other.writeBacks_;
        grown_ = other.grown_;
        atMost_ = other.atMost_;
        retired_ = std::move(other.retired_);
        mode_ = other.mode_;
        everWrittenBack_ = other.everWrittenBack_;
        initialLeaves_ = other.initialLeaves_;
        initialBytes_ = other.initialBytes_;
        padPending_ = other.padPending_;
        original_ = std::move(other.original_);
        other.blob_ = -1;
        return *this;
    }

    GpuEditable::~GpuEditable() { destroy(); }

    bool GpuEditable::valid() const {
        return blob_ >= 0 && shown_.tables[0].valid() && shown_.encoder.valid() && (mode_ != Mode::Two || kept_.encoder.valid());
    }

    void GpuEditable::destroy() {
        destroyTarget(shown_);
        destroyTarget(kept_);
        for (GpuTileTable& t : retired_) graphics::destroy(t);
        retired_.clear();
        for (ComputeJob* j : {&reset_, &stage_, &args_, &decode_, &fill_, &rayBoxesJob_, &mark_, &voxels_, &copy_, &append_, &clone_}) j->destroy();
        if (rayBoxes_.valid()) gpu::destroy(rayBoxes_);   // (release() takes the blob's name for it back first)
        if (rayBoxBuffer_.valid()) gpu::destroy(rayBoxBuffer_);
        rayBoxes_ = {};
        rayBoxBuffer_ = {};
        keptInFlight_ = false;
        blob_ = -1;
        mode_ = Mode::One;
    }

    GpuEditable::Target* GpuEditable::keptSource() {
        return mode_ == Mode::One ? &shown_ : mode_ == Mode::Two ? &kept_ : nullptr;
    }

    void GpuEditable::route(bool writeBack, bool& toShown, bool& toKept) {
        toShown = true;
        toKept = false;
        if (mode_ == Mode::One) {
            if (writeBack) {
                everWrittenBack_ = true;
                original_.reset();   // KeptLater cannot happen now
                return;   // the shown table is the kept one
            }
            if (!everWrittenBack_) {
                mode_ = Mode::KeptLater;   // the kept table is the blob's, as it was
                return;
            }
            // They differ from here: the kept table is the shown one as it is now, this frame's stages so far with it,
            // encoded into a table of the kept target's own, and the shown one's edit state given to the kept one's
            // encoder (so if that encode held, G11, the kept one encodes them again). It encodes again next frame, for
            // its own sizes.
            utils::TileTable empty;   // filled by the encode below, not uploaded
            empty.resolution = shown_.tables[0].resolution;
            if (!makeTarget(kept_, empty, leafCapacity_, byteCapacity_)) {
                core::error("GpuEditable: chunk {}: no memory for a kept table; the stage is written back", chunk_);
                destroyTarget(kept_);
                return;
            }
            beginStages(shown_);
            shown_.encoder.encode(shown_.tables[shown_.current], kept_.tables[0]);
            for (auto [from, to] : {std::pair{shown_.encoder.work(), kept_.encoder.work()}, std::pair{shown_.encoder.cells(), kept_.encoder.cells()}})
                clone_.buffer(0, from).buffer(1, to).runGroups(core::ivec3(4096, 1, 1));
            kept_.current = 0;
            kept_.knownLeaves = shown_.knownLeaves;
            kept_.knownBytes = shown_.knownBytes;
            kept_.leafRate = shown_.leafRate;
            kept_.byteRate = shown_.byteRate;
            kept_.reencode = true;
            keptStale_ = false;
            mode_ = Mode::Two;
            return;
        }
        if (mode_ == Mode::KeptLater && writeBack) {
            // The first written back: the kept table is the chunk's own, as it was made.
            const bool made = original_ && makeTarget(kept_, *original_, leafCapacity_, byteCapacity_);
            original_.reset();
            if (!made) {
                core::error("GpuEditable: chunk {}: no memory for a kept table; the stage is shown only", chunk_);
                destroyTarget(kept_);
                return;
            }
            mode_ = Mode::Two;
        }
        toKept = writeBack && mode_ == Mode::Two;
    }

    ComputeJob& GpuEditable::bindEngine(Target& t, ComputeJob& job) {
        const GpuTileTable& from = t.tables[t.current];
        const GpuTileTable& to = t.tables[1 - t.current];
        const utils::TileLayout& L = from.layout;
        const int blocks = int(from.resolution / 16);
        return job.buffer(0, from.table).buffer(1, from.bytes).buffer(2, to.table).buffer(3, to.bytes).buffer(4, t.encoder.work())
            .buffer(5, t.encoder.cells()).buffer(6, t.list).buffer(7, t.maps)
            .uniform("tileLayout", {float(L.regionStarts), float(L.blockMasks), float(L.blockStarts), float(L.leafStart)})
            .uniform("tileDims", {float(blocks), float((blocks + 3) / 4), float(to.leafCapacity), float(to.byteCapacity)})
            .uniform("tileWork", {48.0f, 0.0f, 0.0f, 0.0f})
            .uniform("tileWork2", {0.0f, 0.0f, 0.0f, 0.0f});
    }

    void GpuEditable::bindUser(Target& t, ComputeJob& job) { job.buffer(4, t.encoder.work()).buffer(5, t.encoder.cells()).buffer(6, t.list); }

    void GpuEditable::beginStages(Target& t) {
        if (t.staged) return;
        t.staged = true;
        t.candidateCursor = 0;
        const int blocks = int(t.tables[0].resolution / 16);
        bindEngine(t, reset_).runGroups(core::ivec3(std::min((blocks * blocks * blocks + 255) / 256, 4096), 1, 1));
    }

    void GpuEditable::stage(Target& t, float candidates, float listBase, core::ivec3 boxOrigin, core::ivec3 boxSize) {
        bindEngine(t, stage_)
            .uniform("editStageCandidates", {candidates, listBase, 0.0f, 0.0f})
            .uniform("editStageBoxOrigin", {float(boxOrigin.x), float(boxOrigin.y), float(boxOrigin.z), 0.0f})
            .uniform("editStageBoxSize", {float(boxSize.x), float(boxSize.y), float(boxSize.z), 0.0f})
            .runGroups(core::ivec3(1));
    }

    void GpuEditable::args(Target& t, float cellsGroupsPerBlock) {
        bindEngine(t, args_).uniform("editArgs", {cellsGroupsPerBlock, 0.0f, 0.0f, 0.0f}).runGroups(core::ivec3(1));
    }

    void GpuEditable::blockStage(Target& t, ComputeJob& classify, float candidates, float listBase, core::ivec3 boxOrigin,
                                 core::ivec3 boxSize, ComputeJob& cells) {
        beginStages(t);
        stage(t, candidates, listBase, boxOrigin, boxSize);
        bindUser(t, classify);
        classify.run(core::ivec3(int(candidates), 1, 1));
        const auto g = cells.groupSize();
        args(t, float((16 / g[0]) * (16 / g[1]) * (16 / g[2])));
        bindEngine(t, decode_).runIndirect(t.encoder.work(), 40 * 4);
        bindEngine(t, fill_).runIndirect(t.encoder.work(), 24 * 4);   // FillEmpty's blocks, before the cells job
        bindUser(t, cells);
        cells.runIndirect(t.encoder.work(), 44 * 4);
    }

    uint32_t GpuEditable::uploadCandidates(Target& t, std::span<const core::ivec3> candidates) {
        std::vector<int32_t> words(candidates.size() * 4, 0);
        for (size_t i = 0; i < candidates.size(); i++) {
            words[i * 4] = candidates[i].x;
            words[i * 4 + 1] = candidates[i].y;
            words[i * 4 + 2] = candidates[i].z;
        }
        const uint32_t base = settings_.voxelEdits + t.candidateCursor;
        gpu::updateStorageBuffer(t.list, size_t(base) * 16, bytesOf(words.data(), words.size() * 4));
        t.candidateCursor += uint32_t(candidates.size());
        return base;
    }

    void GpuEditable::editBlocks(ComputeJob& classify, std::span<const core::ivec3> candidates, ComputeJob& cells, bool writeBack) {
        if (!valid() || candidates.empty()) return;
        const auto g = cells.groupSize();
        if (g[0] == 0 || g[1] == 0 || g[2] == 0 || 16 % g[0] || 16 % g[1] || 16 % g[2]) {
            core::error("GpuEditable::editBlocks: the cells job's workgroup {}x{}x{} does not tile 16^3", g[0], g[1], g[2]);
            return;
        }
        bool toShown, toKept;
        route(writeBack, toShown, toKept);
        auto used = [](const Target& t) { return t.staged ? t.candidateCursor : 0u; };
        const size_t room = settings_.candidates - std::min<size_t>(settings_.candidates, std::max(used(shown_), toKept ? used(kept_) : 0u));
        if (candidates.size() > room) {
            core::error("GpuEditable::editBlocks: {} candidates, room for {} more this frame", candidates.size(), room);
            candidates = candidates.first(room);
            if (candidates.empty()) return;
        }
        for (Target* t : {&shown_, &kept_}) {
            if (t == &kept_ && !toKept) continue;
            if (!t->staged) t->candidateCursor = 0;
            beginStages(*t);
            const uint32_t base = uploadCandidates(*t, candidates);
            blockStage(*t, classify, float(candidates.size()), float(base), core::ivec3(0), core::ivec3(0), cells);
        }
    }

    void GpuEditable::editBlocks(ComputeJob& classify, core::ivec3 boxOrigin, core::ivec3 boxSize, ComputeJob& cells, bool writeBack) {
        if (!valid()) return;
        const int n = int(shown_.tables[0].resolution / 16);
        const core::ivec3 lo = glm::clamp(boxOrigin, core::ivec3(0), core::ivec3(n));
        const core::ivec3 hi = glm::clamp(boxOrigin + boxSize, core::ivec3(0), core::ivec3(n));
        const core::ivec3 size = hi - lo;
        if (size.x <= 0 || size.y <= 0 || size.z <= 0) return;
        const auto g = cells.groupSize();
        if (g[0] == 0 || g[1] == 0 || g[2] == 0 || 16 % g[0] || 16 % g[1] || 16 % g[2]) {
            core::error("GpuEditable::editBlocks: the cells job's workgroup {}x{}x{} does not tile 16^3", g[0], g[1], g[2]);
            return;
        }
        const uint64_t count = uint64_t(size.x) * size.y * size.z;
        bool toShown, toKept;
        route(writeBack, toShown, toKept);
        blockStage(shown_, classify, float(count), -1.0f, lo, size, cells);
        if (toKept) {
            blockStage(kept_, classify, float(count), -1.0f, lo, size, cells);
        }
    }

    void GpuEditable::voxelPasses(Target& t) {
        args(t, 1.0f);
        bindEngine(t, mark_).runIndirect(t.encoder.work(), 20 * 4);
        args(t, 1.0f);   // the slots mark made
        bindEngine(t, decode_).runIndirect(t.encoder.work(), 40 * 4);
        for (int phase = 0; phase < 3; phase++)
            bindEngine(t, voxels_).uniform("editPhase", {float(phase), 0.0f, 0.0f, 0.0f}).runIndirect(t.encoder.work(), 20 * 4);
    }

    void GpuEditable::editVoxels(ComputeJob& job, core::ivec3 invocations, bool writeBack) {
        if (!valid()) return;
        bool toShown, toKept;
        route(writeBack, toShown, toKept);
        beginStages(shown_);
        stage(shown_, 0.0f, 0.0f, core::ivec3(0), core::ivec3(0));
        bindUser(shown_, job);
        job.run(invocations);
        args(shown_, 1.0f);   // the edit run, for the copy
        if (toKept) {
            beginStages(kept_);
            stage(kept_, 0.0f, 0.0f, core::ivec3(0), core::ivec3(0));
            copy_.buffer(0, kept_.encoder.work()).buffer(1, kept_.list).buffer(4, shown_.encoder.work()).buffer(5, shown_.encoder.cells())
                .buffer(6, shown_.list).runIndirect(shown_.encoder.work(), 20 * 4);
            voxelPasses(kept_);
        }
        voxelPasses(shown_);
    }

    size_t GpuEditable::editRoom() const {
        auto used = [](const Target& t) { return t.staged ? t.candidateCursor : 0u; };
        return std::min<size_t>(settings_.candidates - std::min<size_t>(settings_.candidates, std::max(used(shown_), used(kept_))), 1u << 23);
    }

    void GpuEditable::applyEdits(std::span<const utils::TileEdit> edits) {
        if (!valid() || edits.empty()) return;
        const size_t room = editRoom();
        if (edits.size() > room || edits.size() > (1u << 23)) {
            core::error("GpuEditable::applyEdits: {} edits, room for {} more this frame (settings.candidates)", edits.size(), room);
            return;
        }
        const int n = int(shown_.tables[0].resolution);
        std::vector<uint32_t> words(edits.size() * 4, 0u);
        for (size_t i = 0; i < edits.size(); i++) {
            const core::ivec3 v = glm::clamp(edits[i].voxel, core::ivec3(0), core::ivec3(n - 1));
            const bool inside = v == edits[i].voxel;
            words[i * 4] = uint32_t(v.x) | (uint32_t(v.y) << 10) | (uint32_t(v.z) << 20);
            words[i * 4 + 1] = edits[i].add ? uint32_t(edits[i].slot) + 1u : 0u;
            words[i * 4 + 2] = uint32_t(i);   // the key: the CPU's order
            if (!inside) words[i * 4 + 2] = 0, words[i * 4 + 1] = 0, words[i * 4] = 0xFFFFFFFFu;   // outside: dropped below
        }
        // Edits outside the cube are ignored, as applyTileEdits ignores them.
        std::vector<uint32_t> kept;
        kept.reserve(words.size());
        for (size_t i = 0; i < edits.size(); i++)
            if (words[i * 4] != 0xFFFFFFFFu) kept.insert(kept.end(), words.begin() + long(i * 4), words.begin() + long(i * 4 + 4));
        const uint32_t count = uint32_t(kept.size() / 4);
        if (count == 0) return;
        bool toShown, toKept;
        route(true, toShown, toKept);
        for (Target* t : {&shown_, &kept_}) {
            if (t == &kept_ && !toKept) continue;
            if (!t->staged) t->candidateCursor = 0;
            beginStages(*t);
            stage(*t, 0.0f, 0.0f, core::ivec3(0), core::ivec3(0));
            const uint32_t base = settings_.voxelEdits + t->candidateCursor;
            gpu::updateStorageBuffer(t->list, size_t(base) * 16, bytesOf(kept.data(), kept.size() * 4));
            t->candidateCursor += count;
            bindEngine(*t, append_).uniform("editAppend", {float(base), float(count), 0.0f, 0.0f}).run(core::ivec3(int(count), 1, 1));
            voxelPasses(*t);
        }
    }

    void GpuEditable::readStatus(Target& t) {
        if (!t.inFlight || !(t.pending.ready() || t.pending.failed())) return;
        t.inFlight = false;
        const auto* bytes = t.pending.get();
        if (!bytes || bytes->size() < 16) return;
        t.status.sizes = GpuTileEncoder::sizes(*bytes);
        uint32_t overflow = 0;
        std::memcpy(&overflow, bytes->data() + 12, 4);
        t.status.outOfCells = overflow & 1u;
        t.status.outOfEdits = overflow & 2u;
        t.status.outOfMaps = overflow & 4u;
        // Did not fit: the table stayed as it was, the edits held to be encoded again (G11); the room grows to it.
        if (t.status.sizes.overflowed)
            core::info("GpuEditable: chunk {}'s edits wait for room ({} leaves, {} bytes)", chunk_, t.status.sizes.leaves, t.status.sizes.bytes);
        // How fast it grows an encode, from the sizes before (the larger of that and half the last rate: it settles).
        if (t.pendingEncode > t.knownEncode) {
            const double encodes = double(t.pendingEncode - t.knownEncode);
            t.leafRate = std::max(0.5 * t.leafRate, std::max(0.0, (double(t.status.sizes.leaves) - double(t.knownLeaves)) / encodes));
            t.byteRate = std::max(0.5 * t.byteRate, std::max(0.0, (double(t.status.sizes.bytes) - double(t.knownBytes)) / encodes));
        }
        t.knownLeaves = t.status.sizes.leaves;
        t.knownBytes = t.status.sizes.bytes;
        t.knownEncode = t.pendingEncode;
    }

    // Twice the room each table needs, every table re-encoded into a new one on the GPU (this frame's stages with it),
    // and the blob padded to match, so the pool moves the range.
    // What a table will hold by the encode after this frame's: its last size read back, and what it grew an encode
    // since, for each encode not read yet (G11).
    GpuEditable::Room GpuEditable::expected(const Target& t) const {
        const double ahead = double(t.encodes - t.knownEncode + 2);
        return {uint64_t(double(t.knownLeaves) + t.leafRate * ahead), uint64_t(double(t.knownBytes) + t.byteRate * ahead)};
    }

    // Past three quarters of the room, by what is expected: an encode past all of it holds its edits until the room
    // has grown (G11), so it grows first, to twice that.
    bool GpuEditable::shortOfRoom(const Target& t) const {
        const Room e = expected(t);
        return e.leaves * 4 > uint64_t(leafCapacity_) * 3 || e.bytes * 4 > uint64_t(byteCapacity_) * 3;
    }

    void GpuEditable::grow() {
        // Twice what either table is expected to hold.
        Room e = expected(shown_);
        if (mode_ == Mode::Two) {
            const Room k = expected(kept_);
            e = {std::max(e.leaves, k.leaves), std::max(e.bytes, k.bytes)};
        }
        const uint64_t leaves = e.leaves, bytes = e.bytes;
        const Room most = mostRoom(uint32_t(shown_.tables[0].layout.leafStart));
        const uint32_t leafWas = leafCapacity_, byteWas = byteCapacity_;
        leafCapacity_ = uint32_t(std::min<uint64_t>(std::max<uint64_t>(leafCapacity_, 2 * leaves), most.leaves));
        byteCapacity_ = uint32_t(std::min<uint64_t>((std::max<uint64_t>(byteCapacity_, 2 * bytes) + 15) / 16 * 16, most.bytes));
        if (leafCapacity_ == leafWas && byteCapacity_ == byteWas) {   // at the pool's limit: what does not fit is held (G11)
            if (!atMost_) core::warn("GpuEditable: chunk {} is at the most room the voxel pool can place ({} leaves, {} bytes)", chunk_,
                                     leafCapacity_, byteCapacity_);
            atMost_ = true;
            return;
        }
        for (Target* t : {&shown_, &kept_}) {
            if (t == &kept_ && mode_ != Mode::Two) continue;
            GpuTileTable next[2] = {createGpuTileTable({}, t->tables[0].resolution, leafCapacity_, byteCapacity_),
                                    createGpuTileTable({}, t->tables[0].resolution, leafCapacity_, byteCapacity_)};
            if (!t->staged) beginStages(*t);   // nothing touched: a plain re-encode
            t->encoder.encode(t->tables[t->current], next[0]);
            t->staged = false;
            t->encodes++;
            t->stale = true;                             // its sizes to read
            if (t == keptSource()) keptStale_ = true;    // and its write-back
            retired_.push_back(t->tables[0]);   // this frame's encode reads one: freed at the next finish
            retired_.push_back(t->tables[1]);
            t->tables[0] = next[0];
            t->tables[1] = next[1];
            t->current = 0;
        }
        padPending_ = true;   // the blob, and so the pool's range, at the next finish
        grown_++;
        core::info("GpuEditable: chunk {} grew to {} leaves and {} bytes", chunk_, leafCapacity_, byteCapacity_);
    }

    bool GpuEditable::release(Scene& scene) {
        if (!valid() || !settled() || shown_.staged || kept_.staged || keptStale_ || kept_.reencode || shortOfRoom(shown_) ||
            (mode_ == Mode::Two && shortOfRoom(kept_)) || size_t(blob_) >= scene.geometryPool.size() ||
            !scene.geometryPool[size_t(blob_)].gpuPendingEdits.empty())
            return false;   // (a held encode is short of room: it grows, and encodes, first; the CPU's edits are applied first)
        GeometryBlob& b = scene.geometryPool[size_t(blob_)];
        b.gpuEditRayBoxes = -1;   // the ray scene builds its own from the CPU's table again
        utils::TileTable t = utils::blobTiles(b);
        const Target* src = keptSource();
        const uint32_t leaves = src ? src->knownLeaves : initialLeaves_, bytes = src ? src->knownBytes : initialBytes_;
        const size_t words = (size_t(t.leafStart) + leaves) * 4;
        if (t.texels.size() > words) t.texels.resize(words);
        if (t.materials.size() > bytes) t.materials.resize(bytes);
        t.texels.shrink_to_fit();
        t.materials.shrink_to_fit();
        b.gpuEdited = false;
        utils::setBlobTiles(b, std::move(t));
        b.dirty = true;
        destroy();
        return true;
    }

    // The ray scene's bottom level for the shown table, while a program reads it (else freed): its boxes written after
    // each encode, and when made; built after the frame's compute jobs (gpu::refreshRayBoxes).
    void GpuEditable::syncRayBoxes(Scene& scene, bool encoded) {
        GeometryBlob& blob = scene.geometryPool[size_t(blob_)];
        const bool wanted = gpu::caps().rayQuery && gpu::rayScenesRead();
        if (!wanted) {
            if (rayBoxes_.valid()) gpu::destroy(rayBoxes_);
            if (rayBoxBuffer_.valid()) gpu::destroy(rayBoxBuffer_);
            rayBoxes_ = {};
            rayBoxBuffer_ = {};
            blob.gpuEditRayBoxes = -1;
            return;
        }
        const GpuTileTable& shown = shown_.tables[shown_.current];
        const uint32_t blocks = shown.resolution / 16, count = blocks * blocks * blocks;
        bool write = encoded;
        if (!rayBoxes_.valid()) {
            rayBoxBuffer_ = gpu::createStorageBuffer(size_t(count) * 24, "gpu edit ray boxes");
            rayBoxes_ = rayBoxBuffer_.valid() ? gpu::createRayBoxes(rayBoxBuffer_, count) : gpu::RayBoxes{};
            write = true;
        }
        if (!rayBoxes_.valid()) {
            blob.gpuEditRayBoxes = -1;
            return;
        }
        if (write) {
            rayBoxesJob_.buffer(0, shown.table).buffer(1, rayBoxBuffer_)
                .uniform("rayBoxesDims", {float(blocks), float((blocks + 3) / 4), 0.0f, 0.0f})
                .run(core::ivec3(int(count), 1, 1));
            gpu::refreshRayBoxes(rayBoxes_);
        }
        blob.gpuEditRayBoxes = int32_t(rayBoxes_.id);
    }

    bool GpuEditable::finish(Scene& scene, const GPUData& gpuData) {
        if (!valid() || size_t(blob_) >= scene.geometryPool.size()) return false;
        // The CPU's edits since the last (updateScene's), after this frame's stages: as many as there is room for, the
        // rest at the next.
        if (std::vector<utils::TileEdit>& pending = scene.geometryPool[size_t(blob_)].gpuPendingEdits; !pending.empty()) {
            const size_t take = std::min(pending.size(), editRoom());
            if (take > 0) {
                applyEdits(std::span<const utils::TileEdit>(pending.data(), take));
                pending.erase(pending.begin(), pending.begin() + long(take));
            }
        }
        // The table the pool's range was last filled from, or could be: drawn this frame if the new one is not.
        const GpuTileTable before = shown_.tables[shown_.current];
        for (GpuTileTable& t : retired_) graphics::destroy(t);
        retired_.clear();
        readStatus(shown_);
        if (mode_ == Mode::Two) readStatus(kept_);

        // The kept table's last readback, into the blob.
        if (keptInFlight_ && keptTexels_.ready() && keptBytes_.ready() && keptSizes_.ready()) {
            keptInFlight_ = false;
            const GpuTileSizes sizes = GpuTileEncoder::sizes(*keptSizes_.get());
            const utils::TileLayout& L = shown_.tables[0].layout;
            const size_t words = (L.leafStart + size_t(sizes.leaves)) * 4;
            if (!sizes.overflowed && keptTexels_.get()->size() >= words * 4 && keptBytes_.get()->size() >= sizes.bytes) {
                utils::TileTable t;
                t.resolution = shown_.tables[0].resolution;
                t.leafStart = uint32_t(L.leafStart);
                t.texels.resize(words);
                std::memcpy(t.texels.data(), keptTexels_.get()->data(), words * 4);
                t.materials.assign(keptBytes_.get()->begin(), keptBytes_.get()->begin() + sizes.bytes);
                t.partialBricks = sizes.leaves;
                padBlob(scene, std::move(t));
                writeBacks_++;
            } else if (!sizes.overflowed) {
                keptStale_ = true;   // grew past what was read: read it again
            }
        } else if (keptInFlight_ && (keptTexels_.failed() || keptBytes_.failed() || keptSizes_.failed())) {
            keptInFlight_ = false;
        }

        // A kept table just split off encodes once of its own, for its sizes and its write-back.
        if (mode_ == Mode::Two && kept_.reencode) {
            beginStages(kept_);
            kept_.reencode = false;
        }
        if (shortOfRoom(shown_) || (mode_ == Mode::Two && shortOfRoom(kept_))) grow();   // re-encodes, this frame's stages with it
        if (padPending_) {
            padBlob(scene, utils::blobTiles(scene.geometryPool[size_t(blob_)]));
            padPending_ = false;
        }
        Target* src = keptSource();
        const bool shownStaged = shown_.staged, keptStaged = mode_ == Mode::Two && kept_.staged;
        const bool srcStaged = src == &shown_ ? shownStaged : src == &kept_ ? keptStaged : false;
        for (Target* t : {&kept_, &shown_}) {
            if (!t->staged) continue;
            t->encoder.encode(t->tables[t->current], t->tables[1 - t->current]);
            t->current = 1 - t->current;
            t->staged = false;
            t->encodes++;
        }
        syncRayBoxes(scene, shownStaged);
        // Each table's sizes, and the kept one's words and bytes when the last have landed: as much as it can hold.
        // (An encode while one is in flight is read once it lands: `stale`.)
        if (keptStaged) kept_.stale = true;
        if (shownStaged) shown_.stale = true;
        for (Target* t : {&shown_, &kept_})
            if (t->stale && !t->inFlight) {
                t->stale = false;
                t->pending = gpu::readback(t->encoder.work(), 0, 16);
                t->pendingEncode = t->encodes;
                t->inFlight = true;
            }
        if (srcStaged) keptStale_ = true;   // (grow() sets it for its own encode)
        if (keptStale_ && !keptInFlight_ && src != nullptr) {
            keptStale_ = false;
            const GpuTileTable& k = src->tables[src->current];
            // What it can hold: by the last sizes, with room for growth since (at most its room).
            const uint64_t leaves = std::min<uint64_t>(k.leafCapacity, 2ull * src->knownLeaves + 4096);
            const uint64_t bytes = std::min<uint64_t>(k.byteCapacity, 2ull * src->knownBytes + 65536);
            keptTexels_ = gpu::readback(k.table, 0, size_t(k.layout.leafStart + leaves) * 16);
            keptBytes_ = gpu::readback(k.bytes, 0, size_t((bytes + 3) / 4 * 4));
            keptSizes_ = gpu::readback(src->encoder.work(), 0, 16);
            keptInFlight_ = true;
        }

        // The shown table into the pool, when it holds another: after an encode, and whenever the range has moved
        // (grown, repacked, the pool rebuilt), since the pool fills a GPU-edited blob's range from nothing else.
        // The range drawn this frame, even with the blob padded since the flush (it moves at the next). The new table
        // when it fits; when it does not (grown this frame: the range follows at the next flush), the one before, if the
        // range has moved since it was filled -- never a range left as the pool found it, holding another blob's texels.
        if (size_t(blob_) >= gpuData.blobRanges.size()) return false;
        const GPUBlobRange& r = gpuData.blobRanges[size_t(blob_)];
        const GpuTileTable& shown = shown_.tables[shown_.current];
        if (!r.uploaded || r.uploadedLOD != 0) return false;
        const bool fits = r.geomTexelLen >= tableTexels(shown) && r.matTexelLen >= byteTexels(shown);
        const Published now{gpuData.generation, r.geomTexelOffset, r.matTexelOffset, shown_.encodes};
        const bool moved = now.generation != published_.generation || now.geom != published_.geom ||
                           now.mat != published_.mat;
        if (!fits) {
            republish_ = true;   // the new one, once the range holds it
            if (!moved || r.geomTexelLen < tableTexels(before) || r.matTexelLen < byteTexels(before)) return false;
            copyToPool(gpu::COMPUTE_BEFORE, before.table, 0, gpuData.voxelBanks[GPU_POOL_GEOMETRY], r.geomTexelOffset, tableTexels(before));
            copyToPool(gpu::COMPUTE_BEFORE, before.bytes, 0, gpuData.voxelBanks[GPU_POOL_MATERIALS], r.matTexelOffset, byteTexels(before));
            published_ = now;
            return false;
        }
        if (!republish_ && now == published_) return !scene.geometryPool[size_t(blob_)].dirty;
        copyToPool(gpu::COMPUTE_BEFORE, shown.table, 0, gpuData.voxelBanks[GPU_POOL_GEOMETRY], r.geomTexelOffset, tableTexels(shown));
        copyToPool(gpu::COMPUTE_BEFORE, shown.bytes, 0, gpuData.voxelBanks[GPU_POOL_MATERIALS], r.matTexelOffset, byteTexels(shown));
        published_ = now;
        republish_ = false;
        return !scene.geometryPool[size_t(blob_)].dirty;
    }
}
