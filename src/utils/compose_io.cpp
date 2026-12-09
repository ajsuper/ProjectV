#include <atomic>
#include "utils/blob_voxels.h"
#include "utils/compose_io.h"
#include "utils/material.h"

#include <chrono>
#include <fstream>
#include <filesystem>
#include <functional>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include <glm/gtc/quaternion.hpp>

#include "utils/block_table.h"
#include "utils/voxel_management.h"
#include "utils/scene_query.h"
#include "utils/attachments.h"
#include "nlohmann/json.hpp"

namespace projv::utils {
    namespace {
        constexpr char PVDT_MAGIC[4] = {'P', 'V', 'D', 'T'};
        // v3 adds the animation envelope: a second, quarter-resolution tree64 per block plus a
        // motion byte per set cell. Both are optional, and a v3 file with neither is byte-comparable
        // to a v2 one apart from the wider block table -- see readDataFile's version branch.
        // v4 stores each block's geometry as its tile table (utils/tile_table.h): the geometry words are
        // the table's texels, the material bytes its own. The layout is otherwise v3's.
        // v5 adds each block's coarser levels (BlockEntry::levels), so a block loaded coarse reads only
        // its level: 72 more bytes an entry, the levels after the block's own arrays.
        constexpr uint32_t PVDT_VERSION = 5;
        constexpr uint32_t PVDT_VERSION_MIN = 2;   // oldest version still readable
        constexpr uint32_t COMPOSE_VERSION = 1;
        // With geometry instancing, a repeated .data block costs only one shared pool entry plus a
        // cheap per-instance header at each level (not a full geometry copy), so geometry no longer
        // explodes with depth. Header/grid count, however, still grows ~(branch factor)^depth for a
        // *branching* cyclic scene, so a depth bound remains the safety net. 6 keeps a 5-way cyclic
        // scene (like the SponzaScene testbed) near ~1M chunks / a few hundred MB. Raise for shallow
        // or non-branching graphs; a total-instance budget would be the robust fix for deep branches.
        constexpr int MAX_RECURSION_DEPTH = 6;

        constexpr uint32_t HEADER_SIZE = 24;   // magic + version + flags + blockCount + resolution + voxelScale
        // The block table entry grew with v3. The size is therefore version-dependent, and a reader
        // must use the one matching the file it opened rather than a single constant -- getting this
        // wrong walks the table at the wrong stride and produces offsets that point into the middle
        // of the blob region, which reads as corrupt geometry rather than as a version error.
        constexpr uint32_t BLOCK_ENTRY_SIZE_V2 = 40;
        constexpr uint32_t BLOCK_ENTRY_SIZE_V3 = 64;
        constexpr uint32_t BLOCK_ENTRY_SIZE_V5 = 64 + 8 + DATA_MAX_LEVELS * 16;
        constexpr uint32_t blockEntrySize(uint32_t version) {
            return version >= 5 ? BLOCK_ENTRY_SIZE_V5 : version >= 3 ? BLOCK_ENTRY_SIZE_V3 : BLOCK_ENTRY_SIZE_V2;
        }

        // Bytes of blocks read from .data files, for dataBytesRead().
        std::atomic<uint64_t> g_bytesRead{0};

        // Header `flags` bit 0. Purely an index: it lets a streamer know whether a file carries any
        // animation at all without walking the block table. The per-block lengths remain the
        // authority -- a set bit with every length zero is odd but not wrong.
        constexpr uint32_t PVDT_FLAG_HAS_ENVELOPE = 1u << 0;

        template<typename T>
        void writePod(std::ofstream& out, const T& value) {
            out.write(reinterpret_cast<const char*>(&value), sizeof(T));
        }

        template<typename T>
        T readPod(std::ifstream& in) {
            T value{};
            in.read(reinterpret_cast<char*>(&value), sizeof(T));
            return value;
        }

        }

    namespace {
        // One block-table entry, at whatever stride this file's version uses. The v3 fields are left
        // zero for a v2 file, which is what "this block has no animation" already means everywhere
        // else -- so nothing downstream needs a version test of its own.
        BlockEntry readBlockEntry(std::ifstream& in, uint32_t version) {
            BlockEntry e;
            e.gridX = readPod<int32_t>(in);
            e.gridY = readPod<int32_t>(in);
            e.gridZ = readPod<int32_t>(in);
            (void)readPod<uint32_t>(in); // padding
            e.geometryOffset = readPod<uint64_t>(in);
            e.geometryLength = readPod<uint32_t>(in);
            e.materialOffset = readPod<uint64_t>(in);
            e.materialLength = readPod<uint32_t>(in);
            if (version >= 3) {
                e.envelopeOffset = readPod<uint64_t>(in);
                e.envelopeLength = readPod<uint32_t>(in);
                e.envelopeMotionOffset = readPod<uint64_t>(in);
                e.envelopeMotionLength = readPod<uint32_t>(in);
            }
            if (version >= 5) {
                e.levelCount = std::min(readPod<uint32_t>(in), DATA_MAX_LEVELS);
                (void)readPod<uint32_t>(in);   // padding
                for (uint32_t l = 0; l < DATA_MAX_LEVELS; l++) {
                    e.levels[l].offset = readPod<uint64_t>(in);
                    e.levels[l].tableLength = readPod<uint32_t>(in);
                    e.levels[l].materialLength = readPod<uint32_t>(in);
                }
            }
            e.version = version;
            return e;
        }

        // The blob halves of one block. Shared by readDataFile and both readDataBlock overloads so
        // there is one place that knows a block is four optional arrays rather than two.
        void readBlockBlobs(std::ifstream& in, const BlockEntry& e, DataBlock& b) {
            // From v4 the geometry words are the tile table and the bytes its materials.
            const bool tiles = e.version >= 4;
            std::vector<uint32_t>& words = tiles ? b.tiles.texels : b.geometry;
            std::vector<uint8_t>& bytes = tiles ? b.tiles.materials : b.materialIDs;
            if (e.geometryLength > 0) {
                words.resize(e.geometryLength);
                in.seekg(static_cast<std::streamoff>(e.geometryOffset), std::ios::beg);
                in.read(reinterpret_cast<char*>(words.data()), e.geometryLength * sizeof(uint32_t));
            }
            if (e.materialLength > 0) {
                bytes.resize(e.materialLength);
                in.seekg(static_cast<std::streamoff>(e.materialOffset), std::ios::beg);
                in.read(reinterpret_cast<char*>(bytes.data()), e.materialLength);
            }
            if (tiles) {
                b.tiles.resolution = e.resolution;
                b.tiles.leafStart = b.tiles.texels.empty() ? 0u : uint32_t(tileTableLayout(b.tiles).leafStart);   // from its header; checked below
                if (!tileTableWellFormed(b.tiles)) {   // a file is not trusted: a bad offset is a crash later
                    core::error("readDataBlock: block ({}, {}, {})'s tile table points outside itself; it is dropped",
                                e.gridX, e.gridY, e.gridZ);
                    b.tiles = TileTable{};
                    return;
                }
                tileTableRecount(b.tiles);
            }
            if (e.envelopeLength > 0) {
                b.envelope.resize(e.envelopeLength);
                in.seekg(static_cast<std::streamoff>(e.envelopeOffset), std::ios::beg);
                in.read(reinterpret_cast<char*>(b.envelope.data()), e.envelopeLength * sizeof(uint32_t));
            }
            if (e.envelopeMotionLength > 0) {
                b.envelopeMotion.resize(e.envelopeMotionLength);
                in.seekg(static_cast<std::streamoff>(e.envelopeMotionOffset), std::ios::beg);
                in.read(reinterpret_cast<char*>(b.envelopeMotion.data()), e.envelopeMotionLength);
            }
            g_bytesRead += uint64_t(e.geometryLength) * 4u + e.materialLength + uint64_t(e.envelopeLength) * 4u +
                           e.envelopeMotionLength;
        }
    }

    bool writeDataFile(const std::string& path, const DataFile& data) {
        core::info("writeDataFile: Writing .data container with {} block(s) to: {}", data.blocks.size(), path);

        std::filesystem::path parent = std::filesystem::path(path).parent_path();
        if (!parent.empty() && !std::filesystem::exists(parent)) {
            std::filesystem::create_directories(parent);
        }

        std::ofstream out(path, std::ios::binary);
        if (!out) {
            core::error("writeDataFile: Failed to open file for writing: {}", path);
            return false;
        }

        const uint32_t blockCount = static_cast<uint32_t>(data.blocks.size());
        uint32_t flags = 0u;   // v1's only flag said whether voxelTypeData was present.
        for (const DataBlock& b : data.blocks) {
            if (!b.envelope.empty()) { flags |= PVDT_FLAG_HAS_ENVELOPE; break; }
        }

        // Every block's geometry as the tile table it is written as: its own, or one built from its tree.
        std::vector<TileTable> built(blockCount);
        std::vector<const TileTable*> tilesOf(blockCount);
        for (uint32_t i = 0; i < blockCount; i++) {
            const DataBlock& b = data.blocks[i];
            if (!b.tiles.texels.empty() || b.geometry.empty()) {
                tilesOf[i] = &b.tiles;
                continue;
            }
            const uint32_t resolution = data.resolution ? data.resolution : tree64Resolution(b.geometry);
            built[i] = buildTileTable(b.geometry, b.materialIDs, resolution);
            tilesOf[i] = &built[i];
        }

        // Each block's coarser levels (v5), down to the 4^3 floor: each from the one before, which is
        // the same table as downsampling level 0 that far (the first voxel in Z-order of a group of
        // groups is the first of the whole).
        std::vector<std::vector<TileTable>> levels(blockCount);
        if (data.writeLevels) {
            for (uint32_t i = 0; i < blockCount; i++) {
                const TileTable& t = *tilesOf[i];
                if (t.texels.empty()) continue;
                const uint32_t res = t.resolution ? t.resolution : data.resolution;
                const uint32_t count = std::min(clampRenderLOD(std::max(res, 1u), DATA_MAX_LEVELS), DATA_MAX_LEVELS);
                const TileTable* from = &t;
                for (uint32_t l = 0; l < count; l++) {
                    TileTable source = *from;
                    if (source.resolution == 0) source.resolution = res >> (2u * l);
                    levels[i].push_back(downsampleTileTable(source, 1));
                    from = &levels[i].back();
                }
            }
        }

        // Compute blob-region offsets. The blob starts right after the block table.
        uint64_t cursor = HEADER_SIZE + static_cast<uint64_t>(blockCount) * BLOCK_ENTRY_SIZE_V5;
        struct BlobLoc {
            uint64_t geomOff; uint32_t geomLen;
            uint64_t matOff;  uint32_t matLen;
            uint64_t envOff;  uint32_t envLen;
            uint64_t motOff;  uint32_t motLen;
            BlockEntry::Level level[DATA_MAX_LEVELS];
        };
        std::vector<BlobLoc> locs(blockCount);
        for (uint32_t i = 0; i < blockCount; i++) {
            const DataBlock& b = data.blocks[i];
            const TileTable& t = *tilesOf[i];
            locs[i].geomLen = static_cast<uint32_t>(t.texels.size());
            locs[i].geomOff = cursor;
            cursor += static_cast<uint64_t>(locs[i].geomLen) * sizeof(uint32_t);

            if (!t.materials.empty()) {
                // Bytes, not words: one uint8 per material entry.
                locs[i].matLen = static_cast<uint32_t>(t.materials.size());
                locs[i].matOff = cursor;
                cursor += locs[i].matLen;
            } else {
                locs[i].matLen = 0;
                locs[i].matOff = 0;
            }

            // Absent stays absent. A zero length and a zero offset is what a reader tests, so a block
            // with no animation costs nothing beyond the two table fields.
            if (!b.envelope.empty()) {
                locs[i].envLen = static_cast<uint32_t>(b.envelope.size());
                locs[i].envOff = cursor;
                cursor += static_cast<uint64_t>(locs[i].envLen) * sizeof(uint32_t);
            } else {
                locs[i].envLen = 0;
                locs[i].envOff = 0;
            }
            if (!b.envelopeMotion.empty()) {
                locs[i].motLen = static_cast<uint32_t>(b.envelopeMotion.size());
                locs[i].motOff = cursor;
                cursor += locs[i].motLen;
            } else {
                locs[i].motLen = 0;
                locs[i].motOff = 0;
            }
            for (size_t l = 0; l < levels[i].size(); l++) {
                locs[i].level[l].offset = cursor;
                locs[i].level[l].tableLength = uint32_t(levels[i][l].texels.size());
                locs[i].level[l].materialLength = uint32_t(levels[i][l].materials.size());
                cursor += uint64_t(locs[i].level[l].tableLength) * 4u + locs[i].level[l].materialLength;
            }
        }

        // Header.
        out.write(PVDT_MAGIC, 4);
        writePod(out, PVDT_VERSION);
        writePod(out, flags);
        writePod(out, blockCount);
        writePod(out, data.resolution);
        writePod(out, data.voxelScale);

        // Block table, BLOCK_ENTRY_SIZE_V5 bytes each: 3xint32 grid, 4 pad, then four
        // (u64 offset, u32 length) pairs -- geometry, materialIDs, envelope, envelopeMotion -- then the
        // level count, 4 pad, and DATA_MAX_LEVELS (u64 offset, u32 table words, u32 material bytes).
        for (uint32_t i = 0; i < blockCount; i++) {
            const DataBlock& b = data.blocks[i];
            writePod(out, b.gridX);
            writePod(out, b.gridY);
            writePod(out, b.gridZ);
            const uint32_t pad = 0;
            writePod(out, pad);
            writePod(out, locs[i].geomOff);
            writePod(out, locs[i].geomLen);
            writePod(out, locs[i].matOff);
            writePod(out, locs[i].matLen);
            writePod(out, locs[i].envOff);
            writePod(out, locs[i].envLen);
            writePod(out, locs[i].motOff);
            writePod(out, locs[i].motLen);
            writePod(out, uint32_t(levels[i].size()));
            writePod(out, pad);
            for (uint32_t l = 0; l < DATA_MAX_LEVELS; l++) {
                writePod(out, locs[i].level[l].offset);
                writePod(out, locs[i].level[l].tableLength);
                writePod(out, locs[i].level[l].materialLength);
            }
        }

        // Blob region, in the same order the offsets were computed.
        for (uint32_t i = 0; i < blockCount; i++) {
            const DataBlock& b = data.blocks[i];
            const TileTable& t = *tilesOf[i];
            if (!t.texels.empty()) {
                out.write(reinterpret_cast<const char*>(t.texels.data()), t.texels.size() * sizeof(uint32_t));
            }
            if (!t.materials.empty()) {
                out.write(reinterpret_cast<const char*>(t.materials.data()), t.materials.size());
            }
            if (!b.envelope.empty()) {
                out.write(reinterpret_cast<const char*>(b.envelope.data()),
                          b.envelope.size() * sizeof(uint32_t));
            }
            if (!b.envelopeMotion.empty()) {
                out.write(reinterpret_cast<const char*>(b.envelopeMotion.data()), b.envelopeMotion.size());
            }
            for (const TileTable& level : levels[i]) {
                out.write(reinterpret_cast<const char*>(level.texels.data()), level.texels.size() * sizeof(uint32_t));
                if (!level.materials.empty()) out.write(reinterpret_cast<const char*>(level.materials.data()), level.materials.size());
            }
        }

        out.close();
        // Checked rather than assumed: the geometry is the part of a save that matters, and a
        // failure here used to be invisible to the caller -- saveComposeToDisk went on to write a
        // compose.json referencing a .data that was never written, and reported success.
        out.flush();
        if (!out) {
            core::error("writeDataFile: Failed while writing {} -- the file is incomplete", path);
            return false;
        }
        core::info("writeDataFile: Successfully wrote {} block(s)", blockCount);
        return true;
    }

    DataFile readDataFile(const std::string& path) {
        core::info("readDataFile: Reading .data container from: {}", path);
        DataFile data;

        std::ifstream in(path, std::ios::binary);
        if (!in) {
            core::error("readDataFile: Failed to open file for reading: {}", path);
            return data;
        }

        char magic[4];
        in.read(magic, 4);
        if (std::memcmp(magic, PVDT_MAGIC, 4) != 0) {
            core::error("readDataFile: Bad magic in {} (expected PVDT) - not a .data container", path);
            return {};
        }

        data.version = readPod<uint32_t>(in);
        // v1 is still refused, not warned through: it stored per-voxel voxelTypeData and no material
        // bytes, so there is nothing to hand the GPU without rebuilding the whole material system at
        // load -- which is exactly what v2 exists to stop doing. Re-voxelize v1 content to upgrade it.
        //
        // v2 IS read, and this is the difference that makes the envelope an adjacent structure rather
        // than a migration. Everything v3 added is optional, so a v2 file is simply a v3 file in which
        // no block animates -- readBlockEntry leaves those fields zero and every reader downstream
        // already treats zero as absent. Refusing v2 would have meant re-voxelizing every asset in the
        // tree to gain a feature almost none of them use.
        if (data.version < PVDT_VERSION_MIN || data.version > PVDT_VERSION) {
            core::error("readDataFile: {} is .data version {}, and only versions {}..{} are supported. "
                        "Re-voxelize this asset.", path, data.version, PVDT_VERSION_MIN, PVDT_VERSION);
            return {};
        }
        (void)readPod<uint32_t>(in);   // flags, reserved
        const uint32_t blockCount = readPod<uint32_t>(in);
        data.resolution = readPod<uint32_t>(in);
        data.voxelScale = readPod<float>(in);

        // Read the block table first, then seek to each blob.
        std::vector<BlockEntry> entries(blockCount);
        for (uint32_t i = 0; i < blockCount; i++) {
            entries[i] = readBlockEntry(in, data.version);
            entries[i].resolution = data.resolution;
        }

        data.blocks.resize(blockCount);
        uint32_t envelopeBlocks = 0;
        for (uint32_t i = 0; i < blockCount; i++) {
            DataBlock& b = data.blocks[i];
            b.gridX = entries[i].gridX;
            b.gridY = entries[i].gridY;
            b.gridZ = entries[i].gridZ;
            readBlockBlobs(in, entries[i], b);
            if (!b.envelope.empty()) envelopeBlocks++;
        }

        in.close();
        core::info("readDataFile: Successfully read {} block(s) (v{}, resolution {}, voxelScale {}, "
                   "{} with an animation envelope)",
                   blockCount, data.version, data.resolution, data.voxelScale, envelopeBlocks);
        return data;
    }

    DataFileHeader readDataFileHeader(const std::string& path) {
        DataFileHeader hdr;
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            core::error("readDataFileHeader: Failed to open file for reading: {}", path);
            return hdr;
        }
        char magic[4];
        in.read(magic, 4);
        if (std::memcmp(magic, PVDT_MAGIC, 4) != 0) {
            core::error("readDataFileHeader: Bad magic in {} (expected PVDT)", path);
            return {};
        }
        hdr.version = readPod<uint32_t>(in);
        if (hdr.version < PVDT_VERSION_MIN || hdr.version > PVDT_VERSION) {
            core::error("readDataFileHeader: {} is .data version {}, and only versions {}..{} are "
                        "supported. Re-voxelize this asset.", path, hdr.version, PVDT_VERSION_MIN, PVDT_VERSION);
            return {};
        }
        (void)readPod<uint32_t>(in);   // flags, reserved
        const uint32_t blockCount = readPod<uint32_t>(in);
        hdr.resolution = readPod<uint32_t>(in);
        hdr.voxelScale = readPod<float>(in);

        hdr.blocks.resize(blockCount);
        for (uint32_t i = 0; i < blockCount; i++) {
            hdr.blocks[i] = readBlockEntry(in, hdr.version);
            hdr.blocks[i].resolution = hdr.resolution;
        }
        return hdr;
    }

    DataBlock readDataBlock(const std::string& path, const BlockEntry& entry) {
        DataBlock b;
        b.gridX = entry.gridX;
        b.gridY = entry.gridY;
        b.gridZ = entry.gridZ;
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            core::error("readDataBlock: Failed to open file for reading: {}", path);
            return b;
        }
        readBlockBlobs(in, entry, b);
        return b;
    }

    DataBlock readDataBlockLevel(const std::string& path, const BlockEntry& entry, uint32_t lod) {
        const uint32_t res = std::max(entry.resolution, 1u);
        lod = clampRenderLOD(res, lod);
        if (lod == 0) return readDataBlock(path, entry);
        // Stored (v5): that level's arrays alone.
        if (lod <= entry.levelCount) {
            const BlockEntry::Level& level = entry.levels[lod - 1];
            DataBlock b;
            b.gridX = entry.gridX;
            b.gridY = entry.gridY;
            b.gridZ = entry.gridZ;
            std::ifstream in(path, std::ios::binary);
            if (!in) {
                core::error("readDataBlockLevel: Failed to open file for reading: {}", path);
                return b;
            }
            b.tiles.texels.resize(level.tableLength);
            b.tiles.materials.resize(level.materialLength);
            in.seekg(static_cast<std::streamoff>(level.offset), std::ios::beg);
            in.read(reinterpret_cast<char*>(b.tiles.texels.data()), std::streamsize(level.tableLength) * 4);
            if (level.materialLength) in.read(reinterpret_cast<char*>(b.tiles.materials.data()), level.materialLength);
            g_bytesRead += uint64_t(level.tableLength) * 4u + level.materialLength;
            b.tiles.resolution = resolutionAtLOD(res, lod);
            b.tiles.leafStart = b.tiles.texels.empty() ? 0u : uint32_t(tileTableLayout(b.tiles).leafStart);
            if (!in || !tileTableWellFormed(b.tiles)) {
                core::error("readDataBlockLevel: block ({}, {}, {})'s level {} is malformed; it is dropped",
                            entry.gridX, entry.gridY, entry.gridZ, lod);
                b.tiles = TileTable{};
                return b;
            }
            tileTableRecount(b.tiles);
            return b;
        }
        // Not stored (v2-v4): the whole block, downsampled here.
        DataBlock b = readDataBlock(path, entry);
        if (b.tiles.texels.empty() && !b.geometry.empty()) b.tiles = buildTileTable(b.geometry, b.materialIDs, res);
        if (b.tiles.resolution == 0) b.tiles.resolution = res;
        if (!b.tiles.texels.empty()) b.tiles = downsampleTileTable(b.tiles, lod);
        b.geometry = {};
        b.materialIDs = {};
        b.envelope = {};
        b.envelopeMotion = {};
        return b;
    }

    uint64_t dataBytesRead() { return g_bytesRead.load(); }

    DataBlock readDataBlock(const std::string& path, uint32_t blockIndex) {
        DataFileHeader hdr = readDataFileHeader(path);
        if (blockIndex >= hdr.blocks.size()) {
            core::error("readDataBlock: block index {} out of range ({} blocks) in {}",
                        blockIndex, hdr.blocks.size(), path);
            return {};
        }
        return readDataBlock(path, hdr.blocks[blockIndex]);
    }

    namespace {
        // An `attachments` object: key -> value, each value kept as JSON text. Values are not
        // looked inside -- what they mean is the business of whichever program owns the key -- so
        // anything that parsed as JSON is kept, including shapes no program here would write.
        std::map<std::string, std::string> readAttachments(const nlohmann::json& owner,
                                                           const std::string& where) {
            std::map<std::string, std::string> attachments;
            if (!owner.contains("attachments")) return attachments;
            const nlohmann::json& block = owner["attachments"];
            if (!block.is_object()) {
                core::warn("parseComposeJson: 'attachments' in {} is not an object - ignoring it", where);
                return attachments;
            }
            for (const auto& [key, value] : block.items()) attachments[key] = value.dump();
            return attachments;
        }
    }

    ComposeDoc parseComposeJson(const std::string& composeJsonPath) {
        core::info("parseComposeJson: Parsing {}", composeJsonPath);
        ComposeDoc doc;
        doc.version = 0;

        std::ifstream in(composeJsonPath);
        if (!in) {
            core::error("parseComposeJson: Failed to open {}", composeJsonPath);
            return doc;
        }
        std::string contents((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();

        // ignore_comments = true: permit // and /* */ comments for authoring convenience.
        nlohmann::json json = nlohmann::json::parse(contents, nullptr, false, true);
        if (json.is_discarded()) {
            core::error("parseComposeJson: Malformed JSON in {}", composeJsonPath);
            return doc;
        }

        doc.version = json.value("version", 0u);
        if (doc.version != COMPOSE_VERSION) {
            core::error("parseComposeJson: Unsupported compose version {} in {} (expected {})",
                        doc.version, composeJsonPath, COMPOSE_VERSION);
            doc.version = 0;
            return doc;
        }
        doc.name = json.value("name", std::string(""));
        doc.attachments = readAttachments(json, composeJsonPath);

        if (!json.contains("components") || !json["components"].is_array()) {
            core::error("parseComposeJson: Missing or invalid 'components' array in {}", composeJsonPath);
            doc.version = 0;
            return doc;
        }

        for (const auto& jc : json["components"]) {
            ComposeComponent c;

            std::string typeStr = jc.value("type", std::string(""));
            if (typeStr == "data") {
                c.type = ComponentType::Data;
            } else if (typeStr == "asset") {
                c.type = ComponentType::Asset;
            } else {
                core::error("parseComposeJson: Component with invalid/missing 'type' in {} - skipping", composeJsonPath);
                continue;
            }

            if (!jc.contains("source") || !jc["source"].is_string()) {
                core::error("parseComposeJson: Component missing 'source' in {} - skipping", composeJsonPath);
                continue;
            }
            c.source = jc["source"].get<std::string>();

            // Optional human-readable local name.
            if (jc.contains("name") && jc["name"].is_string()) {
                c.name = jc["name"].get<std::string>();
            }
            // Optional persistent id, unique within this file. Absent in files written before ids
            // existed; the loader assigns one, and the next save writes it.
            if (jc.contains("id") && jc["id"].is_number_unsigned()) {
                c.id = jc["id"].get<uint32_t>();
            }

            if (jc.contains("position") && jc["position"].is_array() && jc["position"].size() == 3) {
                c.position = core::vec3(jc["position"][0].get<float>(),
                                        jc["position"][1].get<float>(),
                                        jc["position"][2].get<float>());
            }

            if (jc.contains("rotation") && jc["rotation"].is_array()) {
                const auto& r = jc["rotation"];
                if (r.size() == 3) {
                    // Euler degrees, applied intrinsically X -> Y -> Z.
                    core::vec3 euler(r[0].get<float>(), r[1].get<float>(), r[2].get<float>());
                    c.rotation = core::quat(core::radians(euler));
                } else if (r.size() == 4) {
                    // Quaternion [x, y, z, w]; glm::quat constructor is (w, x, y, z).
                    c.rotation = core::quat(r[3].get<float>(), r[0].get<float>(),
                                            r[1].get<float>(), r[2].get<float>());
                } else {
                    core::warn("parseComposeJson: 'rotation' must have 3 or 4 elements in {} - using identity", composeJsonPath);
                }
            }

            if (jc.contains("scale")) {
                const auto& s = jc["scale"];
                if (s.is_number()) {
                    c.scale = core::vec3(s.get<float>());
                } else if (s.is_array() && s.size() == 3) {
                    c.scale = core::vec3(s[0].get<float>(), s[1].get<float>(), s[2].get<float>());
                } else {
                    core::warn("parseComposeJson: 'scale' must be a number or 3-array in {} - using 1.0", composeJsonPath);
                }
            }

            std::string mutStr = jc.value("mutability", std::string("locked"));
            if (mutStr == "direct") c.mutability = Mutability::Direct;
            else if (mutStr == "copy") c.mutability = Mutability::Copy;
            else c.mutability = Mutability::Locked;

            c.attachments = readAttachments(jc, composeJsonPath);

            // The palette, in slot order -- the .data's material bytes are indices into it, so the
            // order is data and a reordering here recolours the geometry. Colours are [R, G, B] at
            // 10 bits each (0-1023), which is the precision Material::packedColor holds and the GPU
            // reads; writing them as three plain numbers keeps a hand-edit of a colour possible,
            // which a packed integer would not.
            if (jc.contains("palette") && jc["palette"].is_array()) {
                for (const auto& jm : jc["palette"]) {
                    Material material;
                    if (jm.contains("name") && jm["name"].is_string()) {
                        material.name = jm["name"].get<std::string>();
                    }
                    if (jm.contains("color") && jm["color"].is_array() && jm["color"].size() == 3) {
                        uint32_t red   = jm["color"][0].get<uint32_t>() & 0x3FFu;
                        uint32_t green = jm["color"][1].get<uint32_t>() & 0x3FFu;
                        uint32_t blue  = jm["color"][2].get<uint32_t>() & 0x3FFu;
                        material.packedColor = (red << 20) | (green << 10) | blue;
                    }

                    // The non-colour properties. Every one of them is optional and every one
                    // defaults to the value that makes the entry behave exactly as a colour-only
                    // entry always has (see the zero rule on Material in scene.h), so a palette
                    // written before these existed parses to the same bits it used to.
                    //
                    // They go out as floats in their natural units rather than as the packed bytes
                    // the GPU reads, for the same reason the colour goes out as three numbers: the
                    // file is meant to survive a hand-edit. The quantization back to bytes here is
                    // the same one the editor's sliders go through, so a load/save round trip is a
                    // fixed point rather than a slow drift.
                    if (jm.contains("emission") && jm["emission"].is_array() && jm["emission"].size() == 3) {
                        uint32_t red   = jm["emission"][0].get<uint32_t>() & 0x3FFu;
                        uint32_t green = jm["emission"][1].get<uint32_t>() & 0x3FFu;
                        uint32_t blue  = jm["emission"][2].get<uint32_t>() & 0x3FFu;
                        material.packedEmission = (red << 20) | (green << 10) | blue;
                    }
                    float glossiness   = jm.value("glossiness", 0.0f);
                    float metallic     = jm.value("metallic", 0.0f);
                    float transparency = jm.value("transparency", 0.0f);
                    float ior          = jm.value("ior", 1.0f);
                    material.packedSurface = packSurfaceWord(glossiness, metallic, transparency, ior);

                    float emissiveStrength = jm.value("emissiveStrength", 0.0f);
                    float transmission     = jm.value("transmission", 0.0f);
                    uint32_t flags         = jm.value("flags", 0u);
                    material.packedExtra = packExtraWord(emissiveStrength, transmission, flags);
                    if (jm.contains("physics") && jm["physics"].is_string()) {
                        material.physics = jm["physics"].get<std::string>();
                    }
                    if (c.palette.size() >= MAX_MATERIALS_PER_COMPONENT) {
                        core::warn("parseComposeJson: '{}' has more than {} materials in {} - "
                                   "the rest are dropped", c.source, MAX_MATERIALS_PER_COMPONENT,
                                   composeJsonPath);
                        break;
                    }
                    c.palette.push_back(std::move(material));
                }
                // A 256th entry is slot 255, which no edit can name: folded into its nearest.
                const std::string foldedName = c.palette.size() > MAX_PALETTE_ENTRIES ? c.palette.back().name : std::string();
                c.foldedSlot = utils::foldOverflowSlot(c.palette);
                if (c.foldedSlot != INVALID_MATERIAL)
                    core::warn("parseComposeJson: '{}' has {} materials in {}; slot 255 ('{}') is not a slot (it means none), "
                               "so its voxels take slot {} ('{}'), the nearest", c.source, MAX_MATERIALS_PER_COMPONENT,
                               composeJsonPath, foldedName, c.foldedSlot, c.palette[c.foldedSlot].name);
            }

            doc.components.push_back(std::move(c));
        }

        core::info("parseComposeJson: Parsed '{}' with {} component(s)", doc.name, doc.components.size());
        return doc;
    }

    namespace {
    // loadComposeFromDisk, and with `lazy` openComposeFromDisk: the same walk, which reads only the
    // .data headers and lists each block in *lazy instead of making its chunk.
    Scene loadCompose(const std::string& folderPath, std::vector<SceneBlockSource>* lazy) {
        core::info("loadComposeFromDisk: {} compose scene from folder: {}", lazy ? "Opening" : "Loading", folderPath);
        Scene scene;

        std::unordered_map<std::string, DataFile> dataCache;
        std::unordered_map<std::string, DataFileHeader> headerCache;
        // Shared geometry pool: each unique (resolved .data path + block grid coords) is stored once
        // and referenced by every instance chunk via Chunk.geometryPoolIndex.
        std::vector<GeometryBlob> geometryPool;
        std::unordered_map<std::string, int32_t> poolKeyToIndex;
        std::vector<std::string> folderStack;
        // Distinct cyclic dependencies already warned about, so a cycle logs once (not per level).
        std::unordered_set<std::string> warnedCycles;
        uint32_t nextChunkID = 0;

        // The document's own folder, hoisted above `expand` because every asset entry has to be
        // measured against it -- see the externalSource decision below.
        const std::string documentRoot = std::filesystem::weakly_canonical(folderPath).string();

        // Is `candidate` inside the document's own folder?
        //
        // This is the whole of the difference between an asset this document *owns* and one it
        // *references*. saveComposeToDisk stores a nested asset as a sub-folder named after it
        // (`source: "New_Asset"` -> `<document>/New_Asset/compose.json`), so a path under the
        // document root is this document's own storage, however it got written.
        auto insideDocument = [&documentRoot](const std::string& candidate) {
            std::filesystem::path relative =
                std::filesystem::path(candidate).lexically_relative(documentRoot);
            if (relative.empty()) return false;
            const std::string text = relative.generic_string();
            // "." is the root itself; anything starting ".." has climbed out of it.
            return text == "." || text.rfind("..", 0) != 0;
        };

        // P6: expand now creates component records for every compose.json entry, including
        // Asset folders, and links parent/children. Chunks are created directly in scene.chunks.
        std::function<void(const std::string&, const core::mat4&,
                           ComponentHandle, int, std::unordered_set<std::string>)> expand =
            [&](const std::string& folder, const core::mat4& parentWorld,
                ComponentHandle parentHandle, int depth,
                std::unordered_set<std::string> siblingNames) {
            if (depth > MAX_RECURSION_DEPTH) {
                core::trace("loadComposeFromDisk: Recursion depth cap ({}) reached at {}", MAX_RECURSION_DEPTH, folder);
                return;
            }

            std::string composeJsonPath = (std::filesystem::path(folder) / "compose.json").string();
            core::trace("loadComposeFromDisk: processing folder=\"{}\" depth={}", folder, depth);
            ComposeDoc doc = parseComposeJson(composeJsonPath);
            if (doc.version == 0) {
                core::error("loadComposeFromDisk: Failed to load compose.json at {}", folder);
                return;
            }
            // The folder's own block belongs to the node that stands for the folder -- the Asset
            // record this call is expanding -- or, for the document's top-level folder, which has no
            // node, to INVALID_COMPONENT_HANDLE. saveComposeToDisk writes it back from the same place.
            attachRaw(scene, parentHandle, AttachmentScope::Document, doc.attachments);

            // Every record this file makes, for the id pass after the loop.
            std::vector<ComponentHandle> created;
            for (ComposeComponent& c : doc.components) {
                core::trace("loadComposeFromDisk:   component type={} source=\"{}\" name=\"{}\"",
                            c.type == ComponentType::Data ? "data" : "asset",
                            c.source, c.name.empty() ? "(auto)" : c.name);
                // P6.2b: Auto-generate name if absent.
                if (c.name.empty()) {
                    if (c.type == ComponentType::Data) {
                        std::filesystem::path p(c.source);
                        c.name = p.stem().string();
                    } else {
                        std::filesystem::path p(c.source);
                        c.name = p.filename().string();
                    }
                }
                // Disambiguate siblings at the same level.
                std::string disambiguated = c.name;
                for (int suffix = 2; !siblingNames.insert(disambiguated).second; ++suffix) {
                    disambiguated = c.name + "_" + std::to_string(suffix);
                }

                // Local transform: T * R * S (scale first, then rotate, then translate).
                core::mat4 local = glm::translate(core::mat4(1.0f), c.position)
                                 * glm::mat4_cast(c.rotation)
                                 * glm::scale(core::mat4(1.0f), c.scale);
                core::mat4 world = parentWorld * local;

                // P6.3b: Always create a ComponentRecord.
                ComponentHandle myHandle = static_cast<ComponentHandle>(scene.components.size());
                scene.components.push_back(ComponentRecord{});
                ComponentRecord& rec = scene.components.back();
                rec.generation     = scene.generationBase;
                rec.name           = disambiguated;
                rec.sourcePath     = "";
                rec.localPosition  = c.position;
                rec.localRotation  = c.rotation;
                rec.localScale     = c.scale.x; // uniform scale, v0.0
                rec.parent         = parentHandle;
                rec.localId        = c.id;
                created.push_back(myHandle);
                // Carried through as text, uninterpreted: whatever program owns a key decodes it when
                // it asks for it, and a key no program in this process asks for is written back as it
                // was read.
                attachRaw(scene, myHandle, AttachmentScope::Component, c.attachments);
                // The palette the .data's material bytes index into. It travels in compose.json, so
                // it lands here directly rather than being interned voxel by voxel out of the geometry
                // -- and two components instancing one .data can carry different colours for it.
                rec.materialPalette = c.palette;
                // Version 1, not the default 0, matching what addComponent stamps on the default
                // palette it creates. A component that has a palette has had one set, so 0 -- the
                // "never touched" value -- was the wrong number to report regardless. It also
                // happened to be the number that made a freshly loaded scene's versions sum to
                // exactly what a fresh GPUData stores, which the palette upload read as "already
                // uploaded"; that guard is fixed at its own end in rebuildGlobalPaletteTexture, and
                // this is here because two paths that build a palette should agree on the count.
                rec.paletteVersion = 1;

                // Link to parent.
                if (parentHandle != INVALID_COMPONENT_HANDLE) {
                    scene.components[parentHandle].children.push_back(myHandle);
                }

                if (c.type == ComponentType::Data) {
                    std::string resolved = std::filesystem::weakly_canonical(
                        std::filesystem::path(folder) / c.source).string();
                    rec.sourcePath = resolved;

                    // Eager: the whole file. Lazy: its header and block table only.
                    const DataFile* dataFile = nullptr;
                    const DataFileHeader* header = nullptr;
                    if (lazy) {
                        auto it = headerCache.find(resolved);
                        if (it == headerCache.end()) it = headerCache.emplace(resolved, readDataFileHeader(resolved)).first;
                        header = &it->second;
                    } else {
                        auto it = dataCache.find(resolved);
                        if (it == dataCache.end()) it = dataCache.emplace(resolved, readDataFile(resolved)).first;
                        dataFile = &it->second;
                    }
                    const uint32_t fileResolution = lazy ? header->resolution : dataFile->resolution;
                    const float    fileVoxelScale = lazy ? header->voxelScale : dataFile->voxelScale;
                    const size_t   blockCount = lazy ? header->blocks.size() : dataFile->blocks.size();
                    auto blockCoord = [&](size_t i) {
                        return lazy ? core::ivec3(header->blocks[i].gridX, header->blocks[i].gridY, header->blocks[i].gridZ)
                                    : core::ivec3(dataFile->blocks[i].gridX, dataFile->blocks[i].gridY, dataFile->blocks[i].gridZ);
                    };

                    if (fileResolution == 0 || blockCount == 0) {
                        core::warn("loadComposeFromDisk: .data at {} is empty or invalid - skipping", resolved);
                        continue;
                    }

                    // Decompose the world matrix into scale (per basis vector) + pure rotation.
                    core::vec3 col0 = core::vec3(world[0]);
                    core::vec3 col1 = core::vec3(world[1]);
                    core::vec3 col2 = core::vec3(world[2]);
                    float sx = core::length(col0);
                    float sy = core::length(col1);
                    float sz = core::length(col2);
                    if (std::abs(sx - sy) > 1e-4f || std::abs(sx - sz) > 1e-4f) {
                        core::error("loadComposeFromDisk: Non-uniform scale on data leaf '{}' "
                                    "({}, {}, {}); rejected. Use uniform scale on data leaves (v0.0).",
                                    resolved, sx, sy, sz);
                        continue;
                    }
                    float uniformScale = sx;

                    core::mat3 rotMat = core::mat3(col0 / sx, col1 / sy, col2 / sz);
                    core::quat worldRotation = glm::quat_cast(rotMat);

                    float localBlockScale = createChunkScaleFromVoxelScaleAndResolution(
                        fileVoxelScale, static_cast<int>(fileResolution));

                    // Lazy: where each block is, and the component's data reference now -- an edit
                    // reads the resolution from it, and there may be no loaded block to take it from.
                    auto listBlock = [&](size_t i) {
                        lazy->push_back({myHandle, resolved, header->blocks[i], fileResolution, fileVoxelScale, c.mutability, c.foldedSlot});
                    };
                    if (lazy) {
                        DataReference reference{resolved, fileResolution, fileVoxelScale * uniformScale};
                        int32_t found = -1;
                        for (size_t i = 0; i < scene.dataReferences.size() && found < 0; i++) {
                            const DataReference& r = scene.dataReferences[i];
                            if (r.sourceDataPath == reference.sourceDataPath && r.resolution == reference.resolution &&
                                r.voxelScale == reference.voxelScale) found = int32_t(i);
                        }
                        if (found < 0) {
                            found = int32_t(scene.dataReferences.size());
                            scene.dataReferences.push_back(reference);
                        }
                        rec.dataRefID = found;
                    }

                    auto makeChunk = [&](const DataBlock& block) {
                        Chunk chunk;
                        chunk.header.chunkID = nextChunkID++;
                        chunk.header.resolution = fileResolution;
                        chunk.header.voxelScale = fileVoxelScale * uniformScale;
                        chunk.header.scale = localBlockScale * uniformScale;
                        chunk.nativeScale = localBlockScale;
                        core::vec3 blockLocalCorner =
                            core::vec3(block.gridX, block.gridY, block.gridZ) * localBlockScale;
                        chunk.header.position = core::vec3(world * core::vec4(blockLocalCorner, 1.0f));
                        chunk.header.rotation = worldRotation;
                        chunk.mutability = c.mutability;
                        std::string poolKey = resolved + "#" + std::to_string(block.gridX) + "_" +
                                              std::to_string(block.gridY) + "_" + std::to_string(block.gridZ) +
                                              "#" + std::to_string(static_cast<int>(c.mutability)) +
                                              "#" + std::to_string(int(c.foldedSlot));
                        auto poolIt = poolKeyToIndex.find(poolKey);
                        if (poolIt == poolKeyToIndex.end()) {
                            int32_t idx = static_cast<int32_t>(geometryPool.size());
                            GeometryBlob gb;
                            // Both arrays go in as they came off disk. v1 had to rebuild the material
                            // system here -- intern every voxel's colour, regenerate the tree64, rebake
                            // the material bytes -- and v2 exists to delete exactly that: the file
                            // already holds what the GPU reads. The brick map stays null until the
                            // first edit asks for one (ensureBrickMapExists).
                            if (!block.tiles.texels.empty()) setBlobTiles(gb, block.tiles);
                            else setBlobTree(gb, block.geometry, block.materialIDs);
                            if (c.foldedSlot != INVALID_MATERIAL)   // a 256th palette entry's voxels, moved
                                remapSlotBytes(editBlobMaterials(gb), INVALID_MATERIAL, c.foldedSlot);
                            // Empty for every v2 file and for every v3 file with no animation, which
                            // is the overwhelming majority. Carried straight through for the same
                            // reason the pair above is: the file already holds what the GPU reads.
                            gb.envelope         = block.envelope;
                            gb.envelopeMotion   = block.envelopeMotion;
                            gb.sourceDataPath   = resolved;
                            gb.sourceBlockCoord = core::ivec3(block.gridX, block.gridY, block.gridZ);

                            geometryPool.push_back(std::move(gb));
                            poolIt = poolKeyToIndex.emplace(poolKey, idx).first;
                        }
                        chunk.geometryPoolIndex = poolIt->second;
                        geometryPool[chunk.geometryPoolIndex].refCount++;
                        chunk.requestedLOD = 0;
                        return chunk;
                    };

                    // P6.3c: Create chunks directly in scene.chunks (tree order).
                    if (blockCount > 1) {
                        rec.kind = ComponentKind::Grid;
                        rec.gridIndex = static_cast<int32_t>(scene.grids.size());

                        SceneGrid grid;
                        grid.origin    = core::vec3(world[3]);
                        grid.cellSize  = localBlockScale * uniformScale;
                        grid.nativeCellSize = localBlockScale;
                        grid.rotation  = worldRotation;
                        core::ivec3 dims(0);
                        for (size_t i = 0; i < blockCount; i++) dims = glm::max(dims, blockCoord(i) + 1);
                        grid.dims = dims;
                        grid.cellToChunk.assign(
                            static_cast<size_t>(dims.x) * dims.y * dims.z, -1);
                        grid.componentHandle = myHandle;
                        grid.originCellCoord = core::ivec3(0);

                        for (size_t i = 0; i < blockCount; i++) {
                            core::ivec3 coord = blockCoord(i);
                            if (coord.x < 0 || coord.y < 0 || coord.z < 0) {
                                core::warn("loadComposeFromDisk: negative grid coord in '{}' - skipping block", resolved);
                                continue;
                            }
                            int lin = coord.x + dims.x * (coord.y + dims.y * coord.z);
                            if (lazy) {
                                grid.cellToChunk[lin] = CELL_NOT_LOADED;
                                listBlock(i);
                                continue;
                            }
                            Chunk chunk = makeChunk(dataFile->blocks[i]);
                            chunk.gridIndex       = rec.gridIndex;
                            chunk.cellIndex       = lin;
                            chunk.componentHandle = myHandle;
                            grid.cellToChunk[lin] = static_cast<int32_t>(scene.chunks.size());
                            scene.chunks.push_back(std::move(chunk));
                        }
                        scene.grids.push_back(std::move(grid));
                    } else {
                        rec.kind = ComponentKind::Chunk;
                        if (lazy) {
                            rec.chunkHandle = INVALID_CHUNK_HANDLE;
                            listBlock(0);
                        }
                        static const std::vector<DataBlock> none;
                        for (const DataBlock& block : lazy ? none : dataFile->blocks) {
                            Chunk chunk = makeChunk(block);
                            chunk.componentHandle = myHandle;
                            rec.chunkHandle = static_cast<ChunkHandle>(scene.chunks.size());
                            scene.chunks.push_back(std::move(chunk));
                        }
                    }
                } else { // Asset
                    rec.kind = ComponentKind::Asset;
                    std::string resolved = std::filesystem::weakly_canonical(
                        std::filesystem::path(folder) / c.source).string();
                    rec.sourcePath = resolved;
                    // An `asset` entry pointing *outside* this document is a reference: the file says
                    // "the contents of that folder go here", and marking it keeps that true across a
                    // save, so a document that referenced a shared asset still references it
                    // afterwards instead of being silently flattened into a private copy of it.
                    //
                    // **An entry pointing inside this document is not a reference, it is this
                    // document's own storage**, and marking it as external was a data-loss bug rather
                    // than a nuance. saveComposeToDisk writes a nested asset as a sub-folder named
                    // after it and recurses into it; reloading that file used to flag the asset
                    // external, and the next save wrote the bare reference back and *did not descend*
                    // -- so every edit inside it was silently discarded while the save reported
                    // success. One round trip through disk was enough to arm it, which is every
                    // document that has ever been saved and reopened.
                    rec.externalSource = !insideDocument(resolved);
                    if (!rec.externalSource) {
                        core::trace("loadComposeFromDisk: '{}' is this document's own asset at {}",
                                    c.name, resolved);
                    }

                    if (std::find(folderStack.begin(), folderStack.end(), resolved) != folderStack.end()) {
                        if (warnedCycles.insert(resolved).second) {
                            core::warn("loadComposeFromDisk: Cyclic asset dependency at '{}' — allowed, "
                                       "but recursion will be capped at depth {}.", resolved, MAX_RECURSION_DEPTH);
                        }
                    }

                    folderStack.push_back(resolved);
                    expand(resolved, world, myHandle, depth + 1,
                           std::unordered_set<std::string>{});
                    folderStack.pop_back();
                }
            }

            // Ids. The file's own win: an entity file links by them, so renumbering one that was
            // written would silently point its links at something else. Only a missing id, or the
            // second of two that clash (a hand edit), is assigned -- after every written one is in
            // place, so an assigned id cannot take a number a later entry already owns.
            std::unordered_set<uint32_t> seen;
            for (ComponentHandle h : created) {
                uint32_t& id = scene.components[h].localId;
                if (id != 0 && !seen.insert(id).second) {
                    core::warn("loadComposeFromDisk: id {} appears twice in {} - '{}' gets a new one",
                               id, composeJsonPath, scene.components[h].name);
                    id = 0;
                }
            }
            for (ComponentHandle h : created) ensureUniqueLocalId(scene, h);
        };

        scene.documentPath = documentRoot;
        const std::string& rootCanonical = documentRoot;
        folderStack.push_back(rootCanonical);
        expand(rootCanonical, core::mat4(1.0f), INVALID_COMPONENT_HANDLE, 0,
               std::unordered_set<std::string>{});
        folderStack.pop_back();

        // P6.3c: Rebuild loose list from tree (chunks with gridIndex < 0).
        for (ChunkHandle h = 0; h < scene.chunks.size(); ++h) {
            if (scene.chunks[h].alive && scene.chunks[h].gridIndex < 0)
                scene.looseChunks.push_back(h);
        }
        scene.looseChunkCount = static_cast<uint32_t>(scene.looseChunks.size());

        // Pool indices are absolute and stable.
        scene.geometryPool = std::move(geometryPool);

        core::info("loadComposeFromDisk: Loaded {} chunk(s) ({} loose, {} grid(s), {} unique geometry blob(s), {} component(s)) from compose scene",
                   scene.chunks.size(), scene.looseChunkCount, scene.grids.size(),
                   scene.geometryPool.size(), scene.components.size());
        return scene;
    }
    }

    Scene loadComposeFromDisk(const std::string& folderPath) {
        return loadCompose(folderPath, nullptr);
    }

    Scene openComposeFromDisk(const std::string& folderPath, std::vector<SceneBlockSource>& blocks) {
        blocks.clear();
        return loadCompose(folderPath, &blocks);
    }

    // --- Writing -------------------------------------------------------------------------------
    //
    // The inverse of everything above, and deliberately shaped as its mirror: writeComposeJson
    // answers parseComposeJson field for field, dataFileFromComponent answers the makeChunk lambda,
    // and saveComposeToDisk answers `expand`. A load followed by a save is meant to be a fixed point,
    // so wherever the two disagree the loader is the specification.

    namespace {
        // nlohmann's pretty printer puts every array element on its own line, which turns a colour
        // into six lines and a 256-entry palette into eighteen hundred. This collapses arrays whose
        // contents are purely numeric back onto one line, so `[512, 480, 470]` stays readable and the
        // arrays of *objects* -- components, the palette itself -- keep their indentation.
        //
        // A scanner rather than a regex, because a string literal in the document may contain
        // brackets and must not be looked inside.
        std::string compactNumericArrays(const std::string& text) {
            std::string out;
            out.reserve(text.size());

            for (size_t i = 0; i < text.size(); i++) {
                char c = text[i];
                if (c == '"') {
                    // Copy the whole literal, honouring backslash escapes.
                    size_t start = i++;
                    while (i < text.size() && text[i] != '"') i += (text[i] == '\\') ? 2 : 1;
                    out.append(text, start, std::min(i + 1, text.size()) - start);
                    continue;
                }
                if (c != '[') { out.push_back(c); continue; }

                // Look ahead for the matching ']' with nothing but numbers between.
                size_t scan = i + 1;
                bool numericOnly = true;
                while (scan < text.size() && text[scan] != ']') {
                    char inner = text[scan];
                    bool allowed = (inner >= '0' && inner <= '9') || inner == '-' || inner == '+' ||
                                   inner == '.' || inner == ',' || inner == 'e' || inner == 'E' ||
                                   inner == ' ' || inner == '\n' || inner == '\r' || inner == '\t';
                    if (!allowed) { numericOnly = false; break; }
                    scan++;
                }
                if (!numericOnly || scan >= text.size()) { out.push_back(c); continue; }

                out.push_back('[');
                bool pendingSpace = false;
                for (size_t inner = i + 1; inner < scan; inner++) {
                    char value = text[inner];
                    if (value == ' ' || value == '\n' || value == '\r' || value == '\t') {
                        pendingSpace = !out.empty() && out.back() != '[';
                        continue;
                    }
                    if (pendingSpace && value != ',') out.push_back(' ');
                    pendingSpace = false;
                    out.push_back(value);
                }
                out.push_back(']');
                i = scan;
            }
            return out;
        }
    }

    ComponentHandle instantiateComposeInto(Scene& scene, const std::string& folderPath,
                                           ComponentHandle parent,
                                           core::vec3 localPosition, core::quat localRotation,
                                           float localScale) {
        core::trace("instantiateComposeInto: Grafting {} into the open scene", folderPath);

        if (parent != INVALID_COMPONENT_HANDLE &&
            (parent >= scene.components.size() ||
             scene.components[parent].kind != ComponentKind::Asset)) {
            core::error("instantiateComposeInto: parent {} is not an Asset component", parent);
            return INVALID_COMPONENT_HANDLE;
        }

        Scene loaded = loadComposeFromDisk(folderPath);
        if (loaded.components.empty()) {
            core::error("instantiateComposeInto: {} loaded no components", folderPath);
            return INVALID_COMPONENT_HANDLE;
        }
        std::string name = std::filesystem::path(folderPath).filename().string();
        return instantiateSceneInto(scene, loaded, name, parent, localPosition, localRotation, localScale);
    }

    ComponentHandle instantiateSceneInto(Scene& scene, const Scene& loaded, const std::string& nameIn,
                                         ComponentHandle parent,
                                         core::vec3 localPosition, core::quat localRotation,
                                         float localScale, std::vector<int32_t>* sharedBlobs) {
        if (parent != INVALID_COMPONENT_HANDLE &&
            (parent >= scene.components.size() ||
             scene.components[parent].kind != ComponentKind::Asset)) {
            core::error("instantiateSceneInto: parent {} is not an Asset component", parent);
            return INVALID_COMPONENT_HANDLE;
        }
        if (loaded.components.empty()) {
            core::error("instantiateSceneInto: '{}' has no components", nameIn);
            return INVALID_COMPONENT_HANDLE;
        }
        if (sharedBlobs) sharedBlobs->resize(loaded.geometryPool.size(), -1);

        // Grids are appended, so they shift by a base. Components and chunks do not: their rows can
        // be reused ones scattered through the tables (Scene::slots), so each incoming row is mapped
        // to wherever it actually lands.
        const int32_t gridBase = static_cast<int32_t>(scene.grids.size());

        // The node the whole folder hangs from, created first so it owns componentBase and every
        // incoming component lands after it.
        std::string name = nameIn;
        if (name.empty()) name = "Asset";
        ComponentHandle root = addComponent(scene, ComponentKind::Asset, name, parent, 4, 1.0f);
        if (root == INVALID_COMPONENT_HANDLE) {
            core::error("instantiateComposeInto: could not create the asset node");
            return INVALID_COMPONENT_HANDLE;
        }
        // The node stands for the folder, as a nested asset's node does after a load, so anything
        // that reads files beside its compose.json -- the runtime's entities.json -- can find them.
        scene.components[root].sourcePath = loaded.documentPath;
        std::vector<ComponentHandle> componentRemap(loaded.components.size());
        for (ComponentHandle& slot : componentRemap) slot = reserveComponentSlot(scene);
        std::vector<ChunkHandle> chunkRemap(loaded.chunks.size(), INVALID_CHUNK_HANDLE);

        // Geometry pool first: the chunks appended below point into it, and a blob copied in has to
        // already have its destination index before anything references it. Blobs are copied whole
        // (the copy constructor deep-copies the brick map), and their refCounts come across unchanged
        // because exactly the same set of incoming chunks will reference them.
        std::vector<int32_t> poolRemap(loaded.geometryPool.size(), -1);
        for (size_t index = 0; index < loaded.geometryPool.size(); index++) {
            const GeometryBlob& source = loaded.geometryPool[index];
            if (source.refCount == 0) continue;   // A hole in the incoming pool; nothing points at it.
            int32_t shared = sharedBlobs ? (*sharedBlobs)[index] : -1;
            if (shared >= 0) {
                // The caller's pinned copy: the incoming chunks become further owners of it.
                scene.geometryPool[shared].refCount += source.refCount;
                poolRemap[index] = shared;
                continue;
            }
            GeometryBlob copy = source;
            copy.dirty = true;                    // Nothing of it has reached this scene's GPU yet.
            poolRemap[index] = poolInsertBlob(scene, std::move(copy));
            if (sharedBlobs) {
                scene.geometryPool[poolRemap[index]].refCount++;   // the caller's pin
                (*sharedBlobs)[index] = poolRemap[index];
            }
        }

        auto remapComponent = [&](ComponentHandle handle) -> ComponentHandle {
            return handle < componentRemap.size() ? componentRemap[handle] : INVALID_COMPONENT_HANDLE;
        };
        auto remapChunk = [&](ChunkHandle handle) -> ChunkHandle {
            return handle < chunkRemap.size() ? chunkRemap[handle] : INVALID_CHUNK_HANDLE;
        };

        for (size_t index = 0; index < loaded.chunks.size(); index++) {
            Chunk moved = loaded.chunks[index];
            if (moved.geometryPoolIndex >= 0 &&
                static_cast<size_t>(moved.geometryPoolIndex) < poolRemap.size()) {
                moved.geometryPoolIndex = poolRemap[moved.geometryPoolIndex];
            }
            moved.componentHandle = remapComponent(moved.componentHandle);
            if (moved.gridIndex >= 0) moved.gridIndex += gridBase;
            chunkRemap[index] = allocateChunkSlot(scene, std::move(moved));
        }

        for (const SceneGrid& grid : loaded.grids) {
            SceneGrid moved = grid;
            moved.componentHandle = remapComponent(moved.componentHandle);
            for (int32_t& cell : moved.cellToChunk) {
                if (cell >= 0) cell = static_cast<int32_t>(remapChunk(ChunkHandle(cell)));
            }
            scene.grids.push_back(std::move(moved));
        }

        // The incoming roots become the new node's children: given their parent before they are
        // placed, so none of them is ever indexed as a root of this scene. Everything below them
        // already points at its own parent.
        size_t adopted = 0;
        for (size_t index = 0; index < loaded.components.size(); index++) {
            ComponentRecord moved = loaded.components[index];
            if (moved.parent == INVALID_COMPONENT_HANDLE) {
                moved.parent = root;
                scene.components[root].children.push_back(componentRemap[index]);
                adopted++;
            } else {
                moved.parent = remapComponent(moved.parent);
            }
            for (ComponentHandle& child : moved.children) child = remapComponent(child);
            if (moved.kind == ComponentKind::Chunk) moved.chunkHandle = remapChunk(moved.chunkHandle);
            if (moved.gridIndex >= 0) moved.gridIndex += gridBase;
            // dataRefID indexes the incoming scene's dataReferences, which are not carried across --
            // they are a lazily built cache, and the first edit of each component rebuilds its own.
            moved.dataRefID = -1;
            placeComponent(scene, componentRemap[index], std::move(moved));
        }

        // Each incoming component's attachments move with it. The incoming document's own block
        // (INVALID_COMPONENT_HANDLE in Document scope: its top-level folder had no node) now has one --
        // the asset node made above -- so it lands there, which is where a later save of that node
        // writes it back from.
        appendAttachments(scene, loaded, [&](ComponentHandle handle) {
            return handle == INVALID_COMPONENT_HANDLE ? root : remapComponent(handle);
        });

        for (ChunkHandle handle : loaded.looseChunks) {
            scene.looseChunks.push_back(remapChunk(handle));
        }
        scene.looseChunkCount = static_cast<uint32_t>(scene.looseChunks.size());

        // Last, and through the ordinary setter: loadComposeFromDisk bakes world transforms into
        // every chunk header assuming its roots sit at the origin of the world, and this subtree no
        // longer does. setComponentTransform rebakes the whole subtree, which is exactly the
        // correction needed -- and it is needed even for an identity transform, because `parent` may
        // be somewhere else entirely.
        setComponentTransform(scene, root, localPosition, localRotation, localScale);

        core::trace("instantiateSceneInto: Grafted '{}' as component {} - {} top-level, {} "
                   "component(s), {} chunk(s), {} grid(s)", name, root, adopted,
                   loaded.components.size(), loaded.chunks.size(), loaded.grids.size());
        return root;
    }

    bool writeComposeJson(const std::string& composeJsonPath, const ComposeDoc& doc) {
        core::info("writeComposeJson: Writing {} component(s) to {}", doc.components.size(), composeJsonPath);

        nlohmann::json json;
        json["version"] = COMPOSE_VERSION;
        json["name"] = doc.name;
        // Written only when there are any, so a document no program has attached anything to comes
        // back off this writer exactly as it would have before attachments existed.
        auto writeAttachments = [&composeJsonPath](nlohmann::json& owner,
                                                   const std::map<std::string, std::string>& attachments) {
            if (attachments.empty()) return;
            nlohmann::json block = nlohmann::json::object();
            for (const auto& [key, text] : attachments) {
                nlohmann::json value = nlohmann::json::parse(text, nullptr, false);
                if (value.is_discarded()) {
                    // Only reachable through a traits `save` that produced something unparseable,
                    // since raw text is only ever text that already parsed.
                    core::error("writeComposeJson: attachment '{}' is not valid JSON in {} - not written",
                                key, composeJsonPath);
                    continue;
                }
                block[key] = std::move(value);
            }
            owner["attachments"] = std::move(block);
        };
        writeAttachments(json, doc.attachments);
        json["components"] = nlohmann::json::array();

        for (const ComposeComponent& c : doc.components) {
            nlohmann::json entry;
            entry["type"] = c.type == ComponentType::Data ? "data" : "asset";
            entry["source"] = c.source;
            if (!c.name.empty()) entry["name"] = c.name;
            if (c.id != 0) entry["id"] = c.id;
            entry["position"] = { c.position.x, c.position.y, c.position.z };
            // Four elements, so the parser takes it as a quaternion. Three would be read as Euler
            // degrees and would have to survive a conversion each way for no gain.
            entry["rotation"] = { c.rotation.x, c.rotation.y, c.rotation.z, c.rotation.w };
            if (c.scale.x == c.scale.y && c.scale.x == c.scale.z) {
                entry["scale"] = c.scale.x;
            } else {
                entry["scale"] = { c.scale.x, c.scale.y, c.scale.z };
            }
            switch (c.mutability) {
                case Mutability::Direct: entry["mutability"] = "direct"; break;
                case Mutability::Copy:   entry["mutability"] = "copy";   break;
                case Mutability::Locked: entry["mutability"] = "locked"; break;
            }
            // Slot order is the .data's material bytes' index space, so it is written verbatim --
            // including empty trailing slots, which still occupy an index.
            if (!c.palette.empty()) {
                nlohmann::json palette = nlohmann::json::array();
                for (const Material& material : c.palette) {
                    nlohmann::json materialJson;
                    if (!material.name.empty()) materialJson["name"] = material.name;
                    materialJson["color"] = { (material.packedColor >> 20) & 0x3FFu,
                                              (material.packedColor >> 10) & 0x3FFu,
                                              material.packedColor & 0x3FFu };
                    // Each property is written only when it is not its default, so a palette that
                    // is only colours writes byte-identical JSON to what this writer produced
                    // before the properties existed. Emitting `"glossiness": 0` on all 254 slots of
                    // every component would bury the fields that were actually set.
                    if (material.packedEmission != 0u) {
                        materialJson["emission"] = { (material.packedEmission >> 20) & 0x3FFu,
                                                     (material.packedEmission >> 10) & 0x3FFu,
                                                     material.packedEmission & 0x3FFu };
                    }
                    if (materialGlossiness(material) != 0.0f)   materialJson["glossiness"] = materialGlossiness(material);
                    if (materialMetallic(material) != 0.0f)     materialJson["metallic"] = materialMetallic(material);
                    if (materialTransparency(material) != 0.0f) materialJson["transparency"] = materialTransparency(material);
                    // IOR's default is 1.0 (no refraction), not 0 -- the packed byte is what is zero.
                    if ((material.packedSurface & 0xFFu) != 0u) materialJson["ior"] = materialIOR(material);
                    if (materialEmissiveStrength(material) != 0.0f) materialJson["emissiveStrength"] = materialEmissiveStrength(material);
                    if (materialTransmission(material) != 0.0f) materialJson["transmission"] = materialTransmission(material);
                    if (materialFlags(material) != 0u)          materialJson["flags"] = materialFlags(material);
                    if (!material.physics.empty())              materialJson["physics"] = material.physics;
                    palette.push_back(std::move(materialJson));
                }
                entry["palette"] = std::move(palette);
            }
            writeAttachments(entry, c.attachments);
            json["components"].push_back(std::move(entry));
        }

        std::filesystem::path parent = std::filesystem::path(composeJsonPath).parent_path();
        if (!parent.empty()) {
            std::error_code errorCode;
            std::filesystem::create_directories(parent, errorCode);
        }

        std::ofstream out(composeJsonPath);
        if (!out) {
            core::error("writeComposeJson: Failed to open {} for writing", composeJsonPath);
            return false;
        }
        out << compactNumericArrays(json.dump(2)) << "\n";
        if (!out) {
            core::error("writeComposeJson: Failed while writing {}", composeJsonPath);
            return false;
        }
        return true;
    }

    DataFile dataFileFromComponent(const Scene& scene, ComponentHandle handle) {
        DataFile data;
        if (handle >= scene.components.size()) return data;
        const ComponentRecord& comp = scene.components[handle];

        // Appends one chunk as a block, and takes the file-wide parameters off the first one seen --
        // every block of a .data shares a resolution and a voxelScale by the format's definition.
        auto appendBlock = [&](const Chunk& chunk, core::ivec3 gridCoord) {
            if (chunk.geometryPoolIndex < 0 ||
                static_cast<size_t>(chunk.geometryPoolIndex) >= scene.geometryPool.size()) {
                return;
            }
            const GeometryBlob& blob = scene.geometryPool[chunk.geometryPoolIndex];

            DataBlock block;
            block.gridX = gridCoord.x;
            block.gridY = gridCoord.y;
            block.gridZ = gridCoord.z;
            // The blob's tile table, as it is: what the GPU is drawing and what edits changed in place.
            block.tiles = blobTiles(blob);
            block.envelope = blob.envelope;
            block.envelopeMotion = blob.envelopeMotion;

            if (block.tiles.texels.empty()) return;

            if (data.resolution == 0) {
                data.resolution = chunk.header.resolution;
                // nativeScale is voxelScale * resolution with the ancestor chain's scale factored
                // out; header.voxelScale has that scale multiplied in. See the header comment.
                data.voxelScale = (chunk.nativeScale > 0.0f && chunk.header.resolution > 0)
                    ? chunk.nativeScale / static_cast<float>(chunk.header.resolution)
                    : chunk.header.voxelScale;
            }
            data.blocks.push_back(std::move(block));
        };

        if (comp.kind == ComponentKind::Chunk) {
            if (comp.chunkHandle < scene.chunks.size() && scene.chunks[comp.chunkHandle].alive) {
                appendBlock(scene.chunks[comp.chunkHandle], core::ivec3(0));
            }
        } else if (comp.kind == ComponentKind::Grid) {
            if (comp.gridIndex >= 0 && static_cast<size_t>(comp.gridIndex) < scene.grids.size()) {
                const SceneGrid& grid = scene.grids[static_cast<size_t>(comp.gridIndex)];
                for (size_t cell = 0; cell < grid.cellToChunk.size(); cell++) {
                    int32_t chunkIndex = grid.cellToChunk[cell];
                    if (chunkIndex < 0 || static_cast<size_t>(chunkIndex) >= scene.chunks.size()) continue;
                    if (!scene.chunks[chunkIndex].alive) continue;
                    // The inverse of the loader's linearisation:
                    // lin = x + dims.x * (y + dims.y * z).
                    int32_t linear = static_cast<int32_t>(cell);
                    core::ivec3 coord(linear % grid.dims.x,
                                      (linear / grid.dims.x) % grid.dims.y,
                                      linear / (grid.dims.x * grid.dims.y));
                    appendBlock(scene.chunks[chunkIndex], coord);
                }
            }
        }

        return data;
    }

    namespace {
        // A component name is a user-facing string; a filename is not. Anything outside the portable
        // set becomes an underscore, so a component called "Wall (north) #2" cannot produce a path the
        // loader has to quote or a platform refuses.
        std::string sanitizeForFilename(const std::string& name) {
            std::string safe;
            safe.reserve(name.size());
            for (char c : name) {
                bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
                safe.push_back(ok ? c : '_');
            }
            // Leading dots would make a hidden file, and an all-empty name would make none at all.
            size_t firstKept = safe.find_first_not_of('.');
            if (firstKept == std::string::npos) return "component";
            return safe.substr(firstKept);
        }
    }

    bool saveComposeToDisk(const Scene& scene, ComponentHandle root, const std::string& folderPath) {
        // Which components this folder's compose.json describes: an Asset's children, or every root
        // component when there is no Asset to stand in for the whole scene.
        std::vector<ComponentHandle> members;
        if (root == INVALID_COMPONENT_HANDLE) {
            members = rootComponents(scene);   // creation order, whatever rows they sit in
        } else if (root < scene.components.size()) {
            members = scene.components[root].children;
        } else {
            core::error("saveComposeToDisk: root handle {} is out of range", root);
            return false;
        }
        // A block that is not loaded would be written as empty: the save would erase it.
        {
            std::vector<ComponentHandle> pending = members;
            while (!pending.empty()) {
                ComponentHandle h = pending.back();
                pending.pop_back();
                if (!isComponentAlive(scene, h)) continue;
                const ComponentRecord& c = scene.components[h];
                if (hasUnloadedBlocks(scene, h)) {
                    core::error("saveComposeToDisk: '{}' has blocks that are not loaded; load them before saving "
                                "(utils/scene_loading.h). Nothing written.", c.name);
                    return false;
                }
                pending.insert(pending.end(), c.children.begin(), c.children.end());
            }
        }

        std::error_code errorCode;
        std::filesystem::create_directories(folderPath, errorCode);
        if (errorCode) {
            core::error("saveComposeToDisk: Could not create {}: {}", folderPath, errorCode.message());
            return false;
        }

        ComposeDoc doc;
        doc.version = COMPOSE_VERSION;
        doc.name = root == INVALID_COMPONENT_HANDLE
            ? std::filesystem::path(folderPath).filename().string()
            : scene.components[root].name;
        // The folder's own block comes off the node that stands for it, the inverse of the loader.
        doc.attachments = attachmentsForSave(scene, root, AttachmentScope::Document);

        bool allWritten = true;
        std::unordered_set<std::string> usedNames;
        // Blob -> the .data already written for it. Two components sharing a geometry pool entry are
        // two instances of one thing, and writing the geometry twice would turn an instanced scene
        // into a duplicated one the next time it loaded.
        std::unordered_map<int32_t, std::string> blobToSource;

        for (ComponentHandle handle : members) {
            if (handle >= scene.components.size()) continue;
            const ComponentRecord& comp = scene.components[handle];
            // The editor's soft delete: the record survives so handles stay stable, but it is not
            // part of the scene any more and must not be written as though it were.
            if (comp.name == "__deleted__") continue;

            ComposeComponent entry;
            entry.name = comp.name;
            entry.id = comp.localId;
            entry.position = comp.localPosition;
            entry.rotation = comp.localRotation;
            entry.scale = core::vec3(comp.localScale);

            // A grid whose origin cell has moved has to be re-anchored on the way out.
            //
            // dataFileFromComponent writes each block's *index* in cellToChunk as its grid
            // coordinate, and it has to: the coordinates in the file are offsets from the
            // component's position and the loader rejects negative ones, while a grid's absolute
            // cell coordinates go negative as soon as an edit expands it downward. So index zero is
            // what the file's (0,0,0) means -- and the position written beside it must therefore be
            // where index zero *is*, not where absolute cell zero is. Writing localPosition
            // unchanged claimed the latter, so every cell the grid had grown downward came back one
            // cell too high on the next load: a component extruded past its low edge reloaded with
            // its geometry displaced by originCellCoord * cellSize and its transform no longer over
            // the thing it moves.
            //
            // Into the parent's frame, which is what localPosition is measured in: the component's
            // own rotation and scale carry a content-space offset out to it, and nativeCellSize is
            // the cell size with the whole ancestor chain's scale already factored out (see
            // SceneGrid::nativeCellSize), so localScale is the only factor left to reapply.
            //
            // The component's transform origin therefore shifts across a save/load -- it re-anchors
            // from absolute cell zero to what used to be index zero. The geometry does not move,
            // which is the property that matters; the alternative is a file the loader refuses.
            if (comp.kind == ComponentKind::Grid && comp.gridIndex >= 0 &&
                static_cast<size_t>(comp.gridIndex) < scene.grids.size()) {
                const SceneGrid& grid = scene.grids[static_cast<size_t>(comp.gridIndex)];
                if (grid.originCellCoord != core::ivec3(0)) {
                    entry.position += glm::mat3_cast(comp.localRotation) *
                                      (core::vec3(grid.originCellCoord) * grid.nativeCellSize *
                                       comp.localScale);
                    core::trace("saveComposeToDisk: '{}' grid re-anchored by cell ({},{},{})",
                                comp.name, grid.originCellCoord.x, grid.originCellCoord.y,
                                grid.originCellCoord.z);
                }
            }
            // Per component, even where the geometry is shared: two instances of one .data each write
            // their own palette, which is what lets them be coloured apart.
            entry.palette = comp.materialPalette;
            entry.attachments = attachmentsForSave(scene, handle, AttachmentScope::Component);

            std::string base = sanitizeForFilename(comp.name.empty() ? "component" : comp.name);
            std::string unique = base;
            for (int suffix = 2; !usedNames.insert(unique).second; suffix++) {
                unique = base + "_" + std::to_string(suffix);
            }

            if (comp.kind == ComponentKind::Asset) {
                entry.type = ComponentType::Asset;
                // A *linked* asset is written as the bare reference it is, and its contents are not
                // descended into: the whole meaning of a link is that those contents belong to the
                // folder at sourcePath and are edited there. Rewriting them here would produce a
                // private copy under a name that still claims to be a reference -- the document would
                // look linked and behave copied, and nobody would find out until they edited the
                // original and nothing moved.
                if (comp.externalSource && !comp.sourcePath.empty()) {
                    // Relative whenever one can be formed, including one that climbs out to a
                    // sibling (`../assets/buttress`) -- that is the ordinary shape of a project tree
                    // and keeping it relative is what lets the whole tree be moved or checked out
                    // somewhere else. relative() returns empty when the two have no common root at
                    // all (a different drive), and only then is an absolute path the honest answer.
                    std::error_code relativeError;
                    std::filesystem::path relative = std::filesystem::relative(
                        comp.sourcePath, std::filesystem::absolute(folderPath), relativeError);
                    entry.source = (!relativeError && !relative.empty())
                        ? relative.generic_string()
                        : std::filesystem::path(comp.sourcePath).generic_string();
                    core::trace("saveComposeToDisk: '{}' is linked -> {}", comp.name, entry.source);
                } else {
                    entry.source = unique;
                    if (!saveComposeToDisk(scene, handle, (std::filesystem::path(folderPath) / unique).string())) {
                        allWritten = false;
                    }
                }
            } else {
                entry.type = ComponentType::Data;

                int32_t sharedBlob = -1;
                if (comp.kind == ComponentKind::Chunk && comp.chunkHandle < scene.chunks.size()) {
                    sharedBlob = scene.chunks[comp.chunkHandle].geometryPoolIndex;
                }
                auto shared = sharedBlob >= 0 ? blobToSource.find(sharedBlob) : blobToSource.end();
                if (shared != blobToSource.end()) {
                    entry.source = shared->second;
                    // The name was reserved and then not used for a file; give it back so the next
                    // component with this name does not get an unnecessary _2.
                    usedNames.erase(unique);
                } else {
                    DataFile data = dataFileFromComponent(scene, handle);
                    if (data.blocks.empty()) {
                        core::warn("saveComposeToDisk: '{}' has no geometry to write - skipping", comp.name);
                        usedNames.erase(unique);
                        continue;
                    }
                    entry.source = unique + ".data";
                    if (!writeDataFile((std::filesystem::path(folderPath) / entry.source).string(), data)) {
                        allWritten = false;
                    }
                    if (sharedBlob >= 0) blobToSource.emplace(sharedBlob, entry.source);
                }

                if (comp.kind == ComponentKind::Chunk && comp.chunkHandle < scene.chunks.size()) {
                    entry.mutability = scene.chunks[comp.chunkHandle].mutability;
                }
            }

            doc.components.push_back(std::move(entry));
        }

        // Every entry leaves with an id unique in this file. A record built by hand can still have
        // none (0) -- the scene is const here, so it is numbered in the file rather than in memory,
        // and gets the same number back when the file is next loaded.
        {
            std::unordered_set<uint32_t> used;
            uint32_t highest = 0;
            for (const ComposeComponent& entry : doc.components) highest = std::max(highest, entry.id);
            for (ComposeComponent& entry : doc.components) {
                if (entry.id == 0 || !used.insert(entry.id).second) {
                    entry.id = ++highest;
                    used.insert(entry.id);
                }
            }
        }

        std::string composeJsonPath = (std::filesystem::path(folderPath) / "compose.json").string();
        if (!writeComposeJson(composeJsonPath, doc)) allWritten = false;

        core::info("saveComposeToDisk: Wrote {} component(s) to {}{}",
                   doc.components.size(), folderPath, allWritten ? "" : " (with errors)");
        return allWritten;
    }

    }
