// The ultra-res demo's world (docs/plans/scene-optimization.md, D14): a diorama at a millimetre a voxel --
// a floating, warped chunk of ground full of blobs, holes and overhangs, grass blade by blade, flowers,
// mushrooms, crystals, vines, bushes and trees leaf by leaf -- made on the loader's worker threads, a block
// at the level it is drawn at.
//
// The ground and the rock are one density function, d(p) > 0 solid. A block `lod` levels coarse is
// made from it with the octaves it cannot hold left out: prefiltered, not downsampled. What a block
// costs follows its surface: a region (64^3) or block (16^3) whose centre is farther from the surface
// than the density's gradient bound allows is solid or empty whole; the rest evaluate the density on a
// lattice at the brick corners, and only the bricks the surface crosses are looked at voxel by voxel
// (the lattice, trilinear, plus the octaves shorter than it holds).
//
// Everything that grows is primitives (Prim), placed once from scans of where the surfaces are, binned by
// the 16^3 blocks they cross and drawn straight into those blocks' voxels.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "core/math.h"
#include "data_structures/compose.h"
#include "data_structures/voxel.h"
#include "utils/tile_table.h"
#include "utils/voxel_math.h"

namespace ultra {
    using projv::core::ivec3;
    using projv::core::vec3;

    // ---- Noise -----------------------------------------------------------------------------------

    inline uint32_t hash(int x, int y, int z, uint32_t seed) {
        uint32_t h = seed;
        h ^= uint32_t(x) * 0x27d4eb2du; h = (h ^ (h >> 15)) * 0x85ebca6bu;
        h ^= uint32_t(y) * 0x165667b1u; h = (h ^ (h >> 13)) * 0xc2b2ae35u;
        h ^= uint32_t(z) * 0x9e3779b9u; h = (h ^ (h >> 16)) * 0x7feb352du;
        return h ^ (h >> 15);
    }

    inline float fade(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }

    // The twelve edge directions of a cube (four repeated), as Perlin's improved noise picks them.
    inline float grad(uint32_t h, float x, float y, float z) {
        static constexpr float G[16][3] = {{1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1}, {-1, 0, 1}, {1, 0, -1}, {-1, 0, -1},
                                           {0, 1, 1}, {0, -1, 1}, {0, 1, -1}, {0, -1, -1}, {1, 1, 0}, {-1, 1, 0}, {-1, 0, 1}, {0, -1, 1}};
        const float* g = G[h & 15u];
        return g[0] * x + g[1] * y + g[2] * z;
    }

    // A shuffle of 0..1023, twice over: the lattice's hash, three lookups a corner.
    inline const uint16_t* permutation() {
        static const std::array<uint16_t, 2048> table = [] {
            std::array<uint16_t, 2048> t{};
            for (uint32_t i = 0; i < 1024; i++) t[i] = uint16_t(i);
            for (uint32_t i = 1023; i > 0; i--) std::swap(t[i], t[hash(int(i), 0, 0, 0x9e37u) % (i + 1)]);
            for (uint32_t i = 0; i < 1024; i++) t[i + 1024] = t[i];
            return t;
        }();
        return table.data();
    }

    // Gradient noise, about [-1, 1]; its gradient is at most about 2.5 per unit. Repeats every 1024 units;
    // `seed` moves the lattice by whole cells, so it costs no precision.
    inline float perlin(float x, float y, float z, uint32_t seed) {
        const uint16_t* p = permutation();
        const float fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
        const int X = (int(fx) + int(seed * 337u)) & 1023, Y = (int(fy) + int(seed * 211u)) & 1023, Z = (int(fz) + int(seed * 97u)) & 1023;
        x -= fx; y -= fy; z -= fz;
        const float u = fade(x), v = fade(y), w = fade(z);
        const int A = p[X] + Y, AA = p[A] + Z, AB = p[A + 1] + Z, B = p[X + 1] + Y, BA = p[B] + Z, BB = p[B + 1] + Z;
        const float g000 = grad(p[AA], x, y, z), g100 = grad(p[BA], x - 1, y, z);
        const float g010 = grad(p[AB], x, y - 1, z), g110 = grad(p[BB], x - 1, y - 1, z);
        const float g001 = grad(p[AA + 1], x, y, z - 1), g101 = grad(p[BA + 1], x - 1, y, z - 1);
        const float g011 = grad(p[AB + 1], x, y - 1, z - 1), g111 = grad(p[BB + 1], x - 1, y - 1, z - 1);
        const float x00 = g000 + u * (g100 - g000), x10 = g010 + u * (g110 - g010);
        const float x01 = g001 + u * (g101 - g001), x11 = g011 + u * (g111 - g011);
        const float y0 = x00 + v * (x10 - x00), y1 = x01 + v * (x11 - x01);
        return y0 + w * (y1 - y0);
    }
    constexpr float PERLIN_SLOPE = 2.5f;
    constexpr float PERLIN_RANGE = 1.1f;

    // ---- The density -----------------------------------------------------------------------------


    // Density evaluations made on this thread: what a block costs to make.
    inline uint64_t& evaluations() {
        thread_local uint64_t count = 0;
        return count;
    }

    // ---- The palette ----------------------------------------------------------------------------

    // Fifteen families of SHADES each, darkest first.
    enum Family : int {
        LIMESTONE, SANDSTONE, OCHRE, BASALT, SOIL, MOSS, GRASS, BARK, LEAF,
        PETAL_RED, PETAL_YELLOW, PETAL_BLUE, CAP_RED, PALE, CRYSTAL, FAMILIES
    };
    constexpr int SHADES = 17;
    inline projv::Color paletteColor(int slot) {
        static const float base[FAMILIES][3] = {
            {170, 166, 156},   // limestone
            {176, 140, 104},   // sandstone
            {184, 118, 62},    // ochre
            {80, 80, 90},      // basalt
            {94, 70, 50},      // soil
            {92, 112, 58},     // moss
            {96, 138, 56},     // grass
            {88, 68, 52},      // bark
            {74, 118, 46},     // leaf
            {204, 50, 56},     // red petals
            {230, 192, 60},    // yellow petals
            {96, 116, 214},    // blue petals
            {190, 42, 36},     // a mushroom's cap
            {228, 222, 206},   // pale: stems, spots, white petals
            {150, 204, 232},   // crystal
        };
        const int f = std::min(slot / SHADES, FAMILIES - 1);
        const float s = 0.6f + 0.75f * float(slot % SHADES) / float(SHADES - 1);
        auto c = [&](int i) { return uint8_t(std::clamp(base[f][i] * s, 0.0f, 255.0f)); };
        return projv::Color{c(0), c(1), c(2)};
    }
    inline uint8_t slotOf(int family, float shade) {
        return uint8_t(family * SHADES + std::clamp(int(shade * float(SHADES)), 0, SHADES - 1));
    }

    // ---- The diorama ------------------------------------------------------------------------------

    // Drawn straight into voxels.
    //   CAPSULE  a tapered segment from a to b, radii ra, rb (a == b: a ball)
    //   LEAF     an ellipse one voxel thick: centre a, normal b, long axis `axis`, half length ra, width rb
    //   CAP      half an ellipsoid: base centre a, up b, radius ra, height rb; pale spots
    //   PRISM    a hexagonal crystal from a to b, apothem ra, pointed over its last quarter
    struct Prim {
        enum Kind : uint8_t { CAPSULE, LEAF, CAP, PRISM } kind = CAPSULE;
        uint8_t family = GRASS;
        vec3 a{0.0f}, b{0.0f};
        vec3 axis{0.0f};
        float ra = 0.0f, rb = 0.0f;
        float shadeA = 0.5f, shadeB = 0.5f;
        // Its box, with what a voxel of `vox` adds (nothing is drawn thinner than a line of voxels).
        void box(float vox, vec3& lo, vec3& hi) const {
            float r = 0.0f;
            switch (kind) {
                case CAPSULE: r = std::max(std::max(ra, rb), 0.72f * vox); break;
                case PRISM:   r = 1.16f * ra + vox; break;
                case LEAF:    lo = a - vec3(ra + vox); hi = a + vec3(ra + vox); return;
                case CAP:     lo = a - vec3(std::max(ra, rb) + vox); hi = a + vec3(std::max(ra, rb) + vox); return;
            }
            lo = glm::min(a, b) - vec3(r);
            hi = glm::max(a, b) + vec3(r);
        }
    };

    struct Rng {
        uint32_t s;
        float next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return float(s & 0xffffffu) / 16777216.0f; }
        float range(float lo, float hi) { return lo + (hi - lo) * next(); }
        vec3 inBall() {
            for (;;) {
                const vec3 v(range(-1.0f, 1.0f), range(-1.0f, 1.0f), range(-1.0f, 1.0f));
                if (glm::dot(v, v) <= 1.0f) return v;
            }
        }
    };

    // A floating chunk of ground a few metres across, made to be looked at closely: the island, blobs of
    // rock fused to it, floating above it and hanging under it, holes through all of it and rings of rock,
    // the whole warped -- then grass on everything that faces up, flowers, mushrooms, pebbles, trees and
    // bushes, and vines and crystals hanging from everything that faces down. Metres, about the origin.
    //
    // d(p) > 0 solid. With w = warp(p): min(max(island(w), blobs(w), rings(w)), holes(w)) + n(p), n the
    // rock's 3D noise.
    struct Diorama {
        uint32_t seed = 7;
        float finest = 0.002f;   // no octave shorter, at any level: two of the finest voxels

        // The rock's noise: its first octave's wavelength and amplitude, and each next one's share.
        static constexpr float WAVE = 0.5f, AMPLITUDE = 0.06f, GAIN = 0.55f;
        // The warp: two octaves of vector noise, always in (they are long).
        static constexpr float WARP_A = 0.22f, WARP_WAVE_A = 1.6f, WARP_B = 0.06f, WARP_WAVE_B = 0.5f;
        static constexpr float WARP_SLOPE = 1.7321f * (WARP_A * PERLIN_SLOPE / WARP_WAVE_A + WARP_B * PERLIN_SLOPE / WARP_WAVE_B);
        static constexpr float SHAPE_SLOPE = 2.2f;   // the shapes' gradient bound, in warped space (the underside's)
        static constexpr float FAR = 1.5f;           // a blob or hole farther than this is left out (it reads as FAR)

        struct Sphere { vec3 c; float r; };
        struct Ring { vec3 c, u, v, n; float radius, thick; };
        std::vector<Sphere> blobs, holes;
        std::vector<Ring> rings;
        std::vector<Prim> prims;
        vec3 low{0.0f}, high{0.0f};   // what holds voxels

        // Blobs and holes by 0.5 m cell (each lists those nearer than FAR to it), prims by 0.25 m cell.
        static constexpr float SHAPE_CELL = 0.5f, PRIM_CELL = 0.25f;
        vec3 shapeLow{0.0f};
        ivec3 shapeDims{0};
        std::vector<std::vector<uint16_t>> blobCells, holeCells;
        vec3 primLow{0.0f};
        ivec3 primDims{0};
        std::vector<std::vector<uint32_t>> primCells;

        struct Column { float top, edge, under; };
        Column column(float x, float z) const {
            const float r = std::sqrt(x * x + z * z);
            Column c;
            c.top = 0.2f * std::max(0.0f, 1.0f - r * r / (2.3f * 2.3f)) + 0.035f * perlin(x / 0.7f, 1.5f, z / 0.7f, seed + 5u);
            c.edge = 1.9f + 0.35f * perlin(x / 1.1f, 5.5f, z / 1.1f, seed + 3u) - r;
            c.under = -1.5f + 0.7f * r + 0.15f * perlin(x / 0.9f, 9.5f, z / 0.9f, seed + 9u);
            return c;
        }

        vec3 warp(vec3 p) const {
            const vec3 a = p / WARP_WAVE_A, b = p / WARP_WAVE_B;
            return p + WARP_A * vec3(perlin(a.x, a.y, a.z, seed + 101u), perlin(a.x, a.y, a.z, seed + 102u), perlin(a.x, a.y, a.z, seed + 103u)) +
                   WARP_B * vec3(perlin(b.x, b.y, b.z, seed + 104u), perlin(b.x, b.y, b.z, seed + 105u), perlin(b.x, b.y, b.z, seed + 106u));
        }

        size_t shapeCell(vec3 w, bool& inside) const {
            const ivec3 c = ivec3(glm::floor((w - shapeLow) / SHAPE_CELL));
            inside = glm::all(glm::greaterThanEqual(c, ivec3(0))) && glm::all(glm::lessThan(c, shapeDims));
            const ivec3 k = glm::clamp(c, ivec3(0), shapeDims - 1);
            return size_t(k.x + shapeDims.x * (k.y + shapeDims.y * k.z));
        }
        // max(-FAR, the blobs), min(FAR, the holes): the same function by cell or by all.
        float blobsAt(vec3 w, size_t cell, bool inside) const {
            float v = -FAR;
            if (inside) for (uint16_t i : blobCells[cell]) v = std::max(v, blobs[i].r - glm::length(w - blobs[i].c));
            else for (const Sphere& s : blobs) v = std::max(v, s.r - glm::length(w - s.c));
            return v;
        }
        float holesAt(vec3 w, size_t cell, bool inside) const {
            float v = FAR;
            if (inside) for (uint16_t i : holeCells[cell]) v = std::min(v, glm::length(w - holes[i].c) - holes[i].r);
            else for (const Sphere& s : holes) v = std::min(v, glm::length(w - s.c) - s.r);
            return v;
        }
        float ringsAt(vec3 w) const {
            float v = -FAR;
            for (const Ring& g : rings) {
                const vec3 q = w - g.c;
                const float a = glm::dot(q, g.u), b = glm::dot(q, g.v), n = glm::dot(q, g.n);
                const float ring = std::sqrt(a * a + b * b) - g.radius;
                v = std::max(v, g.thick - std::sqrt(ring * ring + n * n));
            }
            return v;
        }

        // The rock's octaves no shorter than `shortest` metres.
        float noise(vec3 p, float shortest) const {
            float d = 0.0f, amp = AMPLITUDE, wave = WAVE;
            for (uint32_t i = 0; wave >= shortest && wave >= finest; i++) {
                d += amp * perlin(p.x / wave, p.y / wave, p.z / wave, seed + 7919u * (i + 3));
                amp *= GAIN;
                wave *= 0.5f;
            }
            return d;
        }
        // The octaves noise(p, shortest) leaves out, down to `smallest`: the detail a voxel adds to its
        // brick's lattice. fineReach bounds it.
        float fine(vec3 p, float shortest, float smallest) const {
            float d = 0.0f, amp = AMPLITUDE, wave = WAVE;
            for (uint32_t i = 0; wave >= smallest && wave >= finest; i++) {
                if (wave < shortest) d += amp * perlin(p.x / wave, p.y / wave, p.z / wave, seed + 7919u * (i + 3));
                amp *= GAIN;
                wave *= 0.5f;
            }
            return d;
        }
        float fineReach(float shortest, float smallest) const {
            float r = 0.0f, amp = AMPLITUDE, wave = WAVE;
            while (wave >= smallest && wave >= finest) {
                if (wave < shortest) r += PERLIN_RANGE * amp;
                amp *= GAIN;
                wave *= 0.5f;
            }
            return r;
        }
        // The density's slope bound at that prefilter.
        float slope(float shortest) const {
            float s = SHAPE_SLOPE * (1.0f + WARP_SLOPE), amp = AMPLITUDE, wave = WAVE;
            while (wave >= shortest && wave >= finest) {
                s += amp * PERLIN_SLOPE / wave;
                amp *= GAIN;
                wave *= 0.5f;
            }
            return s;
        }

        float shapes(vec3 p) const {
            const vec3 w = warp(p);
            const Column c = column(w.x, w.z);
            bool inside = false;
            const size_t cell = shapeCell(w, inside);
            const float island = std::min(std::min(c.top - w.y, w.y - c.under), c.edge);
            const float solid = std::max(std::max(island, blobsAt(w, cell, inside)), ringsAt(w));
            return std::min(solid, holesAt(w, cell, inside));
        }
        float density(vec3 p, float shortest) const {
            evaluations()++;
            return shapes(p) + noise(p, shortest);
        }
        vec3 normal(vec3 p, float shortest) const {   // outward
            const float e = 0.002f;
            const vec3 g(density(p + vec3(e, 0, 0), shortest) - density(p - vec3(e, 0, 0), shortest),
                         density(p + vec3(0, e, 0), shortest) - density(p - vec3(0, e, 0), shortest),
                         density(p + vec3(0, 0, e), shortest) - density(p - vec3(0, 0, e), shortest));
            const float l = glm::length(g);
            return l > 0.0f ? -g / l : vec3(0.0f, 1.0f, 0.0f);
        }

        // The rock's strata: four rocks in wobbling beds, each its own shade, mottled.
        std::pair<int, float> rockColour(vec3 p, bool mottled) const {
            const float u = p.y / 0.09f + 1.2f * perlin(p.x / 1.1f, p.y / 0.6f, p.z / 1.1f, seed + 31u);
            const uint32_t k = hash(int(std::floor(u)), 0, 0, seed + 41u);
            static constexpr int ROCKS[8] = {LIMESTONE, LIMESTONE, SANDSTONE, SANDSTONE, OCHRE, LIMESTONE, BASALT, SANDSTONE};
            const int family = ROCKS[k & 7u];
            float shade = 0.35f + 0.3f * float((k >> 8) & 255u) / 255.0f;
            if (mottled) shade += 0.12f * perlin(p.x / 0.03f, p.y / 0.03f, p.z / 0.03f, seed + 57u);
            return {family, shade};
        }

        // ---- Building ----

        void build(unsigned threads) {
            Rng g{seed * 2654435761u + 1u};
            shapesFrom(g);
            indexShapes();

            // Every column's surfaces, on a 2 cm grid, scanned from the top on `threads` threads.
            struct Hit { vec3 p, n; };
            const float step = 0.02f;
            const int side = int(5.4f / step);
            std::vector<std::vector<Hit>> rows(size_t(side) * side);
            std::atomic<int> nextRow{0};
            auto scanRows = [&] {
                for (int z; (z = nextRow++) < side;)
                    for (int x = 0; x < side; x++)
                        for (const vec3& p : surfaces(-2.7f + (float(x) + 0.5f) * step, -2.7f + (float(z) + 0.5f) * step))
                            rows[size_t(x + side * z)].push_back({p, normal(p, 0.015f)});
            };
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < std::max(1u, threads); t++) pool.emplace_back(scanRows);
            for (std::thread& t : pool) t.join();

            prims.clear();
            std::vector<vec3> treeSites, bushSites;
            auto clear = [](const std::vector<vec3>& sites, vec3 p, float gap) {
                for (const vec3& s : sites) if (glm::length(s - p) < gap) return false;
                return true;
            };
            for (const auto& hits : rows)
                for (const Hit& h : hits) {
                    if (h.n.y > 0.5f) ground(g, h.p, h.n, step, treeSites, bushSites, clear);
                    else if (h.n.y < -0.3f) ceiling(g, h.p, h.n);
                    else if (g.next() < 0.01f) crystals(g, h.p, h.n);
                }
            for (const vec3& s : treeSites) tree(g, s - vec3(0.0f, 0.06f, 0.0f), g.range(0.3f, 0.5f), g.range(0.025f, 0.04f), g.next() < 0.5f ? 6 : 5, 12);
            for (const vec3& s : bushSites) tree(g, s - vec3(0.0f, 0.02f, 0.0f), g.range(0.06f, 0.11f), 0.008f, 4, 16);

            low = vec3(-2.8f, -2.4f, -2.8f);
            high = vec3(2.8f, 2.8f, 2.8f);
            for (const Prim& p : prims) {
                vec3 lo, hi;
                p.box(0.0f, lo, hi);
                low = glm::min(low, lo - vec3(0.01f));
                high = glm::max(high, hi + vec3(0.01f));
            }
            indexPrims();
        }

        // The tops of solid runs (air above, rock below) down a column: where things stand.
        // And the bottoms of runs (rock above, air below): where things hang.
        std::vector<vec3> surfaces(float x, float z) const {
            std::vector<vec3> out;
            const float shortest = 0.015f, s = slope(shortest);
            float y = 2.8f, d = density(vec3(x, y, z), shortest);
            for (int i = 0; i < 2000 && y > -2.4f; i++) {
                const float ny = y - std::max(std::abs(d) / s, 0.0015f);
                const float nd = density(vec3(x, ny, z), shortest);
                if ((d > 0.0f) != (nd > 0.0f)) {
                    float a = y, b = ny, da = d;
                    for (int k = 0; k < 8; k++) {
                        const float m = 0.5f * (a + b), dm = density(vec3(x, m, z), shortest);
                        if ((dm > 0.0f) == (da > 0.0f)) { a = m; da = dm; } else b = m;
                    }
                    out.push_back(vec3(x, 0.5f * (a + b), z));
                }
                y = ny;
                d = nd;
            }
            return out;
        }

        void shapesFrom(Rng& g) {
            blobs.clear();
            holes.clear();
            rings.clear();
            auto onDisc = [&](float radius) {
                for (;;) {
                    const float x = g.range(-radius, radius), z = g.range(-radius, radius);
                    if (x * x + z * z <= radius * radius) return std::pair<float, float>{x, z};
                }
            };
            for (int i = 0; i < 20; i++) {   // fused to the top: lumps and overhangs
                const auto [x, z] = onDisc(1.8f);
                blobs.push_back({vec3(x, column(x, z).top + g.range(-0.1f, 0.25f), z), g.range(0.15f, 0.42f)});
            }
            for (int i = 0; i < 12; i++) {   // floating, with satellites
                const auto [x, z] = onDisc(1.9f);
                const Sphere s{vec3(x, g.range(0.6f, 1.8f), z), g.range(0.12f, 0.36f)};
                blobs.push_back(s);
                for (int k = int(g.range(0.0f, 3.0f)); k > 0; k--)
                    blobs.push_back({s.c + glm::normalize(g.inBall() + vec3(0.0f, 0.001f, 0.0f)) * s.r * 0.9f, s.r * g.range(0.35f, 0.65f)});
            }
            for (int i = 0; i < 10; i++) {   // hanging under it
                const auto [x, z] = onDisc(1.4f);
                blobs.push_back({vec3(x, column(x, z).under - g.range(-0.05f, 0.2f), z), g.range(0.15f, 0.4f)});
            }
            for (int i = 0; i < 12; i++) {   // bulging from its edge
                const float a = g.range(0.0f, 6.2832f), r = g.range(1.7f, 2.05f);
                blobs.push_back({vec3(r * std::cos(a), g.range(-0.5f, 0.15f), r * std::sin(a)), g.range(0.18f, 0.38f)});
            }
            for (int i = 0; i < 16; i++) {   // holes through it all
                const auto [x, z] = onDisc(2.0f);
                holes.push_back({vec3(x, g.range(-0.7f, 0.5f), z), g.range(0.08f, 0.3f)});
            }
            auto ring = [&](vec3 c, vec3 n, float radius, float thick) {
                n = glm::normalize(n);
                const vec3 u = glm::normalize(glm::cross(n, std::abs(n.y) < 0.9f ? vec3(0, 1, 0) : vec3(1, 0, 0)));
                rings.push_back({c, u, glm::cross(n, u), n, radius, thick});
            };
            ring(vec3(0.3f, column(0.3f, -0.35f).top - 0.1f, -0.35f), vec3(-0.39f, 0.0f, 0.92f), 0.65f, 0.13f);   // an arch
            ring(vec3(-0.7f, 1.35f, 0.6f), vec3(0.4f, 0.8f, 0.3f), 0.38f, 0.06f);                                // tilted, floating
            ring(vec3(1.6f, -0.45f, -1.0f), vec3(0.8f, 0.2f, 0.5f), 0.42f, 0.09f);                               // through the edge
        }

        void indexShapes() {
            shapeLow = vec3(-3.4f, -2.8f, -3.4f);
            shapeDims = ivec3(glm::ceil(vec3(6.8f, 5.8f, 6.8f) / SHAPE_CELL));
            const size_t n = size_t(shapeDims.x) * shapeDims.y * shapeDims.z;
            blobCells.assign(n, {});
            holeCells.assign(n, {});
            for (int z = 0; z < shapeDims.z; z++)
                for (int y = 0; y < shapeDims.y; y++)
                    for (int x = 0; x < shapeDims.x; x++) {
                        const vec3 lo = shapeLow + vec3(x, y, z) * SHAPE_CELL, hi = lo + vec3(SHAPE_CELL);
                        const size_t k = size_t(x + shapeDims.x * (y + shapeDims.y * z));
                        auto reaches = [&](const Sphere& s) { return glm::length(glm::clamp(s.c, lo, hi) - s.c) <= s.r + FAR; };
                        for (size_t i = 0; i < blobs.size(); i++) if (reaches(blobs[i])) blobCells[k].push_back(uint16_t(i));
                        for (size_t i = 0; i < holes.size(); i++) if (reaches(holes[i])) holeCells[k].push_back(uint16_t(i));
                    }
        }

        void indexPrims() {
            primLow = low;
            primDims = glm::max(ivec3(1), ivec3(glm::ceil((high - low) / PRIM_CELL)));
            primCells.assign(size_t(primDims.x) * primDims.y * primDims.z, {});
            for (uint32_t i = 0; i < uint32_t(prims.size()); i++) {
                vec3 lo, hi;
                prims[i].box(0.004f, lo, hi);   // up to 4 mm voxels: coarser ones re-check their boxes
                const ivec3 a = glm::clamp(ivec3(glm::floor((lo - primLow) / PRIM_CELL)), ivec3(0), primDims - 1);
                const ivec3 b = glm::clamp(ivec3(glm::floor((hi - primLow) / PRIM_CELL)), ivec3(0), primDims - 1);
                for (int z = a.z; z <= b.z; z++)
                    for (int y = a.y; y <= b.y; y++)
                        for (int x = a.x; x <= b.x; x++) primCells[size_t(x + primDims.x * (y + primDims.y * z))].push_back(i);
            }
        }
        // The prims whose boxes can meet [lo, hi], each once.
        void primsIn(vec3 lo, vec3 hi, std::vector<uint32_t>& out) const {
            out.clear();
            const ivec3 a = glm::clamp(ivec3(glm::floor((lo - primLow) / PRIM_CELL)) - 1, ivec3(0), primDims - 1);
            const ivec3 b = glm::clamp(ivec3(glm::floor((hi - primLow) / PRIM_CELL)) + 1, ivec3(0), primDims - 1);
            for (int z = a.z; z <= b.z; z++)
                for (int y = a.y; y <= b.y; y++)
                    for (int x = a.x; x <= b.x; x++) {
                        const auto& c = primCells[size_t(x + primDims.x * (y + primDims.y * z))];
                        out.insert(out.end(), c.begin(), c.end());
                    }
            std::sort(out.begin(), out.end());
            out.erase(std::unique(out.begin(), out.end()), out.end());
        }

        void capsule(vec3 a, vec3 b, float ra, float rb, int family, float shadeA, float shadeB) {
            Prim p;
            p.kind = Prim::CAPSULE;
            p.family = uint8_t(family);
            p.a = a; p.b = b; p.ra = ra; p.rb = rb; p.shadeA = shadeA; p.shadeB = shadeB;
            prims.push_back(p);
        }
        void leaf(vec3 c, vec3 n, vec3 axis, float length, float width, int family, float shade) {
            Prim p;
            p.kind = Prim::LEAF;
            p.family = uint8_t(family);
            p.a = c; p.b = glm::normalize(n);
            p.axis = glm::normalize(axis - p.b * glm::dot(axis, p.b) + vec3(1e-4f, 0.0f, 0.0f));
            p.ra = length; p.rb = width; p.shadeA = p.shadeB = shade;
            prims.push_back(p);
        }

        // What stands on a surface facing up, around p (one 2 cm column's worth).
        template <typename Clear>
        void ground(Rng& g, vec3 p, vec3 n, float step, std::vector<vec3>& trees, std::vector<vec3>& bushes, Clear clear) {
            const float meadow = perlin(p.x / 0.5f, p.y / 0.5f, p.z / 0.5f, seed + 61u) + 0.4f * perlin(p.x / 0.12f, p.y / 0.12f, p.z / 0.12f, seed + 67u);
            auto onSurface = [&](float dx, float dz, float sink) {   // a point of the surface's tangent plane, sunk
                return vec3(p.x + dx, p.y - (n.x * dx + n.z * dz) / n.y, p.z + dz) - n * sink;
            };
            if (n.y > 0.85f && g.next() < 0.0009f && clear(trees, p, 0.7f)) trees.push_back(p);
            if (n.y > 0.75f && g.next() < 0.004f && clear(bushes, p, 0.25f) && clear(trees, p, 0.3f)) bushes.push_back(p);
            if (meadow > -0.35f) {
                const int blades = meadow > 0.0f ? 9 : 5;
                for (int i = 0; i < blades; i++) blade(g, onSurface(g.range(-0.5f, 0.5f) * step, g.range(-0.5f, 0.5f) * step, 0.005f), n,
                                                       std::clamp(meadow + 0.45f, 0.2f, 1.0f));
                if (g.next() < 0.012f) flower(g, onSurface(0.0f, 0.0f, 0.005f), n);
            } else {
                if (g.next() < 0.35f) pebble(g, onSurface(g.range(-0.5f, 0.5f) * step, g.range(-0.5f, 0.5f) * step, 0.0f));
                if (g.next() < 0.03f) mushrooms(g, onSurface(0.0f, 0.0f, 0.004f), n);
                if (g.next() < 0.004f) crystals(g, p, n);
            }
        }
        void ceiling(Rng& g, vec3 p, vec3 n) {
            if (g.next() < 0.05f) vine(g, p - n * 0.006f);
            if (g.next() < 0.006f) crystals(g, p, n);
        }

        void blade(Rng& g, vec3 root, vec3 n, float lush) {
            const float h = (0.04f + 0.11f * lush) * g.range(0.6f, 1.3f);
            const float yaw = g.range(0.0f, 6.2832f);
            const vec3 up = glm::normalize(vec3(0.0f, 1.0f, 0.0f) + 0.35f * n);
            const vec3 lean(std::cos(yaw), 0.0f, std::sin(yaw));
            const float bend = g.range(0.1f, 0.6f);
            const float tone = g.range(-0.14f, 0.14f);
            const float width = g.range(0.0011f, 0.0017f);
            auto at = [&](float t) { return root + up * (h * t) + lean * (bend * h * t * t); };
            constexpr int PIECES = 4;
            for (int i = 0; i < PIECES; i++) {
                const float t0 = float(i) / PIECES, t1 = float(i + 1) / PIECES;
                capsule(at(t0), at(t1), width * (1.0f - 0.75f * t0), width * (1.0f - 0.75f * t1), GRASS,
                        0.22f + tone + 0.55f * t0, 0.22f + tone + 0.55f * t1);
            }
        }
        void flower(Rng& g, vec3 root, vec3 n) {
            const float h = g.range(0.08f, 0.24f);
            const vec3 lean = glm::normalize(vec3(g.range(-0.3f, 0.3f), 1.0f, g.range(-0.3f, 0.3f)) + 0.2f * n);
            const vec3 head = root + lean * h;
            capsule(root, root + lean * (0.5f * h) + vec3(g.range(-0.01f, 0.01f), 0.0f, g.range(-0.01f, 0.01f)), 0.0013f, 0.0011f, GRASS, 0.3f, 0.35f);
            capsule(prims.back().b, head, 0.0011f, 0.0009f, GRASS, 0.35f, 0.4f);
            static constexpr int PETALS[4] = {PETAL_RED, PETAL_YELLOW, PETAL_BLUE, PALE};
            const int family = PETALS[int(g.range(0.0f, 3.999f))];
            const float size = g.range(0.007f, 0.013f);
            const vec3 face = glm::normalize(lean + vec3(0.0f, 0.6f, 0.0f));
            const vec3 side = glm::normalize(glm::cross(face, std::abs(face.y) < 0.9f ? vec3(0, 1, 0) : vec3(1, 0, 0)));
            const vec3 other = glm::cross(face, side);
            const int count = int(g.range(5.0f, 8.0f));
            const float phase = g.range(0.0f, 6.2832f), shade = g.range(0.45f, 0.7f);
            for (int i = 0; i < count; i++) {
                const float a = phase + 6.2832f * float(i) / float(count);
                const vec3 out = std::cos(a) * side + std::sin(a) * other;
                leaf(head + out * size, glm::normalize(face - 0.35f * out), out, size, size * 0.45f, family, shade);
            }
            capsule(head, head, 0.0035f, 0.0035f, family == PETAL_YELLOW ? OCHRE : PETAL_YELLOW, 0.5f, 0.5f);
        }
        void pebble(Rng& g, vec3 at) {
            const float r = g.range(0.003f, 0.013f);
            static constexpr int STONES[4] = {LIMESTONE, BASALT, SANDSTONE, PALE};
            capsule(at, at + g.inBall() * r * 0.8f, r, r * g.range(0.6f, 1.0f), STONES[int(g.range(0.0f, 3.999f))], g.range(0.3f, 0.7f), g.range(0.3f, 0.7f));
        }
        void mushrooms(Rng& g, vec3 at, vec3 n) {
            const int count = int(g.range(2.0f, 7.0f));
            for (int i = 0; i < count; i++) {
                const vec3 root = at + vec3(g.range(-0.03f, 0.03f), 0.0f, g.range(-0.03f, 0.03f));
                const float stem = g.range(0.015f, 0.06f), r = stem * g.range(0.1f, 0.16f);
                const vec3 up = glm::normalize(vec3(g.range(-0.25f, 0.25f), 1.0f, g.range(-0.25f, 0.25f)) + 0.3f * n);
                const vec3 top = root + up * stem;
                capsule(root - up * 0.005f, top, r * 1.2f, r, PALE, 0.5f, 0.6f);
                Prim c;
                c.kind = Prim::CAP;
                c.family = uint8_t(g.next() < 0.7f ? CAP_RED : OCHRE);
                c.a = top - up * (stem * 0.08f);
                c.b = up;
                c.ra = stem * g.range(0.45f, 0.75f);
                c.rb = c.ra * g.range(0.45f, 0.8f);
                c.shadeA = c.shadeB = g.range(0.4f, 0.65f);
                prims.push_back(c);
            }
        }
        void crystals(Rng& g, vec3 at, vec3 n) {
            const int count = int(g.range(4.0f, 10.0f));
            const float scale = g.range(0.6f, 1.6f);
            for (int i = 0; i < count; i++) {
                Prim c;
                c.kind = Prim::PRISM;
                c.family = CRYSTAL;
                const vec3 dir = glm::normalize(n + 0.55f * g.inBall());
                const float length = scale * g.range(0.025f, 0.11f);
                c.a = at - n * 0.012f + g.inBall() * 0.015f;
                c.b = c.a + dir * length;
                c.ra = length * g.range(0.12f, 0.2f);
                c.axis = glm::normalize(glm::cross(dir, g.inBall() + vec3(0.0f, 0.0f, 0.01f)));
                c.shadeA = g.range(0.3f, 0.55f);
                c.shadeB = g.range(0.7f, 0.95f);
                prims.push_back(c);
            }
        }
        void vine(Rng& g, vec3 from) {
            const int pieces = int(g.range(4.0f, 24.0f));
            vec3 at = from, d(0.0f, -1.0f, 0.0f);
            const float tone = g.range(-0.08f, 0.08f);
            for (int i = 0; i < pieces; i++) {
                const vec3 next = at + d * 0.025f;
                capsule(at, next, 0.0014f, 0.0012f, LEAF, 0.22f + tone, 0.25f + tone);
                if (i % 2 == 1) {
                    const vec3 out = glm::normalize(vec3(g.range(-1.0f, 1.0f), g.range(-0.2f, 0.2f), g.range(-1.0f, 1.0f)) + vec3(0.001f, 0.0f, 0.0f));
                    const float size = g.range(0.007f, 0.013f);
                    leaf(next + out * size, glm::normalize(vec3(0.0f, 1.0f, 0.0f) + 0.6f * out), out, size, size * 0.5f, LEAF, 0.45f + tone);
                }
                at = next;
                d = glm::normalize(d + vec3(g.range(-0.3f, 0.3f), -0.15f, g.range(-0.3f, 0.3f)));
            }
        }

        // A trunk that splits two or three ways, `depth` times, each limb shorter and thinner, leaves at the
        // ends.
        void tree(Rng& g, vec3 root, float length, float radius, int depth, int leavesAtEnds) {
            limb(g, root, vec3(0.0f, 1.0f, 0.0f), length, radius, 0, depth, leavesAtEnds);
        }
        void limb(Rng& g, vec3 from, vec3 dir, float length, float radius, int level, int depth, int leavesAtEnds) {
            constexpr int PIECES = 3;
            vec3 at = from, d = dir;
            const float tone = g.range(-0.05f, 0.05f);
            for (int s = 0; s < PIECES; s++) {
                const vec3 next = at + d * (length / PIECES);
                const float r0 = radius * (1.0f - 0.25f * float(s) / PIECES), r1 = radius * (1.0f - 0.25f * float(s + 1) / PIECES);
                capsule(at, next, r0, r1, BARK, 0.45f + tone, 0.5f + tone);
                at = next;
                d = glm::normalize(d + vec3(g.range(-0.22f, 0.22f), 0.1f, g.range(-0.22f, 0.22f)));
            }
            if (level >= depth - 1) {
                const int count = level == depth ? leavesAtEnds : leavesAtEnds / 3;
                const float size = radius < 0.004f ? 0.75f : 1.0f;
                for (int i = 0; i < count; i++) {
                    const vec3 c = glm::mix(from, at, g.range(0.3f, 1.0f)) + vec3(g.range(-0.025f, 0.025f), g.range(-0.015f, 0.025f), g.range(-0.025f, 0.025f)) * size;
                    const float l = g.range(0.016f, 0.026f) * size;
                    leaf(c, vec3(g.range(-0.8f, 0.8f), 1.0f, g.range(-0.8f, 0.8f)), g.inBall() + vec3(0.0f, 0.0f, 0.01f), l, l * g.range(0.38f, 0.5f), LEAF, g.range(0.3f, 0.7f));
                }
            }
            if (level == depth) return;
            const vec3 side = glm::normalize(glm::cross(d, std::abs(d.y) < 0.9f ? vec3(0.0f, 1.0f, 0.0f) : vec3(1.0f, 0.0f, 0.0f)));
            const vec3 other = glm::cross(d, side);
            const int n = level == 0 ? 3 : (g.next() < 0.4f ? 3 : 2);
            const float phase = g.range(0.0f, 6.2832f);
            for (int i = 0; i < n; i++) {
                const float tilt = g.range(0.4f, 0.75f), around = phase + 6.2832f * float(i) / float(n) + g.range(-0.3f, 0.3f);
                const vec3 child = glm::normalize(std::cos(tilt) * d + std::sin(tilt) * (std::cos(around) * side + std::sin(around) * other));
                limb(g, at, child, length * g.range(0.66f, 0.78f), std::max(radius * 0.64f, 0.0012f), level + 1, depth, leavesAtEnds);
            }
        }
    };

    // ---- The generator ----------------------------------------------------------------------------

    struct World {
        std::shared_ptr<const Diorama> diorama;
        float    voxel = 0.001f;              // the finest voxel, metres
        uint32_t resolution = 1024;           // a block's voxels across at full detail
        vec3     origin{0.0f};                // the grid's corner
        float cell() const { return voxel * float(resolution); }
    };

    // What a block holds, beside its table: its solid voxels, for the stats.
    struct Made {
        projv::DataBlock data;
        uint64_t voxels = 0;
        uint64_t evaluations = 0;   // of the density
    };

    // Draws prim `p` into the 16^3 `cells` whose first voxel's corner is `bCorner`, where they are empty.
    // `global` is that first voxel's index in the world (for the per-voxel jitter).
    template <typename VoxelSlot>
    inline uint64_t stampPrim(const Prim& p, vec3 bCorner, float vox, uint8_t lod, ivec3 global,
                              projv::utils::TileBlockCells& cells, VoxelSlot&& voxelSlot) {
        vec3 plo, phi;
        p.box(vox, plo, phi);
        const ivec3 v0 = glm::clamp(ivec3(glm::floor((plo - bCorner) / vox - 0.5f)), ivec3(0), ivec3(15));
        const ivec3 v1 = glm::clamp(ivec3(glm::ceil((phi - bCorner) / vox - 0.5f)), ivec3(0), ivec3(15));
        if (glm::any(glm::greaterThan(v0, v1))) return 0;
        uint64_t drawn = 0;
        auto each = [&](auto&& test) {
            for (int z = v0.z; z <= v1.z; z++)
                for (int y = v0.y; y <= v1.y; y++)
                    for (int x = v0.x; x <= v1.x; x++) {
                        uint16_t& c = cells[size_t(x + 16 * (y + 16 * z))];
                        if (c) continue;
                        const vec3 q = bCorner + (vec3(float(x), float(y), float(z)) + vec3(0.5f)) * vox;
                        int family = p.family;
                        float shade = 0.5f;
                        if (!test(q, family, shade)) continue;
                        c = uint16_t(voxelSlot(family, shade, global + ivec3(x, y, z)) + 1);
                        drawn++;
                    }
        };
        // At full detail nothing is thinner than a line of voxels; coarser, what is thinner than half a voxel
        // is left out (its volume would be many times its own).
        const float least = lod == 0 ? 0.72f * vox : 0.0f;
        switch (p.kind) {
            case Prim::CAPSULE: {
                const vec3 ab = p.b - p.a;
                const float len2 = std::max(glm::dot(ab, ab), 1e-12f);
                each([&](vec3 q, int&, float& shade) {
                    const float t = std::clamp(glm::dot(q - p.a, ab) / len2, 0.0f, 1.0f);
                    const vec3 e = q - (p.a + ab * t);
                    const float r = std::max(p.ra + (p.rb - p.ra) * t, least);
                    if (r < 0.5f * vox || glm::dot(e, e) > r * r) return false;
                    shade = p.shadeA + (p.shadeB - p.shadeA) * t;
                    return true;
                });
                break;
            }
            case Prim::LEAF: {
                if (lod > 0 && p.ra < 1.5f * vox) break;
                const vec3 across = glm::cross(p.b, p.axis);
                const float half = std::max(0.6f * vox, 0.0006f);
                const float la = p.ra + 0.5f * vox, lb = p.rb + 0.5f * vox;
                each([&](vec3 q, int&, float& shade) {
                    q -= p.a;
                    if (std::abs(glm::dot(q, p.b)) > half) return false;
                    const float u = glm::dot(q, p.axis) / la, v = glm::dot(q, across) / lb;
                    const float width = 1.0f - 0.35f * std::max(u, 0.0f);   // pointed at the tip
                    if (u * u + (v / width) * (v / width) > 1.0f) return false;
                    shade = p.shadeA + (std::abs(v) < 0.12f ? -0.12f : 0.0f) + 0.08f * u;   // the midrib darker
                    return true;
                });
                break;
            }
            case Prim::CAP: {
                if (lod > 0 && p.ra < 1.5f * vox) break;
                const float ra = p.ra + 0.3f * vox, rb = p.rb + 0.3f * vox;
                each([&](vec3 q, int& family, float& shade) {
                    q -= p.a;
                    const float h = glm::dot(q, p.b);
                    if (h < 0.0f) return false;
                    const vec3 flat = q - p.b * h;
                    if (glm::dot(flat, flat) / (ra * ra) + (h * h) / (rb * rb) > 1.0f) return false;
                    const ivec3 spot = ivec3(glm::floor((q + vec3(1.0f)) / std::max(0.006f, 1.5f * vox)));
                    if (h > 0.25f * rb && (hash(spot.x, spot.y, spot.z, 0xca9u) % 7u) == 0u) { family = PALE; shade = 0.7f; }
                    else shade = p.shadeA + 0.2f * h / rb;
                    return true;
                });
                break;
            }
            case Prim::PRISM: {
                const vec3 ab = p.b - p.a;
                const float len2 = std::max(glm::dot(ab, ab), 1e-12f);
                const vec3 dir = ab / std::sqrt(len2);
                const vec3 s1 = p.axis, s2 = glm::cross(dir, p.axis);
                each([&](vec3 q, int&, float& shade) {
                    const float t = glm::dot(q - p.a, ab) / len2;
                    if (t < 0.0f || t > 1.0f) return false;
                    const vec3 e = q - (p.a + ab * t);
                    const float u = std::abs(glm::dot(e, s1)), v = std::abs(glm::dot(e, s2));
                    const float r = std::max(p.ra * std::min(1.0f, (1.0f - t) / 0.25f), least);
                    if (std::max(u * 0.866f + v * 0.5f, v) > r) return false;
                    shade = p.shadeA + (p.shadeB - p.shadeA) * t;
                    return true;
                });
                break;
            }
        }
        return drawn;
    }

    // The block of `cell` at `lod`, as a tile table of resolutionAtLOD(resolution, lod).
    inline Made makeBlock(const World& w, ivec3 cell, uint8_t lod) {
        const Diorama& d = *w.diorama;
        const uint32_t res = projv::resolutionAtLOD(w.resolution, lod);
        const float vox = w.voxel * float(w.resolution / res);
        const vec3 corner = w.origin + vec3(cell) * w.cell();
        const float brick = 4.0f * vox;
        // The lattice of brick corners holds the octaves of four bricks and longer, trilinear between
        // corners; each voxel of a brick the surface crosses adds the shorter ones down to two voxels.
        // A brick whose corners are further from zero than those can reach is whole or empty.
        const float shortest = 4.0f * brick;
        const float smallest = 2.0f * vox;
        const float slope = d.slope(shortest);
        const float fineReach = d.fineReach(shortest, smallest);
        const float jitter = 0.1f / float(1u << lod);
        const bool mottled = 0.03f >= shortest;
        auto voxelSlot = [&](int family, float shade, ivec3 v) {
            const float j = (float(hash(v.x, v.y, v.z, 0x5eedu + uint32_t(lod)) & 1023u) / 1023.0f - 0.5f) * 2.0f * jitter;
            return slotOf(family, shade + j);
        };
        auto solidSlot = [&](vec3 p) {
            const auto [family, shade] = d.rockColour(p, false);
            return slotOf(family, shade);
        };

        projv::utils::TileTableBuilder builder(res);
        const int region = int(std::min(res, 64u));          // voxels a region spans
        const int blockSpan = int(std::min(res, 16u));       // voxels a block spans
        const int regions = int(res) / region;
        const int lattice = region / 4 + 1;                  // brick corners a region's lattice has a side
        std::vector<float> cache(size_t(lattice) * lattice * lattice);
        const float unknown = std::numeric_limits<float>::quiet_NaN();
        uint64_t voxels = 0;
        const uint64_t evaluated = evaluations();

        // The primitives each 16^3 block of the table crosses (none below 16^3 a table).
        const int tableBlocks = int(res) / 16;
        const int blocksPerRegion = std::max(1, region / 16);
        std::vector<std::pair<uint32_t, uint32_t>> binned;   // (table block, prim)
        std::vector<uint8_t> regionHasPrims(size_t(regions) * regions * regions, 0);
        auto blockKey = [&](ivec3 b) { return uint32_t(b.x + tableBlocks * (b.y + tableBlocks * b.z)); };
        if (tableBlocks > 0) {
            const vec3 lo = corner, hi = corner + vec3(float(res) * vox);
            const float span = 16.0f * vox;
            std::vector<uint32_t> nearby;
            d.primsIn(lo - vec3(vox), hi + vec3(vox), nearby);
            for (uint32_t i : nearby) {
                vec3 plo, phi;
                d.prims[i].box(vox, plo, phi);
                if (glm::any(glm::lessThan(phi, lo)) || glm::any(glm::greaterThan(plo, hi))) continue;
                const ivec3 b0 = glm::clamp(ivec3(glm::floor((plo - corner) / span)), ivec3(0), ivec3(tableBlocks - 1));
                const ivec3 b1 = glm::clamp(ivec3(glm::floor((phi - corner) / span)), ivec3(0), ivec3(tableBlocks - 1));
                for (int z = b0.z; z <= b1.z; z++)
                    for (int y = b0.y; y <= b1.y; y++)
                        for (int x = b0.x; x <= b1.x; x++) {
                            binned.push_back({blockKey(ivec3(x, y, z)), i});
                            const ivec3 r = ivec3(x, y, z) / blocksPerRegion;
                            regionHasPrims[size_t(r.x + regions * (r.y + regions * r.z))] = 1;
                        }
            }
            std::sort(binned.begin(), binned.end());
        }

        projv::utils::TileBlockCells cells;
        // Draws the primitives of table block `block` into `cells` where they are empty.
        auto stamp = [&](ivec3 block) {
            if (tableBlocks == 0) return false;
            const uint32_t key = blockKey(block);
            auto it = std::lower_bound(binned.begin(), binned.end(), std::pair<uint32_t, uint32_t>{key, 0u});
            const vec3 bCorner = corner + vec3(block * 16) * vox;
            const ivec3 global = cell * int(res) + block * 16;
            uint64_t drawn = 0;
            for (; it != binned.end() && it->first == key; ++it)
                drawn += stampPrim(d.prims[it->second], bCorner, vox, lod, global, cells, voxelSlot);
            voxels += drawn;
            return drawn > 0;
        };

        static const std::array<float, 4> weight = {0.125f, 0.375f, 0.625f, 0.875f};

        for (int rz = 0; rz < regions; rz++)
            for (int ry = 0; ry < regions; ry++)
                for (int rx = 0; rx < regions; rx++) {
                    const ivec3 r(rx, ry, rz);
                    const bool primsHere = regionHasPrims[size_t(rx + regions * (ry + regions * rz))] != 0;
                    const vec3 rCorner = corner + vec3(r * region) * vox;
                    const float rHalf = 0.5f * float(region) * vox;
                    auto densityIn = [&](ivec3 v) { return d.density(rCorner + vec3(v) * vox, shortest); };
                    const float rd = densityIn(ivec3(region / 2));
                    const float rReach = slope * rHalf * 1.7321f + fineReach;
                    const bool regionEmpty = rd < -rReach, regionSolid = rd > rReach;
                    if (regionEmpty && !primsHere) continue;
                    std::fill(cache.begin(), cache.end(), unknown);
                    auto latticeAt = [&](ivec3 q) {   // q: brick corner in the region
                        float& c = cache[size_t(q.x) + size_t(lattice) * (size_t(q.y) + size_t(lattice) * size_t(q.z))];
                        if (std::isnan(c)) c = densityIn(q * 4);
                        return c;
                    };
                    const int blocks = region / blockSpan;
                    for (int bz = 0; bz < blocks; bz++)
                        for (int by = 0; by < blocks; by++)
                            for (int bx = 0; bx < blocks; bx++) {
                                const ivec3 b(bx, by, bz);
                                const ivec3 block = (r * region) / 16 + b;   // in the table's 16^3 blocks
                                const vec3 bCorner = rCorner + vec3(b * blockSpan) * vox;
                                const float bHalf = 0.5f * float(blockSpan) * vox;
                                const vec3 bCentre = bCorner + vec3(bHalf);
                                auto solidWhole = [&] {
                                    builder.addSolid(block, solidSlot(bCentre));
                                    voxels += uint64_t(blockSpan) * blockSpan * blockSpan;
                                };
                                auto emptyWhole = [&] {   // only what is drawn into it
                                    if (!primsHere) return;
                                    cells.fill(0);
                                    if (stamp(block)) builder.add(block, cells);
                                };
                                if (regionSolid) { solidWhole(); continue; }
                                if (regionEmpty) { emptyWhole(); continue; }
                                const float bd = densityIn(b * blockSpan + ivec3(blockSpan / 2));
                                const float bReach = slope * bHalf * 1.7321f + fineReach;
                                if (bd < -bReach) { emptyWhole(); continue; }
                                if (bd > bReach) { solidWhole(); continue; }
                                cells.fill(0);
                                bool any = false;
                                // Whole bricks are buried (their neighbours share their corners, all solid): the
                                // block's colour, one byte a brick. Only the bricks the surface crosses have a
                                // colour a voxel.
                                int buriedSlot = -1;
                                auto fillWhole = [&](ivec3 inBlock) {   // four cells a store
                                    if (buriedSlot < 0) buriedSlot = solidSlot(bCentre);
                                    const uint64_t one = uint64_t(buriedSlot) + 1u;
                                    const uint64_t row = one | one << 16 | one << 32 | one << 48;
                                    for (int z = 0; z < 4; z++)
                                        for (int y = 0; y < 4; y++)
                                            std::memcpy(&cells[size_t(inBlock.x + 16 * (inBlock.y + y + 16 * (inBlock.z + z)))], &row, 8);
                                    voxels += 64;
                                    any = true;
                                };
                                auto doBrick = [&](ivec3 k) {   // brick k of the block
                                    const ivec3 q = b * (blockSpan / 4) + k;   // brick in the region
                                    const ivec3 inBlock = k * 4;
                                    const vec3 kCentre = rCorner + (vec3(q) + vec3(0.5f)) * brick;
                                    if (blockSpan == 16) {   // decided from its centre when it can be
                                        const float kd = densityIn(q * 4 + ivec3(2));
                                        const float kReach = slope * 0.5f * brick * 1.7321f + fineReach;
                                        if (kd < -kReach) return;
                                        if (kd > kReach) { fillWhole(inBlock); return; }
                                    }
                                    float c[8];
                                    float lo = std::numeric_limits<float>::max(), hi = std::numeric_limits<float>::lowest();
                                    for (int i = 0; i < 8; i++) {
                                        c[i] = latticeAt(q + ivec3(i & 1, (i >> 1) & 1, (i >> 2) & 1));
                                        lo = std::min(lo, c[i]);
                                        hi = std::max(hi, c[i]);
                                    }
                                    if (hi <= -fineReach) return;
                                    if (lo > fineReach) { fillWhole(inBlock); return; }
                                    // Its colour by which way it faces: soil facing up, moss in patches facing
                                    // partly up, else the rock's stratum.
                                    const float dy = (c[2] + c[3] + c[6] + c[7]) - (c[0] + c[1] + c[4] + c[5]);
                                    const float dx = (c[1] + c[3] + c[5] + c[7]) - (c[0] + c[2] + c[4] + c[6]);
                                    const float dz = (c[4] + c[5] + c[6] + c[7]) - (c[0] + c[1] + c[2] + c[3]);
                                    const float length = std::sqrt(dx * dx + dy * dy + dz * dz);
                                    const float up = length > 0.0f ? -dy / length : 0.0f;
                                    int family;
                                    float shade;
                                    float detail = 1.0f;   // soil crumbly, rock pitted
                                    if (up > 0.5f) {
                                        family = SOIL;
                                        shade = 0.45f + (mottled ? 0.1f * perlin(kCentre.x / 0.02f, kCentre.y / 0.02f, kCentre.z / 0.02f, d.seed + 59u) : 0.0f);
                                        detail = 0.35f;
                                    } else if (up > 0.15f && perlin(kCentre.x / 0.12f, kCentre.y / 0.12f, kCentre.z / 0.12f, d.seed + 73u) > 0.05f) {
                                        family = MOSS;
                                        shade = 0.45f + (mottled ? 0.15f * perlin(kCentre.x / 0.01f, kCentre.y / 0.01f, kCentre.z / 0.01f, d.seed + 79u) : 0.0f);
                                    } else {
                                        std::tie(family, shade) = d.rockColour(kCentre, mottled);
                                    }
                                    const ivec3 global = cell * int(res) + r * region + q * 4;
                                    for (int z = 0; z < 4; z++)
                                        for (int y = 0; y < 4; y++)
                                            for (int x = 0; x < 4; x++) {
                                                const float u = weight[size_t(x)], v = weight[size_t(y)], ww = weight[size_t(z)];
                                                const float x00 = c[0] + u * (c[1] - c[0]), x10 = c[2] + u * (c[3] - c[2]);
                                                const float x01 = c[4] + u * (c[5] - c[4]), x11 = c[6] + u * (c[7] - c[6]);
                                                const float y0 = x00 + v * (x10 - x00), y1 = x01 + v * (x11 - x01);
                                                float dv = y0 + ww * (y1 - y0);
                                                if (dv <= -fineReach) continue;
                                                if (dv <= fineReach) {
                                                    dv += detail * d.fine(kCentre + (vec3(float(x), float(y), float(z)) - vec3(1.5f)) * vox, shortest, smallest);
                                                    if (dv <= 0.0f) continue;
                                                }
                                                const ivec3 at = inBlock + ivec3(x, y, z);
                                                cells[size_t(at.x + 16 * (at.y + 16 * at.z))] = uint16_t(voxelSlot(family, shade, global + ivec3(x, y, z)) + 1);
                                                voxels++;
                                                any = true;
                                            }
                                };
                                if (blockSpan < 16) {
                                    doBrick(ivec3(0));
                                } else {
                                    // Octants of 2x2x2 bricks, then bricks, each decided from its centre when it can be.
                                    for (int oz = 0; oz < 2; oz++)
                                        for (int oy = 0; oy < 2; oy++)
                                            for (int ox = 0; ox < 2; ox++) {
                                                const ivec3 o(ox, oy, oz);
                                                const float od = densityIn(b * blockSpan + o * 8 + ivec3(4));
                                                const float oReach = slope * brick * 1.7321f + fineReach;
                                                if (od < -oReach) continue;
                                                if (od > oReach) {
                                                    for (int k = 0; k < 8; k++) fillWhole((o * 2 + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1)) * 4);
                                                    continue;
                                                }
                                                for (int k = 0; k < 8; k++) doBrick(o * 2 + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1));
                                            }
                                }
                                if (primsHere && stamp(block)) any = true;
                                if (any) builder.add(block, cells);
                            }
                }
        Made made;
        made.data.tiles = builder.finish();
        made.data.tiles.resolution = res;
        made.voxels = voxels;
        made.evaluations = evaluations() - evaluated;
        return made;
    }
}
