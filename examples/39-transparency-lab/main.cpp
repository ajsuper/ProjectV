// ProjectV Transparency Lab (temporary, branch lab/transparency)
//
// Exercises the shader library's transparency path (pjv_scene.sc: the peel) and compares ways of doing it.
// Scenes are built here, in code; the renderer is one pass compiled once per variant (renderer/shaders/lab.sc):
//
//   1 off     PJV_SCENE_TRANSPARENCY not compiled          the floor
//   2 base    the library as on main
//   3 skip    layers count surfaces; uniform tiles crossed in one step
//   4 lean    skip + solo interval from tMin + no decoded materials in the march state
//   5 gate    compiled in, not asked for                   what the gate alone costs
//   6 budget  base + layers count surfaces (no tile skip)
//   7 run     lean + a body's voxels summed and applied once (no pow/exp per voxel), same palette entry
//             recognised without decoding it
//   8 grant   run + the component that won a pass may consume up to the next OTHER component's content
//             (not just its box), and a tie between components goes to the opaque voxel
//   9 notie   grant without the tie rule (what the tie's material fetches cost)
//   (grant with 4 scene-level passes was tried: the same shader, byte for byte -- the pass loop is not unrolled)
//
//   ./transparency_lab [--map none|panes|volumes|mixed|ocean] [--split 64|256] [--objects] [--opaque] [--variant 1..9]
//   --check     every variant against the CPU reference, on orthographic test rays, then exit
//   --bench     every variant's GPU ms on the map's fixed views, then exit (also prints shader sizes)
//   --size WxH  window size (default 1600x900)
//   --budget N  primary layer budget (default 16, as the advanced renderer); --shadow-budget N (default 4)
//   --stochastic  primary interfaces chosen at random per ray (as the renderers do), not by expectation
//   --out DIR   where --check writes its captures (default lab_out)
//   ocean only: --split S cuts the ocean into S^3 components (adjacent, not overlapping); --objects adds a
//   submarine (on the ocean's voxel lattice), a fish school (off it) and a tilted wreck (rotated): separate
//   components standing inside the ocean's water.
//
// Keys: 1-9 variant, V view (shaded, transmittance, hit/stop/layers, stop reason, steps), H shadows,
//       T stochastic/analytic, C print camera, B next bench view, WASD/RF move, mouse look, Shift fast.
//
// --opaque builds the same map with every material opaque: identical geometry, nothing to see through --
// the "with and without" comparison for a fixed cost.
// LAB_REF_IMAGE=prefix: the CPU reference as PPMs (check directions and the map's views), no window.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <bgfx/bgfx.h>

#include "core/application.h"
#include "core/log.h"
#include "core/math.h"
#include "core/paths.h"
#include "graphics/camera.h"
#include "graphics/engine_shaders.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/manage_resources.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "ui/ui.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_query.h"

#include "film.h"   // --renderer film-fast: the gallery's film (examples/shared)
#include "utils/tile_table.h"
#include "utils/voxel_management.h"

namespace {

using projv::core::ivec3;
using projv::core::quat;
using projv::core::vec3;
using projv::core::vec4;

constexpr int   N = 256;           // the classic maps' main chunk
constexpr int   SN = 64;           // the showcase chunk (mixed map)
constexpr float VOX = 0.125f;      // world units per voxel, every component
const ivec3 SHOW_AT{96, 120, 96};  // the showcase's corner, in main voxels

constexpr int VARIANTS = 10;
const char* VARIANT_NAMES[VARIANTS] = {"off", "base", "skip", "lean", "gate", "budget", "run", "grant", "notie", "fast"};

// ---------------------------------------------------------------------------------------------------------
// Materials
// ---------------------------------------------------------------------------------------------------------

struct LabMaterial {
    std::string name;
    projv::Color colour;
    float transparency;   // 0 opaque
    float transmission;   // extinction byte (see pjvMediumAbsorption)
    float emission;       // strength
    float glossiness;
    projv::Color glow{0, 0, 0};   // emission colour; black: the albedo's
};

// Index 0 is air. Every component gets this whole palette, in this order.
std::vector<LabMaterial> g_materials = {
    {"air", {0, 0, 0}, 0, 0, 0, 0},
    {"floor light", {190, 188, 180}, 0, 0, 0, 0},
    {"floor dark", {70, 72, 80}, 0, 0, 0, 0},
    {"wall red", {200, 60, 50}, 0, 0, 0, 0},
    {"wall green", {60, 170, 80}, 0, 0, 0, 0},
    {"wall blue", {60, 90, 200}, 0, 0, 0, 0},
    {"wall white", {230, 230, 230}, 0, 0, 0, 0},
    {"stone", {150, 140, 125}, 0, 0, 0, 0},
    {"statue", {230, 200, 90}, 0, 0, 0, 0},
};

int addMaterial(const std::string& name, projv::Color c, float transparency, float transmission = 0.0f, float emission = 0.0f) {
    g_materials.push_back({name, c, transparency, transmission, emission, 0.0f});
    return int(g_materials.size()) - 1;
}

// What the GPU decodes, recomputed from the packed words (so quantisation is the same on both sides).
struct DecodedMaterial {
    bool opaque = true;
    vec3 albedo{0.0f};    // linear
    vec3 emission{0.0f};  // linear, x strength
    float transparency = 0.0f;
    float extinction = 0.0f;   // nepers per world unit
};
std::vector<DecodedMaterial> g_decoded;

float srgbToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

DecodedMaterial decode(const projv::Material& m) {
    DecodedMaterial d;
    auto unpack = [](uint32_t w) {
        return vec3(srgbToLinear(float((w >> 20) & 0x3FFu) / 1023.0f), srgbToLinear(float((w >> 10) & 0x3FFu) / 1023.0f),
                    srgbToLinear(float(w & 0x3FFu) / 1023.0f));
    };
    d.albedo = unpack(m.packedColor);
    const uint32_t strengthRaw = (m.packedExtra >> 24) & 0xFFu;
    const float strength = strengthRaw == 0u ? 0.0f : std::exp2(float(strengthRaw) / 16.0f - 8.0f);
    d.emission = (m.packedEmission == 0u ? d.albedo : unpack(m.packedEmission)) * strength;
    d.transparency = float((m.packedSurface >> 8) & 0xFFu) / 255.0f;
    const float transmission = float((m.packedExtra >> 16) & 0xFFu) / 255.0f;
    d.extinction = transmission <= 0.0f ? 0.0f : std::exp2(transmission * 255.0f / 16.0f - 8.0f);
    d.opaque = d.transparency <= 0.0f;
    return d;
}

// ---------------------------------------------------------------------------------------------------------
// Maps: a map is a list of parts, each a chunk component (a window of a voxel grid, placed and turned)
// ---------------------------------------------------------------------------------------------------------

struct Grid {
    ivec3 dims{0};
    std::vector<uint8_t> v;   // global material index, 0 air
    Grid() = default;
    explicit Grid(ivec3 d) : dims(d), v(size_t(d.x) * d.y * d.z, 0) {}
    bool inside(int x, int y, int z) const { return x >= 0 && y >= 0 && z >= 0 && x < dims.x && y < dims.y && z < dims.z; }
    uint8_t& at(int x, int y, int z) { return v[(size_t(z) * dims.y + y) * dims.x + x]; }
    uint8_t get(int x, int y, int z) const { return inside(x, y, z) ? v[(size_t(z) * dims.y + y) * dims.x + x] : uint8_t(0); }
    void set(int x, int y, int z, int m) { if (inside(x, y, z)) at(x, y, z) = uint8_t(m); }
    void box(int x0, int y0, int z0, int x1, int y1, int z1, int m) {   // [x0, x1)
        for (int z = std::max(z0, 0); z < std::min(z1, dims.z); ++z)
            for (int y = std::max(y0, 0); y < std::min(y1, dims.y); ++y)
                for (int x = std::max(x0, 0); x < std::min(x1, dims.x); ++x) at(x, y, z) = uint8_t(m);
    }
    void sphere(float cx, float cy, float cz, float r, int m) {
        for (int z = int(cz - r) - 1; z <= int(cz + r) + 1; ++z)
            for (int y = int(cy - r) - 1; y <= int(cy + r) + 1; ++y)
                for (int x = int(cx - r) - 1; x <= int(cx + r) + 1; ++x) {
                    const float dx = x + 0.5f - cx, dy = y + 0.5f - cy, dz = z + 0.5f - cz;
                    if (dx * dx + dy * dy + dz * dz <= r * r) set(x, y, z, m);
                }
    }
};

struct Part {
    std::string name;
    std::shared_ptr<const Grid> grid;
    ivec3 offset{0};          // the part's voxel (0,0,0) in its grid
    ivec3 size{0};            // voxels of the grid it covers, from offset
    int resolution = 256;     // the chunk's (a power of four, >= every size)
    vec3 position{0.0f};      // world, the chunk's corner
    quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    int gridCell = 0;         // > 0: one GRID component of gridCell^3 chunks (one volume, any size), not a chunk
    uint8_t voxel(int x, int y, int z) const {
        if (x < 0 || y < 0 || z < 0 || x >= size.x || y >= size.y || z >= size.z) return 0;
        return grid->get(offset.x + x, offset.y + y, offset.z + z);
    }
};

struct View {
    const char* name;
    vec3 position, target;   // world
};

struct LabMap {
    std::vector<Part> parts;
    vec3 orthoCentre{0.0f};
    float orthoHeight = 1.0f;
    float orthoBack = 1.0f;
    std::vector<View> views;
};

void buildCommon(Grid& g) {
    for (int z = 0; z < N; z += 16)   // a 4-voxel checker floor
        for (int x = 0; x < N; x += 16) g.box(x, 0, z, x + 16, 4, z + 16, ((x + z) / 16) % 2 ? 2 : 1);
    for (int x = 0; x < N; x += 24) g.box(x, 4, 244, x + 24, 120, 252, 3 + (x / 24) % 4);   // striped back wall
}

void buildOpaqueProps(Grid& g) {
    for (int i = 0; i < 6; ++i) g.box(12 + i * 40, 4, 200, 20 + i * 40, 90, 208, 7);
    g.box(10, 4, 100, 34, 28, 124, 6);
    g.box(220, 4, 100, 246, 50, 126, 7);
    g.sphere(60, 30, 220, 18, 8);
    for (int s = 0; s < 10; ++s) g.box(100 + s * 6, 4, 170, 106 + s * 6, 8 + s * 4, 190, 7);
}

void buildPanes(Grid& g) {
    const float alphas[6] = {0.95f, 0.8f, 0.6f, 0.4f, 0.2f, 0.05f};
    const projv::Color colours[5] = {{240, 240, 240}, {230, 60, 50}, {60, 200, 90}, {70, 110, 230}, {240, 170, 40}};
    const int base = int(g_materials.size());
    for (int row = 0; row < 5; ++row)
        for (int col = 0; col < 6; ++col) addMaterial("pane", colours[row], alphas[col]);
    for (int row = 0; row < 5; ++row)
        for (int col = 0; col < 6; ++col) {
            const int x = 22 + col * 36, y = 14 + row * 30;
            g.box(x, y, 120, x + 22, y + 22, 121, base + row * 6 + col);
        }
    const int stack = addMaterial("stack pane", {150, 200, 240}, 0.85f);
    const int counts[5] = {1, 2, 4, 8, 16};
    for (int s = 0; s < 5; ++s)
        for (int k = 0; k < counts[s]; ++k) g.box(30 + s * 40, 4, 30 + k * 3, 50 + s * 40, 24, 31 + k * 3, stack);
    g.box(30, 30, 90, 70, 60, 94, addMaterial("thick pane", {200, 230, 255}, 0.8f));
    g.box(90, 30, 90, 130, 60, 91, addMaterial("glow pane", {255, 140, 40}, 0.7f, 0.0f, 2.0f));
}

void buildVolumes(Grid& g) {
    g.box(21, 4, 37, 37, 20, 53, addMaterial("cube small", {140, 190, 255}, 0.9f));
    const int green = addMaterial("cube big", {90, 220, 120}, 0.85f);
    g.box(50, 4, 61, 114, 68, 125, green);
    g.sphere(82, 36, 93, 12, 3);
    const int water = addMaterial("water", {60, 160, 200}, 0.85f, 0.35f);
    g.box(132, 4, 22, 248, 44, 122, water);
    for (int i = 0; i < 4; ++i) g.box(150 + i * 26, 4, 60, 156 + i * 26, 60, 66, 7);
    g.box(21, 4, 150, 45, 28, 174, addMaterial("glass red", {240, 80, 70}, 0.8f));
    g.box(45, 4, 150, 69, 28, 174, addMaterial("glass blue", {80, 110, 240}, 0.8f));
    g.box(80, 4, 140, 120, 44, 180, addMaterial("glass clear", {235, 240, 245}, 0.9f));
    g.box(92, 16, 152, 108, 32, 168, addMaterial("glass amber", {250, 170, 40}, 0.8f));
    g.box(130, 50, 140, 160, 80, 170, addMaterial("smoke", {180, 180, 180}, 1.0f, 0.55f));
    g.box(180, 50, 140, 200, 70, 160, addMaterial("glow", {230, 60, 220}, 0.8f, 0.0f, 1.0f));
}

void classicFrame(LabMap& map) {
    map.orthoCentre = vec3(N * 0.5f, N * 0.25f, N * 0.5f) * VOX;
    map.orthoHeight = N * VOX * 0.8f;
    map.orthoBack = N * VOX;
    map.views = {{"front", vec3(128, 60, -70) * VOX, vec3(128, 50, 128) * VOX},
                 {"diagonal", vec3(-30, 130, -30) * VOX, vec3(128, 30, 128) * VOX},
                 {"low", vec3(140, 24, 12) * VOX, vec3(250, 20, 128) * VOX}};
}

LabMap buildClassic(const std::string& name) {
    LabMap map;
    auto main = std::make_shared<Grid>(ivec3(N));
    buildCommon(*main);
    if (name == "none") {
        buildOpaqueProps(*main);
    } else if (name == "panes") {
        buildPanes(*main);
    } else if (name == "volumes") {
        buildVolumes(*main);
    } else {   // mixed
        buildOpaqueProps(*main);
        buildVolumes(*main);
        const int stack = addMaterial("stack pane", {150, 200, 240}, 0.85f);
        for (int k = 0; k < 16; ++k) main->box(150, 4 + 50, 180 + k * 3, 190, 24 + 50, 181 + k * 3, stack);
        auto show = std::make_shared<Grid>(ivec3(SN));
        const int glass = addMaterial("show glass", {200, 240, 230}, 0.85f);
        show->box(4, 4, 4, 60, 6, 60, 7);
        show->box(4, 6, 4, 60, 50, 6, glass);
        show->box(4, 6, 58, 60, 50, 60, glass);
        show->box(4, 6, 6, 6, 50, 58, glass);
        show->box(58, 6, 6, 60, 50, 58, glass);
        show->box(4, 50, 4, 60, 52, 60, glass);
        show->sphere(32, 24, 32, 12, 8);
        main->box(SHOW_AT.x, SHOW_AT.y, SHOW_AT.z, SHOW_AT.x + SN, SHOW_AT.y + SN, SHOW_AT.z + SN, 0);
        map.parts.push_back({"lab-showcase", show, ivec3(0), ivec3(SN), SN, vec3(SHOW_AT) * VOX, quat(1, 0, 0, 0)});
    }
    map.parts.insert(map.parts.begin(), Part{"lab", main, ivec3(0), ivec3(N), N, vec3(0.0f), quat(1, 0, 0, 0)});
    classicFrame(map);
    return map;
}

// ---- The ocean ---------------------------------------------------------------------------------------------
//
// 1024 x 256 x 1024 voxels (128 x 32 x 128 world units), one component: a sea floor of sand and rock with a
// trench and a reef plateau, water to a wavy surface at y ~ 200, and in the water: kelp forests (stalks with
// blades), sea-grass meadows, a coral reef, boulders, translucent glowing jellyfish (another medium inside
// the water), bubble columns (air inside the water), and a glass habitat dome with air inside.

constexpr int OW = 1024, OH = 256, SEA = 200;

uint32_t hashInt(int x, int y, int z, int seed) {
    uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(z) * 2147483647u + uint32_t(seed) * 144665u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}
float hash01(int x, int y, int z, int seed) { return float(hashInt(x, y, z, seed) & 0xFFFFFFu) / float(0x1000000); }
float valueNoise2(float x, float z, int seed) {
    const int xi = int(std::floor(x)), zi = int(std::floor(z));
    float fx = x - xi, fz = z - zi;
    fx = fx * fx * (3 - 2 * fx);
    fz = fz * fz * (3 - 2 * fz);
    const float a = hash01(xi, 0, zi, seed), b = hash01(xi + 1, 0, zi, seed);
    const float c = hash01(xi, 0, zi + 1, seed), d = hash01(xi + 1, 0, zi + 1, seed);
    return (a + (b - a) * fx) + ((c + (d - c) * fx) - (a + (b - a) * fx)) * fz;
}
float fbm2(float x, float z, int seed, int octaves = 4) {
    float sum = 0, amp = 0.5f, norm = 0;
    for (int o = 0; o < octaves; ++o) {
        sum += amp * valueNoise2(x, z, seed + o * 31);
        norm += amp;
        x *= 2.03f; z *= 2.03f; amp *= 0.5f;
    }
    return sum / norm;
}
float smooth01(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

struct OceanMaterials {
    int water, sand, rock, stone, kelp, kelpBlade, kelpBulb, grass, jelly, jellyCore, glass, metal, lamp;
    std::vector<int> coral;
    int subHull, subTrim, fish, fishBelly, wood;
};

bool g_dry = false;
bool g_filmMode = false;   // --renderer film*: the water as film's water

// The ocean's moving surface (--still: none). Three travelling waves; each frame every column's height is worked
// out again, the voxels between its old and new height turned to water or air, and the 16^3 blocks that changed
// written back into their chunks' tile tables (editTileBlocks) and uploaded (flushSceneUpdates). Each wave is
// sin(phase - speed t) = sin(phase) cos(speed t) - cos(phase) sin(speed t), its sin and cos of phase kept a column,
// so a frame costs six multiply-adds a column. Only water and air change: kelp, coral and hulls stay.
constexpr int WAVES = 3;
constexpr float WAVE_AMP[WAVES] = {1.6f, 1.3f, 0.8f};
constexpr float WAVE_SPEED[WAVES] = {1.1f, 0.8f, 1.9f};
struct OceanWaves {
    std::shared_ptr<Grid> grid;   // null: still
    int water = 0;
    int lo = 0, hi = 0;           // the slab the surface moves in: [lo, hi)
    std::vector<int16_t> height;  // a column's surface now: water below it
    std::vector<float> sinPhase, cosPhase;   // WAVES a column
    std::vector<uint8_t> dirty;   // a 16^3 block of the grid: changed this frame
    std::vector<int> dirtyList;
    double seconds = 0.0;
    double editMs = 0.0, flushMs = 0.0;
    int frames = 0, blocks = 0;
};
OceanWaves g_waves;
bool g_still = false;
float wavePhase(int w, int x, int z) {
    switch (w) {
        case 0: return x * 0.045f + z * 0.013f;
        case 1: return z * 0.061f - x * 0.02f;
        default: return x * 0.11f + z * 0.087f;
    }
}
int waveHeight(int x, int z, float t) {
    float h = 0.0f;
    for (int w = 0; w < WAVES; ++w) h += WAVE_AMP[w] * std::sin(wavePhase(w, x, z) - WAVE_SPEED[w] * t);
    return int(std::lround(h));
}
LabMap buildOcean(int split, int gridCell, bool objects) {
    const bool dry = g_dry;
    OceanMaterials M{};
    // The water: nearly white, so the per-voxel tint does not take the red out within a few voxels, and an
    // extinction for the depth: 1/e in about 4.6 world units for red, 8 for green, 16 for blue.
    M.water = addMaterial("sea water", {250, 253, 255}, 0.9f, 0.25f, 0.0041f);
    // ...and the light it scatters toward the eye, as a glow per voxel of path: with nothing behind it, water
    // converges to glow / extinction per channel, so a deep view fades to blue-green instead of black. The
    // weakest strength the byte holds (raw 1), in a colour picked so that limit is about (0.015, 0.07, 0.13)
    // linear. Constant with depth (real in-scatter dims with the light that reaches it): a look, not physics.
    if (!dry) g_materials[size_t(M.water)].glow = {88, 142, 136};
    if (g_filmMode) {
        // Film's own water (docs/plans/film-water.md): water is a see-through material with glossiness 0.85 and up,
        // drawn in its albedo where it is deep, the bottom showing through within Settings::waterReach.
        g_materials[size_t(M.water)].colour = {38, 104, 128};
        g_materials[size_t(M.water)].glossiness = 0.9f;
        g_materials[size_t(M.water)].emission = 0.0f;   // film lights it; a glowing voxel is one of its lamps
        g_materials[size_t(M.water)].glow = {0, 0, 0};
    }
    M.sand = addMaterial("sand", {196, 180, 132}, 0);
    M.rock = addMaterial("rock", {104, 100, 96}, 0);
    M.stone = addMaterial("stone deep", {70, 66, 64}, 0);
    M.kelp = addMaterial("kelp stalk", {92, 84, 30}, 0);
    M.kelpBlade = addMaterial("kelp blade", {120, 130, 40}, 0);
    M.kelpBulb = addMaterial("kelp bulb", {150, 120, 40}, 0);
    M.grass = addMaterial("sea grass", {70, 140, 60}, 0);
    M.jelly = addMaterial("jelly", {255, 170, 230}, 0.55f, 0.0f, 0.6f);
    M.jellyCore = addMaterial("jelly core", {150, 200, 255}, 0.4f, 0.0f, 2.0f);
    M.glass = addMaterial("dome glass", {225, 245, 240}, 0.85f);
    M.metal = addMaterial("habitat metal", {150, 155, 165}, 0);
    M.lamp = addMaterial("habitat lamp", {255, 230, 170}, 0, 0.0f, 3.0f);
    const projv::Color corals[7] = {{240, 110, 150}, {250, 150, 60}, {160, 90, 200}, {240, 220, 80}, {220, 60, 60}, {60, 190, 180}, {250, 240, 230}};
    for (int i = 0; i < 7; ++i) M.coral.push_back(addMaterial("coral " + std::to_string(i), corals[i], 0));
    M.subHull = addMaterial("sub hull", {60, 64, 70}, 0);
    M.subTrim = addMaterial("sub trim", {230, 190, 40}, 0);
    M.fish = addMaterial("fish", {250, 130, 30}, 0);
    M.fishBelly = addMaterial("fish belly", {240, 240, 235}, 0);
    M.wood = addMaterial("wreck wood", {110, 80, 50}, 0);

    auto g = std::make_shared<Grid>(ivec3(OW, OH, OW));
    std::vector<int> floorH(size_t(OW) * OW), surfH(size_t(OW) * OW);
    auto F = [&](int x, int z) -> int& { return floorH[size_t(z) * OW + x]; };
    auto S = [&](int x, int z) -> int& { return surfH[size_t(z) * OW + x]; };
    const vec3 reefCentre(720, 0, 640);
    const vec3 domeCentre(300, 0, 770);
    const float reefR = 170.0f;

    // Terrain and water.
    for (int z = 0; z < OW; ++z)
        for (int x = 0; x < OW; ++x) {
            float h = 34 + 34 * fbm2(x / 190.0f, z / 190.0f, 1) + 10 * fbm2(x / 45.0f, z / 45.0f, 2) - 8;
            const float trench = std::fabs(z - (470 + 90 * std::sin(x / 160.0f)));
            if (trench < 46) h -= (46 - trench) * 0.55f;
            const float rr = std::hypot(x - reefCentre.x, z - reefCentre.z);
            h += 34 * smooth01(reefR, reefR - 70, rr);
            const float dd = std::hypot(x - domeCentre.x, z - domeCentre.z);
            if (dd < 48) h = h + (40 - h) * smooth01(48, 36, dd);   // the habitat's flat pad
            const int hi = std::clamp(int(h), 4, SEA - 30);
            F(x, z) = hi;
            S(x, z) = SEA + waveHeight(x, z, 0.0f);
            const bool rocky = fbm2(x / 38.0f, z / 38.0f, 3) > 0.6f;
            for (int y = 0; y < hi; ++y) g->at(x, y, z) = uint8_t(y < hi - 5 ? M.stone : (rocky ? M.rock : M.sand));
            for (int y = hi; y < S(x, z); ++y) g->at(x, y, z) = uint8_t(M.water);
        }

    std::mt19937 rng(1234);
    auto uni = [&](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };
    auto inWater = [&](int x, int y, int z) { return g->inside(x, y, z) && g->at(x, y, z) == M.water; };
    auto put = [&](int x, int y, int z, int m) { if (inWater(x, y, z)) g->at(x, y, z) = uint8_t(m); };
    auto putSolid = [&](int x, int y, int z, int m) { if (g->inside(x, y, z) && y < S(std::clamp(x, 0, OW - 1), std::clamp(z, 0, OW - 1))) g->at(x, y, z) = uint8_t(m); };

    // Boulders and an arch.
    for (int i = 0; i < 90; ++i) {
        const float x = uni(20, OW - 20), z = uni(20, OW - 20), r = uni(5, 18);
        const int fy = F(int(x), int(z));
        for (int dz = -int(r) - 2; dz <= int(r) + 2; ++dz)
            for (int dy = -int(r) - 2; dy <= int(r) + 2; ++dy)
                for (int dx = -int(r) - 2; dx <= int(r) + 2; ++dx) {
                    const float n = 0.75f + 0.5f * hash01(int(x) + dx / 3, fy + dy / 3, int(z) + dz / 3, 77);
                    if (dx * dx + dy * dy * 1.6f + dz * dz <= r * r * n) putSolid(int(x) + dx, fy + dy - int(r * 0.3f), int(z) + dz, M.rock);
                }
    }
    for (int a = 0; a < 180; ++a) {   // an arch of rock over the trench
        const float ang = float(a) / 179.0f * 3.14159f;
        const float cx = 520 + 70 * std::cos(ang), cy = 40 + 60 * std::sin(ang), cz = 470 + 90 * std::sin(520 / 160.0f);
        g->sphere(cx, cy, cz, 9.0f - 3.0f * std::sin(ang), M.rock);
    }

    // Kelp forests.
    int kelpCount = 0;
    View kelpView{"kelp", vec3(0), vec3(0)};
    float bestKelp = -1;
    for (int gz = 0; gz < OW / 9; ++gz)
        for (int gx = 0; gx < OW / 9; ++gx) {
            const int bx = gx * 9 + int(hashInt(gx, 1, gz, 5) % 9), bz = gz * 9 + int(hashInt(gx, 2, gz, 5) % 9);
            if (bx < 4 || bz < 4 || bx >= OW - 4 || bz >= OW - 4) continue;
            const float mask = fbm2(bx / 150.0f, bz / 150.0f, 7);
            if (mask < 0.56f || std::hypot(bx - reefCentre.x, bz - reefCentre.z) < reefR || std::hypot(bx - domeCentre.x, bz - domeCentre.z) < 60) continue;
            if (mask > bestKelp) { bestKelp = mask; kelpView.target = vec3(bx, 0, bz); }
            const int fy = F(bx, bz);
            const int top = std::min(SEA - 6, fy + 50 + int(hash01(bx, 3, bz, 5) * 120));
            const float phase = hash01(bx, 4, bz, 5) * 6.28f;
            for (int y = fy; y < top; ++y) {
                const int x = bx + int(std::lround(2.2f * std::sin(y * 0.06f + phase)));
                const int z = bz + int(std::lround(2.2f * std::cos(y * 0.045f + phase)));
                put(x, y, z, M.kelp);
                put(x + 1, y, z, M.kelp);
                if ((y - fy) % 5 == 2) {   // a blade, drooping
                    const float a = hash01(bx, y, bz, 6) * 6.28f, len = 4 + hash01(bx, y, bz, 8) * 5;
                    for (int i = 1; i <= int(len); ++i) {
                        const int px = x + int(std::lround(std::cos(a) * i)), pz = z + int(std::lround(std::sin(a) * i));
                        put(px, y - i / 3, pz, M.kelpBlade);
                        put(px, y - i / 3 + 1, pz, M.kelpBlade);
                    }
                }
            }
            g->sphere(float(bx) + 1, float(top), float(bz), 1.8f, M.kelpBulb);
            kelpCount++;
        }

    // Sea-grass meadows.
    for (int z = 0; z < OW; ++z)
        for (int x = 0; x < OW; ++x) {
            if (fbm2(x / 70.0f, z / 70.0f, 9) < 0.6f || hash01(x, 0, z, 10) > 0.3f) continue;
            const int fy = F(x, z), h = 2 + int(hash01(x, 1, z, 10) * 7);
            for (int y = fy; y < fy + h; ++y) put(x + (y - fy > 4 ? int(hashInt(x, y, z, 11) % 2) : 0), y, z, M.grass);
        }

    // The reef: brain coral, branching coral, fans, tube sponges.
    for (int i = 0; i < 700; ++i) {
        const float ang = uni(0, 6.2832f), rad = reefR * 0.85f * std::sqrt(uni(0, 1));
        const int x = int(reefCentre.x + std::cos(ang) * rad), z = int(reefCentre.z + std::sin(ang) * rad);
        const int fy = F(x, z);
        const int colour = M.coral[size_t(hashInt(x, 0, z, 12) % M.coral.size())];
        const int kind = int(hashInt(x, 1, z, 12) % 4);
        if (kind == 0) {
            const float r = uni(3, 8);
            for (int dz = -int(r); dz <= int(r); ++dz)
                for (int dy = 0; dy <= int(r); ++dy)
                    for (int dx = -int(r); dx <= int(r); ++dx)
                        if (dx * dx + dy * dy + dz * dz <= r * r) put(x + dx, fy + dy, z + dz, colour);
        } else if (kind == 1) {
            for (int b = 0; b < 5; ++b) {
                float px = float(x), py = float(fy), pz = float(z);
                const float a = uni(0, 6.28f), lean = uni(0.1f, 0.6f);
                for (int s = 0; s < 22; ++s) {
                    put(int(px), int(py), int(pz), colour);
                    py += 1; px += std::cos(a) * lean; pz += std::sin(a) * lean;
                }
            }
        } else if (kind == 2) {
            const float a = uni(0, 3.14f), w = uni(6, 12), h = uni(8, 16);
            for (float u = -w; u <= w; u += 0.5f)
                for (int y = 0; y < int(h); ++y)
                    if (u * u / (w * w) + float(y * y) / (h * h) <= 1.0f && hashInt(int(u * 2), y, x, 13) % 5)
                        put(x + int(std::cos(a) * u), fy + y, z + int(std::sin(a) * u), colour);
        } else {
            const int h = 6 + int(hashInt(x, 2, z, 12) % 14);
            for (int y = 0; y < h; ++y)
                for (int dz = -2; dz <= 2; ++dz)
                    for (int dx = -2; dx <= 2; ++dx) {
                        const int d2 = dx * dx + dz * dz;
                        if (d2 >= 2 && d2 <= 5) put(x + dx, fy + y, z + dz, colour);
                    }
        }
    }

    // Jellyfish: a bell of one translucent glowing medium with a brighter core, tentacles below.
    vec3 aJelly(0.0f), aBubble(0.0f);   // one of each, for film's views
    for (int i = 0; i < 60; ++i) {
        const float x = uni(560, 900), z = uni(480, 820);
        const float y = uni(float(F(int(x), int(z)) + 30), float(SEA - 20)), r = uni(4, 8);
        if (i == 0) aJelly = vec3(x, y, z);
        for (int dz = -int(r); dz <= int(r); ++dz)
            for (int dy = 0; dy <= int(r); ++dy)
                for (int dx = -int(r); dx <= int(r); ++dx) {
                    const float d2 = float(dx * dx + dy * dy + dz * dz);
                    if (d2 <= r * r) put(int(x) + dx, int(y) + dy, int(z) + dz, d2 <= r * r * 0.25f ? M.jellyCore : M.jelly);
                }
        for (int t = 0; t < 6; ++t) {
            const float a = t * 1.047f;
            const int tx = int(x + std::cos(a) * r * 0.6f), tz = int(z + std::sin(a) * r * 0.6f);
            for (int dy = 1; dy < int(10 + r * 2); ++dy) put(tx + int(std::lround(std::sin(dy * 0.3f + t))), int(y) - dy, tz, M.jelly);
        }
    }

    // Bubble columns: air inside the water.
    for (int c = 0; c < 10; ++c) {
        const float x = uni(100, 900), z = uni(100, 900);
        if (c == 0) aBubble = vec3(x, float(F(int(x), int(z)) + 40), z);
        for (int y = F(int(x), int(z)) + 4; y < SEA - 4; y += 7) {
            const float r = 1.0f + 2.0f * hash01(int(x), y, int(z), 14);
            for (int dz = -3; dz <= 3; ++dz)
                for (int dy = -3; dy <= 3; ++dy)
                    for (int dx = -3; dx <= 3; ++dx)
                        if (float(dx * dx + dy * dy + dz * dz) <= r * r && inWater(int(x) + dx, y + dy, int(z) + dz))
                            g->at(int(x) + dx, y + dy, int(z) + dz) = 0;
        }
    }

    // The habitat: a metal pad, a glass dome with air inside, lamps and crates inside.
    {
        const int cx = int(domeCentre.x), cz = int(domeCentre.z), base = 40;
        g->box(cx - 34, base - 2, cz - 34, cx + 34, base + 2, cz + 34, M.metal);
        for (int dz = -30; dz <= 30; ++dz)
            for (int dy = 0; dy <= 30; ++dy)
                for (int dx = -30; dx <= 30; ++dx) {
                    const float d = std::sqrt(float(dx * dx + dy * dy + dz * dz));
                    if (d < 26.0f) g->set(cx + dx, base + 2 + dy, cz + dz, 0);
                    else if (d < 28.5f) g->set(cx + dx, base + 2 + dy, cz + dz, M.glass);
                }
        g->box(cx - 12, base + 2, cz - 6, cx - 4, base + 10, cz + 2, M.metal);
        g->box(cx + 6, base + 2, cz + 4, cx + 14, base + 6, cz + 12, M.wood);
        g->sphere(float(cx), float(base + 22), float(cz), 2.5f, M.lamp);
    }

    if (dry) {   // --dry: the same ocean with the water taken out -- what tracing its geometry costs by itself
        for (uint8_t& v : g->v)
            if (v == M.water) v = 0;
    }

    if (!g_still && !dry) {
        g_waves.grid = g;
        g_waves.water = M.water;
        g_waves.lo = SEA - 4;
        g_waves.hi = SEA + 5;
        g_waves.height.assign(size_t(OW) * OW, 0);
        g_waves.sinPhase.resize(size_t(OW) * OW * WAVES);
        g_waves.cosPhase.resize(size_t(OW) * OW * WAVES);
        for (int z = 0; z < OW; ++z)
            for (int x = 0; x < OW; ++x) {
                const size_t c = size_t(z) * OW + x;
                g_waves.height[c] = int16_t(S(x, z));
                for (int w = 0; w < WAVES; ++w) {
                    g_waves.sinPhase[c * WAVES + w] = WAVE_AMP[w] * std::sin(wavePhase(w, x, z));
                    g_waves.cosPhase[c * WAVES + w] = WAVE_AMP[w] * std::cos(wavePhase(w, x, z));
                }
            }
        g_waves.dirty.assign(size_t(OW / 16) * (OH / 16) * (OW / 16), 0);
    }

    // Views (world). Found from what was built, so they keep looking at something.
    LabMap map;
    const float kx = kelpView.target.x, kz = kelpView.target.z;
    const float ky = float(F(int(kx), int(kz)) + 40);
    map.views = {
        {"surface", vec3(40, 232, 60) * VOX, vec3(330, 150, 420) * VOX},
        {"kelp", vec3(kx - 110, ky, kz - 70) * VOX, vec3(kx, ky - 8, kz) * VOX},
        {"reef", vec3(reefCentre.x - 120, 140, reefCentre.z - 120) * VOX, vec3(reefCentre.x, 70, reefCentre.z) * VOX},
    };
    if (g_filmMode) {   // film's own (the lab's benches keep their three): what lives in the water, close up
        map.views.push_back({"jelly", (aJelly + vec3(-30, 6, -30)) * VOX, aJelly * VOX});
        if (objects) map.views.push_back({"submarine", vec3(540, 160, 330) * VOX, vec3(592, 150, 412) * VOX});
        map.views.push_back({"bubbles", (aBubble + vec3(-40, 10, -40)) * VOX, (aBubble + vec3(0, 10, 0)) * VOX});
        map.views.push_back({"dome", (domeCentre + vec3(-70, 70, -70)) * VOX, (domeCentre + vec3(0, 50, 0)) * VOX});
    }
    projv::core::info("ocean: {} kelp stalks; kelp view at voxel ({:.0f}, {:.0f}, {:.0f})", kelpCount, kx, ky, kz);
    map.orthoCentre = vec3(OW * 0.5f, 100.0f, OW * 0.5f) * VOX;
    map.orthoHeight = 70.0f;
    map.orthoBack = OW * VOX;

    // The ocean as components: one 1024^3 chunk, or cut into split^3 chunks (empty ones not made).
    if (split <= 0) {
        // One volume: a grid component (a chunk is at most 256^3), cells of gridCell^3.
        Part ocean{"ocean", g, ivec3(0), ivec3(OW, OH, OW), 256, vec3(0.0f), quat(1, 0, 0, 0)};
        ocean.gridCell = gridCell;
        map.parts.push_back(ocean);
        projv::core::info("ocean: one grid component of {}^3 cells", gridCell);
    } else {
        for (int tz = 0; tz < OW; tz += split)
            for (int ty = 0; ty < OH; ty += split)
                for (int tx = 0; tx < OW; tx += split) {
                    bool any = false;
                    for (int z = tz; z < tz + split && !any; ++z)
                        for (int y = ty; y < std::min(ty + split, OH) && !any; ++y)
                            for (int x = tx; x < tx + split; ++x)
                                if (g->at(x, y, z)) { any = true; break; }
                    if (!any) continue;
                    map.parts.push_back({"ocean " + std::to_string(tx / split) + "," + std::to_string(ty / split) + "," + std::to_string(tz / split), g,
                                         ivec3(tx, ty, tz), ivec3(split, std::min(split, OH - ty), split), split, vec3(tx, ty, tz) * VOX, quat(1, 0, 0, 0)});
                }
        projv::core::info("ocean: {} components of {}^3", map.parts.size(), split);
    }

    if (objects) {
        // A submarine on the ocean's own voxel lattice (its voxels coincide with water voxels).
        auto sub = std::make_shared<Grid>(ivec3(64));
        for (int x = 4; x < 60; ++x)
            for (int y = 20; y < 44; ++y)
                for (int z = 20; z < 44; ++z) {
                    const float t = (x - 4) / 56.0f;
                    const float r = 11.0f * std::sqrt(std::max(0.0f, 1.0f - std::pow(2 * t - 1, 4.0f)));
                    const float dy = y + 0.5f - 32, dz = z + 0.5f - 32;
                    if (dy * dy + dz * dz <= r * r) sub->at(x, y, z) = uint8_t(x > 44 && x < 48 ? M.subTrim : M.subHull);
                }
        sub->box(24, 40, 29, 36, 52, 35, M.subHull);
        sub->box(24, 50, 29, 36, 52, 35, M.subTrim);
        map.parts.push_back({"submarine", sub, ivec3(0), ivec3(64), 64, vec3(560, 120, 380) * VOX, quat(1, 0, 0, 0)});
        // A school of fish, a fraction of a voxel off the lattice.
        auto fish = std::make_shared<Grid>(ivec3(64));
        std::mt19937 frng(99);
        for (int i = 0; i < 160; ++i) {
            const int x = 4 + int(frng() % 54), y = 4 + int(frng() % 54), z = 4 + int(frng() % 54);
            fish->box(x, y, z, x + 4, y + 2, z + 1, M.fish);
            fish->box(x + 1, y, z, x + 3, y + 1, z + 1, M.fishBelly);
            fish->set(x + 4, y + 2, z, M.fish);
            fish->set(x + 4, y - 1, z, M.fish);
        }
        map.parts.push_back({"fish", fish, ivec3(0), ivec3(64), 64, vec3(kx - 30.37f, ky - 20.61f, kz - 34.29f) * VOX, quat(1, 0, 0, 0)});
        // A wreck, tilted (a rotated component), half buried.
        auto wreck = std::make_shared<Grid>(ivec3(64));
        for (int x = 2; x < 62; ++x)
            for (int y = 8; y < 30; ++y)
                for (int z = 16; z < 48; ++z) {
                    const float half = 15.0f * std::sqrt(std::max(0.0f, 1.0f - std::pow((x - 32) / 30.0f, 2.0f))) * std::min(1.0f, (y - 6) / 10.0f);
                    const float dz = std::fabs(z + 0.5f - 32);
                    if (dz <= half && (dz > half - 2 || y < 10 || (x % 12 == 0))) wreck->at(x, y, z) = uint8_t(M.wood);
                }
        wreck->box(30, 28, 31, 33, 60, 34, M.wood);   // the mast
        const quat tilt = glm::angleAxis(0.35f, glm::normalize(vec3(0.3f, 0.2f, 1.0f))) * glm::angleAxis(0.6f, vec3(0, 1, 0));
        const float wx = 430, wz = 560;
        map.parts.push_back({"wreck", wreck, ivec3(0), ivec3(64), 64, vec3(wx, float(F(int(wx), int(wz)) - 6), wz) * VOX, tilt});
    }
    return map;
}

LabMap buildMap(const std::string& name, int split, int gridCell, bool objects) {
    if (name == "ocean") return buildOcean(split, gridCell, objects);
    return buildClassic(name);
}

// ---------------------------------------------------------------------------------------------------------
// Scene
// ---------------------------------------------------------------------------------------------------------

// LAB (PJV_PEEL_REGION_SKIP): a 64^3 region that is wholly one material says so in the block entries of its
// blocks. A block that is a full tile stores nothing at its entry (the region's full bit answers for it), and
// the march reads the entry anyway, every step -- so the mark costs the march no read. Written into words the
// format leaves unused (occupied 0, so tileTableWellFormed skips them); an edit or a rebuild drops it, which
// only turns the skip off. A framework version would have the builder write it.
constexpr uint32_t REGION_UNIFORM_MARK = 0x52474E31u;   // must match pjv_scene.sc
bool g_regionMarks = true;
uint32_t markUniformRegions(projv::utils::TileTable& t) {
    if (!g_regionMarks || t.texels.size() < 4) return 0;
    const projv::utils::TileLayout L = projv::utils::tileTableLayout(t);
    uint32_t marked = 0;
    for (size_t rl = 0; rl < L.regionCount; ++rl) {
        const uint32_t* region = &t.texels[(L.regionMasks + rl) * 4];
        if (region[2] != 0xFFFFFFFFu || region[3] != 0xFFFFFFFFu) continue;   // not every block a full tile
        const uint32_t start = t.texels[L.regionStarts * 4 + rl];
        if (size_t(start) + 64 > t.materials.size()) continue;
        bool same = true;
        for (uint32_t k = 1; k < 64 && same; ++k) same = t.materials[start + k] == t.materials[start];
        if (!same) continue;
        const ivec3 r = L.regionOrigin + ivec3(int(rl % size_t(L.regionDims.x)), int(rl / size_t(L.regionDims.x) % size_t(L.regionDims.y)),
                                               int(rl / (size_t(L.regionDims.x) * size_t(L.regionDims.y))));
        for (int lz = 0; lz < 4; ++lz)
            for (int ly = 0; ly < 4; ++ly)
                for (int lx = 0; lx < 4; ++lx) {
                    const int64_t bl = L.blockIndex(r * 4 + ivec3(lx, ly, lz));
                    if (bl < 0) continue;
                    uint32_t* block = &t.texels[(L.blockMasks + size_t(bl)) * 4];
                    if (block[0] | block[1] | block[2] | block[3]) { projv::core::warn("region mark: block entry in use"); continue; }
                    block[3] = REGION_UNIFORM_MARK;
                }
        ++marked;
    }
    return marked;
}
uint32_t g_regionsMarked = 0;

// Where each of the map's parts went in the last scene built: its grid (-1: a chunk component) and component.
// slotOf: the lab's material -> the component's palette slot (a grid component's numbering is not a chunk's).
struct PartInScene { int32_t grid = -1; projv::ComponentHandle component = projv::INVALID_COMPONENT_HANDLE; std::vector<uint8_t> slotOf; };
std::vector<PartInScene> g_partScene;

projv::Scene buildScene(const LabMap& map, bool opaque) {
    projv::Scene scene;
    g_partScene.assign(map.parts.size(), PartInScene{});
    std::vector<uint8_t> slotOf(g_materials.size(), 0);
    bool decoded = false;
    // A chunk's tile table from `res`^3 voxels of the part, from voxel `at`; empty when nothing is there.
    auto encode = [&](const Part& part, ivec3 at, int res, bool& any) {
        projv::utils::TileTableBuilder builder{uint32_t(res)};
        projv::utils::TileBlockCells cells;
        any = false;
        for (int bz = 0; bz < res / 16; ++bz)
            for (int by = 0; by < res / 16; ++by)
                for (int bx = 0; bx < res / 16; ++bx) {
                    bool blockAny = false, uniform = true;
                    uint16_t first = 0;
                    for (int z = 0; z < 16; ++z)
                        for (int y = 0; y < 16; ++y)
                            for (int x = 0; x < 16; ++x) {
                                const uint8_t m = part.voxel(at.x + bx * 16 + x, at.y + by * 16 + y, at.z + bz * 16 + z);
                                const uint16_t c = m ? uint16_t(slotOf[m] + 1) : uint16_t(0);
                                cells[size_t(x + 16 * (y + 16 * z))] = c;
                                if (x == 0 && y == 0 && z == 0) first = c;
                                blockAny = blockAny || c != 0;
                                uniform = uniform && c == first;
                            }
                    if (!blockAny) continue;
                    any = true;
                    if (uniform) builder.addSolid({bx, by, bz}, uint8_t(first - 1));
                    else builder.add({bx, by, bz}, cells);
                }
        projv::utils::TileTable table = builder.finish();
        g_regionsMarked += markUniformRegions(table);
        return table;
    };
    for (const Part& part : map.parts) {
        const size_t partIndex = size_t(&part - map.parts.data());
        projv::ComponentHandle h = projv::INVALID_COMPONENT_HANDLE;
        int32_t gi = -1;
        if (part.gridCell > 0) {
            projv::SceneGrid grid;
            grid.origin = part.position;
            grid.cellSize = float(part.gridCell) * VOX;
            grid.nativeCellSize = grid.cellSize;
            grid.dims = (part.size + ivec3(part.gridCell - 1)) / part.gridCell;
            grid.rotation = quat(1, 0, 0, 0);
            grid.cellToChunk.assign(size_t(grid.dims.x) * size_t(grid.dims.y) * size_t(grid.dims.z), -1);
            gi = int32_t(scene.grids.size());
            scene.grids.push_back(std::move(grid));
            projv::ComponentRecord rec;
            rec.kind = projv::ComponentKind::Grid;
            rec.gridIndex = gi;
            rec.name = part.name;
            rec.sourcePath = "internal/lab-" + part.name;
            h = projv::utils::reserveComponentSlot(scene);
            projv::utils::placeComponent(scene, h, std::move(rec));
            scene.grids[size_t(gi)].componentHandle = h;
        } else {
            h = projv::utils::addComponent(scene, projv::ComponentKind::Chunk, part.name, projv::INVALID_COMPONENT_HANDLE,
                                           uint32_t(part.resolution), VOX);
        }
        if (h == projv::INVALID_COMPONENT_HANDLE) { projv::core::error("lab: component {} not made", part.name); continue; }
        for (size_t i = 1; i < g_materials.size(); ++i) {
            const LabMaterial& m = g_materials[i];
            const uint8_t slot = projv::utils::addMaterial(scene, h, m.name, projv::packColor(m.colour));
            const bool glowColour = m.glow.r || m.glow.g || m.glow.b;
            projv::utils::setMaterialProperties(scene, h, slot, glowColour ? projv::packColor(m.glow) : 0u,
                                                projv::packSurfaceWord(m.glossiness, 0.0f, opaque ? 0.0f : m.transparency, 1.0f),
                                                projv::packExtraWord(m.emission, opaque ? 0.0f : m.transmission, 0u));
            slotOf[i] = slot;
        }
        g_partScene[partIndex] = {gi, h, slotOf};
        if (!decoded) {
            g_decoded.assign(g_materials.size(), DecodedMaterial{});
            for (size_t i = 1; i < g_materials.size(); ++i) g_decoded[i] = decode(scene.components[h].materialPalette[slotOf[i]]);
            decoded = true;
        }
        if (gi < 0) {
            projv::utils::setComponentTransform(scene, h, part.position, part.rotation, 1.0f);
            bool any = false;
            projv::utils::replaceChunkTiles(scene, scene.components[h].chunkHandle, encode(part, ivec3(0), part.resolution, any));
            continue;
        }
        const projv::SceneGrid& grid = scene.grids[size_t(gi)];
        const ivec3 dims = grid.dims;
        for (int cz = 0; cz < dims.z; ++cz)
            for (int cy = 0; cy < dims.y; ++cy)
                for (int cx = 0; cx < dims.x; ++cx) {
                    bool any = false;
                    projv::utils::TileTable tiles = encode(part, ivec3(cx, cy, cz) * part.gridCell, part.gridCell, any);
                    if (!any) continue;
                    projv::ChunkHeader hdr;
                    hdr.chunkID = 0;
                    hdr.position = part.position + vec3(float(cx), float(cy), float(cz)) * scene.grids[size_t(gi)].cellSize;
                    hdr.scale = scene.grids[size_t(gi)].cellSize;
                    hdr.voxelScale = VOX;
                    hdr.resolution = uint32_t(part.gridCell);
                    hdr.rotation = quat(1, 0, 0, 0);
                    projv::Chunk chunk = projv::utils::createChunk(hdr);
                    const size_t lin = size_t(cx) + size_t(dims.x) * (size_t(cy) + size_t(dims.y) * size_t(cz));
                    chunk.gridIndex = gi;
                    chunk.cellIndex = int32_t(lin);
                    chunk.componentHandle = h;
                    chunk.alive = true;
                    projv::internChunkGeometry(scene, chunk);
                    if (chunk.geometryPoolIndex >= 0) {
                        projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
                        projv::utils::setBlobTiles(blob, std::move(tiles));
                        blob.dirty = true;
                    }
                    const projv::ChunkHandle ch = projv::utils::allocateChunkSlot(scene, std::move(chunk));
                    scene.grids[size_t(gi)].cellToChunk[lin] = int32_t(ch);
                }
    }
    return scene;
}

float g_refCut = 0.002f;   // the primary rays' cut-off (--cutoff), which the reference stops at too

// ---------------------------------------------------------------------------------------------------------
// CPU reference: the intended model, across any number of components
// ---------------------------------------------------------------------------------------------------------
//
// Each component is walked in its own voxel frame (exact DDA), giving runs of one material along the ray.
// The runs are merged: where an opaque voxel of any component is, the ray stops (an opaque voxel beats a
// see-through one at the same place); elsewhere the medium is the see-through material of the LAST
// component listed there (an object's own material over the ocean's) and the component's air does not
// carve anything. Then, along the merged ray: a see-through stretch is an INTERFACE when it begins a body
// (after air, or a different material) and is charged the material's transparency there, and every stretch
// is absorbed (peak-normalised tint ^ voxels, exp(-extinction x world length)) and glows (emission
// integrated along it, attenuated exactly). No budgets: what the scene says, not what a budget allows.

struct RefResult {
    bool hit = false;
    float t = -1.0f;      // world
    vec3 transmittance{1.0f};
    vec3 emission{0.0f};
    int layers = 0;
    bool absorbed = false;
};

struct Run {
    float t0, t1;   // world
    uint8_t m;
};

void partRuns(const Part& p, vec3 originWorld, vec3 direction, std::vector<Run>& out) {
    out.clear();
    const glm::mat3 Rinv = glm::transpose(glm::mat3_cast(p.rotation));
    const vec3 o = Rinv * (originWorld - p.position) / VOX;
    vec3 d = Rinv * direction;
    for (int a = 0; a < 3; ++a)
        if (std::fabs(d[a]) < 1e-7f) d[a] = d[a] < 0.0f ? -1e-7f : 1e-7f;
    const vec3 inv = vec3(1.0f) / d;
    const vec3 t0 = (vec3(0.0f) - o) * inv, t1 = (vec3(p.size) - o) * inv;
    const vec3 tn = glm::min(t0, t1), tf = glm::max(t0, t1);
    float t = std::max(std::max(std::max(tn.x, tn.y), tn.z), 0.0f);
    const float tExit = std::min(std::min(tf.x, tf.y), tf.z);
    if (t >= tExit) return;
    const vec3 pos = o + d * (t + 1e-4f);
    ivec3 cell = glm::clamp(ivec3(glm::floor(pos)), ivec3(0), p.size - ivec3(1));
    ivec3 step;
    vec3 tMax, tDelta;
    for (int a = 0; a < 3; ++a) {
        step[a] = d[a] > 0.0f ? 1 : -1;
        tMax[a] = (float(cell[a] + (step[a] > 0 ? 1 : 0)) - o[a]) * inv[a];
        tDelta[a] = std::fabs(inv[a]);
    }
    for (int guard = 0; guard < 8192; ++guard) {
        if (cell.x < 0 || cell.y < 0 || cell.z < 0 || cell.x >= p.size.x || cell.y >= p.size.y || cell.z >= p.size.z) break;
        const float tNext = std::min(std::min(std::min(tMax.x, tMax.y), tMax.z), tExit);
        const uint8_t m = p.voxel(cell.x, cell.y, cell.z);
        if (m && tNext - t > 1e-6f) {
            const float w0 = t * VOX, w1 = tNext * VOX;
            if (!out.empty() && out.back().m == m && std::fabs(out.back().t1 - w0) <= 1e-5f * std::max(1.0f, w0)) out.back().t1 = w1;
            else out.push_back({w0, w1, m});
            if (g_decoded[m].opaque) return;   // nothing of this component past its first opaque voxel matters
        }
        if (tNext >= tExit) break;
        t = tNext;
        const int axis = (tMax.x <= tMax.y && tMax.x <= tMax.z) ? 0 : (tMax.y <= tMax.z ? 1 : 2);
        cell[axis] += step[axis];
        tMax[axis] += tDelta[axis];
    }
}

RefResult referenceTrace(const LabMap& map, vec3 originWorld, vec3 direction) {
    RefResult r;
    thread_local std::vector<std::vector<Run>> runs;
    thread_local std::vector<size_t> next;
    runs.resize(map.parts.size());
    next.assign(map.parts.size(), 0);
    for (size_t p = 0; p < map.parts.size(); ++p) partRuns(map.parts[p], originWorld, direction, runs[p]);
    bool inMedium = false;
    int previous = -1;
    vec3 T(1.0f), E(0.0f);
    float t = 0.0f;
    for (int guard = 0; guard < 1 << 20; ++guard) {
        float tNext = 1e30f;
        bool opaqueHere = false;
        int m = 0;
        for (size_t p = 0; p < runs.size(); ++p) {
            while (next[p] < runs[p].size() && runs[p][next[p]].t1 <= t) next[p]++;
            if (next[p] >= runs[p].size()) continue;
            const Run& run = runs[p][next[p]];
            if (run.t0 <= t) {   // live here
                tNext = std::min(tNext, run.t1);
                if (g_decoded[run.m].opaque) opaqueHere = true;
                else m = run.m;   // the last part listed wins
            } else {
                tNext = std::min(tNext, run.t0);
            }
        }
        if (opaqueHere) { r.hit = true; r.t = t; break; }
        if (tNext >= 1e29f) break;
        const float L = tNext - t;
        if (m == 0) {
            // Air ends a body -- but not a hair-thin gap where two components' runs meet (each walked in its
            // own frame, so a seam is a few ULPs wide): that is still one body, and the GPU treats it as one.
            // The GPU's rule is half a voxel along the ray (pjvPeelConsume: `rayT > previousExit + cellSize/2`),
            // which also swallows a ray clipping through the corner of an air voxel between two of the body's. The
            // reference uses the same rule, so the check measures the traversal, not that convention.
            if (L > 0.5f * VOX) inMedium = false;
        } else if (L > 0.0f) {
            const DecodedMaterial& dm = g_decoded[m];
            if (!inMedium || previous != m) {
                T *= dm.transparency;
                r.layers++;
            }
            const float peak = std::max(std::max(dm.albedo.x, std::max(dm.albedo.y, dm.albedo.z)), 1e-4f);
            const float voxels = L / VOX;
            vec3 absorb;
            for (int c = 0; c < 3; ++c) {
                const float tint = std::clamp(dm.albedo[c] / peak, 1e-6f, 1.0f);
                absorb[c] = std::pow(tint, voxels) * std::exp(-dm.extinction * L);
                const float k = -std::log(std::max(absorb[c], 1e-30f));
                const float glow = k > 1e-4f ? (1.0f - absorb[c]) / k * voxels : voxels;
                E[c] += T[c] * dm.emission[c] * glow;
            }
            T *= absorb;
            inMedium = true;
            previous = m;
            if (std::max(T.x, std::max(T.y, T.z)) < g_refCut) { r.absorbed = true; break; }
        }
        t = tNext;
    }
    r.transmittance = T;
    r.emission = E;
    return r;
}

// Runs fn(row) for rows [0, rows) on every core.
template <typename Fn>
void parallelRows(int rows, Fn&& fn) {
    const unsigned threads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    std::atomic<int> nextRow{0};
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < threads; ++i)
        pool.emplace_back([&]() {
            for (int row = nextRow++; row < rows; row = nextRow++) fn(row);
        });
    for (auto& th : pool) th.join();
}

// ---------------------------------------------------------------------------------------------------------
// Check rays
// ---------------------------------------------------------------------------------------------------------

struct CheckRays {
    const char* name;
    vec3 direction;
};
const CheckRays CHECKS[] = {
    {"axis", {0.0f, 0.0f, 1.0f}},           // straight down z: every face hit exactly on a plane
    {"tilt", {0.21f, -0.13f, 1.0f}},
    {"diagonal", {1.0f, -0.62f, 0.93f}},
    {"grazing", {1.0f, -0.06f, 0.11f}},
    {"down", {0.07f, -1.0f, 0.045f}},
};

struct OrthoGrid {
    vec3 centre, u, v, d;
};
OrthoGrid orthoFor(const LabMap& map, vec3 direction, float aspect) {
    OrthoGrid g;
    g.d = glm::normalize(direction);
    vec3 up = std::fabs(g.d.y) > 0.9f ? vec3(0.0f, 0.0f, 1.0f) : vec3(0.0f, 1.0f, 0.0f);
    const vec3 right = glm::normalize(glm::cross(up, g.d));
    up = glm::cross(g.d, right);
    g.u = right * map.orthoHeight * aspect;
    g.v = up * map.orthoHeight;
    g.centre = map.orthoCentre - g.d * map.orthoBack;
    return g;
}

// ---------------------------------------------------------------------------------------------------------
// TGA (bgfx's screenshots)
// ---------------------------------------------------------------------------------------------------------

struct Image {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;   // row 0 = top
};
bool readTga(const std::string& path, Image& img) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    uint8_t header[18];
    f.read(reinterpret_cast<char*>(header), 18);
    if (!f || header[2] != 2) return false;
    img.w = header[12] | (header[13] << 8);
    img.h = header[14] | (header[15] << 8);
    const int bpp = header[16] / 8;
    const bool topDown = (header[17] & 0x20) != 0;
    f.seekg(18 + header[0], std::ios::beg);
    std::vector<uint8_t> raw(size_t(img.w) * img.h * bpp);
    f.read(reinterpret_cast<char*>(raw.data()), std::streamsize(raw.size()));
    if (!f) return false;
    img.rgba.assign(size_t(img.w) * img.h * 4, 255);
    for (int y = 0; y < img.h; ++y)
        for (int x = 0; x < img.w; ++x) {
            const int sy = topDown ? y : img.h - 1 - y;
            const uint8_t* s = &raw[(size_t(sy) * img.w + x) * bpp];
            uint8_t* o = &img.rgba[(size_t(y) * img.w + x) * 4];
            o[0] = s[2]; o[1] = s[1]; o[2] = s[0];
        }
    return true;
}

// ---------------------------------------------------------------------------------------------------------
// The program
// ---------------------------------------------------------------------------------------------------------

struct Options {
    std::string map = "mixed";
    int split = 0;
    int cell = 256;
    bool objects = false;
    bool opaque = false;
    int variant = 1;
    bool check = false;
    bool bench = false;
    int width = 1600, height = 900;
    int budget = 16, shadowBudget = 4;
    bool stochastic = false;
    bool shadows = true;
    std::string out = "lab_out";
    std::string shot;            // --shot dir: capture the shaded views and quit
    std::vector<int> variants;   // --variants 1,4,9: the ones a bench runs (all when empty), 1-based as the keys
    float cutPrimary = 0.002f, cutShadow = 0.002f;   // --cutoff p,s: the transmittance a ray is taken as absorbed at
    bool opaqueShadows = false;   // --opaque-shadows: shadow rays do not ask for transparency (experiment)
    bool autoPick = false;        // --auto: a map with nothing see-through draws with the off shader
    std::string renderer;         // --renderer film | film-fast: draw with the gallery's film instead of the lab's pass
} g_options;

std::vector<int> benchVariants() {   // 0-based
    std::vector<int> v;
    for (int x : g_options.variants) if (x >= 1 && x <= VARIANTS) v.push_back(x - 1);
    if (v.empty()) for (int x = 0; x < VARIANTS; ++x) v.push_back(x);
    return v;
}

struct Camera {
    vec3 position{0.0f};
    float yaw = 1.5708f, pitch = -0.05f;
};

struct Lab {
    LabMap map;
    std::shared_ptr<projv::ConstructedRenderer> renderers[VARIANTS];
    int variant = 1;
    bool autoPick = false;      // --auto / O: a scene with nothing see-through draws with the off shader
    bool seeThrough = true;     // does any voxel of the map use a see-through material (and is it drawn so)
    int view = 0;
    int benchView = 0;
    bool shadows = true;
    bool stochastic = false;
    bool check = false;
    OrthoGrid ortho{};
    // --renderer film / film-fast
    std::shared_ptr<projv::ConstructedRenderer> film;
    film::Settings filmSettings;
    film::SceneScale filmScale;
    vec3 lastPosition{0.0f}, lastForward{0.0f};
    std::map<std::pair<int, int>, std::vector<double>> times;   // (variant, view) -> ms per frame
};

void lookAt(Camera& c, vec3 position, vec3 target) {
    c.position = position;
    const vec3 f = glm::normalize(target - position);
    c.yaw = std::atan2(f.z, f.x);
    c.pitch = std::asin(std::clamp(f.y, -1.0f, 1.0f));
}

// One frame of the ocean's waves (OceanWaves): the grid's columns moved to their new height, and the blocks that
// changed written into every part that covers them. True when anything changed (the GPU needs a flush).
bool stepWaves(projv::Scene& scene, const LabMap& map, double dt) {
    OceanWaves& W = g_waves;
    if (!W.grid) return false;
    const auto start = std::chrono::steady_clock::now();
    W.seconds += dt;
    const float t = float(W.seconds);
    float cw[WAVES], sw[WAVES];
    for (int w = 0; w < WAVES; ++w) { cw[w] = std::cos(WAVE_SPEED[w] * t); sw[w] = std::sin(WAVE_SPEED[w] * t); }
    Grid& g = *W.grid;
    const int bx = OW / 16, by = OH / 16;
    W.dirtyList.clear();
    const uint8_t water = uint8_t(W.water);
    // Rows of columns on the threads: each writes only its own columns, and dirty flags (set to 1, never read here).
    parallelRows(OW, [&](int z) {
        for (int x = 0; x < OW; ++x) {
            const size_t c = size_t(z) * OW + x;
            const float* sp = &W.sinPhase[c * WAVES];
            const float* cp = &W.cosPhase[c * WAVES];
            float h = 0.0f;
            for (int w = 0; w < WAVES; ++w) h += sp[w] * cw[w] - cp[w] * sw[w];
            const int now = std::clamp(SEA + int(std::lround(h)), W.lo, W.hi - 1);
            const int was = W.height[c];
            if (now == was) continue;
            W.height[c] = int16_t(now);
            bool changed = false;
            for (int y = std::min(now, was); y < std::max(now, was); ++y) {
                uint8_t& v = g.at(x, y, z);
                if (y < now && v == 0) { v = water; changed = true; }
                else if (y >= now && v == water) { v = 0; changed = true; }
            }
            if (!changed) continue;
            for (int y = std::min(now, was); y < std::max(now, was); y += 1) {
                const size_t b = size_t(x / 16) + size_t(bx) * (size_t(y / 16) + size_t(by) * size_t(z / 16));
                std::atomic_ref<uint8_t>(W.dirty[b]).store(1, std::memory_order_relaxed);
            }
        }
    });
    for (int bz = 0; bz < OW / 16; ++bz)   // the slab's blocks only
        for (int byy = W.lo / 16; byy <= (W.hi - 1) / 16; ++byy)
            for (int bxx = 0; bxx < bx; ++bxx) {
                const size_t b = size_t(bxx) + size_t(bx) * (size_t(byy) + size_t(by) * size_t(bz));
                if (W.dirty[b]) W.dirtyList.push_back(int(b));
            }
    if (W.dirtyList.empty()) return false;
    // By chunk: each part over this grid, its chunks' blocks.
    struct ChunkEdit { int part = 0; ivec3 base{0}; std::vector<ivec3> blocks; };   // base: the chunk's first voxel in the part
    std::map<projv::ChunkHandle, ChunkEdit> byChunk;
    for (size_t pi = 0; pi < map.parts.size(); ++pi) {
        const Part& part = map.parts[pi];
        if (part.grid.get() != W.grid.get() || pi >= g_partScene.size()) continue;
        const PartInScene& in = g_partScene[pi];
        if (in.component == projv::INVALID_COMPONENT_HANDLE) continue;
        for (int b : W.dirtyList) {
            const ivec3 block(b % bx, (b / bx) % by, b / (bx * by));
            const ivec3 v = block * 16 - part.offset;   // the block's first voxel in the part
            if (glm::any(glm::lessThan(v, ivec3(0))) || glm::any(glm::greaterThanEqual(v, part.size))) continue;
            projv::ChunkHandle ch;
            ivec3 local, base(0);
            if (in.grid >= 0) {
                const projv::SceneGrid& grid = scene.grids[size_t(in.grid)];
                const ivec3 cell = v / part.gridCell;
                const int32_t h = grid.cellToChunk[size_t(cell.x) + size_t(grid.dims.x) * (size_t(cell.y) + size_t(grid.dims.y) * size_t(cell.z))];
                if (h < 0) continue;   // never made: nothing was there (the slab is never all air, so not ours)
                ch = projv::ChunkHandle(h);
                local = (v - cell * part.gridCell) / 16;
                base = cell * part.gridCell;
            } else {
                ch = scene.components[in.component].chunkHandle;
                local = v / 16;
            }
            ChunkEdit& entry = byChunk[ch];
            entry.part = int(pi);
            entry.base = base;
            entry.blocks.push_back(local);
        }
    }
    // The tables taken for editing here (editBlobTiles stamps the blob), then rebuilt on the threads: one chunk each.
    struct Job { projv::utils::TileTable* table; const ChunkEdit* entry; };
    std::vector<Job> jobs;
    for (auto& [ch, entry] : byChunk) {
        projv::Chunk& chunk = scene.chunks[ch];
        if (chunk.geometryPoolIndex < 0) continue;
        const Part& part = map.parts[size_t(entry.part)];
        const int res = part.gridCell > 0 ? part.gridCell : part.resolution;
        projv::GeometryBlob& blob = scene.geometryPool[size_t(chunk.geometryPoolIndex)];
        jobs.push_back({&projv::utils::editBlobTiles(blob, uint32_t(res)), &entry});
        blob.dirty = true;
        chunk.headerDirty = true;
    }
    parallelRows(int(jobs.size()), [&](int j) {
        projv::utils::TileTable& table = *jobs[size_t(j)].table;
        const ChunkEdit& entry = *jobs[size_t(j)].entry;
        const Part& part = map.parts[size_t(entry.part)];
        const ivec3 base = entry.base;
        const std::vector<uint8_t>& slotOf = g_partScene[size_t(entry.part)].slotOf;
        projv::utils::editTileBlocks(table, entry.blocks, [&](ivec3 local, projv::utils::TileBlockCells& cells) {
            for (int z = 0; z < 16; ++z)
                for (int y = 0; y < 16; ++y)
                    for (int x = 0; x < 16; ++x) {
                        const ivec3 p = base + local * 16 + ivec3(x, y, z);
                        const uint8_t m = part.voxel(p.x, p.y, p.z);
                        cells[size_t(x + 16 * (y + 16 * z))] = m ? uint16_t(slotOf[m] + 1) : uint16_t(0);
                    }
        });
    });
    for (int b : W.dirtyList) W.dirty[size_t(b)] = 0;
    W.blocks += int(W.dirtyList.size());
    W.editMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return true;
}

void moveCamera(projv::Application& app) {
    if (g_options.check || g_options.bench || !g_options.shot.empty()) return;
    auto& ri = app.world.ctx().get<projv::graphics::RenderInstance>();
    const auto& input = app.world.ctx().get<projv::Input>();
    auto& camera = app.world.ctx().get<Camera>();
    auto& lab = app.world.ctx().get<Lab>();
    if (input.cursorCaptured && input.pressed(projv::Key::Escape)) projv::graphics::setCursorCaptured(app, ri, false);
    else if (!input.cursorCaptured && input.pressed(projv::MouseButton::Left)) projv::graphics::setCursorCaptured(app, ri, true);
    if (input.cursorCaptured) {
        camera.yaw += input.cursorDelta.x * 0.0025f;
        camera.pitch = std::clamp(camera.pitch - input.cursorDelta.y * 0.0025f, -1.55f, 1.55f);
    }
    const vec3 forward{std::cos(camera.yaw), 0.0f, std::sin(camera.yaw)};
    const vec3 right{-std::sin(camera.yaw), 0.0f, std::cos(camera.yaw)};
    const float speed = (input.down(projv::Key::LeftShift) ? 16.0f : 4.0f) * app.time().delta;
    if (input.down(projv::Key::W)) camera.position += forward * speed;
    if (input.down(projv::Key::S)) camera.position -= forward * speed;
    if (input.down(projv::Key::D)) camera.position += right * speed;
    if (input.down(projv::Key::A)) camera.position -= right * speed;
    if (input.down(projv::Key::R)) camera.position.y += speed;
    if (input.down(projv::Key::F)) camera.position.y -= speed;
    const projv::Key digits[VARIANTS] = {projv::Key::Num1, projv::Key::Num2, projv::Key::Num3, projv::Key::Num4, projv::Key::Num5,
                                         projv::Key::Num6, projv::Key::Num7, projv::Key::Num8, projv::Key::Num9, projv::Key::Num0};
    for (int i = 0; i < VARIANTS; ++i)
        if (input.pressed(digits[i])) { lab.variant = i; projv::core::info("variant {} ({})", i + 1, VARIANT_NAMES[i]); }
    if (input.pressed(projv::Key::V)) { lab.view = (lab.view + 1) % 5; projv::core::info("view {}", lab.view); }
    if (input.pressed(projv::Key::H)) lab.shadows = !lab.shadows;
    if (input.pressed(projv::Key::O)) { lab.autoPick = !lab.autoPick; projv::core::info("per-scene shader choice {}", lab.autoPick); }
    if (input.pressed(projv::Key::T)) { lab.stochastic = !lab.stochastic; projv::core::info("stochastic {}", lab.stochastic); }
    if (input.pressed(projv::Key::B) && !lab.map.views.empty()) {
        lab.benchView = (lab.benchView + 1) % int(lab.map.views.size());
        lookAt(camera, lab.map.views[size_t(lab.benchView)].position, lab.map.views[size_t(lab.benchView)].target);
        projv::core::info("view '{}'", lab.map.views[size_t(lab.benchView)].name);
    }
    if (input.pressed(projv::Key::C)) {
        const vec3 p = camera.position;
        const vec3 f{std::cos(camera.pitch) * std::cos(camera.yaw), std::sin(camera.pitch), std::cos(camera.pitch) * std::sin(camera.yaw)};
        projv::core::info("camera (world) {{{:.2f}, {:.2f}, {:.2f}}}, target {{{:.2f}, {:.2f}, {:.2f}}}", p.x, p.y, p.z,
                          p.x + f.x * 10, p.y + f.y * 10, p.z + f.z * 10);
    }
}

std::string mapLabel() {
    std::string s = g_options.map;
    if (g_options.split > 0) s += "-split" + std::to_string(g_options.split);
    else if (g_options.map == "ocean") s += "-grid" + std::to_string(g_options.cell);
    if (g_options.objects) s += "-objects";
    if (g_dry) s += "-dry";
    if (g_options.opaque) s += "-opaque";
    return s;
}

void startup(projv::Application& app) {
    auto& ri = app.world.ctx().emplace<projv::graphics::RenderInstance>();
    ri.initialize(g_options.width, g_options.height, "ProjectV Transparency Lab");
    projv::graphics::installPlatform(app, ri);
    if (!g_options.check && !g_options.bench && g_options.shot.empty()) {
        projv::ui::installUi(app, ri);
        projv::graphics::setCursorCaptured(app, ri, true);
    }
    auto& scene = app.world.ctx().emplace<projv::Scene>();
    auto& gpu = app.world.ctx().emplace<projv::GPUData>();
    auto& camera = app.world.ctx().emplace<Camera>();
    auto& lab = app.world.ctx().emplace<Lab>();
    lab.map = buildMap(g_options.map, g_options.split, g_options.cell, g_options.objects);
    scene = buildScene(lab.map, g_options.opaque);
    lab.variant = std::clamp(g_options.variant - 1, 0, VARIANTS - 1);
    lab.autoPick = g_options.autoPick;
    // The per-scene choice: one pass over the map's voxels for a material that is see-through. A renderer
    // would keep this per palette (a count of see-through slots in use) and switch binaries when it changes.
    {
        std::vector<bool> used(g_materials.size(), false);
        std::set<const Grid*> seen;
        for (const Part& part : lab.map.parts)
            if (seen.insert(part.grid.get()).second)
                for (uint8_t m : part.grid->v) used[m] = true;
        lab.seeThrough = false;
        for (size_t i = 1; i < g_materials.size(); ++i)
            if (used[i] && g_materials[i].transparency > 0.0f && !g_options.opaque) lab.seeThrough = true;
        projv::core::info("map is {}see-through", lab.seeThrough ? "" : "not ");
    }
    lab.stochastic = g_options.stochastic;
    lab.shadows = g_options.shadows;
    const size_t startView = g_options.map == "ocean" ? 1 : 0;
    lab.benchView = int(startView);
    lookAt(camera, lab.map.views[startView].position, lab.map.views[startView].target);
    projv::core::info("map {}: {} materials, {} components, {} uniform 64^3 regions marked", mapLabel(), g_materials.size() - 1,
                      lab.map.parts.size(), g_regionsMarked);

    const std::string dir = (projv::core::executableDirectory() / "renderer").string() + "/";
    projv::RendererSpecification spec = projv::graphics::loadRendererSpecification(dir);
    bgfx::ShaderHandle vs = projv::graphics::loadEngineShader("vs_quad");
    for (int v = 0; v < VARIANTS; ++v) {
        projv::RendererSpecification s = spec;
        s.dependencyGraph.renderPasses[0].shaderID = uint32_t(v + 1);
        ri.addRendererSpecification(uint32_t(v + 1), s);
        lab.renderers[v] = projv::graphics::constructRendererSpecification(ri.getRendererSpecification(uint32_t(v + 1)), vs);
    }
    ri.setActiveRenderer(lab.renderers[lab.variant]);
    gpu = projv::graphics::createTexturesForScene(scene);

    if (!g_options.renderer.empty()) {
        // The gallery's film, staged beside the binary (CMakeLists.txt); film-fast is its lean light (film::makeLean).
        const bool lean = g_options.renderer == "film-fast";
        if (!lean && g_options.renderer != "film") projv::core::error("--renderer takes film or film-fast");
        projv::RendererSpecification filmSpec = projv::graphics::loadRendererSpecification("./renderers/film/");
        if (lean && !film::makeLean(filmSpec)) projv::core::error("film: could not make it lean");
        ri.addRendererSpecification(uint32_t(VARIANTS + 1), filmSpec);
        lab.film = projv::graphics::constructRendererSpecification(ri.getRendererSpecification(uint32_t(VARIANTS + 1)), vs);
        if (lean) {
            film::leanSettings(lab.filmSettings);
            const film::FloodLight flood = film::buildFloodLight(scene);
            film::logFloodLight(flood);
            film::uploadFloodLight(lab.film, flood);
        }
        // The ocean's water through film's model: the bottom seen through up to 30 world units of it (film's 3 is for
        // ponds and streams), faded as the lab's water fades (film scales waterAbsorb by (0.3 / (t - 0.3))^2: 0.25
        // at the water's transparency 0.9).
        lab.filmSettings.waterReach = 30.0f;
        lab.filmSettings.waterWaves = false;   // the water's shape is its normal (filmWaterNormal); the waves move the voxels
        lab.filmSettings.waterAbsorb = vec3(0.88f, 0.5f, 0.25f);
        lab.filmScale.finest = VOX;
        lab.filmScale.radius = 0.5f * glm::length(lab.map.orthoCentre * 2.0f);
        lab.filmScale.ground = 0.0f;
        lab.filmScale.height = 2.0f * lab.map.orthoCentre.y;
        ri.setActiveRenderer(lab.film);
        if (g_options.map == "ocean") lookAt(camera, lab.map.views[0].position, lab.map.views[0].target);   // the surface
        projv::core::info("drawing with {}", g_options.renderer);
    }

    if (g_options.bench) {
        if (lab.autoPick) projv::core::info("BENCH --auto: the map is {}see-through", lab.seeThrough ? "" : "not ");
        for (int v = 0; v < VARIANTS; ++v) {
            const auto path = projv::core::executableDirectory() / "renderer" / "shaders" / ("lab_v" + std::to_string(v) + ".bin");
            std::error_code ec;
            projv::core::info("SHADER {} {} bytes", VARIANT_NAMES[v], std::filesystem::file_size(path, ec));
        }
    }
    if (g_options.check) std::filesystem::create_directories(g_options.out);
    if (!g_options.shot.empty()) std::filesystem::create_directories(g_options.shot);
}

void writePpm(const std::string& path, int W, int H, const std::vector<uint8_t>& img) {
    std::ofstream f(path, std::ios::binary);
    f << "P6\n" << W << " " << H << "\n255\n";
    f.write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
}

// --check: for each variant, each check direction: a transmittance capture and a hit/stop capture.
constexpr int CHECK_COUNT = int(sizeof(CHECKS) / sizeof(CHECKS[0]));
constexpr int CHECK_VARIANTS[] = {1, 5, 2, 3, 6, 7, 8, 9};   // base, budget, skip, lean, run, grant, notie, fast
std::vector<int> checkVariants() {   // 0-based: --variants if given, else CHECK_VARIANTS
    if (!g_options.variants.empty()) return benchVariants();
    return std::vector<int>(std::begin(CHECK_VARIANTS), std::end(CHECK_VARIANTS));
}

void compareChecks(Lab& lab) {
    Image probe;
    if (!readTga(g_options.out + "/" + VARIANT_NAMES[checkVariants().front()] + "-axis-T.tga", probe)) { projv::core::error("CHECK: no captures"); return; }
    const int W = probe.w, H = probe.h;
    const float aspect = float(W) / float(H);
    projv::core::info("CHECK map {} target {}x{} budget {} primary, {}", mapLabel(), W, H, g_options.budget, g_options.stochastic ? "stochastic" : "analytic");
    for (int c = 0; c < CHECK_COUNT; ++c) {
        const OrthoGrid g = orthoFor(lab.map, CHECKS[c].direction, aspect);
        std::vector<std::pair<int, int>> pix;
        for (int y = 3; y < H; y += 6)
            for (int x = 3; x < W; x += 6) pix.push_back({x, y});
        std::vector<RefResult> ref(pix.size());
        const int perRow = (W - 3 + 5) / 6;
        const int rows = int(pix.size() + perRow - 1) / perRow;
        parallelRows(rows, [&](int row) {
            for (int i = row * perRow; i < std::min(int(pix.size()), (row + 1) * perRow); ++i) {
                const float ux = (pix[size_t(i)].first + 0.5f) / W, uy = (pix[size_t(i)].second + 0.5f) / H;
                ref[size_t(i)] = referenceTrace(lab.map, g.centre + (ux - 0.5f) * g.u + (0.5f - uy) * g.v, g.d);
            }
        });
        for (int vi : checkVariants()) {
            Image imT, imH;
            const std::string base = g_options.out + "/" + VARIANT_NAMES[vi] + "-" + CHECKS[c].name;
            if (!readTga(base + "-T.tga", imT) || !readTga(base + "-H.tga", imH)) {
                projv::core::error("CHECK {} {}: capture missing ({}-T.tga)", VARIANT_NAMES[vi], CHECKS[c].name, base);
                continue;
            }
            int tFail = 0, hitMismatch = 0, through = 0;
            double tErr = 0.0;
            int stops[9] = {};
            // LAB_ERRMAP=dir: where they disagree, one pixel per sample -- red transmittance, yellow hit/miss,
            // grey agreeing see-through, dark the rest; and for failures, what the GPU and reference said.
            const char* errDir = std::getenv("LAB_ERRMAP");
            const int mapW = (W - 3 + 5) / 6;
            std::vector<uint8_t> errImg(errDir ? ref.size() * 3 : 0, 20);
            int logged = 0;
            for (size_t i = 0; i < ref.size(); ++i) {
                const auto [x, y] = pix[i];
                if (x >= imT.w || y >= imT.h) continue;
                const uint8_t* pt = &imT.rgba[(size_t(y) * imT.w + x) * 4];
                const uint8_t* ph = &imH.rgba[(size_t(y) * imH.w + x) * 4];
                const bool gpuHit = ph[0] > 0;
                const int stop = std::clamp(int(std::lround(ph[1] / 255.0 * 8.0)), 0, 8);
                stops[stop]++;
                const RefResult& r = ref[i];
                const bool hitWrong = gpuHit != r.hit && !r.absorbed;
                if (hitWrong) hitMismatch++;
                if (errDir && hitWrong) { errImg[i * 3] = 255; errImg[i * 3 + 1] = 220; errImg[i * 3 + 2] = 0; }
                if (r.layers == 0) continue;
                through++;
                double worst = 0.0;
                for (int ch = 0; ch < 3; ++ch) worst = std::max(worst, std::fabs(pt[ch] / 255.0 - std::clamp(double(r.transmittance[ch]), 0.0, 1.0)));
                tErr += worst;
                const double tolerance = 4.0 / 255.0 + 0.03 * std::max({r.transmittance.x, r.transmittance.y, r.transmittance.z});
                const bool tWrong = worst > tolerance && !r.absorbed;
                if (tWrong) tFail++;
                if (errDir && !hitWrong) {
                    const uint8_t c = tWrong ? 0 : 110;
                    errImg[i * 3] = tWrong ? 255 : c; errImg[i * 3 + 1] = c; errImg[i * 3 + 2] = c;
                }
                if (errDir && tWrong && logged < 6) {
                    logged++;
                    projv::core::info("  ERR {} {} px ({}, {}): gpu T ({}, {}, {}) stop {} layers {} | ref T ({:.3f}, {:.3f}, {:.3f}) layers {} hit {} t {:.2f}",
                                      VARIANT_NAMES[vi], CHECKS[c].name, x, y, pt[0], pt[1], pt[2], stop, int(std::lround(ph[2] / 255.0 * 64.0)),
                                      r.transmittance.x, r.transmittance.y, r.transmittance.z, r.layers, r.hit, r.t);
                }
            }
            if (errDir) writePpm(std::string(errDir) + "/err-" + VARIANT_NAMES[vi] + "-" + CHECKS[c].name + ".ppm", mapW, int(ref.size()) / mapW, errImg);
            projv::core::info("CHECK {:6} {:9}: through {:6} | transmittance wrong {:6.2f}% (mean err {:.4f}) | hit/miss wrong {:6.2f}% | "
                              "stops: opaque {} none {} budget {} iterations {} steps {} absorbed {} stall {}",
                              VARIANT_NAMES[vi], CHECKS[c].name, through, through ? 100.0 * tFail / through : 0.0,
                              through ? tErr / through : 0.0, ref.empty() ? 0.0 : 100.0 * hitMismatch / ref.size(), stops[0], stops[1],
                              stops[2], stops[5], stops[7], stops[4], stops[3]);
        }
    }
}

void render(projv::Application& app) {
    auto& ri = app.world.ctx().get<projv::graphics::RenderInstance>();
    auto& gpu = app.world.ctx().get<projv::GPUData>();
    auto& scene = app.world.ctx().get<projv::Scene>();
    auto& camera = app.world.ctx().get<Camera>();
    auto& lab = app.world.ctx().get<Lab>();
    const float aspect = 1.0f;   // the shader scales U by the real target's aspect

    if (g_options.check) {
        // Steps: (variant, check, view T|H) each held 6 frames, captured on its 4th.
        const int perStep = 6;
        const std::vector<int> checkList = checkVariants();
        const int steps = int(checkList.size()) * CHECK_COUNT * 2;
        const int step = (app.frameCount - 30) / perStep;
        if (app.frameCount >= 30 && step < steps) {
            const int vi = checkList[size_t(step / (CHECK_COUNT * 2))];
            const int c = (step / 2) % CHECK_COUNT;
            const bool hView = step % 2 == 1;
            lab.variant = vi;
            lab.view = hView ? 2 : 1;
            lab.check = true;
            lab.ortho = orthoFor(lab.map, CHECKS[c].direction, aspect);
            if ((app.frameCount - 30) % perStep == 3) {
                const std::string name = g_options.out + "/" + VARIANT_NAMES[vi] + "-" + CHECKS[c].name + (hView ? "-H" : "-T");
                bgfx::requestScreenShot(BGFX_INVALID_HANDLE, name.c_str());
            }
        } else if (app.frameCount >= 30 && step == steps + 2) {
            compareChecks(lab);
            app.closeRequested = true;
        }
    }
    const int viewCount = int(lab.map.views.size());
    if (!g_options.shot.empty()) {
        // --shot dir: each view, shaded, in the variant asked for (dir/<map>-<variant>-<view>.tga).
        const int perStep = 40;
        const int step = (app.frameCount - 30) / perStep;
        if (app.frameCount >= 30 && step < viewCount) {
            lookAt(camera, lab.map.views[size_t(step)].position, lab.map.views[size_t(step)].target);
            lab.view = 0;
            if ((app.frameCount - 30) % perStep == 30) {
                const std::string name = g_options.shot + "/" + mapLabel() + "-" + VARIANT_NAMES[lab.variant] + "-" + lab.map.views[size_t(step)].name;
                bgfx::requestScreenShot(BGFX_INVALID_HANDLE, name.c_str());
            }
        } else if (app.frameCount >= 30 && step == viewCount + 1) {
            app.closeRequested = true;
        }
    }
    if (g_options.bench) {
        // Per (variant, view): 40 frames to settle, 120 measured.
        const int warm = 40, measured = 120, perStep = warm + measured;
        if (app.frameCount == 1) bgfx::setDebug(BGFX_DEBUG_PROFILER);
        const int step = (app.frameCount - 20) / perStep;
        const std::vector<int> list = benchVariants();
        const int steps = int(list.size()) * viewCount;
        if (app.frameCount >= 20 && step < steps) {
            const int vi = list[size_t(step / viewCount)], view = step % viewCount;
            lab.variant = vi;
            lab.view = 0;
            lookAt(camera, lab.map.views[size_t(view)].position, lab.map.views[size_t(view)].target);
            const int inStep = (app.frameCount - 20) % perStep;
            const bgfx::Stats* stats = bgfx::getStats();
            if (inStep >= warm && stats && stats->gpuTimerFreq > 0) {
                double ms = 0.0;
                for (uint16_t v = 0; v < stats->numViews; v++)
                    ms += double(stats->viewStats[v].gpuTimeEnd - stats->viewStats[v].gpuTimeBegin) * 1000.0 / double(stats->gpuTimerFreq);
                lab.times[{vi, view}].push_back(ms);
            }
        } else if (app.frameCount >= 20 && step == steps) {
            projv::core::info("BENCH map {} budget {}/{}{} {} | ms (median)", mapLabel(), g_options.budget, g_options.shadowBudget,
                              g_options.shadows ? "" : " no-shadows", g_options.stochastic ? "stochastic" : "analytic");
            for (int vi : list) {
                std::string line = fmt::format("BENCH {:6}", VARIANT_NAMES[vi]);
                for (int view = 0; view < viewCount; ++view) {
                    std::vector<double> t = lab.times[{vi, view}];
                    std::sort(t.begin(), t.end());
                    line += fmt::format(" | {:8} {:6.2f}", lab.map.views[size_t(view)].name, t.empty() ? -1.0 : t[t.size() / 2]);
                }
                projv::core::info("{}", line);
            }
            app.closeRequested = true;
        }
    }

    if (g_waves.grid) {   // the ocean's waves: this frame's surface, edited in and uploaded
        static auto lastWave = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::min(std::chrono::duration<double>(now - lastWave).count(), 0.1);
        lastWave = now;
        if (stepWaves(scene, lab.map, dt)) {
            const auto flushStart = std::chrono::steady_clock::now();
            projv::graphics::flushSceneUpdates(scene, gpu);
            g_waves.flushMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - flushStart).count();
        }
        if (++g_waves.frames == 300) {
            projv::core::info("waves: {:.2f} ms editing, {:.2f} ms flushing, {:.0f} blocks a frame (300 frames)", g_waves.editMs / 300.0,
                              g_waves.flushMs / 300.0, g_waves.blocks / 300.0);
            g_waves.frames = 0;
            g_waves.blocks = 0;
            g_waves.editMs = g_waves.flushMs = 0.0;
        }
    }
    projv::CameraView view;
    view.position = camera.position;
    view.forward = {std::cos(camera.pitch) * std::cos(camera.yaw), std::sin(camera.pitch), std::cos(camera.pitch) * std::sin(camera.yaw)};
    if (lab.film) {
        static auto lastFrame = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        film::Frame frame;
        frame.position = view.position;
        frame.direction = view.forward;
        frame.sunDirection = glm::normalize(vec3(0.35f, 0.85f, 0.4f));   // the lab pass's sun
        frame.first = app.frameCount <= 1;
        frame.moved = glm::length(view.position - lab.lastPosition) > 1e-5f || glm::dot(view.forward, lab.lastForward) < 0.999999f;
        frame.count = int(app.frameCount);
        const projv::core::ivec2 window = ri.getWindowResolution();
        frame.window = projv::core::vec2(window);
        frame.seconds = std::chrono::duration<float>(now - lastFrame).count();
        lastFrame = now;
        lab.lastPosition = view.position;
        lab.lastForward = view.forward;
        ri.setActiveRenderer(lab.film);
        projv::graphics::setCamera(*lab.film, view);
        film::upload(lab.film, frame, lab.filmScale, lab.filmSettings, &app.world);
        projv::graphics::renderConstructedRenderer(ri, lab.film, &gpu);
        return;
    }
    const bool asks = lab.variant != 0 && lab.variant != 4;
    const int drawn = (lab.autoPick && !lab.seeThrough && asks) ? 0 : lab.variant;
    ri.setActiveRenderer(lab.renderers[drawn]);
    auto renderer = ri.getActiveRenderer();
    projv::graphics::setCamera(*renderer, view);
    projv::graphics::setUniformToValue(renderer, "labParams", vec4(float(lab.view), lab.check ? 1.0f : 0.0f, 300.0f, lab.shadows ? 1.0f : 0.0f));
    projv::graphics::setUniformToValue(renderer, "labParams2",
                                       vec4(lab.stochastic ? 1.0f : 0.0f, float(g_options.budget), float(g_options.shadowBudget), 100.0f));
    projv::graphics::setUniformToValue(renderer, "labParams3", vec4(g_options.cutPrimary, g_options.cutShadow, g_options.opaqueShadows ? 1.0f : 0.0f, 0.0f));
    projv::graphics::setUniformToValue(renderer, "labOrthoO", vec4(lab.ortho.centre, 0.0f));
    projv::graphics::setUniformToValue(renderer, "labOrthoU", vec4(lab.ortho.u, 0.0f));
    projv::graphics::setUniformToValue(renderer, "labOrthoV", vec4(lab.ortho.v, 0.0f));
    projv::graphics::setUniformToValue(renderer, "labOrthoD", vec4(lab.ortho.d, 0.0f));
    projv::graphics::renderConstructedRenderer(ri, renderer, &gpu);
}

void shutdown(projv::Application& app) {
    projv::graphics::destroyGPUData(app.world.ctx().get<projv::GPUData>());
}

bool parse(int argc, char** argv) {
    bool cellGiven = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--map") g_options.map = next();
        else if (a == "--split") g_options.split = std::atoi(next().c_str());
        else if (a == "--objects") g_options.objects = true;
        else if (a == "--dry") g_dry = true;
        else if (a == "--cell") { g_options.cell = std::atoi(next().c_str()); cellGiven = true; }
        else if (a == "--opaque") g_options.opaque = true;
        else if (a == "--variant") g_options.variant = std::atoi(next().c_str());
        else if (a == "--check") g_options.check = true;
        else if (a == "--bench") g_options.bench = true;
        else if (a == "--budget") g_options.budget = std::atoi(next().c_str());
        else if (a == "--shadow-budget") g_options.shadowBudget = std::atoi(next().c_str());
        else if (a == "--stochastic") g_options.stochastic = true;
        else if (a == "--no-shadows") g_options.shadows = false;
        else if (a == "--opaque-shadows") g_options.opaqueShadows = true;
        else if (a == "--no-region-marks") g_regionMarks = false;
        else if (a == "--shot") g_options.shot = next();
        else if (a == "--auto") g_options.autoPick = true;
        else if (a == "--renderer") { g_options.renderer = next(); g_filmMode = true; }
        else if (a == "--still") g_still = true;
        else if (a == "--out") g_options.out = next();
        else if (a == "--variants") {
            std::stringstream ss(next());
            for (std::string t; std::getline(ss, t, ',');) g_options.variants.push_back(std::atoi(t.c_str()));
        }
        else if (a == "--cutoff") {
            std::sscanf(next().c_str(), "%f,%f", &g_options.cutPrimary, &g_options.cutShadow);
            g_refCut = g_options.cutPrimary;
        }
        else if (a == "--size") std::sscanf(next().c_str(), "%dx%d", &g_options.width, &g_options.height);
        else { std::fprintf(stderr, "unknown argument %s\n", a.c_str()); return false; }
    }
    if (g_options.cell != 64 && g_options.cell != 256) {
        std::fprintf(stderr, "--cell takes 64 or 256\n");
        return false;
    }
    if (g_options.split != 0 && g_options.split != 64 && g_options.split != 256) {
        std::fprintf(stderr, "--split takes 64 or 256 (a chunk's resolution is a power of four)\n");
        return false;
    }
    // The waves move the ocean only when it is looked at: the checks, benches and shots measure it still.
    if (g_options.check || g_options.bench || (!g_options.shot.empty() && !g_filmMode) || std::getenv("LAB_REF_IMAGE") || std::getenv("LAB_COMPARE")) g_still = true;
    // Moving, in 64^3 cells: a frame re-uploads the cells the surface crosses, and a 256^3 one is the whole sea bed.
    if (!g_still && g_options.map == "ocean" && g_options.split <= 0 && !cellGiven) g_options.cell = 64;
    return true;
}

vec3 refColour(const RefResult& r, float shadeT) {
    const vec3 behind = r.hit ? vec3(0.30f + 0.45f * float(int(std::floor(shadeT)) % 2)) : vec3(0.9f);
    return glm::clamp(r.emission * 0.3f + r.transmittance * behind, vec3(0.0f), vec3(1.0f));
}

} // namespace

int main(int argc, char** argv) {
    projv::ui::setCommandLine(argc, argv);
    if (!parse(argc, argv)) return 2;
    // The CPU reference as pictures: every check direction (orthographic) and every view (perspective).
    // No window and no GPU: for looking at a map and the reference on their own.
    if (const char* refOut = std::getenv("LAB_REF_IMAGE")) {
        LabMap map = buildMap(g_options.map, g_options.split, g_options.cell, g_options.objects);
        projv::Scene scene = buildScene(map, g_options.opaque);
        const int W = g_options.width / 2, H = g_options.height / 2;
        std::vector<uint8_t> img(size_t(W) * H * 3);
        for (int c = 0; c < CHECK_COUNT; ++c) {
            const OrthoGrid g = orthoFor(map, CHECKS[c].direction, float(W) / float(H));
            parallelRows(H, [&](int y) {
                for (int x = 0; x < W; ++x) {
                    const vec3 o = g.centre + ((x + 0.5f) / W - 0.5f) * g.u + (0.5f - (y + 0.5f) / H) * g.v;
                    const RefResult r = referenceTrace(map, o, g.d);
                    const vec3 col = refColour(r, r.t);
                    for (int ch = 0; ch < 3; ++ch) img[(size_t(y) * W + x) * 3 + ch] = uint8_t(std::pow(col[ch], 1.0f / 2.2f) * 255.0f);
                }
            });
            writePpm(std::string(refOut) + "-" + CHECKS[c].name + ".ppm", W, H, img);
        }
        for (const View& view : map.views) {
            const vec3 f = glm::normalize(view.target - view.position);
            const vec3 right = glm::normalize(glm::cross(f, vec3(0, 1, 0))), up = glm::cross(right, f);
            const float tanHalf = std::tan(glm::radians(35.0f));
            parallelRows(H, [&](int y) {
                for (int x = 0; x < W; ++x) {
                    const float px = ((x + 0.5f) / W * 2 - 1) * tanHalf * float(W) / float(H), py = (1 - (y + 0.5f) / H * 2) * tanHalf;
                    const RefResult r = referenceTrace(map, view.position, glm::normalize(f + right * px + up * py));
                    const vec3 col = refColour(r, r.t * 0.5f);
                    for (int ch = 0; ch < 3; ++ch) img[(size_t(y) * W + x) * 3 + ch] = uint8_t(std::pow(col[ch], 1.0f / 2.2f) * 255.0f);
                }
            });
            writePpm(std::string(refOut) + "-view-" + view.name + ".ppm", W, H, img);
        }
        return 0;
    }
    // LAB_COMPARE=1 with --check's arguments: compare captures already in --out, no window.
    if (std::getenv("LAB_COMPARE")) {
        Lab lab;
        lab.map = buildMap(g_options.map, g_options.split, g_options.cell, g_options.objects);
        projv::Scene scene = buildScene(lab.map, g_options.opaque);
        compareChecks(lab);
        return 0;
    }
    projv::Application app;
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "move camera", moveCamera);
    app.addSystem(projv::Stage::Render, "render", render);
    app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
    app.run();
    return 0;
}
