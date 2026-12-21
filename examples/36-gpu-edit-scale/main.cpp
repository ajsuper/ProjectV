// ProjectV GPU Edit Scale
//
// As many voxels changed every frame as the GPU can change at 60 fps (graphics::GpuEditable; docs/plans/gpu-compute.md,
// E6): a sea of 1024^3 chunks (--sea N a side) -- its water a tall-cell Eulerian simulation (sea_sim.h; a calm swell
// rolls in from one side and runs up the islands; docs/plans/tall-cell-sea.md), its surface a height a column decided
// voxel by voxel near it, its depths recoloured a 16^3 block at a time by a convection -- shown only, never read back;
// and islands a brush carves and fills, written back to the CPU as example 35's terrain is. Drawn by the basic
// renderer at 2560x1440; the sea's open sides show its depths.
//
// Every frame each sea chunk is one block stage (sea_classify.comp, sea_cells.comp): a block that was and is one slot
// is named only when that changed, one the surface's layer crosses is decided voxel by voxel. The jobs count what
// they change against what the chunk held, so the numbers are voxels whose value differs from the frame before, in
// two kinds:
//
//   per voxel     the voxels the cells job decided and changed: the surface, its foam, the graded water under it
//   whole block   the voxels of blocks changed whole, a block word each: the depths' convection
//
// Controls: left button carves the islands, right fills with clay (on the sea, either splashes); the wheel sizes the
// brush; A/D orbit, W/S zoom, R/F tilt; Space pauses the sea; N switches smooth normals; T draws the water see-through
// (the basic renderer's transparency: one clear slot, tinted and absorbing with depth, refracting); Esc quits.
//   --sea N            sea chunks a side (1 to 3; 2: 2048 x 2048 voxels, 128 units)
//   --layer N          voxels of graded water under the surface, decided one by one (6 to 200; 24)
//   --flow F           how fast the depths' convection moves (16)
//   --headless-check   no window: two frames' tables read back and compared voxel by voxel, against the counts; the
//                      voxels against the surface read back, on the CPU; the swell; a splash; a brush stroke written back;
//                      a beach carved away and the sea running in
//   --sim-check        no window: the simulation alone (sea_sim.cpp: still water, its volume, a standing wave's period)
//   --bench            no window, 2560x1440: the GPU's ms for the edits and for drawing, and the voxels changed a frame
//                      SCALE_CAPTURE=file.png: and the last frame saved; SCALE_CLEAR=1 the water see-through;
//                      SCALE_LOOK=yaw,pitch,distance the camera; SCALE_FRAMES=N the frames before it (330)
//
// Each second it logs the voxels changed a frame and a second, of each kind, and the GPU's ms.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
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

#include "sea_sim.h"

// stb_image_write: --bench's capture, its code compiled here, static.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include <stb_image_write.h>

namespace {
    using projv::core::ivec3;
    using projv::core::ivec2;
    using projv::core::vec2;
    using projv::core::vec3;
    namespace graphics = projv::graphics;
    namespace gpu = projv::gpu;
    namespace utils = projv::utils;

    constexpr float VOXEL_SCALE = 1.0f / 16.0f;   // world units a voxel
    constexpr int SEA_CHUNK = 1024;               // a sea chunk's voxels a side
    constexpr int SEA_LEVEL = 768;                // in a sea chunk's voxels: 768 deep (a multiple of 16)
    constexpr int SEA_TOP = 96;                   // voxels above the sea level the highest wave reaches (sea.sc), and more
    constexpr int ISLAND_CHUNK = 256;             // an island chunk's voxels a side
    constexpr int ISLAND_FLOOR = 128;             // voxels below the sea level an island chunk starts
    int g_sea = 1;                                // sea chunks a side (--sea)
    constexpr int SIM_VOXELS = 8;                 // voxels a side of the simulation's cells (sea_sim.h: 1/2 m)
    constexpr float SWELL_AMPLITUDE = 0.3f;       // metres (tall-cell-sea.md, T7); [ and ] change it
    float g_clearDepth = 2.0f;                      // metres of see-through water (T); the depths' blocks below, opaque
    constexpr int BRUSH_MIN = 8, BRUSH_MAX = 128;
    int seaVoxels() { return g_sea * SEA_CHUNK; }
    int islandsAside() { return seaVoxels() / ISLAND_CHUNK; }
    int seaRows() { return (SEA_LEVEL + SEA_TOP) / 16; }   // the block rows a wave can reach, from the bottom

    // ---- The sea (shaders/sea.sc in C++, for --headless-check) ----------------------------------------------------

    float seaHash(vec3 p) {
        const projv::core::ivec3 i = ivec3(glm::floor(p)) + 32768;
        uint32_t h = uint32_t(i.x) * 0x8da6b343u ^ uint32_t(i.y) * 0xcb1ab31fu ^ uint32_t(i.z) * 0xd8163841u;
        h ^= h >> 13u;
        h *= 0x5bd1e995u;
        h ^= h >> 15u;
        return float(h & 0xFFFFFFu) / 16777216.0f;
    }
    float seaNoise(vec3 p) {
        const vec3 i = glm::floor(p);
        vec3 f = p - i;
        f = f * f * (3.0f - 2.0f * f);
        auto h = [&](float x, float y, float z) { return seaHash(i + vec3(x, y, z)); };
        const float a = glm::mix(glm::mix(h(0, 0, 0), h(1, 0, 0), f.x), glm::mix(h(0, 1, 0), h(1, 1, 0), f.x), f.y);
        const float b = glm::mix(glm::mix(h(0, 0, 1), h(1, 0, 1), f.x), glm::mix(h(0, 1, 1), h(1, 1, 1), f.x), f.y);
        return glm::mix(a, b, f.z);
    }
    uint32_t seaHashU(uint32_t x, uint32_t y, uint32_t z) {
        uint32_t h = x * 0x8da6b343u ^ y * 0xcb1ab31fu ^ z * 0xd8163841u;
        h ^= h >> 13u;
        h *= 0x5bd1e995u;
        h ^= h >> 15u;
        return h;
    }
    float g_layer = 24.0f, g_flow = 16.0f;   // --layer, --flow (sea_common.sc: seaShape)
    uint32_t seaDeepSlot(ivec3 block, float t) {
        t *= g_flow;
        const vec3 c = (vec3(block * 16) + 8.0f) / vec3(150.0f, 90.0f, 150.0f);
        const float n = seaNoise(c + vec3(0.21f, -0.13f, 0.17f) * t) * 0.6f + seaNoise(2.3f * c - vec3(0.11f, 0.29f, -0.07f) * t) * 0.4f;
        return uint32_t(std::clamp((n - 0.5f) * 2.4f + 0.5f, 0.0f, 0.999f) * 6.0f);
    }
    float seaDither(ivec3 v) { return float(seaHashU(uint32_t(v.x + 65536), uint32_t(v.y + 65536), uint32_t(v.z + 65536)) & 0xFFFFu) / 65536.0f; }
    constexpr int SEA_SLOTS = 15;   // foam, bubbles, crest, surface, four shades, six deep, clear (sea.sc)
    // A sea voxel's value under a surface at h with foam and crest: 0 empty, else its offset from the sea's first slot + 1.
    constexpr uint32_t SEA_CLEAR = 14;   // the see-through slot (sea.sc)
    uint32_t seaVoxel(ivec3 v, float h, float foam, float crest, float t, bool clear = false) {
        const float depth = h - (float(v.y) + 0.5f);
        if (depth < 0.0f) return 0;
        const float d = seaDither(v);
        if (clear) return (depth < 1.5f && d < foam ? 0u : SEA_CLEAR) + 1u;
        if (depth < 1.5f) {
            if (d < foam) return 1;
            return (crest > 0.55f + 0.3f * d ? 2u : 3u) + 1u;
        }
        if (depth < g_layer) {
            if (depth < 4.0f && d < foam * 0.6f) return 2;
            if (depth < 5.0f && crest > 0.7f + 0.2f * d) return 3;
            const float shade = (depth - 2.0f) / (g_layer - 2.0f) * 4.0f + (d - 0.5f) * 1.4f - std::max(crest, 0.0f) * 0.8f;
            return 4u + uint32_t(std::clamp(shade, 0.0f, 3.999f)) + 1u;
        }
        return 8u + seaDeepSlot(ivec3(v.x >> 4, v.y >> 4, v.z >> 4), t) + 1u;
    }
    const char* const SEA_NAMES[SEA_SLOTS] = {"foam",   "bubbles", "crest",  "surface", "shade 0", "shade 1", "shade 2",
                                              "shade 3", "deep 0", "deep 1", "deep 2",  "deep 3",  "deep 4",  "deep 5", "clear"};
    const projv::Color SEA_COLOURS[SEA_SLOTS] = {{238, 243, 240}, {168, 206, 212}, {62, 168, 168}, {32, 118, 146}, {26, 98, 132},
                                                 {20, 80, 116},   {15, 63, 100},   {11, 49, 84},   {10, 40, 72},   {8, 34, 64},
                                                 {12, 44, 78},    {6, 28, 56},     {14, 50, 86},   {9, 36, 68},
                                                 // The clear water's colour: what it scatters back, and (one less it) how
                                                 // fast it takes each channel (the basic renderer's transparency)
                                                 {40, 132, 150}};

    // ---- The islands (written back) -------------------------------------------------------------------------------

    enum Ground : uint8_t { Rock, Sand, Grass, Snow, Clay, GROUND_COUNT };
    const char* const GROUND_NAMES[GROUND_COUNT] = {"rock", "sand", "grass", "snow", "clay"};
    const projv::Color GROUND_COLOURS[GROUND_COUNT] = {{116, 112, 106}, {214, 196, 140}, {88, 140, 62}, {238, 242, 246}, {204, 108, 66}};

    struct Island {
        vec2 centre;
        float radius, height;
    };
    std::vector<Island> islands() {
        std::vector<Island> out;
        const int count = 3 * g_sea * g_sea;
        for (int i = 0; i < count; i++) {
            const float u = seaHash(vec3(float(i), 3.0f, 7.0f)), w = seaHash(vec3(float(i), 11.0f, 5.0f));
            const float r = seaHash(vec3(float(i), 2.0f, 13.0f)), h = seaHash(vec3(float(i), 17.0f, 1.0f));
            out.push_back({vec2(0.12f + 0.76f * u, 0.12f + 0.76f * w) * float(seaVoxels()), 110.0f + 170.0f * r, 50.0f + 110.0f * h});
        }
        return out;
    }
    // The land's height at a sea column, from the sea level (voxels); below -ISLAND_FLOOR: none.
    float landHeight(const std::vector<Island>& list, float x, float z) {
        float best = -1e9f;
        for (const Island& is : list) {
            const float f = 1.0f - glm::length(vec2(x, z) - is.centre) / is.radius;
            if (f <= 0.0f) continue;
            const float s = f * f * (3.0f - 2.0f * f);
            const float bumps = 14.0f * (seaNoise(vec3(x / 40.0f, 0.0f, z / 40.0f)) - 0.5f) + 26.0f * (seaNoise(vec3(x / 110.0f, 5.0f, z / 110.0f)) - 0.5f);
            best = std::max(best, -float(ISLAND_FLOOR) - 20.0f + (is.height + float(ISLAND_FLOOR) + 20.0f) * s + bumps * f);
        }
        return best;
    }
    Ground groundAt(float h, float depth) {
        if (depth > 4.0f) return Rock;
        if (h < 6.0f) return Sand;
        if (h > 130.0f) return Snow;
        return Grass;
    }
    utils::TileTable generateIsland(const std::vector<Island>& list, int ix, int iz, const uint8_t ground[GROUND_COUNT], bool& any) {
        utils::TileTableBuilder builder(ISLAND_CHUNK);
        any = false;
        std::vector<float> h(size_t(ISLAND_CHUNK * ISLAND_CHUNK));
        for (int z = 0; z < ISLAND_CHUNK; z++)
            for (int x = 0; x < ISLAND_CHUNK; x++)
                h[size_t(x + ISLAND_CHUNK * z)] = landHeight(list, float(ix * ISLAND_CHUNK + x), float(iz * ISLAND_CHUNK + z)) + float(ISLAND_FLOOR);
        utils::TileBlockCells cells;
        for (int bz = 0; bz < ISLAND_CHUNK / 16; bz++)
            for (int bx = 0; bx < ISLAND_CHUNK / 16; bx++) {
                float lo = 1e9f, hi = -1e9f;
                for (int z = 0; z < 16; z++)
                    for (int x = 0; x < 16; x++) {
                        const float v = h[size_t(bx * 16 + x + ISLAND_CHUNK * (bz * 16 + z))];
                        lo = std::min(lo, v);
                        hi = std::max(hi, v);
                    }
                for (int by = 0; by < ISLAND_CHUNK / 16; by++) {
                    const float y0 = float(by * 16);
                    if (y0 + 0.5f > hi) break;
                    any = true;
                    if (y0 + 15.5f < lo - 5.0f) {
                        builder.addSolid({bx, by, bz}, ground[Rock]);
                        continue;
                    }
                    cells.fill(0);
                    for (int z = 0; z < 16; z++)
                        for (int x = 0; x < 16; x++) {
                            const float top = h[size_t(bx * 16 + x + ISLAND_CHUNK * (bz * 16 + z))];
                            for (int y = 0; y < 16; y++) {
                                const float depth = top - (y0 + float(y) + 0.5f);
                                if (depth >= 0.0f)
                                    cells[size_t(x + 16 * (y + 16 * z))] = uint16_t(ground[groundAt(top - float(ISLAND_FLOOR), depth)] + 1u);
                            }
                        }
                    builder.add({bx, by, bz}, cells);
                }
            }
        return builder.finish();
    }

    // The sea's chunk (sx, sz) at time t, on the CPU (as sea_classify.comp and sea_cells.comp would make it): its
    // first table, so the GPU's room starts at the sea's size rather than ramping from nothing.
    utils::TileTable generateSea(int sx, int sz, float t, uint8_t slot0) {
        const int n = SEA_CHUNK / 16;
        std::vector<std::vector<std::pair<ivec3, uint8_t>>> solids(static_cast<size_t>(n));
        std::vector<std::vector<std::pair<ivec3, utils::TileBlockCells>>> mixed(static_cast<size_t>(n));
        std::atomic<int> next{0};
        std::vector<std::thread> workers;
        for (unsigned w = 0; w < std::max(1u, std::thread::hardware_concurrency()); w++)
            workers.emplace_back([&] {
                utils::TileBlockCells cells;
                for (int bz; (bz = next++) < n;)
                    for (int bx = 0; bx < n; bx++) {
                        const float lo = 0.0f, hi = 0.0f;   // a calm sea: the surface at the sea level
                        for (int by = 0; by < seaRows(); by++) {
                            const ivec3 v0(sx * SEA_CHUNK + bx * 16, by * 16 - SEA_LEVEL, sz * SEA_CHUNK + bz * 16);
                            if (float(v0.y) + 0.5f > hi) break;
                            if (lo - (float(v0.y) + 15.5f) >= g_layer) {
                                solids[size_t(bz)].push_back({{bx, by, bz}, uint8_t(slot0 + 8 + seaDeepSlot(ivec3(v0.x >> 4, v0.y >> 4, v0.z >> 4), t))});
                                continue;
                            }
                            for (int z = 0; z < 16; z++)
                                for (int y = 0; y < 16; y++)
                                    for (int x = 0; x < 16; x++) {
                                        const uint32_t value = seaVoxel(v0 + ivec3(x, y, z), 0.0f, 0.0f, 0.0f, t);
                                        cells[size_t(x + 16 * (y + 16 * z))] = uint16_t(value == 0 ? 0 : slot0 + value);
                                    }
                            mixed[size_t(bz)].push_back({{bx, by, bz}, cells});
                        }
                    }
            });
        for (std::thread& w : workers) w.join();
        utils::TileTableBuilder builder{uint32_t(SEA_CHUNK)};
        for (int bz = 0; bz < n; bz++) {
            for (const auto& [b, slot] : solids[size_t(bz)]) builder.addSolid(b, slot);
            for (const auto& [b, cells] : mixed[size_t(bz)]) builder.add(b, cells);
        }
        return builder.finish();
    }

    // ---- The scene ------------------------------------------------------------------------------------------------

    struct World {
        std::vector<uint32_t> sea;           // chunk index of sea chunk (x, z): sea[x + g_sea * z]
        std::vector<int32_t> island;         // chunk index of island chunk (x, z), or -1 (no land there)
        uint8_t seaSlot0 = 0;                // the sea's first slot (SEA_SLOTS, in SEA_NAMES' order)
        uint8_t ground[GROUND_COUNT] = {};   // the islands' slots
        vec3 seaOrigin{0.0f};                // world position of sea voxel (0, sea level, 0)
        std::vector<float> shore;            // a sea column: -1 land, else 0 (shallowest) .. 1 (open sea), by the land under it
        std::vector<float> land;             // the land's top a simulation column (voxels from the sea level; -1e9: none)
    };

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
    projv::GeometryBlob& blobOf(projv::Scene& scene, uint32_t chunk) { return scene.geometryPool[size_t(scene.chunks[chunk].geometryPoolIndex)]; }

    World buildScene(projv::Scene& scene) {
        World w;
        const float half = 0.5f * float(seaVoxels());
        w.seaOrigin = vec3(-half, 0.0f, -half) * VOXEL_SCALE;
        for (int z = 0; z < g_sea; z++)
            for (int x = 0; x < g_sea; x++) {
                const vec3 at = w.seaOrigin + vec3(float(x * SEA_CHUNK), -float(SEA_LEVEL), float(z * SEA_CHUNK)) * VOXEL_SCALE;
                const uint32_t c = addChunk(scene, at, SEA_CHUNK, "sea " + std::to_string(x) + "," + std::to_string(z));
                projv::ComponentRecord& component = scene.components[scene.chunks[c].componentHandle];
                for (int i = 0; i < SEA_SLOTS; i++) {
                    const uint8_t slot = utils::internMaterial(scene, component, SEA_NAMES[i], projv::packColor(SEA_COLOURS[i]));
                    if (i == 0) w.seaSlot0 = slot;
                    else if (slot != uint8_t(w.seaSlot0 + i)) projv::core::error("gpu_edit_scale: the sea's slots are not in order");
                }
                // The clear slot: see-through (water's IOR, glossy), and dimming about 6% a metre on top of its tint.
                // Wholly transparent (the renderer adds the surface's reflection, by Fresnel); taking light at about 0.4 a
                // metre, scaled by one less its colour: red first.
                utils::setMaterialProperties(scene, scene.chunks[c].componentHandle, uint8_t(w.seaSlot0 + SEA_CLEAR), 0u,
                                             projv::packSurfaceWord(0.95f, 0.0f, 1.0f, 1.33f), projv::packExtraWord(0.0f, 0.42f, 0u));
                utils::setBlobTiles(blobOf(scene, c), generateSea(x, z, 0.0f, w.seaSlot0));
                w.sea.push_back(c);
            }

        // The islands, generated on every core; a chunk only where there is land.
        const auto t0 = std::chrono::steady_clock::now();
        const std::vector<Island> list = islands();
        const int n = islandsAside();
        std::vector<utils::TileTable> tables(size_t(n * n));
        std::vector<char> anyLand(size_t(n * n), 0);
        uint8_t ground[GROUND_COUNT] = {};
        {   // the slots: interned the same way on each component, so the same numbers
            projv::Scene probe;
            const uint32_t c = addChunk(probe, vec3(0.0f), ISLAND_CHUNK, "probe");
            for (int g = 0; g < GROUND_COUNT; g++)
                ground[g] = utils::internMaterial(probe, probe.components[probe.chunks[c].componentHandle], GROUND_NAMES[g], projv::packColor(GROUND_COLOURS[g]));
        }
        std::vector<std::thread> workers;
        std::atomic<size_t> next{0};
        for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); t++)
            workers.emplace_back([&] {
                for (size_t i; (i = next++) < tables.size();) {
                    bool any = false;
                    tables[i] = generateIsland(list, int(i) % n, int(i) / n, ground, any);
                    anyLand[i] = any ? 1 : 0;
                }
            });
        for (std::thread& t : workers) t.join();
        w.island.assign(size_t(n * n), -1);
        for (size_t i = 0; i < tables.size(); i++) {
            if (!anyLand[i]) continue;
            const int x = int(i) % n, z = int(i) / n;
            const vec3 at = w.seaOrigin + vec3(float(x * ISLAND_CHUNK), -float(ISLAND_FLOOR), float(z * ISLAND_CHUNK)) * VOXEL_SCALE;
            const uint32_t c = addChunk(scene, at, ISLAND_CHUNK, "island " + std::to_string(x) + "," + std::to_string(z));
            projv::ComponentRecord& component = scene.components[scene.chunks[c].componentHandle];
            for (int g = 0; g < GROUND_COUNT; g++)
                w.ground[g] = utils::internMaterial(scene, component, GROUND_NAMES[g], projv::packColor(GROUND_COLOURS[g]));
            utils::setBlobTiles(blobOf(scene, c), std::move(tables[i]));
            w.island[i] = int32_t(c);
        }
        // The shore: what the sea's columns stand over, as generated (the brush's carving does not move it).
        const int columns = seaVoxels();
        w.shore.assign(size_t(columns) * size_t(columns), 1.0f);
        std::atomic<int> row{0};
        std::vector<std::thread> shoreWorkers;
        for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); t++)
            shoreWorkers.emplace_back([&] {
                for (int z; (z = row++) < columns;)
                    for (int x = 0; x < columns; x++) {
                        const float top = landHeight(list, float(x) + 0.5f, float(z) + 0.5f);
                        w.shore[size_t(x) + size_t(columns) * size_t(z)] = top > -0.5f ? -1.0f : std::clamp(-top / 56.0f, 0.0f, 1.0f);
                    }
            });
        for (std::thread& t : shoreWorkers) t.join();
        const int simColumns = columns / SIM_VOXELS;
        w.land.resize(size_t(simColumns) * size_t(simColumns));
        for (int z = 0; z < simColumns; z++)
            for (int x = 0; x < simColumns; x++)
                w.land[size_t(x + simColumns * z)] =
                    landHeight(list, (float(x) + 0.5f) * float(SIM_VOXELS), (float(z) + 0.5f) * float(SIM_VOXELS));
        size_t made = 0;
        for (int32_t c : w.island) made += c >= 0 ? 1 : 0;
        projv::core::info("gpu_edit_scale: {}x{} sea chunks of {}^3; {} island chunks of {}^3 generated in {:.0f} ms", g_sea, g_sea, SEA_CHUNK,
                          made, ISLAND_CHUNK, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return w;
    }

    // ---- The sea's stages -----------------------------------------------------------------------------------------

    struct Sea {
        std::vector<graphics::GpuEditable> edits;   // one a sea chunk, as World::sea
        std::vector<bool> refresh;                  // name every block at its next stage
        graphics::ComputeJob classify, cells;
        gpu::StorageBuffer counts;                  // this frame's: voxels changed per voxel, decided, blocks changed whole, cells blocks
        // The surface (sea.sc): the water's simulation, the shore, the surface a column, and a block column's surface
        // range (now and a frame ago).
        SeaSim water;
        graphics::ComputeJob surface;
        gpu::StorageBuffer shore, columns, ranges[2];
        int range = 0;
        double simTime = 0.0;                       // the time the water has been stepped to
        bool clear = false;                         // the water see-through (T)
        float swell = SWELL_AMPLITUDE;              // metres ([ and ])
        std::vector<uint8_t> solid;                 // the water's solid cells (SeaSim::setSolid), from the islands' tables
        std::deque<gpu::Pending<std::vector<uint8_t>>> pending;
        float time = 0.0f, staged = 0.0f;           // now; the time the chunks hold
        bool paused = false;
    };
    struct Counts {
        uint64_t perVoxel = 0, decided = 0, wholeBlocks = 0, cellsBlocks = 0;
        uint64_t total() const { return perVoxel + 4096ull * wholeBlocks; }
    };

    // The water's cells the land fills, in the simulation's columns [low, high], read from the islands' tables as they
    // are on the CPU (the brush's strokes written back): a band cell is solid when the voxel at its centre is, the tall
    // cell when the voxel just above the band's bottom is.
    void landSolids(Sea& sea, projv::Scene& scene, const World& w, ivec2 low, ivec2 high) {
        const SeaSim::Settings& ss = sea.water.settings();
        const int rows = ss.band + 1, n = islandsAside();
        low = glm::max(low, ivec2(0));
        high = glm::min(high, ivec2(ss.nx - 1, ss.nz - 1));
        for (int z = low.y; z <= high.y; z++)
            for (int x = low.x; x <= high.x; x++) {
                const int vx = x * SIM_VOXELS + SIM_VOXELS / 2, vz = z * SIM_VOXELS + SIM_VOXELS / 2;
                const int32_t chunk = w.island[size_t(vx / ISLAND_CHUNK + n * (vz / ISLAND_CHUNK))];
                const utils::TileTable* table = chunk >= 0 ? &utils::blobTiles(blobOf(scene, uint32_t(chunk))) : nullptr;
                auto land = [&](float metres) {   // from the sea level
                    const int vy = int(std::floor(metres / VOXEL_SCALE)) + ISLAND_FLOOR;
                    if (!table || vy < 0 || vy >= ISLAND_CHUNK) return false;
                    return utils::tileTableVoxel(*table, ivec3(vx % ISLAND_CHUNK, vy, vz % ISLAND_CHUNK), nullptr);
                };
                sea.solid[size_t(x + ss.nx * rows * z)] = land(ss.bandBottom + 0.25f) ? 1 : 0;
                for (int y = 0; y < ss.band; y++)
                    sea.solid[size_t(x + ss.nx * (y + 1 + rows * z))] = land(ss.bandBottom + (float(y) + 0.5f) * ss.h) ? 1 : 0;
            }
        sea.water.setSolid(sea.solid);
    }

    graphics::GpuEditSettings seaSettings() {
        graphics::GpuEditSettings s;
        // The blocks the surface's shell crosses, now and a frame ago: about five a 16 x 16 column of blocks.
        s.cellBlocks = 5 * (SEA_CHUNK / 16) * (SEA_CHUNK / 16) + 4096;
        s.voxelEdits = 0;
        s.editMaps = 1;
        s.candidates = 1;
        // Room for the surface's leaves and bytes from the start, so no frame waits for room (G11).
        s.leafCapacity = 1u << 20;
        s.byteCapacity = 40u << 20;
        return s;
    }

    bool makeSea(Sea& sea, projv::Scene& scene, const World& w, const std::filesystem::path& here) {
        for (uint32_t c : w.sea) {
            sea.edits.emplace_back(scene, c, seaSettings());
            if (!sea.edits.back().valid()) return false;
        }
        sea.refresh.assign(w.sea.size(), true);
        sea.classify = graphics::ComputeJob((here / "shaders" / "sea_classify.spv").string());
        sea.cells = graphics::ComputeJob((here / "shaders" / "sea_cells.spv").string());
        sea.counts = gpu::createStorageBuffer(16, "sea counts");
        sea.surface = graphics::ComputeJob((here / "shaders" / "surface.spv").string());
        const size_t columns = size_t(seaVoxels()) * size_t(seaVoxels()), blockColumns = columns / 256;
        const std::vector<uint8_t> zeros(columns * 16, 0);
        for (int i = 0; i < 2; i++) {
            sea.ranges[i] = gpu::createStorageBuffer(blockColumns * 8, "sea ranges");
            gpu::updateStorageBuffer(sea.ranges[i], 0, std::span<const uint8_t>(zeros.data(), blockColumns * 8));
        }
        sea.shore = gpu::createStorageBuffer(columns * 4, "sea shore");
        sea.columns = gpu::createStorageBuffer(columns * 16, "sea surface");
        if (!sea.classify.valid() || !sea.cells.valid() || !sea.counts.valid() || !sea.surface.valid() || !sea.shore.valid() ||
            !sea.columns.valid())
            return false;

        // The water: a cell every SIM_VOXELS, the swell made at the sea's -x side; still at the sea level; the islands
        // solid where their land stands in a cell's centre (the tall cell: where the land reaches the band).
        SeaSim::Settings ss;
        ss.nx = ss.nz = seaVoxels() / SIM_VOXELS;
        ss.h = float(SIM_VOXELS) * VOXEL_SCALE;
        ss.swell = true;
        ss.swellAmplitude = SWELL_AMPLITUDE;
        if (!sea.water.create(here / "shaders", ss)) return false;
        sea.water.setSurface([](float, float) { return 0.0f; });
        sea.water.fillWithSwell();
        sea.solid.assign(size_t(ss.nx) * size_t(ss.band + 1) * size_t(ss.nz), 0);
        landSolids(sea, scene, w, ivec2(0), ivec2(ss.nx - 1, ss.nz - 1));
        gpu::updateStorageBuffer(sea.shore, 0, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(w.shore.data()), columns * 4));
        gpu::updateStorageBuffer(sea.columns, 0, zeros);
        for (graphics::ComputeJob* j : {&sea.classify, &sea.cells}) j->buffer(0, sea.counts).buffer(1, sea.columns);
        return true;
    }

    constexpr double SIM_STEP = 1.0 / 60.0;

    // The surface, now: the water stepped to it (a fixed 60 Hz), its heights, then the surface between its columns, the
    // foam and the ranges.
    void stageSurface(Sea& sea) {
        const float n = float(seaVoxels());
        int steps = 0;
        while (sea.simTime + SIM_STEP <= double(sea.time) && steps < 2) {
            sea.water.step(float(SIM_STEP));
            sea.simTime += SIM_STEP;
            steps++;
        }
        if (steps == 2) sea.simTime = std::max(sea.simTime, double(sea.time) - SIM_STEP);   // behind (a long frame): slows rather than skips
        sea.water.measureHeights();
        sea.range = 1 - sea.range;
        const SeaSim::Settings& ss = sea.water.settings();
        sea.surface.buffer(0, sea.water.heights()).buffer(1, sea.shore).buffer(2, sea.columns).buffer(3, sea.ranges[sea.range])
            .uniform("surfaceGrid", {float(ss.nx), float(ss.nz), float(SIM_VOXELS), 1.0f / VOXEL_SCALE})
            .uniform("surfaceLook", {SWELL_AMPLITUDE, 0.975f, n, 0.0f})
            .run(ivec3(int(n), int(n), 1));
    }

    // This frame's sea: the surface, then every chunk a block stage, from the surface it holds to now. Not written back.
    void stageSea(Sea& sea, const World& w) {
        static const std::vector<uint8_t> zeros(16, 0);
        gpu::updateStorageBuffer(sea.counts, 0, zeros);
        stageSurface(sea);
        for (graphics::ComputeJob* j : {&sea.classify, &sea.cells})
            j->buffer(2, sea.ranges[sea.range]).buffer(3, sea.ranges[1 - sea.range]);
        for (size_t i = 0; i < sea.edits.size(); i++) {
            if (sea.edits[i].status().outOfCells) sea.refresh[i] = true;   // a frame's cells lost: what it holds is unknown
            const int x = int(i) % g_sea, z = int(i) / g_sea;
            for (graphics::ComputeJob* j : {&sea.classify, &sea.cells}) {
                j->uniform("seaChunk", {float(x * SEA_CHUNK), float(SEA_LEVEL), float(z * SEA_CHUNK), float(w.seaSlot0)});
                j->uniform("seaTime", {sea.time, sea.staged, sea.refresh[i] ? 1.0f : 0.0f, -g_clearDepth / VOXEL_SCALE});
                j->uniform("seaShape", {g_layer, g_flow, float(seaVoxels()), sea.clear ? 1.0f : 0.0f});
            }
            sea.edits[i].editBlocks(sea.classify, ivec3(0), ivec3(SEA_CHUNK / 16, seaRows(), SEA_CHUNK / 16), sea.cells, false);
            sea.refresh[i] = false;
        }
        sea.staged = sea.time;
        sea.pending.push_back(gpu::readback(sea.counts, 0, 16));
    }

    // The frames' counts that have landed, oldest first.
    std::vector<Counts> landedCounts(Sea& sea) {
        std::vector<Counts> out;
        while (!sea.pending.empty() && sea.pending.front().ready()) {
            const std::vector<uint8_t>& b = *sea.pending.front().get();
            uint32_t v[4] = {};
            if (b.size() >= 16) std::memcpy(v, b.data(), 16);
            out.push_back({v[0], v[1], v[2], v[3]});
            sea.pending.pop_front();
        }
        return out;
    }

    void destroySea(Sea& sea) {
        for (graphics::GpuEditable& e : sea.edits) e.destroy();
        sea.water.destroy();
        for (graphics::ComputeJob* j : {&sea.classify, &sea.cells, &sea.surface}) j->destroy();
        for (gpu::StorageBuffer* b : {&sea.counts, &sea.shore, &sea.columns, &sea.ranges[0], &sea.ranges[1]})
            if (b->valid()) gpu::destroy(*b);
    }

    // ---- The brush (written back; as example 35's) ----------------------------------------------------------------

    int dist2(ivec3 a, ivec3 b) {
        const ivec3 d = a - b;
        return d.x * d.x + d.y * d.y + d.z * d.z;
    }
    struct Reach {
        size_t index = 0;   // into World::island
        ivec3 local{0};
        std::vector<ivec3> blocks;
    };
    // The island chunks a sphere (in the islands' voxels: x, z the sea's, y from ISLAND_FLOOR below the sea level)
    // reaches, and their blocks it reaches.
    std::vector<Reach> reach(const World& w, ivec3 centre, int radius) {
        std::vector<Reach> out;
        const int n = islandsAside(), r2 = radius * radius;
        auto chunkOf = [](int v) { return v < 0 ? -1 - (-1 - v) / ISLAND_CHUNK : v / ISLAND_CHUNK; };
        if (centre.y + radius < 0 || centre.y - radius >= ISLAND_CHUNK) return out;
        for (int cz = std::max(0, chunkOf(centre.z - radius)); cz <= std::min(n - 1, chunkOf(centre.z + radius)); cz++)
            for (int cx = std::max(0, chunkOf(centre.x - radius)); cx <= std::min(n - 1, chunkOf(centre.x + radius)); cx++) {
                if (w.island[size_t(cx + n * cz)] < 0) continue;
                Reach r;
                r.index = size_t(cx + n * cz);
                r.local = centre - ivec3(cx * ISLAND_CHUNK, 0, cz * ISLAND_CHUNK);
                const ivec3 b0 = glm::clamp(ivec3(glm::floor(vec3(r.local - radius) / 16.0f)), ivec3(0), ivec3(ISLAND_CHUNK / 16 - 1));
                const ivec3 b1 = glm::clamp(ivec3(glm::floor(vec3(r.local + radius) / 16.0f)), ivec3(0), ivec3(ISLAND_CHUNK / 16 - 1));
                for (int z = b0.z; z <= b1.z; z++)
                    for (int y = b0.y; y <= b1.y; y++)
                        for (int x = b0.x; x <= b1.x; x++) {
                            const ivec3 b(x, y, z), lo = b * 16;
                            if (dist2(glm::clamp(r.local, lo, lo + 15), r.local) <= r2) r.blocks.push_back(b);
                        }
                if (!r.blocks.empty()) out.push_back(std::move(r));
            }
        return out;
    }
    struct Brush {
        graphics::ComputeJob classify, cells;
        struct Held {
            graphics::GpuEditable edit;
            int idle = 0;
        };
        std::map<size_t, Held> held;
        int radius = 48;
        uint64_t strokes = 0;
    };
    graphics::GpuEditSettings brushSettings() {
        graphics::GpuEditSettings s;
        s.cellBlocks = 2048;
        s.voxelEdits = 0;
        s.editMaps = 1;
        s.candidates = 8192;
        s.leafCapacity = 48 * 1024;
        s.byteCapacity = 3u << 20;
        return s;
    }
    void stroke(Brush& brush, projv::Scene& scene, const World& w, ivec3 centre, int radius, bool fill) {
        for (Reach& r : reach(w, centre, radius)) {
            auto it = brush.held.find(r.index);
            if (it == brush.held.end()) {
                Brush::Held h;
                h.edit = graphics::GpuEditable(scene, uint32_t(w.island[r.index]), brushSettings());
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
    void finishBrush(Brush& brush, projv::Scene& scene, const projv::GPUData& gpuData, int releaseAfter) {
        for (auto it = brush.held.begin(); it != brush.held.end();) {
            it->second.edit.finish(scene, gpuData);
            if (++it->second.idle > releaseAfter && it->second.edit.release(scene)) it = brush.held.erase(it);
            else ++it;
        }
    }

    // ---- The program ----------------------------------------------------------------------------------------------

    struct Demo {
        World world;
        Sea sea;
        Brush brush;
        float yaw = 0.7f, pitch = 0.32f, distance = 0.0f;
        double logAge = 0.0, editMs = 0.0, drawMs = 0.0;
        int logFrames = 0;
        Counts counted;
        int countedFrames = 0;
        float splashCooldown = 0.0f;
        ivec2 landLow{0}, landHigh{0};   // the water's columns the brush changed the land in
        float landUntil = 0.0f, landAge = 0.0f;
    };

    void gpuTimes(double& compute, double& render) {
        compute = render = 0.0;
        for (const gpu::PassTime& p : gpu::frameStats().passes) {
            if (p.view == gpu::COMPUTE_BEFORE) compute += p.gpuMs;
            else if (p.view != gpu::COMPUTE_AFTER) render += p.gpuMs;
        }
    }

    void placeCamera(projv::CameraView& view, const Demo& demo) {
        const vec3 target(0.0f, -6.0f, 0.0f);
        view.position = target + demo.distance * vec3(std::cos(demo.pitch) * std::cos(demo.yaw), std::sin(demo.pitch),
                                                      std::cos(demo.pitch) * std::sin(demo.yaw));
        view.forward = glm::normalize(target - view.position);
    }

    bool startScene(projv::Application& app, Demo& demo) {
        const std::filesystem::path here = projv::core::executableDirectory();
        auto& scene = app.world.ctx().emplace<projv::Scene>();
        demo.world = buildScene(scene);
        demo.distance = 1.05f * float(seaVoxels()) * VOXEL_SCALE;
        demo.brush.classify = graphics::ComputeJob((here / "shaders" / "brush_classify.spv").string());
        demo.brush.cells = graphics::ComputeJob((here / "shaders" / "brush_cells.spv").string());
        if (!makeSea(demo.sea, scene, demo.world, here) || !demo.brush.classify.valid() || !demo.brush.cells.valid()) {
            projv::core::error("gpu_edit_scale: the chunks or their jobs did not load");
            return false;
        }
        gpu::setViewName(gpu::COMPUTE_BEFORE, "gpu edits");
        gpu::setProfiling(true);
        return true;
    }

    void startup(projv::Application& app) {
        auto& window = app.world.ctx().emplace<graphics::RenderInstance>();
        window.initialize(2560, 1440, "ProjectV GPU Edit Scale");
        graphics::installPlatform(app, window);
        projv::ui::installUi(app, window);
        Demo& demo = app.world.ctx().emplace<Demo>();
        if (!startScene(app, demo)) {
            app.closeRequested = true;
            return;
        }
        graphics::installBasicRenderer(app, window);
        app.world.ctx().get<graphics::BasicRenderer>().options.smoothNormals = true;
        graphics::installSceneGpu(app);
    }

    std::string millions(double v) {
        char s[32];
        std::snprintf(s, sizeof s, "%.1f M", v / 1e6);
        return s;
    }

    void update(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        const auto& input = app.world.ctx().get<projv::Input>();
        auto& window = app.world.ctx().get<graphics::RenderInstance>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        if (input.pressed(projv::Key::Escape)) app.closeRequested = true;
        if (input.pressed(projv::Key::Space)) demo.sea.paused = !demo.sea.paused;
        if (input.pressed(projv::Key::N)) {
            bool& smooth = app.world.ctx().get<graphics::BasicRenderer>().options.smoothNormals;
            smooth = !smooth;
        }
        if (input.pressed(projv::Key::T)) {   // the water see-through: the renderer's transparency, and every water voxel clear
            demo.sea.clear = !demo.sea.clear;
            app.world.ctx().get<graphics::BasicRenderer>().options.transparency = demo.sea.clear;
            demo.sea.refresh.assign(demo.sea.refresh.size(), true);
        }
        if (input.pressed(projv::Key::LeftBracket) || input.pressed(projv::Key::RightBracket)) {
            demo.sea.swell = std::clamp(demo.sea.swell * (input.pressed(projv::Key::RightBracket) ? 1.4f : 1.0f / 1.4f), 0.05f, 2.0f);
            demo.sea.water.setSwell(demo.sea.swell);
            projv::core::info("gpu_edit_scale: the swell {:.2f} m high (its amplitude), {:.0f} m long", demo.sea.swell,
                              demo.sea.water.settings().swellLength);
        }
        const float dt = app.time().unscaledDelta;
        demo.splashCooldown -= dt;
        if (!demo.sea.paused) demo.sea.time += std::min(dt, 0.1f);
        const float extent = float(seaVoxels()) * VOXEL_SCALE;
        if (input.down(projv::Key::A)) demo.yaw -= 0.8f * dt;
        if (input.down(projv::Key::D)) demo.yaw += 0.8f * dt;
        if (input.down(projv::Key::W)) demo.distance = std::max(0.05f * extent, demo.distance - 0.5f * extent * dt);
        if (input.down(projv::Key::S)) demo.distance = std::min(2.0f * extent, demo.distance + 0.5f * extent * dt);
        if (input.down(projv::Key::R)) demo.pitch = std::min(1.45f, demo.pitch + 0.6f * dt);
        if (input.down(projv::Key::F)) demo.pitch = std::max(-0.6f, demo.pitch - 0.6f * dt);
        if (input.scroll.y != 0.0f)
            demo.brush.radius = std::clamp(int(float(demo.brush.radius) * std::pow(1.15f, input.scroll.y)), BRUSH_MIN, BRUSH_MAX);
        auto& view = app.world.ctx().get<projv::CameraView>();
        placeCamera(view, demo);

        // The brush, aimed through the CPU's tables (the islands, every stroke written back; the sea is not).
        const bool carve = input.down(projv::MouseButton::Left), fill = input.down(projv::MouseButton::Right);
        if ((carve || fill) && !input.wantCaptureMouse) {
            const vec2 size(window.getWindowResolution());
            const vec3 dir = utils::rayDirectionThroughImage(input.cursor / size, size, view.forward, view.verticalFovDegrees);
            const utils::VoxelPick pick = utils::pickVoxel(scene, view.position, dir);
            const bool onSea = pick.hit && std::find(demo.world.sea.begin(), demo.world.sea.end(), uint32_t(pick.chunk)) != demo.world.sea.end();
            if (onSea && demo.splashCooldown <= 0.0f) {   // the sea is shown only: a stroke on it splashes the water
                const vec3 at = pick.worldPosition - demo.world.seaOrigin;   // metres from the sea's corner, at its level
                demo.sea.water.splash(vec3(at.x, 0.0f, at.z), 0.75f + float(demo.brush.radius) * VOXEL_SCALE * 0.5f, 2.5f);
                demo.splashCooldown = 0.12f;
            }
            if (pick.hit && !onSea) {
                const vec3 local = (pick.worldPosition - demo.world.seaOrigin) / VOXEL_SCALE + vec3(0.0f, float(ISLAND_FLOOR), 0.0f);
                stroke(demo.brush, scene, demo.world, ivec3(glm::floor(local)), demo.brush.radius, fill && !carve);
                // The water's solids there, again once the stroke is written back (for a second after the last).
                const ivec2 a = ivec2(int(local.x) - demo.brush.radius, int(local.z) - demo.brush.radius) / SIM_VOXELS;
                const ivec2 b = ivec2(int(local.x) + demo.brush.radius, int(local.z) + demo.brush.radius) / SIM_VOXELS;
                demo.landLow = demo.landUntil > 0.0f ? glm::min(demo.landLow, a) : a;
                demo.landHigh = demo.landUntil > 0.0f ? glm::max(demo.landHigh, b) : b;
                demo.landUntil = 1.0f;
            }
        }
        if (demo.landUntil > 0.0f) {
            demo.landUntil -= dt;
            demo.landAge += dt;
            if (demo.landAge >= 0.1f || demo.landUntil <= 0.0f) {
                landSolids(demo.sea, scene, demo.world, demo.landLow, demo.landHigh);
                demo.landAge = 0.0f;
            }
        }

        double compute = 0.0, render = 0.0;
        gpuTimes(compute, render);
        demo.editMs += compute;
        demo.drawMs += render;
        for (const Counts& c : landedCounts(demo.sea)) {
            demo.counted.perVoxel += c.perVoxel;
            demo.counted.decided += c.decided;
            demo.counted.wholeBlocks += c.wholeBlocks;
            demo.countedFrames++;
        }
        demo.logFrames++;
        demo.logAge += dt;
        if (demo.logAge >= 1.0) {
            const double f = std::max(1, demo.countedFrames);
            const Counts& c = demo.counted;
            projv::core::info("gpu_edit_scale: {} fps; voxels changed a frame: {} per voxel (of {} decided) + {} in whole blocks = {}; "
                              "{} a second; on the GPU, edits {:.2f} ms, drawing {:.2f} ms; {} island chunks held",
                              demo.logFrames, millions(double(c.perVoxel) / f), millions(double(c.decided) / f),
                              millions(4096.0 * double(c.wholeBlocks) / f), millions(double(c.total()) / f),
                              millions(double(c.total()) / demo.logAge), demo.editMs / demo.logFrames, demo.drawMs / demo.logFrames,
                              demo.brush.held.size());
            demo.logAge = demo.editMs = demo.drawMs = 0.0;
            demo.logFrames = demo.countedFrames = 0;
            demo.counted = {};
        }
    }

    // After the scene's flush, before the views: the sea's stages, then every chunk's frame end.
    void render(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        const projv::GPUData* gpuData = app.world.ctx().find<projv::GPUData>();
        if (gpuData == nullptr) return;
        if (demo.sea.time != demo.sea.staged || demo.sea.refresh[0]) stageSea(demo.sea, demo.world);
        for (graphics::GpuEditable& e : demo.sea.edits) e.finish(scene, *gpuData);
        finishBrush(demo.brush, scene, *gpuData, 120);
    }

    void shutdown(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        destroySea(demo.sea);
        demo.brush.held.clear();
        demo.brush.classify.destroy();
        demo.brush.cells.destroy();
    }

    // ---- --bench --------------------------------------------------------------------------------------------------

    constexpr int BENCH_WARM = 90, BENCH_FRAMES = 240;
    struct Bench {
        int frame = 0;
        std::vector<double> edit, draw;
        std::vector<Counts> counts;
        std::map<std::string, std::vector<double>> passes;
        int frames = BENCH_WARM + BENCH_FRAMES;
        const char* capture = nullptr;
        gpu::Texture copy;
        gpu::Target target;
        gpu::Pending<gpu::Image> image;
        gpu::Pending<std::vector<uint8_t>> heights;
    };
    double median(std::vector<double> v) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    }

    void benchStartup(projv::Application& app) {
        auto& window = app.world.ctx().emplace<graphics::RenderInstance>();
        if (!window.initializeHeadless(2560, 1440)) std::exit(2);
        window.wantFrameTexture(true);   // headless: the basic renderer's pass draws into a texture, and is timed
        graphics::installPlatform(app, window);
        Demo& demo = app.world.ctx().emplace<Demo>();
        app.world.ctx().emplace<Bench>();
        if (!startScene(app, demo)) std::exit(2);
        graphics::installBasicRenderer(app, window);
        app.world.ctx().get<graphics::BasicRenderer>().options.smoothNormals = true;
        graphics::installSceneGpu(app);
        Bench& b = app.world.ctx().get<Bench>();
        b.capture = std::getenv("SCALE_CAPTURE");
        if (const char* f = std::getenv("SCALE_FRAMES")) b.frames = std::max(BENCH_WARM + 1, std::atoi(f));
        if (const char* look = std::getenv("SCALE_LOOK")) std::sscanf(look, "%f,%f,%f", &demo.yaw, &demo.pitch, &demo.distance);
        if (const char* c = std::getenv("SCALE_CLEAR"); c && std::atoi(c) != 0) {
            demo.sea.clear = true;
            app.world.ctx().get<graphics::BasicRenderer>().options.transparency = true;
        }
        if (const char* a = std::getenv("SCALE_SWELL")) {
            demo.sea.swell = float(std::atof(a));
            demo.sea.water.setSwell(demo.sea.swell);
        }
        if (const char* d = std::getenv("SCALE_CLEAR_DEPTH")) g_clearDepth = float(std::atof(d));
        if (const char* r = std::getenv("SCALE_REFRACTION")) app.world.ctx().get<graphics::BasicRenderer>().options.refraction = std::atoi(r) != 0;
    }

    void benchUpdate(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        Bench& b = app.world.ctx().get<Bench>();
        demo.sea.time += 1.0f / 60.0f;
        placeCamera(app.world.ctx().get<projv::CameraView>(), demo);
        double compute = 0.0, render = 0.0;
        gpuTimes(compute, render);
        const std::vector<Counts> landed = landedCounts(demo.sea);
        if (b.frame >= BENCH_WARM) {
            b.edit.push_back(compute);
            b.draw.push_back(render);
            b.counts.insert(b.counts.end(), landed.begin(), landed.end());
            std::map<std::string, double> frame;
            for (const gpu::PassTime& p : gpu::frameStats().passes) frame[p.name] += p.gpuMs;
            for (const auto& [name, ms] : frame) b.passes[name].push_back(ms);
        }
        if (++b.frame < b.frames) return;
        if (b.capture) {   // the next frame drawn into a texture of ours (the window's output), then read back
            auto& window = app.world.ctx().get<graphics::RenderInstance>();
            if (!b.copy.valid()) {
                const vec2 size(window.getWindowResolution());
                b.copy = gpu::createTexture({.width = int(size.x), .height = int(size.y), .format = gpu::Format::RGBA8,
                                             .flags = gpu::RenderTarget | gpu::ReadBack});
                b.target = gpu::createTarget(std::span(&b.copy, 1));
                window.setFrameOutput(b.target, {});
                return;
            }
            if (!b.image.valid()) {
                window.clearFrameOutput();
                b.image = gpu::readback(b.copy);
                const SeaSim::Settings& ss = demo.sea.water.settings();
                b.heights = gpu::readback(demo.sea.water.heights(), 0, size_t(ss.nx) * size_t(ss.nz) * 4);
                return;
            }
            if (!b.image.ready() && !b.image.failed() && b.frame < b.frames + 20) return;
            if (const gpu::Image* im = b.image.get()) {
                std::vector<uint8_t> texels = im->texels;
                for (size_t i = 3; i < texels.size(); i += 4) texels[i] = 255;
                const bool ok = stbi_write_png(b.capture, im->width, im->height, 4, texels.data(), im->width * 4) != 0;
                std::printf("capture: %s %s\n", b.capture, ok ? "written" : "NOT written");
                // And the water's heights from above, -1 m black to +1 m white, land red (beside it, _heights.png).
                if (const std::vector<uint8_t>* hb = b.heights.get()) {
                    const SeaSim::Settings& ss = demo.sea.water.settings();
                    const float* h = reinterpret_cast<const float*>(hb->data());
                    std::vector<uint8_t> px(size_t(ss.nx) * size_t(ss.nz) * 3);
                    for (int z = 0; z < ss.nz; z++)
                        for (int x = 0; x < ss.nx; x++) {
                            const size_t i = size_t(x + ss.nx * z);
                            const bool land = demo.sea.solid[size_t(x + ss.nx * (ss.band + 1) * z) + size_t(ss.nx) * size_t(ss.band * 4 / 5 + 1)] != 0;
                            const uint8_t g = uint8_t(std::clamp((h[i] + 1.0f) * 127.5f, 0.0f, 255.0f));
                            px[i * 3] = land ? 200 : g;
                            px[i * 3 + 1] = land ? 40 : g;
                            px[i * 3 + 2] = land ? 40 : g;
                        }
                    const std::string path = std::string(b.capture) + "_heights.png";
                    stbi_write_png(path.c_str(), ss.nx, ss.nz, 3, px.data(), ss.nx * 3);
                }
            } else {
                std::printf("capture: the frame did not read back\n");
            }
            gpu::destroy(b.target);
            gpu::destroy(b.copy);
        }
        Counts sum;
        for (const Counts& c : b.counts) {
            sum.perVoxel += c.perVoxel;
            sum.decided += c.decided;
            sum.wholeBlocks += c.wholeBlocks;
            sum.cellsBlocks += c.cellsBlocks;
        }
        const double n = double(std::max<size_t>(1, b.counts.size()));
        std::printf("\ngpu_edit_scale --bench: %dx%d sea chunks of %d^3 (%d x %d x %d voxels of sea), 2560x1440, the basic renderer\n",
                    g_sea, g_sea, SEA_CHUNK, seaVoxels(), SEA_LEVEL + SEA_TOP, seaVoxels());
        std::printf("  on the GPU: edits %.2f ms, drawing %.2f ms a frame (medians of %d frames)\n", median(b.edit), median(b.draw), BENCH_FRAMES);
        std::printf("  voxels changed a frame: %.1f M per voxel (of %.1f M decided, in %.0f blocks) + %.1f M in whole blocks (%.0f blocks) = %.1f M\n",
                    double(sum.perVoxel) / n / 1e6, double(sum.decided) / n / 1e6, double(sum.cellsBlocks) / n,
                    4096.0 * double(sum.wholeBlocks) / n / 1e6, double(sum.wholeBlocks) / n, double(sum.total()) / n / 1e6);
        for (const auto& [name, ms] : b.passes)
            if (median(ms) >= 0.05) std::printf("    %-28s %.2f ms\n", name.c_str(), median(ms));
        app.closeRequested = true;
    }

    void benchRender(projv::Application& app) { render(app); }

    // ---- --headless-check -----------------------------------------------------------------------------------------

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

    // The voxels that differ between two tables, over the rows the sea reaches (on every core).
    uint64_t voxelsDiffering(const utils::TileTable& a, const utils::TileTable& b) {
        const int blocks = SEA_CHUNK / 16, rows = seaRows();
        std::atomic<uint64_t> total{0};
        std::atomic<int> next{0};
        std::vector<std::thread> workers;
        for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); t++)
            workers.emplace_back([&] {
                utils::TileBlockCells ca, cb;
                uint64_t mine = 0;
                for (int i; (i = next++) < blocks * blocks * rows;) {
                    const ivec3 block(i % blocks, (i / blocks) % rows, i / (blocks * rows));
                    utils::readTileBlock(a, block, ca);
                    utils::readTileBlock(b, block, cb);
                    for (size_t k = 0; k < ca.size(); k++) mine += ca[k] != cb[k] ? 1 : 0;
                }
                total += mine;
            });
        for (std::thread& t : workers) t.join();
        return total;
    }

    int headlessCheck() {
        const std::filesystem::path here = projv::core::executableDirectory();
        graphics::RenderInstance ri;
        if (!ri.initializeHeadless(64, 64)) return 2;
        int failures = 0;
        auto check = [&](bool ok, const std::string& what) {
            std::printf("%s: %s\n", ok ? "ok" : "FAIL", what.c_str());
            if (!ok) failures++;
            return ok;
        };
        g_sea = 1;
        projv::Application app;
        Demo demo;
        projv::Scene scene;
        demo.world = buildScene(scene);
        demo.brush.classify = graphics::ComputeJob((here / "shaders" / "brush_classify.spv").string());
        demo.brush.cells = graphics::ComputeJob((here / "shaders" / "brush_cells.spv").string());
        check(makeSea(demo.sea, scene, demo.world, here) && demo.brush.classify.valid() && demo.brush.cells.valid(), "the chunks and the jobs load");
        if (failures) return 1;
        projv::GPUData gpuData = graphics::createTexturesForScene(scene);
        graphics::GpuEditable& sea = demo.sea.edits[0];
        auto frame = [&](bool stage) {
            graphics::flushSceneUpdates(scene, gpuData);
            if (stage) stageSea(demo.sea, demo.world);
            sea.finish(scene, gpuData);
            finishBrush(demo.brush, scene, gpuData, 1000);
            gpu::frame();
        };
        auto settle = [&] {   // no stage until the last encode's sizes are back
            for (int i = 0; i < 8; i++) frame(false);
        };
        // Six seconds of sea, a frame at a time: the swell made, rolling in.
        for (int i = 0; i < 360; i++) {
            demo.sea.time += 1.0f / 60.0f;
            frame(true);
        }
        settle();
        landedCounts(demo.sea);
        utils::TileTable before, after;
        check(!sea.status().outOfCells && readTable(sea.table(), sea.status(), before), "the sea's table read back after 360 frames");
        std::printf("the sea's table: %u leaves, %u bytes\n", sea.status().sizes.leaves, sea.status().sizes.bytes);
        // One frame more: the voxels it changed, counted on the GPU, against the two tables compared.
        demo.sea.time += 1.0f / 60.0f;
        frame(true);
        settle();
        const std::vector<Counts> landed = landedCounts(demo.sea);
        check(landed.size() == 1 && readTable(sea.table(), sea.status(), after), "the next frame's table and counts read back");
        if (landed.size() == 1) {
            const uint64_t differ = voxelsDiffering(before, after);
            const Counts& c = landed[0];
            check(differ == c.total() && c.perVoxel > 0 && c.wholeBlocks > 0,
                  "the counts are the voxels that changed: " + std::to_string(c.perVoxel) + " per voxel + " + std::to_string(c.wholeBlocks) +
                      " whole blocks (" + std::to_string(4096ull * c.wholeBlocks) + ") = " + std::to_string(c.total()) +
                      "; the tables differ in " + std::to_string(differ));
        }
        // The sea against its surface, read back (surface.comp's), the voxels decided on the CPU: sampled near the
        // surface, where they are decided one by one.
        std::vector<float> surface;
        {
            const auto back = gpu::readback(demo.sea.columns, 0, size_t(SEA_CHUNK) * SEA_CHUNK * 16);
            for (int i = 0; i < 10 && !back.ready(); i++) gpu::frame();
            if (back.ready()) {
                surface.resize(back.get()->size() / 4);
                std::memcpy(surface.data(), back.get()->data(), back.get()->size());
            }
        }
        if (check(surface.size() == size_t(SEA_CHUNK) * SEA_CHUNK * 4, "the sea's surface read back")) {
            const float t = demo.sea.time;
            uint64_t sampled = 0, wrong = 0, foamy = 0;
            float lowest = 1e9f, highest = -1e9f;
            for (uint32_t i = 0; i < 400000; i++) {
                const uint32_t h = seaHashU(i, 17u, 3u);
                const int x = int(h % SEA_CHUNK), z = int((h >> 10) % SEA_CHUNK);
                const float* col = &surface[(size_t(x) + size_t(SEA_CHUNK) * size_t(z)) * 4];
                lowest = std::min(lowest, col[0]);
                highest = std::max(highest, col[0]);
                foamy += col[1] > 0.3f ? 1 : 0;
                const ivec3 v(x, int(std::floor(col[0])) - int(seaHashU(i, 5u, 9u) % 40u) + 2, z);
                uint8_t slot = 0;
                const bool set = utils::tileTableVoxel(after, v + ivec3(0, SEA_LEVEL, 0), &slot);
                const uint32_t want = seaVoxel(v, col[0], col[1], col[2], t);
                sampled++;
                wrong += (set != (want != 0)) || (set && slot != uint32_t(demo.world.seaSlot0) + want - 1u) ? 1 : 0;
            }
            check(wrong * 1000 <= sampled, "the sea's voxels are its surface's, on the CPU: " + std::to_string(wrong) + " of " +
                                               std::to_string(sampled) + " sampled near the surface differ");
            check(highest - lowest > 4.0f && highest - lowest < 40.0f,
                  "the swell is there: the surface spans " + std::to_string(lowest) + " to " + std::to_string(highest) + " voxels, foam on " +
                      std::to_string(foamy) + " of the columns sampled");
        }
        // A splash, in open water: the water there moves more than at a place the swell moves alike (as far along it,
        // 12 m aside), and stays bounded.
        {
            const SeaSim::Settings& ss = demo.sea.water.settings();
            auto heights = [&](std::vector<float>& out) {
                const auto back = gpu::readback(demo.sea.water.heights(), 0, size_t(ss.nx) * size_t(ss.nz) * 4);
                for (int i = 0; i < 10 && !back.ready(); i++) frame(false);
                if (!back.ready()) return false;
                out.resize(size_t(ss.nx) * size_t(ss.nz));
                std::memcpy(out.data(), back.get()->data(), out.size() * 4);
                return true;
            };
            vec2 at(0.0f), alike(0.0f);   // metres
            const int aside = 12 * int(1.0f / VOXEL_SCALE);
            for (int k = 0; k < 4096 && at.x == 0.0f; k++) {
                const int x = SEA_CHUNK / 4 + int(seaHashU(uint32_t(k), 1u, 2u) % uint32_t(SEA_CHUNK / 2));
                const int z = SEA_CHUNK / 5 + int(seaHashU(uint32_t(k), 3u, 4u) % uint32_t(SEA_CHUNK * 3 / 5 - aside));
                auto open = [&](int cx, int cz) {   // no land within 6 m
                    for (int dz = -96; dz <= 96; dz += 16)
                        for (int dx = -96; dx <= 96; dx += 16)
                            if (demo.world.shore[size_t(std::clamp(cx + dx, 0, SEA_CHUNK - 1)) + size_t(SEA_CHUNK) * size_t(std::clamp(cz + dz, 0, SEA_CHUNK - 1))] < 1.0f) return false;
                    return true;
                };
                if (open(x, z) && open(x, z + aside)) {
                    at = vec2(float(x), float(z)) * VOXEL_SCALE;
                    alike = vec2(float(x), float(z + aside)) * VOXEL_SCALE;
                }
            }
            std::vector<float> was, now;
            const bool read = heights(was);
            demo.sea.water.splash(vec3(at.x, 0.0f, at.y), 2.0f, 2.5f);
            for (int i = 0; i < 30; i++) {
                demo.sea.time += 1.0f / 60.0f;
                frame(true);
            }
            float moved = 0.0f, swell = 0.0f, most = 0.0f;
            if (read && heights(now))
                for (int z = 0; z < ss.nz; z++)
                    for (int x = 0; x < ss.nx; x++) {
                        const size_t i = size_t(x + ss.nx * z);
                        const vec2 p = (vec2(float(x), float(z)) + 0.5f) * ss.h;
                        most = std::max(most, std::abs(now[i]));
                        if (glm::length(p - at) < 3.0f) moved = std::max(moved, std::abs(now[i] - was[i]));
                        if (glm::length(p - alike) < 3.0f) swell = std::max(swell, std::abs(now[i] - was[i]));
                    }
            check(at.x > 0.0f && moved > swell + 0.05f && most < 2.0f,
                  "a splash moves the water: " + std::to_string(moved) + " m within 3 m of it in half a second, " + std::to_string(swell) +
                      " m where only the swell moves it; the highest water anywhere " + std::to_string(most) + " m");
        }
        // A brush stroke on an island, written back.
        {
            int index = -1;
            for (size_t i = 0; i < demo.world.island.size() && index < 0; i++)
                if (demo.world.island[i] >= 0) index = int(i);
            const int n = islandsAside();
            const ivec3 corner((index % n) * ISLAND_CHUNK, 0, (index / n) * ISLAND_CHUNK);
            const ivec3 centre = corner + ivec3(ISLAND_CHUNK / 2, ISLAND_FLOOR - 40, ISLAND_CHUNK / 2);
            frame(false);
            stroke(demo.brush, scene, demo.world, centre, 30, true);
            frame(false);
            for (int i = 0; i < 16; i++) frame(false);
            const utils::TileTable& blob = utils::blobTiles(blobOf(scene, uint32_t(demo.world.island[size_t(index)])));
            uint8_t slot = 0;
            const bool set = utils::tileTableVoxel(blob, centre - corner, &slot);
            check(demo.brush.held.size() == 1 && demo.brush.held.begin()->second.edit.writeBacks() > 0 && set && slot == demo.world.ground[Clay],
                  "a brush stroke on an island is written back to the CPU");
        }
        // A beach carved away: the water's cells there open, start dry, and the sea runs in.
        {
            const SeaSim::Settings& ss = demo.sea.water.settings();
            const int rows = ss.band + 1, row = int((-1.0f - ss.bandBottom) / ss.h);   // the band row 1 m under the sea level
            ivec2 beach(-1);
            for (int z = 8; z < ss.nz - 8 && beach.x < 0; z++)
                for (int x = 8; x < ss.nx - 8 && beach.x < 0; x++) {
                    const float top = demo.world.land[size_t(x + ss.nx * z)];
                    if (top > 4.0f && top < 12.0f && demo.sea.solid[size_t(x + ss.nx * (row + 1 + rows * z))]) beach = ivec2(x, z);
                }
            const ivec3 centre(beach.x * SIM_VOXELS + SIM_VOXELS / 2, ISLAND_FLOOR, beach.y * SIM_VOXELS + SIM_VOXELS / 2);
            stroke(demo.brush, scene, demo.world, centre, 56, false);
            for (int i = 0; i < 20; i++) frame(false);
            landSolids(demo.sea, scene, demo.world, beach - 8, beach + 8);
            const bool opened = beach.x >= 0 && demo.sea.solid[size_t(beach.x + ss.nx * (row + 1 + rows * beach.y))] == 0;
            auto phiThere = [&] {
                const size_t i = size_t(beach.x + ss.nx * (row + ss.band * beach.y));
                const auto back = gpu::readback(demo.sea.water.phi(), i * 4, 4);
                for (int k = 0; k < 10 && !back.ready(); k++) frame(false);
                float v = 0.0f;
                if (back.ready()) std::memcpy(&v, back.get()->data(), 4);
                return v;
            };
            const float dry = phiThere();
            for (int i = 0; i < 180; i++) {
                demo.sea.time += 1.0f / 60.0f;
                frame(true);
            }
            const float wet = phiThere();
            check(opened && dry > 0.0f && wet < 0.0f, "a beach carved away lets the sea in: the cell 1 m under the sea level there " +
                                                          std::string(opened ? "opened" : "did NOT open") + ", its level set " +
                                                          std::to_string(dry) + " m at once, " + std::to_string(wet) + " m 3 s later");
        }
        destroySea(demo.sea);
        demo.brush.held.clear();
        demo.brush.classify.destroy();
        demo.brush.cells.destroy();
        graphics::destroyGPUData(gpuData);
        std::printf("%s: %d\n", failures == 0 ? "PASS" : "FAIL", failures);
        return failures == 0 ? 0 : 1;
    }
}

int main(int argc, char** argv) {
    bool headless = false, bench = false;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--headless-check") == 0) headless = true;
        else if (std::strcmp(argv[i], "--bench") == 0) bench = true;
        else if (std::strcmp(argv[i], "--sea") == 0 && i + 1 < argc) g_sea = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--layer") == 0 && i + 1 < argc) g_layer = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--flow") == 0 && i + 1 < argc) g_flow = float(std::atof(argv[++i]));
    }
    if (g_sea < 1 || g_sea > 3 || g_layer < 6.0f || g_layer > 200.0f) {
        std::fprintf(stderr, "gpu_edit_scale: --sea takes 1 to 3 chunks a side, --layer 6 to 200 voxels\n");
        return 2;
    }
    for (int i = 1; i < argc; i++)
        if (std::strcmp(argv[i], "--sim-check") == 0) return seaSimCheck(projv::core::executableDirectory() / "shaders");
    if (headless) return headlessCheck();
    projv::Application app;
    if (bench) {
        app.addSystem(projv::Stage::Startup, "startup", benchStartup);
        app.addSystem(projv::Stage::Update, "bench", benchUpdate);
        app.addSystem(projv::Stage::Render, "gpu edits", benchRender, {.before = "basic renderer", .after = "scene gpu"});
        app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
        app.run();
        return 0;
    }
    projv::ui::setCommandLine(argc, argv);
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "gpu edit scale", update);
    app.addSystem(projv::Stage::Render, "gpu edits", render, {.before = "basic renderer", .after = "scene gpu"});
    app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
    app.run();
    return 0;
}
