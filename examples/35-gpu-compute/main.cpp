// ProjectV GPU Compute
//
// Compute jobs edit voxels on the GPU as the CPU edits them (graphics::GpuEditable; docs/plans/gpu-compute.md, E5):
// a terrain of 16x16 chunks of 256^3 (--terrain), four deep (--depth) with caves, ore and magma under it, carved and filled by a brush bigger than the CPU can edit in real
// time and written back to the CPU; over it, a shape animated in a 512^3 box of a 1024^3 chunk (--size), shown only.
// Both are tile tables, re-encoded compactly on the GPU each frame they change and drawn by the basic renderer as
// any other chunk is. No voxel is uploaded.
//
//   1. a chunk made GPU-edited, as the brush reaches it              graphics::GpuEditable(scene, chunk, settings)
//   2. a frame's edits, as stages: a classify job a block            editBlocks(classify, blocks or box, cells,
//      (clear, solid or cells), a cells job for the blocks it hands on          writeBack)
//   3. the frame's end: re-encoded, copied into the pool, read back   finish(scene, gpuData)
//   4. a chunk the brush has left goes back to the CPU                release(scene)
//
// The brush's stages are written back, so the CPU's tables (physics, saves, the pick that aims the brush) hold
// every stroke a few frames later. The animation's are not: the CPU keeps the chunk as it was made (empty).
//
// Controls: left button carves, right fills with clay; the wheel sizes the brush; A/D orbit, W/S zoom, R/F tilt;
// Space pauses the animation; N switches smooth normals; Esc quits.
//   --headless-check   no window: the animation against the shape on the CPU; strokes across chunks against the same
//                      strokes on the CPU, in the blobs after write-back and after release
//   --bench            no window: the animation as a dense box (graphics::GpuVoxels, C2) and as a table, the GPU's ms
//                      for each and the frame's render ms; the brush's GPU ms against editTileBlocks on the CPU
//
// Each second it logs the GPU's ms for the edits and for the frame, the chunks held and the bytes uploaded.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "core/application.h"
#include "core/log.h"
#include "core/math.h"
#include "core/paths.h"
#include "data_structures/camera_view.h"
#include "data_structures/gpuData.h"
#include "graphics/basic_renderer.h"
#include "graphics/compute.h"
#include "graphics/gpu_edit.h"
#include "graphics/gpu_interface.h"
#include "graphics/gpu_voxels.h"
#include "graphics/input.h"
#include "graphics/render_instance.h"
#include "graphics/scene_gpu.h"
#include "ui/ui.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/picking.h"
#include "utils/scene_query.h"
#include "utils/tile_table.h"
#include "utils/voxel_management.h"

namespace {
    using projv::core::ivec3;
    using projv::core::vec2;
    using projv::core::vec3;
    namespace graphics = projv::graphics;
    namespace gpu = projv::gpu;
    namespace utils = projv::utils;

    constexpr int CHUNK = 256;                    // a terrain chunk's voxels a side
    constexpr float VOXEL_SCALE = 1.0f / 16.0f;   // world units a voxel: a terrain chunk is 16 units
    int g_terrain = 16;                           // terrain chunks a side (--terrain, 1 to 32)
    int g_depth = 4;                              // terrain chunks deep (--depth, 1 to 8): the surface in the top one
    int g_size = 512;                             // the animation's box in voxels (--size, a multiple of 16, 64 to 1024)
    int animResolution() {                        // its chunk: the smallest power of four that holds it
        int r = 64;
        while (r < g_size) r *= 4;
        return r;
    }
    constexpr int BRUSH_MIN = 8, BRUSH_MAX = 128;   // the brush's radius, in voxels

    // ---- The terrain ----------------------------------------------------------------------------------------------

    enum Ground : uint8_t { Grass, Dirt, Rock, Sand, Snow, Clay, Slate, Ore, Magma, GROUND_COUNT };
    const char* const GROUND_NAMES[GROUND_COUNT] = {"grass", "dirt", "rock", "sand", "snow", "clay", "slate", "ore", "magma"};
    const projv::Color GROUND_COLOURS[GROUND_COUNT] = {{92, 138, 60},   {118, 86, 58},  {120, 118, 114},
                                                       {212, 194, 138}, {236, 240, 244}, {204, 108, 66},
                                                       {62, 64, 74},    {64, 190, 170},  {255, 96, 24}};

    float hash3(int x, int y, int z) {
        uint32_t h = uint32_t(x) * 0x8da6b343u ^ uint32_t(y) * 0xcb1ab31fu ^ uint32_t(z) * 0xd8163841u;
        h ^= h >> 13;
        h *= 0x5bd1e995u;
        h ^= h >> 15;
        return float(h & 0xFFFFFFu) / float(0x1000000);
    }
    float valueNoise3(float x, float y, float z) {
        const float fx0 = std::floor(x), fy0 = std::floor(y), fz0 = std::floor(z);
        const int ix = int(fx0), iy = int(fy0), iz = int(fz0);
        float fx = x - fx0, fy = y - fy0, fz = z - fz0;
        fx = fx * fx * (3.0f - 2.0f * fx);
        fy = fy * fy * (3.0f - 2.0f * fy);
        fz = fz * fz * (3.0f - 2.0f * fz);
        float v[2];
        for (int k = 0; k < 2; k++) {
            const float a = hash3(ix, iy, iz + k), b = hash3(ix + 1, iy, iz + k);
            const float c = hash3(ix, iy + 1, iz + k), d = hash3(ix + 1, iy + 1, iz + k);
            const float lower = a + (b - a) * fx, upper = c + (d - c) * fx;
            v[k] = lower + (upper - lower) * fy;
        }
        return v[0] + (v[1] - v[0]) * fz;
    }
    float hash2(int x, int z) {
        uint32_t h = uint32_t(x) * 0x8da6b343u ^ uint32_t(z) * 0xd8163841u;
        h ^= h >> 13;
        h *= 0x5bd1e995u;
        h ^= h >> 15;
        return float(h & 0xFFFFFFu) / float(0x1000000);
    }
    float valueNoise(float x, float z) {
        const float fx0 = std::floor(x), fz0 = std::floor(z);
        const int ix = int(fx0), iz = int(fz0);
        float fx = x - fx0, fz = z - fz0;
        fx = fx * fx * (3.0f - 2.0f * fx);
        fz = fz * fz * (3.0f - 2.0f * fz);
        const float a = hash2(ix, iz), b = hash2(ix + 1, iz), c = hash2(ix, iz + 1), d = hash2(ix + 1, iz + 1);
        const float lower = a + (b - a) * fx, upper = c + (d - c) * fx;
        return lower + (upper - lower) * fz;
    }
    // The ground's height at a column, in voxels; x and z in the terrain's voxels.
    float heightAt(float x, float z) {
        float n = 0.0f, amplitude = 0.5f, frequency = 1.0f / 512.0f;
        for (int o = 0; o < 5; o++) {
            n += amplitude * valueNoise(x * frequency + float(o) * 17.0f, z * frequency - float(o) * 31.0f);
            amplitude *= 0.5f;
            frequency *= 2.0f;
        }
        const float ridge = 1.0f - std::abs(2.0f * valueNoise(x / 300.0f + 50.0f, z / 300.0f) - 1.0f);
        return std::clamp(30.0f + 190.0f * n * n + 40.0f * ridge * n, 4.0f, 236.0f);
    }
    // What a voxel `depth` below the surface of a column `h` high, as steep as `slope`, is made of.
    Ground groundAt(float h, float slope, float depth) {
        if (depth > 7.0f || slope > 1.6f) return Rock;
        if (h < 48.0f) return depth < 5.0f ? Sand : Rock;
        if (h > 196.0f) return depth < 3.0f ? Snow : Rock;
        return depth < 1.5f ? Grass : Dirt;
    }

    // Under the surface, in the terrain's voxels (y from the bottom of the deepest chunk): a cave where `cave` < 0
    // (tunnels where two noises are both near their middle, and caverns), ore where `ore` > ORE_AT, slate below a wavy
    // line, magma pooled in the deepest caves, and a floor nothing digs out of.
    constexpr float ORE_AT = 0.8f;
    constexpr int MAGMA_BELOW = 56, FLOOR = 8, CAVE_ROOF = 24;   // voxels
    float caveAt(float x, float y, float z, float depth) {
        if (y < float(FLOOR)) return 1.0f;
        const float a = valueNoise3(x / 150.0f, y / 110.0f, z / 150.0f) - 0.5f;
        const float b = valueNoise3(x / 150.0f + 40.0f, y / 110.0f - 13.0f, z / 150.0f + 7.0f) - 0.5f;
        const float tunnel = a * a + b * b - 0.0045f;
        const float cavern = (0.74f - valueNoise3(x / 260.0f - 21.0f, y / 140.0f + 5.0f, z / 260.0f + 33.0f)) * 0.08f;
        return std::min(tunnel, cavern) + std::max(0.0f, float(CAVE_ROOF) - depth) * 0.002f;
    }
    float oreAt(float x, float y, float z) { return valueNoise3(x / 36.0f + 9.0f, y / 28.0f, z / 36.0f - 17.0f); }
    float slateLine(float x, float z) {
        return float((g_depth - 1) * CHUNK) - 56.0f + 72.0f * valueNoise(x / 230.0f + 3.0f, z / 230.0f - 8.0f);
    }

    // Terrain chunk (cx, cy, cz)'s table, a block at a time. The caves and ore are sampled every 4 voxels and blended
    // between, so a block whose samples are all one side is all one thing: solid, skipped (over the ground, or cave),
    // or voxel by voxel.
    utils::TileTable generateChunk(int cx, int cy, int cz, const uint8_t (&slots)[GROUND_COUNT]) {
        constexpr int B = CHUNK + 2;   // a column of border each side, for the slope
        const float base = float((g_depth - 1) * CHUNK), y0chunk = float(cy * CHUNK);
        std::vector<float> h(size_t(B) * B), slate(size_t(B) * B);
        for (int z = 0; z < B; z++)
            for (int x = 0; x < B; x++) {
                const float gx = float(cx * CHUNK + x - 1), gz = float(cz * CHUNK + z - 1);
                h[size_t(z) * B + size_t(x)] = base + heightAt(gx, gz);
                slate[size_t(z) * B + size_t(x)] = slateLine(gx, gz);
            }
        auto height = [&](int x, int z) { return h[size_t(z + 1) * B + size_t(x + 1)]; };
        auto slateAt = [&](int x, int z) { return slate[size_t(z + 1) * B + size_t(x + 1)]; };
        auto slope = [&](int x, int z) {
            return 0.5f * std::max(std::abs(height(x + 1, z) - height(x - 1, z)), std::abs(height(x, z + 1) - height(x, z - 1)));
        };
        float highestAll = 0.0f;
        for (float v : h) highestAll = std::max(highestAll, v);
        if (y0chunk >= highestAll) return utils::TileTableBuilder(CHUNK).finish();

        // The lattice: 65^3 samples, 4 voxels apart.
        constexpr int L = CHUNK / 4 + 1;
        std::vector<float> cave(size_t(L) * L * L), ore(size_t(L) * L * L);
        for (int z = 0; z < L; z++)
            for (int y = 0; y < L; y++)
                for (int x = 0; x < L; x++) {
                    const float gx = float(cx * CHUNK + 4 * x), gy = y0chunk + float(4 * y), gz = float(cz * CHUNK + 4 * z);
                    const size_t at = size_t(x + L * (y + L * z));
                    const float depth = height(std::min(4 * x, CHUNK), std::min(4 * z, CHUNK)) - gy;
                    cave[at] = depth < 0.0f ? 1.0f : caveAt(gx, gy, gz, depth);
                    ore[at] = oreAt(gx, gy, gz);
                }
        auto blend = [&](const std::vector<float>& f, int x, int y, int z) {
            const int lx = x >> 2, ly = y >> 2, lz = z >> 2;
            const float tx = float(x & 3) * 0.25f, ty = float(y & 3) * 0.25f, tz = float(z & 3) * 0.25f;
            const int nx = std::min(lx + 1, L - 1), ny = std::min(ly + 1, L - 1), nz = std::min(lz + 1, L - 1);
            auto v = [&](int a, int b, int c) { return f[size_t(a + L * (b + L * c))]; };
            const float x00 = v(lx, ly, lz) + (v(nx, ly, lz) - v(lx, ly, lz)) * tx;
            const float x10 = v(lx, ny, lz) + (v(nx, ny, lz) - v(lx, ny, lz)) * tx;
            const float x01 = v(lx, ly, nz) + (v(nx, ly, nz) - v(lx, ly, nz)) * tx;
            const float x11 = v(lx, ny, nz) + (v(nx, ny, nz) - v(lx, ny, nz)) * tx;
            const float y0 = x00 + (x10 - x00) * ty, y1 = x01 + (x11 - x01) * ty;
            return y0 + (y1 - y0) * tz;
        };

        utils::TileTableBuilder builder(CHUNK);
        utils::TileBlockCells cells;
        for (int bz = 0; bz < CHUNK / 16; bz++)
            for (int bx = 0; bx < CHUNK / 16; bx++) {
                float lowest = 1e9f, highest = -1e9f, slateLow = 1e9f, slateHigh = -1e9f;
                for (int z = 0; z < 16; z++)
                    for (int x = 0; x < 16; x++) {
                        lowest = std::min(lowest, height(bx * 16 + x, bz * 16 + z));
                        highest = std::max(highest, height(bx * 16 + x, bz * 16 + z));
                        slateLow = std::min(slateLow, slateAt(bx * 16 + x, bz * 16 + z));
                        slateHigh = std::max(slateHigh, slateAt(bx * 16 + x, bz * 16 + z));
                    }
                for (int by = 0; by < CHUNK / 16; by++) {
                    const float gy0 = y0chunk + float(by * 16);
                    if (gy0 >= highest) break;
                    float caveLow = 1e9f, caveHigh = -1e9f, oreHigh = -1e9f;
                    for (int z = 0; z <= 4; z++)
                        for (int y = 0; y <= 4; y++)
                            for (int x = 0; x <= 4; x++) {
                                const size_t at = size_t(bx * 4 + x + L * (by * 4 + y + L * (bz * 4 + z)));
                                caveLow = std::min(caveLow, cave[at]);
                                caveHigh = std::max(caveHigh, cave[at]);
                                oreHigh = std::max(oreHigh, ore[at]);
                            }
                    const bool underAll = gy0 + 16.0f <= lowest - 8.0f;   // deeper than 7 under every column
                    if (underAll && caveLow > 0.0f && oreHigh <= ORE_AT && (gy0 + 16.0f <= slateLow || gy0 >= slateHigh)) {
                        builder.addSolid({bx, by, bz}, slots[gy0 + 16.0f <= slateLow ? Slate : Rock]);
                        continue;
                    }
                    if (underAll && caveHigh < 0.0f) {   // all cave: open, or magma
                        if (gy0 + 16.0f <= float(MAGMA_BELOW)) builder.addSolid({bx, by, bz}, slots[Magma]);
                        else if (gy0 >= float(MAGMA_BELOW)) continue;
                    }
                    bool any = false;
                    for (int z = 0; z < 16; z++)
                        for (int x = 0; x < 16; x++) {
                            const int vx = bx * 16 + x, vz = bz * 16 + z;
                            const float top = height(vx, vz), steep = slope(vx, vz), slateY = slateAt(vx, vz);
                            for (int y = 0; y < 16; y++) {
                                const int vy = by * 16 + y;
                                const float centre = y0chunk + float(vy) + 0.5f, depth = top - centre;
                                uint16_t v = 0;
                                if (depth > 0.0f) {
                                    if (blend(cave, vx, vy, vz) < 0.0f) {
                                        if (centre < float(MAGMA_BELOW)) v = uint16_t(slots[Magma] + 1u);
                                    } else if (depth <= 7.0f || steep > 1.6f) {
                                        v = uint16_t(slots[groundAt(top - base, steep, depth)] + 1u);
                                    } else {
                                        const Ground g = blend(ore, vx, vy, vz) > ORE_AT ? Ore : centre < slateY ? Slate : Rock;
                                        v = uint16_t(slots[g] + 1u);
                                    }
                                }
                                any = any || v != 0;
                                cells[size_t(x + 16 * (y + 16 * z))] = v;
                            }
                        }
                    if (any) builder.add({bx, by, bz}, cells);
                }
            }
        return builder.finish();
    }

    // ---- The scene ------------------------------------------------------------------------------------------------

    struct World {
        std::vector<uint32_t> terrain;       // chunk index of terrain chunk (x, y, z): terrain[terrainIndex(x, y, z)]
        uint32_t anim = 0;                   // the animation's chunk
        int32_t dense = -1;                  // --bench: the animation as a dense box (C2), for comparison
        uint8_t ground[GROUND_COUNT] = {};   // the terrain's palette slots (the same in each of its components)
        uint8_t band0 = 0;                   // the animation's first band slot (eight, in order)
        vec3 terrainOrigin{0.0f};            // world position of terrain voxel (0, 0, 0)
        vec3 animOrigin{0.0f};
    };

    size_t terrainIndex(int cx, int cy, int cz) { return size_t(cx + g_terrain * (cz + g_terrain * cy)); }

    // A chunk of its own component, a blob of its own; its voxels set after. Returns the chunk's index.
    uint32_t addChunk(projv::Scene& scene, vec3 position, int resolution, const std::string& name) {
        const uint32_t index = uint32_t(scene.chunks.size());
        projv::Chunk chunk;
        chunk.header.chunkID = index + 1;
        chunk.header.position = position;
        chunk.header.scale = float(resolution) * VOXEL_SCALE;
        chunk.header.voxelScale = VOXEL_SCALE;
        chunk.header.resolution = uint32_t(resolution);
        chunk.alive = true;
        chunk.componentHandle = projv::ComponentHandle(scene.components.size());
        scene.components.push_back(projv::ComponentRecord{projv::ComponentKind::Chunk, index, -1, "internal/" + name, false, {}, -1});
        scene.components.back().name = name;
        auto brickMap = utils::createVoxelBrickMap(utils::computeBrickDims(uint32_t(resolution)));
        utils::brickMapSetVoxel(*brickMap, 0, 0, 0, 0);
        utils::updateChunkFromBrickMap(chunk, *brickMap);
        projv::internChunkGeometry(scene, chunk, std::move(brickMap));
        scene.chunks.push_back(std::move(chunk));
        scene.looseChunks.push_back(index);
        scene.looseChunkCount = uint32_t(scene.looseChunks.size());
        return index;
    }

    projv::GeometryBlob& blobOf(projv::Scene& scene, uint32_t chunk) {
        return scene.geometryPool[size_t(scene.chunks[chunk].geometryPoolIndex)];
    }

    // The terrain (generated on every core), the animation's chunk (empty: the GPU fills it) and, for --bench, the
    // dense box.
    World buildScene(projv::Scene& scene, bool withDense) {
        World w;
        const float half = 0.5f * float(g_terrain * CHUNK) * VOXEL_SCALE;
        w.terrainOrigin = vec3(-half, -float((g_depth - 1) * CHUNK) * VOXEL_SCALE, -half);   // the surface's chunks at y 0
        const auto t0 = std::chrono::steady_clock::now();
        for (int cy = 0; cy < g_depth; cy++)
            for (int cz = 0; cz < g_terrain; cz++)
                for (int cx = 0; cx < g_terrain; cx++) {
                    const vec3 at = w.terrainOrigin + vec3(float(cx * CHUNK), float(cy * CHUNK), float(cz * CHUNK)) * VOXEL_SCALE;
                    const uint32_t c = addChunk(scene, at, CHUNK,
                                                "terrain " + std::to_string(cx) + "," + std::to_string(cy) + "," + std::to_string(cz));
                    projv::ComponentRecord& component = scene.components[scene.chunks[c].componentHandle];
                    for (int g = 0; g < GROUND_COUNT; g++)
                        w.ground[g] = utils::internMaterial(scene, component, GROUND_NAMES[g], projv::packColor(GROUND_COLOURS[g]));
                    w.terrain.push_back(c);
                }
        std::vector<utils::TileTable> tables(w.terrain.size());
        std::vector<std::thread> workers;
        std::atomic<size_t> next{0};
        for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); t++)
            workers.emplace_back([&] {
                for (size_t i; (i = next++) < tables.size();) {
                    const int cx = int(i) % g_terrain, cz = (int(i) / g_terrain) % g_terrain, cy = int(i) / (g_terrain * g_terrain);
                    tables[i] = generateChunk(cx, cy, cz, w.ground);
                }
            });
        for (std::thread& t : workers) t.join();
        for (size_t i = 0; i < tables.size(); i++) utils::setBlobTiles(blobOf(scene, w.terrain[i]), std::move(tables[i]));
        projv::core::info("gpu_compute: {}x{}x{} terrain chunks of {}^3 generated in {:.0f} ms", g_terrain, g_depth, g_terrain, CHUNK,
                          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());

        // The animation floats over the terrain's middle, its box's floor 15 units up.
        const projv::Color bands[8] = {{250, 200, 80}, {245, 140, 60}, {225, 80, 80}, {180, 60, 130},
                                       {110, 70, 170}, {60, 100, 200}, {40, 160, 190}, {80, 210, 150}};
        const float box = float(g_size) * VOXEL_SCALE;
        w.animOrigin = vec3(-0.5f * box, 15.0f, -0.5f * box);
        auto addAnimChunk = [&](const std::string& name, std::vector<uint8_t>& slots) {
            const uint32_t c = addChunk(scene, w.animOrigin, animResolution(), name);
            projv::ComponentRecord& component = scene.components[scene.chunks[c].componentHandle];
            for (int i = 0; i < 8; i++)
                slots.push_back(utils::internMaterial(scene, component, "band " + std::to_string(i), projv::packColor(bands[i])));
            utils::TileTable empty;
            empty.resolution = uint32_t(animResolution());
            utils::setBlobTiles(blobOf(scene, c), std::move(empty));
            return c;
        };
        std::vector<uint8_t> slots;
        w.anim = addAnimChunk("animation", slots);
        w.band0 = slots[0];
        for (int i = 1; i < 8; i++)
            if (slots[size_t(i)] != uint8_t(w.band0 + i)) projv::core::error("gpu_compute: the bands' slots are not in order");
        if (withDense) {
            std::vector<uint8_t> denseSlots;
            w.dense = int32_t(addAnimChunk("animation, dense", denseSlots));
        }
        return w;
    }

    // ---- The animation (shown only) -------------------------------------------------------------------------------

    // shaders/shape.sc in C++, for --headless-check.
    float smoothMin(float a, float b, float k) {
        const float h = std::clamp(0.5f + 0.5f * (b - a) / k, 0.0f, 1.0f);
        return b + (a - b) * h - k * h * (1.0f - h);
    }
    float shape(vec3 p, float t) {   // `p` in the 128^3 frame
        const vec3 q = p - vec3(64.0f);
        const float wobble = 5.0f * std::sin(0.15f * q.x + 2.0f * t) * std::sin(0.13f * q.y - 1.5f * t) * std::sin(0.17f * q.z + t);
        float d = glm::length(q) - (34.0f + wobble);
        for (int k = 0; k < 3; k++) {
            const float a = 0.8f * t + float(k) * 2.0944f;
            const vec3 c(44.0f * std::cos(a), 18.0f * std::sin(1.3f * t + float(k)), 44.0f * std::sin(a));
            d = smoothMin(d, glm::length(q - c) - 11.0f, 10.0f);
        }
        return d;
    }

    struct Anim {
        graphics::GpuEditable edit;
        graphics::ComputeJob classify, cells;
        float time = 0.0f;
        bool paused = false;
    };

    graphics::GpuEditSettings animSettings() {
        graphics::GpuEditSettings s;
        // The blocks the shape's surface crosses (anim_classify.comp): about 3.5 times a face of its box, and a frame or
        // two more of them while an encode waits for room (G11).
        s.cellBlocks = uint32_t(5 * (g_size / 16) * (g_size / 16));
        s.voxelEdits = 0;
        s.editMaps = 1;
        s.candidates = 1;
        return s;
    }

    bool makeAnim(Anim& a, projv::Scene& scene, const World& w, const std::filesystem::path& here) {
        a.edit = graphics::GpuEditable(scene, w.anim, animSettings());
        a.classify = graphics::ComputeJob((here / "shaders" / "anim_classify.spv").string());
        a.cells = graphics::ComputeJob((here / "shaders" / "anim_cells.spv").string());
        return a.edit.valid() && a.classify.valid() && a.cells.valid();
    }

    // This frame's shape: every block of the box, as a stage not written back.
    void animate(Anim& a, const World& w) {
        for (graphics::ComputeJob* j : {&a.classify, &a.cells})
            j->uniform("animParams", {a.time, 128.0f / float(g_size), float(w.band0), 0.0f});
        a.edit.editBlocks(a.classify, ivec3(0), ivec3(g_size / 16), a.cells, false);
    }

    // ---- The brush (written back) ---------------------------------------------------------------------------------

    int dist2(ivec3 a, ivec3 b) {
        const ivec3 d = a - b;
        return d.x * d.x + d.y * d.y + d.z * d.z;
    }

    // A terrain chunk a sphere reaches, and its blocks the sphere reaches (in the chunk's blocks).
    struct Reach {
        size_t index = 0;   // into World::terrain
        ivec3 local{0};     // the centre, in the chunk's voxels
        std::vector<ivec3> blocks;
    };
    std::vector<Reach> reach(ivec3 centre, int radius) {
        std::vector<Reach> out;
        const int r2 = radius * radius;
        const ivec3 lo = centre - radius, hi = centre + radius;
        auto chunkOf = [](int v) { return v < 0 ? -1 - (-1 - v) / CHUNK : v / CHUNK; };
        for (int cy = std::max(0, chunkOf(lo.y)); cy <= std::min(g_depth - 1, chunkOf(hi.y)); cy++)
        for (int cz = std::max(0, chunkOf(lo.z)); cz <= std::min(g_terrain - 1, chunkOf(hi.z)); cz++)
            for (int cx = std::max(0, chunkOf(lo.x)); cx <= std::min(g_terrain - 1, chunkOf(hi.x)); cx++) {
                Reach r;
                r.index = terrainIndex(cx, cy, cz);
                r.local = centre - ivec3(cx * CHUNK, cy * CHUNK, cz * CHUNK);
                const ivec3 b0 = glm::clamp(ivec3(glm::floor(vec3(r.local - radius) / 16.0f)), ivec3(0), ivec3(CHUNK / 16 - 1));
                const ivec3 b1 = glm::clamp(ivec3(glm::floor(vec3(r.local + radius) / 16.0f)), ivec3(0), ivec3(CHUNK / 16 - 1));
                for (int z = b0.z; z <= b1.z; z++)
                    for (int y = b0.y; y <= b1.y; y++)
                        for (int x = b0.x; x <= b1.x; x++) {
                            const ivec3 b(x, y, z), blo = b * 16;
                            if (dist2(glm::clamp(r.local, blo, blo + 15), r.local) <= r2) r.blocks.push_back(b);
                        }
                if (!r.blocks.empty()) out.push_back(std::move(r));
            }
        return out;
    }

    struct Brush {
        graphics::ComputeJob classify, cells;
        struct Held {
            graphics::GpuEditable edit;
            int idle = 0;   // frames since a stroke reached it
        };
        std::map<size_t, Held> held;   // by World::terrain index
        int radius = 64;
        uint64_t strokes = 0;
    };

    graphics::GpuEditSettings brushSettings() {
        graphics::GpuEditSettings s;
        s.cellBlocks = 2048;   // the blocks a sphere of BRUSH_MAX crosses in one chunk, with room
        s.voxelEdits = 0;
        s.editMaps = 1;
        s.candidates = 8192;   // the blocks in a BRUSH_MAX sphere's reach: 17^3
        // Room past the chunk's own for a few of the largest strokes (a BRUSH_MAX sphere's surface is ~13,000 bricks):
        // a stroke that does not fit is held until the room grows, and the chunk drawn as it was for those frames.
        s.leafCapacity = 48 * 1024;
        s.byteCapacity = 3u << 20;
        return s;
    }

    // A stroke: a sphere in the terrain's voxels, cleared or filled with clay in every chunk it reaches, each made
    // GPU-edited as the brush gets there. Written back.
    void stroke(Brush& brush, projv::Scene& scene, const World& w, ivec3 centre, int radius, bool fill) {
        for (Reach& r : reach(centre, radius)) {
            auto it = brush.held.find(r.index);
            if (it == brush.held.end()) {
                Brush::Held h;
                h.edit = graphics::GpuEditable(scene, w.terrain[r.index], brushSettings());
                if (!h.edit.valid()) continue;
                it = brush.held.emplace(r.index, std::move(h)).first;
            }
            it->second.idle = 0;
            for (graphics::ComputeJob* j : {&brush.classify, &brush.cells}) {
                j->uniform("brush", {float(r.local.x), float(r.local.y), float(r.local.z), float(radius)});
                j->uniform("brushMode", {fill ? 1.0f : 0.0f, float(w.ground[Clay]), 0.0f, 0.0f});
            }
            it->second.edit.editBlocks(brush.classify, r.blocks, brush.cells, true);
        }
        brush.strokes++;
    }

    // The frame's end for every chunk held; one the brush left `releaseAfter` frames ago goes back to the CPU.
    void finishBrush(Brush& brush, projv::Scene& scene, const projv::GPUData& gpuData, int releaseAfter) {
        for (auto it = brush.held.begin(); it != brush.held.end();) {
            it->second.edit.finish(scene, gpuData);
            if (++it->second.idle > releaseAfter && it->second.edit.release(scene)) it = brush.held.erase(it);
            else ++it;
        }
    }

    // The same stroke on the CPU, voxel for voxel (brush_classify.comp and brush_cells.comp decide alike).
    void cpuStroke(std::vector<utils::TileTable>& tables, const World& w, ivec3 centre, int radius, bool fill) {
        const int r2 = radius * radius;
        for (const Reach& r : reach(centre, radius))
            utils::editTileBlocks(tables[r.index], r.blocks, [&](ivec3 b, utils::TileBlockCells& cells) {
                for (int z = 0; z < 16; z++)
                    for (int y = 0; y < 16; y++)
                        for (int x = 0; x < 16; x++)
                            if (dist2(b * 16 + ivec3(x, y, z), r.local) <= r2)
                                cells[size_t(x + 16 * (y + 16 * z))] = fill ? uint16_t(w.ground[Clay] + 1u) : uint16_t(0);
            });
    }
    // A carving stroke the CPU's fastest way: blocks wholly inside cleared at once, only those the surface crosses
    // decoded (TileBlockOp). What a program editing on the CPU would do.
    void cpuCarve(std::vector<utils::TileTable>& tables, ivec3 centre, int radius) {
        const int r2 = radius * radius;
        for (const Reach& r : reach(centre, radius)) {
            std::vector<utils::TileBlockOp> ops;
            for (const ivec3& b : r.blocks) {
                const ivec3 lo = b * 16, hi = lo + 15, c = r.local;
                const ivec3 farthest(std::abs(lo.x - c.x) > std::abs(hi.x - c.x) ? lo.x : hi.x,
                                     std::abs(lo.y - c.y) > std::abs(hi.y - c.y) ? lo.y : hi.y,
                                     std::abs(lo.z - c.z) > std::abs(hi.z - c.z) ? lo.z : hi.z);
                ops.push_back({b, dist2(farthest, c) <= r2 ? utils::TileBlockOp::Clear : utils::TileBlockOp::Cells, 0});
            }
            utils::editTileBlocks(tables[r.index], ops, [&](ivec3 b, utils::TileBlockCells& cells) {
                for (int z = 0; z < 16; z++)
                    for (int y = 0; y < 16; y++)
                        for (int x = 0; x < 16; x++)
                            if (dist2(b * 16 + ivec3(x, y, z), r.local) <= r2) cells[size_t(x + 16 * (y + 16 * z))] = 0;
            });
        }
    }

    // The ground's surface at a terrain column, in voxels (the generator's height, before any stroke).
    ivec3 surfaceAt(int x, int z) { return ivec3(x, (g_depth - 1) * CHUNK + int(heightAt(float(x), float(z))), z); }

    // A loop of stroke centres across chunk corners, for the check and the bench.
    std::vector<ivec3> strokePath(int count) {
        std::vector<ivec3> path;
        const float mid = 0.5f * float(g_terrain * CHUNK), span = 0.45f * float(std::min(g_terrain, 3) * CHUNK);
        for (int i = 0; i < count; i++) {
            const float a = 6.2832f * float(i) / float(count);
            path.push_back(surfaceAt(int(mid + span * std::cos(a)), int(mid + 0.8f * span * std::sin(2.0f * a))));
        }
        return path;
    }

    // ---- The program ----------------------------------------------------------------------------------------------

    struct Demo {
        World world;
        Anim anim;
        Brush brush;
        float yaw = 0.6f, pitch = 0.5f, distance = 0.0f;
        double logAge = 0.0, editMs = 0.0, frameMs = 0.0;
        int logFrames = 0;
        int64_t uploaded = 0;
    };

    void gpuTimes(double& compute, double& render) {
        compute = render = 0.0;
        for (const gpu::PassTime& p : gpu::frameStats().passes) {
            if (p.view == gpu::COMPUTE_BEFORE) compute += p.gpuMs;
            else if (p.view != gpu::COMPUTE_AFTER) render += p.gpuMs;
        }
    }

    void startup(projv::Application& app) {
        const std::filesystem::path here = projv::core::executableDirectory();
        auto& window = app.world.ctx().emplace<graphics::RenderInstance>();
        window.initialize(1280, 720, "ProjectV GPU Compute");
        graphics::installPlatform(app, window);
        projv::ui::installUi(app, window);
        auto& scene = app.world.ctx().emplace<projv::Scene>();
        Demo& demo = app.world.ctx().emplace<Demo>();
        demo.world = buildScene(scene, false);
        demo.distance = 0.9f * float(g_terrain * CHUNK) * VOXEL_SCALE;
        demo.brush.classify = graphics::ComputeJob((here / "shaders" / "brush_classify.spv").string());
        demo.brush.cells = graphics::ComputeJob((here / "shaders" / "brush_cells.spv").string());
        if (!makeAnim(demo.anim, scene, demo.world, here) || !demo.brush.classify.valid() || !demo.brush.cells.valid()) {
            projv::core::error("gpu_compute: the chunks or their jobs did not load");
            app.closeRequested = true;
            return;
        }
        gpu::setViewName(gpu::COMPUTE_BEFORE, "gpu edits");
        gpu::setProfiling(true);
        graphics::installBasicRenderer(app, window);
        app.world.ctx().get<graphics::BasicRenderer>().options.smoothNormals = true;
        graphics::installSceneGpu(app);
    }

    void update(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        const auto& input = app.world.ctx().get<projv::Input>();
        auto& window = app.world.ctx().get<graphics::RenderInstance>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        if (input.pressed(projv::Key::Escape)) app.closeRequested = true;
        if (input.pressed(projv::Key::Space)) demo.anim.paused = !demo.anim.paused;
        if (input.pressed(projv::Key::N)) {
            bool& smooth = app.world.ctx().get<graphics::BasicRenderer>().options.smoothNormals;
            smooth = !smooth;
        }
        const float dt = app.time().unscaledDelta;
        if (!demo.anim.paused) demo.anim.time += dt;
        const float extent = float(g_terrain * CHUNK) * VOXEL_SCALE;
        if (input.down(projv::Key::A)) demo.yaw -= 0.8f * dt;
        if (input.down(projv::Key::D)) demo.yaw += 0.8f * dt;
        if (input.down(projv::Key::W)) demo.distance = std::max(0.1f * extent, demo.distance - 0.5f * extent * dt);
        if (input.down(projv::Key::S)) demo.distance = std::min(2.0f * extent, demo.distance + 0.5f * extent * dt);
        if (input.down(projv::Key::R)) demo.pitch = std::min(1.45f, demo.pitch + 0.6f * dt);
        if (input.down(projv::Key::F)) demo.pitch = std::max(0.05f, demo.pitch - 0.6f * dt);
        if (input.scroll.y != 0.0f)
            demo.brush.radius = std::clamp(int(float(demo.brush.radius) * std::pow(1.15f, input.scroll.y)), BRUSH_MIN, BRUSH_MAX);
        auto& view = app.world.ctx().get<projv::CameraView>();
        const vec3 target(0.0f, 8.0f, 0.0f);
        view.position = target + demo.distance * vec3(std::cos(demo.pitch) * std::cos(demo.yaw), std::sin(demo.pitch),
                                                      std::cos(demo.pitch) * std::sin(demo.yaw));
        view.forward = glm::normalize(target - view.position);

        // The brush: where the cursor's ray meets the terrain (the CPU's tables: every stroke written back a few
        // frames ago), while a button is held.
        const bool carve = input.down(projv::MouseButton::Left), fill = input.down(projv::MouseButton::Right);
        if ((carve || fill) && !input.wantCaptureMouse) {
            const vec2 size(window.getWindowResolution());
            const vec3 dir = utils::rayDirectionThroughImage(input.cursor / size, size, view.forward, view.verticalFovDegrees);
            const utils::VoxelPick pick = utils::pickVoxel(scene, view.position, dir);
            if (pick.hit && pick.chunk != demo.world.anim) {
                const vec3 local = (pick.worldPosition - demo.world.terrainOrigin) / VOXEL_SCALE;
                stroke(demo.brush, scene, demo.world, ivec3(glm::floor(local)), demo.brush.radius, fill && !carve);
            }
        }

        // Last frame the GPU finished.
        double compute = 0.0, render = 0.0;
        gpuTimes(compute, render);
        demo.editMs += compute;
        demo.frameMs += render;
        demo.uploaded += gpu::frameStats().counts.uploadBytes;
        demo.logFrames++;
        demo.logAge += dt;
        if (demo.logAge >= 1.0) {
            projv::core::info("gpu_compute: {} frames; on the GPU, edits {:.2f} ms and drawing {:.2f} ms a frame; brush radius {}, "
                              "{} chunks held, {} strokes; {} bytes uploaded", demo.logFrames, demo.editMs / demo.logFrames,
                              demo.frameMs / demo.logFrames, demo.brush.radius, demo.brush.held.size(), demo.brush.strokes, demo.uploaded);
            demo.logAge = demo.editMs = demo.frameMs = 0.0;
            demo.logFrames = 0;
            demo.uploaded = 0;
        }
    }

    // After the scene's flush, before the views: the animation's stage, then every chunk's frame end.
    void render(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        const projv::GPUData* gpuData = app.world.ctx().find<projv::GPUData>();
        if (gpuData == nullptr) return;
        if (!demo.anim.paused || demo.anim.edit.status().sizes.leaves == 0) animate(demo.anim, demo.world);
        demo.anim.edit.finish(scene, *gpuData);
        finishBrush(demo.brush, scene, *gpuData, 120);
    }

    void shutdown(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        demo.anim.edit.destroy();
        demo.anim.classify.destroy();
        demo.anim.cells.destroy();
        demo.brush.held.clear();
        demo.brush.classify.destroy();
        demo.brush.cells.destroy();
    }

    // ---- --headless-check -----------------------------------------------------------------------------------------

    // A GPU table read back into a TileTable (its sizes from the last encode).
    bool readTable(const graphics::GpuTileTable& t, const graphics::GpuEditStatus& s, utils::TileTable& out) {
        const auto texels = gpu::readback(t.table, 0, (t.layout.leafStart + size_t(s.sizes.leaves)) * 16);
        const auto bytes = gpu::readback(t.bytes, 0, (size_t(s.sizes.bytes) + 3) / 4 * 4);
        for (int i = 0; i < 10 && !(texels.ready() && bytes.ready()); i++) gpu::frame();
        if (!texels.ready() || !bytes.ready()) return false;
        out = {};
        out.resolution = t.resolution;
        out.leafStart = uint32_t(t.layout.leafStart);
        out.texels.resize(texels.get()->size() / 4);
        std::memcpy(out.texels.data(), texels.get()->data(), texels.get()->size());
        out.materials.assign(bytes.get()->begin(), bytes.get()->begin() + s.sizes.bytes);
        return true;
    }

    int headlessCheck() {
        const std::filesystem::path here = projv::core::executableDirectory();
        graphics::RenderInstance ri;
        if (!ri.initializeHeadless(64, 64)) return 2;
        int failures = 0;
        auto check = [&](bool ok, const std::string& what) {
            std::printf("%s: %s\n", ok ? "ok" : "FAIL", what.c_str());
            if (!ok) failures++;
        };
        g_terrain = std::min(g_terrain, 3);
        g_depth = std::min(g_depth, 2);   // strokes reach down into the second
        projv::Scene scene;
        World w = buildScene(scene, false);
        std::vector<utils::TileTable> cpu;
        for (uint32_t c : w.terrain) cpu.push_back(utils::blobTiles(blobOf(scene, c)));
        Anim anim;
        Brush brush;
        brush.classify = graphics::ComputeJob((here / "shaders" / "brush_classify.spv").string());
        brush.cells = graphics::ComputeJob((here / "shaders" / "brush_cells.spv").string());
        check(makeAnim(anim, scene, w, here) && brush.classify.valid() && brush.cells.valid(), "the chunks and the jobs load");
        if (failures) return 1;
        projv::GPUData gpuData = graphics::createTexturesForScene(scene);
        auto frame = [&](int releaseAfter) {
            graphics::flushSceneUpdates(scene, gpuData);
            anim.edit.finish(scene, gpuData);
            finishBrush(brush, scene, gpuData, releaseAfter);
            gpu::frame();
        };
        constexpr int NEVER = 1 << 30;
        for (int i = 0; i < 3; i++) frame(NEVER);

        // The animation: two frames of the shape, then its table read back and every other voxel of the box compared
        // with the shape on the CPU (float rounding moves a few at the surface).
        anim.time = 2.5f;
        for (int i = 0; i < 2; i++) {
            graphics::flushSceneUpdates(scene, gpuData);
            animate(anim, w);
            anim.edit.finish(scene, gpuData);
            finishBrush(brush, scene, gpuData, NEVER);
            gpu::frame();
        }
        for (int i = 0; i < 10 && !anim.edit.settled(); i++) frame(NEVER);
        utils::TileTable shown;
        const graphics::GpuEditStatus& as = anim.edit.status();
        check(readTable(anim.edit.table(), as, shown) && !as.outOfCells && !as.sizes.overflowed,
              "the animation's table read back (" + std::to_string(as.sizes.leaves) + " leaves, " + std::to_string(as.sizes.bytes) +
                  " bytes; out of cells: " + (as.outOfCells ? "yes" : "no") + ")");
        int64_t solid = 0, differ = 0, wrongBand = 0;
        const float scale = 128.0f / float(g_size);
        for (int z = 0; z < g_size; z += 2)
            for (int y = 0; y < g_size; y += 2)
                for (int x = 0; x < g_size; x += 2) {
                    const vec3 p = (vec3(float(x), float(y), float(z)) + 0.5f) * scale;
                    const bool want = shape(p, anim.time) < 0.0f;
                    uint8_t slot = 0;
                    const bool got = utils::tileTableVoxel(shown, ivec3(x, y, z), &slot);
                    solid += want;
                    differ += want != got;
                    wrongBand += got && (slot < w.band0 || slot >= w.band0 + 8);
                }
        check(solid > 0 && differ * 1000 < solid && wrongBand == 0,
              "the animation is the shape: " + std::to_string(differ) + " of " + std::to_string(solid) + " voxels sampled differ");
        check(!anim.edit.split() && anim.edit.writeBacks() == 0, "the animation is shown only: one table, nothing written back");

        // The brush: strokes across chunk corners, carving and filling, the same on the CPU.
        const std::vector<ivec3> path = strokePath(10);
        const int radii[] = {40, 96, 24, 128, 64};
        int64_t baseline = 0;
        for (int i = 0; i < 3; i++) {
            frame(NEVER);
            baseline = gpu::frameStats().counts.uploadBytes;
        }
        int64_t extra = 0;
        for (size_t i = 0; i < path.size(); i++) {
            const int radius = radii[i % 5];
            const bool fill = i % 3 == 2;
            graphics::flushSceneUpdates(scene, gpuData);
            stroke(brush, scene, w, path[i], radius, fill);
            anim.edit.finish(scene, gpuData);
            finishBrush(brush, scene, gpuData, NEVER);
            gpu::frame();
            if (i > 0) extra += std::max<int64_t>(0, gpu::frameStats().counts.uploadBytes - baseline);
            cpuStroke(cpu, w, path[i], radius, fill);
        }
        check(brush.held.size() > 1, std::to_string(brush.held.size()) + " chunks made GPU-edited by the strokes");
        std::printf("texture uploads during the strokes, past the scene's own: %lld bytes\n", (long long)extra);
        for (int i = 0; i < 16; i++) {
            bool settled = true;
            for (auto& [index, h] : brush.held) settled = settled && h.edit.settled();
            if (settled) break;
            frame(NEVER);
        }
        int heldDiffer = 0, outOfCells = 0, split = 0;
        for (auto& [index, h] : brush.held) {
            const utils::TileTable want = utils::tileTableOverCube(cpu[index], CHUNK);
            const utils::TileTable& blob = utils::blobTiles(blobOf(scene, w.terrain[index]));
            const bool same = blob.texels.size() >= want.texels.size() && blob.materials.size() >= want.materials.size() &&
                              std::equal(want.texels.begin(), want.texels.end(), blob.texels.begin()) &&
                              std::equal(want.materials.begin(), want.materials.end(), blob.materials.begin());
            heldDiffer += !same;
            outOfCells += h.edit.status().outOfCells;
            split += h.edit.split();
        }
        check(heldDiffer == 0 && outOfCells == 0, "every chunk the strokes reached holds, in its blob, the CPU's strokes every byte (" +
                                                      std::to_string(heldDiffer) + " differ)");
        check(split == 0, "the brush's chunks, every stage written back, keep one table each");
        // Released: the blobs back to the CPU, trimmed.
        for (int i = 0; i < 20 && !brush.held.empty(); i++) frame(0);
        check(brush.held.empty(), "every chunk released");
        int releasedDiffer = 0;
        for (size_t i = 0; i < w.terrain.size(); i++) {
            const projv::GeometryBlob& b = blobOf(scene, w.terrain[i]);
            const utils::TileTable& blob = utils::blobTiles(b);
            const utils::TileTable want = utils::tileTableOverCube(cpu[i], CHUNK);
            const bool same = !b.gpuEdited && ((blob.texels == want.texels && blob.materials == want.materials) ||
                                               (blob.texels == cpu[i].texels && blob.materials == cpu[i].materials));
            releasedDiffer += !same;
        }
        check(releasedDiffer == 0, "after release every terrain blob is the CPU's table (" + std::to_string(releasedDiffer) + " differ)");

        anim.edit.destroy();
        anim.classify.destroy();
        anim.cells.destroy();
        brush.held.clear();
        brush.classify.destroy();
        brush.cells.destroy();
        graphics::destroyGPUData(gpuData);
        gpu::frame();
        std::printf(failures == 0 ? "PASS\n" : "FAIL: %d\n", failures);
        return failures == 0 ? 0 : 1;
    }

    // ---- --bench --------------------------------------------------------------------------------------------------

    struct Bench {
        Demo demo;
        graphics::GpuVoxels dense;
        graphics::ComputeJob denseJob;
        std::vector<utils::TileTable> before;   // the terrain's tables before any stroke, for the CPU's strokes
        int phase = 0, frame = 0;
        std::vector<double> compute, render;
        std::vector<std::string> lines;
        std::vector<ivec3> path;
    };
    constexpr int BENCH_WARM = 40, BENCH_FRAMES = 120;
    constexpr int BENCH_RADII[] = {32, 64, 128};
    constexpr int BENCH_PHASES = 2 + int(std::size(BENCH_RADII));

    double median(std::vector<double> v) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    }

    void benchStartup(projv::Application& app) {
        const std::filesystem::path here = projv::core::executableDirectory();
        auto& window = app.world.ctx().emplace<graphics::RenderInstance>();
        if (!window.initializeHeadless(1280, 720)) std::exit(2);
        window.wantFrameTexture(true);   // headless: the basic renderer's pass draws into a texture, and is timed
        graphics::installPlatform(app, window);
        auto& scene = app.world.ctx().emplace<projv::Scene>();
        Bench& b = app.world.ctx().emplace<Bench>();
        b.demo.world = buildScene(scene, true);
        for (uint32_t c : b.demo.world.terrain) b.before.push_back(utils::blobTiles(blobOf(scene, c)));
        b.demo.brush.classify = graphics::ComputeJob((here / "shaders" / "brush_classify.spv").string());
        b.demo.brush.cells = graphics::ComputeJob((here / "shaders" / "brush_cells.spv").string());
        std::vector<uint8_t> bands;
        for (int i = 0; i < 8; i++) bands.push_back(uint8_t(b.demo.world.band0 + i));
        b.dense = graphics::makeGpuVoxels(scene, uint32_t(b.demo.world.dense), ivec3(g_size / 4), bands);
        b.denseJob = graphics::ComputeJob((here / "shaders" / "animate.spv").string());
        if (!makeAnim(b.demo.anim, scene, b.demo.world, here) || !b.dense.valid() || !b.denseJob.valid() ||
            !b.demo.brush.classify.valid() || !b.demo.brush.cells.valid()) {
            projv::core::error("gpu_compute --bench: the chunks or their jobs did not load");
            std::exit(2);
        }
        b.demo.anim.time = 2.5f;
        b.path = strokePath(BENCH_FRAMES);
        gpu::setProfiling(true);
        graphics::installBasicRenderer(app, window);
        app.world.ctx().get<graphics::BasicRenderer>().options.smoothNormals = true;
        graphics::installSceneGpu(app);
    }

    // Phases: 0 the dense box, 1 the table (the animation alone in view); 2.. the brush at each radius (the terrain
    // alone). Each warms up, then measures.
    void benchUpdate(projv::Application& app) {
        Bench& b = app.world.ctx().get<Bench>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        const World& w = b.demo.world;
        auto show = [&](bool terrain, bool table, bool dense) {
            for (uint32_t c : w.terrain) utils::setComponentRendered(scene, scene.chunks[c].componentHandle, terrain);
            utils::setComponentRendered(scene, scene.chunks[w.anim].componentHandle, table);
            utils::setComponentRendered(scene, scene.chunks[uint32_t(w.dense)].componentHandle, dense);
        };
        if (b.frame == 0) {
            if (b.phase == 0) show(false, false, true);
            if (b.phase == 1) show(false, true, false);
            if (b.phase == 2) show(true, false, false);
        }
        auto& view = app.world.ctx().get<projv::CameraView>();
        if (b.phase < 2) {   // the animation, framed
            const float box = float(g_size) * VOXEL_SCALE;
            const vec3 centre = w.animOrigin + vec3(0.5f * box);
            view.position = centre + vec3(1.2f, 0.45f, 0.9f) * box;
            view.forward = glm::normalize(centre - view.position);
        } else {             // the terrain, from above the path
            const float extent = float(g_terrain * CHUNK) * VOXEL_SCALE;
            const vec3 middle = vec3(w.terrainOrigin.x + 0.5f * extent, 6.0f, w.terrainOrigin.z + 0.5f * extent);
            view.position = middle + vec3(-14.0f, 20.0f, -22.0f);
            view.forward = glm::normalize(middle - view.position);
        }

        if (b.frame >= BENCH_WARM) {
            double compute = 0.0, render = 0.0;
            gpuTimes(compute, render);
            b.compute.push_back(compute);
            b.render.push_back(render);
        }
        if (++b.frame < BENCH_WARM + BENCH_FRAMES) return;
        char line[320];
        if (b.phase == 0)
            std::snprintf(line, sizeof line, "animation, %d^3 box, dense (C2):  the job %.3f ms a frame, drawing %.3f ms", g_size,
                          median(b.compute), median(b.render));
        else if (b.phase == 1)
            std::snprintf(line, sizeof line, "animation, %d^3 box, table:       stages and encode %.3f ms a frame, drawing %.3f ms",
                          g_size, median(b.compute), median(b.render));
        else {
            // The same strokes on the CPU, its fastest way, on the terrain as it was.
            const int radius = BENCH_RADII[b.phase - 2];
            std::vector<utils::TileTable> tables = b.before;
            std::vector<double> cpu;
            for (const ivec3& c : b.path) {
                const auto t0 = std::chrono::steady_clock::now();
                cpuCarve(tables, c, radius);
                cpu.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            size_t touched = 0;
            for (const ivec3& c : b.path) touched += reach(c, radius).size();
            std::snprintf(line, sizeof line, "brush, radius %3d (%.1f chunks a stroke): GPU %.3f ms a stroke, drawing %.3f ms; "
                          "CPU editTileBlocks %.2f ms a stroke, %.2f the most", radius, double(touched) / double(b.path.size()),
                          median(b.compute), median(b.render), median(cpu), *std::max_element(cpu.begin(), cpu.end()));
        }
        b.lines.push_back(line);
        projv::core::info("gpu_compute --bench: {}", line);
        b.compute.clear();
        b.render.clear();
        b.frame = 0;
        if (++b.phase >= BENCH_PHASES) {
            std::printf("\ngpu_compute --bench: %dx%dx%d terrain chunks of %d^3, the animation's box %d^3, 1280x720, the basic renderer\n",
                        g_terrain, g_depth, g_terrain, CHUNK, g_size);
            for (const std::string& l : b.lines) std::printf("  %s\n", l.c_str());
            app.closeRequested = true;
        }
    }

    void benchRender(projv::Application& app) {
        Bench& b = app.world.ctx().get<Bench>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        const projv::GPUData* gpuData = app.world.ctx().find<projv::GPUData>();
        if (gpuData == nullptr) return;
        if (b.phase == 0) {
            b.denseJob.buffer(0, b.dense.leaves)
                .uniform("animParams", {b.demo.anim.time, float(g_size / 4), float(g_size / 4), float(g_size / 4)})
                .uniform("animScale", {128.0f / float(g_size), 0.0f, 0.0f, 0.0f})
                .run(ivec3(g_size / 4));
            graphics::publishGpuVoxels(*gpuData, b.dense);
        }
        if (b.phase == 1) animate(b.demo.anim, b.demo.world);
        if (b.phase >= 2 && b.phase < BENCH_PHASES)
            stroke(b.demo.brush, scene, b.demo.world, b.path[size_t(b.frame) % b.path.size()], BENCH_RADII[b.phase - 2], false);
        b.demo.anim.edit.finish(scene, *gpuData);
        finishBrush(b.demo.brush, scene, *gpuData, 1 << 30);
    }

    void benchShutdown(projv::Application& app) {
        Bench& b = app.world.ctx().get<Bench>();
        b.demo.anim.edit.destroy();
        b.demo.anim.classify.destroy();
        b.demo.anim.cells.destroy();
        b.demo.brush.held.clear();
        b.demo.brush.classify.destroy();
        b.demo.brush.cells.destroy();
        b.denseJob.destroy();
        graphics::destroy(b.dense);
    }
}

namespace {
    // ---- --frame-check: what is drawn the frames after a stroke --------------------------------------------------
    // One stroke, then a drag of strokes, each followed by frames with none; every frame read back and compared with
    // the last, settled one. The GPU shows a stroke the frame it is made, so no frame after it may differ.
    struct FrameCheck {
        Demo demo;
        int frame = 0;
        std::vector<gpu::Pending<gpu::Image>> images;
        ivec3 at{0};
    };
    constexpr int FC_SETTLE = 30, FC_ONE = 30, FC_DRAG = 12, FC_AFTER = 40;

    void frameCheckStartup(projv::Application& app) {
        const std::filesystem::path here = projv::core::executableDirectory();
        auto& window = app.world.ctx().emplace<graphics::RenderInstance>();
        if (!window.initializeHeadless(640, 360)) std::exit(2);
        window.wantFrameTexture(true);
        graphics::installPlatform(app, window);
        auto& scene = app.world.ctx().emplace<projv::Scene>();
        FrameCheck& f = app.world.ctx().emplace<FrameCheck>();
        f.demo.world = buildScene(scene, false);
        f.demo.brush.classify = graphics::ComputeJob((here / "shaders" / "brush_classify.spv").string());
        f.demo.brush.cells = graphics::ComputeJob((here / "shaders" / "brush_cells.spv").string());
        utils::setComponentRendered(scene, scene.chunks[f.demo.world.anim].componentHandle, false);
        const int mid = g_terrain * CHUNK / 2;
        f.at = surfaceAt(mid, mid);
        graphics::installBasicRenderer(app, window);
        app.world.ctx().get<graphics::BasicRenderer>().options.smoothNormals = true;
        graphics::installSceneGpu(app);
    }
    void frameCheckUpdate(projv::Application& app) {
        FrameCheck& f = app.world.ctx().get<FrameCheck>();
        auto& view = app.world.ctx().get<projv::CameraView>();
        const vec3 at = f.demo.world.terrainOrigin + vec3(f.at) * VOXEL_SCALE;
        view.position = at + vec3(-10.0f, 14.0f, -16.0f);
        view.forward = glm::normalize(at - view.position);
        if (f.frame >= FC_SETTLE - 1) f.images.push_back(gpu::readback(app.world.ctx().get<graphics::RenderInstance>().frameTexture()));
        // The strokes before the scene's flush, as the program makes them.
        auto& scene = app.world.ctx().get<projv::Scene>();
        const int k = f.frame - FC_SETTLE;
        if (k == 0) stroke(f.demo.brush, scene, f.demo.world, f.at, 96, false);
        if (k >= FC_ONE && k < FC_ONE + FC_DRAG)
            stroke(f.demo.brush, scene, f.demo.world, f.at + ivec3(12 * (k - FC_ONE) - 60, 0, 40), 64, (k & 1) != 0);
    }
    void frameCheckRender(projv::Application& app) {
        FrameCheck& f = app.world.ctx().get<FrameCheck>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        const projv::GPUData* gpuData = app.world.ctx().find<projv::GPUData>();
        if (gpuData == nullptr) return;
        finishBrush(f.demo.brush, scene, *gpuData, 8);
        if (++f.frame < FC_SETTLE + FC_ONE + FC_DRAG + FC_AFTER) return;
        // Read every image (they land some frames late), then compare.
        for (int i = 0; i < 20; i++) gpu::frame();
        const gpu::Image* last = f.images.back().get();
        int bad = 0;
        auto differ = [&](size_t i) {
            const gpu::Image* img = f.images[i].get();
            if (img == nullptr || last == nullptr || img->texels.size() != last->texels.size()) return -1;
            int n = 0;
            for (size_t p = 0; p + 3 < img->texels.size(); p += 4) {
                int d = 0;
                for (int c = 0; c < 3; c++) d = std::max(d, std::abs(int(img->texels[p + c]) - int(last->texels[p + c])));
                n += d > 8;
            }
            return n;
        };
        // Frames whose content must already be the final: from the stroke to the drag (its own region), and after it.
        std::vector<int> one;
        for (int i = 0; i < FC_ONE; i++) one.push_back(i);
        const gpu::Image* settledOne = f.images[size_t(FC_ONE)].get();   // (image 0: the frame before the stroke)
        for (int i : one) {
            const gpu::Image* img = f.images[size_t(i + 1)].get();
            int n = 0;
            if (img && settledOne && img->texels.size() == settledOne->texels.size())
                for (size_t p = 0; p + 3 < img->texels.size(); p += 4) {
                    int d = 0;
                    for (int c = 0; c < 3; c++) d = std::max(d, std::abs(int(img->texels[p + c]) - int(settledOne->texels[p + c])));
                    n += d > 8;
                }
            if (n != 0) {
                std::printf("one stroke: frame +%d differs from the settled one in %d pixels\n", i, n);
                bad++;
            }
        }
        for (int i = FC_ONE + FC_DRAG; i < int(f.images.size()); i++) {
            const int n = differ(size_t(i));
            if (n != 0) {
                std::printf("drag: frame +%d after its last stroke differs from the settled one in %d pixels\n", i - (FC_ONE + FC_DRAG), n);
                bad++;
            }
        }
        if (const char* dir = std::getenv("FRAME_CHECK_DUMP"))   // each frame as a PPM, for a look
            for (size_t i = 0; i < f.images.size(); i++)
                if (const gpu::Image* img = f.images[i].get()) {
                    const std::string path = std::string(dir) + "/frame" + std::to_string(i) + ".ppm";
                    if (FILE* out = std::fopen(path.c_str(), "wb")) {
                        std::fprintf(out, "P6 %d %d 255\n", img->width, img->height);
                        for (size_t q = 0; q + 3 < img->texels.size(); q += 4) std::fwrite(&img->texels[q], 1, 3, out);
                        std::fclose(out);
                    }
                }
        std::printf("%s: %d frames drawn other than as settled\n", bad == 0 ? "PASS" : "FAIL", bad);
        std::exit(bad == 0 ? 0 : 1);
    }
}

int main(int argc, char** argv) {
    bool headless = false, bench = false, frameCheck = false;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--headless-check") == 0) headless = true;
        else if (std::strcmp(argv[i], "--bench") == 0) bench = true;
        else if (std::strcmp(argv[i], "--frame-check") == 0) frameCheck = true;
        else if (std::strcmp(argv[i], "--size") == 0 && i + 1 < argc) g_size = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--terrain") == 0 && i + 1 < argc) g_terrain = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--depth") == 0 && i + 1 < argc) g_depth = std::atoi(argv[++i]);
    }
    if (g_size < 64 || g_size % 16 != 0 || g_size > 1024) {
        std::fprintf(stderr, "gpu_compute: --size takes a multiple of 16, 64 to 1024\n");
        return 2;
    }
    // --bench compares with the dense box, whose table must fit a page of the pool: 896^3 at most.
    if (bench && g_size > 896) {
        std::fprintf(stderr, "gpu_compute: --bench compares with a dense box, 896^3 at most\n");
        return 2;
    }
    if (g_terrain < 1 || g_terrain > 32) {
        std::fprintf(stderr, "gpu_compute: --terrain takes 1 to 32 chunks a side\n");
        return 2;
    }
    if (g_depth < 1 || g_depth > 8) {
        std::fprintf(stderr, "gpu_compute: --depth takes 1 to 8 chunks\n");
        return 2;
    }
    if (headless) return headlessCheck();
    if (frameCheck) {
        g_terrain = std::min(g_terrain, 3);
        g_depth = std::min(g_depth, 2);
        projv::Application app;
        app.addSystem(projv::Stage::Startup, "startup", frameCheckStartup);
        app.addSystem(projv::Stage::Update, "frame check", frameCheckUpdate);
        app.addSystem(projv::Stage::Render, "gpu edits", frameCheckRender, {.before = "basic renderer", .after = "scene gpu"});
        app.run();
        return 0;
    }
    projv::Application app;
    if (bench) {
        app.addSystem(projv::Stage::Startup, "startup", benchStartup);
        app.addSystem(projv::Stage::Update, "bench", benchUpdate);
        app.addSystem(projv::Stage::Render, "gpu edits", benchRender, {.before = "basic renderer", .after = "scene gpu"});
        app.addSystem(projv::Stage::Shutdown, "shutdown", benchShutdown);
        app.run();
        return 0;
    }
    projv::ui::setCommandLine(argc, argv);
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "gpu compute", update);
    app.addSystem(projv::Stage::Render, "gpu edits", render, {.before = "basic renderer", .after = "scene gpu"});
    app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
    app.run();
    return 0;
}
