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
// (the basic renderer's transparency: one clear slot, tinted and absorbing with depth, refracting); [ and ] the swell's
// height; M the smoothed normals' sharpness; B puts the boat (a dinghy floating on the simulation) back; Backspace restarts the water; Delete restarts everything,
// the land as generated; C first person (a walker on the land, pushed by the water: the mouse looks, WASD walks, Shift
// runs, Space jumps); , and . vorticity confinement's strength; Esc quits.
//   --world W          bay (the default: an island with a valley to flood), coast (cliffs, arches, stacks, a sea cave)
//                      atoll (a ring reef round a lagoon), whirlpool (a basin draining through a hole in its floor,
//                      water poured in along its wall; [ and ] its speed, 1 to 18 m/s) or gorge (a river fills a
//                      reservoir that leaves by a pipe through its dam and a waterfall over it, down a gorge to the
//                      sea; [ and ] the river's speed)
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
    constexpr int SEA_TOP = 112;                  // voxels above the sea level the highest wave reaches (sea.sc), and more
    constexpr int ISLAND_CHUNK = 256;             // an island chunk's voxels a side
    constexpr int ISLAND_FLOOR = 128;             // voxels below the sea level an island chunk starts
    int g_sea = 1;                                // sea chunks a side (--sea)
    float g_normalFalloff = 0.8f;                 // the smoothed normals' (BasicRendererOptions::normalFalloff): sharp crests
    constexpr int SIM_VOXELS = 8;                 // voxels a side of the simulation's cells (sea_sim.h: 1/2 m)
    // The land the water's particles meet, at the voxel (flip_land.sc): a sea column's voxels in the simulation's band
    // (from its bottom, sea_sim.h's bandBottom, up its band rows), a bit each.
    constexpr int SEA_BAND = 28;                                  // the water's band: 1/2 m rows from -8 m, to +6 m
    constexpr int LAND_VOXELS = SEA_BAND * SIM_VOXELS;            // SeaSim::Settings::band rows
    constexpr int LAND_WORDS = (LAND_VOXELS + 31) / 32;
    constexpr int LAND_FROM = ISLAND_FLOOR - int(8.0f / VOXEL_SCALE);   // the band's bottom (-8 m), island voxel y
    constexpr float SWELL_AMPLITUDE = 0.5f;       // metres (tall-cell-sea.md, T7); [ and ] change it
    float g_clearDepth = 8.0f;                      // metres of see-through water (T): to the island's floor; opaque below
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
    float seaLace(ivec3 v, float t) {
        const vec3 c(float(v.x), 0.0f, float(v.z));
        return 0.6f * seaNoise(c * vec3(1.0f / 9.0f, 0.0f, 1.0f / 9.0f) + vec3(0.0f, 0.5f * t, 0.0f)) +
               0.4f * seaNoise(c * vec3(1.0f / 3.5f, 0.0f, 1.0f / 3.5f) + vec3(31.0f, 0.9f * t + 17.0f, 7.0f));
    }
    uint32_t seaFoamSlot(float s) { return s > 1.0f ? 1u : s > 0.7f ? 2u : s > 0.5f ? 3u : 0u; }
    uint32_t seaVoxel(ivec3 v, float h, float foam, float crest, float t, bool clear = false) {
        const float depth = h - (float(v.y) + 0.5f);
        const float s = foam > 0.2f ? foam * (0.3f + 1.2f * seaLace(v, t)) : 0.0f;
        if (depth < 0.0f) return depth > -1.0f && s > 1.3f ? 1u : 0u;
        const float d = seaDither(v);
        if (clear) return s > 0.7f && depth < 1.5f + 3.0f * std::min(s - 0.7f, 1.0f) ? seaFoamSlot(s) : SEA_CLEAR + 1u;
        if (depth < 2.5f) {
            if (const uint32_t f = seaFoamSlot(s)) return f;
            return (crest > 0.7f ? 2u : 3u) + 1u;
        }
        if (depth < g_layer) {
            if (depth < 4.0f && d < s * 0.5f) return 2;
            if (depth < 5.0f && crest > 0.7f + 0.2f * d) return 3;
            const float shade = (depth - 2.0f) / (g_layer - 2.0f) * 4.0f + (d - 0.5f) * 1.4f - std::max(crest, 0.0f) * 0.8f;
            return 4u + uint32_t(std::clamp(shade, 0.0f, 3.999f)) + 1u;
        }
        return 8u + seaDeepSlot(ivec3(v.x >> 4, v.y >> 4, v.z >> 4), t) + 1u;
    }
    const char* const SEA_NAMES[SEA_SLOTS] = {"foam",   "bubbles", "crest",  "surface", "shade 0", "shade 1", "shade 2",
                                              "shade 3", "deep 0", "deep 1", "deep 2",  "deep 3",  "deep 4",  "deep 5", "clear"};
    const projv::Color SEA_COLOURS[SEA_SLOTS] = {{238, 243, 240}, {196, 222, 222}, {62, 168, 168}, {32, 118, 146}, {26, 98, 132},
                                                 {20, 80, 116},   {15, 63, 100},   {11, 49, 84},   {10, 40, 72},   {8, 34, 64},
                                                 {12, 44, 78},    {6, 28, 56},     {14, 50, 86},   {9, 36, 68},
                                                 // The clear water's colour: what it scatters back, and (one less it) how
                                                 // fast it takes each channel (the basic renderer's transparency)
                                                 {38, 128, 132}};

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
    // The land: one island over the sea's far half (+x; the swell comes from -x), a shelf rising to its beach, a
    // ridge behind the beach, and behind the ridge a valley whose floor is 3 m below the sea level -- dry until the
    // ridge is carved through. In voxels, x and z the sea's, the height from the sea level; per sea chunk side.
    float coastAt(float z) { return 0.5f * float(SEA_CHUNK) + 40.0f * (seaNoise(vec3(z / 200.0f, 3.0f, 0.5f)) - 0.5f); }
    float smooth01(float e0, float e1, float v) {
        const float t = std::clamp((v - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }
    // How far into the valley a column is: 0 outside, 1 on its floor's line. In voxels of one sea chunk.
    float valleyAt(float x, float z, float coast) {
        const float across = (x - (coast + 300.0f)) / 80.0f, along = (z - 512.0f) / 290.0f;
        return std::clamp(1.0f - across * across - along * along * along * along, 0.0f, 1.0f);
    }
    float bayHeight(float x, float z) {
        const float coast = coastAt(z), in = x - coast;
        const float bumps = 6.0f * (seaNoise(vec3(x / 48.0f, 0.0f, z / 48.0f)) - 0.5f) + 14.0f * (seaNoise(vec3(x / 130.0f, 5.0f, z / 130.0f)) - 0.5f);
        if (in < 0.0f) return -112.0f + 112.0f * smooth01(-320.0f, 0.0f, in) + bumps * 0.6f;   // the shelf, 1 m to 7 m deep
        float h = 24.0f * smooth01(0.0f, 64.0f, in);                                             // the beach, to 1.5 m
        h += 52.0f * std::exp(-((in - 130.0f) * (in - 130.0f)) / (2.0f * 45.0f * 45.0f));          // the ridge, to 4.7 m
        h += 18.0f * smooth01(60.0f, 200.0f, in) + bumps * smooth01(40.0f, 120.0f, in);           // the land behind
        const float v = valleyAt(x, z, coast);
        return v > 0.0f ? h + (-48.0f - h) * smooth01(0.0f, 0.55f, v) : h;
    }
    // ---- The worlds (--world): their land, where they start dry, the boat's start -------------------------------
    //
    // All in voxels: x and z the sea chunk's (0..1024; the swell comes from -x), heights from the sea level. A world's
    // land is a height a column, less what its carve function cuts out (arches, caves), so land overhangs water.
    enum class WorldKind { Bay, Coast, Atoll, Whirlpool, Gorge };
    WorldKind g_world = WorldKind::Bay;
    float g_inflow = 5.0f;   // a world's source's speed at the start (m/s)

    float ridgeOf(float d, float halfWidth) { return std::exp(-(d * d) / (2.0f * halfWidth * halfWidth)); }

    // The sea-stack coast: cliffs 6-7 m high along +x, a cove with a pocket beach, a headland with an arch the swell
    // runs through, three stacks (one pierced), and a sea cave into the cliff.
    struct Stack { float x, z, radius, height; };
    const Stack COAST_STACKS[3] = {{230.0f, 520.0f, 46.0f, 100.0f}, {300.0f, 860.0f, 34.0f, 72.0f}, {420.0f, 150.0f, 56.0f, 112.0f}};
    float coastCliff(float z) { return 640.0f + 70.0f * (seaNoise(vec3(z / 170.0f, 7.0f, 0.5f)) - 0.5f); }
    float coastCove(float z) { return 230.0f * ridgeOf(z - 700.0f, 55.0f); }   // how far the cove cuts into the cliff
    float coastHeight(float x, float z) {
        const float n1 = seaNoise(vec3(x / 40.0f, 1.0f, z / 40.0f)) - 0.5f, n2 = seaNoise(vec3(x / 13.0f, 4.0f, z / 13.0f)) - 0.5f;
        const float cliff = coastCliff(z), cove = coastCove(z), back = cliff + cove;
        float h = -112.0f + 64.0f * smooth01(120.0f, cliff, x) + 10.0f * n1;                       // the floor, rising to the cliffs
        h = std::max(h, -50.0f + 72.0f * smooth01(cliff - 60.0f, back, x) - 1000.0f * (cove < 20.0f ? 1.0f : 0.0f));   // the cove's beach
        const float top = 100.0f + 16.0f * n1 + 5.0f * n2;
        h = std::max(h, top * smooth01(back, back + 14.0f + 6.0f * n2, x) + h * (1.0f - smooth01(back, back + 14.0f, x)));   // the cliff
        // The headland: a wall of rock from the cliff out to x 330, 5 m high.
        const float headZ = 300.0f + 18.0f * (seaNoise(vec3(x / 90.0f, 9.0f, 0.0f)) - 0.5f);
        if (x > 330.0f && std::abs(z - headZ) < 78.0f) h = std::max(h, (82.0f + 10.0f * n1) * smooth01(0.0f, 1.0f, 1.6f * (1.0f - std::abs(z - headZ) / 78.0f)) - 120.0f * (1.0f - smooth01(330.0f, 370.0f, x)));
        for (const Stack& s : COAST_STACKS) {
            const float d = glm::length(vec2(x - s.x, z - s.z)) / (s.radius * (1.0f + 0.25f * n2 + 0.2f * n1));
            if (d < 1.6f) h = std::max(h, (s.height + 8.0f * n1) * smooth01(1.15f, 0.9f, d) - 112.0f * smooth01(1.0f, 1.6f, d));
        }
        return std::min(h, 120.0f);
    }
    bool coastCarved(float x, float y, float z) {
        if (y < -72.0f) return false;
        const float yUp = std::max(y, 0.0f);
        // The arch through the headland, along x (the swell's way): 4 m wide, its roof 2.8 m over the sea level.
        if (x > 360.0f && x < coastCliff(z) - 40.0f) {
            const float a = (z - 300.0f) / 32.0f, b = yUp / 45.0f;
            if (a * a + b * b < 1.0f) return true;
        }
        // Through the last stack, along x.
        {
            const float a = (z - 150.0f) / 20.0f, b = yUp / 38.0f;
            if (std::abs(x - 420.0f) < 70.0f && a * a + b * b < 1.0f) return true;
        }
        // The sea cave: into the cliff at z 900, narrowing, its roof 1.6 m over the sea level, its floor 3 m under.
        {
            const float cliff = coastCliff(z), in = (x - cliff + 20.0f) / 200.0f;
            if (in > 0.0f && in < 1.0f && y > -48.0f) {
                const float half = 44.0f * (1.0f - 0.7f * in), roof = 26.0f * (1.0f - 0.5f * in);
                const float a = (z - 900.0f) / half, b = yUp / roof;
                if (a * a + b * b < 1.0f) return true;
            }
        }
        return false;
    }

    // The atoll: a ring reef round a lagoon 2.5 m deep, its crest half a metre under the water (the swell breaks on
    // it), sand islets on it, a pass to the lagoon on the lee side, the reef's outside falling to 7 m.
    float atollHeight(float x, float z) {
        const vec2 c(560.0f, 512.0f);
        const vec2 d(x - c.x, z - c.y);
        const float angle = std::atan2(d.y, d.x), r = glm::length(d);
        const float radius = 330.0f + 26.0f * (seaNoise(vec3(std::cos(angle) * 2.0f, 2.0f, std::sin(angle) * 2.0f)) - 0.5f);
        const float n1 = seaNoise(vec3(x / 30.0f, 6.0f, z / 30.0f)) - 0.5f;
        const float islet = smooth01(0.58f, 0.75f, seaNoise(vec3(std::cos(angle) * 3.5f, 9.0f, std::sin(angle) * 3.5f)));
        const float pass = std::abs(angle) < 0.13f ? 1.0f : 0.0f;
        const float crest = pass > 0.0f ? -44.0f : -8.0f + 34.0f * islet + 4.0f * n1;
        const float reef = -112.0f + (crest + 112.0f) * ridgeOf(r - radius, islet > 0.0f ? 40.0f : 30.0f);
        float h = reef;
        if (r < radius) {   // the lagoon's sand, coral heads in it
            const float coral = smooth01(0.66f, 0.8f, seaNoise(vec3(x / 26.0f, 3.0f, z / 26.0f)));
            h = std::max(h, -40.0f + 6.0f * n1 + 28.0f * coral);
        }
        return std::min(h, 120.0f);
    }

    // The whirlpool: a round basin 20 m across and 4 m deep, its floor sloping to a hole 2 m across in its middle
    // that falls to a sump (the drain, SeaSim::Settings::drain); water poured in along its wall (the source) keeps it
    // turning and topped up. Land 1.5 m over the sea level all round; no swell.
    const vec2 WHIRL_CENTRE(512.0f, 512.0f);
    constexpr float WHIRL_RADIUS = 160.0f, WHIRL_HOLE = 16.0f;   // voxels
    float whirlpoolHeight(float x, float z) {
        const float r = glm::length(vec2(x, z) - WHIRL_CENTRE);
        if (r < WHIRL_HOLE) return -124.0f;
        if (r < WHIRL_RADIUS) return -64.0f - 12.0f * (1.0f - r / WHIRL_RADIUS);
        return 24.0f + 6.0f * (seaNoise(vec3(x / 50.0f, 2.0f, z / 50.0f)) - 0.5f) * smooth01(WHIRL_RADIUS + 12.0f, WHIRL_RADIUS + 60.0f, r);
    }

    // The gorge: a river (the source) fills a reservoir behind a dam; it leaves by a pipe through the dam's foot -- a
    // jet out of its face -- and, when the pipe cannot take it all, over a spillway notch in the dam's crest: a
    // waterfall of 7 m into a plunge pool. The gorge winds from there to the sea, the swell coming up it. All within
    // the edges' zones (8 m), which hold the water at the sea level. Voxels from the sea level.
    constexpr float GORGE_MOUTH = 330.0f, GORGE_DAM = 700.0f, GORGE_DAM_BACK = 730.0f, GORGE_BACK = 880.0f;
    constexpr float GORGE_CREST = 88.0f, GORGE_SPILL = 64.0f, GORGE_PLATEAU = 84.0f;   // the dam's top, the spillway's, the land's
    constexpr float GORGE_PIPE_Y = 20.0f, GORGE_PIPE_Z = 588.0f, GORGE_PIPE_R = 8.0f;   // on a cell's centre: the grid sees it open
    const vec2 GORGE_RESERVOIR(805.0f, 512.0f), GORGE_RESERVOIR_HALF(75.0f, 150.0f);
    float gorgeCentre(float x) { return 512.0f + 40.0f * std::sin((x - GORGE_MOUTH) / 90.0f) * smooth01(GORGE_MOUTH, GORGE_MOUTH + 80.0f, x) * (1.0f - smooth01(GORGE_DAM - 120.0f, GORGE_DAM - 40.0f, x)); }
    float gorgeHeight(float x, float z) {
        const float n1 = seaNoise(vec3(x / 40.0f, 5.0f, z / 40.0f)) - 0.5f, n2 = seaNoise(vec3(x / 12.0f, 8.0f, z / 12.0f)) - 0.5f;
        // The sea floor, rising to a beach either side of the gorge's mouth, then the plateau's cliff.
        float h = -112.0f + 100.0f * smooth01(60.0f, GORGE_MOUTH, x) + 8.0f * n1;
        h = std::max(h, (GORGE_PLATEAU + 10.0f * n1 + 3.0f * n2) * smooth01(GORGE_MOUTH - 10.0f, GORGE_MOUTH + 30.0f, x) + h * (1.0f - smooth01(GORGE_MOUTH - 10.0f, GORGE_MOUTH + 30.0f, x)));
        // The gorge: steep walls, a floor rising from the mouth to the plunge pool, which is deeper.
        if (x > GORGE_MOUTH - 40.0f && x < GORGE_DAM) {
            const float d = std::abs(z - gorgeCentre(x)) / (40.0f + 8.0f * n1 + 10.0f * smooth01(GORGE_DAM - 90.0f, GORGE_DAM, x));
            const float pool = smooth01(GORGE_DAM - 80.0f, GORGE_DAM - 30.0f, x);
            const float floor = -40.0f + 32.0f * smooth01(GORGE_MOUTH, GORGE_DAM - 80.0f, x) - 40.0f * pool + 4.0f * n2;
            const float cut = smooth01(1.25f, 0.9f, d) * smooth01(GORGE_MOUTH - 40.0f, GORGE_MOUTH, x);
            h = h * (1.0f - cut) + floor * cut;
        }
        // The dam: a wall across the valley, the spillway notched in its crest over the gorge.
        if (x >= GORGE_DAM && x < GORGE_DAM_BACK && std::abs(z - 512.0f) < 200.0f)
            h = std::abs(z - 520.0f) < 20.0f ? GORGE_SPILL : GORGE_CREST;
        // The reservoir: a basin behind the dam, its floor a little over the sea level.
        const vec2 r = (vec2(x, z) - GORGE_RESERVOIR) / GORGE_RESERVOIR_HALF;
        if (x >= GORGE_DAM_BACK && std::max(std::abs(r.x), std::abs(r.y)) < 1.0f)
            h = 8.0f + 6.0f * n1 + 20.0f * smooth01(0.75f, 1.0f, std::max(std::abs(r.x), std::abs(r.y)));
        return std::min(h, 120.0f);
    }
    // The pipe through the dam's foot, along x, from the reservoir to the dam's face.
    bool gorgeCarved(float x, float y, float z) {
        if (x < GORGE_DAM - 2.0f || x > GORGE_DAM_BACK + 4.0f) return false;
        const float a = (z - GORGE_PIPE_Z) / GORGE_PIPE_R, b = (y - GORGE_PIPE_Y) / GORGE_PIPE_R;
        return a * a + b * b < 1.0f;
    }
    // Whether the water starts in a column (in voxels): the reservoir full to the spillway.
    bool gorgeReservoir(float x, float z) {
        const vec2 r = (vec2(x, z) - GORGE_RESERVOIR) / GORGE_RESERVOIR_HALF;
        return x >= GORGE_DAM_BACK && std::max(std::abs(r.x), std::abs(r.y)) < 1.0f;
    }

    float bayHeight(float x, float z);
    float worldHeight(float x, float z) {
        x = std::fmod(x, float(SEA_CHUNK));
        z = std::fmod(z, float(SEA_CHUNK));
        switch (g_world) {
            case WorldKind::Coast: return coastHeight(x, z);
            case WorldKind::Atoll: return atollHeight(x, z);
            case WorldKind::Whirlpool: return whirlpoolHeight(x, z);
            case WorldKind::Gorge: return gorgeHeight(x, z);
            default: return bayHeight(x, z);
        }
    }
    // Whether voxel (x, y, z) under its column's height is cut away; and the lowest y any can be.
    bool worldCarved(float x, float y, float z) {
        x = std::fmod(x, float(SEA_CHUNK)), z = std::fmod(z, float(SEA_CHUNK));
        return (g_world == WorldKind::Coast && coastCarved(x, y, z)) || (g_world == WorldKind::Gorge && gorgeCarved(x, y, z));
    }
    float worldCarvedFrom() { return g_world == WorldKind::Coast ? -72.0f : g_world == WorldKind::Gorge ? GORGE_PIPE_Y - GORGE_PIPE_R - 1.0f : 1e9f; }
    // The boat's start, in voxels; the swell's start (the water filled with it up to x, voxels).
    vec2 worldBoatHome() {
        switch (g_world) {
            case WorldKind::Coast: return vec2(160.0f, 380.0f);
            case WorldKind::Atoll: return vec2(500.0f, 560.0f);
            case WorldKind::Whirlpool: return WHIRL_CENTRE + vec2(-90.0f, 0.0f);
            case WorldKind::Gorge: return vec2(110.0f, 470.0f);
            default: return vec2(224.0f, 512.0f);
        }
    }
    float worldSwellTo() {
        switch (g_world) {
            case WorldKind::Coast: return 170.0f;
            case WorldKind::Atoll: return 180.0f;
            case WorldKind::Gorge: return 200.0f;
            default: return 0.5f * float(SEA_CHUNK) - 40.0f;
        }
    }

    float landHeight(const std::vector<Island>&, float x, float z) { return worldHeight(x, z); }
    // Whether a sea column (in the simulation's metres) starts dry: in the valley, below the sea level behind the ridge.
    bool startsDry(float xMetres, float zMetres) {
        const float x = std::fmod(xMetres / VOXEL_SCALE, float(SEA_CHUNK)), z = std::fmod(zMetres / VOXEL_SCALE, float(SEA_CHUNK));
        return g_world == WorldKind::Bay && x > coastAt(z) + 64.0f;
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
                    if (y0 + 15.5f < lo - 5.0f && y0 + 16.0f - float(ISLAND_FLOOR) < worldCarvedFrom()) {
                        builder.addSolid({bx, by, bz}, ground[Rock]);
                        continue;
                    }
                    cells.fill(0);
                    for (int z = 0; z < 16; z++)
                        for (int x = 0; x < 16; x++) {
                            const float top = h[size_t(bx * 16 + x + ISLAND_CHUNK * (bz * 16 + z))];
                            for (int y = 0; y < 16; y++) {
                                const float depth = top - (y0 + float(y) + 0.5f);
                                if (depth >= 0.0f && !worldCarved(float(ix * ISLAND_CHUNK + bx * 16 + x) + 0.5f, y0 + float(y) + 0.5f - float(ISLAND_FLOOR),
                                                                  float(iz * ISLAND_CHUNK + bz * 16 + z) + 0.5f))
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
        std::vector<float> landTop;          // a sea column: the land's top, voxels from the sea level (-1e9: none)
        std::vector<uint32_t> landBits;      // a sea column's voxels in the water's band: LAND_WORDS words, bit y - LAND_FROM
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

    // The islands' voxels as generated, a chunk each (islandsAside()^2), on every core; anyLand: whether each has any.
    std::vector<utils::TileTable> islandTables(const uint8_t ground[GROUND_COUNT], std::vector<char>& anyLand) {
        const std::vector<Island> list = islands();
        const int n = islandsAside();
        std::vector<utils::TileTable> tables(size_t(n * n));
        anyLand.assign(size_t(n * n), 0);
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
        return tables;
    }
    // The tables the water reads the land by, from the world as generated: the shore, the land's top and its bits in
    // the band a sea column, the land's top a simulation column.
    void worldTables(World& w) {
        // The shore: what the sea's columns stand over, as generated (the brush's carving does not move it).
        const int columns = seaVoxels();
        w.shore.assign(size_t(columns) * size_t(columns), 1.0f);
        w.landTop.assign(size_t(columns) * size_t(columns), -1e9f);
        w.landBits.assign(size_t(columns) * size_t(columns) * LAND_WORDS, 0u);
        std::atomic<int> row{0};
        std::vector<std::thread> shoreWorkers;
        for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); t++)
            shoreWorkers.emplace_back([&] {
                for (int z; (z = row++) < columns;)
                    for (int x = 0; x < columns; x++) {
                        const float top = worldHeight(float(x) + 0.5f, float(z) + 0.5f);
                        w.shore[size_t(x) + size_t(columns) * size_t(z)] = top > -0.5f ? -1.0f : std::clamp(-top / 56.0f, 0.0f, 1.0f);
                        // As generateIsland fills it: the voxels whose centres are under the height.
                        const float landTop = top < -float(ISLAND_FLOOR) ? -1e9f : std::floor(top + float(ISLAND_FLOOR) + 0.5f) - float(ISLAND_FLOOR);
                        w.landTop[size_t(x) + size_t(columns) * size_t(z)] = landTop;
                        uint32_t* bits = &w.landBits[(size_t(x) + size_t(columns) * size_t(z)) * LAND_WORDS];
                        for (int b = 0; b < LAND_VOXELS; b++) {   // every voxel under the top, less what the world cuts away
                            const float y = float(b + LAND_FROM - ISLAND_FLOOR);
                            if (y < landTop && !worldCarved(float(x) + 0.5f, y + 0.5f, float(z) + 0.5f)) bits[b / 32] |= 1u << (b % 32);
                        }
                    }
            });
        for (std::thread& t : shoreWorkers) t.join();
        const int simColumns = columns / SIM_VOXELS;
        w.land.resize(size_t(simColumns) * size_t(simColumns));
        for (int z = 0; z < simColumns; z++)
            for (int x = 0; x < simColumns; x++)
                w.land[size_t(x + simColumns * z)] =
                    worldHeight((float(x) + 0.5f) * float(SIM_VOXELS), (float(z) + 0.5f) * float(SIM_VOXELS));
    }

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
                // The water glossy at its IOR (the renderer's specular: the sun and the sky in it); foam matte, bubbles
                // a little glossy.
                for (int i = 0; i < SEA_SLOTS; i++)
                    if (i != int(SEA_CLEAR))
                        utils::setMaterialProperties(scene, scene.chunks[c].componentHandle, uint8_t(w.seaSlot0 + i), 0u,
                                                     projv::packSurfaceWord(i == 0 ? 0.0f : i == 1 ? 0.3f : 0.92f, 0.0f, 0.0f, 1.33f),
                                                     projv::packExtraWord(0.0f, 0.0f, 0u));
                // The clear slot: see-through (water's IOR, glossy). Wholly transparent (the renderer adds the surface's
                // reflection, by Fresnel); taking light at 0.5 a metre scaled by one less its colour -- red first, a sea
                // green: about three metres seen into.
                utils::setMaterialProperties(scene, scene.chunks[c].componentHandle, uint8_t(w.seaSlot0 + SEA_CLEAR), 0u,
                                             projv::packSurfaceWord(0.95f, 0.0f, 1.0f, 1.33f), projv::packExtraWord(0.0f, 0.5f, 0u));
                utils::setBlobTiles(blobOf(scene, c), generateSea(x, z, 0.0f, w.seaSlot0));
                w.sea.push_back(c);
            }

        // The islands, generated on every core; a chunk only where there is land.
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<char> anyLand;
        uint8_t ground[GROUND_COUNT] = {};
        {   // the slots: interned the same way on each component, so the same numbers
            projv::Scene probe;
            const uint32_t c = addChunk(probe, vec3(0.0f), ISLAND_CHUNK, "probe");
            for (int g = 0; g < GROUND_COUNT; g++)
                ground[g] = utils::internMaterial(probe, probe.components[probe.chunks[c].componentHandle], GROUND_NAMES[g], projv::packColor(GROUND_COLOURS[g]));
        }
        std::vector<utils::TileTable> tables = islandTables(ground, anyLand);
        const int n = islandsAside();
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
        worldTables(w);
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
        gpu::StorageBuffer shore, ground, landBits, foam[2], columns, ranges[2];
        int foamNow = 0;                         // which of foam is this frame's
        std::filesystem::path shaders;           // the water's, for a restart
        bool splatted = false;                      // the particles' surface made at least once
        int range = 0;
        double simTime = 0.0;                       // the time the water has been stepped to
        bool clear = false;                         // the water see-through (T)
        float swell = SWELL_AMPLITUDE;              // metres ([ and ])
        float inflow = g_inflow;                    // the source's speed, m/s (the whirlpool's, the gorge's river; [ and ] there)
        float vorticity = 1.0f;                     // confinement's strength (, and .; the user's pick, 2026-12-22)
        std::vector<uint8_t> solid;                 // the water's solid cells (SeaSim::setSolid), from the islands' tables
        std::deque<gpu::Pending<std::vector<uint8_t>>> pending;
        float time = 0.0f, staged = 0.0f;           // now; the time the chunks hold
        // The look's clock (the depths' convection, the foam's lace): at most a 60th a frame. Run on the sea's, a slow
        // frame recoloured more of the depths' blocks, which made the next frame slower still -- frames fell from 60
        // to 20 in seconds.
        float look = 0.0f, lookStaged = 0.0f;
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
        for (int32_t chunk : w.island)   // each table made once here, if a blob holds a tree, not by two threads at once
            if (chunk >= 0) utils::blobTiles(blobOf(scene, uint32_t(chunk)));
        std::atomic<int> next{low.y};
        std::vector<std::thread> workers;
        for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); t++)
            workers.emplace_back([&] {
        for (int z; (z = next++) <= high.y;)
            for (int x = low.x; x <= high.x; x++) {
                const int vx = x * SIM_VOXELS + SIM_VOXELS / 2, vz = z * SIM_VOXELS + SIM_VOXELS / 2;
                const int32_t chunk = w.island[size_t(vx / ISLAND_CHUNK + n * (vz / ISLAND_CHUNK))];
                const utils::TileTable* table = chunk >= 0 ? &utils::blobTiles(blobOf(scene, uint32_t(chunk))) : nullptr;
                auto land = [&](float metres) {   // from the sea level
                    const int vy = int(std::floor(metres / VOXEL_SCALE)) + ISLAND_FLOOR;
                    if (!table || vy < 0 || vy >= ISLAND_CHUNK) return false;
                    return utils::tileTableVoxel(*table, ivec3(vx % ISLAND_CHUNK, vy, vz % ISLAND_CHUNK), nullptr);
                };
                // The tall cell: the island's rock, under any column it was made over (the island's chunk ends at the
                // band's bottom, but the land does not: dug to its floor, the water under a whole island opened to the
                // pit, and the solve ran away in it); elsewhere, where the land reaches into it.
                const bool rock = w.land[size_t(x + ss.nx * z)] > -float(ISLAND_FLOOR);
                sea.solid[size_t(x + ss.nx * rows * z)] = rock || land(ss.bandBottom + 0.25f) ? 1 : 0;
                // A cell is solid when the land comes nearly to its top: one the land fills only partway up is open,
                // so water runs over a step that ends inside a cell rather than standing beside it as a wall (the
                // particles meet the land itself, at the voxel: flip_g2p.comp).
                for (int y = 0; y < ss.band; y++)
                    sea.solid[size_t(x + ss.nx * (y + 1 + rows * z))] = land(ss.bandBottom + (float(y) + 0.85f) * ss.h) ? 1 : 0;
            }
            });
        for (std::thread& t : workers) t.join();
        sea.water.setSolid(sea.solid);
    }

    // Whether the islands hold land at voxel v (the sea's x and z, y from ISLAND_FLOOR below the sea level), on the CPU.
    bool landVoxel(projv::Scene& scene, const World& w, ivec3 v) {
        const int n = islandsAside();
        if (v.x < 0 || v.z < 0 || v.y < 0 || v.y >= ISLAND_CHUNK || v.x >= n * ISLAND_CHUNK || v.z >= n * ISLAND_CHUNK) return false;
        const int32_t chunk = w.island[size_t(v.x / ISLAND_CHUNK + n * (v.z / ISLAND_CHUNK))];
        return chunk >= 0 && utils::tileTableVoxel(utils::blobTiles(blobOf(scene, uint32_t(chunk))), ivec3(v.x % ISLAND_CHUNK, v.y, v.z % ISLAND_CHUNK), nullptr);
    }

    // The shore over the sea's voxel columns [low, high] again, from the islands as they are now (the brush's strokes
    // written back): what the particles meet (flip_g2p.comp) and the drawing cuts the water by. On every core.
    void landShore(Sea& sea, projv::Scene& scene, World& w, ivec2 low, ivec2 high) {
        const int columns = seaVoxels();
        low = glm::max(low, ivec2(0));
        high = glm::min(high, ivec2(columns - 1));
        if (high.x < low.x || high.y < low.y) return;
        for (int32_t chunk : w.island)   // each table made once here, if a blob holds a tree, not by two threads at once
            if (chunk >= 0) utils::blobTiles(blobOf(scene, uint32_t(chunk)));
        std::atomic<int> row{low.y};
        std::vector<std::thread> workers;
        for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); t++)
            workers.emplace_back([&] {
                for (int z; (z = row++) <= high.y;)
                    for (int x = low.x; x <= high.x; x++) {
                        int y = ISLAND_CHUNK - 1;
                        while (y >= 0 && !landVoxel(scene, w, ivec3(x, y, z))) y--;
                        const float top = y < 0 ? -1e9f : float(y + 1 - ISLAND_FLOOR);
                        w.shore[size_t(x) + size_t(columns) * size_t(z)] = top > -0.5f ? -1.0f : std::clamp(-top / 56.0f, 0.0f, 1.0f);
                        w.landTop[size_t(x) + size_t(columns) * size_t(z)] = top;
                        uint32_t* bits = &w.landBits[(size_t(x) + size_t(columns) * size_t(z)) * LAND_WORDS];
                        for (int k = 0; k < LAND_WORDS; k++) bits[k] = 0u;
                        for (int b = 0; b < LAND_VOXELS && b + LAND_FROM <= y; b++)
                            if (landVoxel(scene, w, ivec3(x, b + LAND_FROM, z))) bits[b / 32] |= 1u << (b % 32);
                        // The island's rock under its chunk's floor (landSolids' tall cells): a pit dug to it has a floor.
                        if (w.land[size_t(x / SIM_VOXELS) + size_t(columns / SIM_VOXELS) * size_t(z / SIM_VOXELS)] > -float(ISLAND_FLOOR)) bits[0] |= 1u;
                    }
            });
        for (std::thread& t : workers) t.join();
        const size_t width = size_t(high.x - low.x + 1);
        for (int z = low.y; z <= high.y; z++) {
            const size_t at = size_t(low.x) + size_t(columns) * size_t(z);
            gpu::updateStorageBuffer(sea.shore, at * 4, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&w.shore[at]), width * 4));
            gpu::updateStorageBuffer(sea.ground, at * 4, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&w.landTop[at]), width * 4));
            gpu::updateStorageBuffer(sea.landBits, at * LAND_WORDS * 4,
                                     std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&w.landBits[at * LAND_WORDS]), width * LAND_WORDS * 4));
        }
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

    // The water from the start: still at the sea level, the swell coming in, around the land as it is now (the brush's
    // changes kept). Startup, and Backspace.
    bool startWater(Sea& sea, projv::Scene& scene, const World& w) {
        // The water: a cell every SIM_VOXELS, the swell made at the sea's -x side; still at the sea level; the islands
        // solid where their land stands in a cell's centre (the tall cell: where the land reaches the band).
        SeaSim::Settings ss;
        ss.nx = ss.nz = seaVoxels() / SIM_VOXELS;
        ss.h = float(SIM_VOXELS) * VOXEL_SCALE;
        ss.band = SEA_BAND;
        ss.swell = g_world != WorldKind::Whirlpool;
        ss.swellAmplitude = SWELL_AMPLITUDE;
        if (g_world == WorldKind::Whirlpool) {   // the drain under the hole; the source along the wall, turning the water
            const vec2 c = WHIRL_CENTRE * VOXEL_SCALE;
            ss.drain = projv::core::vec4(c.x, c.y, WHIRL_HOLE * VOXEL_SCALE, -6.0f);
            ss.sourceAt = projv::core::vec4(c.x + 8.5f, -1.2f, c.y, 0.8f);
            ss.sourceVelocity = projv::core::vec4(0.0f, 0.0f, sea.inflow, 3.14159f * 0.8f * 0.8f * sea.inflow);
        }
        if (g_world == WorldKind::Gorge) {   // the river: a disc 2 m across at the reservoir's back, flowing toward the dam
            const float r = 1.0f;
            ss.sourceAt = projv::core::vec4(GORGE_BACK * VOXEL_SCALE - 2.0f, 3.0f, 512.0f * VOXEL_SCALE, r);
            ss.sourceVelocity = projv::core::vec4(-sea.inflow, 0.0f, 0.0f, 3.14159f * r * r * sea.inflow);
        }
        ss.vorticity = sea.vorticity;
        if (!sea.water.create(sea.shaders, ss)) return false;
        sea.water.setLand(sea.landBits, seaVoxels(), 1.0f / VOXEL_SCALE);   // the particles meet the land at the voxel
        // Still at the sea level, but dry behind the beach (the valley); full of the swell up to the coast.
        const SeaSim::Settings& start = sea.water.settings();
        sea.water.setSurface([&](float x, float z) {
            if (g_world == WorldKind::Gorge) {   // the sea and the gorge under the sea level; the reservoir full to the spillway
                const float vx = std::fmod(x / VOXEL_SCALE, float(SEA_CHUNK)), vz = std::fmod(z / VOXEL_SCALE, float(SEA_CHUNK));
                if (gorgeReservoir(vx, vz)) return (GORGE_SPILL - 2.0f) * VOXEL_SCALE;
                return vx < GORGE_DAM ? 0.0f : start.bandBottom - 1.0f;
            }
            return startsDry(x, z) ? start.bandBottom - 1.0f : 0.0f;
        });
        if (ss.swell) sea.water.fillWithSwell(worldSwellTo() * VOXEL_SCALE);   // to the land's nearest
        sea.solid.assign(size_t(ss.nx) * size_t(ss.band + 1) * size_t(ss.nz), 0);
        landSolids(sea, scene, w, ivec2(0), ivec2(ss.nx - 1, ss.nz - 1));
        return true;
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
        sea.ground = gpu::createStorageBuffer(columns * 4, "sea ground");
        for (gpu::StorageBuffer& f : sea.foam) {
            f = gpu::createStorageBuffer(columns * 4, "sea foam");
            gpu::updateStorageBuffer(f, 0, std::span<const uint8_t>(zeros.data(), columns * 4));
        }
        sea.landBits = gpu::createStorageBuffer(columns * LAND_WORDS * 4, "sea land bits");
        sea.columns = gpu::createStorageBuffer(columns * 16, "sea surface");
        if (!sea.classify.valid() || !sea.cells.valid() || !sea.counts.valid() || !sea.surface.valid() || !sea.shore.valid() ||
            !sea.columns.valid())
            return false;

        sea.shaders = here / "shaders";
        if (!startWater(sea, scene, w)) return false;
        gpu::updateStorageBuffer(sea.shore, 0, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(w.shore.data()), columns * 4));
        gpu::updateStorageBuffer(sea.ground, 0, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(w.landTop.data()), columns * 4));
        gpu::updateStorageBuffer(sea.landBits, 0, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(w.landBits.data()), columns * LAND_WORDS * 4));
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
        sea.foamNow = 1 - sea.foamNow;   // (written below into the other)
        // The surface drawn from the particles near it, at the voxel (flip_splat.comp).
        if (steps > 0 || !sea.splatted) sea.water.splatSurface();
        sea.splatted = true;
        sea.surface.buffer(0, sea.water.surface()).buffer(1, sea.water.foamMade()).buffer(2, sea.columns).buffer(3, sea.ranges[sea.range])
            .buffer(4, sea.water.spray()).buffer(5, sea.ground).buffer(6, sea.foam[sea.foamNow]).buffer(7, sea.foam[1 - sea.foamNow])
            .uniform("surfaceGrid", {float(sea.simTime), steps > 0 ? 1.0f : 0.0f, float(LAND_WORDS), 1.0f / VOXEL_SCALE})
            .uniform("surfaceLook", {SWELL_AMPLITUDE, 0.8f, n, ss.bandBottom})
            .run(ivec3(int(n), int(n), 1));

    }

    // This frame's sea: the surface, then every chunk a block stage, from the surface it holds to now. Not written back.
    void stageSea(Sea& sea, const World& w) {
        sea.look += std::min(sea.time - sea.staged, 1.0f / 60.0f);
        static const std::vector<uint8_t> zeros(16, 0);
        gpu::updateStorageBuffer(sea.counts, 0, zeros);
        stageSurface(sea);
        sea.classify.buffer(2, sea.ranges[sea.range]).buffer(3, sea.ranges[1 - sea.range]);
        sea.cells.buffer(3, sea.water.occupancy());
        sea.cells.buffer(2, sea.landBits).buffer(7, sea.water.spray()).uniform("seaSpray", {float(LAND_FROM - ISLAND_FLOOR), float(LAND_VOXELS), 0.0f, 0.0f});
        for (size_t i = 0; i < sea.edits.size(); i++) {
            if (sea.edits[i].status().outOfCells) sea.refresh[i] = true;   // a frame's cells lost: what it holds is unknown
            const int x = int(i) % g_sea, z = int(i) / g_sea;
            for (graphics::ComputeJob* j : {&sea.classify, &sea.cells}) {
                j->uniform("seaChunk", {float(x * SEA_CHUNK), float(SEA_LEVEL), float(z * SEA_CHUNK), float(w.seaSlot0)});
                j->uniform("seaTime", {sea.look, sea.lookStaged, sea.refresh[i] ? 1.0f : 0.0f, -g_clearDepth / VOXEL_SCALE});
                j->uniform("seaShape", {g_layer, g_flow, float(seaVoxels()), sea.clear ? 1.0f : 0.0f});
            }
            sea.edits[i].editBlocks(sea.classify, ivec3(0), ivec3(SEA_CHUNK / 16, seaRows(), SEA_CHUNK / 16), sea.cells, false);
            sea.refresh[i] = false;
        }
        sea.staged = sea.time;
        sea.lookStaged = sea.look;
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
        for (gpu::StorageBuffer* b : {&sea.counts, &sea.shore, &sea.columns, &sea.ranges[0], &sea.ranges[1], &sea.ground, &sea.landBits, &sea.foam[0], &sea.foam[1]})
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
        uint64_t released = 0;   // chunks let go (their tables then the blob's)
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
            if (++it->second.idle > releaseAfter && it->second.edit.release(scene)) {
                it = brush.held.erase(it);
                brush.released++;
            }
            else ++it;
        }
    }

    // ---- The program ----------------------------------------------------------------------------------------------

    // ---- The boat (floats on the simulation; shown only) -------------------------------------------------------
    //
    // A decked sailing dinghy, a 64^3 loose chunk moved every frame (its header: position and rotation). Its hull is
    // solid to the deck, so the sea's voxels inside it are hidden rather than carved. It floats as columns of hull
    // under ~150 points: each pushed up by the water over its bottom (the simulation's height, read back a frame
    // late), dragged toward the water's surface flow -- hard sideways (the keel), lightly lengthways -- and held up
    // by the land it runs onto. A rigid body stepped at 240 Hz on the CPU; the water does not feel it.
    namespace boat {
        constexpr int RES = 64;                      // the chunk's voxels a side (4 m)
        constexpr float LENGTH = 3.6f, BEAM = 1.5f;  // metres
        constexpr float KEEL_Y = 0.15f, CENTRE_Z = 2.0f, STERN_X = 0.2f;   // the hull in the chunk, metres
        float along(float x) { return (x - STERN_X) / (0.5f * LENGTH) - 1.0f; }   // -1 the stern .. 1 the bow
        float keel(float s) { return 0.32f * std::pow(std::max(0.0f, (s - 0.35f) / 0.65f), 2.0f); }   // rises to the bow
        float deck(float s) { return 0.78f + 0.16f * std::max(0.0f, s) * std::max(0.0f, s); }        // the sheer
        float halfBeam(float s) {   // at the deck: a fine bow, a broad transom
            if (s > 0.0f) return 0.5f * BEAM * std::pow(std::max(0.0f, 1.0f - std::pow(s, 1.8f)), 0.75f);
            return 0.5f * BEAM * (1.0f - 0.22f * s * s * s * s);
        }
        // The hull's half width at height y over the keel's line (metres; 0 under the keel).
        float halfAt(float s, float y) {
            const float yk = keel(s), yd = deck(s);
            if (y < yk || y > yd) return -1.0f;
            return halfBeam(s) * std::pow((y - yk) / (yd - yk), 0.42f);
        }
        enum Paint : uint8_t { Bottom, Stripe, Topside, Teak, Cabin, Window, Spar, Sail, PAINT_COUNT };
        const char* const PAINT_NAMES[PAINT_COUNT] = {"boat bottom", "boat stripe", "boat topside", "boat deck",
                                                      "boat cabin",  "boat window", "boat spar",    "boat sail"};
        const projv::Color PAINT_COLOURS[PAINT_COUNT] = {{150, 38, 32}, {236, 236, 228}, {22, 44, 86},  {168, 120, 72},
                                                         {232, 230, 220}, {30, 38, 46},  {120, 112, 100}, {244, 240, 226}};
        constexpr float MAST_S = 0.28f, BOOM_Y = 0.45f, MAST_H = 2.75f, BOOM_END_S = -0.62f;   // over the deck

        // The paint at hull-frame point (x along, y over the keel's line, z across, metres), or PAINT_COUNT: none.
        Paint paintAt(float x, float y, float z) {
            const float s = along(x);
            const float mx = STERN_X + 0.5f * LENGTH * (MAST_S + 1.0f), bx = STERN_X + 0.5f * LENGTH * (BOOM_END_S + 1.0f);
            const float deckMast = deck(MAST_S);
            if (std::abs(x - mx) < 0.07f && std::abs(z) < 0.07f && y > deckMast - 0.1f && y < deckMast + MAST_H) return Spar;
            if (std::abs(z) < 0.05f && y > deckMast + BOOM_Y - 0.06f && y < deckMast + BOOM_Y + 0.06f && x > bx && x < mx) return Spar;
            // The mainsail: from the boom to the masthead, its leech straight from the boom's end; a little belly.
            if (x > bx && x < mx - 0.05f && y > deckMast + BOOM_Y + 0.06f) {
                const float f = (x - bx) / (mx - bx), hy = y - deckMast - BOOM_Y;
                const float belly = 0.12f * std::sin(3.14159f * f) * std::sin(3.14159f * std::min(1.0f, hy / (MAST_H - BOOM_Y)));
                if (hy < f * (MAST_H - BOOM_Y) && std::abs(z - belly) < 0.04f) return Sail;
            }
            if (std::abs(s) > 1.0f) return PAINT_COUNT;
            // The cabin: a low box on the deck before the cockpit, windows along it.
            if (s > -0.38f && s < 0.18f && y >= deck(s) && y < deck(s) + 0.34f && std::abs(z) < 0.62f * halfBeam(s))
                return (y > deck(s) + 0.14f && y < deck(s) + 0.24f && std::abs(z) > 0.62f * halfBeam(s) - 0.08f &&
                        std::fmod(x * 4.0f, 1.0f) > 0.25f) ? Window : Cabin;
            const float half = halfAt(s, y);
            if (half < 0.0f || std::abs(z) > half) return PAINT_COUNT;
            if (y > deck(s) - 0.07f) return std::abs(z) > half - 0.07f ? Topside : Teak;
            if (y < 0.34f) return Bottom;
            if (y < 0.41f) return Stripe;
            return Topside;
        }

        struct Point { vec3 local; float area, height; };   // a column under the hull: its bottom (hull frame), area, height
        struct Body {
            uint32_t chunk = 0;
            vec3 position{0.0f}, velocity{0.0f}, spin{0.0f};   // the centre of mass, world; spin: angular velocity, world
            projv::core::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
            float mass = 0.0f;
            vec3 inertia{1.0f};                                // the hull frame's (roll x, yaw y, pitch z)
            vec3 centre{0.0f};                                 // the centre of mass in the chunk, metres
            std::vector<Point> points;
            std::vector<float> heights, flow;                  // the simulation's, the last read back
            std::deque<std::pair<gpu::Pending<std::vector<uint8_t>>, gpu::Pending<std::vector<uint8_t>>>> pending;
            vec3 home{0.0f};
            bool made = false;
        };

        utils::TileTable build(const uint8_t slots[PAINT_COUNT]) {
            utils::TileTableBuilder builder(RES);
            utils::TileBlockCells cells;
            const float v = VOXEL_SCALE;
            for (int bz = 0; bz < RES / 16; bz++)
                for (int by = 0; by < RES / 16; by++)
                    for (int bx = 0; bx < RES / 16; bx++) {
                        cells.fill(0);
                        bool any = false;
                        for (int z = 0; z < 16; z++)
                            for (int y = 0; y < 16; y++)
                                for (int x = 0; x < 16; x++) {
                                    const Paint p = paintAt((float(bx * 16 + x) + 0.5f) * v, (float(by * 16 + y) + 0.5f) * v - KEEL_Y,
                                                            (float(bz * 16 + z) + 0.5f) * v - CENTRE_Z);
                                    if (p == PAINT_COUNT) continue;
                                    cells[size_t(x + 16 * (y + 16 * z))] = uint16_t(slots[p] + 1u);
                                    any = true;
                                }
                        if (any) builder.add({bx, by, bz}, cells);
                    }
            return builder.finish();
        }

        // The water's height (metres from the sea level) at world (x, z), bilinear over the wet columns; false: dry.
        bool waterAt(const Body& b, const World& w, const SeaSim::Settings& ss, float x, float z, float& h) {
            const float gx = (x - w.seaOrigin.x) / ss.h - 0.5f, gz = (z - w.seaOrigin.z) / ss.h - 0.5f;
            const int x0 = int(std::floor(gx)), z0 = int(std::floor(gz));
            float sum = 0.0f, weight = 0.0f;
            for (int k = 0; k < 4; k++) {
                const int cx = std::clamp(x0 + (k & 1), 0, ss.nx - 1), cz = std::clamp(z0 + (k >> 1), 0, ss.nz - 1);
                const float wk = ((k & 1) ? gx - float(x0) : 1.0f - (gx - float(x0))) * ((k >> 1) ? gz - float(z0) : 1.0f - (gz - float(z0)));
                const float v = b.heights[size_t(cx + ss.nx * cz)];
                if (v <= ss.bandBottom + 0.01f) continue;
                sum += wk * v;
                weight += wk;
            }
            if (weight < 0.05f) return false;
            h = sum / weight;
            return true;
        }
        vec2 flowAt(const Body& b, const SeaSim::Settings& ss, const World& w, float x, float z) {
            const int cx = std::clamp(int((x - w.seaOrigin.x) / ss.h), 0, ss.nx - 1), cz = std::clamp(int((z - w.seaOrigin.z) / ss.h), 0, ss.nz - 1);
            const size_t i = size_t(cx + ss.nx * cz) * 2;
            return i + 1 < b.flow.size() ? vec2(b.flow[i], b.flow[i + 1]) : vec2(0.0f);
        }
        float landAt(const World& w, float x, float z) {   // the land's top, metres from the sea level (-1e9: none)
            const int n = seaVoxels();
            const int cx = int((x - w.seaOrigin.x) / VOXEL_SCALE), cz = int((z - w.seaOrigin.z) / VOXEL_SCALE);
            if (cx < 0 || cz < 0 || cx >= n || cz >= n || w.landTop.empty()) return -1e9f;
            return w.landTop[size_t(cx) + size_t(n) * size_t(cz)] * VOXEL_SCALE;
        }

        void place(Body& b, projv::Scene& scene) {
            projv::Chunk& c = scene.chunks[b.chunk];
            c.header.rotation = b.rotation;
            c.header.position = b.position - glm::mat3_cast(b.rotation) * b.centre;
            c.headerDirty = true;
        }

        void reset(Body& b, projv::Scene& scene) {
            b.position = b.home;
            b.velocity = b.spin = vec3(0.0f);
            b.rotation = glm::angleAxis(0.6f, vec3(0.0f, 1.0f, 0.0f));
            place(b, scene);
        }

        void make(Body& b, projv::Scene& scene, const World& w) {
            b.chunk = addChunk(scene, vec3(0.0f), RES, "boat");
            projv::ComponentRecord& component = scene.components[scene.chunks[b.chunk].componentHandle];
            uint8_t slots[PAINT_COUNT];
            for (int i = 0; i < PAINT_COUNT; i++) slots[i] = utils::internMaterial(scene, component, PAINT_NAMES[i], projv::packColor(PAINT_COLOURS[i]));
            utils::setBlobTiles(blobOf(scene, b.chunk), build(slots));
            // The columns, and the mass that floats the keel 0.3 m deep.
            const float dx = 0.2f, dz = 0.125f, draft = 0.3f;
            float displaced = 0.0f;
            vec3 moment(0.0f);
            for (float x = STERN_X + 0.5f * dx; x < STERN_X + LENGTH; x += dx)
                for (float z = -0.5f * BEAM + 0.5f * dz; z < 0.5f * BEAM; z += dz) {
                    const float s = along(x), half = halfBeam(s);
                    if (std::abs(z) >= half) continue;
                    const float yk = keel(s), yd = deck(s);
                    const float bottom = yk + std::pow(std::abs(z) / half, 1.0f / 0.42f) * (yd - yk);
                    b.points.push_back({vec3(x, bottom + KEEL_Y, z + CENTRE_Z), dx * dz, yd - bottom});
                    const float wet = dx * dz * std::clamp(draft - bottom, 0.0f, yd - bottom);
                    displaced += wet;
                    moment += wet * vec3(x, 0.0f, z + CENTRE_Z);
                }
            b.mass = 1000.0f * displaced;
            // Under the centre of buoyancy, low (ballast in the keel): it rights itself.
            b.centre = vec3(moment.x / displaced, KEEL_Y + 0.22f, CENTRE_Z);
            const float h = 1.0f;
            b.inertia = b.mass / 12.0f * vec3(BEAM * BEAM + h * h, LENGTH * LENGTH + BEAM * BEAM, LENGTH * LENGTH + h * h);
            // Open water near the swell's side, clear of the land: the first such column from (14 m, mid) outwards.
            // The world's start, or the first column near it with a metre of water and nothing over it.
            vec2 at = worldBoatHome() * VOXEL_SCALE;
            for (int r = 0; r < 40; r++) {
                const vec2 tryAt = at + vec2(0.0f, float((r & 1) ? r : -r) * 1.5f);
                if (worldHeight(tryAt.x / VOXEL_SCALE, tryAt.y / VOXEL_SCALE) < -20.0f) { at = tryAt; break; }
            }
            b.home = vec3(w.seaOrigin.x + at.x, b.centre.y - KEEL_Y - draft, w.seaOrigin.z + at.y);
            b.made = true;
            reset(b, scene);
            projv::core::info("gpu_edit_scale: a boat of {:.0f} kg, {} columns, at ({:.1f}, {:.1f})", b.mass, b.points.size(), b.home.x, b.home.z);
        }

        // Reads the simulation back (a frame late) and steps the body over dt.
        void step(Body& b, projv::Scene& scene, const World& w, SeaSim& water, float dt) {
            const SeaSim::Settings& ss = water.settings();
            const size_t cols = size_t(ss.nx) * size_t(ss.nz);
            b.pending.emplace_back(gpu::readback(water.heights(), 0, cols * 4), gpu::readback(water.flow(), 0, cols * 8));
            while (!b.pending.empty() && b.pending.front().first.ready() && b.pending.front().second.ready()) {
                b.heights.resize(cols);
                b.flow.resize(cols * 2);
                std::memcpy(b.heights.data(), b.pending.front().first.get()->data(), cols * 4);
                std::memcpy(b.flow.data(), b.pending.front().second.get()->data(), cols * 8);
                b.pending.pop_front();
            }
            while (b.pending.size() > 6) b.pending.pop_front();
            if (b.heights.empty() || dt <= 0.0f) { place(b, scene); return; }
            const int steps = std::clamp(int(std::ceil(dt * 240.0f)), 1, 24);
            const float h = std::min(dt, 0.1f) / float(steps), rho = 1000.0f, g = ss.gravity;
            for (int k = 0; k < steps; k++) {
                const glm::mat3 R = glm::mat3_cast(b.rotation);
                vec3 force(0.0f, -b.mass * g, 0.0f), torque(0.0f);
                for (const Point& p : b.points) {
                    const vec3 arm = R * (p.local - b.centre);
                    const vec3 at = b.position + arm;
                    const vec3 v = b.velocity + glm::cross(b.spin, arm);
                    vec3 f(0.0f);
                    float water = 0.0f;
                    if (waterAt(b, w, ss, at.x, at.z, water)) {
                        const float sub = std::clamp(water - at.y, 0.0f, p.height), wet = std::clamp(sub / 0.08f, 0.0f, 1.0f);
                        if (sub > 0.0f) {
                            f.y += rho * g * p.area * sub;
                            const vec2 current = flowAt(b, ss, w, at.x, at.z);
                            const vec3 rel = v - vec3(current.x, 0.0f, current.y);
                            const vec3 ax = R[0], az = R[2];
                            f -= wet * rho * p.area * (2.5f * rel.y * vec3(0.0f, 1.0f, 0.0f) + 0.4f * glm::dot(rel, ax) * ax + 5.0f * glm::dot(rel, az) * az);
                        }
                    }
                    const float landTop = landAt(w, at.x, at.z);
                    if (landTop > at.y) {   // aground: a stiff spring, damped, with friction
                        const float depth = std::min(landTop - at.y, 0.3f);
                        f.y += p.area * (6.0e6f * depth - 4.0e4f * std::min(v.y, 0.0f));
                        f.x -= p.area * 2.0e4f * v.x;
                        f.z -= p.area * 2.0e4f * v.z;
                    }
                    force += f;
                    torque += glm::cross(arm, f);
                }
                b.velocity += h * force / b.mass;
                const vec3 local = glm::transpose(R) * torque;
                b.spin += h * (R * (local / b.inertia));
                b.spin *= std::exp(-0.6f * h);
                b.position += h * b.velocity;
                b.rotation = glm::normalize(b.rotation + 0.5f * h * projv::core::quat(0.0f, b.spin.x, b.spin.y, b.spin.z) * b.rotation);
            }
            // Kept on the simulation's sea: back home if it leaves it, or anything goes wrong.
            const float extent = float(ss.nx) * ss.h;
            const vec3 rel = b.position - w.seaOrigin;
            if (!std::isfinite(b.position.x + b.position.y + b.position.z) || rel.x < 2.5f || rel.z < 2.5f || rel.x > extent - 2.5f ||
                rel.z > extent - 2.5f || b.position.y < -6.0f || b.position.y > 10.0f)
                reset(b, scene);
            place(b, scene);
        }
    }

    // ---- A walker: the first-person camera's body, on the land, in the water ------------------------------------
    //
    // A capsule 1.75 m tall and 0.3 m round, on the CPU: it stands on the islands' voxels (stepping up 0.4 m), slides
    // along their walls, and is pushed by the water -- buoyed by how much of it is under the surface, dragged toward
    // the surface's flow (the boat's readbacks: the simulation's heights and flow). The water does not feel it.
    namespace walker {
        constexpr float HEIGHT = 1.75f, RADIUS = 0.3f, EYE = 1.6f, STEP = 0.4f;
        constexpr float WALK = 3.5f, RUN = 7.0f, SWIM = 1.6f, JUMP = 4.2f, GRAVITY = 9.81f;
        struct Body {
            vec3 feet{0.0f}, velocity{0.0f};
            float yaw = 0.0f, pitch = 0.0f;
            bool grounded = false;
            float submerged = 0.0f;   // its share under the water, 0-1
        };
        // Whether world point p is in the land (its voxel solid).
        bool solid(projv::Scene& scene, const World& w, vec3 p) {
            const vec3 v = (p - w.seaOrigin) / VOXEL_SCALE + vec3(0.0f, float(ISLAND_FLOOR), 0.0f);
            return landVoxel(scene, w, ivec3(glm::floor(v)));
        }
        // The ground under a point: the top of the highest solid voxel from `from` down `depth` metres (-1e9: none).
        float groundUnder(projv::Scene& scene, const World& w, vec3 from, float depth) {
            for (float d = 0.0f; d <= depth; d += VOXEL_SCALE) {
                const vec3 p = from - vec3(0.0f, d, 0.0f);
                if (solid(scene, w, p)) return w.seaOrigin.y + (std::floor((p.y - w.seaOrigin.y) / VOXEL_SCALE) + 1.0f) * VOXEL_SCALE;
            }
            return -1e9f;
        }
        // Whether the body at feet would be in a wall: its ring of eight, from a step over its feet to its head.
        bool blocked(projv::Scene& scene, const World& w, vec3 feet) {
            for (float y = STEP + 0.05f; y <= HEIGHT; y += 0.25f)
                for (int k = 0; k < 8; k++) {
                    const float a = float(k) * 0.785398f;
                    if (solid(scene, w, feet + vec3(RADIUS * std::cos(a), y, RADIUS * std::sin(a)))) return true;
                }
            return false;
        }
        // The ground the body stands on: the highest under its centre and ring, from a step over its feet.
        float ground(projv::Scene& scene, const World& w, vec3 feet, float depth) {
            float g = groundUnder(scene, w, feet + vec3(0.0f, STEP, 0.0f), STEP + depth);
            for (int k = 0; k < 4; k++) {
                const float a = float(k) * 1.570796f + 0.785398f;
                g = std::max(g, groundUnder(scene, w, feet + vec3(0.7f * RADIUS * std::cos(a), STEP, 0.7f * RADIUS * std::sin(a)), STEP + depth));
            }
            return g;
        }
        // Put down on the shore nearest the boat's start, along +x: the first column whose land is above the water.
        void place(Body& b, projv::Scene& scene, const World& w) {
            const vec2 home = worldBoatHome();
            for (float x = home.x; x < float(seaVoxels()); x += 4.0f) {
                const vec3 at = w.seaOrigin + vec3(x, 0.0f, home.y) * VOXEL_SCALE;
                const float g = groundUnder(scene, w, at + vec3(0.0f, 8.0f, 0.0f), 16.0f);
                if (g > w.seaOrigin.y + 0.3f) {
                    b.feet = vec3(at.x, g, at.z);
                    break;
                }
            }
            b.velocity = vec3(0.0f);
            b.yaw = 3.14159f;   // facing the sea (-x)
            b.pitch = -0.1f;
        }
        // A step of dt: wish -- the walking direction in its frame (x right, y forward), run, jump.
        void step(Body& b, projv::Scene& scene, const World& w, const boat::Body& readback, const SeaSim::Settings& ss, vec2 wish,
                  bool run, bool jump, float dt) {
            dt = std::min(dt, 1.0f / 20.0f);
            // The water here: how much of the body is under it, and the surface's flow.
            float water = -1e9f;
            const bool wet = !readback.heights.empty() && boat::waterAt(readback, w, ss, b.feet.x, b.feet.z, water);
            b.submerged = wet ? std::clamp((w.seaOrigin.y + water - b.feet.y) / HEIGHT, 0.0f, 1.0f) : 0.0f;
            const vec2 flow = wet && !readback.flow.empty() ? boat::flowAt(readback, ss, w, b.feet.x, b.feet.z) : vec2(0.0f);
            // Walking (or swimming) toward the wished velocity: quickly on the ground, slowly afloat or in the air.
            const vec3 forward(std::cos(b.yaw), 0.0f, std::sin(b.yaw)), right(-std::sin(b.yaw), 0.0f, std::cos(b.yaw));
            const float deep = smooth01(0.35f, 0.7f, b.submerged);
            const float speed = (run ? RUN : WALK) * (1.0f - deep) + SWIM * deep;
            vec3 want = (right * wish.x + forward * wish.y) * speed;
            if (glm::length(wish) > 1.0f) want /= glm::length(wish);
            const float grip = b.grounded ? 12.0f * (1.0f - 0.7f * deep) : 2.0f * deep + 0.5f;
            const vec2 h(b.velocity.x, b.velocity.z);
            vec2 next = h + (vec2(want.x, want.z) - h) * std::min(1.0f, grip * dt);
            // The water's push: dragged toward its flow by the share under it (a wave's run-up carries the body up the
            // beach, the backwash out); buoyed by it, and its motion damped.
            next += (flow - next) * std::min(1.0f, 3.5f * b.submerged * dt);
            b.velocity.x = next.x, b.velocity.z = next.y;
            b.velocity.y -= GRAVITY * dt;
            b.velocity.y += GRAVITY * 1.15f * std::min(b.submerged / 0.75f, 1.0f) * dt;   // afloat with its head out
            b.velocity.y *= 1.0f - std::min(1.0f, 2.5f * b.submerged * dt);
            if (jump && (b.grounded || deep > 0.5f)) b.velocity.y = deep > 0.5f ? 2.0f : JUMP;
            // Moved along each axis apart, a blocked one stopped (so it slides along walls); up a step onto ground.
            for (int axis : {0, 2}) {
                vec3 to = b.feet;
                to[axis] += b.velocity[axis] * dt;
                if (!blocked(scene, w, to)) b.feet = to;
                else b.velocity[axis] = 0.0f;
            }
            b.feet.y += b.velocity.y * dt;
            const float g = ground(scene, w, b.feet, std::max(0.0f, -b.velocity.y * dt) + 0.05f);
            b.grounded = false;
            if (g > -1e8f && b.feet.y <= g + 0.02f && b.velocity.y <= 0.5f) {
                b.feet.y = g;
                b.velocity.y = std::max(b.velocity.y, 0.0f);
                b.grounded = true;
            }
            // Kept in the world: within the sea's columns, over its floor.
            const float lo = 0.5f, hi = float(seaVoxels()) * VOXEL_SCALE - 0.5f;
            b.feet.x = std::clamp(b.feet.x, w.seaOrigin.x + lo, w.seaOrigin.x + hi);
            b.feet.z = std::clamp(b.feet.z, w.seaOrigin.z + lo, w.seaOrigin.z + hi);
            if (b.feet.y < w.seaOrigin.y - 9.0f) place(b, scene, w);
        }
        vec3 eye(const Body& b) { return b.feet + vec3(0.0f, EYE, 0.0f); }
        vec3 look(const Body& b) {
            return vec3(std::cos(b.pitch) * std::cos(b.yaw), std::sin(b.pitch), std::cos(b.pitch) * std::sin(b.yaw));
        }
    }

    struct Demo {
        World world;
        Sea sea;
        Brush brush;
        boat::Body boat;
        float yaw = 0.7f, pitch = 0.32f, distance = 0.0f;
        double logAge = 0.0, editMs = 0.0, drawMs = 0.0;
        int logFrames = 0;
        Counts counted;
        int countedFrames = 0;
        float splashCooldown = 0.0f;
        // The land the brush changed (a stroke's box of the sea's voxel columns, and how long ago), read again into
        // the water's solids and the shore each time a write-back lands: the strokes of the last second, whose
        // write-backs may still be coming.
        struct Changed {
            ivec2 low, high;
            float age;
        };
        std::vector<Changed> landChanged;
        uint64_t landSeen = 0;
        bool resetting = false;   // Delete: the land as generated again, once the brush has let go of every chunk
        walker::Body walker;
        bool firstPerson = false;  // C: the walker's eyes, the mouse looking, WASD walking
    };

    // The land as generated again, in place (the brush holding no chunk: its strokes written back first), and the
    // tables the water reads it by, uploaded. The water's solids are read again when it restarts (startWater).
    void resetLand(Demo& demo, projv::Scene& scene) {
        std::vector<char> anyLand;
        std::vector<utils::TileTable> tables = islandTables(demo.world.ground, anyLand);
        for (size_t i = 0; i < tables.size(); i++)
            if (demo.world.island[i] >= 0) utils::replaceChunkTiles(scene, projv::ChunkHandle(demo.world.island[i]), std::move(tables[i]));
        worldTables(demo.world);
        const std::vector<uint32_t>& bits = demo.world.landBits;
        gpu::updateStorageBuffer(demo.sea.landBits, 0, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bits.data()), bits.size() * 4));
        demo.landChanged.clear();
        demo.resetting = false;
    }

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
        boat::make(demo.boat, scene, demo.world);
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
        app.world.ctx().get<graphics::BasicRenderer>().options.normalFalloff = g_normalFalloff;   // sharp crests
        app.world.ctx().get<graphics::BasicRenderer>().options.specular = true;   // the water's sun and sky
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
        if (input.pressed(projv::Key::C)) {
            demo.firstPerson = !demo.firstPerson;
            if (demo.firstPerson) walker::place(demo.walker, scene, demo.world);
            graphics::setCursorCaptured(app, window, demo.firstPerson);
            projv::core::info("gpu_edit_scale: {}", demo.firstPerson ? "first person (C: back to the orbit)" : "the orbit camera");
        }
        if (input.pressed(projv::Key::Space) && !demo.firstPerson) {
            demo.sea.paused = !demo.sea.paused;
            projv::core::info("gpu_edit_scale: the sea {}", demo.sea.paused ? "paused (Space)" : "running");
        }
        if (input.pressed(projv::Key::N)) {
            bool& smooth = app.world.ctx().get<graphics::BasicRenderer>().options.smoothNormals;
            smooth = !smooth;
        }
        if (input.pressed(projv::Key::M)) {   // the smoothed normals' sharpness: 0.35 (round), 0.8, 1.5 (sharp)
            float& falloff = app.world.ctx().get<graphics::BasicRenderer>().options.normalFalloff;
            falloff = falloff < 0.5f ? 0.8f : falloff < 1.0f ? 1.5f : 0.35f;
            projv::core::info("gpu_edit_scale: normals' falloff {}", falloff);
        }
        if (input.pressed(projv::Key::T)) {   // the water see-through: the renderer's transparency, and every water voxel clear
            demo.sea.clear = !demo.sea.clear;
            app.world.ctx().get<graphics::BasicRenderer>().options.transparency = demo.sea.clear;
            demo.sea.refresh.assign(demo.sea.refresh.size(), true);
        }
        if ((g_world == WorldKind::Whirlpool || g_world == WorldKind::Gorge) &&
            (input.pressed(projv::Key::LeftBracket) || input.pressed(projv::Key::RightBracket))) {
            // 1 m/s steps from 1 (none would lose its direction) to 18 (the particles' speed is held under 20).
            demo.sea.inflow = std::clamp(demo.sea.inflow + (input.pressed(projv::Key::RightBracket) ? 1.0f : -1.0f), 1.0f, 18.0f);
            demo.sea.water.setSourceSpeed(demo.sea.inflow);
            const float r = demo.sea.water.settings().sourceAt.w;
            projv::core::info("gpu_edit_scale: the inflow {:.0f} m/s, {:.1f} m^3/s", demo.sea.inflow, 3.14159f * r * r * demo.sea.inflow);
        } else if (input.pressed(projv::Key::LeftBracket) || input.pressed(projv::Key::RightBracket)) {
            demo.sea.swell = std::clamp(demo.sea.swell * (input.pressed(projv::Key::RightBracket) ? 1.4f : 1.0f / 1.4f), 0.05f, 4.0f);
            demo.sea.water.setSwell(demo.sea.swell);
            projv::core::info("gpu_edit_scale: the swell {:.2f} m high (its amplitude), {:.0f} m long", demo.sea.swell,
                              demo.sea.water.settings().swellLength);
        }
        const float dt = app.time().unscaledDelta;
        demo.splashCooldown -= dt;
        if (!demo.sea.paused) demo.sea.time += std::min(dt, 0.1f);
        if (input.pressed(projv::Key::B)) boat::reset(demo.boat, scene);
        if (input.pressed(projv::Key::Comma) || input.pressed(projv::Key::Period)) {
            demo.sea.vorticity = std::clamp(demo.sea.vorticity + (input.pressed(projv::Key::Period) ? 0.1f : -0.1f), 0.0f, 2.0f);
            if (demo.sea.vorticity < 0.05f) demo.sea.vorticity = 0.0f;
            demo.sea.water.setVorticity(demo.sea.vorticity);
            projv::core::info("gpu_edit_scale: vorticity confinement {:.1f} (, and .)", demo.sea.vorticity);
        }
        auto restartWater = [&] {   // the water from the start, the land as it is
            demo.sea.water.destroy();
            if (startWater(demo.sea, scene, demo.world)) {
                demo.sea.water.setSwell(demo.sea.swell);
                demo.sea.simTime = double(demo.sea.time);
                demo.sea.splatted = false;
                static const std::vector<uint8_t> none(size_t(seaVoxels()) * size_t(seaVoxels()) * 4, 0);
                for (gpu::StorageBuffer& f : demo.sea.foam) gpu::updateStorageBuffer(f, 0, none);
                boat::reset(demo.boat, scene);
                return true;
            }
            projv::core::error("gpu_edit_scale: the water did not restart");
            app.closeRequested = true;
            return false;
        };
        if (input.pressed(projv::Key::Backspace) && restartWater()) projv::core::info("gpu_edit_scale: the water restarted (Backspace)");
        // Delete: everything from the start -- the land as generated (the brush's strokes gone), the tables the water
        // reads it by, the water and the boat. The brush lets go of its chunks first (render: written back), then the
        // islands are generated again in place.
        if (input.pressed(projv::Key::Delete)) demo.resetting = true;
        if (demo.resetting && demo.brush.held.empty()) {
            resetLand(demo, scene);
            if (restartWater()) projv::core::info("gpu_edit_scale: everything restarted, the land included (Delete)");
        }
        if (demo.boat.made) boat::step(demo.boat, scene, demo.world, demo.sea.water, demo.sea.paused ? 0.0f : dt);
        const float extent = float(seaVoxels()) * VOXEL_SCALE;
        auto& view = app.world.ctx().get<projv::CameraView>();
        if (demo.firstPerson) {   // the walker: the mouse looks, WASD walks, Shift runs, Space jumps
            walker::Body& b = demo.walker;
            b.yaw += 0.0025f * input.cursorDelta.x;
            b.pitch = std::clamp(b.pitch - 0.0025f * input.cursorDelta.y, -1.5f, 1.5f);
            const vec2 wish(float(input.down(projv::Key::D)) - float(input.down(projv::Key::A)),
                            float(input.down(projv::Key::W)) - float(input.down(projv::Key::S)));
            walker::step(b, scene, demo.world, demo.boat, demo.sea.water.settings(), wish, input.down(projv::Key::LeftShift),
                         input.pressed(projv::Key::Space), dt);
            view.position = walker::eye(b);
            view.forward = walker::look(b);
        } else {
        if (input.down(projv::Key::A)) demo.yaw -= 0.8f * dt;
        if (input.down(projv::Key::D)) demo.yaw += 0.8f * dt;
        if (input.down(projv::Key::W)) demo.distance = std::max(0.05f * extent, demo.distance - 0.5f * extent * dt);
        if (input.down(projv::Key::S)) demo.distance = std::min(2.0f * extent, demo.distance + 0.5f * extent * dt);
        if (input.down(projv::Key::R)) demo.pitch = std::min(1.45f, demo.pitch + 0.6f * dt);
        if (input.down(projv::Key::F)) demo.pitch = std::max(-0.6f, demo.pitch - 0.6f * dt);
        placeCamera(view, demo);
        }
        if (input.scroll.y != 0.0f)
            demo.brush.radius = std::clamp(int(float(demo.brush.radius) * std::pow(1.15f, input.scroll.y)), BRUSH_MIN, BRUSH_MAX);

        // The brush, aimed through the CPU's tables (the islands, every stroke written back; the sea is not).
        const bool carve = input.down(projv::MouseButton::Left), fill = input.down(projv::MouseButton::Right);
        if ((carve || fill) && !input.wantCaptureMouse) {
            const vec2 size(window.getWindowResolution());
            const vec2 at = demo.firstPerson ? vec2(0.5f) : input.cursor / size;   // first person: the screen's centre
            const vec3 dir = utils::rayDirectionThroughImage(at, size, view.forward, view.verticalFovDegrees);
            utils::VoxelPick pick = utils::pickVoxel(scene, view.position, dir);
            bool onSea = pick.hit && std::find(demo.world.sea.begin(), demo.world.sea.end(), uint32_t(pick.chunk)) != demo.world.sea.end();
            if (onSea) {
                // Through the water to the land under it, within 12 m: the brush works on a beach under the waves.
                // (The sea is shown only, so its voxels are not the brush's.)
                const vec3 from = (pick.worldPosition - demo.world.seaOrigin) / VOXEL_SCALE + vec3(0.0f, float(ISLAND_FLOOR), 0.0f);
                for (float t = 0.0f; t < 12.0f / VOXEL_SCALE; t += 0.5f) {
                    const vec3 p = from + dir * t;
                    if (landVoxel(scene, demo.world, ivec3(glm::floor(p)))) {
                        pick.worldPosition = demo.world.seaOrigin + (glm::floor(p) + 0.5f - vec3(0.0f, float(ISLAND_FLOOR), 0.0f)) * VOXEL_SCALE;
                        onSea = false;
                        break;
                    }
                }
            }
            if (onSea && demo.splashCooldown <= 0.0f) {   // open water: a stroke on it splashes the water
                const vec3 at = pick.worldPosition - demo.world.seaOrigin;   // metres from the sea's corner, at its level
                demo.sea.water.splash(vec3(at.x, 0.0f, at.z), 0.75f + float(demo.brush.radius) * VOXEL_SCALE * 0.5f, 2.5f);
                demo.splashCooldown = 0.12f;
            }
            if (pick.hit && !onSea && !demo.resetting) {
                const vec3 local = (pick.worldPosition - demo.world.seaOrigin) / VOXEL_SCALE + vec3(0.0f, float(ISLAND_FLOOR), 0.0f);
                stroke(demo.brush, scene, demo.world, ivec3(glm::floor(local)), demo.brush.radius, fill && !carve);
                demo.landChanged.push_back({ivec2(int(local.x), int(local.z)) - demo.brush.radius - 1,
                                            ivec2(int(local.x), int(local.z)) + demo.brush.radius + 1, 0.0f});
            }
        }
        // The land again as each write-back lands (or a chunk is let go): the water's solids, then the shore.
        for (Demo::Changed& c : demo.landChanged) c.age += dt;
        std::erase_if(demo.landChanged, [](const Demo::Changed& c) { return c.age > 1.0f; });
        uint64_t landed = demo.brush.released;
        for (const auto& [index, held] : demo.brush.held) landed += held.edit.writeBacks();
        if (!demo.landChanged.empty() && landed != demo.landSeen) {
            ivec2 low = demo.landChanged[0].low, high = demo.landChanged[0].high;
            for (const Demo::Changed& c : demo.landChanged) {
                low = glm::min(low, c.low);
                high = glm::max(high, c.high);
            }
            landSolids(demo.sea, scene, demo.world, low / SIM_VOXELS, high / SIM_VOXELS);
            landShore(demo.sea, scene, demo.world, low, high);
        }
        demo.landSeen = landed;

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
        finishBrush(demo.brush, scene, *gpuData, demo.resetting ? 0 : 120);   // a reset lets every chunk go at once
    }

    void shutdown(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        demo.boat.pending.clear();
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
        app.world.ctx().get<graphics::BasicRenderer>().options.normalFalloff = g_normalFalloff;   // sharp crests
        app.world.ctx().get<graphics::BasicRenderer>().options.specular = true;   // the water's sun and sky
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
        boat::make(demo.boat, scene, demo.world);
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
        // The water's voxels in the band and the whitewater's (flip_occupancy.comp, white_draw.comp), as the cells job
        // read them.
        std::vector<uint32_t> occupied, white;
        {
            const size_t words = size_t(SEA_CHUNK) * SEA_CHUNK * LAND_WORDS;
            const auto o = gpu::readback(demo.sea.water.occupancy(), 0, words * 4), w = gpu::readback(demo.sea.water.spray(), 0, words * 4);
            for (int i = 0; i < 10 && !(o.ready() && w.ready()); i++) gpu::frame();
            if (o.ready() && w.ready()) {
                occupied.resize(words), white.resize(words);
                std::memcpy(occupied.data(), o.get()->data(), words * 4);
                std::memcpy(white.data(), w.get()->data(), words * 4);
            }
        }
        if (check(surface.size() == size_t(SEA_CHUNK) * SEA_CHUNK * 4 && !occupied.empty(), "the sea's surface and voxel bits read back")) {
            const float t = demo.sea.look;
            uint64_t sampled = 0, wrong = 0, foamy = 0, underground = 0, wrongUnder = 0;
            std::vector<float> tops;
            for (uint32_t i = 0; i < 400000; i++) {
                const uint32_t h = seaHashU(i, 17u, 3u);
                const int x = int(h % SEA_CHUNK), z = int((h >> 10) % SEA_CHUNK);
                const float* col = &surface[(size_t(x) + size_t(SEA_CHUNK) * size_t(z)) * 4];
                if (demo.world.shore[size_t(x) + size_t(SEA_CHUNK) * size_t(z)] >= 0.5f && !startsDry(float(x) * VOXEL_SCALE, float(z) * VOXEL_SCALE)) {   // the open sea
                    tops.push_back(col[0]);
                }
                foamy += col[1] > 0.3f ? 1 : 0;
                const ivec3 v(x, int(std::floor(col[0])) - int(seaHashU(i, 5u, 9u) % 40u) + 2, z);
                uint8_t slot = 0;
                const bool set = utils::tileTableVoxel(after, v + ivec3(0, SEA_LEVEL, 0), &slot);
                // As sea_cells.comp: in the band, water only where its bit is (else air up to the column's top), the
                // land's voxels none, the whitewater's white.
                const int b = v.y - (LAND_FROM - ISLAND_FLOOR);
                const size_t word = (size_t(x) + size_t(SEA_CHUNK) * size_t(z)) * LAND_WORDS + size_t(b / 32);
                const bool inBand = b >= 0 && b < LAND_VOXELS;
                const bool land = inBand && ((demo.world.landBits[word] >> (b % 32)) & 1u) != 0u;
                const bool water = inBand && ((occupied[word] >> (b % 32)) & 1u) != 0u;
                uint32_t want = land || (inBand && !water && float(v.y) + 0.5f < col[0]) ? 0u : seaVoxel(v, col[0], col[1], col[2], t);
                if (!land && inBand && ((white[word] >> (b % 32)) & 1u) != 0u) want = 1u;   // the foam slot (SEA_NAMES[0])
                // Under the ground (col[3]) the cells job leaves no water, and a whole depth block fills it all the
                // same: inside the land, never seen. Counted apart, and only the voxels decided one by one held to it.
                if (float(v.y) < col[3]) {
                    underground++;
                    wrongUnder += set && want == 0 && seaVoxel(v, col[0], col[1], col[2], t) == 0 ? 1 : 0;   // water where the surface has none (whitewater
                                                                                                              // in a cave under the land's top is not)
                    continue;
                }
                sampled++;
                wrong += (set != (want != 0)) || (set && slot != uint32_t(demo.world.seaSlot0) + want - 1u) ? 1 : 0;
            }
            check(wrong * 1000 <= sampled && wrongUnder == 0, "the sea's voxels are its surface's, on the CPU: " + std::to_string(wrong) + " of " +
                                               std::to_string(sampled) + " sampled near the surface differ; under the ground, " +
                                               std::to_string(wrongUnder) + " of " + std::to_string(underground) + " are water above the surface");
            // The open sea's surface, its 2nd to 98th percentile (a column with no water in the band -- a drain, a cave --
            // is not the swell); none in the whirlpool, which has no swell.
            std::sort(tops.begin(), tops.end());
            const float lowest = tops.empty() ? 0.0f : tops[tops.size() / 50], highest = tops.empty() ? 0.0f : tops[tops.size() - 1 - tops.size() / 50];
            if (g_world != WorldKind::Whirlpool)
                check(highest - lowest > 4.0f && highest - lowest < 40.0f,
                      "the swell is there: the surface spans " + std::to_string(lowest) + " to " + std::to_string(highest) +
                          " voxels (2nd to 98th percentile), foam on " + std::to_string(foamy) + " of the columns sampled");
        }
        // The boat floats: over 5 s of swell, its keel stays under the water by about its draft and it stays upright.
        {
            boat::Body& b = demo.boat;
            const SeaSim::Settings& bs = demo.sea.water.settings();
            float lowKeel = 1e9f, highKeel = -1e9f, tilt = 0.0f;
            for (int i = 0; i < 300; i++) {
                demo.sea.time += 1.0f / 60.0f;
                frame(true);
                boat::step(b, scene, demo.world, demo.sea.water, 1.0f / 60.0f);
                if (i < 60 || b.heights.empty()) continue;   // settling from where it was put
                const vec3 keel = b.position + glm::mat3_cast(b.rotation) * (vec3(b.centre.x, boat::KEEL_Y, boat::CENTRE_Z) - b.centre);
                float water = 0.0f;
                if (!boat::waterAt(b, demo.world, bs, keel.x, keel.z, water)) continue;
                lowKeel = std::min(lowKeel, water - keel.y);
                highKeel = std::max(highKeel, water - keel.y);
                tilt = std::max(tilt, std::acos(std::clamp((glm::mat3_cast(b.rotation) * vec3(0.0f, 1.0f, 0.0f)).y, -1.0f, 1.0f)) * 57.3f);
            }
            check(lowKeel > 0.05f && highKeel < 0.7f && tilt < 35.0f,
                  "the boat floats: its keel " + std::to_string(lowKeel) + " to " + std::to_string(highKeel) + " m under the water, tilting at most " +
                      std::to_string(tilt) + " degrees, at (" + std::to_string(b.position.x) + ", " + std::to_string(b.position.z) + ")");
        }
        // The walker: put on the shore it stands; walked into the sea, the water takes it -- buoyed, not sunk to the
        // floor, not thrown out of the world.
        {
            walker::Body& w = demo.walker;
            walker::place(w, scene, demo.world);
            const vec3 start = w.feet;
            const SeaSim::Settings& ws = demo.sea.water.settings();
            auto walk = [&](vec2 wish, int frames) {
                for (int i = 0; i < frames; i++) {
                    demo.sea.time += 1.0f / 60.0f;
                    frame(true);
                    boat::step(demo.boat, scene, demo.world, demo.sea.water, 1.0f / 60.0f);
                    walker::step(w, scene, demo.world, demo.boat, ws, wish, false, false, 1.0f / 60.0f);
                }
            };
            walk(vec2(0.0f), 60);
            const bool stands = w.grounded && std::abs(w.feet.y - start.y) < 0.3f;
            float deepest = 0.0f, lowest = 1e9f;
            for (int k = 0; k < 6; k++) {
                walk(vec2(0.0f, 1.0f), 60);   // facing the sea (place: -x)
                deepest = std::max(deepest, w.submerged);
                lowest = std::min(lowest, w.feet.y - demo.world.seaOrigin.y);
            }
            check(stands && deepest > 0.3f && lowest > -8.5f && std::isfinite(w.feet.x + w.feet.y + w.feet.z),
                  "the walker stands on the shore and the sea takes it: " + std::string(stands ? "standing" : "not standing") +
                      ", at most " + std::to_string(deepest) + " of it under the water, its feet down to " + std::to_string(lowest) +
                      " m, " + std::to_string(glm::length(vec2(w.feet.x - start.x, w.feet.z - start.z))) + " m from where it was put");
        }
        // The other worlds: 20 s, the sea staying a sea (no water made, none far above the swell) and finite.
        if (g_world != WorldKind::Bay) {
            const SeaSim::Settings& ws = demo.sea.water.settings();
            float worst = -1e9f, reservoirLow = 1e9f, reservoirHigh = -1e9f, seaward = 0.0f;
            bool finite = true;
            for (int second = 0; second < 20; second++) {
                for (int i = 0; i < 60; i++) {
                    demo.sea.time += 1.0f / 60.0f;
                    frame(true);
                }
                const auto back = gpu::readback(demo.sea.water.heights(), 0, size_t(ws.nx) * ws.nz * 4);
                for (int k = 0; k < 10 && !back.ready(); k++) frame(false);
                if (!back.ready()) continue;
                const float* hs = reinterpret_cast<const float*>(back.get()->data());
                for (size_t k = 0; k < size_t(ws.nx) * ws.nz; k++) {
                    finite = finite && std::isfinite(hs[k]);
                    // The gorge's reservoir (behind the dam) is meant to be high: held apart, its middle's level.
                    const float vx = (float(k % size_t(ws.nx)) + 0.5f) * ws.h / VOXEL_SCALE, vz = (float(k / size_t(ws.nx)) + 0.5f) * ws.h / VOXEL_SCALE;
                    if (g_world == WorldKind::Gorge && vx >= GORGE_DAM) {
                        if (glm::length(vec2(vx, vz) - GORGE_RESERVOIR) < 40.0f && second >= 10)
                            reservoirLow = std::min(reservoirLow, hs[k]), reservoirHigh = std::max(reservoirHigh, hs[k]);
                        continue;
                    }
                    worst = std::max(worst, hs[k]);
                }
                if (g_world == WorldKind::Gorge && second == 19) {   // the gorge's water going to the sea, below the plunge pool
                    const auto fb = gpu::readback(demo.sea.water.flow(), 0, size_t(ws.nx) * ws.nz * 8);
                    for (int k = 0; k < 20 && !fb.ready(); k++) frame(false);
                    if (fb.ready()) {
                        const float* f = reinterpret_cast<const float*>(fb.get()->data());
                        int n = 0;
                        for (int x = 0; x < ws.nx; x++) {
                            const float vx = (float(x) + 0.5f) * ws.h / VOXEL_SCALE;
                            if (vx < GORGE_MOUTH + 60.0f || vx > GORGE_DAM - 100.0f) continue;
                            const int z = int(gorgeCentre(vx) * VOXEL_SCALE / ws.h);
                            seaward += -f[size_t(x + ws.nx * z) * 2], n++;
                        }
                        seaward /= float(std::max(n, 1));
                    }
                }
            }
            check(finite && worst < 1.5f, "the sea stays a sea for 20 s: the highest water " + std::to_string(worst) + " m" +
                                               (g_world == WorldKind::Gorge ? " (the reservoir apart)" : ""));
            if (g_world == WorldKind::Gorge) {
                check(reservoirLow > 3.0f && reservoirHigh < 5.8f, "the reservoir is kept full by the river, under the band's top: " +
                                                                      std::to_string(reservoirLow) + " to " + std::to_string(reservoirHigh) + " m");
                check(seaward > 0.2f, "the gorge's water runs to the sea: " + std::to_string(seaward) + " m/s down it, on average");
            }
            if (g_world == WorldKind::Whirlpool) {   // the water's turning about the hole, and its surface there
                const size_t cols = size_t(ws.nx) * ws.nz;
                const auto fb = gpu::readback(demo.sea.water.flow(), 0, cols * 8);
                const auto hb = gpu::readback(demo.sea.water.heights(), 0, cols * 4);
                for (int k = 0; k < 20 && !(fb.ready() && hb.ready()); k++) frame(false);
                if (fb.ready() && hb.ready()) {
                    const float* f = reinterpret_cast<const float*>(fb.get()->data());
                    const float* hs = reinterpret_cast<const float*>(hb.get()->data());
                    const vec2 c = WHIRL_CENTRE * VOXEL_SCALE;
                    for (float ring : {1.5f, 3.0f, 6.0f, 9.0f}) {
                        float swirl = 0.0f, level = 0.0f;
                        int n = 0;
                        for (int z = 0; z < ws.nz; z++)
                            for (int x = 0; x < ws.nx; x++) {
                                const vec2 d = (vec2(float(x), float(z)) + 0.5f) * ws.h - c;
                                if (std::abs(glm::length(d) - ring) > 0.5f * ws.h) continue;
                                const size_t k = size_t(x + ws.nx * z);
                                swirl += glm::dot(vec2(f[k * 2], f[k * 2 + 1]), vec2(-d.y, d.x) / glm::length(d));
                                level += hs[k];
                                n++;
                            }
                        if (n > 0) std::printf("  the whirlpool at %.1f m from the hole: turning %.2f m/s, its surface %.2f m\n", ring, swirl / float(n), level / float(n));
                    }
                }
            }
            demo.boat.pending.clear();
            destroySea(demo.sea);
            demo.brush.held.clear();
            demo.brush.classify.destroy();
            demo.brush.cells.destroy();
            graphics::destroyGPUData(gpuData);
            std::printf("%s: %d\n", failures == 0 ? "PASS" : "FAIL", failures);
            return failures == 0 ? 0 : 1;
        }
        // A splash, in open water: the water there moves more than at a place the swell moves alike (as far along it,
        // 12 m aside, both over the flat of the shelf, past the swell's zone), and stays bounded.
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
                const int x = 140 + int(seaHashU(uint32_t(k), 1u, 2u) % 50u);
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
                        if (now[i] > ss.bandBottom + 0.01f) most = std::max(most, std::abs(now[i]));   // wet columns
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
            // Delete's reset: the brush lets go, the land is as generated again -- the clay gone.
            for (int i = 0; i < 120 && !demo.brush.held.empty(); i++) {
                finishBrush(demo.brush, scene, gpuData, 0);
                gpu::frame();
            }
            const bool letGo = demo.brush.held.empty();
            if (letGo) resetLand(demo, scene);
            frame(false);
            const utils::TileTable& fresh = utils::blobTiles(blobOf(scene, uint32_t(demo.world.island[size_t(index)])));
            uint8_t freshSlot = 0;
            const bool freshSet = utils::tileTableVoxel(fresh, centre - corner, &freshSlot);
            check(letGo && (!freshSet || freshSlot != demo.world.ground[Clay]), "Delete's reset puts the land back as generated: the stroke's clay gone");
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
            landShore(demo.sea, scene, demo.world, (beach - 8) * SIM_VOXELS, (beach + 9) * SIM_VOXELS - 1);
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
        // A channel cut from the sea through the ridge into the valley (below the sea level): the sea floods it and
        // stays a sea -- no water made, none above the swell's crests anywhere, for 20 s.
        {
            const SeaSim::Settings& ss = demo.sea.water.settings();
            const float coast = 0.5f * float(SEA_CHUNK);
            // Dug fast and deep under the water (the shelf off the beach), the land read as each stroke lands: the hole
            // fills, and the sea stays a sea.
            for (int y = ISLAND_FLOOR - 24; y >= 0; y -= 12) {
                stroke(demo.brush, scene, demo.world, ivec3(int(coast) - 60, y, 700), 48, false);
                frame(true);
                frame(true);
                landSolids(demo.sea, scene, demo.world, ivec2(0), ivec2(ss.nx - 1, ss.nz - 1)), landShore(demo.sea, scene, demo.world, ivec2(0), ivec2(seaVoxels() - 1));
                frame(true);
            }
            for (int x = int(coast) - 40; x <= int(coast) + 300; x += 24) {
                stroke(demo.brush, scene, demo.world, ivec3(x, ISLAND_FLOOR - 16, 512), 48, false);
                frame(false);
            }
            for (int i = 0; i < 30; i++) frame(false);
            landSolids(demo.sea, scene, demo.world, ivec2(0), ivec2(ss.nx - 1, ss.nz - 1)), landShore(demo.sea, scene, demo.world, ivec2(0), ivec2(seaVoxels() - 1));
            float worst = -1e9f;
            for (int second = 0; second < 20; second++) {
                for (int i = 0; i < 60; i++) {
                    demo.sea.time += 1.0f / 60.0f;
                    frame(true);
                }
                const auto back = gpu::readback(demo.sea.water.heights(), 0, size_t(ss.nx) * ss.nz * 4);
                for (int k = 0; k < 10 && !back.ready(); k++) frame(false);
                if (!back.ready()) continue;
                std::vector<float> hs(size_t(ss.nx) * ss.nz);
                std::memcpy(hs.data(), back.get()->data(), hs.size() * 4);
                float highest = -1e9f, sea = 0.0f, valley = -1e9f;
                for (int z = 0; z < ss.nz; z++)
                    for (int x = 0; x < ss.nx; x++) {
                        const float h = hs[size_t(x + ss.nx * z)];
                        if (h <= ss.bandBottom + 0.01f) continue;
                        highest = std::max(highest, h);
                        if (x * SIM_VOXELS > int(coast) + 260 && x * SIM_VOXELS < int(coast) + 340 && std::abs(z * SIM_VOXELS - 512) < 200)
                            valley = std::max(valley, h);
                    }
                for (int z = 0; z < ss.nz; z++) sea += hs[size_t(4 + ss.nx * z)] / float(ss.nz);
                worst = std::max(worst, highest);
                std::printf("  flood %2d s: highest %.2f m, the open sea %.2f m, the valley %.2f m\n", second + 1, highest, sea, valley);
            }
            check(worst < 1.5f, "a channel to the valley floods it and the sea stays a sea: the highest water in 20 s " +
                                     std::to_string(worst) + " m");
            // The water's edge picks a state: over 5 s, how often a column changes between wet and dry in the
            // simulation's columns and as drawn (the particles' surface at each column's centre), each frame read back.
            {
                const size_t cols = size_t(ss.nx) * size_t(ss.nz);
                std::deque<std::pair<gpu::Pending<std::vector<uint8_t>>, gpu::Pending<std::vector<uint8_t>>>> queued;
                std::vector<uint8_t> rawWas, drawnWas;
                size_t rawChanges = 0, drawnChanges = 0, frames = 0;
                std::vector<int> flipsAt(cols, 0);
                auto take = [&](bool all) {
                    while (!queued.empty() && (queued.front().first.ready() || all) && queued.front().second.ready()) {
                        const std::vector<uint8_t>* r = queued.front().first.get();
                        const std::vector<uint8_t>* d = queued.front().second.get();
                        if (r && d) {
                            const float* rh = reinterpret_cast<const float*>(r->data());
                            const uint32_t* dh = reinterpret_cast<const uint32_t*>(d->data());
                            std::vector<uint8_t> rawNow(cols), drawnNow(cols);
                            const int n = seaVoxels();
                            for (size_t i = 0; i < cols; i++) {
                                rawNow[i] = rh[i] > ss.bandBottom + 1e-3f;
                                const int vx = int(i % size_t(ss.nx)) * SIM_VOXELS + SIM_VOXELS / 2, vz = int(i / size_t(ss.nx)) * SIM_VOXELS + SIM_VOXELS / 2;
                                drawnNow[i] = dh[size_t(vx) + size_t(n) * size_t(vz)] != 0u;
                            }
                            if (!rawWas.empty())
                                for (size_t i = 0; i < cols; i++) {
                                    rawChanges += rawNow[i] != rawWas[i];
                                    drawnChanges += drawnNow[i] != drawnWas[i];
                                    if (drawnNow[i] != drawnWas[i]) flipsAt[i]++;
                                }
                            rawWas = std::move(rawNow);
                            drawnWas = std::move(drawnNow);
                            frames++;
                        }
                        queued.pop_front();
                    }
                };
                for (int i = 0; i < 300; i++) {
                    demo.sea.time += 1.0f / 60.0f;
                    frame(true);
                    queued.emplace_back(gpu::readback(demo.sea.water.heights(), 0, cols * 4), gpu::readback(demo.sea.water.surface(), 0, size_t(seaVoxels()) * size_t(seaVoxels()) * 4));
                    take(false);
                }
                for (int k = 0; k < 10 && !queued.empty(); k++) frame(false), take(false);
                std::printf("  the edge over %zu frames: columns changing wet/dry %zu in the simulation, %zu drawn\n", frames, rawChanges, drawnChanges);
                const int most = *std::max_element(flipsAt.begin(), flipsAt.end());
                check(frames > 200 && most <= 10, "the water's edge picks a state: in 5 s no column changes between water and none more than " +
                                                      std::to_string(most) + " times (" + std::to_string(drawnChanges) + " changes drawn, " +
                                                      std::to_string(rawChanges) + " in the simulation)");
            }
        }
        demo.boat.pending.clear();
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
        else if (std::strcmp(argv[i], "--world") == 0 && i + 1 < argc) {
            const std::string name = argv[++i];
            if (name == "bay") g_world = WorldKind::Bay;
            else if (name == "coast") g_world = WorldKind::Coast;
            else if (name == "atoll") g_world = WorldKind::Atoll;
            else if (name == "whirlpool") g_world = WorldKind::Whirlpool;
            else if (name == "gorge") g_world = WorldKind::Gorge, g_inflow = 2.5f;
            else {
                std::fprintf(stderr, "gpu_edit_scale: --world is bay, coast, atoll, whirlpool or gorge\n");
                return 2;
            }
        }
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
