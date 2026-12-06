// The Terraformer's world in a Scene (docs/plans/terraformer.md, D1-D4, D11): the ground and the water as two grid
// components of 128^3 cells, made on worker threads from terrain.h's rule. No window: the headless check, --bench
// and the program build the same scene.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_query.h"
#include "utils/voxel_management.h"

#include "terrain.h"

namespace terra {
    // A pool of threads that runs fn(i) for i in [0, count) -- the calling thread joins in -- and returns when
    // all are done. One forEach at a time.
    class Workers {
    public:
        explicit Workers(unsigned threads) {
            for (unsigned i = 1; i < std::max(threads, 1u); i++) pool_.emplace_back([this] { run(); });
        }
        ~Workers() {
            {
                std::lock_guard lock(mutex_);
                stop_ = true;
            }
            wake_.notify_all();
            for (auto& t : pool_) t.join();
        }
        Workers(const Workers&) = delete;
        Workers& operator=(const Workers&) = delete;
        unsigned threads() const { return unsigned(pool_.size()) + 1; }

        void forEach(size_t count, const std::function<void(size_t)>& fn) {
            if (count == 0) return;
            std::lock_guard one(serial_);
            {
                std::lock_guard lock(mutex_);
                job_ = &fn;
                count_ = count;
                next_ = 0;
                done_ = 0;
                generation_++;
            }
            wake_.notify_all();
            work();
            std::unique_lock lock(mutex_);
            finished_.wait(lock, [&] { return done_ == count_; });
            job_ = nullptr;
        }
        // Rows [0, count) cut into chunks of `grain`, fn(begin, end).
        void rows(int count, const std::function<void(int, int)>& fn, int grain = 16) {
            const size_t chunks = size_t((count + grain - 1) / grain);
            forEach(chunks, [&](size_t i) { fn(int(i) * grain, std::min(count, int(i + 1) * grain)); });
        }

    private:
        // Claims items under the lock, so a worker can never run one forEach's job with the next one's index.
        void work() {
            for (;;) {
                const std::function<void(size_t)>* job;
                size_t i;
                {
                    std::lock_guard lock(mutex_);
                    if (!job_ || next_ >= count_) return;
                    job = job_;
                    i = next_++;
                }
                (*job)(i);
                std::lock_guard lock(mutex_);
                if (++done_ == count_) finished_.notify_all();
            }
        }
        void run() {
            uint64_t seen = 0;
            for (;;) {
                {
                    std::unique_lock lock(mutex_);
                    wake_.wait(lock, [&] { return stop_ || (generation_ != seen && job_); });
                    if (stop_) return;
                    seen = generation_;
                }
                work();
            }
        }
        std::vector<std::thread> pool_;
        std::mutex serial_, mutex_;
        std::condition_variable wake_, finished_;
        const std::function<void(size_t)>* job_ = nullptr;
        size_t count_ = 0, done_ = 0;
        size_t next_ = 0;
        uint64_t generation_ = 0;
        bool stop_ = false;
    };

    inline unsigned defaultThreads() { return std::max(2u, std::thread::hardware_concurrency()); }

    // The world in the scene: two grid components (the ground, the water) over the same cells.
    struct WorldScene {
        projv::ComponentHandle ground = projv::INVALID_COMPONENT_HANDLE, water = projv::INVALID_COMPONENT_HANDLE;
        int32_t groundGrid = -1, waterGrid = -1;
        std::array<uint8_t, MAT_COUNT> slot{};
        std::array<int8_t, 256> matOf{};        // slot -> Mat, -1 for none
        uint8_t waterSlot = 0;
        int32_t placeholderBlob = -1;           // the one blob every Deep cell shares until made real
        std::vector<CellKind> kinds;            // per cell, as made (Deep until made real)
        int cellsX = 0, cellsZ = 0;
        size_t cellIndex(int cx, int cy, int cz) const { return size_t(cx) + size_t(cellsX) * (size_t(cy) + size_t(CELLS_Y) * size_t(cz)); }
    };

    struct GenStats {
        double mapsMs = 0, classifyMs = 0, cellsMs = 0, installMs = 0, totalMs = 0;
        size_t surfaceCells = 0, deepCells = 0, waterCells = 0;
        uint64_t voxels = 0, waterVoxels = 0;   // made (Deep cells not counted: they are not made yet)
    };

    // A grid component of the world's cells, its palette from `names`.
    inline projv::ComponentHandle addGridComponent(projv::Scene& scene, const std::string& name, int cellsX, int cellsZ, int32_t& gridIndex) {
        projv::SceneGrid grid;
        grid.origin = vec3(0.0f);
        grid.cellSize = float(CELL) * VOXEL;
        grid.nativeCellSize = grid.cellSize;
        grid.dims = ivec3(cellsX, CELLS_Y, cellsZ);
        grid.rotation = projv::core::quat(1, 0, 0, 0);
        grid.cellToChunk.assign(size_t(cellsX) * CELLS_Y * size_t(cellsZ), -1);
        gridIndex = int32_t(scene.grids.size());
        scene.grids.push_back(std::move(grid));
        projv::ComponentRecord rec;
        rec.kind = projv::ComponentKind::Grid;
        rec.gridIndex = gridIndex;
        rec.name = name;
        rec.sourcePath = "internal/terraformer";
        const projv::ComponentHandle handle = projv::utils::reserveComponentSlot(scene);
        projv::utils::placeComponent(scene, handle, std::move(rec));
        scene.grids[size_t(gridIndex)].componentHandle = handle;
        return handle;
    }

    inline void createComponents(projv::Scene& scene, const Terrain& t, WorldScene& ws) {
        ws.cellsX = t.cellsX;
        ws.cellsZ = t.cellsZ;
        ws.ground = addGridComponent(scene, "ground", t.cellsX, t.cellsZ, ws.groundGrid);
        ws.water = addGridComponent(scene, "water", t.cellsX, t.cellsZ, ws.waterGrid);
        ws.matOf.fill(-1);
        for (int m = 0; m < MAT_COUNT; m++) {
            const MaterialInfo& i = info(Mat(m));
            ws.slot[size_t(m)] = projv::utils::internMaterial(scene, scene.components[ws.ground], i.name, projv::packRGB10(i.r, i.g, i.b), i.physics);
            ws.matOf[ws.slot[size_t(m)]] = int8_t(m);
        }
        ws.waterSlot = projv::utils::internMaterial(scene, scene.components[ws.water], "water", projv::packRGB10(0.10f, 0.24f, 0.28f), "water");
        // Film's water (filmIsWaterMaterial): see-through and polished almost to a mirror, waves on its upward faces.
        projv::utils::setMaterialProperties(scene, ws.water, ws.waterSlot, projv::packRGB10(0.10f, 0.24f, 0.28f),
                                            projv::packSurfaceWord(0.95f, 0.0f, 0.6f, 1.33f), projv::packExtraWord(0.0f, 0.0f, 0u));
        ws.kinds.assign(size_t(t.cellsX) * CELLS_Y * size_t(t.cellsZ), CellKind::Empty);
    }

    // A cell's chunk: made when the cell has none, its voxels replaced when it has (replaceChunkTiles).
    inline projv::ChunkHandle installCell(projv::Scene& scene, int32_t gridIndex, int cx, int cy, int cz, projv::utils::TileTable&& tiles) {
        projv::SceneGrid& grid = scene.grids[size_t(gridIndex)];
        const size_t lin = size_t(cx) + size_t(grid.dims.x) * (size_t(cy) + size_t(grid.dims.y) * size_t(cz));
        const int32_t existing = grid.cellToChunk[lin];
        if (existing >= 0) {
            projv::utils::replaceChunkTiles(scene, projv::ChunkHandle(existing), std::move(tiles));
            return projv::ChunkHandle(existing);
        }
        projv::ChunkHeader hdr;
        hdr.chunkID = 0;
        hdr.position = vec3(float(cx), float(cy), float(cz)) * grid.cellSize;
        hdr.scale = grid.cellSize;
        hdr.voxelScale = VOXEL;
        hdr.resolution = CELL;
        hdr.rotation = projv::core::quat(1, 0, 0, 0);
        projv::Chunk chunk = projv::utils::createChunk(hdr);
        chunk.gridIndex = gridIndex;
        chunk.cellIndex = int32_t(lin);
        chunk.componentHandle = grid.componentHandle;
        chunk.alive = true;
        projv::internChunkGeometry(scene, chunk);
        if (chunk.geometryPoolIndex >= 0) {
            projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
            projv::utils::setBlobTiles(blob, std::move(tiles));
            blob.dirty = true;
        }
        const projv::ChunkHandle h = projv::utils::allocateChunkSlot(scene, std::move(chunk));
        scene.grids[size_t(gridIndex)].cellToChunk[lin] = int32_t(h);
        return h;
    }

    // A Deep cell's chunk, on the shared placeholder blob: all solid granite, which nothing sees (it is buried
    // under the skin everywhere) and physics reads as rock.
    inline void installPlaceholder(projv::Scene& scene, WorldScene& ws, int cx, int cy, int cz) {
        projv::utils::TileTable none;
        const projv::ChunkHandle h = installCell(scene, ws.groundGrid, cx, cy, cz, std::move(none));
        projv::Chunk& c = scene.chunks[h];
        projv::releaseBlob(scene, c.geometryPoolIndex);
        c.geometryPoolIndex = ws.placeholderBlob;
        scene.geometryPool[size_t(ws.placeholderBlob)].refCount++;
        c.headerDirty = true;
    }

    // The tile table of the ground in cell `cell` as a shared snapshot (null for none).
    inline std::shared_ptr<const projv::utils::TileTable> cellTiles(const projv::Scene& scene, int32_t gridIndex, size_t cell) {
        const int32_t c = scene.grids[size_t(gridIndex)].cellToChunk[cell];
        if (c < 0) return nullptr;
        const int32_t pool = scene.chunks[size_t(c)].geometryPoolIndex;
        if (pool < 0) return nullptr;
        return projv::utils::shareBlobTiles(scene.geometryPool[size_t(pool)]);
    }

    // Generates the world into `scene` (whose components createComponents made): the maps, then every cell.
    inline GenStats generate(projv::Scene& scene, Terrain& t, WorldScene& ws, Workers& workers) {
        using Clock = std::chrono::steady_clock;
        auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        GenStats st;
        const auto t0 = Clock::now();
        makeMaps(t, [&](int count, const std::function<void(int, int)>& fn) { workers.rows(count, fn, 8); });
        const auto t1 = Clock::now();
        st.mapsMs = ms(t0, t1);

        // Classify, a column of cells at a time.
        workers.forEach(size_t(t.cellsX) * size_t(t.cellsZ), [&](size_t i) {
            const int cx = int(i % size_t(t.cellsX)), cz = int(i / size_t(t.cellsX));
            for (int cy = 0; cy < CELLS_Y; cy++) ws.kinds[ws.cellIndex(cx, cy, cz)] = classifyCell(t, cx, cy, cz);
        });
        const auto t2 = Clock::now();
        st.classifyMs = ms(t1, t2);

        // The surface cells and the water, made on the workers.
        struct Made { int cx, cy, cz; bool water; projv::utils::TileTable tiles; uint64_t voxels; };
        std::vector<Made> jobs;
        for (int cz = 0; cz < t.cellsZ; cz++)
            for (int cy = 0; cy < CELLS_Y; cy++)
                for (int cx = 0; cx < t.cellsX; cx++) {
                    if (ws.kinds[ws.cellIndex(cx, cy, cz)] == CellKind::Surface) jobs.push_back({cx, cy, cz, false, {}, 0});
                    if (ws.kinds[ws.cellIndex(cx, cy, cz)] != CellKind::Deep && cellHasWater(t, cx, cy, cz)) jobs.push_back({cx, cy, cz, true, {}, 0});
                }
        workers.forEach(jobs.size(), [&](size_t i) {
            Made& m = jobs[i];
            m.voxels = m.water ? makeWaterCell(t, m.cx, m.cy, m.cz, ws.waterSlot, m.tiles) : makeCell(t, m.cx, m.cy, m.cz, ws.slot.data(), false, m.tiles);
        });
        const auto t3 = Clock::now();
        st.cellsMs = ms(t2, t3);

        // Install, in cell order. The placeholder first: one solid granite cell.
        {
            projv::utils::TileTableBuilder solid(CELL);
            for (int z = 0; z < CELL / 16; z++)
                for (int y = 0; y < CELL / 16; y++)
                    for (int x = 0; x < CELL / 16; x++) solid.addSolid(ivec3(x, y, z), ws.slot[Granite]);
            projv::GeometryBlob blob;
            projv::utils::setBlobTiles(blob, solid.finish());
            blob.refCount = 1;   // the world's own reference, so it outlives every Deep cell made real
            blob.dirty = true;
            ws.placeholderBlob = projv::poolInsertBlob(scene, std::move(blob));
        }
        for (Made& m : jobs) {
            if (m.tiles.texels.empty()) continue;
            installCell(scene, m.water ? ws.waterGrid : ws.groundGrid, m.cx, m.cy, m.cz, std::move(m.tiles));
            if (m.water) { st.waterCells++; st.waterVoxels += m.voxels; }
            else { st.surfaceCells++; st.voxels += m.voxels; }
        }
        for (int cz = 0; cz < t.cellsZ; cz++)
            for (int cy = 0; cy < CELLS_Y; cy++)
                for (int cx = 0; cx < t.cellsX; cx++)
                    if (ws.kinds[ws.cellIndex(cx, cy, cz)] == CellKind::Deep) {
                        installPlaceholder(scene, ws, cx, cy, cz);
                        st.deepCells++;
                    }
        const auto t4 = Clock::now();
        st.installMs = ms(t3, t4);
        st.totalMs = ms(t0, t4);
        return st;
    }

    // The voxels' hash (D18): every ground and water cell's tile table, in cell order, and the heightmap.
    inline uint64_t voxelHash(const projv::Scene& scene, const Terrain& t, const WorldScene& ws) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (int32_t gi : {ws.groundGrid, ws.waterGrid}) {
            const projv::SceneGrid& g = scene.grids[size_t(gi)];
            for (size_t cell = 0; cell < g.cellToChunk.size(); cell++) {
                const int32_t c = g.cellToChunk[cell];
                if (c < 0) continue;
                const int32_t pool = scene.chunks[size_t(c)].geometryPoolIndex;
                if (pool < 0) continue;
                const projv::utils::TileTable& tiles = projv::utils::blobTiles(scene.geometryPool[size_t(pool)]);
                h = fnv(h, &cell, sizeof(cell));
                if (!tiles.texels.empty()) h = fnv(h, tiles.texels.data(), tiles.texels.size() * 4);
                if (!tiles.materials.empty()) h = fnv(h, tiles.materials.data(), tiles.materials.size());
            }
        }
        h = fnv(h, t.height.data(), t.height.size() * 2);
        return h;
    }

    struct MemoryStats {
        uint64_t groundBytes = 0, waterBytes = 0, mapBytes = 0;
        size_t groundChunks = 0, waterChunks = 0, uniqueBlobs = 0;
        uint64_t partialBricks = 0, fullBricks = 0, fullBlocks = 0;
    };
    // What the CPU holds: the cells' tile tables (a shared blob once) and the maps.
    inline MemoryStats memoryStats(const projv::Scene& scene, const Terrain& t, const WorldScene& ws) {
        MemoryStats m;
        std::vector<char> seen(scene.geometryPool.size(), 0);
        for (int32_t gi : {ws.groundGrid, ws.waterGrid}) {
            const projv::SceneGrid& g = scene.grids[size_t(gi)];
            for (int32_t c : g.cellToChunk) {
                if (c < 0) continue;
                const int32_t pool = scene.chunks[size_t(c)].geometryPoolIndex;
                (gi == ws.groundGrid ? m.groundChunks : m.waterChunks)++;
                if (pool < 0 || seen[size_t(pool)]) continue;
                seen[size_t(pool)] = 1;
                m.uniqueBlobs++;
                const projv::GeometryBlob& blob = scene.geometryPool[size_t(pool)];
                (gi == ws.groundGrid ? m.groundBytes : m.waterBytes) += projv::utils::blobVoxelBytes(blob);
                const projv::utils::TileTable& tiles = projv::utils::blobTiles(blob);
                m.partialBricks += tiles.partialBricks;
                m.fullBricks += tiles.fullBricks;
                m.fullBlocks += tiles.fullBlocks;
            }
        }
        m.mapBytes = t.height.size() * sizeof(uint16_t) + t.bricks.size() * sizeof(BrickColumn);
        return m;
    }
}
