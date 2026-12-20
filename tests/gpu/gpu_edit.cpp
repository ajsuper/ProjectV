// projv_gpu_edit: voxels edited on the GPU against the same edits on the CPU (docs/plans/gpu-compute.md, E2-E4).
// A 256^3 chunk of every kind of block; frame 1, a block stage written back (a sphere: solid inside, cells where it
// crosses, a slot by position) then a voxel stage that is not (hashed edits, many on one voxel, keys equal and not);
// frame 2, a block stage written back clearing a box (whole blocks, and half blocks through cells); frame 3, 20,000
// edits from the CPU (applyEdits), in order, many on one voxel. After each frame
// the shown table must be, every byte, editTileBlocks / applyTileEdits (sorted by key, value: G17) on the CPU, over
// the cube; the kept table and then the blob, the same with only the written-back stages (G12). Then a chunk filled
// from empty, 256 mixed blocks a frame, must grow its room (G11) and still equal the CPU every byte.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "data_structures/gpuData.h"
#include "data_structures/scene.h"
#include "graphics/compute.h"
#include "graphics/gpu/gpu.h"
#include "graphics/gpu_edit.h"
#include "graphics/gpu_interface.h"
#include "graphics/render_instance.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/tile_table.h"
#include "utils/voxel_management.h"

namespace {
    namespace gpu = projv::gpu;
    namespace graphics = projv::graphics;
    namespace utils = projv::utils;
    using projv::core::ivec3;
    constexpr uint32_t RESOLUTION = 256;

    uint32_t hash(uint32_t x) {
        x ^= x >> 16u; x *= 0x7feb352du; x ^= x >> 15u; x *= 0x846ca68bu; x ^= x >> 16u;
        return x;
    }

    void randomBlock(std::mt19937& rng, utils::TileBlockCells& cells) {
        auto pick = [&](int n) { return int(rng() % uint32_t(n)); };
        cells.fill(0);
        for (int brick = 0; brick < 64; brick++) {
            const ivec3 b(brick & 3, (brick >> 2) & 3, brick >> 4);
            const int kind = pick(5);
            const uint16_t slot = uint16_t(1 + pick(4) * 63);
            for (int v = 0; v < 64; v++) {
                const ivec3 p = b * 4 + ivec3(v & 3, (v >> 2) & 3, v >> 4);
                uint16_t c = 0;
                if (kind == 1) c = slot;
                else if (kind == 2) c = uint16_t(1 + pick(3));
                else if (kind == 3) c = pick(3) == 0 ? slot : 0;
                else if (kind == 4) c = pick(2) ? uint16_t(1 + pick(256)) : 0;
                cells[size_t(p.x + 16 * (p.y + 16 * p.z))] = c;
            }
        }
    }

    utils::TileTable startTable(uint32_t resolution = RESOLUTION) {
        std::mt19937 rng(77);
        utils::TileTableBuilder builder(resolution);
        const int n = int(resolution / 16);
        for (int z = 0; z < n; z++)
            for (int y = 0; y < n; y++)
                for (int x = 0; x < n; x++) {
                    const int kind = int(rng() % 6u);
                    if (kind == 0) builder.addSolid(ivec3(x, y, z), uint8_t(rng() % 3u));
                    else if (kind == 1) {
                        utils::TileBlockCells cells;
                        randomBlock(rng, cells);
                        builder.add(ivec3(x, y, z), cells);
                    }
                }
        utils::TileTable t = builder.finish();
        t.resolution = resolution;
        return t;
    }

    void buildScene(projv::Scene& scene, uint32_t resolution = RESOLUTION) {
        projv::ChunkHeader header;
        header.chunkID = 1;
        header.position = {0.0f, 0.0f, 0.0f};
        header.scale = 16.0f;
        header.voxelScale = 16.0f / float(resolution);
        header.resolution = resolution;
        projv::Chunk chunk;
        chunk.header = header;
        chunk.alive = true;
        chunk.componentHandle = 0;
        scene.components.push_back(projv::ComponentRecord{projv::ComponentKind::Chunk, 0, -1, "internal/gpu_edit", false, {}, -1});
        auto brickMap = utils::createVoxelBrickMap(utils::computeBrickDims(resolution));
        utils::brickMapSetVoxel(*brickMap, 0, 0, 0, 1);
        utils::updateChunkFromBrickMap(chunk, *brickMap);
        projv::internChunkGeometry(scene, chunk, std::move(brickMap));
        scene.chunks.push_back(std::move(chunk));
        scene.looseChunks.push_back(0);
        scene.looseChunkCount = 1;
        utils::setBlobTiles(scene.geometryPool[size_t(scene.chunks[0].geometryPoolIndex)], startTable(resolution));
    }

    // --bench: what a small stroke costs the GPU (stages, encode, the pool's copy; not written back) on a chunk of
    // each size, a sixth of its blocks solid and a sixth mixed, as the median of the frames' compute.
    int bench(const std::string& dir) {
        gpu::setProfiling(true);
        std::printf("projv_gpu_edit --bench: a sphere of radius 12 a frame, moving, not written back\n");
        for (uint32_t resolution : {256u, 1024u}) {
            projv::Scene scene;
            buildScene(scene, resolution);
            graphics::GpuEditable edit(scene, 0, {});
            graphics::ComputeJob classify(dir + "/sphere_classify.spv"), cells(dir + "/sphere_cells.spv");
            if (!edit.valid() || !classify.valid() || !cells.valid()) return 1;
            projv::GPUData gpuData = graphics::createTexturesForScene(scene);
            classify.uniform("sphereSlot", {7.0f, 0.0f, 0.0f, 0.0f});
            std::vector<double> ms;
            for (int f = 0; f < 140; f++) {
                graphics::flushSceneUpdates(scene, gpuData);
                const int span = int(resolution) - 64;
                const ivec3 c(32 + (f * 37) % span, 32 + (f * 53) % span, 32 + (f * 71) % span);
                for (graphics::ComputeJob* j : {&classify, &cells}) j->uniform("sphere", {float(c.x), float(c.y), float(c.z), 12.0f});
                edit.editBlocks(classify, (c - 12) / 16, (c + 12) / 16 - (c - 12) / 16 + 1, cells, false);
                edit.finish(scene, gpuData);
                gpu::frame();
                if (f < 40) continue;
                double t = 0.0;
                for (const gpu::PassTime& p : gpu::frameStats().passes)
                    if (p.view == gpu::COMPUTE_BEFORE) t += p.gpuMs;
                ms.push_back(t);
            }
            std::sort(ms.begin(), ms.end());
            const utils::TileTable& t = utils::blobTiles(scene.geometryPool[0]);
            std::printf("  %4u^3 (%zu leaves, %zu bytes): %.3f ms a stroke (median), %.3f at the 90th percentile\n", resolution,
                        (t.texels.size() - size_t(t.leafStart) * 4) / 4, t.materials.size(), ms[ms.size() / 2], ms[ms.size() * 9 / 10]);
            edit.destroy();
            classify.destroy();
            cells.destroy();
            graphics::destroyGPUData(gpuData);
        }
        return 0;
    }

    // The CPU's side of each stage.
    int dist2(ivec3 a, ivec3 c) { const ivec3 d = a - c; return d.x * d.x + d.y * d.y + d.z * d.z; }
    void cpuSphere(utils::TileTable& t, ivec3 c, int r, uint8_t solidSlot) {
        std::vector<ivec3> blocks;
        const int n = int(RESOLUTION / 16);
        for (int z = 0; z < n; z++)
            for (int y = 0; y < n; y++)
                for (int x = 0; x < n; x++) {
                    const ivec3 b(x, y, z), lo = b * 16, hi = lo + 15;
                    const ivec3 nearest = glm::clamp(c, lo, hi);
                    if (dist2(nearest, c) <= r * r) blocks.push_back(b);
                }
        utils::editTileBlocks(t, blocks, [&](ivec3 b, utils::TileBlockCells& cells) {
            const ivec3 lo = b * 16, hi = lo + 15;
            const ivec3 farthest(std::abs(lo.x - c.x) > std::abs(hi.x - c.x) ? lo.x : hi.x, std::abs(lo.y - c.y) > std::abs(hi.y - c.y) ? lo.y : hi.y,
                            std::abs(lo.z - c.z) > std::abs(hi.z - c.z) ? lo.z : hi.z);
            if (dist2(farthest, c) <= r * r) { cells.fill(uint16_t(solidSlot + 1)); return; }
            for (int z = 0; z < 16; z++)
                for (int y = 0; y < 16; y++)
                    for (int x = 0; x < 16; x++) {
                        const ivec3 v = lo + ivec3(x, y, z);
                        if (dist2(v, c) <= r * r) cells[size_t(x + 16 * (y + 16 * z))] = uint16_t((v.x + 2 * v.y + 3 * v.z) % 5 + 10 + 1);
                    }
        });
    }
    void cpuSparks(utils::TileTable& t, uint32_t count, uint32_t size, uint32_t seed) {
        struct E { uint32_t order; utils::TileEdit edit; };
        std::vector<E> list;
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t h = hash(i * 3u + seed);
            const ivec3 v(int(h % size), int((h / size) % size), int(hash(h) % size));
            const uint32_t value = (h >> 24u) % 4u == 0u ? 0u : (hash(h + 7u) % 200u) + 1u;
            const uint32_t key = hash(i + 99u) % 8u;
            list.push_back({(key << 9u) | value, {v, value != 0, uint8_t(value ? value - 1 : 0)}});
        }
        std::stable_sort(list.begin(), list.end(), [](const E& a, const E& b) { return a.order < b.order; });
        std::vector<utils::TileEdit> edits;
        for (const E& e : list) edits.push_back(e.edit);
        utils::applyTileEdits(t, edits);
    }
    void cpuFill(utils::TileTable& t, ivec3 lo, ivec3 size, uint8_t slot) {
        std::vector<utils::TileBlockOp> ops;
        for (int z = 0; z < size.z; z++)
            for (int y = 0; y < size.y; y++)
                for (int x = 0; x < size.x; x++) {
                    const ivec3 b = lo + ivec3(x, y, z);
                    if ((b.x + b.y + b.z) % 3 != 0) ops.push_back({b, utils::TileBlockOp::FillEmpty, slot});
                }
        utils::editTileBlocks(t, ops, [](ivec3, utils::TileBlockCells&) {});
    }
    void cpuClear(utils::TileTable& t, ivec3 lo, ivec3 size) {
        std::vector<ivec3> blocks;
        for (int z = 0; z < size.z; z++)
            for (int y = 0; y < size.y; y++)
                for (int x = 0; x < size.x; x++) blocks.push_back(lo + ivec3(x, y, z));
        utils::editTileBlocks(t, blocks, [&](ivec3 b, utils::TileBlockCells& cells) {
            if ((b.x & 1) == 0) { cells.fill(0); return; }
            for (int z = 0; z < 16; z++)
                for (int y = 0; y < 8; y++)
                    for (int x = 0; x < 16; x++) cells[size_t(x + 16 * (y + 16 * z))] = 0;
        });
    }
}

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "edit";
    graphics::RenderInstance ri;
    if (!ri.initializeHeadless(64, 64)) return 2;
    if (argc > 2 && std::strcmp(argv[2], "--bench") == 0) return bench(dir);
    int failures = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("%s: %s\n", ok ? "ok" : "FAIL", what.c_str());
        if (!ok) failures++;
    };

    projv::Scene scene;
    buildScene(scene);
    utils::TileTable cpu = utils::blobTiles(scene.geometryPool[0]);
    graphics::GpuEditSettings settings;
    settings.leafCapacity = 400000;
    settings.byteCapacity = 24u << 20;   // room for frame 1's bound (G11), so nothing grows before the checks
    settings.cellBlocks = 2048;
    graphics::GpuEditable edit(scene, 0, settings);
    graphics::ComputeJob sphereClassify(dir + "/sphere_classify.spv"), sphereCells(dir + "/sphere_cells.spv"),
        clearClassify(dir + "/clear_classify.spv"), clearCells(dir + "/clear_cells.spv"), sparks(dir + "/sparks.spv"),
        fillClassify(dir + "/fill_classify.spv");
    check(edit.valid() && sphereClassify.valid() && sphereCells.valid() && clearClassify.valid() && clearCells.valid() && sparks.valid() && fillClassify.valid(),
          "the chunk and the jobs are made");
    if (failures) return 1;
    projv::GPUData gpuData = graphics::createTexturesForScene(scene);
    for (int i = 0; i < 3; i++) {
        graphics::flushSceneUpdates(scene, gpuData);
        gpu::frame();
    }

    auto compareTable = [&](projv::Scene& scene, projv::GPUData& gpuData, graphics::GpuEditable& edit, const graphics::GpuTileTable& t, const graphics::GpuEditStatus& s,
                            const utils::TileTable& want, const std::string& what) {
        const auto texels = gpu::readback(t.table, 0, want.texels.size() * 4);
        const auto bytes = gpu::readback(t.bytes, 0, (want.materials.size() + 3) / 4 * 4);
        for (int i = 0; i < 16 && !(texels.ready() && bytes.ready() && edit.settled()); i++) {
            gpu::frame();
            edit.finish(scene, gpuData);
        }
        if (!texels.get() || !bytes.get()) { check(false, what + ": read back"); return; }
        const size_t leaves = want.texels.size() / 4 - want.leafStart;
        check(s.sizes.leaves == leaves && s.sizes.bytes == want.materials.size() && !s.sizes.overflowed && !s.outOfCells &&
                  !s.outOfEdits && !s.outOfMaps,
              what + ": " + std::to_string(s.sizes.leaves) + " leaves, " + std::to_string(s.sizes.bytes) + " bytes; the CPU's " +
                  std::to_string(leaves) + ", " + std::to_string(want.materials.size()) + (s.outOfCells ? " (out of cells)" : "") +
                  (s.outOfEdits ? " (out of edits)" : "") + (s.outOfMaps ? " (out of maps)" : ""));
        size_t differ = 0, first = SIZE_MAX;
        for (size_t i = 0; i < want.texels.size(); i++) {
            uint32_t w;
            std::memcpy(&w, texels.get()->data() + i * 4, 4);
            if (w != want.texels[i]) { differ++; if (first == SIZE_MAX) first = i; }
        }
        check(differ == 0, what + ": the table is the CPU's (" + std::to_string(differ) + " words differ" +
                               (differ ? ", the first " + std::to_string(first) + ", leaves from " + std::to_string(want.leafStart * 4) : "") + ")");
        size_t bytesDiffer = 0;
        for (size_t i = 0; i < want.materials.size(); i++) bytesDiffer += (*bytes.get())[i] != want.materials[i];
        check(bytesDiffer == 0, what + ": the material bytes are the CPU's (" + std::to_string(bytesDiffer) + " differ)");
    };
    // The pool's range, read where the renderers read it: the shown table (the pool is never sent a GPU-edited blob's
    // voxels from the CPU, so this is the GpuEditable's copy, through growth and moves).
    graphics::ComputeJob poolRead(dir + "/pool_read.spv");
    auto comparePool = [&](projv::Scene& scene, projv::GPUData& gpuData, graphics::GpuEditable& edit, const utils::TileTable& want,
                           const std::string& what) {
        for (int i = 0; i < 4; i++) {   // the last copy in
            graphics::flushSceneUpdates(scene, gpuData);
            edit.finish(scene, gpuData);
            gpu::frame();
        }
        const projv::GPUBlobRange& r = gpuData.blobRanges[size_t(edit.blob())];
        const uint32_t texelCount = uint32_t(want.texels.size() / 4), byteCount = uint32_t(want.materials.size());
        gpu::StorageBuffer texels = gpu::createStorageBuffer(size_t(texelCount) * 16, "pool texels");
        gpu::StorageBuffer bytes = gpu::createStorageBuffer(size_t(byteCount) * 4 + 4, "pool bytes");
        poolRead.buffer(0, texels).buffer(1, bytes).scene(&gpuData)
            .uniform("poolRead", {float(r.geomTexelOffset >> 16), float(r.geomTexelOffset & 0xFFFFu), float(texelCount), float(byteCount)})
            .uniform("poolRead2", {float(r.matTexelOffset >> 16), float(r.matTexelOffset & 0xFFFFu), 0.0f, 0.0f})
            .run({int(std::min<uint32_t>(std::max(texelCount, byteCount), 4096u * 64u)), 1, 1}, graphics::ComputeWhen::AfterViews);
        const auto gotTexels = gpu::readback(texels, 0, size_t(texelCount) * 16);
        const auto gotBytes = gpu::readback(bytes, 0, size_t(byteCount) * 4);
        for (int i = 0; i < 10 && !(gotTexels.ready() && gotBytes.ready()); i++) gpu::frame();
        size_t differ = 0;
        if (gotTexels.get() && gotBytes.get()) {
            differ += std::memcmp(gotTexels.get()->data(), want.texels.data(), want.texels.size() * 4) != 0;
            for (size_t i = 0; i < byteCount; i++) {
                uint32_t w;
                std::memcpy(&w, gotBytes.get()->data() + i * 4, 4);
                differ += w != want.materials[i];
            }
        }
        check(gotTexels.get() && gotBytes.get() && differ == 0 && !scene.geometryPool[size_t(edit.blob())].dirty,
              what + ": the pool holds the shown table (" + std::to_string(differ) + " differ)");
        gpu::destroy(texels);
        gpu::destroy(bytes);
    };
    auto compare = [&](const utils::TileTable& want, const std::string& what) {
        compareTable(scene, gpuData, edit, edit.table(), edit.status(), want, what);
    };
    auto compareKept = [&](const utils::TileTable& want, const std::string& what) {
        compareTable(scene, gpuData, edit, edit.keptTable(), edit.keptStatus(), want, what);
    };
    utils::TileTable kept = cpu;   // the CPU with only the written-back stages

    // Frame 1: a sphere, then sparks.
    const ivec3 centre(100, 120, 90);
    const int radius = 70;
    for (graphics::ComputeJob* j : {&sphereClassify, &sphereCells})
        j->uniform("sphere", {float(centre.x), float(centre.y), float(centre.z), float(radius)});
    sphereClassify.uniform("sphereSlot", {7.0f, 0.0f, 0.0f, 0.0f});
    const uint32_t sparkCount = 50000, sparkSize = 64, seed = 5;
    sparks.uniform("sparks", {float(sparkCount), float(sparkSize), float(seed), 0.0f});
    graphics::flushSceneUpdates(scene, gpuData);
    edit.editBlocks(sphereClassify, ivec3(0), ivec3(16), sphereCells);
    edit.editVoxels(sparks, ivec3(int(sparkCount), 1, 1), false);
    check(edit.finish(scene, gpuData), "frame 1: encoded and published");
    cpuSphere(cpu, centre, radius, 7);
    cpuSparks(cpu, sparkCount, sparkSize, seed);
    cpuSphere(kept, centre, radius, 7);
    compare(utils::tileTableOverCube(cpu, RESOLUTION), "frame 1, shown (a sphere, then 50,000 voxel edits)");
    compareKept(utils::tileTableOverCube(kept, RESOLUTION), "frame 1, kept (the sphere alone)");
    check(edit.split(), "frame 1 split the kept table off the shown one, mid-frame");

    // Frame 2: a box cleared, whole blocks and half blocks; then, in the same frame, a larger box's blocks filled
    // (FillEmpty): cleared ones become solid, half-cleared ones whole, the sphere's surface closed, solid ones kept.
    const ivec3 lo(2, 3, 1), size(9, 5, 7);
    const ivec3 fillLo(0, 1, 0), fillSize(12, 9, 10);
    fillClassify.uniform("fillSlot", {42.0f, 0.0f, 0.0f, 0.0f});
    graphics::flushSceneUpdates(scene, gpuData);
    edit.editBlocks(clearClassify, lo, size, clearCells);
    edit.editBlocks(fillClassify, fillLo, fillSize, clearCells);   // (no block of it reaches the cells job)
    check(edit.finish(scene, gpuData), "frame 2: encoded and published");
    for (utils::TileTable* t : {&cpu, &kept}) {
        cpuClear(*t, lo, size);
        cpuFill(*t, fillLo, fillSize, 42);
    }
    compare(utils::tileTableOverCube(cpu, RESOLUTION), "frame 2, shown (a box cleared, then a box's empty voxels filled)");
    compareKept(utils::tileTableOverCube(kept, RESOLUTION), "frame 2, kept");

    // Frame 3: the CPU's edits (applyEdits), in order, many on one voxel: both tables, as applyTileEdits.
    {
        std::vector<utils::TileEdit> edits;
        std::mt19937 r(11);
        for (int i = 0; i < 20000; i++) {
            const ivec3 v(40 + int(r() % 48u), 60 + int(r() % 48u), 30 + int(r() % 48u));
            edits.push_back({v, r() % 4u != 0u, uint8_t(r() % 256u)});
        }
        graphics::flushSceneUpdates(scene, gpuData);
        edit.applyEdits(edits);
        check(edit.finish(scene, gpuData), "frame 3: encoded and published");
        utils::applyTileEdits(cpu, edits);
        utils::applyTileEdits(kept, edits);
        compare(utils::tileTableOverCube(cpu, RESOLUTION), "frame 3, shown (20,000 CPU edits)");
        compareKept(utils::tileTableOverCube(kept, RESOLUTION), "frame 3, kept");
    }

    comparePool(scene, gpuData, edit, utils::tileTableOverCube(cpu, RESOLUTION), "frame 3");

    // The blob: the kept table read back (G12), once the last readback has landed.
    for (int i = 0; i < 16 && !edit.settled(); i++) {
        graphics::flushSceneUpdates(scene, gpuData);
        edit.finish(scene, gpuData);
        gpu::frame();
    }
    edit.finish(scene, gpuData);
    {
        const utils::TileTable want = utils::tileTableOverCube(kept, RESOLUTION);
        const utils::TileTable& blob = utils::blobTiles(scene.geometryPool[0]);
        bool same = blob.texels.size() >= want.texels.size() && blob.materials.size() >= want.materials.size() &&
                    std::equal(want.texels.begin(), want.texels.end(), blob.texels.begin()) &&
                    std::equal(want.materials.begin(), want.materials.end(), blob.materials.begin());
        if (!same) {
            size_t i = 0;
            while (i < want.texels.size() && i < blob.texels.size() && want.texels[i] == blob.texels[i]) i++;
            size_t m = 0;
            while (m < want.materials.size() && m < blob.materials.size() && want.materials[m] == blob.materials[m]) m++;
            std::printf("  blob: %zu words (want %zu), first differing %zu; %zu bytes (want %zu), first differing %zu\n",
                        blob.texels.size(), want.texels.size(), i, blob.materials.size(), want.materials.size(), m);
        }
        int voxelsDiffer = 0;
        for (int i = 0; i < 20000; i++) {
            const ivec3 v(int(hash(uint32_t(i)) % RESOLUTION), int(hash(uint32_t(i) + 1u) % RESOLUTION), int(hash(uint32_t(i) + 2u) % RESOLUTION));
            uint8_t a = 0, b = 0;
            const bool sa = utils::tileTableVoxel(blob, v, &a), sb = utils::tileTableVoxel(kept, v, &b);
            voxelsDiffer += sa != sb || (sa && a != b);
        }
        check(edit.writeBacks() >= 3 && same && voxelsDiffer == 0,
              "the blob holds the kept table (" + std::to_string(edit.writeBacks()) + " written back; of 20,000 voxels sampled, " +
                  std::to_string(voxelsDiffer) + " differ from the CPU's)");
    }

    // Growth: a 256^3 chunk from empty, 256 mixed blocks a frame, its room for a few frames of that.
    {
        projv::Scene grown;
        buildScene(grown);
        utils::setBlobTiles(grown.geometryPool[0], utils::TileTable{});
        utils::TileTable cpuGrown;
        cpuGrown.resolution = RESOLUTION;
        graphics::GpuEditSettings tight;
        tight.leafCapacity = 1;
        tight.byteCapacity = 16;
        tight.cellBlocks = 1024;   // four frames of blocks: room for a hold (G11)
        tight.editMaps = 4;
        tight.voxelEdits = 1024;
        graphics::GpuEditable g(grown, 0, tight);
        graphics::ComputeJob allCells(dir + "/all_cells.spv"), noise(dir + "/noise_cells.spv");
        projv::GPUData grownData = graphics::createTexturesForScene(grown);
        for (int i = 0; i < 3; i++) {
            graphics::flushSceneUpdates(grown, grownData);
            gpu::frame();
        }
        std::mt19937 r(3);
        const int frames = 24;
        for (int f = 0; f < frames; f++) {
            std::vector<ivec3> blocks;
            while (blocks.size() < 256) {
                const ivec3 b(int(r() % 16u), int(r() % 16u), int(r() % 16u));
                if (std::find(blocks.begin(), blocks.end(), b) == blocks.end()) blocks.push_back(b);
            }
            graphics::flushSceneUpdates(grown, grownData);
            noise.uniform("noise", {float(f), 0.0f, 0.0f, 0.0f});
            g.editBlocks(allCells, blocks, noise, true);   // written back: the released blob is these edits
            g.finish(grown, grownData);
            gpu::frame();
            utils::editTileBlocks(cpuGrown, blocks, [&](ivec3 b, utils::TileBlockCells& cells) {
                for (int z = 0; z < 16; z++)
                    for (int y = 0; y < 16; y++)
                        for (int x = 0; x < 16; x++) {
                            const ivec3 v = b * 16 + ivec3(x, y, z);
                            const uint32_t h = hash(uint32_t(v.x) + 1024u * (uint32_t(v.y) + 1024u * uint32_t(v.z)) + uint32_t(f) * 0x9E3779B9u);
                            cells[size_t(x + 16 * (y + 16 * z))] = uint16_t(h % 3u == 0u ? 0u : (h >> 8u) % 6u + 1u);
                        }
            });
        }
        compareTable(grown, grownData, g, g.table(), g.status(), utils::tileTableOverCube(cpuGrown, RESOLUTION),
                     std::to_string(frames) + " frames of 256 blocks from empty");
        check(g.grown() > 0, "the room grew " + std::to_string(g.grown()) + " times");
        check(!g.split(), "every stage written back: one table");
        comparePool(grown, grownData, g, utils::tileTableOverCube(cpuGrown, RESOLUTION), "grown");
        // Released: the blob trimmed to its table, uploaded from the CPU.
        for (int i = 0; i < 16 && !g.settled(); i++) {
            graphics::flushSceneUpdates(grown, grownData);
            g.finish(grown, grownData);
            gpu::frame();
        }
        const bool released = g.release(grown);
        const utils::TileTable& after = utils::blobTiles(grown.geometryPool[0]);
        const utils::TileTable wantGrown = utils::tileTableOverCube(cpuGrown, RESOLUTION);
        check(released && !g.valid() && !grown.geometryPool[0].gpuEdited && after.texels == wantGrown.texels &&
                  after.materials == wantGrown.materials,
              "released: the blob is the CPU's table, unpadded");
        allCells.destroy();
        noise.destroy();
        g.destroy();
        graphics::destroyGPUData(grownData);
    }

    // A blob two chunks share: GPU-edited, the chunk gets a copy of its own (as a CPU edit forks it), and the other
    // keeps it as it was.
    {
        projv::Scene shared;
        buildScene(shared);
        projv::Chunk twin = shared.chunks[0];
        twin.header.chunkID = 2;
        shared.chunks.push_back(twin);
        shared.geometryPool[size_t(twin.geometryPoolIndex)].refCount++;
        const int32_t was = twin.geometryPoolIndex;
        const utils::TileTable before = utils::blobTiles(shared.geometryPool[size_t(was)]);
        utils::TileTable want = before;
        graphics::GpuEditable s(shared, 1, settings);
        projv::GPUData sharedData = graphics::createTexturesForScene(shared);
        graphics::flushSceneUpdates(shared, sharedData);
        s.editBlocks(clearClassify, lo, size, clearCells);
        s.finish(shared, sharedData);
        for (int i = 0; i < 16 && !s.settled(); i++) {
            graphics::flushSceneUpdates(shared, sharedData);
            s.finish(shared, sharedData);
            gpu::frame();
        }
        s.finish(shared, sharedData);
        cpuClear(want, lo, size);
        const int32_t own = shared.chunks[1].geometryPoolIndex;
        const utils::TileTable wantCube = utils::tileTableOverCube(want, RESOLUTION);
        const utils::TileTable& got = utils::blobTiles(shared.geometryPool[size_t(own)]);
        const utils::TileTable& other = utils::blobTiles(shared.geometryPool[size_t(was)]);
        check(s.valid() && own != was && shared.chunks[0].geometryPoolIndex == was && shared.geometryPool[size_t(was)].refCount == 1 &&
                  shared.geometryPool[size_t(own)].refCount == 1 && !shared.geometryPool[size_t(was)].gpuEdited,
              "a shared blob forked: the edited chunk has its own, the other keeps it");
        check(other.texels == before.texels && other.materials == before.materials &&
                  std::equal(wantCube.texels.begin(), wantCube.texels.end(), got.texels.begin()) &&
                  std::equal(wantCube.materials.begin(), wantCube.materials.end(), got.materials.begin()),
              "the edit written back to the fork, the other chunk's blob untouched");
        s.destroy();
        graphics::destroyGPUData(sharedData);
    }

    // RT-core queries see what the GPU shows: a sphere added, never written back, and rays cast at it with the RT cores
    // and without (the GPU's own bottom level, a box a block, against the software walk): the same hits.
    if (gpu::caps().rayQuery) {
        projv::Scene seen;
        buildScene(seen);
        graphics::GpuEditable r(seen, 0, settings);
        graphics::ComputeJob rays(dir + "/ray_hits.spv"), raysRT(dir + "/ray_hits.spv");
        projv::GPUData seenData = graphics::createTexturesForScene(seen);
        constexpr int N = 96;
        const gpu::StorageBuffer soft = gpu::createStorageBuffer(N * N * 16, "ray hits"), hard = gpu::createStorageBuffer(N * N * 16, "ray hits RT");
        rays.scene(&seenData).buffer(0, soft).uniform("rayGrid", {float(N), 0.0f, 0.0f, 0.0f});
        raysRT.scene(&seenData).buffer(0, hard).uniform("rayGrid", {float(N), 1.0f, 0.0f, 0.0f});
        // A sphere above the chunk's middle, shown only: none of it in the CPU's table.
        const ivec3 c(128, 200, 128);
        for (graphics::ComputeJob* j : {&sphereClassify, &sphereCells}) j->uniform("sphere", {float(c.x), float(c.y), float(c.z), 40.0f});
        std::vector<uint8_t> a, b;
        for (int f = 0; f < 3; f++) {
            graphics::flushSceneUpdates(seen, seenData);
            if (f == 0) r.editBlocks(sphereClassify, ivec3(0), ivec3(16), sphereCells, false);
            r.finish(seen, seenData);
            if (f == 2) {
                rays.run(ivec3(N * N, 1, 1), graphics::ComputeWhen::AfterViews);
                raysRT.run(ivec3(N * N, 1, 1), graphics::ComputeWhen::AfterViews);
            }
            gpu::frame();
        }
        gpu::Pending<std::vector<uint8_t>> pa = gpu::readback(soft, 0, N * N * 16), pb = gpu::readback(hard, 0, N * N * 16);
        for (int i = 0; i < 16 && !(pa.ready() && pb.ready()); i++) gpu::frame();
        int hits = 0, differ = 0, onSphere = 0, missed = 0, extra = 0;
        float farthest = 0.0f;
        if (pa.ready() && pb.ready()) {
            const float* x = reinterpret_cast<const float*>(pa.get()->data());
            const float* y = reinterpret_cast<const float*>(pb.get()->data());
            for (int i = 0; i < N * N; i++) {
                const float* u = x + i * 4;
                const float* v = y + i * 4;
                hits += u[2] > 0.5f;
                onSphere += u[2] > 0.5f && u[0] < 20.0f - (float(c.y) + 30.0f) * 16.0f / 256.0f;   // stopped above the table
                differ += u[2] != v[2] || (u[2] > 0.5f && (std::fabs(u[0] - v[0]) > 1e-3f || u[1] != v[1]));
                missed += u[2] > 0.5f && v[2] < 0.5f;
                extra += u[2] < 0.5f && v[2] > 0.5f;
                if (u[2] > 0.5f && v[2] > 0.5f) farthest = std::max(farthest, std::fabs(u[0] - v[0]));
            }
        }
        check(pa.ready() && pb.ready() && hits > 0 && onSphere > 0 && differ == 0,
              "RT-core queries see a shown-only GPU edit: " + std::to_string(differ) + " of " + std::to_string(N * N) + " rays differ from the software walk (" +
                  std::to_string(hits) + " hit, " + std::to_string(onSphere) + " on the sphere; " + std::to_string(missed) + " missed, " +
                  std::to_string(extra) + " found nothing there, distances apart by " + std::to_string(farthest) + " at most)");
        for (graphics::ComputeJob* j : {&sphereClassify, &sphereCells})   // as the cases after this one have them
            j->uniform("sphere", {float(centre.x), float(centre.y), float(centre.z), float(radius)});
        r.destroy();
        rays.destroy();
        raysRT.destroy();
        gpu::destroy(soft);
        gpu::destroy(hard);
        graphics::destroyGPUData(seenData);
    } else {
        std::printf("skip: RT-core queries (the device has no ray queries)\n");
    }

    // Shown only first, then written back: the kept table is the chunk's own as it was made (made from it then).
    {
        projv::Scene later;
        buildScene(later);
        utils::TileTable laterShown = utils::blobTiles(later.geometryPool[0]), laterKept = laterShown;
        graphics::GpuEditable k(later, 0, settings);
        projv::GPUData laterData = graphics::createTexturesForScene(later);
        for (int i = 0; i < 3; i++) {
            graphics::flushSceneUpdates(later, laterData);
            gpu::frame();
        }
        graphics::flushSceneUpdates(later, laterData);
        k.editBlocks(clearClassify, lo, size, clearCells, false);
        k.finish(later, laterData);
        gpu::frame();
        const bool oneBefore = !k.split();
        graphics::flushSceneUpdates(later, laterData);
        k.editBlocks(sphereClassify, ivec3(0), ivec3(16), sphereCells, true);
        k.finish(later, laterData);
        gpu::frame();
        cpuClear(laterShown, lo, size);
        cpuSphere(laterShown, centre, radius, 7);
        cpuSphere(laterKept, centre, radius, 7);
        check(oneBefore && k.split(), "shown only, then written back: split at the first written back");
        compareTable(later, laterData, k, k.table(), k.status(), utils::tileTableOverCube(laterShown, RESOLUTION), "later, shown");
        compareTable(later, laterData, k, k.keptTable(), k.keptStatus(), utils::tileTableOverCube(laterKept, RESOLUTION), "later, kept");
        k.destroy();
        graphics::destroyGPUData(laterData);
    }

    poolRead.destroy();
    sphereClassify.destroy();
    sphereCells.destroy();
    clearClassify.destroy();
    clearCells.destroy();
    sparks.destroy();
    edit.destroy();
    graphics::destroyGPUData(gpuData);
    gpu::frame();
    std::printf(failures == 0 ? "PASS\n" : "FAIL: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
