// ProjectV Transparency Lab (temporary, branch lab/transparency)
//
// Exercises the shader library's transparency path (pjv_scene.sc: the peel) and compares ways of doing it.
// Scenes are built here, in code; the renderer is one pass compiled once per variant (renderer/shaders/lab.sc):
//
//   1 off   PJV_SCENE_TRANSPARENCY not compiled          the floor
//   2 base  the library as on main
//   3 skip  layers count surfaces; uniform tiles crossed in one step
//   4 lean  skip + solo interval from tMin + no decoded materials in the march state + 4 restarts
//   5 gate  compiled in, not asked for                   what the gate alone costs
//
//   ./transparency_lab [--map none|panes|volumes|mixed] [--opaque] [--variant 1..5]
//   --check     every variant against the CPU reference, on orthographic test rays, then exit
//   --bench     every variant's GPU ms on three fixed views, then exit (also prints shader sizes)
//   --size WxH  window size (default 1600x900)
//   --budget N  primary layer budget (default 16, as the advanced renderer); --shadow-budget N (default 4)
//   --stochastic  primary interfaces chosen at random per ray (as the renderers do), not by expectation
//   --out DIR   where --check writes its captures (default lab_out)
//
// Keys: 1-5 variant, V view (shaded, transmittance, hit/stop/layers, stop reason, steps), H shadows,
//       T stochastic/analytic, C print camera, WASD/RF move, mouse look, Shift fast.
//
// --opaque builds the same map with every material opaque: identical geometry, nothing to see through --
// the "with and without" comparison for a fixed cost.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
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
#include "utils/voxel_management.h"

namespace {

using projv::core::vec3;
using projv::core::vec4;

constexpr int   N = 256;           // the main chunk
constexpr int   SN = 64;           // the showcase chunk (mixed map): a second component, for the restart path
constexpr float VOX = 0.125f;      // world units per voxel
const projv::core::ivec3 SHOW_AT{96, 120, 96};   // the showcase's corner, in main voxels

constexpr int VARIANTS = 6;
const char* VARIANT_NAMES[VARIANTS] = {"off", "base", "skip", "lean", "gate", "budget"};

// ---------------------------------------------------------------------------------------------------------
// Materials
// ---------------------------------------------------------------------------------------------------------

struct LabMaterial {
    const char* name;
    projv::Color colour;
    float transparency;   // 0 opaque
    float transmission;   // extinction byte (see pjvMediumAbsorption)
    float emission;       // strength
    float glossiness;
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
int g_paneBase = 0;   // first of the pane grid's 6 x 5 materials

int addMaterial(const char* name, projv::Color c, float transparency, float transmission = 0.0f, float emission = 0.0f) {
    g_materials.push_back({name, c, transparency, transmission, emission, 0.0f});
    return int(g_materials.size()) - 1;
}

// What the GPU decodes, recomputed from the packed words (so quantisation is the same on both sides).
struct DecodedMaterial {
    bool opaque;
    vec3 albedo;          // linear
    vec3 emission;        // linear, x strength
    float transparency;
    float extinction;     // nepers per world unit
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
// Maps
// ---------------------------------------------------------------------------------------------------------

struct Grid {
    int n;
    std::vector<uint8_t> v;   // global material index, 0 air
    explicit Grid(int size) : n(size), v(size_t(size) * size * size, 0) {}
    uint8_t& at(int x, int y, int z) { return v[(size_t(z) * n + y) * n + x]; }
    uint8_t get(int x, int y, int z) const {
        if (x < 0 || y < 0 || z < 0 || x >= n || y >= n || z >= n) return 0;
        return v[(size_t(z) * n + y) * n + x];
    }
    void box(int x0, int y0, int z0, int x1, int y1, int z1, int m) {   // [x0, x1)
        for (int z = std::max(z0, 0); z < std::min(z1, n); ++z)
            for (int y = std::max(y0, 0); y < std::min(y1, n); ++y)
                for (int x = std::max(x0, 0); x < std::min(x1, n); ++x) at(x, y, z) = uint8_t(m);
    }
    void sphere(float cx, float cy, float cz, float r, int m) {
        for (int z = int(cz - r) - 1; z <= int(cz + r) + 1; ++z)
            for (int y = int(cy - r) - 1; y <= int(cy + r) + 1; ++y)
                for (int x = int(cx - r) - 1; x <= int(cx + r) + 1; ++x) {
                    const float dx = x + 0.5f - cx, dy = y + 0.5f - cy, dz = z + 0.5f - cz;
                    if (dx * dx + dy * dy + dz * dz <= r * r && x >= 0 && y >= 0 && z >= 0 && x < n && y < n && z < n)
                        at(x, y, z) = uint8_t(m);
                }
    }
};

struct LabMap {
    Grid main{N};
    Grid show{SN};
    bool hasShow = false;
};

void buildCommon(Grid& g) {
    for (int z = 0; z < N; z += 16)   // a 4-voxel checker floor
        for (int x = 0; x < N; x += 16) g.box(x, 0, z, x + 16, 4, z + 16, ((x + z) / 16) % 2 ? 2 : 1);
    // A back wall of coloured stripes, to read tints against.
    for (int x = 0; x < N; x += 24) g.box(x, 4, 244, x + 24, 120, 252, 3 + (x / 24) % 4);
}

void buildOpaqueProps(Grid& g) {
    for (int i = 0; i < 6; ++i) g.box(12 + i * 40, 4, 200, 20 + i * 40, 90, 208, 7);   // pillars
    g.box(10, 4, 100, 34, 28, 124, 6);                                                // blocks
    g.box(220, 4, 100, 246, 50, 126, 7);
    g.sphere(60, 30, 220, 18, 8);
    for (int s = 0; s < 10; ++s) g.box(100 + s * 6, 4, 170, 106 + s * 6, 8 + s * 4, 190, 7);   // stairs
}

void buildPanes(Grid& g) {
    // 6 transparencies x 5 colours, 20 x 20 x 1 panes standing in a plane, z = 120.
    const float alphas[6] = {0.95f, 0.8f, 0.6f, 0.4f, 0.2f, 0.05f};
    const projv::Color colours[5] = {{240, 240, 240}, {230, 60, 50}, {60, 200, 90}, {70, 110, 230}, {240, 170, 40}};
    g_paneBase = int(g_materials.size());
    for (int row = 0; row < 5; ++row)
        for (int col = 0; col < 6; ++col) addMaterial("pane", colours[row], alphas[col]);
    for (int row = 0; row < 5; ++row)
        for (int col = 0; col < 6; ++col) {
            const int x = 22 + col * 36, y = 14 + row * 30;
            g.box(x, y, 120, x + 22, y + 22, 121, g_paneBase + row * 6 + col);
        }
    // Stacks of 1, 2, 4, 8, 16 panes, 3 voxels apart: what a budget of layers means.
    const int stack = addMaterial("stack pane", {150, 200, 240}, 0.85f);
    const int counts[5] = {1, 2, 4, 8, 16};
    for (int s = 0; s < 5; ++s)
        for (int k = 0; k < counts[s]; ++k) g.box(30 + s * 40, 4, 30 + k * 3, 50 + s * 40, 24, 31 + k * 3, stack);
    // A 4-voxel-thick pane, and a glowing one.
    g.box(30, 30, 90, 70, 60, 94, addMaterial("thick pane", {200, 230, 255}, 0.8f));
    g.box(90, 30, 90, 130, 60, 91, addMaterial("glow pane", {255, 140, 40}, 0.7f, 0.0f, 2.0f));
}

void buildVolumes(Grid& g) {
    // Off the 16-voxel lattice on purpose, so tiles are cut by every face.
    g.box(21, 4, 37, 37, 20, 53, addMaterial("cube small", {140, 190, 255}, 0.9f));
    const int green = addMaterial("cube big", {90, 220, 120}, 0.85f);
    g.box(50, 4, 61, 114, 68, 125, green);
    g.sphere(82, 36, 93, 12, 3);   // opaque, inside the green
    // A pool of water: 116 x 40 x 100, with extinction, pillars standing in it.
    const int water = addMaterial("water", {60, 160, 200}, 0.85f, 0.35f);
    g.box(132, 4, 22, 248, 44, 122, water);
    for (int i = 0; i < 4; ++i) g.box(150 + i * 26, 4, 60, 156 + i * 26, 60, 66, 7);
    // Two different glasses touching.
    g.box(21, 4, 150, 45, 28, 174, addMaterial("glass red", {240, 80, 70}, 0.8f));
    g.box(45, 4, 150, 69, 28, 174, addMaterial("glass blue", {80, 110, 240}, 0.8f));
    // Nested: amber inside clear.
    g.box(80, 4, 140, 120, 44, 180, addMaterial("glass clear", {235, 240, 245}, 0.9f));
    g.box(92, 16, 152, 108, 32, 168, addMaterial("glass amber", {250, 170, 40}, 0.8f));
    // Smoke: no surface (transparency 1), strong extinction.
    g.box(130, 50, 140, 160, 80, 170, addMaterial("smoke", {180, 180, 180}, 1.0f, 0.55f));
    // A glowing volume.
    g.box(180, 50, 140, 200, 70, 160, addMaterial("glow", {230, 60, 220}, 0.8f, 0.0f, 1.0f));
}

void buildShowcase(LabMap& map) {
    // A glass box with a statue in it, in a component of its own floating over the scene.
    map.hasShow = true;
    const int glass = addMaterial("show glass", {200, 240, 230}, 0.85f);
    map.show.box(4, 4, 4, 60, 6, 60, 7);
    map.show.box(4, 6, 4, 60, 50, 6, glass);
    map.show.box(4, 6, 58, 60, 50, 60, glass);
    map.show.box(4, 6, 6, 6, 50, 58, glass);
    map.show.box(58, 6, 6, 60, 50, 58, glass);
    map.show.box(4, 50, 4, 60, 52, 60, glass);
    map.show.sphere(32, 24, 32, 12, 8);
}

LabMap buildMap(const std::string& name) {
    LabMap map;
    buildCommon(map.main);
    if (name == "none") {
        buildOpaqueProps(map.main);
    } else if (name == "panes") {
        buildPanes(map.main);
    } else if (name == "volumes") {
        buildVolumes(map.main);
    } else {   // mixed
        buildOpaqueProps(map.main);
        buildVolumes(map.main);
        // Stacks only, in front (the pane grid would block the volumes).
        const int stack = addMaterial("stack pane", {150, 200, 240}, 0.85f);
        for (int k = 0; k < 16; ++k) map.main.box(150, 4 + 50, 180 + k * 3, 190, 24 + 50, 181 + k * 3, stack);
        buildShowcase(map);
        map.main.box(SHOW_AT.x, SHOW_AT.y, SHOW_AT.z, SHOW_AT.x + SN, SHOW_AT.y + SN, SHOW_AT.z + SN, 0);
    }
    return map;
}

// ---------------------------------------------------------------------------------------------------------
// Scene
// ---------------------------------------------------------------------------------------------------------

void addChunk(projv::Scene& scene, const Grid& grid, int component, vec3 position, const std::vector<uint8_t>& slotOf) {
    projv::Chunk chunk;
    chunk.header.chunkID = uint32_t(component + 1);
    chunk.header.position = position;
    chunk.header.scale = grid.n * VOX;
    chunk.header.voxelScale = VOX;
    chunk.header.resolution = grid.n;
    chunk.header.rotation = projv::core::quat(1.0f, 0.0f, 0.0f, 0.0f);
    chunk.requestedLOD = 0;
    chunk.alive = true;
    chunk.componentHandle = projv::ComponentHandle(component);
    auto map = projv::utils::createVoxelBrickMap(projv::utils::computeBrickDims(grid.n));
    for (int z = 0; z < grid.n; ++z)
        for (int y = 0; y < grid.n; ++y)
            for (int x = 0; x < grid.n; ++x)
                if (uint8_t m = grid.get(x, y, z)) projv::utils::brickMapSetVoxel(*map, x, y, z, slotOf[m]);
    projv::utils::updateChunkFromBrickMap(chunk, *map);
    std::vector<uint8_t> materialIDs;
    projv::utils::bakeMaterialsFromBrickMap(chunk.geometryData, materialIDs, *map);
    const int32_t blob = projv::internChunkGeometry(scene, chunk, std::move(map));
    if (blob >= 0 && size_t(blob) < scene.geometryPool.size())
        projv::utils::setBlobTreeMaterials(scene.geometryPool[blob], std::move(materialIDs));
    scene.looseChunks.push_back(projv::ChunkHandle(scene.chunks.size()));
    scene.chunks.push_back(std::move(chunk));
    scene.looseChunkCount = uint32_t(scene.looseChunks.size());
}

projv::Scene buildScene(const LabMap& map, bool opaque) {
    projv::Scene scene;
    const int components = map.hasShow ? 2 : 1;
    std::vector<uint8_t> slotOf(g_materials.size(), 0);
    for (int c = 0; c < components; ++c) {
        scene.components.push_back(projv::ComponentRecord{projv::ComponentKind::Chunk, projv::ChunkHandle(c), -1,
                                                          c == 0 ? "internal/lab" : "internal/lab-showcase", false, {}, -1});
    }
    for (int c = 0; c < components; ++c) {
        for (size_t i = 1; i < g_materials.size(); ++i) {
            const LabMaterial& m = g_materials[i];
            const uint8_t slot = projv::utils::addMaterial(scene, projv::ComponentHandle(c), m.name, projv::packColor(m.colour));
            projv::utils::setMaterialProperties(scene, projv::ComponentHandle(c), slot, 0u,
                                                projv::packSurfaceWord(m.glossiness, 0.0f, opaque ? 0.0f : m.transparency, 1.0f),
                                                projv::packExtraWord(m.emission, opaque ? 0.0f : m.transmission, 0u));
            slotOf[i] = slot;
        }
    }
    g_decoded.assign(g_materials.size(), DecodedMaterial{});
    for (size_t i = 1; i < g_materials.size(); ++i) g_decoded[i] = decode(scene.components[0].materialPalette[slotOf[i]]);
    addChunk(scene, map.main, 0, vec3(0.0f), slotOf);
    if (map.hasShow) addChunk(scene, map.show, 1, vec3(SHOW_AT) * VOX, slotOf);
    return scene;
}

// ---------------------------------------------------------------------------------------------------------
// CPU reference: the intended model, voxel by voxel
// ---------------------------------------------------------------------------------------------------------
//
// One rule per voxel crossed, on the exact chord: air ends a body; an opaque voxel is the hit; a see-through
// voxel is an INTERFACE when it begins a body (from air, or a different material) and is charged the
// material's transparency there, and every voxel's chord is absorbed (peak-normalised tint ^ voxels,
// exp(-extinction x world length)) and glows (emission integrated along the chord, attenuated exactly).
// No budgets: what the scene says, not what a budget allows.

struct RefResult {
    bool hit = false;
    float t = -1.0f;      // world
    vec3 transmittance{1.0f};
    vec3 emission{0.0f};
    int layers = 0;
    bool absorbed = false;
};

uint8_t lookup(const LabMap& map, int x, int y, int z) {
    if (uint8_t m = map.main.get(x, y, z)) return m;
    if (map.hasShow) return map.show.get(x - SHOW_AT.x, y - SHOW_AT.y, z - SHOW_AT.z);
    return 0;
}

RefResult referenceTrace(const LabMap& map, vec3 originWorld, vec3 direction) {
    RefResult r;
    const vec3 o = originWorld / VOX;
    vec3 d = direction;
    for (int a = 0; a < 3; ++a)
        if (std::fabs(d[a]) < 1e-7f) d[a] = d[a] < 0.0f ? -1e-7f : 1e-7f;
    const vec3 inv = vec3(1.0f) / d;
    const vec3 t0 = (vec3(0.0f) - o) * inv, t1 = (vec3(float(N)) - o) * inv;
    const vec3 tn = glm::min(t0, t1), tf = glm::max(t0, t1);
    float t = std::max(std::max(std::max(tn.x, tn.y), tn.z), 0.0f);
    const float tExit = std::min(std::min(tf.x, tf.y), tf.z);
    if (t > tExit) return r;
    vec3 p = o + d * (t + 1e-4f);
    projv::core::ivec3 cell = glm::clamp(projv::core::ivec3(glm::floor(p)), projv::core::ivec3(0), projv::core::ivec3(N - 1));
    projv::core::ivec3 step;
    vec3 tMax, tDelta;
    for (int a = 0; a < 3; ++a) {
        step[a] = d[a] > 0.0f ? 1 : -1;
        const float boundary = float(cell[a] + (step[a] > 0 ? 1 : 0));
        tMax[a] = (boundary - o[a]) * inv[a];
        tDelta[a] = std::fabs(inv[a]);
    }
    bool inMedium = false;
    int previous = -1;
    vec3 T(1.0f), E(0.0f);
    for (int guard = 0; guard < 4 * N; ++guard) {
        if (cell.x < 0 || cell.y < 0 || cell.z < 0 || cell.x >= N || cell.y >= N || cell.z >= N) break;
        const float tNext = std::min(std::min(tMax.x, tMax.y), tMax.z);
        const float L = tNext - t;
        const uint8_t m = lookup(map, cell.x, cell.y, cell.z);
        if (L > 1e-6f) {
            if (m == 0) {
                inMedium = false;
            } else {
                const DecodedMaterial& dm = g_decoded[m];
                if (dm.opaque) {
                    r.hit = true;
                    r.t = t * VOX;
                    break;
                }
                if (!inMedium || previous != m) {
                    T *= dm.transparency;
                    r.layers++;
                }
                const float peak = std::max(std::max(dm.albedo.x, std::max(dm.albedo.y, dm.albedo.z)), 1e-4f);
                vec3 absorb;
                for (int c = 0; c < 3; ++c) {
                    const float tint = std::clamp(dm.albedo[c] / peak, 1e-6f, 1.0f);
                    absorb[c] = std::pow(tint, L) * std::exp(-dm.extinction * L * VOX);
                    const float k = -std::log(std::max(absorb[c], 1e-30f));
                    const float glow = k > 1e-4f ? (1.0f - absorb[c]) / k * L : L;
                    E[c] += T[c] * dm.emission[c] * glow;
                }
                T *= absorb;
                inMedium = true;
                previous = m;
                if (std::max(T.x, std::max(T.y, T.z)) < 0.002f) { r.absorbed = true; break; }
            }
        }
        t = tNext;
        const int axis = (tMax.x <= tMax.y && tMax.x <= tMax.z) ? 0 : (tMax.y <= tMax.z ? 1 : 2);
        cell[axis] += step[axis];
        tMax[axis] += tDelta[axis];
    }
    r.transmittance = T;
    r.emission = E;
    return r;
}

// ---------------------------------------------------------------------------------------------------------
// Check rays and bench views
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
OrthoGrid orthoFor(vec3 direction, float aspect) {
    OrthoGrid g;
    g.d = glm::normalize(direction);
    const vec3 sceneCentre = vec3(N * 0.5f, N * 0.25f, N * 0.5f) * VOX;
    vec3 up = std::fabs(g.d.y) > 0.9f ? vec3(0.0f, 0.0f, 1.0f) : vec3(0.0f, 1.0f, 0.0f);
    const vec3 right = glm::normalize(glm::cross(up, g.d));
    up = glm::cross(g.d, right);
    const float height = N * VOX * 0.8f;
    g.u = right * height * aspect;
    g.v = up * height;
    g.centre = sceneCentre - g.d * (N * VOX);
    return g;
}

struct View {
    const char* name;
    vec3 position, target;   // main voxels
};
const View VIEWS[] = {
    {"front", {128, 60, -70}, {128, 50, 128}},
    {"diagonal", {-30, 130, -30}, {128, 30, 128}},
    {"low", {140, 24, 12}, {250, 20, 128}},
};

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
    bool opaque = false;
    int variant = 1;
    bool check = false;
    bool bench = false;
    int width = 1600, height = 900;
    int budget = 16, shadowBudget = 4;
    bool stochastic = false;
    bool shadows = true;
    std::string out = "lab_out";
} g_options;

struct Camera {
    vec3 position{128 * VOX, 60 * VOX, -70 * VOX};
    float yaw = 1.5708f, pitch = -0.05f;
};

struct Lab {
    LabMap map;
    std::shared_ptr<projv::ConstructedRenderer> renderers[VARIANTS];
    int variant = 1;
    int view = 0;
    bool shadows = true;
    bool stochastic = false;
    bool check = false;
    OrthoGrid ortho{};
    // Unattended runs: a script of steps, one per frame range.
    int phase = 0;
    int phaseFrame = 0;
    std::vector<std::string> captures;   // check: files to read back
    std::vector<std::array<int, 3>> captureKeys;   // variant, check index, view
    std::map<std::pair<int, int>, std::vector<double>> times;   // (variant, view) -> ms per frame
};

void lookAt(Camera& c, vec3 position, vec3 target) {
    c.position = position * VOX;
    const vec3 f = glm::normalize(target - position);
    c.yaw = std::atan2(f.z, f.x);
    c.pitch = std::asin(std::clamp(f.y, -1.0f, 1.0f));
}

void moveCamera(projv::Application& app) {
    if (g_options.check || g_options.bench) return;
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
    const projv::Key digits[VARIANTS] = {projv::Key::Num1, projv::Key::Num2, projv::Key::Num3, projv::Key::Num4, projv::Key::Num5, projv::Key::Num6};
    for (int i = 0; i < VARIANTS; ++i)
        if (input.pressed(digits[i])) { lab.variant = i; projv::core::info("variant {} ({})", i + 1, VARIANT_NAMES[i]); }
    if (input.pressed(projv::Key::V)) { lab.view = (lab.view + 1) % 5; projv::core::info("view {}", lab.view); }
    if (input.pressed(projv::Key::H)) lab.shadows = !lab.shadows;
    if (input.pressed(projv::Key::T)) { lab.stochastic = !lab.stochastic; projv::core::info("stochastic {}", lab.stochastic); }
    if (input.pressed(projv::Key::C)) {
        const vec3 p = camera.position / VOX;
        const vec3 f{std::cos(camera.pitch) * std::cos(camera.yaw), std::sin(camera.pitch), std::cos(camera.pitch) * std::sin(camera.yaw)};
        projv::core::info("camera (voxels) {{{:.0f}, {:.0f}, {:.0f}}}, target {{{:.0f}, {:.0f}, {:.0f}}}", p.x, p.y, p.z,
                          p.x + f.x * 100, p.y + f.y * 100, p.z + f.z * 100);
    }
}

void startup(projv::Application& app) {
    auto& ri = app.world.ctx().emplace<projv::graphics::RenderInstance>();
    ri.initialize(g_options.width, g_options.height, "ProjectV Transparency Lab");
    projv::graphics::installPlatform(app, ri);
    if (!g_options.check && !g_options.bench) {
        projv::ui::installUi(app, ri);
        projv::graphics::setCursorCaptured(app, ri, true);
    }
    auto& scene = app.world.ctx().emplace<projv::Scene>();
    auto& gpu = app.world.ctx().emplace<projv::GPUData>();
    auto& camera = app.world.ctx().emplace<Camera>();
    auto& lab = app.world.ctx().emplace<Lab>();
    lab.map = buildMap(g_options.map);
    scene = buildScene(lab.map, g_options.opaque);
    lab.variant = std::clamp(g_options.variant - 1, 0, VARIANTS - 1);
    lab.stochastic = g_options.stochastic;
    lab.shadows = g_options.shadows;
    lookAt(camera, VIEWS[0].position, VIEWS[0].target);
    projv::core::info("map {}{}: {} materials", g_options.map, g_options.opaque ? " (opaque)" : "", g_materials.size() - 1);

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

    if (g_options.bench) {
        for (int v = 0; v < VARIANTS; ++v) {
            const auto path = projv::core::executableDirectory() / "renderer" / "shaders" / ("lab_v" + std::to_string(v) + ".bin");
            std::error_code ec;
            projv::core::info("SHADER {} {} bytes", VARIANT_NAMES[v], std::filesystem::file_size(path, ec));
        }
    }
    if (g_options.check) std::filesystem::create_directories(g_options.out);
}

// --check: for each variant, each check direction: a transmittance capture and a hit/stop capture.
constexpr int CHECK_COUNT = int(sizeof(CHECKS) / sizeof(CHECKS[0]));
constexpr int VIEW_COUNT = int(sizeof(VIEWS) / sizeof(VIEWS[0]));
constexpr int CHECK_VARIANTS[] = {1, 5, 2, 3};   // base, skip, lean (off and gate see nothing through)

void compareChecks(Lab& lab) {
    // Reference per check, every 4th pixel each way.
    // The real target size (a HiDPI desktop scales the window), from the first capture.
    Image probe;
    if (!readTga(g_options.out + "/base-axis-T.tga", probe)) { projv::core::error("CHECK: no captures"); return; }
    const int W = probe.w, H = probe.h;
    const float aspect = float(W) / float(H);
    projv::core::info("CHECK target {}x{}", W, H);
    projv::core::info("CHECK budget {} primary, {}", g_options.budget, g_options.stochastic ? "stochastic" : "analytic");
    for (int c = 0; c < CHECK_COUNT; ++c) {
        const OrthoGrid g = orthoFor(CHECKS[c].direction, aspect);
        std::vector<RefResult> ref;
        std::vector<std::pair<int, int>> pix;
        for (int y = 3; y < H; y += 6)
            for (int x = 3; x < W; x += 6) {
                const float ux = (x + 0.5f) / W, uy = (y + 0.5f) / H;
                const vec3 o = g.centre + (ux - 0.5f) * g.u + (0.5f - uy) * g.v;
                ref.push_back(referenceTrace(lab.map, o, g.d));
                pix.push_back({x, y});
            }
        int refSeeThrough = 0;
        for (const RefResult& r : ref) refSeeThrough += (r.layers > 0);
        for (int vi : CHECK_VARIANTS) {
            Image imT, imH;
            const std::string base = g_options.out + "/" + VARIANT_NAMES[vi] + "-" + CHECKS[c].name;
            if (!readTga(base + "-T.tga", imT) || !readTga(base + "-H.tga", imH)) {
                projv::core::error("CHECK {} {}: capture missing ({}-T.tga)", VARIANT_NAMES[vi], CHECKS[c].name, base);
                continue;
            }
            // Through-pixels only (where the reference crosses a see-through voxel), and all pixels for hit/miss.
            int tFail = 0, hitMismatch = 0, through = 0;
            double tErr = 0.0;
            int stops[9] = {};
            for (size_t i = 0; i < ref.size(); ++i) {
                const auto [x, y] = pix[i];
                if (x >= imT.w || y >= imT.h) continue;
                const uint8_t* pt = &imT.rgba[(size_t(y) * imT.w + x) * 4];
                const uint8_t* ph = &imH.rgba[(size_t(y) * imH.w + x) * 4];
                const bool gpuHit = ph[0] > 0;
                const int stop = std::clamp(int(std::lround(ph[1] / 255.0 * 8.0)), 0, 8);
                stops[stop]++;
                const RefResult& r = ref[i];
                // A ray the reference calls absorbed may come back as either; only compare a hit where both agree it matters.
                if (gpuHit != r.hit && !r.absorbed) hitMismatch++;
                if (r.layers == 0) continue;
                through++;
                double worst = 0.0;
                for (int ch = 0; ch < 3; ++ch) {
                    const double e = std::fabs(pt[ch] / 255.0 - std::clamp(double(r.transmittance[ch]), 0.0, 1.0));
                    worst = std::max(worst, e);
                }
                tErr += worst;
                const double tolerance = 4.0 / 255.0 + 0.03 * std::max({r.transmittance.x, r.transmittance.y, r.transmittance.z});
                if (worst > tolerance && !r.absorbed) tFail++;
            }
            projv::core::info("CHECK {:5} {:9}: through {:6} | transmittance wrong {:6.2f}% (mean err {:.4f}) | hit/miss wrong {:6.2f}% | "
                              "stops: opaque {} none {} budget {} iterations {} steps {} absorbed {} stall {}",
                              VARIANT_NAMES[vi], CHECKS[c].name, through, through ? 100.0 * tFail / through : 0.0,
                              through ? tErr / through : 0.0, ref.empty() ? 0.0 : 100.0 * hitMismatch / ref.size(), stops[0], stops[1],
                              stops[2], stops[5], stops[7], stops[4], stops[3]);
        }
        (void)refSeeThrough;
    }
}

void render(projv::Application& app) {
    auto& ri = app.world.ctx().get<projv::graphics::RenderInstance>();
    auto& gpu = app.world.ctx().get<projv::GPUData>();
    auto& camera = app.world.ctx().get<Camera>();
    auto& lab = app.world.ctx().get<Lab>();
    const float aspect = 1.0f;   // the shader scales U by the real target's aspect

    // Unattended scripts.
    if (g_options.check) {
        // Steps: (variant, check, view T|H) each held 6 frames, captured on its 4th.
        const int perStep = 6;
        const int steps = int(sizeof(CHECK_VARIANTS) / sizeof(int)) * CHECK_COUNT * 2;
        const int step = (app.frameCount - 30) / perStep;
        if (app.frameCount >= 30 && step < steps) {
            const int vi = CHECK_VARIANTS[step / (CHECK_COUNT * 2)];
            const int c = (step / 2) % CHECK_COUNT;
            const bool hView = step % 2 == 1;
            lab.variant = vi;
            lab.view = hView ? 2 : 1;
            lab.check = true;
            lab.ortho = orthoFor(CHECKS[c].direction, aspect);
            if ((app.frameCount - 30) % perStep == 3) {
                const std::string name = g_options.out + "/" + VARIANT_NAMES[vi] + "-" + CHECKS[c].name + (hView ? "-H" : "-T");
                bgfx::requestScreenShot(BGFX_INVALID_HANDLE, name.c_str());
            }
        } else if (app.frameCount >= 30 && step == steps + 2) {
            compareChecks(lab);
            app.closeRequested = true;
        }
    }
    if (g_options.bench) {
        // Per (variant, view): 40 frames to settle, 120 measured.
        const int warm = 40, measured = 120, perStep = warm + measured;
        if (app.frameCount == 1) bgfx::setDebug(BGFX_DEBUG_PROFILER);
        const int step = (app.frameCount - 20) / perStep;
        const int steps = VARIANTS * VIEW_COUNT;
        if (app.frameCount >= 20 && step < steps) {
            const int vi = step / VIEW_COUNT, view = step % VIEW_COUNT;
            lab.variant = vi;
            lab.view = 0;
            lookAt(camera, VIEWS[view].position, VIEWS[view].target);
            const int inStep = (app.frameCount - 20) % perStep;
            const bgfx::Stats* stats = bgfx::getStats();
            // Timings arrive a couple of frames late: skip the first few of every step.
            if (inStep >= warm && stats && stats->gpuTimerFreq > 0) {
                double ms = 0.0;
                for (uint16_t v = 0; v < stats->numViews; v++)
                    ms += double(stats->viewStats[v].gpuTimeEnd - stats->viewStats[v].gpuTimeBegin) * 1000.0 / double(stats->gpuTimerFreq);
                lab.times[{vi, view}].push_back(ms);
            }
        } else if (app.frameCount >= 20 && step == steps) {
            std::string header = fmt::format("BENCH map {}{} budget {}/{}{} {} | ms (median)", g_options.map, g_options.opaque ? "-opaque" : "",
                                             g_options.budget, g_options.shadowBudget, g_options.shadows ? "" : " no-shadows", g_options.stochastic ? "stochastic" : "analytic");
            projv::core::info("{}", header);
            for (int vi = 0; vi < VARIANTS; ++vi) {
                std::string line = fmt::format("BENCH {:5}", VARIANT_NAMES[vi]);
                for (int view = 0; view < VIEW_COUNT; ++view) {
                    std::vector<double> t = lab.times[{vi, view}];
                    std::sort(t.begin(), t.end());
                    line += fmt::format(" | {:8} {:6.2f}", VIEWS[view].name, t.empty() ? -1.0 : t[t.size() / 2]);
                }
                projv::core::info("{}", line);
            }
            app.closeRequested = true;
        }
    }

    ri.setActiveRenderer(lab.renderers[lab.variant]);
    auto renderer = ri.getActiveRenderer();
    projv::CameraView view;
    view.position = camera.position;
    view.forward = {std::cos(camera.pitch) * std::cos(camera.yaw), std::sin(camera.pitch), std::cos(camera.pitch) * std::sin(camera.yaw)};
    projv::graphics::setCamera(*renderer, view);
    projv::graphics::setUniformToValue(renderer, "labParams", vec4(float(lab.view), lab.check ? 1.0f : 0.0f, 64.0f, lab.shadows ? 1.0f : 0.0f));
    projv::graphics::setUniformToValue(renderer, "labParams2",
                                       vec4(lab.stochastic ? 1.0f : 0.0f, float(g_options.budget), float(g_options.shadowBudget), 100.0f));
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
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--map") g_options.map = next();
        else if (a == "--opaque") g_options.opaque = true;
        else if (a == "--variant") g_options.variant = std::atoi(next().c_str());
        else if (a == "--check") g_options.check = true;
        else if (a == "--bench") g_options.bench = true;
        else if (a == "--budget") g_options.budget = std::atoi(next().c_str());
        else if (a == "--shadow-budget") g_options.shadowBudget = std::atoi(next().c_str());
        else if (a == "--stochastic") g_options.stochastic = true;
        else if (a == "--no-shadows") g_options.shadows = false;
        else if (a == "--out") g_options.out = next();
        else if (a == "--size") std::sscanf(next().c_str(), "%dx%d", &g_options.width, &g_options.height);
        else { std::fprintf(stderr, "unknown argument %s\n", a.c_str()); return false; }
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    projv::ui::setCommandLine(argc, argv);
    if (!parse(argc, argv)) return 2;
    // --ref-image: the CPU reference's transmittance x (sky or a grey hit) for every check direction, as PPMs.
    // No window and no GPU: for looking at the maps and the reference on their own.
    if (const char* refOut = std::getenv("LAB_REF_IMAGE")) {
        LabMap map = buildMap(g_options.map);
        projv::Scene scene = buildScene(map, g_options.opaque);
        const int W = g_options.width / 2, H = g_options.height / 2;
        for (int c = 0; c < CHECK_COUNT; ++c) {
            const OrthoGrid g = orthoFor(CHECKS[c].direction, float(W) / float(H));
            std::vector<uint8_t> img(size_t(W) * H * 3);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const vec3 o = g.centre + ((x + 0.5f) / W - 0.5f) * g.u + (0.5f - (y + 0.5f) / H) * g.v;
                    const RefResult r = referenceTrace(map, o, g.d);
                    const vec3 behind = r.hit ? vec3(0.35f + 0.4f * float(int(std::floor(r.t)) % 2)) : vec3(0.9f);
                    const vec3 col = glm::clamp(r.emission * 0.3f + r.transmittance * behind, vec3(0.0f), vec3(1.0f));
                    for (int ch = 0; ch < 3; ++ch) img[(size_t(y) * W + x) * 3 + ch] = uint8_t(std::pow(col[ch], 1.0f / 2.2f) * 255.0f);
                }
            std::ofstream f(std::string(refOut) + "-" + CHECKS[c].name + ".ppm", std::ios::binary);
            f << "P6\n" << W << " " << H << "\n255\n";
            f.write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
        }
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
