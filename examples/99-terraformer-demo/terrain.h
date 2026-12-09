// The Terraformer's world (docs/plans/terraformer.md, D1-D5, D9, D11): a landscape 512 m across at 5 cm, as a
// heightfield with strata under it. Pure functions of the seed and the maps this file keeps; no EnTT, no window.
//
//   Landscape   the 2D height function (a valley with a river and a lake, foothills, a ridge on one side) and
//               the strata, in metres over the 512 m square, from the seed
//   Terrain     the world's maps at voxel resolution: the heightmap (D9), the uplift (D8), water levels, the
//               skin kind -- and the material rule every voxel is made by, at generation and by every brush
//   makeCell    one 128^3 cell's tile table, made a 16^3 block at a time (TileTableBuilder)
//
// Materials are uniform per 4^3 brick (strata step by a brick, 20 cm; the skin is chosen per brick column), so a
// buried stratum costs a byte a brick rather than a leaf and 64 bytes: the CPU tables follow the surface.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "core/math.h"
#include "utils/tile_table.h"

namespace terra {
    using projv::core::ivec3;
    using projv::core::vec3;

    constexpr float VOXEL = 0.05f;   // metres (Q1: 512 m at 5 cm)
    constexpr int CELL = 128;        // voxels a grid cell, each way: 6.4 m
    constexpr int CELLS_Y = 25;      // 160 m
    constexpr int HEIGHT = CELL * CELLS_Y;
    constexpr float LANDSCAPE = 512.0f;   // the landscape's square, metres; a smaller world is its middle
    constexpr int SKIN_DEPTH = 40;   // the deepest the skin goes under a column's top, voxels (up to 4 top rows + 5 soil rows)

    // ---- Materials (D5) --------------------------------------------------------------------------------------

    enum Mat : uint8_t { Grass, Soil, Sand, Scree, Sandstone1, Sandstone2, Sandstone3, Shale, Limestone, Granite, Bedrock, MAT_COUNT };

    struct MaterialInfo {
        const char* name;
        float r, g, b;
        const char* physics;   // its entry in physics_materials.json (T3)
        bool loose;            // slumps (D19)
    };
    inline const MaterialInfo& info(Mat m) {
        static const MaterialInfo table[MAT_COUNT] = {
            {"grass",      0.27f, 0.42f, 0.14f, "grass",     true},
            {"soil",       0.34f, 0.24f, 0.15f, "soil",      true},
            {"sand",       0.78f, 0.67f, 0.47f, "sand",      true},
            {"scree",      0.50f, 0.47f, 0.43f, "scree",     true},
            {"sandstone",  0.80f, 0.48f, 0.28f, "sandstone", false},
            {"sandstone2", 0.66f, 0.35f, 0.20f, "sandstone", false},
            {"sandstone3", 0.87f, 0.71f, 0.50f, "sandstone", false},
            {"shale",      0.36f, 0.34f, 0.37f, "shale",     false},
            {"limestone",  0.82f, 0.80f, 0.71f, "limestone", false},
            {"granite",    0.56f, 0.53f, 0.53f, "granite",   false},
            {"bedrock",    0.20f, 0.19f, 0.20f, "bedrock",   false},
        };
        return table[m];
    }

    // ---- Noise ----------------------------------------------------------------------------------------------

    inline uint32_t hash(uint32_t x) {
        x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
        return x;
    }
    inline uint32_t hash(int x, int z, uint32_t seed) { return hash(uint32_t(x) * 0x9e3779b1u ^ hash(uint32_t(z) + seed * 0x85ebca77u)); }
    inline float unit(uint32_t h) { return float(h & 0xffffffu) / float(0x1000000); }   // [0, 1)
    inline float fade(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }
    inline float smoothstep(float a, float b, float x) {
        const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // Gradient noise on sixteen fixed directions (no trigonometry per sample). About [-0.7, 0.7].
    inline float gradientNoise(float x, float z, uint32_t seed) {
        static const float gx[16] = {1.0f, 0.924f, 0.707f, 0.383f, 0.0f, -0.383f, -0.707f, -0.924f, -1.0f, -0.924f, -0.707f, -0.383f, 0.0f, 0.383f, 0.707f, 0.924f};
        static const float gz[16] = {0.0f, 0.383f, 0.707f, 0.924f, 1.0f, 0.924f, 0.707f, 0.383f, 0.0f, -0.383f, -0.707f, -0.924f, -1.0f, -0.924f, -0.707f, -0.383f};
        const int ix = int(std::floor(x)), iz = int(std::floor(z));
        const float fx = x - float(ix), fz = z - float(iz);
        auto corner = [&](int cx, int cz) {
            const uint32_t k = hash(ix + cx, iz + cz, seed) & 15u;
            return gx[k] * (fx - float(cx)) + gz[k] * (fz - float(cz));
        };
        const float ux = fade(fx), uz = fade(fz);
        const float a = corner(0, 0) + (corner(1, 0) - corner(0, 0)) * ux;
        const float b = corner(0, 1) + (corner(1, 1) - corner(0, 1)) * ux;
        return a + (b - a) * uz;
    }
    inline float fbm(float x, float z, uint32_t seed, int octaves) {
        float sum = 0.0f, amplitude = 1.0f, frequency = 1.0f, total = 0.0f;
        for (int i = 0; i < octaves; i++) {
            sum += gradientNoise(x * frequency, z * frequency, seed + uint32_t(i) * 101u) * amplitude;
            total += amplitude;
            amplitude *= 0.5f;
            frequency *= 2.0f;
        }
        return sum / total;
    }
    // Ridges: 1 - |noise|, squared, so the octaves meet in sharp crests. [0, 1].
    inline float ridged(float x, float z, uint32_t seed, int octaves) {
        float sum = 0.0f, amplitude = 1.0f, frequency = 1.0f, total = 0.0f;
        for (int i = 0; i < octaves; i++) {
            const float n = 1.0f - std::min(1.0f, std::abs(gradientNoise(x * frequency, z * frequency, seed + uint32_t(i) * 131u)) * 1.4f);
            sum += n * n * amplitude;
            total += amplitude;
            amplitude *= 0.5f;
            frequency *= 2.0f;
        }
        return sum / total;
    }

    // ---- The landscape (D4), metres over [0, 512]^2 ------------------------------------------------------------

    struct Landscape {
        uint32_t seed = 7;
        float phase1 = 0.0f, phase2 = 0.0f;
        vec3  lake{0.0f};            // centre x, its water level, centre z
        float lakeRadius = 42.0f;
        std::vector<uint8_t> bands;   // the strata: a material every 5 cm of t, from t = BAND_LOW
        static constexpr float BAND_LOW = -80.0f;

        explicit Landscape(uint32_t s = 7) : seed(s) {
            phase1 = unit(hash(s * 3u + 1u)) * 6.283f;
            phase2 = unit(hash(s * 3u + 2u)) * 6.283f;
            const float lz = 120.0f + 60.0f * unit(hash(s * 3u + 3u));
            const float side = (hash(s * 7u + 5u) & 1u) ? 1.0f : -1.0f;
            lake = vec3(riverX(lz) + side * 34.0f, 0.0f, lz);
            lake.y = riverLevel(lz);
            // Bands 1-6 m thick: three sandstones, shale and limestone, never the same twice running.
            const Mat kinds[] = {Sandstone1, Sandstone1, Sandstone1, Sandstone2, Sandstone2, Sandstone3, Sandstone3, Shale, Shale, Limestone};
            Mat last = MAT_COUNT;
            uint32_t k = 0;
            for (float t = BAND_LOW; t < 400.0f;) {
                Mat m;
                do { m = kinds[hash(s * 977u + k++) % 10u]; } while (m == last);
                last = m;
                const float thick = 1.0f + 5.0f * unit(hash(s * 1013u + k++));
                const int n = std::max(1, int(thick / VOXEL));
                for (int i = 0; i < n; i++) bands.push_back(m);
                t += float(n) * VOXEL;
            }
        }

        // The river's centre line at z, and its water level, which falls along it.
        float riverX(float z) const { return 256.0f + 70.0f * std::sin(z * 0.011f + phase1) + 22.0f * std::sin(z * 0.031f + phase2); }
        float riverLevel(float z) const { return 21.5f - 3.0f * (z / LANDSCAPE); }
        static constexpr float RIVER_HALF = 9.0f;

        // The ridge's share at x, z: 0 in the valley, 1 under the range.
        float ridgeMask(float x, float z) const { return smoothstep(340.0f, 430.0f, x + 40.0f * fbm(x / 160.0f, z / 160.0f, seed + 31u, 2)); }

        // The ground's height, metres.
        float height(float x, float z) const {
            const float wx = x + 18.0f * fbm(x / 90.0f, z / 90.0f, seed + 11u, 3);
            const float wz = z + 18.0f * fbm(x / 90.0f + 7.3f, z / 90.0f, seed + 12u, 3);
            const float d = std::abs(wx - riverX(wz));
            const float level = riverLevel(wz);
            // The valley: banks a metre and a half over the water, rising to the foothills.
            float h = level + 1.4f + 14.0f * smoothstep(12.0f, 150.0f, d) + 8.0f * smoothstep(15.0f, 70.0f, d) * fbm(wx / 60.0f, wz / 60.0f, seed + 13u, 5)
                    + 0.25f * fbm(wx / 6.0f, wz / 6.0f, seed + 14u, 3);
            // The river's channel: a U to 2.5 m under the water.
            if (d < RIVER_HALF + 4.0f) {
                const float u = std::clamp(d / RIVER_HALF, 0.0f, 1.0f);
                const float bed = level - 2.5f + 2.5f * u * u;
                h = std::min(h, bed + (h - bed) * smoothstep(RIVER_HALF - 1.0f, RIVER_HALF + 4.0f, d));
            }
            // The range: ridged noise to ~140 m on one side.
            const float m = ridgeMask(x, z);
            if (m > 0.0f) h += m * (18.0f + 92.0f * ridged(x / 110.0f, z / 110.0f, seed + 21u, 6));
            // The lake: a bowl beside the river, 4 m deep.
            const float lr = std::sqrt((x - lake.x) * (x - lake.x) + (z - lake.z) * (z - lake.z));
            if (lr < lakeRadius + 12.0f) {
                const float u = std::clamp(lr / lakeRadius, 0.0f, 1.0f);
                const float bed = lake.y - 4.0f + 4.0f * u * u;
                h = std::min(h, bed + (h - bed) * smoothstep(lakeRadius - 2.0f, lakeRadius + 12.0f, lr));
            }
            return std::clamp(h, 2.0f, float(HEIGHT) * VOXEL - 2.0f);
        }

        // The water's surface over x, z, metres; 0 where there is none (the ground's height decides whether it shows).
        float water(float x, float z) const {
            const float lr = std::sqrt((x - lake.x) * (x - lake.x) + (z - lake.z) * (z - lake.z));
            if (lr < lakeRadius + 12.0f) return lake.y;
            const float wx = x + 18.0f * fbm(x / 90.0f, z / 90.0f, seed + 11u, 3);
            const float wz = z + 18.0f * fbm(x / 90.0f + 7.3f, z / 90.0f, seed + 12u, 3);
            if (std::abs(wx - riverX(wz)) < RIVER_HALF + 4.0f) return riverLevel(wz);
            return 0.0f;
        }

        // How far the strata are lifted and bent at x, z (the tilt and warp), metres.
        float tilt(float x, float z) const { return 0.025f * (x - 256.0f) + 0.012f * (z - 256.0f) + 4.0f * fbm(x / 150.0f, z / 150.0f, seed + 41u, 3); }
        // The granite core's top under the range, metres (0 in the valley).
        float graniteTop(float x, float z) const {
            const float m = ridgeMask(x, z);
            return m > 0.0f ? m * (10.0f + 55.0f * ridged(x / 110.0f, z / 110.0f, seed + 21u, 3)) : 0.0f;
        }
        Mat stratum(float t) const {
            const int i = int(std::floor((t - BAND_LOW) / VOXEL));
            return Mat(bands[size_t(std::clamp(i, 0, int(bands.size()) - 1))]);
        }
    };

    // ---- The world's maps (D8, D9, D11) -------------------------------------------------------------------------

    // Per brick column (4 x 4 voxel columns): what the strata and the skin there are made from.
    struct BrickColumn {
        float tilt = 0.0f;         // metres (Landscape::tilt)
        float granite = 0.0f;      // metres
        float uplift = 0.0f;       // metres, what Raise has lifted it by (D8)
        uint16_t water = 0;        // the water's surface, voxels (a count from y = 0); 0 none
        uint8_t sandy = 0;         // its skin is sand: beside or under water
        uint8_t pad = 0;
    };

    struct Terrain {
        Landscape land;
        int cellsX = 0, cellsZ = 0;   // the grid, cells
        int nx = 0, nz = 0;           // voxels
        float originX = 0.0f, originZ = 0.0f;   // the world's corner in the landscape, metres
        std::vector<uint16_t> height;           // per column: its solid voxels' count from y = 0 (top voxel height - 1), D9
        std::vector<BrickColumn> bricks;        // per brick column, (nx/4) x (nz/4)

        Terrain() = default;
        // A world of cells x cells, its middle at (centreX, centreZ) in the landscape (default: the landscape's).
        Terrain(uint32_t seed, int cells, float centreX = 0.5f * LANDSCAPE, float centreZ = 0.5f * LANDSCAPE)
            : land(seed), cellsX(cells), cellsZ(cells), nx(cells * CELL), nz(cells * CELL) {
            originX = centreX - 0.5f * float(nx) * VOXEL;
            originZ = centreZ - 0.5f * float(nz) * VOXEL;
        }
        size_t column(int x, int z) const { return size_t(x) + size_t(nx) * size_t(z); }
        int bx() const { return nx / 4; }
        int bz() const { return nz / 4; }
        BrickColumn& brick(int x, int z) { return bricks[size_t(x >> 2) + size_t(bx()) * size_t(z >> 2)]; }
        const BrickColumn& brick(int x, int z) const { return bricks[size_t(x >> 2) + size_t(bx()) * size_t(z >> 2)]; }
        int heightAt(int x, int z) const { return height[column(std::clamp(x, 0, nx - 1), std::clamp(z, 0, nz - 1))]; }
        float worldX(int x) const { return originX + (float(x) + 0.5f) * VOXEL; }
        float worldZ(int z) const { return originZ + (float(z) + 0.5f) * VOXEL; }
        // World position (the scene's: the grid's corner at 0) of a voxel column's centre.
        vec3 position(int x, int y, int z) const { return vec3((float(x) + 0.5f) * VOXEL, (float(y) + 0.5f) * VOXEL, (float(z) + 0.5f) * VOXEL); }
    };

    // The maps from the landscape, rows in parallel through `rows(count, fn)` (fn(begin, end) over z rows).
    template <typename Rows>
    void makeMaps(Terrain& t, Rows&& rows) {
        t.height.assign(size_t(t.nx) * size_t(t.nz), 0);
        t.bricks.assign(size_t(t.bx()) * size_t(t.bz()), BrickColumn{});
        rows(t.nz, [&](int z0, int z1) {
            for (int z = z0; z < z1; z++)
                for (int x = 0; x < t.nx; x++) {
                    const float h = t.land.height(t.worldX(x), t.worldZ(z));
                    t.height[t.column(x, z)] = uint16_t(std::clamp(int(std::lround(h / VOXEL)), 1, HEIGHT - 1));
                }
        });
        rows(t.bz(), [&](int z0, int z1) {
            for (int bz = z0; bz < z1; bz++)
                for (int bx = 0; bx < t.bx(); bx++) {
                    const float wx = t.originX + (float(bx) * 4.0f + 2.0f) * VOXEL, wz = t.originZ + (float(bz) * 4.0f + 2.0f) * VOXEL;
                    BrickColumn& b = t.bricks[size_t(bx) + size_t(t.bx()) * size_t(bz)];
                    b.tilt = t.land.tilt(wx, wz);
                    b.granite = t.land.graniteTop(wx, wz);
                    const float w = t.land.water(wx, wz);
                    const int top = t.heightAt(bx * 4 + 2, bz * 4 + 2);
                    const int level = w > 0.0f ? int(std::lround(w / VOXEL)) : 0;
                    if (level > top) b.water = uint16_t(level);
                    // Sand under the water and on the banks up to 0.6 m over it.
                    if (w > 0.0f && float(top) * VOXEL < w + 0.6f) b.sandy = 1;
                }
        });
    }

    // The skin of a brick column, from the heightmap as it is now: the lowest top among its 16 columns (voxels,
    // the top voxel's height), and its slope (rise over run, read 8 voxels either side).
    struct Skin {
        int minTop = 0;
        float slope = 0.0f;
        uint8_t sandy = 0;
    };
    inline Skin skinAt(const Terrain& t, int bx, int bz) {
        Skin s;
        const int x0 = bx * 4, z0 = bz * 4;
        int m = HEIGHT;
        for (int dz = 0; dz < 4; dz++)
            for (int dx = 0; dx < 4; dx++) m = std::min(m, t.heightAt(x0 + dx, z0 + dz));
        s.minTop = m - 1;
        const float gx = float(t.heightAt(x0 + 10, z0 + 2) - t.heightAt(x0 - 6, z0 + 2)) / 16.0f;
        const float gz = float(t.heightAt(x0 + 2, z0 + 10) - t.heightAt(x0 + 2, z0 - 6)) / 16.0f;
        s.slope = std::sqrt(gx * gx + gz * gz);
        s.sandy = t.bricks[size_t(bx) + size_t(t.bx()) * size_t(bz)].sandy;
        return s;
    }

    // What a buried brick is: the strata at its middle (read at y - uplift, D8), granite under the range, bedrock
    // under 1 m.
    inline Mat strataAt(const Terrain& t, const BrickColumn& b, int by) {
        if (by < 5) return Bedrock;   // y < 1 m
        const float y = (float(by) * 4.0f + 2.0f) * VOXEL;
        if (y < b.granite) return Granite;
        return t.land.stratum(y - b.uplift + b.tilt);
    }

    // The steepest slope loose ground lies on (rise over run): under the settle's resting angle (2 in 3, ~34 deg,
    // D19), so nothing generated slides when first touched.
    constexpr float SKIN_SLOPE = 0.6f;

    // The material of brick (bx, by, bz), the rule every voxel is made by -- at generation and by the brushes
    // (D7): the skin by depth under the brick column's lowest top and by slope, else the strata. Faces steeper than
    // loose ground rests show the rock; soil thins with slope, 0.2-1 m.
    //
    // The top material reaches down to the bottom of the 16-voxel block the top is in (D21): far cells are drawn
    // 16 voxels to one, and a coarse voxel takes the material of the first solid voxel in Z order -- its lowest
    // corner. With the top material one brick deep, three in four coarse surface voxels showed the soil (or the
    // rock) a brick or more under the grass, in 80 cm contour bands across every gentle slope. Brick-aligned
    // levels (4 voxels to one) are exact either way: a brick is one material.
    inline Mat brickMaterial(const Terrain& t, const Skin& s, int bx, int by, int bz) {
        const BrickColumn& b = t.bricks[size_t(bx) + size_t(t.bx()) * size_t(bz)];
        const int topRow = s.minTop >> 2;
        const int coarseRow = topRow & ~3;   // the lowest brick row of the 16-voxel block holding the top
        if (s.slope < SKIN_SLOPE && by >= coarseRow - 5) {
            if (s.sandy) { if (by >= std::min(coarseRow, topRow - 2)) return Sand; }
            else {
                const int soilRows = std::clamp(int(std::lround(5.0f * (1.0f - s.slope / SKIN_SLOPE))), 1, 5);
                if (by >= coarseRow) return s.slope < 0.45f ? Grass : Soil;
                if (by >= coarseRow - soilRows) return Soil;
            }
        }
        return strataAt(t, b, by);
    }

    // ---- Cells --------------------------------------------------------------------------------------------------

    enum class CellKind : uint8_t { Empty, Deep, Surface };

    // What cell (cx, cy, cz) holds: nothing (all over the ground), all solid and under the skin everywhere (Deep: a
    // placeholder until an edit comes near, its strata made then), or the surface.
    inline CellKind classifyCell(const Terrain& t, int cx, int cy, int cz) {
        int lo = HEIGHT, hi = 0;
        for (int z = cz * CELL; z < (cz + 1) * CELL; z++)
            for (int x = cx * CELL; x < (cx + 1) * CELL; x++) {
                const int h = t.height[t.column(x, z)];
                lo = std::min(lo, h);
                hi = std::max(hi, h);
            }
        // Neighbouring columns' slope reaches 8 voxels out: a margin so a Deep cell's skin rule cannot differ.
        const int y0 = cy * CELL, y1 = y0 + CELL;
        if (y0 >= hi) return CellKind::Empty;
        if (y1 + SKIN_DEPTH + 8 <= lo) return CellKind::Deep;
        return CellKind::Surface;
    }

    // One cell's ground as a tile table, from the heightmap: every column filled from y = 0 to its height. `deep`:
    // all solid, strata only (a Deep cell made real -- what generation would have made there, whatever the
    // heightmap says now). `slot[m]` is material m's palette slot. Returns the solid voxel count.
    inline uint64_t makeCell(const Terrain& t, int cx, int cy, int cz, const uint8_t* slot, bool deep, projv::utils::TileTable& out) {
        projv::utils::TileTableBuilder builder(CELL);
        constexpr int B = CELL / 4;   // brick columns a cell, each way
        std::vector<Skin> skins(size_t(B * B));
        for (int bz = 0; bz < B; bz++)
            for (int bx = 0; bx < B; bx++) skins[size_t(bx + B * bz)] = skinAt(t, cx * B + bx, cz * B + bz);
        uint64_t voxels = 0;
        projv::utils::TileBlockCells cells;
        std::array<uint8_t, 64> brickMat;
        for (int kz = 0; kz < CELL / 16; kz++)
            for (int ky = 0; ky < CELL / 16; ky++)
                for (int kx = 0; kx < CELL / 16; kx++) {
                    const int x0 = cx * CELL + kx * 16, y0 = cy * CELL + ky * 16, z0 = cz * CELL + kz * 16;
                    int lo = HEIGHT, hi = 0;
                    for (int z = z0; z < z0 + 16; z++)
                        for (int x = x0; x < x0 + 16; x++) {
                            const int h = deep ? HEIGHT : t.height[t.column(x, z)];
                            lo = std::min(lo, h);
                            hi = std::max(hi, h);
                        }
                    if (hi <= y0) continue;   // all air
                    bool uniform = true;
                    for (int i = 0; i < 64; i++) {
                        const int lx = i & 3, ly = (i >> 2) & 3, lz = i >> 4;
                        const int gbx = (x0 >> 2) + lx, gby = (y0 >> 2) + ly, gbz = (z0 >> 2) + lz;
                        const BrickColumn& bc = t.bricks[size_t(gbx) + size_t(t.bx()) * size_t(gbz)];
                        const Mat m = deep ? strataAt(t, bc, gby)
                                           : brickMaterial(t, skins[size_t((gbx - cx * B) + B * (gbz - cz * B))], gbx, gby, gbz);
                        brickMat[size_t(i)] = slot[m];
                        if (brickMat[size_t(i)] != brickMat[0]) uniform = false;
                    }
                    if (lo >= y0 + 16 && uniform) {
                        builder.addSolid(ivec3(kx, ky, kz), brickMat[0]);
                        voxels += 4096;
                        continue;
                    }
                    for (int z = 0; z < 16; z++)
                        for (int x = 0; x < 16; x++) {
                            const int h = deep ? HEIGHT : t.height[t.column(x0 + x, z0 + z)];
                            for (int y = 0; y < 16; y++) {
                                const bool solid = y0 + y < h;
                                const uint8_t m = brickMat[size_t((x >> 2) + 4 * (y >> 2) + 16 * (z >> 2))];
                                cells[size_t(x + 16 * (y + 16 * z))] = solid ? uint16_t(m + 1) : 0;
                                voxels += solid ? 1 : 0;
                            }
                        }
                    builder.add(ivec3(kx, ky, kz), cells);
                }
        out = builder.finish();
        return voxels;
    }

    // One cell's water (D11): voxels of `waterSlot` from the ground up to the water's surface, where it is over it.
    inline uint64_t makeWaterCell(const Terrain& t, int cx, int cy, int cz, uint8_t waterSlot, projv::utils::TileTable& out) {
        projv::utils::TileTableBuilder builder(CELL);
        projv::utils::TileBlockCells cells;
        uint64_t voxels = 0;
        for (int kz = 0; kz < CELL / 16; kz++)
            for (int ky = 0; ky < CELL / 16; ky++)
                for (int kx = 0; kx < CELL / 16; kx++) {
                    const int x0 = cx * CELL + kx * 16, y0 = cy * CELL + ky * 16, z0 = cz * CELL + kz * 16;
                    bool any = false;
                    for (int z = 0; z < 16; z++)
                        for (int x = 0; x < 16; x++) {
                            const int level = t.brick(x0 + x, z0 + z).water;
                            const int h = t.height[t.column(x0 + x, z0 + z)];
                            for (int y = 0; y < 16; y++) {
                                const bool wet = y0 + y >= h && y0 + y < level;
                                cells[size_t(x + 16 * (y + 16 * z))] = wet ? uint16_t(waterSlot + 1) : 0;
                                any |= wet;
                                voxels += wet ? 1 : 0;
                            }
                        }
                    if (any) builder.add(ivec3(kx, ky, kz), cells);
                }
        out = builder.finish();
        return voxels;
    }

    // Whether any column of cell (cx, cz) holds water at cell height cy.
    inline bool cellHasWater(const Terrain& t, int cx, int cy, int cz) {
        for (int bz = cz * CELL / 4; bz < (cz + 1) * CELL / 4; bz++)
            for (int bx = cx * CELL / 4; bx < (cx + 1) * CELL / 4; bx++) {
                const BrickColumn& b = t.bricks[size_t(bx) + size_t(t.bx()) * size_t(bz)];
                if (b.water > cy * CELL && b.water > 0) {
                    // Some column under it may be lower than the cell's top.
                    if (b.water - 1 >= cy * CELL) return true;
                }
            }
        return false;
    }

    // FNV-1a over bytes, for the voxel hashes (D18).
    inline uint64_t fnv(uint64_t h, const void* data, size_t bytes) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < bytes; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
        return h;
    }
}
