#ifndef PROJV_EXAMPLES_FILM_FLOOD_H
#define PROJV_EXAMPLES_FILM_FLOOD_H

// film-fast's emitter light (docs/plans/xr.md, L2): a flood fill of the scene's lights through a coarse grid of
// the scene's walls.
//
// Built once on the CPU (a level's lights do not move): the grid over the lights, each cell's walls found from the
// scene's voxels, each light flooded out through the cells it can reach, and the sum stored as a 2D atlas (the
// grid's layers in tiles) that composite_lean.frag reads trilinearly. Smooth, noise-free, and nothing per frame.
//
//  - Walls. Each cell holds a 4x4x4 mask of which of its sub-cells hold voxels (any voxel: a one-voxel wall
//    counts). Between two neighbouring cells, the light passes through the share of the 4x4 columns from one
//    cell's centre to the other's that meet no solid sub-cell: a wall between them blocks it, a doorway lets some
//    through.
//  - The flood, per light. Out from the light's cell along straight lines -- each cell takes its light from the
//    neighbours toward the light, weighted by how far along each axis the light lies, through their shared face --
//    so a wall casts a coarse shadow; then a few sweeps of a plain flood fill, losing FLOOD_SPILL a cell, so the
//    light also bends round corners and through doors, as a bounce would carry it.
//  - A light shines from its exposed faces (the emitter scan's counts, toward each axis): its intensity toward a
//    direction is its radiance times the faces' area projected onto it, so a lamp on a wall sends nothing into it.
//    At a cell: that intensity / (pi d^2), faded to nothing at the light's reach, times the flood (the sky's
//    quantity: the diffuse albedo turns it into light).
//  - Close to a light the grid cannot hold its falloff (a cell is ~1.3 m), so the light within FLOOD_CLOSE_END
//    cells of a lamp is left out of the grid -- smoothly, from FLOOD_CLOSE_START on -- and each cell lists up to
//    four lamps near it instead, with the flood's openness from each; composite_lean adds those per pixel, at the
//    pixel's own distance, through its normal (the far side of a thin wall faces away: nothing).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <glm/gtc/packing.hpp>

#include "core/math.h"
#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/tile_collision.h"
#include "utils/tile_table.h"
#include "film_emitters.h"

namespace film {
    // The grid, in cells; the atlas holds its layers (y) FLOOD_TILES to a row. composite_lean.frag has the same.
    constexpr uint32_t FLOOD_LIGHT = 904;   // the atlas's texture id (makeLean adds it)
    constexpr int FLOOD_X = 384, FLOOD_Y = 64, FLOOD_Z = 384, FLOOD_TILES = 8;
    constexpr int FLOOD_ATLAS_WIDTH = FLOOD_X * FLOOD_TILES, FLOOD_ATLAS_HEIGHT = FLOOD_Z * (FLOOD_Y / FLOOD_TILES);
    constexpr float FLOOD_REACH_VOXELS = 160.0f;   // a light's reach, in its own voxels (16 m at Teardown's 10 cm)
    constexpr float FLOOD_SPILL = 0.55f;           // what the flood fill keeps a cell, bending round a corner
    constexpr int FLOOD_SWEEPS = 2;                // forward-and-back flood fill sweeps
    // Close lights (per pixel, not in the grid): their textures, and the distances, in cells, over which a light
    // passes from per pixel (closer than START) to the grid (past END). composite_lean.frag has the same.
    constexpr uint32_t FLOOD_CLOSE = 905;          // RGBA16 a cell (the atlas's layout): four lights, index and openness
    constexpr uint32_t FLOOD_LAMPS = 906;          // RGBA32F, FLOOD_LAMP_TEXELS a lamp, FLOOD_LAMP_ROW lamps a row
    constexpr float FLOOD_CLOSE_START = 0.5f, FLOOD_CLOSE_END = 1.5f;
    constexpr int FLOOD_LAMP_TEXELS = 7;           // its position; then its intensity toward -x, +x, -y, +y, -z, +z
    constexpr int FLOOD_LAMP_ROW = 64;
    constexpr int FLOOD_MAX_LAMPS = 4095;          // 12 bits of a slot (+1: 0 is none), the openness in 4
    constexpr int FLOOD_LAMPS_WIDTH = FLOOD_LAMP_TEXELS * FLOOD_LAMP_ROW, FLOOD_LAMPS_HEIGHT = (FLOOD_MAX_LAMPS + FLOOD_LAMP_ROW - 1) / FLOOD_LAMP_ROW;

    struct FloodLight {
        projv::core::vec3 origin{0.0f};
        float cell = 0.0f;               // world units a cell; 0: no lights, nothing built
        std::vector<uint16_t> texels;    // RGBA16F, FLOOD_ATLAS_WIDTH x FLOOD_ATLAS_HEIGHT
        std::vector<uint16_t> closeTexels;   // RGBA16, the same size: each cell's close lamps
        std::vector<float> lampTexels;       // RGBA32F, FLOOD_LAMPS_WIDTH x FLOOD_LAMPS_HEIGHT
        uint32_t lights = 0, merged = 0, lamps = 0;
        float wallsMs = 0.0f, floodMs = 0.0f;
    };

    namespace flood_detail {
        using projv::core::ivec3;
        using projv::core::vec3;

        inline size_t cellIndex(int x, int y, int z) { return (size_t(z) * FLOOD_Y + size_t(y)) * FLOOD_X + size_t(x); }

        // Runs body(i) for i in [0, n) on the machine's threads (half of them: the program is running beside it).
        template <typename F>
        void parallelFor(size_t n, F&& body) {
            const unsigned threads = std::max(1u, std::thread::hardware_concurrency() / 2);
            std::atomic<size_t> next{0};
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < threads; ++t)
                pool.emplace_back([&] {
                    for (size_t i = next++; i < n; i = next++) body(i);
                });
            for (std::thread& thread : pool) thread.join();
        }

        // Each cell's 4x4x4 sub-cells, a bit each (bit (z*4 + y)*4 + x), set where any voxel is.
        inline std::vector<uint64_t> buildWalls(const projv::Scene& scene, vec3 origin, float cell) {
            std::vector<uint64_t> masks(size_t(FLOOD_X) * FLOOD_Y * FLOOD_Z, 0);
            const float sub = cell * 0.25f;
            const ivec3 subDims(FLOOD_X * 4, FLOOD_Y * 4, FLOOD_Z * 4);
            auto mark = [&](int x, int y, int z) {
                const size_t c = cellIndex(x >> 2, y >> 2, z >> 2);
                const uint64_t bit = uint64_t(1) << (((z & 3) * 4 + (y & 3)) * 4 + (x & 3));
                if (!(masks[c] & bit)) std::atomic_ref<uint64_t>(masks[c]).fetch_or(bit, std::memory_order_relaxed);
            };

            // The tiles first, one thread (a blob may derive them on demand); then each blob's boxes, once however
            // many chunks share it.
            std::vector<int32_t> used;
            for (const projv::Chunk& chunk : scene.chunks)
                if (chunk.alive && chunk.geometryPoolIndex >= 0 && size_t(chunk.geometryPoolIndex) < scene.geometryPool.size())
                    used.push_back(chunk.geometryPoolIndex);
            std::sort(used.begin(), used.end());
            used.erase(std::unique(used.begin(), used.end()), used.end());
            std::vector<const projv::utils::TileTable*> tables(scene.geometryPool.size(), nullptr);
            for (int32_t b : used)
                if (!projv::utils::blobEmpty(scene.geometryPool[size_t(b)]))
                    tables[size_t(b)] = &projv::utils::blobTiles(scene.geometryPool[size_t(b)]);
            std::vector<std::vector<projv::utils::TileBox>> boxes(scene.geometryPool.size());
            parallelFor(used.size(), [&](size_t i) {
                const int32_t b = used[i];
                if (!tables[size_t(b)]) return;
                std::vector<uint32_t> starts;
                projv::utils::tileBlockBoxes(*tables[size_t(b)], projv::utils::tileTableLayout(*tables[size_t(b)]),
                                             boxes[size_t(b)], starts);
            });

            parallelFor(scene.chunks.size(), [&](size_t i) {
                const projv::Chunk& chunk = scene.chunks[i];
                if (!chunk.alive || chunk.geometryPoolIndex < 0 || size_t(chunk.geometryPoolIndex) >= boxes.size()) return;
                const float voxel = chunk.header.voxelScale;
                if (voxel <= 0.0f) return;
                const glm::mat3 rotation = glm::mat3_cast(chunk.header.rotation);
                const glm::mat3 inverse = glm::transpose(rotation);
                const vec3 corner = chunk.header.position;
                const bool aligned = std::abs(rotation[0][0]) > 0.9999f && std::abs(rotation[1][1]) > 0.9999f &&
                                     std::abs(rotation[2][2]) > 0.9999f;
                const float slack = 0.5f * sub / voxel;   // a sub-cell's half, in voxels
                for (const projv::utils::TileBox& box : boxes[size_t(chunk.geometryPoolIndex)]) {
                    const vec3 lowV(box.low), highV(vec3(box.high) + 1.0f);
                    vec3 lo(1e30f), hi(-1e30f);
                    for (int k = 0; k < 8; ++k) {
                        const vec3 v((k & 1) ? highV.x : lowV.x, (k & 2) ? highV.y : lowV.y, (k & 4) ? highV.z : lowV.z);
                        const vec3 w = corner + rotation * (v * voxel);
                        lo = glm::min(lo, w);
                        hi = glm::max(hi, w);
                    }
                    const ivec3 a = glm::max(ivec3(glm::floor((lo - origin) / sub)), ivec3(0));
                    const ivec3 b = glm::min(ivec3(glm::ceil((hi - origin) / sub)) - 1, subDims - 1);
                    if (a.x > b.x || a.y > b.y || a.z > b.z) continue;
                    for (int z = a.z; z <= b.z; ++z)
                        for (int y = a.y; y <= b.y; ++y)
                            for (int x = a.x; x <= b.x; ++x) {
                                if (!aligned) {
                                    const vec3 centre = origin + (vec3(x, y, z) + 0.5f) * sub;
                                    const vec3 v = inverse * (centre - corner) / voxel;
                                    if (glm::any(glm::lessThan(v, lowV - slack)) || glm::any(glm::greaterThan(v, highV + slack))) continue;
                                }
                                mark(x, y, z);
                            }
                }
            });
            return masks;
        }

        // How open the face between cell c and its + neighbour along each axis is, 0..16 (of its 4x4 columns).
        // A column is open when the two sub-cells either side of the face, in each cell, are empty.
        inline void buildOpenings(const std::vector<uint64_t>& masks, std::vector<uint8_t> open[3]) {
            constexpr uint64_t X_ROWS = 0x1111111111111111ull;   // sub x = 0 of every (y, z)
            constexpr uint64_t Y_ROWS = 0x000F000F000F000Full;   // sub y = 0 of every (x, z)
            constexpr uint64_t Z_ROWS = 0x000000000000FFFFull;   // sub z = 0 of every (x, y)
            for (int a = 0; a < 3; ++a) open[a].assign(masks.size(), 16);
            parallelFor(size_t(FLOOD_Z), [&](size_t zi) {
                const int z = int(zi);
                for (int y = 0; y < FLOOD_Y; ++y)
                    for (int x = 0; x < FLOOD_X; ++x) {
                        const size_t c = cellIndex(x, y, z);
                        const uint64_t m = masks[c];
                        if (x + 1 < FLOOD_X) {
                            const uint64_t n = masks[c + 1];
                            if (m | n) open[0][c] = uint8_t(16 - std::popcount((((m >> 2) | (m >> 3)) | (n | (n >> 1))) & X_ROWS));
                        } else open[0][c] = 0;
                        if (y + 1 < FLOOD_Y) {
                            const uint64_t n = masks[c + FLOOD_X];
                            if (m | n) open[1][c] = uint8_t(16 - std::popcount((((m >> 8) | (m >> 12)) | (n | (n >> 4))) & Y_ROWS));
                        } else open[1][c] = 0;
                        if (z + 1 < FLOOD_Z) {
                            const uint64_t n = masks[c + size_t(FLOOD_X) * FLOOD_Y];
                            if (m | n) open[2][c] = uint8_t(16 - std::popcount((((m >> 32) | (m >> 48)) | (n | (n >> 16))) & Z_ROWS));
                        } else open[2][c] = 0;
                    }
            });
        }
    }

    inline FloodLight buildFloodLight(const projv::Scene& scene, float strength = 1.0f) {
        using namespace flood_detail;
        const auto start = std::chrono::steady_clock::now();
        FloodLight flood;
        Emitters emitters;
        updateEmitters(scene, emitters);
        // A light: where it is, and its intensity toward each world axis's side (radiance x the area of its faces
        // exposed that way); toward a direction w, the sum of each side's times max(0, axis . w).
        struct Light { vec3 position{0.0f}; vec3 face[6]{}; float voxel = 0.0f; };
        static const vec3 axes[6] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}};
        auto toward = [](const Light& l, vec3 w) {
            vec3 i(0.0f);
            for (int f = 0; f < 6; ++f) i += l.face[f] * std::max(0.0f, glm::dot(axes[f], w));
            return i;
        };
        auto power = [](const Light& l) { float p = 0.0f; for (const vec3& f : l.face) p += f.x + f.y + f.z; return p; };
        std::vector<Light> lights;
        vec3 lo(1e30f), hi(-1e30f);
        for (uint32_t i = 0; i < emitters.count; ++i) {
            const float* t = &emitters.texels[size_t(i) * EMITTER_TEXELS * 4];
            const uint32_t row = uint32_t(t[0]);
            if (row >= scene.chunks.size()) continue;
            const projv::Chunk& chunk = scene.chunks[row];
            if (chunk.componentHandle >= scene.components.size()) continue;
            const auto& palette = scene.components[chunk.componentHandle].materialPalette;
            const uint32_t slot = uint32_t(t[3]);
            if (slot >= palette.size()) continue;
            const uint32_t packedC = uint32_t(t[1]);
            const vec3 quarter(float(packedC % 4096u), float(packedC / 4096u), t[2]);
            const float voxel = chunk.header.voxelScale;
            const glm::mat3 rotation = glm::mat3_cast(chunk.header.rotation);
            Light light;
            light.position = chunk.header.position + rotation * (quarter * 0.25f * voxel);
            light.voxel = voxel;
            const projv::Material& material = palette[slot];
            const projv::Color c = projv::unpackColor(projv::materialEffectiveEmissionColor(material));
            auto linear = [](uint8_t v) { const float x = float(v) / 255.0f; return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f); };
            const vec3 radiance = vec3(linear(c.r), linear(c.g), linear(c.b)) * projv::materialEmissiveStrength(material) * strength;
            // The exposed faces toward each of the chunk's axes, turned into the world's: a face whose normal is n
            // counts n_i^2 of itself toward axis i's side (all of it when the chunk is not turned).
            const uint32_t packedFaces[3] = {uint32_t(t[8]), uint32_t(t[9]), uint32_t(t[10])};
            for (int a = 0; a < 3; ++a)
                for (int side = 0; side < 2; ++side) {
                    const float count = float(side == 0 ? packedFaces[a] % 65u : packedFaces[a] / 65u);
                    if (count <= 0.0f) continue;
                    const vec3 n = rotation * axes[a * 2 + side];
                    for (int k = 0; k < 3; ++k)
                        light.face[k * 2 + (n[k] > 0.0f ? 1 : 0)] += radiance * (count * voxel * voxel * n[k] * n[k]);
                }
            if (power(light) <= 0.0f) continue;
            lights.push_back(light);
            lo = glm::min(lo, light.position);
            hi = glm::max(hi, light.position);
        }
        flood.lights = uint32_t(lights.size());
        if (lights.empty()) return flood;

        // The reach, from the lights' own voxels (the median's); the grid over the lights and that reach.
        std::vector<float> voxels;
        for (const Light& light : lights) voxels.push_back(light.voxel);
        std::nth_element(voxels.begin(), voxels.begin() + voxels.size() / 2, voxels.end());
        const float reach = FLOOD_REACH_VOXELS * voxels[voxels.size() / 2];
        const vec3 extent = hi - lo + 2.0f * reach;
        const float cell = std::max({extent.x / FLOOD_X, extent.y / FLOOD_Y, extent.z / FLOOD_Z, 2.0f * voxels[voxels.size() / 2]});
        flood.cell = cell;
        flood.origin = (lo + hi) * 0.5f - vec3(FLOOD_X, FLOOD_Y, FLOOD_Z) * (0.5f * cell);
        const ivec3 last(FLOOD_X - 1, FLOOD_Y - 1, FLOOD_Z - 1);
        auto cellOf = [&](vec3 p) { return glm::clamp(ivec3(glm::floor((p - flood.origin) / cell)), ivec3(0), last); };

        const std::vector<uint64_t> masks = buildWalls(scene, flood.origin, cell);
        std::vector<uint8_t> open[3];
        buildOpenings(masks, open);
        const auto walled = std::chrono::steady_clock::now();
        flood.wallsMs = std::chrono::duration<float, std::milli>(walled - start).count();

        // Lamps: the lights merged a sub-cell each, brightest first; the first FLOOD_MAX_LAMPS are lit close up per
        // pixel, the rest wholly by the grid. Then the lamps merged a cell each: what the flood runs from.
        auto merge = [&](Light& into, const Light& l) {
            const float w = power(l), mw = power(into);
            into.position = (mw + w) > 0.0f ? (into.position * mw + l.position * w) / (mw + w) : l.position;
            for (int f = 0; f < 6; ++f) into.face[f] += l.face[f];
            into.voxel = l.voxel;
        };
        std::vector<Light> lamps;
        {
            std::unordered_map<size_t, size_t> bySub;
            const ivec3 subLast = last * 4 + 3;
            for (const Light& light : lights) {
                const ivec3 g = glm::clamp(ivec3(glm::floor((light.position - flood.origin) / (cell * 0.25f))), ivec3(0), subLast);
                const size_t key = (size_t(g.z) * size_t(subLast.y + 1) + size_t(g.y)) * size_t(subLast.x + 1) + size_t(g.x);
                auto [it, inserted] = bySub.try_emplace(key, lamps.size());
                if (inserted) lamps.push_back(light);
                else merge(lamps[it->second], light);
            }
        }
        std::sort(lamps.begin(), lamps.end(), [&](const Light& a, const Light& b) { return power(a) > power(b); });
        const size_t listed = std::min(lamps.size(), size_t(FLOOD_MAX_LAMPS));
        flood.lamps = uint32_t(listed);
        struct Source { Light total; std::vector<uint32_t> members; };
        std::vector<Source> sources;
        {
            std::unordered_map<size_t, size_t> byCell;
            for (uint32_t i = 0; i < lamps.size(); ++i) {
                const ivec3 g = cellOf(lamps[i].position);
                auto [it, inserted] = byCell.try_emplace(cellIndex(g.x, g.y, g.z), sources.size());
                if (inserted) sources.push_back({lamps[i], {i}});
                else { merge(sources[it->second].total, lamps[i]); sources[it->second].members.push_back(i); }
            }
        }
        flood.merged = uint32_t(sources.size());

        std::vector<float> sum(masks.size() * 3, 0.0f);
        const int R = std::max(1, int(std::ceil(reach / cell)));
        const int W = 2 * R + 1;
        const float closest = 0.5f * cell;   // the grid's light no nearer than this (the close lamps are per pixel)
        const float closeStart = FLOOD_CLOSE_START * cell, closeEnd = FLOOD_CLOSE_END * cell;
        const float listReach = closeEnd + 0.87f * cell;   // a lamp this near a cell's centre is near some point in it
        // Each cell's candidates for its close list: (cell, how bright, lamp, openness).
        struct Candidate { size_t cell; float weight; uint32_t lamp; float open; };
        std::vector<Candidate> candidates;
        std::mutex candidatesMutex;
        parallelFor(sources.size(), [&](size_t li) {
            const Source& source = sources[li];
            const Light& light = source.total;
            const ivec3 c = cellOf(light.position);
            thread_local std::vector<float> vis;
            vis.assign(size_t(W) * W * W, 0.0f);
            auto at = [&](int dx, int dy, int dz) -> float& { return vis[(size_t(dz + R) * W + size_t(dy + R)) * W + size_t(dx + R)]; };
            auto inGrid = [&](int x, int y, int z) { return x >= 0 && y >= 0 && z >= 0 && x < FLOOD_X && y < FLOOD_Y && z < FLOOD_Z; };
            // The openness of the face between grid cell p and p + e_axis (p the lower).
            auto face = [&](int axis, int x, int y, int z) { return float(open[axis][cellIndex(x, y, z)]) * (1.0f / 16.0f); };

            // Straight out from the light, octant by octant: a cell's light from its neighbours toward the light.
            at(0, 0, 0) = 1.0f;
            for (int sz = -1; sz <= 1; sz += 2)
                for (int sy = -1; sy <= 1; sy += 2)
                    for (int sx = -1; sx <= 1; sx += 2)
                        for (int az = 0; az <= R; ++az)
                            for (int ay = 0; ay <= R; ++ay)
                                for (int ax = 0; ax <= R; ++ax) {
                                    if (ax + ay + az == 0) continue;
                                    const int dx = sx * ax, dy = sy * ay, dz = sz * az;
                                    const int x = c.x + dx, y = c.y + dy, z = c.z + dz;
                                    if (!inGrid(x, y, z)) continue;
                                    const float total = float(ax + ay + az);
                                    float v = 0.0f;
                                    // The upstream neighbour along x is x - sx; the face lies at the lower of the two.
                                    if (ax) v += float(ax) / total * at(dx - sx, dy, dz) * face(0, sx > 0 ? x - 1 : x, y, z);
                                    if (ay) v += float(ay) / total * at(dx, dy - sy, dz) * face(1, x, sy > 0 ? y - 1 : y, z);
                                    if (az) v += float(az) / total * at(dx, dy, dz - sz) * face(2, x, y, sz > 0 ? z - 1 : z);
                                    at(dx, dy, dz) = v;
                                }
            // The flood fill: forward and back sweeps, each cell at least FLOOD_SPILL of a neighbour it opens onto.
            for (int sweep = 0; sweep < FLOOD_SWEEPS * 2; ++sweep) {
                const int s = (sweep & 1) ? -1 : 1;
                for (int iz = 0; iz < W; ++iz)
                    for (int iy = 0; iy < W; ++iy)
                        for (int ix = 0; ix < W; ++ix) {
                            const int dx = s > 0 ? ix - R : R - ix, dy = s > 0 ? iy - R : R - iy, dz = s > 0 ? iz - R : R - iz;
                            const int x = c.x + dx, y = c.y + dy, z = c.z + dz;
                            if (!inGrid(x, y, z)) continue;
                            float best = 0.0f;
                            // The neighbour behind this cell in the sweep's direction, along each axis.
                            if (std::abs(dx - s) <= R && inGrid(x - s, y, z)) best = std::max(best, at(dx - s, dy, dz) * face(0, s > 0 ? x - 1 : x, y, z));
                            if (std::abs(dy - s) <= R && inGrid(x, y - s, z)) best = std::max(best, at(dx, dy - s, dz) * face(1, x, s > 0 ? y - 1 : y, z));
                            if (std::abs(dz - s) <= R && inGrid(x, y, z - s)) best = std::max(best, at(dx, dy, dz - s) * face(2, x, y, s > 0 ? z - 1 : z));
                            float& v = at(dx, dy, dz);
                            v = std::max(v, best * FLOOD_SPILL);
                        }
            }
            // Into the sum: each lamp's light at each cell's centre, faded at its reach, times the flood -- less the
            // share a pixel near it takes per pixel (a listed lamp within FLOOD_CLOSE_END), which goes on its list.
            std::vector<Candidate> found;
            for (int dz = -R; dz <= R; ++dz)
                for (int dy = -R; dy <= R; ++dy)
                    for (int dx = -R; dx <= R; ++dx) {
                        const float v = at(dx, dy, dz);
                        if (v <= 1e-4f) continue;
                        const int x = c.x + dx, y = c.y + dy, z = c.z + dz;
                        const size_t index = cellIndex(x, y, z);
                        const vec3 centre = flood.origin + (vec3(x, y, z) + 0.5f) * cell;
                        auto shine = [&](const Light& l, bool split) {
                            const vec3 to = centre - l.position;
                            const float d = std::max(glm::length(to), closest);
                            if (d >= reach) return vec3(0.0f);
                            const float fade = 1.0f - (d / reach) * (d / reach);
                            const float share = split ? glm::smoothstep(closeStart, closeEnd, glm::length(to)) : 1.0f;
                            return toward(l, to / std::max(glm::length(to), 1e-4f)) / (3.14159265f * d * d) * (fade * fade * v * share);
                        };
                        vec3 e(0.0f);
                        if (glm::length(centre - light.position) > listReach + cell)   // no member is close: the merged light
                            e = shine(light, false);
                        else
                            for (uint32_t m : source.members) {
                                const bool isListed = m < listed;
                                e += shine(lamps[m], isListed);
                                const float d = glm::length(centre - lamps[m].position);
                                if (isListed && d < listReach)
                                    found.push_back({index, power(lamps[m]) / std::max(d * d, closest * closest), m, v});
                            }
                        float* s = &sum[index * 3];
                        for (int k = 0; k < 3; ++k) std::atomic_ref<float>(s[k]).fetch_add(e[k], std::memory_order_relaxed);
                    }
            if (!found.empty()) {
                std::lock_guard<std::mutex> lock(candidatesMutex);
                candidates.insert(candidates.end(), found.begin(), found.end());
            }
        });

        // The atlases: layer y in tile (y % FLOOD_TILES, y / FLOOD_TILES), x across and z down within it.
        auto texelOf = [](size_t index) {
            const int x = int(index % FLOOD_X), y = int((index / FLOOD_X) % FLOOD_Y), z = int(index / (size_t(FLOOD_X) * FLOOD_Y));
            const size_t u = size_t((y % FLOOD_TILES) * FLOOD_X + x), w = size_t((y / FLOOD_TILES) * FLOOD_Z + z);
            return w * FLOOD_ATLAS_WIDTH + u;
        };
        flood.texels.assign(size_t(FLOOD_ATLAS_WIDTH) * FLOOD_ATLAS_HEIGHT * 4, 0);
        parallelFor(size_t(FLOOD_Z), [&](size_t zi) {
            for (size_t i = zi * FLOOD_X * FLOOD_Y; i < (zi + 1) * FLOOD_X * FLOOD_Y; ++i) {
                const float* s = &sum[i * 3];
                uint16_t* t = &flood.texels[texelOf(i) * 4];
                for (int k = 0; k < 3; ++k) t[k] = uint16_t(glm::packHalf1x16(std::min(s[k], 60000.0f)));
                t[3] = uint16_t(glm::packHalf1x16(1.0f));
            }
        });
        // Each cell's close list: its four brightest candidates, (lamp + 1) x 16 + openness in 15ths.
        flood.closeTexels.assign(size_t(FLOOD_ATLAS_WIDTH) * FLOOD_ATLAS_HEIGHT * 4, 0);
        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
            return a.cell != b.cell ? a.cell < b.cell : a.weight > b.weight;
        });
        for (size_t i = 0; i < candidates.size();) {
            size_t j = i;
            uint16_t* t = &flood.closeTexels[texelOf(candidates[i].cell) * 4];
            for (int slot = 0; j < candidates.size() && candidates[j].cell == candidates[i].cell; ++j)
                if (slot < 4) t[slot++] = uint16_t((candidates[j].lamp + 1) * 16 + uint32_t(std::lround(std::clamp(candidates[j].open, 0.0f, 1.0f) * 15.0f)));
            i = j;
        }
        // The lamps: position, then their intensity toward each axis's side.
        flood.lampTexels.assign(size_t(FLOOD_LAMPS_WIDTH) * FLOOD_LAMPS_HEIGHT * 4, 0.0f);
        for (size_t i = 0; i < listed; ++i) {
            float* t = &flood.lampTexels[((i / FLOOD_LAMP_ROW) * FLOOD_LAMPS_WIDTH + (i % FLOOD_LAMP_ROW) * FLOOD_LAMP_TEXELS) * 4];
            t[0] = lamps[i].position.x; t[1] = lamps[i].position.y; t[2] = lamps[i].position.z; t[3] = 1.0f;
            for (int f = 0; f < 6; ++f) {
                t[4 + f * 4 + 0] = lamps[i].face[f].x;
                t[4 + f * 4 + 1] = lamps[i].face[f].y;
                t[4 + f * 4 + 2] = lamps[i].face[f].z;
            }
        }
        flood.floodMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - walled).count();
        return flood;
    }
}

#endif
