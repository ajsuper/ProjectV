#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_loading.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_set>

#include <glm/gtc/quaternion.hpp>

#include "core/log.h"
#include "utils/editing.h"
#include "utils/scene_query.h"
#include "utils/voxel_management.h"

namespace projv::utils {
    namespace {
        // The key the eager loader shares blobs by: one source block, one mutability.
        std::string poolKey(const SceneBlockSource& s) {
            return s.path + "#" + std::to_string(s.entry.gridX) + "_" + std::to_string(s.entry.gridY) + "_" +
                   std::to_string(s.entry.gridZ) + "#" + std::to_string(static_cast<int>(s.mutability)) + "#" +
                   std::to_string(int(s.foldedSlot));
        }

        // The key coarse copies share by: the source block, and its level (D7).
        std::string coarseKey(const SceneBlockSource& s, uint8_t lod) { return poolKey(s) + "#L" + std::to_string(int(lod)); }

        size_t blobBytes(const GeometryBlob& b) {
            return blobVoxelBytes(b) + b.envelope.size() * sizeof(uint32_t) + b.envelopeMotion.size();
        }

        // Where a block's chunk goes and how it is placed. The same numbers loadComposeFromDisk's
        // makeChunk computes, from the component's transform as it is now.
        struct Placement {
            core::vec3 corner{0.0f};
            core::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
            float      scale = 0.0f;        // world edge of the block
            float      nativeScale = 0.0f;  // edge before any transform
            float      uniformScale = 1.0f;
            int32_t    cell = -1;           // grid cell index, or -1 for a single-block component
            bool       valid = false;
        };

        Placement placement(const Scene& scene, const SceneBlockSource& s) {
            Placement p;
            const ComponentRecord& rec = scene.components[s.component];
            p.nativeScale = createChunkScaleFromVoxelScaleAndResolution(s.voxelScale, static_cast<int>(s.resolution));
            if (rec.kind == ComponentKind::Grid) {
                if (rec.gridIndex < 0 || size_t(rec.gridIndex) >= scene.grids.size()) return p;
                const SceneGrid& grid = scene.grids[size_t(rec.gridIndex)];
                core::ivec3 local = core::ivec3(s.entry.gridX, s.entry.gridY, s.entry.gridZ) - grid.originCellCoord;
                if (glm::any(glm::lessThan(local, core::ivec3(0))) || glm::any(glm::greaterThanEqual(local, grid.dims))) return p;
                p.cell = local.x + grid.dims.x * (local.y + grid.dims.y * local.z);
                p.rotation = grid.rotation;
                p.scale = grid.cellSize;
                p.uniformScale = grid.nativeCellSize > 0.0f ? grid.cellSize / grid.nativeCellSize : 1.0f;
                p.corner = grid.origin + glm::mat3_cast(grid.rotation) * (core::vec3(local) * grid.cellSize);
            } else if (rec.kind == ComponentKind::Chunk) {
                core::mat4 world = getComponentWorldMatrix(scene, s.component);
                core::vec3 col0(world[0]), col1(world[1]), col2(world[2]);
                float scale = core::length(col0);
                if (scale < 1e-8f) return p;
                p.uniformScale = scale;
                p.scale = p.nativeScale * scale;
                p.rotation = glm::quat_cast(core::mat3(col0 / scale, col1 / core::length(col1), col2 / core::length(col2)));
                p.corner = core::vec3(world[3]);
            } else {
                return p;
            }
            p.valid = true;
            return p;
        }
    }

    float distanceToBox(const WorldBox& box, core::vec3 point) {
        return glm::length(glm::max(glm::max(box.min - point, point - box.max), core::vec3(0.0f)));
    }

    // ---- SceneBlocks ----------------------------------------------------------------------------

    SceneBlocks::~SceneBlocks() {
        if (spillFolderMade_) {
            std::error_code e;
            std::filesystem::remove_all(spillFolder_, e);
        }
    }

    void SceneBlocks::reset() {
        sources_.clear();
        blocks_.clear();
        shared_.clear();
        for (auto& [id, kept] : kept_) {
            if (!kept.file.empty()) { std::error_code e; std::filesystem::remove(kept.file, e); }
        }
        kept_.clear();
        keptOrder_.clear();
        byChunk_.clear();
        adoptGrid_ = adoptCell_ = 0;
        std::fill(std::begin(levelBytes_), std::end(levelBytes_), 0);
        std::fill(std::begin(levelBlocks_), std::end(levelBlocks_), 0);
    }

    bool SceneBlocks::open(Scene& scene, const std::string& folder) {
        reset();
        scene = openComposeFromDisk(folder, sources_);
        if (scene.components.empty()) return false;
        blocks_.resize(sources_.size());
        for (size_t i = 0; i < sources_.size(); i++) blocks_[i].component = refOf(scene, sources_[i].component);
        return true;
    }

    ComponentHandle SceneBlocks::openGenerated(Scene& scene, const GeneratedGrid& g) {
        reset();
        scene = Scene{};
        if (!g.generate || glm::any(glm::lessThan(g.dims, core::ivec3(1)))) return INVALID_COMPONENT_HANDLE;
        const ComponentHandle comp = addComponent(scene, ComponentKind::Chunk, g.name, INVALID_COMPONENT_HANDLE, g.resolution, g.voxelScale);
        if (comp == INVALID_COMPONENT_HANDLE) return comp;
        setComponentTransform(scene, comp, g.origin, core::quat(1.0f, 0.0f, 0.0f, 0.0f), 1.0f);
        convertChunkToGrid(scene, comp);
        ComponentRecord& rec = scene.components[comp];
        SceneGrid& grid = scene.grids[size_t(rec.gridIndex)];
        // The chunk the component was made with goes: the cells are the blocks.
        const ChunkHandle first = ChunkHandle(grid.cellToChunk[0]);
        freeCoarseRow(scene, first);
        scene.chunks[first].gridIndex = -1;
        scene.chunks[first].cellIndex = -1;
        rec.chunkHandle = INVALID_CHUNK_HANDLE;
        // A block's size is the generator's resolution: addComponent caps a chunk it makes at 256 (an
        // editing limit), and the blocks are made here, not through it.
        grid.cellSize = grid.nativeCellSize = createChunkScaleFromVoxelScaleAndResolution(g.voxelScale, int(g.resolution));
        grid.dims = g.dims;
        grid.cellToChunk.assign(size_t(g.dims.x) * size_t(g.dims.y) * size_t(g.dims.z), -1);

        auto generator = std::make_shared<const BlockGenerator>(g.generate);
        auto addCell = [&](core::ivec3 c) {
            if (glm::any(glm::lessThan(c, core::ivec3(0))) || glm::any(glm::greaterThanEqual(c, g.dims))) return;
            int32_t& cell = grid.cellToChunk[size_t(c.x) + size_t(g.dims.x) * (size_t(c.y) + size_t(g.dims.y) * size_t(c.z))];
            if (cell == CELL_NOT_LOADED) return;   // listed twice
            cell = CELL_NOT_LOADED;
            SceneBlockSource src;
            src.component = comp;
            src.path = "generated:" + g.name;
            src.entry.gridX = c.x;
            src.entry.gridY = c.y;
            src.entry.gridZ = c.z;
            src.entry.resolution = g.resolution;
            src.resolution = g.resolution;
            src.voxelScale = g.voxelScale;
            src.mutability = g.mutability;
            src.generator = generator;
            sources_.push_back(std::move(src));
        };
        if (g.cells.empty()) {
            for (int z = 0; z < g.dims.z; z++)
                for (int y = 0; y < g.dims.y; y++)
                    for (int x = 0; x < g.dims.x; x++) addCell({x, y, z});
        } else {
            for (core::ivec3 c : g.cells) addCell(c);
        }
        blocks_.resize(sources_.size());
        for (size_t i = 0; i < sources_.size(); i++) blocks_[i].component = refOf(scene, comp);
        return comp;
    }

    void SceneBlocks::noteBytes(const Scene& scene, BlockId id, uint8_t lod, ChunkHandle chunk) {
        if (id >= blocks_.size() || lod >= 8 || chunk >= scene.chunks.size()) return;
        const int32_t pool = scene.chunks[chunk].geometryPoolIndex;
        if (pool < 0 || size_t(pool) >= scene.geometryPool.size()) return;
        const size_t bytes = blobBytes(scene.geometryPool[size_t(pool)]);
        uint32_t& seen = blocks_[id].seenBytes[lod];
        if (seen == 0) levelBlocks_[lod]++;
        else levelBytes_[lod] -= seen;
        seen = uint32_t(std::min<size_t>(bytes, 0xFFFFFFFFu - 1)) + 1;   // + 1: 0 means never made
        levelBytes_[lod] += seen;
    }

    bool SceneBlocks::alive(const Scene& scene, BlockId id) const {
        return id < blocks_.size() && resolve(scene, blocks_[id].component) != INVALID_COMPONENT_HANDLE;
    }

    bool SceneBlocks::edited(const Scene& scene, BlockId id) const {
        if (id >= blocks_.size()) return false;
        if (!loaded(id)) return kept_.count(id) != 0;
        const Block& b = blocks_[id];
        if (b.edited) return true;
        int32_t pool = scene.chunks[b.chunk].geometryPoolIndex;
        return pool < 0 || size_t(pool) >= scene.geometryPool.size() || scene.geometryPool[size_t(pool)].contentStamp != b.readStamp;
    }

    WorldBox SceneBlocks::bounds(const Scene& scene, BlockId id) const {
        if (!alive(scene, id)) return {};
        Placement p = placement(scene, sources_[id]);
        if (!p.valid) return {};
        core::mat3 axes = glm::mat3_cast(p.rotation) * p.scale;
        WorldBox box{core::vec3(std::numeric_limits<float>::max()), core::vec3(std::numeric_limits<float>::lowest())};
        for (int corner = 0; corner < 8; corner++) {
            core::vec3 at = p.corner + axes * core::vec3(float(corner & 1), float((corner >> 1) & 1), float((corner >> 2) & 1));
            box.min = glm::min(box.min, at);
            box.max = glm::max(box.max, at);
        }
        return box;
    }

    bool SceneBlocks::needsRead(const Scene& scene, BlockId id) const {
        if (id >= blocks_.size() || loaded(id) || !alive(scene, id) || kept_.count(id)) return false;
        const SceneBlockSource& s = sources_[id];
        if (s.path.empty()) return false;
        auto it = shared_.find(poolKey(s));
        return !(it != shared_.end() && it->second.pool >= 0 && size_t(it->second.pool) < scene.geometryPool.size() &&
                 scene.geometryPool[size_t(it->second.pool)].refCount > 0 &&
                 scene.geometryPool[size_t(it->second.pool)].contentStamp == it->second.stamp);
    }

    bool SceneBlocks::load(Scene& scene, BlockId id) {
        if (!needsRead(scene, id)) return install(scene, id, nullptr);
        DataBlock data = readCoarseBlock(sources_[id], 0);
        return install(scene, id, &data);
    }

    bool SceneBlocks::install(Scene& scene, BlockId id, DataBlock* data) {
        if (id >= blocks_.size()) return false;
        if (loaded(id)) return true;
        if (!alive(scene, id)) return false;
        const SceneBlockSource& s = sources_[id];
        Block& block = blocks_[id];

        Placement p = placement(scene, s);
        ComponentRecord& rec = scene.components[s.component];
        bool free = rec.kind == ComponentKind::Grid
            ? p.valid && scene.grids[size_t(rec.gridIndex)].cellToChunk[size_t(p.cell)] == CELL_NOT_LOADED
            : p.valid && rec.chunkHandle >= scene.chunks.size();
        if (!free) {
            // Something else took the place -- an edit made the cell, or the component changed
            // kind. Loading over it would lose that.
            core::warn("SceneBlocks: block ({}, {}, {}) of '{}' was not loaded because its place is taken",
                       s.entry.gridX, s.entry.gridY, s.entry.gridZ, rec.name);
            return false;
        }

        // The voxels: kept from an earlier unload, shared with another instance, or read.
        int32_t pool = -1;
        GeometryBlob kept;
        if (takeKept(id, kept)) {
            kept.refCount = 1;
            kept.dirty = true;
            pool = poolInsertBlob(scene, std::move(kept));
            block.edited = true;
        } else if (!needsRead(scene, id)) {
            if (s.path.empty()) {
                core::error("SceneBlocks: block {} was made at runtime and nothing was kept of it", id);
                return false;
            }
            pool = shared_[poolKey(s)].pool;
            scene.geometryPool[size_t(pool)].refCount++;
            block.edited = false;
        } else {
            if (!data || (data->geometry.empty() && data->tiles.texels.empty() && !s.generator)) {
                core::error("SceneBlocks: block ({}, {}, {}) of {} could not be read", s.entry.gridX,
                            s.entry.gridY, s.entry.gridZ, s.path);
                return false;
            }
            GeometryBlob blob;
            if (!data->tiles.texels.empty() || s.generator) setBlobTiles(blob, std::move(data->tiles));
            else setBlobTree(blob, std::move(data->geometry), std::move(data->materialIDs));
            if (s.foldedSlot != INVALID_MATERIAL)   // a 256th palette entry's voxels, moved (ComposeComponent::foldedSlot)
                remapSlotBytes(editBlobMaterials(blob), INVALID_MATERIAL, s.foldedSlot);
            blob.envelope = std::move(data->envelope);
            blob.envelopeMotion = std::move(data->envelopeMotion);
            blob.sourceDataPath = s.path;
            blob.sourceBlockCoord = core::ivec3(s.entry.gridX, s.entry.gridY, s.entry.gridZ);
            blob.refCount = 1;
            blob.dirty = true;
            pool = poolInsertBlob(scene, std::move(blob));
            shared_[poolKey(s)] = {pool, scene.geometryPool[size_t(pool)].contentStamp};
            block.edited = false;
        }
        block.readStamp = scene.geometryPool[size_t(pool)].contentStamp;

        Chunk chunk;
        chunk.header.resolution = s.resolution;
        chunk.header.voxelScale = s.voxelScale * p.uniformScale;
        chunk.header.scale = p.scale;
        chunk.header.position = p.corner;
        chunk.header.rotation = p.rotation;
        chunk.nativeScale = p.nativeScale;
        chunk.mutability = s.mutability;
        chunk.geometryPoolIndex = pool;
        chunk.componentHandle = s.component;
        if (rec.kind == ComponentKind::Grid) {
            chunk.gridIndex = rec.gridIndex;
            chunk.cellIndex = p.cell;
            block.chunk = allocateChunkSlot(scene, std::move(chunk));
            scene.grids[size_t(rec.gridIndex)].cellToChunk[size_t(p.cell)] = int32_t(block.chunk);
        } else {
            block.chunk = allocateChunkSlot(scene, std::move(chunk));
            rec.chunkHandle = block.chunk;
            if (rec.rendered) scene.looseChunks.push_back(block.chunk);   // streamed in, still hidden
            scene.looseChunkCount = uint32_t(scene.looseChunks.size());
        }
        byChunk_[block.chunk] = id;
        noteBytes(scene, id, 0, block.chunk);
        blockResidencyCounter++;
        return true;
    }

    void SceneBlocks::unload(Scene& scene, BlockId id) {
        if (id >= blocks_.size() || !loaded(id)) return;
        Block& block = blocks_[id];
        const ChunkHandle handle = block.chunk;
        block.chunk = INVALID_CHUNK_HANDLE;
        byChunk_.erase(handle);
        // Deleting the component freed the chunk already, and its row may hold another by now.
        if (!alive(scene, id)) {
            block.edited = false;
            return;
        }
        Chunk& chunk = scene.chunks[handle];
        const int32_t pool = chunk.geometryPoolIndex;
        if (pool >= 0 && size_t(pool) < scene.geometryPool.size()) {
            GeometryBlob& blob = scene.geometryPool[size_t(pool)];
            if (block.edited || blob.contentStamp != block.readStamp) {
                GeometryBlob copy = blob;   // a deep copy: the blob may be shared still
                copy.refCount = 0;
                copy.brickMap.reset();      // rebuilt from the tree on the next edit
                keep(id, std::move(copy));
            }
            releaseBlob(scene, pool);
            // The CPU copy goes now; the GPU frees its range when it sees refCount 0.
            if (blob.refCount == 0) {
                setBlobTree(blob, {}, {});
                blob.envelope = {};
                blob.envelopeMotion = {};
                blob.brickMap.reset();
                markBlobContentChanged(blob);
            }
        }
        block.edited = false;

        ComponentRecord& rec = scene.components[sources_[id].component];
        if (chunk.gridIndex >= 0 && size_t(chunk.gridIndex) < scene.grids.size() && chunk.cellIndex >= 0) {
            scene.grids[size_t(chunk.gridIndex)].cellToChunk[size_t(chunk.cellIndex)] = CELL_NOT_LOADED;
        } else {
            std::vector<ChunkHandle>& loose = scene.looseChunks;
            loose.erase(std::remove(loose.begin(), loose.end(), handle), loose.end());
            scene.looseChunkCount = uint32_t(loose.size());
            rec.chunkHandle = INVALID_CHUNK_HANDLE;
        }
        // The row is freed as deleteComponent frees one: dead, empty, and its GPU row degenerate.
        chunk.alive = false;
        chunk.geometryPoolIndex = -1;
        chunk.geometryData.clear();
        chunk.gridIndex = -1;
        chunk.cellIndex = -1;
        chunk.componentHandle = INVALID_COMPONENT_HANDLE;
        chunk.headerDirty = true;
        if (scene.slots.enabled) scene.slots.chunks.push_back(handle);
        blockResidencyCounter++;
    }

    // ---- Coarse blocks ----

    uint8_t SceneBlocks::loadedLod(BlockId id) const {
        if (id >= blocks_.size()) return NOT_LOADED;
        if (blocks_[id].chunk != INVALID_CHUNK_HANDLE) return 0;
        return blocks_[id].coarse != INVALID_CHUNK_HANDLE ? blocks_[id].coarseLod : NOT_LOADED;
    }

    uint8_t SceneBlocks::clampLod(BlockId id, uint8_t lod) const {
        if (id >= sources_.size()) return 0;
        return uint8_t(clampRenderLOD(std::max(sources_[id].resolution, 1u), lod));
    }

    int32_t SceneBlocks::residentPool(const Scene& scene, BlockId id, uint8_t lod) const {
        if (id >= blocks_.size()) return -1;
        lod = clampLod(id, lod);
        const Block& b = blocks_[id];
        const ChunkHandle resident = lod == 0 ? b.chunk : (b.coarse != INVALID_CHUNK_HANDLE && b.coarseLod == lod ? b.coarse : INVALID_CHUNK_HANDLE);
        if (resident == INVALID_CHUNK_HANDLE || resident >= scene.chunks.size()) return -1;
        const int32_t pool = scene.chunks[resident].geometryPoolIndex;
        return pool >= 0 && size_t(pool) < scene.geometryPool.size() ? pool : -1;
    }

    size_t SceneBlocks::voxelBytesAt(const Scene& scene, BlockId id, uint8_t lod) const {
        if (id >= blocks_.size()) return 0;
        lod = clampLod(id, lod);
        const Block& b = blocks_[id];
        if (const int32_t pool = residentPool(scene, id, lod); pool >= 0) return blobBytes(scene.geometryPool[size_t(pool)]);
        const BlockEntry& e = sources_[id].entry;
        const size_t full = size_t(e.geometryLength) * 4 + e.materialLength + size_t(e.envelopeLength) * 4 + e.envelopeMotionLength;
        if (full > 0) {
            if (lod == 0) return full;
            if (lod <= e.levelCount) return size_t(e.levels[lod - 1].tableLength) * 4 + e.levels[lod - 1].materialLength;
            return std::max<size_t>(full >> (4 * lod), 64);   // before v5: a surface's share, 1/16 a level
        }
        // Generated, or made at runtime: what it was, or what blocks at this level are.
        if (lod >= 8) return 0;
        if (b.seenBytes[lod]) return b.seenBytes[lod] - 1;
        return levelBlocks_[lod] ? size_t(levelBytes_[lod] / levelBlocks_[lod]) : 0;
    }

    bool SceneBlocks::needsCoarseRead(const Scene& scene, BlockId id, uint8_t lod) const {
        if (id >= blocks_.size() || !alive(scene, id)) return false;
        lod = clampLod(id, lod);
        if (lod == 0) return needsRead(scene, id);
        const SceneBlockSource& s = sources_[id];
        if (kept_.count(id) || (loaded(id) && (!s.generator || edited(scene, id)))) return false;
        if (s.path.empty()) return false;
        auto it = shared_.find(coarseKey(s, lod));
        return !(it != shared_.end() && it->second.pool >= 0 && size_t(it->second.pool) < scene.geometryPool.size() &&
                 scene.geometryPool[size_t(it->second.pool)].refCount > 0 &&
                 scene.geometryPool[size_t(it->second.pool)].contentStamp == it->second.stamp);
    }

    DataBlock SceneBlocks::readCoarseBlock(const SceneBlockSource& source, uint8_t lod) {
        if (source.generator) {
            DataBlock data = (*source.generator)(source, uint8_t(clampRenderLOD(std::max(source.resolution, 1u), lod)));
            data.gridX = source.entry.gridX;
            data.gridY = source.entry.gridY;
            data.gridZ = source.entry.gridZ;
            return data;
        }
        if (lod == 0) return readDataBlock(source.path, source.entry);
        BlockEntry entry = source.entry;
        if (entry.resolution == 0) entry.resolution = source.resolution;
        return readDataBlockLevel(source.path, entry, lod);
    }

    bool SceneBlocks::keptTiles(BlockId id, TileTable& out) const {
        auto it = kept_.find(id);
        if (it == kept_.end()) return false;
        if (it->second.file.empty()) {
            out = blobTiles(it->second.blob);
            return true;
        }
        DataFile file = readDataFile(it->second.file);
        if (file.blocks.empty()) return false;
        DataBlock& b = file.blocks[0];
        out = !b.tiles.texels.empty() ? std::move(b.tiles) : buildTileTable(b.geometry, b.materialIDs, file.resolution);
        if (out.resolution == 0) out.resolution = file.resolution;
        return true;
    }

    bool SceneBlocks::loadAt(Scene& scene, BlockId id, uint8_t lod, bool staged) {
        lod = clampLod(id, lod);
        if (lod == 0) {
            if (!load(scene, id)) return false;
            unloadCoarse(scene, id);
            return true;
        }
        if (!needsCoarseRead(scene, id, lod)) return installCoarse(scene, id, lod, nullptr, staged);
        DataBlock data = readCoarseBlock(sources_[id], lod);
        return installCoarse(scene, id, lod, &data, staged);
    }

    bool SceneBlocks::installCoarse(Scene& scene, BlockId id, uint8_t lod, DataBlock* data, bool staged) {
        if (id >= blocks_.size() || !alive(scene, id)) return false;
        lod = clampLod(id, lod);
        if (lod == 0) return false;
        Block& block = blocks_[id];
        if (block.coarse != INVALID_CHUNK_HANDLE && block.coarseLod == lod) {
            dropStaged(scene, id);   // drawn at that level already
            return true;
        }
        if (staged && block.staged != INVALID_CHUNK_HANDLE && block.stagedLod == lod) return true;
        const SceneBlockSource& s = sources_[id];
        Placement p = placement(scene, s);
        if (!p.valid) return false;

        // The voxels, coarse: an edit wins (the kept copy, or the block as loaded now -- D6), then a copy
        // another instance already made at this level (D7), then what was read.
        auto fromTiles = [&](const TileTable& full) {
            GeometryBlob blob;
            setBlobTiles(blob, downsampleTileTable(full, lod));
            return blob;
        };
        int32_t pool = -1;
        bool share = false;
        GeometryBlob blob;
        TileTable kept;
        if (keptTiles(id, kept)) {
            blob = fromTiles(kept);
        } else if (loaded(id) && (!s.generator || edited(scene, id))) {
            const int32_t fine = scene.chunks[block.chunk].geometryPoolIndex;
            if (fine < 0 || size_t(fine) >= scene.geometryPool.size()) return false;
            blob = fromTiles(blobTiles(scene.geometryPool[size_t(fine)]));
        } else if (!needsCoarseRead(scene, id, lod)) {
            if (s.path.empty()) return false;
            pool = shared_[coarseKey(s, lod)].pool;
            scene.geometryPool[size_t(pool)].refCount++;
        } else {
            if (!data || (data->tiles.texels.empty() && !s.generator)) {
                core::error("SceneBlocks: block ({}, {}, {}) of {} could not be read at level {}", s.entry.gridX,
                            s.entry.gridY, s.entry.gridZ, s.path, int(lod));
                return false;
            }
            setBlobTiles(blob, std::move(data->tiles));
            share = true;   // the file's content: other instances at this level can use it
        }
        if (pool < 0) {
            if (s.foldedSlot != INVALID_MATERIAL)   // a 256th palette entry's voxels, moved (ComposeComponent::foldedSlot)
                remapSlotBytes(editBlobMaterials(blob), INVALID_MATERIAL, s.foldedSlot);
            blob.sourceDataPath = s.path;
            blob.sourceBlockCoord = core::ivec3(s.entry.gridX, s.entry.gridY, s.entry.gridZ);
            blob.refCount = 1;
            blob.dirty = true;
            pool = poolInsertBlob(scene, std::move(blob));
            if (share) shared_[coarseKey(s, lod)] = {pool, scene.geometryPool[size_t(pool)].contentStamp};
        }

        const uint32_t resolution = resolutionAtLOD(s.resolution, lod);
        Chunk chunk;
        chunk.header.resolution = resolution;
        chunk.header.voxelScale = s.voxelScale * p.uniformScale * float(s.resolution / std::max(resolution, 1u));
        chunk.header.scale = p.scale;
        chunk.header.position = p.corner;
        chunk.header.rotation = p.rotation;
        chunk.nativeScale = p.nativeScale;
        chunk.mutability = s.mutability;
        chunk.geometryPoolIndex = pool;
        chunk.componentHandle = s.component;   // its palette; gridIndex stays -1, so it is no cell
        chunk.loadLod = lod;
        const ChunkHandle handle = allocateChunkSlot(scene, std::move(chunk));
        noteBytes(scene, id, lod, handle);
        if (staged) {   // not listed: nothing draws it until promoteStaged
            if (blocks_[id].staged != INVALID_CHUNK_HANDLE) freeCoarseRow(scene, blocks_[id].staged);
            blocks_[id].staged = handle;
            blocks_[id].stagedLod = lod;
            return true;
        }
        dropStaged(scene, id);
        listCoarse(scene, id, handle, lod);
        return true;
    }

    void SceneBlocks::listCoarse(Scene& scene, BlockId id, ChunkHandle handle, uint8_t lod) {
        Block& block = blocks_[id];
        const SceneBlockSource& s = sources_[id];
        ComponentRecord& rec = scene.components[s.component];
        // Listed where only the renderer looks, replacing a copy at another level.
        const ChunkHandle old = block.coarse;
        if (rec.kind == ComponentKind::Grid) {
            SceneGrid& grid = scene.grids[size_t(rec.gridIndex)];
            const Placement p = placement(scene, s);
            if (grid.coarseCells.size() != grid.cellToChunk.size()) grid.coarseCells.assign(grid.cellToChunk.size(), -1);
            grid.coarseCells[size_t(p.cell)] = int32_t(handle);
        } else {
            if (old != INVALID_CHUNK_HANDLE) std::replace(scene.coarseChunks.begin(), scene.coarseChunks.end(), old, handle);
            else scene.coarseChunks.push_back(handle);
        }
        block.coarse = handle;
        block.coarseLod = lod;
        if (old != INVALID_CHUNK_HANDLE) freeCoarseRow(scene, old);
    }

    bool SceneBlocks::promoteStaged(Scene& scene, BlockId id) {
        if (id >= blocks_.size() || blocks_[id].staged == INVALID_CHUNK_HANDLE) return false;
        const ChunkHandle handle = blocks_[id].staged;
        const uint8_t lod = blocks_[id].stagedLod;
        blocks_[id].staged = INVALID_CHUNK_HANDLE;
        blocks_[id].stagedLod = 0;
        if (!alive(scene, id) || !placement(scene, sources_[id]).valid) {
            freeCoarseRow(scene, handle);
            return false;
        }
        listCoarse(scene, id, handle, lod);
        return true;
    }

    void SceneBlocks::dropStaged(Scene& scene, BlockId id) {
        if (id >= blocks_.size() || blocks_[id].staged == INVALID_CHUNK_HANDLE) return;
        const ChunkHandle handle = blocks_[id].staged;
        blocks_[id].staged = INVALID_CHUNK_HANDLE;
        blocks_[id].stagedLod = 0;
        freeCoarseRow(scene, handle);
    }

    void SceneBlocks::freeCoarseRow(Scene& scene, ChunkHandle handle) {
        if (handle >= scene.chunks.size()) return;
        Chunk& chunk = scene.chunks[handle];
        const int32_t pool = chunk.geometryPoolIndex;
        if (pool >= 0 && size_t(pool) < scene.geometryPool.size()) {
            GeometryBlob& blob = scene.geometryPool[size_t(pool)];
            releaseBlob(scene, pool);
            if (blob.refCount == 0) {
                setBlobTree(blob, {}, {});
                blob.envelope = {};
                blob.envelopeMotion = {};
                blob.brickMap.reset();
                markBlobContentChanged(blob);
            }
        }
        scene.coarseChunks.erase(std::remove(scene.coarseChunks.begin(), scene.coarseChunks.end(), handle),
                                 scene.coarseChunks.end());
        chunk.alive = false;
        chunk.geometryPoolIndex = -1;
        chunk.geometryData.clear();
        chunk.componentHandle = INVALID_COMPONENT_HANDLE;
        chunk.loadLod = 0;
        chunk.headerDirty = true;
        if (scene.slots.enabled) scene.slots.chunks.push_back(handle);
    }

    void SceneBlocks::unloadCoarse(Scene& scene, BlockId id) {
        dropStaged(scene, id);
        if (id >= blocks_.size() || blocks_[id].coarse == INVALID_CHUNK_HANDLE) return;
        Block& block = blocks_[id];
        const ChunkHandle handle = block.coarse;
        block.coarse = INVALID_CHUNK_HANDLE;
        block.coarseLod = 0;
        if (alive(scene, id)) {
            const ComponentRecord& rec = scene.components[sources_[id].component];
            if (rec.kind == ComponentKind::Grid && rec.gridIndex >= 0 && size_t(rec.gridIndex) < scene.grids.size()) {
                std::vector<int32_t>& cells = scene.grids[size_t(rec.gridIndex)].coarseCells;
                const Placement p = placement(scene, sources_[id]);
                if (p.valid && size_t(p.cell) < cells.size() && cells[size_t(p.cell)] == int32_t(handle)) cells[size_t(p.cell)] = -1;
                else std::replace(cells.begin(), cells.end(), int32_t(handle), -1);   // the grid changed shape
            }
        }
        freeCoarseRow(scene, handle);
    }

    void SceneBlocks::dropDeadCoarse(Scene& scene) {
        for (BlockId id = 0; id < blocks_.size(); id++)
            if ((blocks_[id].coarse != INVALID_CHUNK_HANDLE || blocks_[id].staged != INVALID_CHUNK_HANDLE) && !alive(scene, id))
                unloadCoarse(scene, id);
    }

    void SceneBlocks::replaceContent(Scene& scene, BlockId id, TileTable tiles) {
        if (id >= blocks_.size()) return;
        if (loaded(id)) {
            replaceChunkTiles(scene, blocks_[id].chunk, std::move(tiles));
            blocks_[id].edited = true;
            return;
        }
        GeometryBlob blob;
        setBlobTiles(blob, std::move(tiles));
        blob.sourceDataPath = sources_[id].path;
        blob.sourceBlockCoord = core::ivec3(sources_[id].entry.gridX, sources_[id].entry.gridY, sources_[id].entry.gridZ);
        keptOrder_.remove(id);
        kept_.erase(id);
        keep(id, std::move(blob));
    }

    void SceneBlocks::loadAll(Scene& scene) {
        for (BlockId id = 0; id < blocks_.size(); id++) load(scene, id);
    }

    std::vector<BlockId> SceneBlocks::adopt(const Scene& scene, size_t maxCells) {
        std::vector<BlockId> added;
        if (scene.grids.empty() || maxCells == 0) return added;
        // The components this opened, by handle: only their grids are ours to look in.
        std::unordered_set<ComponentHandle> ours;
        for (BlockId id = 0; id < blocks_.size(); id++) {
            ComponentHandle h = resolve(scene, blocks_[id].component);
            if (h != INVALID_COMPONENT_HANDLE) ours.insert(h);
        }
        size_t scanned = 0;
        for (size_t grids = 0; grids <= scene.grids.size() && scanned < maxCells; grids++) {
            if (adoptGrid_ >= scene.grids.size()) adoptGrid_ = 0, adoptCell_ = 0;
            const SceneGrid& grid = scene.grids[adoptGrid_];
            if (!ours.count(grid.componentHandle)) {
                adoptGrid_++, adoptCell_ = 0;
                continue;
            }
            for (; adoptCell_ < grid.cellToChunk.size() && scanned < maxCells; adoptCell_++, scanned++) {
                int32_t c = grid.cellToChunk[adoptCell_];
                if (c < 0 || byChunk_.count(ChunkHandle(c))) continue;
                const Chunk& chunk = scene.chunks[size_t(c)];
                int ix = int(adoptCell_ % size_t(grid.dims.x));
                int iy = int((adoptCell_ / size_t(grid.dims.x)) % size_t(grid.dims.y));
                int iz = int(adoptCell_ / (size_t(grid.dims.x) * size_t(grid.dims.y)));
                core::ivec3 coord = core::ivec3(ix, iy, iz) + grid.originCellCoord;
                float uniform = grid.nativeCellSize > 0.0f ? grid.cellSize / grid.nativeCellSize : 1.0f;
                SceneBlockSource s;
                s.component = grid.componentHandle;
                s.entry.gridX = coord.x;
                s.entry.gridY = coord.y;
                s.entry.gridZ = coord.z;
                s.resolution = chunk.header.resolution;
                s.voxelScale = chunk.header.voxelScale / uniform;
                s.mutability = chunk.mutability;
                BlockId id = BlockId(sources_.size());
                sources_.push_back(std::move(s));
                Block block;
                block.component = refOf(scene, grid.componentHandle);
                block.chunk = ChunkHandle(c);
                block.edited = true;   // nothing on disk holds it
                blocks_.push_back(block);
                byChunk_[ChunkHandle(c)] = id;
                added.push_back(id);
            }
            if (adoptCell_ >= grid.cellToChunk.size()) adoptGrid_++, adoptCell_ = 0;
        }
        return added;
    }

    // ---- Kept blocks ----

    void SceneBlocks::setKeptLimit(size_t memoryBytes, const std::string& folder) {
        keptLimit_ = memoryBytes;
        if (!folder.empty()) spillFolder_ = folder;
        spill();
    }

    size_t SceneBlocks::keptBytes() const {
        size_t bytes = 0;
        for (const auto& [id, kept] : kept_) bytes += kept.file.empty() ? kept.bytes : 0;
        return bytes;
    }

    size_t SceneBlocks::spilledBlocks() const {
        size_t n = 0;
        for (const auto& [id, kept] : kept_) n += !kept.file.empty();
        return n;
    }

    void SceneBlocks::keep(BlockId id, GeometryBlob&& blob) {
        Kept& kept = kept_[id];
        kept.bytes = blobBytes(blob);
        kept.blob = std::move(blob);
        kept.file.clear();
        keptOrder_.remove(id);
        keptOrder_.push_back(id);
        spill();
    }

    void SceneBlocks::spill() {
        size_t inMemory = keptBytes();
        while (inMemory > keptLimit_ && !keptOrder_.empty()) {
            BlockId id = keptOrder_.front();
            keptOrder_.pop_front();
            Kept& kept = kept_[id];
            if (spillFolder_.empty()) {
                spillFolder_ = (std::filesystem::temp_directory_path() /
                                ("projv_kept_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))).string();
            }
            if (!spillFolderMade_) {
                std::error_code e;
                std::filesystem::create_directories(spillFolder_, e);
                spillFolderMade_ = !e;
            }
            // One block in the engine's own container: the format already holds everything a blob is.
            DataFile file;
            file.writeLevels = false;   // read back whole, never coarse
            file.resolution = sources_[id].resolution;
            file.voxelScale = sources_[id].voxelScale;
            DataBlock block;
            block.tiles = blobTiles(kept.blob);
            block.envelope = std::move(kept.blob.envelope);
            block.envelopeMotion = std::move(kept.blob.envelopeMotion);
            file.blocks.push_back(std::move(block));
            std::string path = (std::filesystem::path(spillFolder_) / ("block_" + std::to_string(id) + ".data")).string();
            if (!writeDataFile(path, file)) {
                // Kept in memory rather than lost: over the limit is better than gone.
                core::error("SceneBlocks: an edited block could not be written to {}; it stays in memory", path);
                DataBlock& back = file.blocks[0];
                kept.blob.envelope = std::move(back.envelope);   // its voxels never left
                kept.blob.envelopeMotion = std::move(back.envelopeMotion);
                return;
            }
            kept.file = path;
            setBlobTree(kept.blob, {}, {});   // on disk now; read back by takeKept
            inMemory -= kept.bytes;
        }
    }

    bool SceneBlocks::takeKept(BlockId id, GeometryBlob& out) {
        auto it = kept_.find(id);
        if (it == kept_.end()) return false;
        Kept& kept = it->second;
        if (!kept.file.empty()) {
            DataFile file = readDataFile(kept.file);
            if (file.blocks.empty()) {
                core::error("SceneBlocks: the kept copy of block {} could not be read back from {}", id, kept.file);
                return false;
            }
            DataBlock& b = file.blocks[0];
            if (!b.tiles.texels.empty()) setBlobTiles(kept.blob, std::move(b.tiles));
            else setBlobTree(kept.blob, std::move(b.geometry), std::move(b.materialIDs));
            kept.blob.envelope = std::move(b.envelope);
            kept.blob.envelopeMotion = std::move(b.envelopeMotion);
            std::error_code e;
            std::filesystem::remove(kept.file, e);
        }
        out = std::move(kept.blob);
        markBlobContentChanged(out);
        keptOrder_.remove(id);
        kept_.erase(it);
        return true;
    }

    // ---- Policies -------------------------------------------------------------------------------

    LoadPolicy loadEverything() {
        return {[](const LoadCandidate&, std::span<const Viewer>) { return Presence::Active; }, {}};
    }

    LoadPolicy loadNear(float active, float kept, float margin) {
        kept = std::max(kept, active);
        LoadRule rule = [active, kept, margin](const LoadCandidate& c, std::span<const Viewer> viewers) {
            float d = std::numeric_limits<float>::max();
            for (const Viewer& v : viewers) d = std::min(d, distanceToBox(c.bounds, v.position));
            float grace = 1.0f + margin;
            if (d <= active * (c.current == Presence::Active ? grace : 1.0f)) return Presence::Active;
            if (d <= kept * (c.current != Presence::Absent ? grace : 1.0f)) return Presence::Kept;
            return Presence::Absent;
        };
        return {std::move(rule), LoadHint{kept * (1.0f + margin)}};
    }

    LoadPolicy loadInside(WorldBox box, Presence inside) {
        return {[box, inside](const LoadCandidate& c, std::span<const Viewer>) {
                    bool touches = glm::all(glm::lessThanEqual(c.bounds.min, box.max)) &&
                                   glm::all(glm::lessThanEqual(box.min, c.bounds.max));
                    return touches ? inside : Presence::Absent;
                }, {}};
    }

    LoadPolicy loadByDistance(std::span<const DetailBand> bands, float margin) {
        std::vector<DetailBand> sorted(bands.begin(), bands.end());
        std::stable_sort(sorted.begin(), sorted.end(), [](const DetailBand& a, const DetailBand& b) { return a.radius < b.radius; });
        for (DetailBand& b : sorted)
            if (b.presence == Presence::Active) b.lod = 0;   // physics needs full detail
        const float reach = sorted.empty() ? 0.0f : sorted.back().radius * (1.0f + margin);
        LoadRule rule = [sorted, margin](const LoadCandidate& c, std::span<const Viewer> viewers) -> LoadDecision {
            float d = std::numeric_limits<float>::max();
            for (const Viewer& v : viewers) d = std::min(d, distanceToBox(c.bounds, v.position));
            // The band the block is in now (the first that matches what it was given); every band from
            // there out keeps it until it is `margin` past the edge.
            size_t now = sorted.size();
            for (size_t i = 0; i < sorted.size() && c.current != Presence::Absent; i++)
                if (sorted[i].presence == c.current && sorted[i].lod == c.currentLod) { now = i; break; }
            const float grace = 1.0f + margin;
            for (size_t i = 0; i < sorted.size(); i++)
                if (d <= sorted[i].radius * (i >= now ? grace : 1.0f)) return {sorted[i].presence, sorted[i].lod};
            return Presence::Absent;
        };
        return {std::move(rule), LoadHint{reach}};
    }

    // ---- SceneLoader ----------------------------------------------------------------------------

    // Reads .data blocks off the main thread. It touches only files, never the Scene.
    struct SceneLoader::Worker {
        struct Job {
            BlockId          id;
            uint32_t         serial;
            SceneBlockSource source;
            uint8_t          lod = 0;   // > 0: read and made coarse (SceneBlocks::readCoarseBlock)
        };
        struct Result {
            BlockId   id;
            uint32_t  serial;
            DataBlock data;
            uint8_t   lod = 0;
        };
        std::mutex              mutex;
        std::condition_variable wake, done;
        std::deque<Job>         jobs;
        std::vector<Result>     results;
        size_t                  inFlight = 0;   // queued or being read
        size_t                  detailInFlight = 0;   // full-detail reads being made (not queued)
        bool                    stop = false;
        std::vector<std::thread> threads;

        explicit Worker(uint32_t count) {
            for (uint32_t i = 0; i < std::max(count, 1u); i++) threads.emplace_back([this] { run(); });
        }
        ~Worker() {
            { std::lock_guard lock(mutex); stop = true; }
            wake.notify_all();
            for (std::thread& t : threads) t.join();
        }
        void run() {
            for (;;) {
                Job job;
                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock, [this] { return stop || !jobs.empty(); });
                    if (stop) return;
                    // A coarse read first: it is quick and fills a hole; a full-detail one can take seconds.
                    auto pick = jobs.begin();
                    for (auto it = jobs.begin(); it != jobs.end(); ++it)
                        if (it->lod > 0) { pick = it; break; }
                    job = std::move(*pick);
                    jobs.erase(pick);
                    if (job.lod == 0) detailInFlight++;
                }
                DataBlock data = SceneBlocks::readCoarseBlock(job.source, job.lod);
                {
                    std::lock_guard lock(mutex);
                    results.push_back({job.id, job.serial, std::move(data), job.lod});
                    inFlight--;
                    if (job.lod == 0) detailInFlight--;
                }
                done.notify_all();
            }
        }
    };

    SceneLoader::SceneLoader(const LoaderConfig& config) : config_(config) {
        config_.recheckUpdates = std::max(config_.recheckUpdates, 1u);
        config_.indexCell = std::max(config_.indexCell, 1.0f);
    }

    SceneLoader::~SceneLoader() = default;

    bool SceneLoader::open(Scene& scene, const std::string& folder) {
        worker_.reset();
        blocks_.setKeptLimit(config_.keptMemoryBytes, config_.spillFolder);
        const bool ok = blocks_.open(scene, folder);
        opened(scene);
        return ok;
    }

    ComponentHandle SceneLoader::openGenerated(Scene& scene, const GeneratedGrid& grid) {
        worker_.reset();
        blocks_.setKeptLimit(config_.keptMemoryBytes, config_.spillFolder);
        const ComponentHandle comp = blocks_.openGenerated(scene, grid);
        opened(scene);
        return comp;
    }

    void SceneLoader::opened(Scene& scene) {
        size_t n = blocks_.size();
        want_.assign(n, Presence::Absent);
        wantLod_.assign(n, 0);
        targetLod_.assign(n, 0);
        plannedBytes_ = 0;
        readingLod_.assign(n, 0);
        reading_.assign(n, 0);
        readSerial_.assign(n, 0);
        nearStamp_.assign(n, 0);
        failed_.assign(n, 0);
        updateCount_ = 0;
        sliceCursor_ = 0;
        ruleCalls_ = 0;
        fullPass_ = true;
        askedFrom_.clear();
        reindex(scene);
        if (config_.threaded) worker_ = std::make_unique<Worker>(config_.workerThreads);
    }

    void SceneLoader::setRule(LoadPolicy policy) {
        policy_ = std::move(policy);
        if (!policy_.rule) policy_ = loadEverything();
        fullPass_ = true;
        std::fill(failed_.begin(), failed_.end(), 0);
    }

    void SceneLoader::refreshBounds(const Scene& scene) {
        reindex(scene);
        fullPass_ = true;
    }

    namespace {
        uint64_t cellKey(core::ivec3 c) {
            constexpr int64_t bias = 1 << 20;
            return (uint64_t(c.x + bias) & 0x1FFFFF) | ((uint64_t(c.y + bias) & 0x1FFFFF) << 21) |
                   ((uint64_t(c.z + bias) & 0x1FFFFF) << 42);
        }
    }

    void SceneLoader::index(BlockId id) {
        const WorldBox& box = bounds_[id];
        if (box.empty()) return;
        core::ivec3 lo(glm::floor(box.min / config_.indexCell)), hi(glm::floor(box.max / config_.indexCell));
        indexLo_ = grid_.empty() ? lo : glm::min(indexLo_, lo);
        indexHi_ = grid_.empty() ? hi : glm::max(indexHi_, hi);
        for (int z = lo.z; z <= hi.z; z++)
            for (int y = lo.y; y <= hi.y; y++)
                for (int x = lo.x; x <= hi.x; x++) grid_[cellKey({x, y, z})].push_back(id);
    }

    void SceneLoader::reindex(const Scene& scene) {
        grid_.clear();
        bounds_.resize(blocks_.size());
        for (BlockId id = 0; id < blocks_.size(); id++) {
            bounds_[id] = blocks_.bounds(scene, id);
            index(id);
        }
    }

    void SceneLoader::nearBlocks(std::vector<std::pair<BlockId, bool>>& out) {
        const float r = policy_.hint.radius;
        if (grid_.empty()) return;
        for (const Viewer& v : viewers_) {
            auto visit = [&](const std::vector<BlockId>& ids) {
                for (BlockId id : ids) {
                    if (nearStamp_[id] == updateCount_) continue;
                    if (distanceToBox(bounds_[id], v.position) > r) continue;
                    out.push_back({id, nearStamp_[id] + 1 != updateCount_});
                    nearStamp_[id] = updateCount_;
                }
            };
            // The index's cells within reach, clamped to where it has any; past as many cells as it holds,
            // its cells one by one instead.
            const core::ivec3 lo = glm::max(core::ivec3(glm::floor((v.position - r) / config_.indexCell)), indexLo_);
            const core::ivec3 hi = glm::min(core::ivec3(glm::floor((v.position + r) / config_.indexCell)), indexHi_);
            if (glm::any(glm::lessThan(hi, lo))) continue;
            const core::vec3 span = core::vec3(hi - lo + core::ivec3(1));
            if (double(span.x) * span.y * span.z > double(grid_.size())) {
                for (const auto& [key, ids] : grid_) visit(ids);
                continue;
            }
            for (int z = lo.z; z <= hi.z; z++)
                for (int y = lo.y; y <= hi.y; y++)
                    for (int x = lo.x; x <= hi.x; x++) {
                        auto it = grid_.find(cellKey({x, y, z}));
                        if (it != grid_.end()) visit(it->second);
                    }
        }
    }

    void SceneLoader::evaluate(const Scene& scene, BlockId id) {
        (void)scene;
        if (bounds_[id].empty()) {
            want_[id] = Presence::Absent;
            wantLod_[id] = 0;
            return;
        }
        const SceneBlockSource& s = blocks_.source(id);
        LoadCandidate c;
        c.id = id;
        c.bounds = bounds_[id];
        c.component = s.component;
        c.cell = core::ivec3(s.entry.gridX, s.entry.gridY, s.entry.gridZ);
        c.current = want_[id];
        c.currentLod = wantLod_[id];
        const LoadDecision d = policy_.rule(c, viewers_);
        want_[id] = d.presence;
        // Active is full detail (D5); Absent has no level.
        wantLod_[id] = d.presence == Presence::Kept ? blocks_.clampLod(id, d.lod) : uint8_t(0);
        ruleCalls_++;
    }

    void SceneLoader::rebalance(const Scene& scene) {
        const size_t n = blocks_.size();
        std::vector<BlockId> kept;
        uint64_t planned = 0;
        // What a block costs at a level: voxelBytesAt, or with LoaderConfig::poolBytes what the GPU holds for
        // it -- measured when it is resident and uploaded there, else scaled by the level's GPU bytes per byte
        // (any level's when this one has none yet). The resident ones give the next pass its ratios.
        double gpuSum[8] = {}, cpuSum[8] = {};
        double anyRatio = 0.0;
        {
            double g = 0.0, c = 0.0;
            for (int l = 0; l < 8; l++) if (gpuPerByte_[l] > 0.0) { g += gpuPerByte_[l]; c += 1.0; }
            anyRatio = c > 0.0 ? g / c : 1.0;
        }
        auto cost = [&](BlockId id, uint8_t lod, bool learn) -> uint64_t {
            const size_t cpu = blocks_.voxelBytesAt(scene, id, lod);
            if (!config_.poolBytes) return cpu;
            const uint8_t l = std::min<uint8_t>(blocks_.clampLod(id, lod), 7);
            if (const int32_t pool = blocks_.residentPool(scene, id, lod); pool >= 0)
                if (const uint64_t gpu = config_.poolBytes(pool); gpu > 0) {
                    if (learn && cpu > 0) { gpuSum[l] += double(gpu); cpuSum[l] += double(cpu); }
                    return gpu;
                }
            const double ratio = gpuPerByte_[l] > 0.0 ? gpuPerByte_[l] : anyRatio;
            return uint64_t(double(cpu) * ratio);
        };
        for (BlockId id = 0; id < n; id++) {
            if (want_[id] == Presence::Absent) { targetLod_[id] = 0; continue; }
            if (want_[id] == Presence::Active || config_.detailBudgetBytes == 0) targetLod_[id] = wantLod_[id];
            // A block the budget made coarser stays so until a refine pass gives it back; never finer
            // than the rule asks.
            else targetLod_[id] = std::max(targetLod_[id], wantLod_[id]);
            planned += cost(id, targetLod_[id], true);
            if (want_[id] == Presence::Kept) kept.push_back(id);
        }
        for (int l = 0; l < 8; l++)
            if (cpuSum[l] > 0.0) gpuPerByte_[l] = gpuSum[l] / cpuSum[l];
        plannedBytes_ = planned;
        if (config_.detailBudgetBytes == 0 || kept.empty()) return;

        const double budget = double(config_.detailBudgetBytes);
        const uint64_t high = uint64_t(budget * config_.budgetHigh), low = uint64_t(budget * config_.budgetLow);
        const bool over = planned > high;
        bool coarsened = false;
        for (BlockId id : kept) coarsened |= targetLod_[id] > wantLod_[id];
        if (!over && (planned >= low || !coarsened)) return;

        // Distance to the nearest viewer; ties by id, so the order never depends on anything else.
        std::vector<std::pair<float, BlockId>> order;
        order.reserve(kept.size());
        for (BlockId id : kept) {
            if (!over && targetLod_[id] == wantLod_[id]) continue;
            float d = std::numeric_limits<float>::max();
            for (const Viewer& v : viewers_) d = std::min(d, distanceToBox(bounds_[id], v.position));
            order.push_back({d, id});
        }
        if (over) {
            // Farthest first, one level a pass, until under the low mark or nothing can go coarser.
            std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
                return a.first != b.first ? a.first > b.first : a.second < b.second;
            });
            for (bool progress = true; progress && planned > low;) {
                progress = false;
                for (auto [d, id] : order) {
                    if (planned <= low) break;
                    const uint8_t from = targetLod_[id], to = blocks_.clampLod(id, uint8_t(from + 1));
                    if (to == from) continue;
                    const uint64_t a = cost(id, from, false), b = cost(id, to, false);
                    planned = planned - a + b;
                    targetLod_[id] = to;
                    progress = true;
                }
            }
        } else {
            // Nearest first, one level a pass, while it stays under the low mark.
            std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
                return a.first != b.first ? a.first < b.first : a.second < b.second;
            });
            for (bool progress = true; progress;) {
                progress = false;
                for (auto [d, id] : order) {
                    const uint8_t from = targetLod_[id];
                    if (from <= wantLod_[id]) continue;
                    const uint64_t a = cost(id, from, false), b = cost(id, uint8_t(from - 1), false);
                    if (planned - a + b > low) continue;
                    planned = planned - a + b;
                    targetLod_[id] = uint8_t(from - 1);
                    progress = true;
                }
            }
        }
        plannedBytes_ = planned;
    }

    void SceneLoader::update(Scene& scene) {
        updateCount_++;
        const size_t before = blocks_.size();

        // 1. Cells an edit made in our grids become blocks (they are loaded: the edit made them).
        for (BlockId id : blocks_.adopt(scene, config_.adoptCellsPerUpdate)) {
            (void)id;
        }
        if (blocks_.size() != before) {
            size_t n = blocks_.size();
            want_.resize(n, Presence::Active);
            wantLod_.resize(n, 0);
            targetLod_.resize(n, 0);
            readingLod_.resize(n, 0);
            reading_.resize(n, 0);
            readSerial_.resize(n, 0);
            nearStamp_.resize(n, 0);
            failed_.resize(n, 0);
            bounds_.resize(n);
            for (BlockId id = BlockId(before); id < n; id++) {
                bounds_[id] = blocks_.bounds(scene, id);
                index(id);
            }
        }

        // 2. Ask the rule. Viewers that moved far enough since the last full pass make this one.
        bool moved = viewers_.size() != askedFrom_.size();
        for (size_t i = 0; i < viewers_.size() && !moved; i++)
            moved = viewers_[i].id != askedFrom_[i].id ||
                    glm::distance(viewers_[i].position, askedFrom_[i].position) >= config_.viewerMoveRecheck;
        if (moved) {
            fullPass_ = true;
            askedFrom_ = viewers_;
        }
        const size_t n = blocks_.size();
        const size_t slice = (n + config_.recheckUpdates - 1) / config_.recheckUpdates;
        if (policy_.hint.radius > 0.0f) {
            std::vector<std::pair<BlockId, bool>> nearby;
            nearBlocks(nearby);
            // Just come within range (or everything, on a full pass): asked now.
            for (auto [id, newly] : nearby) {
                if (fullPass_ || newly) evaluate(scene, id);
            }
            // Gone out of range: Absent now, without asking.
            for (BlockId id : prevNear_) {
                if (id < n && nearStamp_[id] != updateCount_) want_[id] = Presence::Absent;
            }
            if (fullPass_) {
                for (BlockId id = 0; id < n; id++)
                    if (nearStamp_[id] != updateCount_) want_[id] = Presence::Absent;
            }
            // The slice: asked again if near, Absent if not.
            for (size_t k = 0; k < slice && n > 0; k++, sliceCursor_++) {
                BlockId id = BlockId(sliceCursor_ % n);
                if (nearStamp_[id] == updateCount_) evaluate(scene, id);
                else want_[id] = Presence::Absent;
            }
            prevNear_.clear();
            for (auto [id, newly] : nearby) prevNear_.push_back(id);
        } else if (fullPass_) {
            for (BlockId id = 0; id < n; id++) evaluate(scene, id);
        } else {
            for (size_t k = 0; k < slice && n > 0; k++, sliceCursor_++) evaluate(scene, BlockId(sliceCursor_ % n));
        }
        fullPass_ = false;
        rebalance(scene);

        // 3. What to unload and what to load: a block is wanted at a level, and drawn at one (0, a coarse
        //    level, or not at all). A read for a level no longer wanted is dropped when it lands.
        blocks_.dropDeadCoarse(scene);
        // holdUntilUploaded: a chunk's voxels are on the GPU once its blob is no longer dirty.
        const bool hold = config_.holdUntilUploaded;
        auto onGPU = [&](ChunkHandle h) {
            if (h >= scene.chunks.size() || !scene.chunks[h].alive) return false;
            const int32_t pool = scene.chunks[h].geometryPoolIndex;
            return pool < 0 || size_t(pool) >= scene.geometryPool.size() || !scene.geometryPool[size_t(pool)].dirty;
        };
        std::vector<BlockId> unload, load;
        for (BlockId id = 0; id < n; id++) {
            bool wanted = want_[id] != Presence::Absent;
            if (reading_[id] && (!wanted || readingLod_[id] != targetLod_[id])) {
                reading_[id] = 0;
                readSerial_[id]++;   // its read lands and is dropped...
                if (worker_) {       // ...or, still queued, never starts: a worker is not spent on it
                    std::lock_guard lock(worker_->mutex);
                    for (auto it = worker_->jobs.begin(); it != worker_->jobs.end(); ++it)
                        if (it->id == id) {
                            worker_->jobs.erase(it);
                            worker_->inFlight--;
                            break;
                        }
                }
            }
            // A staged copy: dropped if no longer the level wanted; listed once on the GPU, and the full
            // detail it replaces, if any, goes then.
            if (wanted && blocks_.stagedChunk(id) != INVALID_CHUNK_HANDLE) {
                if (blocks_.stagedLod(id) != targetLod_[id]) blocks_.dropStaged(scene, id);
                else if (onGPU(blocks_.stagedChunk(id)) && blocks_.promoteStaged(scene, id) && blocks_.loaded(id))
                    blocks_.unload(scene, id);   // kept first if edited
            }
            const uint8_t have = blocks_.loadedLod(id);
            const bool staging = blocks_.stagedChunk(id) != INVALID_CHUNK_HANDLE;   // the wanted level, on its way
            if (!wanted) {
                if (have != SceneBlocks::NOT_LOADED || staging) unload.push_back(id);
            } else if (have != targetLod_[id] && !reading_[id] && !failed_[id] && !staging) {
                load.push_back(id);
            } else if (have == 0 && blocks_.coarseChunk(id) != INVALID_CHUNK_HANDLE && (!hold || onGPU(blocks_.chunk(id)))) {
                blocks_.unloadCoarse(scene, id);   // full detail is in (on the GPU, if held): the coarse copy goes
            }
        }
        for (size_t i = 0; i < unload.size() && i < config_.maxUnloadsPerUpdate; i++) {
            blocks_.unload(scene, unload[i]);
            blocks_.unloadCoarse(scene, unload[i]);
        }

        // A block now at `lod`: what it was drawn at before goes, after, so nothing pops out (D4) -- or, held,
        // once the new level is on the GPU (above: a coarse copy waits staged, full detail beside its coarse one).
        auto installed = [&](BlockId id, uint8_t lod) {
            if (lod == 0) {
                if (hold) blocks_.dropStaged(scene, id);
                else blocks_.unloadCoarse(scene, id);
            } else if (!hold && blocks_.loaded(id)) {
                blocks_.unload(scene, id);   // kept first if edited
            }
        };
        // Held, a coarse level comes in staged when the block draws something now.
        auto stage = [&](BlockId id) { return hold && blocks_.loadedLod(id) != SceneBlocks::NOT_LOADED; };

        // 4. Reads that have landed.
        uint32_t made = 0;
        if (worker_) {
            std::vector<Worker::Result> results;
            {
                std::lock_guard lock(worker_->mutex);
                results.swap(worker_->results);
            }
            for (Worker::Result& r : results) {
                if (r.id >= n || r.serial != readSerial_[r.id]) continue;
                reading_[r.id] = 0;
                if (want_[r.id] == Presence::Absent || targetLod_[r.id] != r.lod || blocks_.loadedLod(r.id) == r.lod) continue;
                if (made >= config_.maxLoadsPerUpdate) {
                    // Over budget this update: back in the queue.
                    std::lock_guard lock(worker_->mutex);
                    reading_[r.id] = 1;
                    worker_->results.push_back(std::move(r));
                    continue;
                }
                const bool ok = r.lod > 0 ? blocks_.installCoarse(scene, r.id, r.lod, &r.data, stage(r.id))
                                          : blocks_.install(scene, r.id, &r.data);
                if (ok) installed(r.id, r.lod);
                else failed_[r.id] = 1;
                made++;
            }
        }

        // 5. New loads: blocks with nothing drawn first (a hole in the world), then nearest a viewer first. A
        //    full-detail read can take seconds; while a viewer moves, the blocks it upgrades must not hold back the
        //    quick coarse reads that fill the rest of the view.
        if (!viewers_.empty()) {
            std::vector<float> distance(load.size());
            std::vector<uint8_t> drawn(load.size());
            for (size_t i = 0; i < load.size(); i++) {
                float d = std::numeric_limits<float>::max();
                for (const Viewer& v : viewers_) d = std::min(d, distanceToBox(bounds_[load[i]], v.position));
                distance[i] = d;
                drawn[i] = blocks_.loadedLod(load[i]) != SceneBlocks::NOT_LOADED || blocks_.coarseChunk(load[i]) != INVALID_CHUNK_HANDLE;
            }
            std::vector<size_t> order(load.size());
            for (size_t i = 0; i < order.size(); i++) order[i] = i;
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                return drawn[a] != drawn[b] ? drawn[a] < drawn[b] : distance[a] < distance[b];
            });
            std::vector<BlockId> sorted(load.size());
            for (size_t i = 0; i < order.size(); i++) sorted[i] = load[order[i]];
            load.swap(sorted);
        }
        for (BlockId id : load) {
            if (made >= config_.maxLoadsPerUpdate) break;
            const uint8_t lod = targetLod_[id];
            if (!blocks_.needsCoarseRead(scene, id, lod) || !worker_) {
                const bool ok = lod > 0 ? blocks_.loadAt(scene, id, lod, stage(id)) : blocks_.load(scene, id);
                if (ok) installed(id, lod);
                else failed_[id] = 1;
                made++;
                continue;
            }
            std::lock_guard lock(worker_->mutex);
            if (worker_->inFlight >= config_.maxPendingReads) break;
            // Full-detail reads on at most maxDetailReads (half the workers), queued or running: the rest stay free
            // for coarse ones.
            if (lod == 0) {
                size_t detail = worker_->detailInFlight;
                for (const Worker::Job& j : worker_->jobs) detail += j.lod == 0;
                const size_t cap = config_.maxDetailReads ? config_.maxDetailReads : std::max<size_t>(worker_->threads.size() / 2, 1);
                if (detail >= cap) continue;
            }
            worker_->jobs.push_back({id, readSerial_[id], blocks_.source(id), lod});
            worker_->inFlight++;
            reading_[id] = 1;
            readingLod_[id] = lod;
            worker_->wake.notify_one();
        }
    }

    void SceneLoader::settle(Scene& scene) {
        for (int round = 0; round < 1000000; round++) {
            update(scene);
            bool busy = false;
            for (BlockId id = 0; id < blocks_.size() && !busy; id++) {
                const bool wanted = want_[id] != Presence::Absent;
                const uint8_t have = blocks_.loadedLod(id);
                const bool staged = blocks_.stagedChunk(id) != INVALID_CHUNK_HANDLE && blocks_.stagedLod(id) == targetLod_[id];
                busy = reading_[id] || (wanted ? have != targetLod_[id] && !staged && !failed_[id] : have != SceneBlocks::NOT_LOADED);
            }
            if (!busy) return;
            if (worker_) {
                std::unique_lock lock(worker_->mutex);
                worker_->done.wait_for(lock, std::chrono::milliseconds(5),
                                       [this] { return !worker_->results.empty() || worker_->inFlight == 0; });
            }
        }
        core::error("SceneLoader::settle: gave up with blocks still loading");
    }

    LoaderStats SceneLoader::stats() const {
        LoaderStats s;
        s.blocks = blocks_.size();
        for (BlockId id = 0; id < blocks_.size(); id++) {
            s.loaded += blocks_.loaded(id);
            s.coarse += !blocks_.loaded(id) && blocks_.coarseChunk(id) != INVALID_CHUNK_HANDLE;
            s.wanted += want_[id] != Presence::Absent;
            s.pendingReads += reading_[id];
            s.budgetCoarsened += want_[id] != Presence::Absent && targetLod_[id] > wantLod_[id];
        }
        s.kept = blocks_.keptBlocks();
        s.spilled = blocks_.spilledBlocks();
        s.ruleCalls = ruleCalls_;
        s.plannedBytes = plannedBytes_;
        return s;
    }

    size_t residentVoxelBytes(const Scene& scene) {
        size_t bytes = 0;
        for (const GeometryBlob& blob : scene.geometryPool) {
            if (blob.refCount > 0) bytes += blobBytes(blob);
        }
        return bytes;
    }
}
