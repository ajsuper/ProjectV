#include "graphics/gpu_tiles.h"

#include <algorithm>
#include <cstring>

#include "core/log.h"
#include "graphics/engine_shaders.h"

namespace projv::graphics {
    namespace {
        // The tile_encode.sc uniforms: floats, exact below 2^24, which every offset here is (G10's largest cube,
        // 1024^3, has 262,144 blocks).
        core::vec4 layoutUniform(const utils::TileLayout& L) {
            return {float(L.regionStarts), float(L.blockMasks), float(L.blockStarts), float(L.leafStart)};
        }
        std::span<const uint8_t> bytesOf(const void* data, size_t size) { return {static_cast<const uint8_t*>(data), size}; }
    }

    GpuTileTable createGpuTileTable(const utils::TileTable& table, uint32_t resolution, uint32_t leafCapacity,
                                    uint32_t byteCapacity) {
        GpuTileTable out;
        if (resolution < 64 || resolution > 1024) {
            core::error("createGpuTileTable: resolution {} is not 64 to 1024", resolution);
            return out;
        }
        const utils::TileTable cube = utils::tileTableOverCube(table, resolution);
        const size_t leaves = cube.texels.size() / 4 - cube.leafStart;
        if (leaves > leafCapacity || cube.materials.size() > byteCapacity) {
            core::error("createGpuTileTable: {} leaves and {} bytes do not fit {} and {}", leaves, cube.materials.size(),
                        leafCapacity, byteCapacity);
            return out;
        }
        out.resolution = resolution;
        out.layout = utils::tileCubeLayout(resolution);
        out.leafCapacity = leafCapacity;
        out.byteCapacity = byteCapacity;
        const size_t tableBytes = (out.layout.leafStart + size_t(leafCapacity)) * 16;
        const size_t materialBytes = std::max<size_t>(4, (size_t(byteCapacity) + 3) / 4 * 4);
        out.table = gpu::createStorageBuffer(tableBytes, "gpu tile table");
        out.bytes = gpu::createStorageBuffer(materialBytes, "gpu tile bytes");
        if (!out.valid()) {
            destroy(out);
            return out;
        }
        // The whole buffers, so the padding words the encoder never writes are zero, as the CPU's are.
        std::vector<uint8_t> words(tableBytes, 0);
        std::memcpy(words.data(), cube.texels.data(), cube.texels.size() * 4);
        gpu::updateStorageBuffer(out.table, 0, words);
        std::vector<uint8_t> materials(materialBytes, 0);
        std::memcpy(materials.data(), cube.materials.data(), cube.materials.size());
        gpu::updateStorageBuffer(out.bytes, 0, materials);
        return out;
    }

    void destroy(GpuTileTable& table) {
        if (table.table.valid()) gpu::destroy(table.table);
        if (table.bytes.valid()) gpu::destroy(table.bytes);
        table = {};
    }

    GpuTileEncoder::GpuTileEncoder(uint32_t resolution, uint32_t maxEditedBlocks) {
        if (resolution < 64 || resolution > 1024) {
            core::error("GpuTileEncoder: resolution {} is not 64 to 1024", resolution);
            return;
        }
        resolution_ = resolution;
        maxEdited_ = std::max(1u, maxEditedBlocks);
        layout_ = utils::tileCubeLayout(resolution);
        const uint32_t blocks = uint32_t(layout_.blockCount), regions = uint32_t(layout_.regionCount);
        // The header (48 words: the sizes, then pjv_gpu_edit.sc's edit state), then the encoder's parts, then the edits'.
        workTouched_ = 48;
        workBlockRec_ = workTouched_ + blocks;
        workBlockLocal_ = workBlockRec_ + 8 * blocks;
        workRegionRec_ = workBlockLocal_ + 2 * blocks;
        workRegionBase_ = workRegionRec_ + 4 * regions;
        workTriage_ = workRegionBase_ + 2 * regions;
        const uint32_t stageList = workTriage_ + 4 + blocks, slotBlock = stageList + maxEdited_,
                       slotPrior = slotBlock + maxEdited_, slotMap = slotPrior + maxEdited_;
        const size_t words = size_t(slotMap) + maxEdited_;
        work_ = gpu::createStorageBuffer(words * 4, "gpu tile encoder");
        cells_ = gpu::createStorageBuffer(size_t(maxEdited_) * 4096 * 2, "gpu tile cells");
        if (!work_.valid() || !cells_.valid()) return;
        std::vector<uint32_t> init(words, 0u);
        init[4] = uint32_t(resolution / 16);   // PJV_EDIT_BLOCKS
        init[5] = workTouched_;                // PJV_EDIT_TOUCHED
        init[6] = maxEdited_;                  // PJV_EDIT_CELLS_CAP
        init[12] = stageList;                  // PJV_EDIT_STAGE_LIST
        init[13] = slotBlock;                  // PJV_EDIT_SLOT_BLOCK
        init[14] = slotPrior;                  // PJV_EDIT_SLOT_PRIOR
        init[17] = slotMap;                    // PJV_EDIT_SLOT_MAP
        init[workTriage_ + 1] = 256;           // the brick passes' groups: 256 a row (tile_triage.comp)
        init[workTriage_ + 3] = 1;
        gpu::updateStorageBuffer(work_, 0, bytesOf(init.data(), words * 4));
        triage_ = ComputeJob(loadEngineShader("tile_triage"));
        stats_ = ComputeJob(loadEngineShader("tile_stats"));
        regions_ = ComputeJob(loadEngineShader("tile_regions"));
        scan_ = ComputeJob(loadEngineShader("tile_scan"));
        clear_ = ComputeJob(loadEngineShader("tile_clear"));
        write_ = ComputeJob(loadEngineShader("tile_write"));
        regionsWrite_ = ComputeJob(loadEngineShader("tile_regions_write"));
    }

    GpuTileEncoder::GpuTileEncoder(GpuTileEncoder&& other) noexcept { *this = std::move(other); }

    GpuTileEncoder& GpuTileEncoder::operator=(GpuTileEncoder&& other) noexcept {
        if (this == &other) return *this;
        destroy();
        resolution_ = other.resolution_;
        maxEdited_ = other.maxEdited_;
        layout_ = other.layout_;
        workTouched_ = other.workTouched_;
        workBlockRec_ = other.workBlockRec_;
        workBlockLocal_ = other.workBlockLocal_;
        workRegionRec_ = other.workRegionRec_;
        workRegionBase_ = other.workRegionBase_;
        workTriage_ = other.workTriage_;
        work_ = other.work_;
        cells_ = other.cells_;
        touched_ = std::move(other.touched_);
        triage_ = std::move(other.triage_);
        stats_ = std::move(other.stats_);
        regions_ = std::move(other.regions_);
        scan_ = std::move(other.scan_);
        clear_ = std::move(other.clear_);
        write_ = std::move(other.write_);
        regionsWrite_ = std::move(other.regionsWrite_);
        other.work_ = {};
        other.cells_ = {};
        other.resolution_ = 0;
        return *this;
    }

    GpuTileEncoder::~GpuTileEncoder() { destroy(); }

    bool GpuTileEncoder::valid() const {
        return work_.valid() && cells_.valid() && triage_.valid() && stats_.valid() && regions_.valid() && scan_.valid() && clear_.valid() &&
               write_.valid() && regionsWrite_.valid();
    }

    void GpuTileEncoder::destroy() {
        if (work_.valid()) gpu::destroy(work_);
        if (cells_.valid()) gpu::destroy(cells_);
        work_ = {};
        cells_ = {};
        for (ComputeJob* j : {&triage_, &stats_, &regions_, &scan_, &clear_, &write_, &regionsWrite_}) j->destroy();
        touched_.clear();
        resolution_ = 0;
    }

    void GpuTileEncoder::setEditedBlocks(std::span<const std::pair<core::ivec3, utils::TileBlockCells>> blocks) {
        if (!valid()) return;
        const int n = int(resolution_ / 16);
        for (int index : touched_) {   // last call's marks off
            const uint32_t zero = 0;
            gpu::updateStorageBuffer(work_, (size_t(workTouched_) + size_t(index)) * 4, bytesOf(&zero, 4));
        }
        touched_.clear();
        if (blocks.size() > maxEdited_) core::error("GpuTileEncoder: {} edited blocks, room for {}", blocks.size(), maxEdited_);
        uint32_t slot = 0;
        for (const auto& [block, cells] : blocks) {
            if (slot >= maxEdited_) break;
            if (glm::any(glm::lessThan(block, core::ivec3(0))) || glm::any(glm::greaterThanEqual(block, core::ivec3(n)))) continue;
            const int index = block.x + n * (block.y + n * block.z);
            gpu::updateStorageBuffer(cells_, size_t(slot) * 4096 * 2, bytesOf(cells.data(), 4096 * 2));
            const uint32_t mark = (1u << 30) | slot;   // PJV_EDIT_KIND_CELLS
            gpu::updateStorageBuffer(work_, (size_t(workTouched_) + size_t(index)) * 4, bytesOf(&mark, 4));
            touched_.push_back(index);
            slot++;
        }
    }

    void GpuTileEncoder::encode(const GpuTileTable& from, const GpuTileTable& to, ComputeWhen when) {
        if (!valid() || !from.valid() || !to.valid() || from.resolution != resolution_ || to.resolution != resolution_ ||
            from.table == to.table) {
            core::error("GpuTileEncoder::encode: the tables are not this encoder's, or are one table");
            return;
        }
        const int blocks = int(resolution_ / 16), regions = (blocks + 3) / 4;
        const core::vec4 layout = layoutUniform(layout_);
        const core::vec4 dims{float(blocks), float(regions), float(to.leafCapacity), float(to.byteCapacity)};
        const core::vec4 work{float(workTouched_), float(workBlockRec_), float(workBlockLocal_), float(workRegionRec_)};
        const core::vec4 work2{float(workRegionBase_), float(workTriage_), 0.0f, 0.0f};
        auto bind = [&](ComputeJob& j) -> ComputeJob& {
            return j.buffer(0, from.table).buffer(1, from.bytes).buffer(2, to.table).buffer(3, to.bytes).buffer(4, work_)
                .buffer(5, cells_).buffer(6, cells_)   // 6: the edit list (pjv_gpu_edit.sc), unused here, bound so it is
                .uniform("tileLayout", layout).uniform("tileDims", dims).uniform("tileWork", work)
                .uniform("tileWork2", work2);
        };
        // The whole blocks done at once, the rest listed: the brick passes run over the list (its groups in work).
        const size_t listArgs = (size_t(workTriage_) + 1) * 4;
        bind(triage_).runGroups(core::ivec3((blocks * blocks * blocks + 255) / 256, 1, 1), when);
        bind(stats_).runIndirect(work_, listArgs, when);
        bind(regions_).runGroups(core::ivec3(regions), when);
        bind(scan_).runGroups(core::ivec3(1), when);
        bind(clear_).runGroups(core::ivec3(int(std::min<uint32_t>(((to.byteCapacity + 3) / 4 + 255) / 256, 4096u)), 1, 1), when);
        bind(write_).runIndirect(work_, listArgs, when);
        bind(regionsWrite_).runGroups(core::ivec3(regions), when);
    }

    gpu::Pending<std::vector<uint8_t>> GpuTileEncoder::readSizes() const { return gpu::readback(work_, 0, 16); }

    GpuTileSizes GpuTileEncoder::sizes(const std::vector<uint8_t>& bytes) {
        GpuTileSizes s;
        if (bytes.size() < 12) return s;
        uint32_t w[3];
        std::memcpy(w, bytes.data(), 12);
        s.leaves = w[0];
        s.bytes = w[1];
        s.overflowed = w[2] != 0;
        return s;
    }
}
