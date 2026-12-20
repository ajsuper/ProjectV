// projv_gpu_tile_encode: the GPU's tile encoder against the CPU's (docs/plans/gpu-compute.md, E1, G9). A table of
// every kind of block -- empty, solid, full bricks of one slot and of several, partial bricks uniform and mixed --
// re-encoded on the GPU must give the bytes utils::tileTableOverCube gives; with blocks edited from cells, the bytes
// editTileBlocks gives; and re-encoded again, the same. Every byte of the index levels, the leaves and the materials.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "graphics/gpu/gpu.h"
#include "graphics/gpu_tiles.h"
#include "graphics/render_instance.h"
#include "utils/tile_table.h"

namespace {
    namespace gpu = projv::gpu;
    namespace graphics = projv::graphics;
    namespace utils = projv::utils;
    using projv::core::ivec3;

    template <typename T>
    const T* waitFor(const gpu::Pending<T>& p) {
        for (int i = 0; i < 10 && !p.ready() && !p.failed(); i++) gpu::frame();
        return p.get();
    }

    // A block of a random kind. Cells: 0 empty, slot + 1.
    void randomBlock(std::mt19937& rng, utils::TileBlockCells& cells) {
        auto pick = [&](int n) { return int(rng() % uint32_t(n)); };
        cells.fill(0);
        for (int brick = 0; brick < 64; brick++) {
            const ivec3 b(brick & 3, (brick >> 2) & 3, brick >> 4);
            const int kind = pick(6);
            const uint16_t slot = uint16_t(1 + pick(4) * 63);   // slots 0, 63, 126, 189 (+1)
            for (int v = 0; v < 64; v++) {
                const ivec3 p = b * 4 + ivec3(v & 3, (v >> 2) & 3, v >> 4);
                uint16_t c = 0;
                switch (kind) {
                    case 0: c = 0; break;                                            // empty
                    case 1: c = slot; break;                                         // full, one slot
                    case 2: c = uint16_t(1 + pick(3)); break;                        // full, mixed
                    case 3: c = pick(3) == 0 ? slot : 0; break;                      // partial, uniform
                    case 4: c = pick(2) ? uint16_t(1 + pick(256)) : 0; break;        // partial, mixed (slot 255 too)
                    default: c = v == 0 ? 256 : 0; break;                            // one voxel, slot 255
                }
                cells[size_t(p.x + 16 * (p.y + 16 * p.z))] = c;
            }
        }
    }
}

int main() {
    graphics::RenderInstance ri;
    if (!ri.initializeHeadless(64, 64)) return 2;
    int failures = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("%s: %s\n", ok ? "ok" : "FAIL", what.c_str());
        if (!ok) failures++;
    };

    const uint32_t resolution = 256;   // 16^3 blocks, 4^3 regions
    const int blocks = int(resolution / 16);
    std::mt19937 rng(1234);
    utils::TileTableBuilder builder(resolution);
    std::vector<ivec3> filled;
    for (int z = 0; z < blocks; z++)
        for (int y = 0; y < blocks; y++)
            for (int x = 0; x < blocks; x++) {
                const int kind = int(rng() % 8u);
                if (kind == 0) { builder.addSolid(ivec3(x, y, z), uint8_t(rng() % 3u)); filled.push_back({x, y, z}); }
                else if (kind <= 3) {
                    utils::TileBlockCells cells;
                    randomBlock(rng, cells);
                    builder.add(ivec3(x, y, z), cells);
                    filled.push_back({x, y, z});
                }
            }
    utils::TileTable cpu = builder.finish();
    cpu.resolution = resolution;

    const uint32_t leafCapacity = uint32_t(blocks * blocks * blocks) * 64, byteCapacity = leafCapacity * 64;
    graphics::GpuTileTable a = graphics::createGpuTileTable(cpu, resolution, leafCapacity, byteCapacity);
    graphics::GpuTileTable b = graphics::createGpuTileTable({}, resolution, leafCapacity, byteCapacity);
    graphics::GpuTileEncoder encoder(resolution, 64);
    check(a.valid() && b.valid() && encoder.valid(), "the tables and the encoder are made");
    if (failures) return 1;

    // `got` (the GPU's `table`, after an encode) against `want` (the CPU's, over the cube).
    auto compareWith = [&](const graphics::GpuTileEncoder& enc, const graphics::GpuTileTable& table, const utils::TileTable& want,
                           const std::string& what) {
        const auto sizes = enc.readSizes();
        const auto texels = gpu::readback(table.table, 0, want.texels.size() * 4);
        const auto bytes = gpu::readback(table.bytes, 0, (want.materials.size() + 3) / 4 * 4);
        const auto* s = waitFor(sizes);
        const auto* t = waitFor(texels);
        const auto* m = waitFor(bytes);
        if (!s || !t || !m) { check(false, what + ": read back"); return; }
        const graphics::GpuTileSizes got = graphics::GpuTileEncoder::sizes(*s);
        const size_t wantLeaves = want.texels.size() / 4 - want.leafStart;
        check(got.leaves == wantLeaves && got.bytes == want.materials.size() && !got.overflowed,
              what + ": " + std::to_string(got.leaves) + " leaves and " + std::to_string(got.bytes) + " bytes, the CPU's " +
                  std::to_string(wantLeaves) + " and " + std::to_string(want.materials.size()));
        size_t first = SIZE_MAX, differ = 0;
        for (size_t i = 0; i < want.texels.size(); i++) {
            uint32_t w;
            std::memcpy(&w, t->data() + i * 4, 4);
            if (w != want.texels[i]) { differ++; if (first == SIZE_MAX) first = i; }
        }
        check(differ == 0, what + ": the table's words are the CPU's (" + std::to_string(differ) + " of " +
                               std::to_string(want.texels.size()) + " differ" +
                               (differ ? ", the first word " + std::to_string(first) + " of leafStart " + std::to_string(want.leafStart * 4) : "") + ")");
        size_t bytesDiffer = 0;
        for (size_t i = 0; i < want.materials.size(); i++) bytesDiffer += (*m)[i] != want.materials[i];
        check(bytesDiffer == 0, what + ": the material bytes are the CPU's (" + std::to_string(bytesDiffer) + " differ)");
    };
    auto compare = [&](const graphics::GpuTileTable& table, const utils::TileTable& want, const std::string& what) {
        compareWith(encoder, table, want, what);
    };

    // 1. Re-encoded as it is.
    const utils::TileTable cube = utils::tileTableOverCube(cpu, resolution);
    check(cube.fullBlocks > 0 && cube.fullBricks > 0 && cube.partialBricks > 0, "the table has solid blocks, full bricks and leaves");
    encoder.encode(a, b);
    gpu::frame();
    compare(b, cube, "re-encoded");

    // 2. Blocks edited from cells: some that held voxels, some empty, some cleared, some made solid.
    std::vector<std::pair<ivec3, utils::TileBlockCells>> edits;
    for (int i = 0; i < 40; i++) {
        const ivec3 at = i % 2 == 0 ? filled[rng() % filled.size()] : ivec3(int(rng() % 16u), int(rng() % 16u), int(rng() % 16u));
        bool seen = false;
        for (const auto& e : edits) seen |= e.first == at;
        if (seen) continue;
        utils::TileBlockCells cells;
        if (i % 7 == 3) cells.fill(0);
        else if (i % 7 == 5) cells.fill(3);
        else randomBlock(rng, cells);
        edits.push_back({at, cells});
    }
    utils::TileTable edited = cpu;
    std::vector<ivec3> list;
    for (const auto& e : edits) list.push_back(e.first);
    utils::editTileBlocks(edited, list, [&](ivec3 block, utils::TileBlockCells& cells) {
        for (const auto& e : edits)
            if (e.first == block) cells = e.second;
    });
    const utils::TileTable editedCube = utils::tileTableOverCube(edited, resolution);
    encoder.setEditedBlocks(edits);
    encoder.encode(a, b);
    gpu::frame();
    compare(b, editedCube, std::to_string(edits.size()) + " blocks edited");

    // 3. And that, re-encoded with no edits.
    encoder.setEditedBlocks({});
    encoder.encode(b, a);
    gpu::frame();
    compare(a, editedCube, "the edited table re-encoded");

    // The cost, a 1024^3 cube (262,144 blocks) a sixth full of the same blocks.
    {
        utils::TileTableBuilder big(1024);
        std::mt19937 r2(99);
        for (int z = 0; z < 64; z++)
            for (int y = 0; y < 64; y++)
                for (int x = 0; x < 64; x++) {
                    if (r2() % 6u != 0u) continue;
                    utils::TileBlockCells cells;
                    randomBlock(r2, cells);
                    big.add(ivec3(x, y, z), cells);
                }
        utils::TileTable t = big.finish();
        t.resolution = 1024;
        const size_t leaves = t.texels.size() / 4 - t.leafStart;
        graphics::GpuTileTable x = graphics::createGpuTileTable(t, 1024, uint32_t(leaves * 2), uint32_t(t.materials.size() * 2));
        graphics::GpuTileTable y = graphics::createGpuTileTable({}, 1024, uint32_t(leaves * 2), uint32_t(t.materials.size() * 2));
        graphics::GpuTileEncoder e(1024, 1);
        gpu::setViewName(gpu::COMPUTE_BEFORE, "encode");
        gpu::setProfiling(true);
        double ms = 0.0;
        for (int i = 0; i < 4; i++) {
            e.encode(x, y);
            gpu::frame();
            ms = 0.0;
            for (const gpu::PassTime& p : gpu::frameStats().passes)
                if (p.view == gpu::COMPUTE_BEFORE) ms += p.gpuMs;
        }
        std::printf("a 1024^3 cube, %zu leaves, %zu bytes: encoded in %.3f ms on the GPU\n", leaves, t.materials.size(), ms);
        compareWith(e, y, utils::tileTableOverCube(t, 1024), "1024^3");
        destroy(x);
        destroy(y);
        e.destroy();
    }

    encoder.destroy();
    destroy(a);
    destroy(b);
    gpu::frame();
    std::printf(failures == 0 ? "PASS\n" : "FAIL: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
