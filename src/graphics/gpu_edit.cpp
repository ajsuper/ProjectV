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
        // The most a frame can add a block it puts into cells (G11): 64 leaves; 64 full bricks' bytes or 64 leaves' runs
        // of up to 63, and a solid block's byte.
        constexpr uint32_t LEAVES_A_BLOCK = 64, BYTES_A_BLOCK = 4160;
        std::span<const uint8_t> bytesOf(const void* data, size_t size) { return {static_cast<const uint8_t*>(data), size}; }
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
        settings_.cellBlocks = std::max(settings_.cellBlocks, 1u);
        const utils::TileTable cube = utils::tileTableOverCube(utils::blobTiles(b), resolution);
        const uint32_t leaves = uint32_t(cube.texels.size() / 4 - cube.leafStart), bytes = uint32_t(cube.materials.size());
        // Room for what there is, and what was asked for past it; it grows when a stage could need more (G11).
        leafCapacity_ = uint32_t(std::min<uint64_t>(uint64_t(leaves) + std::max(settings_.leafCapacity, 64u), 1ull << 26));
        byteCapacity_ = uint32_t(std::min<uint64_t>((uint64_t(bytes) + std::max(settings_.byteCapacity, 64u) + 15) / 16 * 16, 1ull << 30));
        reset_ = ComputeJob(loadEngineShader("edit_reset"));
        stage_ = ComputeJob(loadEngineShader("edit_stage"));
        args_ = ComputeJob(loadEngineShader("edit_args"));
        decode_ = ComputeJob(loadEngineShader("edit_decode"));
        mark_ = ComputeJob(loadEngineShader("edit_mark"));
        voxels_ = ComputeJob(loadEngineShader("edit_voxels"));
        copy_ = ComputeJob(loadEngineShader("edit_copy"));
        append_ = ComputeJob(loadEngineShader("edit_append"));
        initialLeaves_ = leaves;
        initialBytes_ = bytes;
        original_ = std::make_unique<utils::TileTable>(cube);
        if (!makeTarget(shown_, cube, leafCapacity_, byteCapacity_) ||
            !reset_.valid() || !stage_.valid() || !args_.valid() || !decode_.valid() || !mark_.valid() || !voxels_.valid() ||
            !copy_.valid() || !append_.valid()) {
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
            to.frameCells = from.frameCells;
            to.frameSolid = from.frameSolid;
            to.unread = std::move(from.unread);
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
        mark_ = std::move(other.mark_);
        voxels_ = std::move(other.voxels_);
        copy_ = std::move(other.copy_);
        append_ = std::move(other.append_);
        keptTexels_ = std::move(other.keptTexels_);
        keptBytes_ = std::move(other.keptBytes_);
        keptSizes_ = std::move(other.keptSizes_);
        keptInFlight_ = other.keptInFlight_;
        keptStale_ = other.keptStale_;
        republish_ = other.republish_;
        published_ = other.published_;
        writeBacks_ = other.writeBacks_;
        grown_ = other.grown_;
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
        for (ComputeJob* j : {&reset_, &stage_, &args_, &decode_, &mark_, &voxels_, &copy_, &append_}) j->destroy();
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
            // They differ from here: the kept table is the shown one as it is now, this frame's stages so far with it.
            // Encoded into a table of the kept target's own; it encodes again next frame, for its own sizes.
            if (shortOfRoom(shown_)) grow();
            utils::TileTable empty;   // filled by the encode below, not uploaded
            empty.resolution = shown_.tables[0].resolution;
            if (!makeTarget(kept_, empty, leafCapacity_, byteCapacity_)) {
                core::error("GpuEditable: chunk {}: no memory for a kept table; the stage is written back", chunk_);
                destroyTarget(kept_);
                return;
            }
            beginStages(shown_);
            shown_.encoder.encode(shown_.tables[shown_.current], kept_.tables[0]);
            kept_.current = 0;
            const Room need = roomNeeded(shown_);
            kept_.knownLeaves = uint32_t(std::min<uint64_t>(need.leaves, leafCapacity_));
            kept_.knownBytes = uint32_t(std::min<uint64_t>(need.bytes, byteCapacity_));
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
            addBound(*t, candidates.size(), candidates.size());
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
        addBound(shown_, count, count);
        blockStage(shown_, classify, float(count), -1.0f, lo, size, cells);
        if (toKept) {
            addBound(kept_, count, count);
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
        addBound(shown_, settings_.editMaps, 0);
        stage(shown_, 0.0f, 0.0f, core::ivec3(0), core::ivec3(0));
        bindUser(shown_, job);
        job.run(invocations);
        args(shown_, 1.0f);   // the edit run, for the copy
        if (toKept) {
            beginStages(kept_);
            addBound(kept_, settings_.editMaps, 0);
            stage(kept_, 0.0f, 0.0f, core::ivec3(0), core::ivec3(0));
            copy_.buffer(0, kept_.encoder.work()).buffer(1, kept_.list).buffer(4, shown_.encoder.work()).buffer(5, shown_.encoder.cells())
                .buffer(6, shown_.list).runIndirect(shown_.encoder.work(), 20 * 4);
            voxelPasses(kept_);
        }
        voxelPasses(shown_);
    }

    void GpuEditable::applyEdits(std::span<const utils::TileEdit> edits) {
        if (!valid() || edits.empty()) return;
        auto used = [](const Target& t) { return t.staged ? t.candidateCursor : 0u; };
        const size_t room = settings_.candidates - std::min<size_t>(settings_.candidates, std::max(used(shown_), used(kept_)));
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
        std::vector<uint32_t> blocks;   // the blocks the edits touch: the most they can put into cells
        for (size_t i = 0; i < count; i++) {
            const uint32_t v = kept[i * 4];
            blocks.push_back(((v & 1023u) >> 4) | (((v >> 10) & 1023u) >> 4) << 6 | (((v >> 20) & 1023u) >> 4) << 12);
        }
        std::sort(blocks.begin(), blocks.end());
        const uint64_t touched = uint64_t(std::unique(blocks.begin(), blocks.end()) - blocks.begin());
        for (Target* t : {&shown_, &kept_}) {
            if (t == &kept_ && !toKept) continue;
            if (!t->staged) t->candidateCursor = 0;
            beginStages(*t);
            addBound(*t, std::min<uint64_t>(touched, settings_.editMaps), 0);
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
        if (t.status.sizes.overflowed)   // never, by G11's margin: say so loudly if it happens
            core::error("GpuEditable: chunk {}'s table outgrew its room ({} leaves, {} bytes)", chunk_, t.status.sizes.leaves, t.status.sizes.bytes);
        t.knownLeaves = t.status.sizes.leaves;
        t.knownBytes = t.status.sizes.bytes;
        t.knownEncode = t.pendingEncode;
        std::erase_if(t.unread, [&](const Target::Bound& b) { return b.encode <= t.knownEncode; });
    }

    void GpuEditable::addBound(Target& t, uint64_t cellsBlocks, uint64_t solidBlocks) {
        t.frameCells = uint32_t(std::min<uint64_t>(settings_.cellBlocks, t.frameCells + std::min<uint64_t>(cellsBlocks, settings_.cellBlocks)));
        t.frameSolid += solidBlocks;
    }

    // The room the next encode could need: the last sizes read back, plus the most each encode since and this one's
    // stages could add (G11).
    GpuEditable::Room GpuEditable::roomNeeded(const Target& t) const {
        Room need{t.knownLeaves, t.knownBytes};
        for (const Target::Bound& b : t.unread) {
            need.leaves += b.leaves;
            need.bytes += b.bytes;
        }
        need.leaves += uint64_t(LEAVES_A_BLOCK) * t.frameCells;
        need.bytes += uint64_t(BYTES_A_BLOCK) * t.frameCells + t.frameSolid;
        return need;
    }

    // Twice the room each table needs, every table re-encoded into a new one on the GPU (this frame's stages with it),
    // and the blob padded to match, so the pool moves the range.
    bool GpuEditable::shortOfRoom(const Target& t) const {
        const Room need = roomNeeded(t);
        return need.leaves > leafCapacity_ || need.bytes > byteCapacity_;
    }

    void GpuEditable::grow() {
        // Half again what either table could need: room for the frames after this one without growing again.
        const Room a = roomNeeded(shown_), b = mode_ == Mode::Two ? roomNeeded(kept_) : Room{};
        const uint64_t leaves = std::max(a.leaves, b.leaves), bytes = std::max(a.bytes, b.bytes);
        leafCapacity_ = uint32_t(std::min<uint64_t>(std::max<uint64_t>(leafCapacity_, leaves + leaves / 2), 1ull << 26));
        byteCapacity_ = uint32_t(std::min<uint64_t>((std::max<uint64_t>(byteCapacity_, bytes + bytes / 2) + 15) / 16 * 16, 1ull << 30));
        for (Target* t : {&shown_, &kept_}) {
            if (t == &kept_ && mode_ != Mode::Two) continue;
            GpuTileTable next[2] = {createGpuTileTable({}, t->tables[0].resolution, leafCapacity_, byteCapacity_),
                                    createGpuTileTable({}, t->tables[0].resolution, leafCapacity_, byteCapacity_)};
            if (!t->staged) beginStages(*t);   // nothing touched: a plain re-encode
            t->encoder.encode(t->tables[t->current], next[0]);
            t->staged = false;
            t->encodes++;
            t->unread.push_back({t->encodes, uint64_t(LEAVES_A_BLOCK) * t->frameCells, uint64_t(BYTES_A_BLOCK) * t->frameCells + t->frameSolid});
            t->frameCells = 0;
            t->frameSolid = 0;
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
        if (!valid() || !settled() || shown_.staged || kept_.staged || keptStale_ || kept_.reencode ||
            size_t(blob_) >= scene.geometryPool.size())
            return false;
        GeometryBlob& b = scene.geometryPool[size_t(blob_)];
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

    bool GpuEditable::finish(Scene& scene, const GPUData& gpuData) {
        if (!valid() || size_t(blob_) >= scene.geometryPool.size()) return false;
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
            t->unread.push_back({t->encodes, uint64_t(LEAVES_A_BLOCK) * t->frameCells, uint64_t(BYTES_A_BLOCK) * t->frameCells + t->frameSolid});
            t->frameCells = 0;
            t->frameSolid = 0;
        }
        // Each table's sizes, and the kept one's bytes when the last have landed: as much as it can hold now (the
        // margin bounds it, G11). (An encode while one is in flight is read once it lands: `stale`.)
        if (keptStaged) kept_.stale = true;
        if (shownStaged) shown_.stale = true;
        for (Target* t : {&shown_, &kept_})
            if (t->stale && !t->inFlight) {
                t->stale = false;
                t->pending = gpu::readback(t->encoder.work(), 0, 16);
                t->pendingEncode = t->encodes;
                t->inFlight = true;
            }
        // grow() may have re-encoded a table read back: its staged flag is clear, but its write-back is due.
        if (srcStaged || (src != nullptr && src->stale)) keptStale_ = true;
        if (keptStale_ && !keptInFlight_ && src != nullptr) {
            keptStale_ = false;
            const GpuTileTable& k = src->tables[src->current];
            const Room need = roomNeeded(*src);   // the most it can hold now (frame* are 0 after the encode)
            const uint64_t leaves = std::min<uint64_t>(k.leafCapacity, need.leaves);
            const uint64_t bytes = std::min<uint64_t>(k.byteCapacity, need.bytes);
            keptTexels_ = gpu::readback(k.table, 0, size_t(k.layout.leafStart + leaves) * 16);
            keptBytes_ = gpu::readback(k.bytes, 0, size_t((bytes + 3) / 4 * 4));
            keptSizes_ = gpu::readback(src->encoder.work(), 0, 16);
            keptInFlight_ = true;
        }

        // The shown table into the pool, when it holds another: after an encode, and whenever the range has moved
        // (grown, repacked, the pool rebuilt), since the pool fills a GPU-edited blob's range from nothing else.
        const GeometryBlob& b = scene.geometryPool[size_t(blob_)];
        if (b.dirty || size_t(blob_) >= gpuData.blobRanges.size()) return false;
        const GPUBlobRange& r = gpuData.blobRanges[size_t(blob_)];
        const GpuTileTable& shown = shown_.tables[shown_.current];
        if (!r.uploaded || r.uploadedLOD != 0 || r.geomTexelLen < tableTexels(shown) || r.matTexelLen < byteTexels(shown)) return false;
        const Published now{gpuData.generation, r.geomTexelOffset, r.matTexelOffset, shown_.encodes};
        if (!republish_ && now == published_) return true;
        copyToPool(gpu::COMPUTE_BEFORE, shown.table, 0, gpuData.voxelBanks[GPU_POOL_GEOMETRY], r.geomTexelOffset, tableTexels(shown));
        copyToPool(gpu::COMPUTE_BEFORE, shown.bytes, 0, gpuData.voxelBanks[GPU_POOL_MATERIALS], r.matTexelOffset, byteTexels(shown));
        published_ = now;
        republish_ = false;
        return true;
    }
}
