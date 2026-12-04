// terrain.h -- the VR sculptor's starting piece: a small floating island, generated, solid through, in the
// sculpture's own 1 cm voxels, so every voxel of it is the brush's and the eraser's to change.
//
// Pure CPU, its own hash noise: the same island for a seed. tests/unit/test_vr_sculpt.cpp checks it.
//
// The island, in sculpture voxels (x right, y up, z toward you; the caller places it):
//
//          trees                       a pond in the hollow
//       _/\_  /\    ___               ~~~~~           top: grass, sand by the water, rock on the peaks
//   ___/    \/  \__/   \___/\___~~~~~~~~~~~\____       dirt under it, then stone
//   \                                          /
//     \____                              ____/        underside: stone tapering to a point, rough
//          \_________          _________/
//                    \________/
#pragma once

#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "sculpt.h"

namespace sculpt {

struct IslandShape {
    uint32_t seed = 7;
    int radius = 120;          // voxels, the island's edge (its coast is noisy within about a sixth of it)
    int hills = 44;            // voxels, the most the noise lifts the ground above its rim
    int rim = 4;               // voxels above y = 0 at the coast
    int depth = 70;            // voxels, the underside's lowest point below y = 0, at the centre
    int pond = 9;              // voxels, the water's level (a hollow near the middle fills to it)
    int trees = 9;
};

namespace island_detail {

inline uint32_t hash(uint32_t x, uint32_t y, uint32_t seed) {
    uint32_t h = x * 0x8da6b343u ^ y * 0xd8163841u ^ seed * 0xcb1ab31fu;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}
inline float unit(uint32_t h) { return float(h & 0xffffffu) / float(0xffffff); }   // 0..1

// Value noise, smoothly interpolated, 0..1.
inline float valueNoise(float x, float y, uint32_t seed) {
    const float fx = std::floor(x), fy = std::floor(y);
    const int ix = int(fx), iy = int(fy);
    float tx = x - fx, ty = y - fy;
    tx = tx * tx * (3.0f - 2.0f * tx);
    ty = ty * ty * (3.0f - 2.0f * ty);
    auto at = [&](int dx, int dy) { return unit(hash(uint32_t(ix + dx), uint32_t(iy + dy), seed)); };
    const float a = at(0, 0) + (at(1, 0) - at(0, 0)) * tx;
    const float b = at(0, 1) + (at(1, 1) - at(0, 1)) * tx;
    return a + (b - a) * ty;
}

// Four octaves, 0..1.
inline float fbm(float x, float y, uint32_t seed) {
    float sum = 0.0f, amplitude = 0.5f, total = 0.0f;
    for (int octave = 0; octave < 4; ++octave) {
        sum += valueNoise(x, y, seed + uint32_t(octave) * 101u) * amplitude;
        total += amplitude;
        x *= 2.03f;
        y *= 2.03f;
        amplitude *= 0.5f;
    }
    return sum / total;
}

}  // namespace island_detail

/** The island's colours: a few of each, so its palette stays small (a component holds 255). */
struct IslandColours {
    uint32_t grass[3] = {projv::packColor({82, 140, 51}), projv::packColor({97, 158, 56}),
                         projv::packColor({69, 122, 46})};
    uint32_t dirt[2] = {projv::packColor({115, 79, 46}), projv::packColor({102, 69, 41})};
    uint32_t stone[3] = {projv::packColor({120, 117, 112}), projv::packColor({102, 99, 97}),
                         projv::packColor({84, 82, 79})};
    uint32_t rock = projv::packColor({148, 143, 133});
    uint32_t sand = projv::packColor({219, 199, 140});
    uint32_t water = projv::packColor({51, 115, 191});
    uint32_t trunk = projv::packColor({92, 59, 33});
    uint32_t leaves[2] = {projv::packColor({46, 107, 41}), projv::packColor({61, 128, 46})};
};

/**
 * The island's voxels, centred on x = z = 0, its rim at y = shape.rim. Solid: every column from its underside to
 * its top is filled, so carving shows stone and dirt, not a shell.
 */
inline std::unordered_map<ivec3, uint32_t, VoxelHash> islandVoxels(const IslandShape& shape = {}) {
    using namespace island_detail;
    const IslandColours colours;
    std::unordered_map<ivec3, uint32_t, VoxelHash> out;
    const int r = shape.radius;
    const float R = float(r);
    out.reserve(size_t(3.2f * R * R * float(shape.depth + shape.hills) * 0.5f));

    // The ground's height above y = 0 per column (-1: not island), and the underside's depth below it.
    const int side = 2 * r + 1;
    std::vector<int> top(size_t(side * side), -1), bottom(size_t(side * side), 0);
    std::vector<bool> basin(size_t(side * side), false);   // the hollow, where the pond's water may stand
    std::vector<bool> beach(size_t(side * side), false);   // sand: a thin coast, and the pond's shore
    auto index = [&](int x, int z) { return size_t((z + r) * side + (x + r)); };
    for (int z = -r; z <= r; ++z)
        for (int x = -r; x <= r; ++x) {
            const float fx = float(x), fz = float(z);
            const float d = std::sqrt(fx * fx + fz * fz) / R;
            // A coast that wanders: the edge at 0.83..1 of the radius, by the angle's noise.
            const float coast = 0.83f + 0.17f * fbm(fx / R * 2.5f + 50.0f, fz / R * 2.5f, shape.seed + 1u);
            if (d > coast) continue;
            const float inland = 1.0f - d / coast;   // 0 at the coast, 1 at the middle
            // Hills: fbm, raised inland, with a hollow near the middle for the pond.
            const float n = fbm(fx / 38.0f, fz / 38.0f, shape.seed);
            const float rise = std::pow(inland, 0.6f);
            const float dx = fx - 0.25f * R, dz = fz + 0.1f * R;
            const float hollow = std::exp(-(dx * dx + dz * dz) / (2.0f * 0.16f * R * 0.16f * R));
            const float h = float(shape.rim) + float(shape.hills) * rise * (n * 1.35f - 0.2f) - 22.0f * hollow;
            top[index(x, z)] = std::max(int(std::floor(h)), 1);
            basin[index(x, z)] = hollow > 0.3f;
            beach[index(x, z)] = inland < 0.07f || (hollow > 0.2f && h <= float(shape.pond + 2));
            // Underside: deepest in the middle, rough.
            const float rough = fbm(fx / 14.0f, fz / 14.0f, shape.seed + 9u);
            bottom[index(x, z)] = int(float(shape.depth) * std::pow(inland, 0.75f) * (0.75f + 0.5f * rough)) + 3;
        }

    for (int z = -r; z <= r; ++z)
        for (int x = -r; x <= r; ++x) {
            const int h = top[index(x, z)];
            if (h < 0) continue;
            // Steep where a neighbour is much lower: rock shows, not grass.
            int lowest = h;
            for (const ivec3 n : {ivec3(1, 0, 0), ivec3(-1, 0, 0), ivec3(0, 0, 1), ivec3(0, 0, -1)}) {
                const int nx = x + n.x, nz = z + n.z;
                const int nh = (nx < -r || nx > r || nz < -r || nz > r) ? -1 : top[index(nx, nz)];
                lowest = std::min(lowest, nh < 0 ? 0 : nh);
            }
            const bool steep = h - lowest >= 3;
            const uint32_t pick = hash(uint32_t(x), uint32_t(z), shape.seed + 17u);
            for (int y = -bottom[index(x, z)]; y <= h; ++y) {
                const int below = h - y;   // voxels under the surface
                uint32_t c;
                if (below == 0) {
                    if (beach[index(x, z)]) c = colours.sand;
                    else if (steep || h >= shape.rim + shape.hills - 4) c = colours.rock;
                    else c = colours.grass[pick % 3];
                } else if (below <= 5 + int(pick % 3)) {
                    c = beach[index(x, z)] ? colours.sand : colours.dirt[(pick >> 4) % 2];
                } else {
                    c = colours.stone[hash(uint32_t(x), uint32_t(y), uint32_t(z) + shape.seed) % 3];
                }
                out[ivec3(x, y, z)] = c;
            }
            if (basin[index(x, z)])
                for (int y = h + 1; y <= shape.pond; ++y) out[ivec3(x, y, z)] = colours.water;   // the pond
        }

    // Trees on grass, away from the coast and the water, apart from each other.
    std::vector<ivec3> planted;
    for (uint32_t attempt = 0; attempt < 400 && int(planted.size()) < shape.trees; ++attempt) {
        const int x = int(unit(hash(attempt, 1u, shape.seed + 23u)) * 1.4f * R) - int(0.7f * R);
        const int z = int(unit(hash(attempt, 2u, shape.seed + 23u)) * 1.4f * R) - int(0.7f * R);
        const int h = top[index(x, z)];
        if (h < 0 || out[ivec3(x, h, z)] != colours.grass[0] && out[ivec3(x, h, z)] != colours.grass[1] &&
                         out[ivec3(x, h, z)] != colours.grass[2])
            continue;
        bool apart = true;
        for (const ivec3& p : planted) apart = apart && (p.x - x) * (p.x - x) + (p.z - z) * (p.z - z) > 30 * 30;
        if (!apart) continue;
        planted.push_back(ivec3(x, h, z));
        const uint32_t t = hash(uint32_t(x), uint32_t(z), shape.seed + 31u);
        const int height = 16 + int(t % 12);
        for (int y = 1; y <= height; ++y)
            for (int dz = -1; dz <= 1; ++dz)
                for (int dx = -1; dx <= 1; ++dx) out[ivec3(x + dx, h + y, z + dz)] = colours.trunk;
        const float crown = 8.0f + float((t >> 8) % 5);
        const vec3 centre(float(x) + 0.5f, float(h + height) + crown * 0.6f, float(z) + 0.5f);
        const int c = int(std::ceil(crown));
        for (int dy = -c; dy <= c; ++dy)
            for (int dz = -c; dz <= c; ++dz)
                for (int dx = -c; dx <= c; ++dx) {
                    const ivec3 v(x + dx, int(centre.y) + dy, z + dz);
                    const vec3 p = vec3(v) + 0.5f - centre;
                    // A lumpy crown: the radius wobbles with the direction.
                    const float lump = crown * (0.85f + 0.3f * unit(hash(uint32_t(v.x / 3), uint32_t(v.y / 3) * 7u + uint32_t(v.z / 3), t)));
                    if (glm::dot(p, p) <= lump * lump)
                        out[v] = colours.leaves[hash(uint32_t(v.x), uint32_t(v.y), uint32_t(v.z)) % 2];
                }
    }
    return out;
}

}  // namespace sculpt
