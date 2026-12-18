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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

#include "core/math.h"
#include "data_structures/compose.h"
#include "data_structures/voxel.h"
#include "utils/tile_table.h"
#include "utils/voxel_math.h"

#include <glm/gtc/matrix_transform.hpp>

#include "leaf_sprites.h"

namespace ultra {
    using projv::core::ivec3;
    using projv::core::vec3;
    using vec2 = glm::vec2;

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
    inline constexpr float GRADIENTS[16][3] = {{1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1}, {-1, 0, 1}, {1, 0, -1}, {-1, 0, -1},
                                               {0, 1, 1}, {0, -1, 1}, {0, 1, -1}, {0, -1, -1}, {1, 1, 0}, {-1, 1, 0}, {-1, 0, 1}, {0, -1, 1}};
    inline float grad(uint32_t h, float x, float y, float z) {
        const float* g = GRADIENTS[h & 15u];
        return g[0] * x + g[1] * y + g[2] * z;
    }

    // The lattice's hash: each axis's coordinate times its own odd constant, mixed with the seed, then one multiply
    // whose top four bits pick the corner's gradient. Computed, not looked up: eight multiplies a noise call
    // against fourteen table gathers, and the same in the eight-wide code.
    constexpr uint32_t HASH_X = 0x8da6b343u, HASH_Y = 0xd8163841u, HASH_Z = 0xcb1ab31fu;
    inline uint32_t cornerHash(uint32_t hx, uint32_t hy, uint32_t hz, uint32_t s) {
        uint32_t h = hx ^ hy ^ hz ^ s;
        h ^= h >> 16;
        return (h * 0x7feb352du) >> 28;
    }

    // Gradient noise, about [-1, 1]; its gradient is at most about 2.5 per unit.
    inline float perlin(float x, float y, float z, uint32_t seed) {
        const float fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
        const uint32_t hx = uint32_t(int(fx)) * HASH_X, hy = uint32_t(int(fy)) * HASH_Y, hz = uint32_t(int(fz)) * HASH_Z;
        const uint32_t hx1 = hx + HASH_X, hy1 = hy + HASH_Y, hz1 = hz + HASH_Z, s = seed * 0x9e3779b9u;
        x -= fx; y -= fy; z -= fz;
        const float u = fade(x), v = fade(y), w = fade(z);
        const float g000 = grad(cornerHash(hx, hy, hz, s), x, y, z), g100 = grad(cornerHash(hx1, hy, hz, s), x - 1, y, z);
        const float g010 = grad(cornerHash(hx, hy1, hz, s), x, y - 1, z), g110 = grad(cornerHash(hx1, hy1, hz, s), x - 1, y - 1, z);
        const float g001 = grad(cornerHash(hx, hy, hz1, s), x, y, z - 1), g101 = grad(cornerHash(hx1, hy, hz1, s), x - 1, y, z - 1);
        const float g011 = grad(cornerHash(hx, hy1, hz1, s), x, y - 1, z - 1), g111 = grad(cornerHash(hx1, hy1, hz1, s), x - 1, y - 1, z - 1);
        const float x00 = g000 + u * (g100 - g000), x10 = g010 + u * (g110 - g010);
        const float x01 = g001 + u * (g101 - g001), x11 = g011 + u * (g111 - g011);
        const float y0 = x00 + v * (x10 - x00), y1 = x01 + v * (x11 - x01);
        return y0 + w * (y1 - y0);
    }
    constexpr float PERLIN_SLOPE = 2.5f;
    constexpr float PERLIN_RANGE = 1.1f;

    // ---- Eight at a time (docs/plans/simd-generation.md) ------------------------------------------
    //
    // AVX2 where the CPU has it, the scalar code everywhere else (ARM, older x86, or ULTRA_SIMD=0). The wide
    // functions do the scalar ones' IEEE operations in their order -- divisions stay divisions, nothing fused
    // (the project builds with -ffp-contract=off, and these functions are not compiled for FMA) -- so either
    // path makes the same voxels, bit for bit. Only these functions are compiled for AVX2 (a target attribute,
    // not a build flag), so the rest of the program runs on any x86-64.

#if defined(__x86_64__) || defined(_M_X64)
#define ULTRA_X86 1
#if defined(_MSC_VER) && !defined(__clang__)
#define ULTRA_AVX2   // MSVC: AVX2 intrinsics need no flag
#else
#define ULTRA_AVX2 __attribute__((target("avx2")))
#endif
// A lambda inside an AVX2 function is a function of its own: GCC and Clang want the attribute on it too.
#if defined(_MSC_VER) && !defined(__clang__)
#define ULTRA_AVX2_LAMBDA
#else
#define ULTRA_AVX2_LAMBDA __attribute__((target("avx2")))
#endif
#else
#define ULTRA_X86 0
#endif

    inline bool cpuHasAvx2() {
#if ULTRA_X86 && defined(_MSC_VER)
        int r[4];
        __cpuid(r, 0);
        if (r[0] < 7) return false;
        __cpuid(r, 1);
        if (!(r[2] & (1 << 27)) || !(r[2] & (1 << 28))) return false;   // OSXSAVE, AVX
        if ((_xgetbv(0) & 6u) != 6u) return false;                       // the OS saves the YMM registers
        __cpuidex(r, 7, 0);
        return (r[1] & (1 << 5)) != 0;
#elif ULTRA_X86
        return __builtin_cpu_supports("avx2");
#else
        return false;
#endif
    }
    // Whether the eight-wide path runs: AVX2 present, and ULTRA_SIMD not 0 (to check the two paths agree).
    inline bool useSimd() {
        static const bool on = [] {
            const char* e = std::getenv("ULTRA_SIMD");
            return cpuHasAvx2() && !(e && e[0] == '0');
        }();
        return on;
    }

#if ULTRA_X86
    // GRADIENTS by column: x[16], y[16], z[16].
    inline const float* gradientColumns() {
        static const std::array<float, 48> table = [] {
            std::array<float, 48> t{};
            for (int i = 0; i < 16; i++)
                for (int a = 0; a < 3; a++) t[size_t(16 * a + i)] = GRADIENTS[i][a];
            return t;
        }();
        return table.data();
    }

    struct V8 { __m256 x, y, z; };

    ULTRA_AVX2 inline __m256 fade8(__m256 t) {
        const __m256 inner = _mm256_add_ps(_mm256_mul_ps(t, _mm256_sub_ps(_mm256_mul_ps(t, _mm256_set1_ps(6.0f)), _mm256_set1_ps(15.0f))),
                                           _mm256_set1_ps(10.0f));
        return _mm256_mul_ps(_mm256_mul_ps(_mm256_mul_ps(t, t), t), inner);
    }
    ULTRA_AVX2 inline __m256 pick16(const float* column, __m256i index, __m256 high) {
        return _mm256_blendv_ps(_mm256_permutevar8x32_ps(_mm256_loadu_ps(column), index),
                                _mm256_permutevar8x32_ps(_mm256_loadu_ps(column + 8), index), high);
    }
    ULTRA_AVX2 inline __m256 grad8(__m256i h, __m256 x, __m256 y, __m256 z) {
        const float* g = gradientColumns();
        const __m256i index = _mm256_and_si256(h, _mm256_set1_epi32(15));
        const __m256 high = _mm256_castsi256_ps(_mm256_slli_epi32(index, 28));   // bit 3 to the sign: 8..15
        const __m256 gx = pick16(g, index, high), gy = pick16(g + 16, index, high), gz = pick16(g + 32, index, high);
        return _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(gx, x), _mm256_mul_ps(gy, y)), _mm256_mul_ps(gz, z));
    }
    ULTRA_AVX2 inline __m256i cornerHash8(__m256i hx, __m256i hy, __m256i hz, __m256i s) {
        __m256i h = _mm256_xor_si256(_mm256_xor_si256(hx, hy), _mm256_xor_si256(hz, s));
        h = _mm256_xor_si256(h, _mm256_srli_epi32(h, 16));
        return _mm256_srli_epi32(_mm256_mullo_epi32(h, _mm256_set1_epi32(int(0x7feb352du))), 28);
    }
    ULTRA_AVX2 inline __m256 lerp8(__m256 a, __m256 b, __m256 t) { return _mm256_add_ps(a, _mm256_mul_ps(t, _mm256_sub_ps(b, a))); }

    // perlin() at eight points.
    ULTRA_AVX2 inline __m256 perlin8(__m256 x, __m256 y, __m256 z, uint32_t seed) {
        const __m256 fx = _mm256_floor_ps(x), fy = _mm256_floor_ps(y), fz = _mm256_floor_ps(z);
        const __m256i kx = _mm256_set1_epi32(int(HASH_X)), ky = _mm256_set1_epi32(int(HASH_Y)), kz = _mm256_set1_epi32(int(HASH_Z));
        const __m256i hx = _mm256_mullo_epi32(_mm256_cvttps_epi32(fx), kx), hy = _mm256_mullo_epi32(_mm256_cvttps_epi32(fy), ky);
        const __m256i hz = _mm256_mullo_epi32(_mm256_cvttps_epi32(fz), kz);
        const __m256i hx1 = _mm256_add_epi32(hx, kx), hy1 = _mm256_add_epi32(hy, ky), hz1 = _mm256_add_epi32(hz, kz);
        const __m256i s = _mm256_set1_epi32(int(seed * 0x9e3779b9u));
        x = _mm256_sub_ps(x, fx);
        y = _mm256_sub_ps(y, fy);
        z = _mm256_sub_ps(z, fz);
        const __m256 u = fade8(x), v = fade8(y), w = fade8(z);
        const __m256 f1 = _mm256_set1_ps(1.0f);
        const __m256 x1 = _mm256_sub_ps(x, f1), y1 = _mm256_sub_ps(y, f1), z1 = _mm256_sub_ps(z, f1);
        const __m256 g000 = grad8(cornerHash8(hx, hy, hz, s), x, y, z), g100 = grad8(cornerHash8(hx1, hy, hz, s), x1, y, z);
        const __m256 g010 = grad8(cornerHash8(hx, hy1, hz, s), x, y1, z), g110 = grad8(cornerHash8(hx1, hy1, hz, s), x1, y1, z);
        const __m256 g001 = grad8(cornerHash8(hx, hy, hz1, s), x, y, z1), g101 = grad8(cornerHash8(hx1, hy, hz1, s), x1, y, z1);
        const __m256 g011 = grad8(cornerHash8(hx, hy1, hz1, s), x, y1, z1), g111 = grad8(cornerHash8(hx1, hy1, hz1, s), x1, y1, z1);
        const __m256 x00 = lerp8(g000, g100, u), x10 = lerp8(g010, g110, u);
        const __m256 x01 = lerp8(g001, g101, u), x11 = lerp8(g011, g111, u);
        const __m256 y0 = lerp8(x00, x10, v), y1v = lerp8(x01, x11, v);
        return lerp8(y0, y1v, w);
    }
#endif

    // ---- The density -----------------------------------------------------------------------------


    // Density evaluations made on this thread: what a block costs to make.
    inline uint64_t& evaluations() {
        thread_local uint64_t count = 0;
        return count;
    }

    // ---- The palette ----------------------------------------------------------------------------

    // Seventeen families of SHADES each, darkest first: 255 slots, a component's whole palette.
    enum Family : int {
        LIMESTONE, SANDSTONE, OCHRE, BASALT, SOIL, MOSS, GRASS, BARK, LEAF,
        PETAL_RED, PETAL_YELLOW, PETAL_BLUE, WATER, PALE, CRYSTAL, LEAF_LIGHT, LEAF_DARK, FAMILIES
    };
    constexpr int SHADES = 15;
    constexpr float CRYSTAL_GLOW = 2.0f;   // the crystals' emissive strength at their middle brightness
    constexpr int CRYSTAL_HUES = 5;        // the crystal family's shades: hue x 3 + brightness (base, body, tip)
    inline float crystalShade(int hue, int level) { return (float(hue * 3 + level) + 0.5f) / float(SHADES); }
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
            {46, 92, 96},      // the river's water (see-through and glossy in film: main.cpp); deep to shallow
            {228, 222, 206},   // pale: stems, spots, white petals
            {150, 204, 232},   // crystal
            {124, 148, 50},    // young leaves, yellow-green
            {46, 90, 52},      // dark, blue-green leaves
        };
        const int f = std::min(slot / SHADES, FAMILIES - 1);
        if (f == CRYSTAL) {   // five hues of three brightnesses (crystalShade): the base of a crystal, its body, its tip
            static const float hues[CRYSTAL_HUES][3] = {
                {110, 214, 255},   // ice blue
                {176, 120, 255},   // violet
                {255, 120, 200},   // rose
                {96, 255, 186},    // mint
                {255, 184, 84},    // amber
            };
            const int hue = (slot % SHADES) / 3, level = (slot % SHADES) % 3;
            const float b = 0.45f + 0.3f * float(level);
            auto c = [&](int i) { return uint8_t(std::clamp(hues[hue][i] * b, 0.0f, 255.0f)); };
            return projv::Color{c(0), c(1), c(2)};
        }
        const float s = 0.6f + 0.75f * float(slot % SHADES) / float(SHADES - 1);
        auto c = [&](int i) { return uint8_t(std::clamp(base[f][i] * s, 0.0f, 255.0f)); };
        return projv::Color{c(0), c(1), c(2)};
    }
    inline uint8_t slotOf(int family, float shade) {
        return uint8_t(family * SHADES + std::clamp(int(shade * float(SHADES)), 0, SHADES - 1));
    }

    // ---- Scanned surfaces ---------------------------------------------------------------------------

    // A tileable height and brightness map from a photogrammetry scan (assets/scan_*.png, made by
    // tools/make_scans.py from ambientCG's CC0 materials): the fine relief of rock, soil, moss and bark, in place
    // of the noise's shortest octaves -- a real fracture or furrow where the noise would make a bump, and cheaper.
    struct Scan {
        int size = 0;                          // texels a side, a power of two
        float tile = 1.0f;                     // metres one repeat spans
        std::vector<std::vector<vec2>> mips;   // (height -1..1, brightness -0.5..0.5), level 0 the finest
        bool ok() const { return size > 0; }
        // One level, picked for a voxel of `texel` metres: what a sample reads.
        struct Level {
            const vec2* texels = nullptr;
            int n = 0;
            float perMetre = 0.0f;
        };
        Level level(float texel) const {
            int l = 0;
            float t = tile / float(size);
            while (l + 1 < int(mips.size()) && 2.0f * t <= texel) { t *= 2.0f; l++; }
            return {mips[size_t(l)].data(), size >> l, float(size >> l) / tile};
        }
        static vec2 at(const Level& L, float u, float v) {   // bilinear, wrapping; u, v in metres
            const float x = u * L.perMetre - 0.5f, y = v * L.perMetre - 0.5f;
            const float fx = std::floor(x), fy = std::floor(y);
            const float tx = x - fx, ty = y - fy;
            const int m = L.n - 1, x0 = int(fx) & m, y0 = int(fy) & m, x1 = (x0 + 1) & m, y1 = (y0 + 1) & m;
            const vec2 a = L.texels[y0 * L.n + x0], b = L.texels[y0 * L.n + x1];
            const vec2 c = L.texels[y1 * L.n + x0], e = L.texels[y1 * L.n + x1];
            return glm::mix(glm::mix(a, b, tx), glm::mix(c, e, tx), ty);
        }
        // From 8-bit grey (height) and alpha (brightness) texels, size x size.
        static Scan from(const uint8_t* greyAlpha, int size, float tile) {
            Scan s;
            s.size = size;
            s.tile = tile;
            std::vector<vec2> top(size_t(size) * size_t(size));
            for (size_t i = 0; i < top.size(); i++)
                top[i] = vec2(float(greyAlpha[2 * i]) / 127.5f - 1.0f, float(greyAlpha[2 * i + 1]) / 255.0f - 0.5f);
            s.mips.push_back(std::move(top));
            for (int n = size / 2; n >= 1; n /= 2) {
                const std::vector<vec2>& up = s.mips.back();
                std::vector<vec2> down(size_t(n) * size_t(n));
                for (int y = 0; y < n; y++)
                    for (int x = 0; x < n; x++)
                        down[size_t(y * n + x)] = 0.25f * (up[size_t(2 * y * 2 * n + 2 * x)] + up[size_t(2 * y * 2 * n + 2 * x + 1)] +
                                                           up[size_t((2 * y + 1) * 2 * n + 2 * x)] + up[size_t((2 * y + 1) * 2 * n + 2 * x + 1)]);
                s.mips.push_back(std::move(down));
            }
            return s;
        }
    };
    // Which scan each surface wears, how far it lifts and sinks it (density, about metres), and how much of its
    // brightness the voxels take.
    struct Scans {
        Scan rock, boulder, soil, moss, bark;
        static constexpr float ROCK_DEPTH = 0.016f, SOIL_DEPTH = 0.005f, MOSS_DEPTH = 0.007f, MODEL_DEPTH = 0.004f;
        static constexpr float SHADE = 0.55f;
        // Octaves of the noise shorter than this are left to the scans.
        static constexpr float NOISE_FLOOR = 0.016f;
    };

    // ---- Scanned models (solid) --------------------------------------------------------------------

    // The palette slot whose colour is nearest an sRGB colour, among the families a scanned model can be (the
    // rocks, soil, moss, bark, the greens, pale): what a model's texture becomes (docs/plans/scanned-models.md, D4).
    inline uint8_t nearestSlot(uint8_t r, uint8_t g, uint8_t b) {
        static const std::vector<uint8_t> table = [] {
            static constexpr int CANDIDATES[] = {LIMESTONE, SANDSTONE, OCHRE, BASALT, SOIL, MOSS, GRASS, BARK, LEAF, LEAF_LIGHT, LEAF_DARK, PALE};
            std::vector<uint8_t> t(32 * 32 * 32);
            for (int i = 0; i < 32 * 32 * 32; i++) {
                const float cr = float((i & 31) * 8 + 4), cg = float(((i >> 5) & 31) * 8 + 4), cb = float((i >> 10) * 8 + 4);
                float best = 1e30f;
                for (int f : CANDIDATES)
                    for (int k = 0; k < SHADES; k++) {
                        const projv::Color c = paletteColor(f * SHADES + k);
                        const float dr = cr - float(c.r), dg = cg - float(c.g), db = cb - float(c.b);
                        const float e = 0.3f * dr * dr + 0.59f * dg * dg + 0.11f * db * db;
                        if (e < best) { best = e; t[size_t(i)] = uint8_t(f * SHADES + k); }
                    }
            }
            return t;
        }();
        return table[size_t((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10))];
    }

    // A solid scanned model as a sparse signed distance field (made from its mesh by models.h, cached on disk):
    // 8^3 bricks of cells where the surface passes, each its density (positive inside, the distance clamped to
    // the band) and the palette slot of the surface nearest it; every other brick wholly inside or outside.
    struct SolidModel {
        static constexpr int32_t OUTSIDE = -1, INSIDE = -2;
        float cell = 0.004f, band = 0.012f;   // metres, model space
        vec3 origin{0.0f};                    // the corner of brick (0, 0, 0)
        ivec3 bricks{0};
        vec3 lo{0.0f}, hi{0.0f};              // the mesh's bounds
        std::vector<int32_t> brickOf;         // a brick's index into dist and slots, or OUTSIDE or INSIDE
        std::vector<int8_t> dist;             // 512 a surface brick: density / band * 127
        std::vector<uint8_t> slots;           // 512 a surface brick: the nearest surface's palette slot (0: none near)
        // Past the band: how many cells (Chebyshev) to the nearest cell inside it, 512 a surface brick (its cells
        // at the band's edge) and the fewest of its cells for every other brick. The density there keeps growing
        // with it, so a point well inside or outside reads as far from the surface, not as just at the band:
        // the fine noise and the scanned relief (centimetres) must not reach it.
        std::vector<uint8_t> steps, brickSteps;
        bool open = false;   // the mesh has edges with one face (a scan open underneath): never placed tumbled

        float past(uint8_t k) const { return band + float(std::max(0, int(k) - 2)) * cell; }   // a lower bound

        size_t brickIndex(ivec3 b) const { return size_t(b.x + bricks.x * (b.y + bricks.y * b.z)); }
        float at(ivec3 c) const {
            const ivec3 b = c >> 3;
            if (c.x < 0 || c.y < 0 || c.z < 0 || b.x >= bricks.x || b.y >= bricks.y || b.z >= bricks.z) {
                // Off the grid (a turned model's box takes in the grid's corners): the nearest cell on the grid, less
                // the way there -- continuous with the grid -- and at least as far as the mesh's bounds. The bounds
                // alone read a point centimetres off the rock as millimetres, stepping against the grid beside it.
                const ivec3 edge = glm::clamp(c, ivec3(0), bricks * 8 - 1);
                const vec3 m = origin + (vec3(c) + vec3(0.5f)) * cell;
                const float there = -at(edge) - glm::length(vec3(c - edge)) * cell;
                return -std::max(std::max(band, there), glm::length(glm::max(glm::max(lo - m, m - hi), vec3(0.0f))));
            }
            const size_t bi = brickIndex(b);
            const int32_t k = brickOf[bi];
            if (k == OUTSIDE) return -past(brickSteps[bi]);
            if (k == INSIDE) return past(brickSteps[bi]);
            const ivec3 l = c & 7;
            const size_t i = size_t(k) * 512 + size_t(l.x + 8 * (l.y + 8 * l.z));
            const int8_t q = dist[i];
            if (q >= 127) return past(steps[i]);
            if (q <= -127) return -past(steps[i]);
            return float(q) * (band / 127.0f);
        }
        // Trilinear between cell centres; model space.
        float density(vec3 m) const {
            const vec3 g = (m - origin) / cell - vec3(0.5f);
            const vec3 f = glm::floor(g);
            const ivec3 c = ivec3(f);
            const vec3 t = g - f;
            const float c000 = at(c), c100 = at(c + ivec3(1, 0, 0)), c010 = at(c + ivec3(0, 1, 0)), c110 = at(c + ivec3(1, 1, 0));
            const float c001 = at(c + ivec3(0, 0, 1)), c101 = at(c + ivec3(1, 0, 1)), c011 = at(c + ivec3(0, 1, 1)), c111 = at(c + ivec3(1, 1, 1));
            const float x00 = c000 + t.x * (c100 - c000), x10 = c010 + t.x * (c110 - c010);
            const float x01 = c001 + t.x * (c101 - c001), x11 = c011 + t.x * (c111 - c011);
            const float y0 = x00 + t.y * (x10 - x00), y1 = x01 + t.y * (x11 - x01);
            // Flat at the mesh's lowest point: a scan open underneath is solid up to its rim, not below it.
            return std::min(y0 + t.z * (y1 - y0), m.y - lo.y);
        }
        uint8_t slot(vec3 m) const {   // the nearest cell's
            const ivec3 c = ivec3(glm::floor((m - origin) / cell));
            if (c.x < 0 || c.y < 0 || c.z < 0) return 0;
            const ivec3 b = c >> 3;
            if (b.x >= bricks.x || b.y >= bricks.y || b.z >= bricks.z) return 0;
            const int32_t k = brickOf[brickIndex(b)];
            if (k < 0) return 0;
            const ivec3 l = c & 7;
            return slots[size_t(k) * 512 + size_t(l.x + 8 * (l.y + 8 * l.z))];
        }
    };
    // A model placed: world p is model point toModel * (p - at); its density in the world is scale times the
    // model's (a distance scales with it). lo, hi: its box in the world, band included.
    struct ModelInstance {
        const SolidModel* model = nullptr;
        vec3 at{0.0f};
        glm::mat3 toModel{1.0f};
        float scale = 1.0f;
        vec3 lo{0.0f}, hi{0.0f};
    };

    // ---- Leaf sprites -----------------------------------------------------------------------------

    // Leaves scanned from real ones (leaf_sprites.h, from ambientCG's CC0 leaf atlases): an outline, and the
    // brightness of each texel within the leaf (the veins, spots, the lighter edge), 64 texels along it.
    enum LeafSet { LEAF_SET_MAPLE, LEAF_SET_WILLOW, LEAF_SET_BEECH, LEAF_SET_LILAC, LEAF_SETS };
    struct LeafSprite {
        int set = 0, cols = 0;
        float aspect = 0.0f;            // half its width over half its length
        std::vector<uint8_t> texels;    // ROWS x cols, row 0 at the stem: 0 not leaf, 1..15 its brightness
        uint8_t at(float u, float v) const {   // u along it, v across, each -1..1
            const int row = std::clamp(int((u + 1.0f) * 0.5f * float(leafdata::ROWS)), 0, leafdata::ROWS - 1);
            const int col = std::clamp(int((v + 1.0f) * 0.5f * float(cols)), 0, cols - 1);
            return texels[size_t(row * cols + col)];
        }
    };
    struct LeafSprites {
        std::vector<LeafSprite> all;
        std::vector<int> bySet[LEAF_SETS];
    };
    inline const LeafSprites& leafSprites() {
        static const LeafSprites sprites = [] {
            LeafSprites out;
            auto sextet = [](char c) -> int {
                if (c >= 'A' && c <= 'Z') return c - 'A';
                if (c >= 'a' && c <= 'z') return c - 'a' + 26;
                if (c >= '0' && c <= '9') return c - '0' + 52;
                return c == '+' ? 62 : c == '/' ? 63 : -1;
            };
            for (const leafdata::Raw& raw : leafdata::SPRITES) {
                LeafSprite s;
                s.set = raw.set;
                s.cols = raw.cols;
                s.aspect = float(raw.cols) / float(leafdata::ROWS);
                std::vector<uint8_t> bytes;
                uint32_t acc = 0;
                int bits = 0;
                for (const char* c = raw.texels; *c; c++) {
                    const int v = sextet(*c);
                    if (v < 0) continue;   // '=' padding
                    acc = (acc << 6) | uint32_t(v);
                    bits += 6;
                    if (bits >= 8) { bits -= 8; bytes.push_back(uint8_t(acc >> bits)); }
                }
                s.texels.resize(size_t(leafdata::ROWS * raw.cols));
                for (size_t i = 0; i < s.texels.size() && i / 2 < bytes.size(); i++)
                    s.texels[i] = (i & 1) ? (bytes[i / 2] & 15u) : (bytes[i / 2] >> 4);
                out.bySet[raw.set].push_back(int(out.all.size()));
                out.all.push_back(std::move(s));
            }
            return out;
        }();
        return sprites;
    }

    // ---- The diorama ------------------------------------------------------------------------------

    // Drawn straight into voxels.
    //   CAPSULE  a tapered segment from a to b, radii ra, rb (a == b: a ball)
    //   LEAF     an ellipse one voxel thick: centre a, normal b, long axis `axis`, half length ra, width rb; or
    //            with a variant, the scanned leaf variant - 1 (leafSprites()), as wide as its outline is
    //   CAP      half an ellipsoid: base centre a, up b, radius ra, height rb; pale spots
    //   PRISM    a hexagonal crystal from a to b, apothem ra, pointed over its last quarter
    //   BLADE    a flat strip from a to b one voxel thick, half wide ra to rb along `axis`; darker down its middle
    struct Prim {
        enum Kind : uint8_t { CAPSULE, LEAF, CAP, PRISM, BLADE } kind = CAPSULE;
        uint8_t family = GRASS;
        vec3 a{0.0f}, b{0.0f};
        vec3 axis{0.0f};
        float ra = 0.0f, rb = 0.0f;
        float shadeA = 0.5f, shadeB = 0.5f;
        uint8_t variant = 0;   // a crystal's hue; a leaf's sprite + 1 (0: the ellipse)
        // How far a and b have been moved from where the prim was made (sway.h): what is drawn on it -- a leaf's
        // shape, the bark's furrows -- is looked up where it was made, so it moves with it rather than swimming.
        vec3 da{0.0f}, db{0.0f};
        // A tree's give at a and b (Diorama::limb): 0 where it stands still (the trunk, the thick limbs), toward 1 at the
        // twigs' tips; what is joined has the same give where it joins. Negative: not a tree's (sway.h bends it by
        // distance from its root instead).
        float fa = -1.0f, fb = -1.0f;
        // Its box, with what a voxel of `vox` adds (nothing is drawn thinner than a line of voxels).
        void box(float vox, vec3& lo, vec3& hi) const {
            float r = 0.0f;
            switch (kind) {
                case CAPSULE: r = std::max(std::max(ra, rb), 0.72f * vox); break;
                case PRISM:   r = 1.16f * ra + vox; break;
                case BLADE:   r = std::max(ra, rb) + vox; break;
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

    // A floating chunk of ground eight metres across, walled in by cliffs, made to be looked at closely: the island, blobs of
    // rock fused to it, floating above it and hanging under it, holes through all of it and rings of rock,
    // the whole warped -- then grass on everything that faces up, flowers, mushrooms, pebbles, trees and
    // bushes, and vines and crystals hanging from everything that faces down. Metres, about the origin.
    //
    // d(p) > 0 solid. With w = warp(p): min(max(island(w), blobs(w), rings(w)), holes(w)) + n(p), n the
    // rock's 3D noise.
    struct Diorama {
        uint32_t seed = 7;
        // --boulders: the scanned models alone, in a grid on a flat floor 10 cm thick at y = 0: no island, no noise,
        // no plants. To look at the models (their shape, colour and relief) with nothing else in the way.
        bool bouldersOnly = false;
        // --sway-lab (with bouldersOnly's floor, no models): a square of meadow LAB_HALF either side of the origin, and a
        // bush in it -- a few hundred plants, to try how moving them reads (sway.h) at many drawings a second.
        bool lab = false;
        static constexpr float LAB_HALF = 0.2f;
        float finest = 0.002f;   // no octave shorter, at any level: two of the finest voxels
        std::shared_ptr<const Scans> scans;   // the fine relief, scanned; none: the noise all the way down
        std::vector<std::shared_ptr<const SolidModel>> solids;   // scanned models to place (models.h); none: no boulders
        std::vector<ModelInstance> placed;
        // The placed models by a grid of MODEL_CELL over [modelLo, modelHi): each cell, the instances touching it.
        static constexpr float MODEL_CELL = 0.25f;
        vec3 modelLo{0.0f};
        ivec3 modelDims{0};
        std::vector<std::vector<uint16_t>> modelCells;
        const std::vector<uint16_t>* modelsNear(vec3 p) const {
            if (modelCells.empty()) return nullptr;
            const ivec3 c = ivec3(glm::floor((p - modelLo) / MODEL_CELL));
            if (c.x < 0 || c.y < 0 || c.z < 0 || c.x >= modelDims.x || c.y >= modelDims.y || c.z >= modelDims.z) return nullptr;
            const std::vector<uint16_t>& list = modelCells[size_t(c.x + modelDims.x * (c.y + modelDims.y * c.z))];
            return list.empty() ? nullptr : &list;
        }
        // The greatest density of the models placed at p; lowest() where there are none.
        float modelsAt(vec3 p) const {
            float d = std::numeric_limits<float>::lowest();
            if (const std::vector<uint16_t>* nearby = modelsNear(p))
                for (uint16_t i : *nearby) {
                    const ModelInstance& m = placed[i];
                    if (p.x < m.lo.x || p.y < m.lo.y || p.z < m.lo.z || p.x > m.hi.x || p.y > m.hi.y || p.z > m.hi.z) continue;
                    d = std::max(d, m.scale * m.model->density(m.toModel * (p - m.at)));
                }
            return d;
        }
        // The palette slot of a model's surface within `reach` (world metres) of p, or 0.
        uint8_t modelSlotAt(vec3 p, float reach) const {
            if (const std::vector<uint16_t>* nearby = modelsNear(p))
                for (uint16_t i : *nearby) {
                    const ModelInstance& m = placed[i];
                    if (p.x < m.lo.x || p.y < m.lo.y || p.z < m.lo.z || p.x > m.hi.x || p.y > m.hi.y || p.z > m.hi.z) continue;
                    const vec3 local = m.toModel * (p - m.at);
                    if (std::abs(m.scale * m.model->density(local)) > reach) continue;
                    if (const uint8_t s = m.model->slot(local)) return s;
                }
            return 0;
        }
        void indexModels() {
            modelCells.clear();
            if (placed.empty()) return;
            vec3 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
            for (const ModelInstance& m : placed) { lo = glm::min(lo, m.lo); hi = glm::max(hi, m.hi); }
            modelLo = lo;
            modelDims = glm::max(ivec3(1), ivec3(glm::ceil((hi - lo) / MODEL_CELL)));
            modelCells.assign(size_t(modelDims.x) * size_t(modelDims.y) * size_t(modelDims.z), {});
            for (size_t i = 0; i < placed.size(); i++) {
                const ivec3 a = glm::clamp(ivec3(glm::floor((placed[i].lo - lo) / MODEL_CELL)), ivec3(0), modelDims - 1);
                const ivec3 b = glm::clamp(ivec3(glm::floor((placed[i].hi - lo) / MODEL_CELL)), ivec3(0), modelDims - 1);
                for (int z = a.z; z <= b.z; z++)
                    for (int y = a.y; y <= b.y; y++)
                        for (int x = a.x; x <= b.x; x++) modelCells[size_t(x + modelDims.x * (y + modelDims.y * z))].push_back(uint16_t(i));
            }
        }

        // The rock's noise: its first octave's wavelength and amplitude, and each next one's share.
        static constexpr float WAVE = 0.5f, AMPLITUDE = 0.06f, GAIN = 0.63f;   // gain: how rough the rock is up close
        // The warp: two octaves of vector noise, always in (they are long).
        static constexpr float WARP_A = 0.22f, WARP_WAVE_A = 1.6f, WARP_B = 0.06f, WARP_WAVE_B = 0.5f;
        static constexpr float WARP_SLOPE = 1.7321f * (WARP_A * PERLIN_SLOPE / WARP_WAVE_A + WARP_B * PERLIN_SLOPE / WARP_WAVE_B);
        static constexpr float SHAPE_SLOPE = 2.2f;   // the shapes' gradient bound, in warped space (the underside's)
        static constexpr float SHAPE_REACH = 1.5f;   // a blob or hole farther than this is left out (it reads as this). Not FAR: a Windows macro

        struct Sphere { vec3 c; float r; };
        struct Ring { vec3 c, u, v, n; float radius, thick; };
        std::vector<Sphere> blobs, holes;
        std::vector<Ring> rings;
        std::vector<Prim> prims;
        vec3 low{0.0f}, high{0.0f};   // what holds voxels

        // What grows, as one plant a group of prims (sway.h moves them): where it stands, how far its prims reach
        // from there, and how it moves. primPlant[i]: prim i's plant, NO_PLANT for what does not move (pebbles,
        // mushrooms, crystals).
        enum PlantKind : uint8_t { HERB, VINE, TREE };
        struct Plant {
            vec3 root{0.0f};
            float reach = 0.0f;   // the farthest any of its prims' points is from the root, metres
            float phase = 0.0f;   // its own rhythm, radians
            PlantKind kind = HERB;
            uint32_t first = 0, count = 0;   // its prims
        };
        static constexpr uint32_t NO_PLANT = ~0u;
        std::vector<Plant> plants;
        std::vector<uint32_t> primPlant;
        // A tree's moving parts in pieces that move on their own: each a branch or twig spray that leaves wood with no
        // give, so where it joins does not move, and it can be drawn apart from the rest of its tree. 0: not a tree's
        // (the whole plant is one piece) or not moving.
        std::vector<uint32_t> primUnit;
        uint32_t units = 0;
        // Makes `grow()`'s prims one plant rooted at `root`.
        template <typename Grow>
        void asPlant(PlantKind kind, vec3 root, Grow&& grow) {
            const uint32_t first = uint32_t(prims.size());
            grow();
            const uint32_t count = uint32_t(prims.size()) - first;
            primPlant.resize(prims.size(), NO_PLANT);
            primUnit.resize(prims.size(), 0);
            if (count == 0) return;
            Plant pl;
            pl.root = root;
            pl.kind = kind;
            pl.first = first;
            pl.count = count;
            pl.phase = float(hash(int(root.x * 1.0e4f), int(root.y * 1.0e4f), int(root.z * 1.0e4f), 0x5a1eu) & 4095u) / 4095.0f * 6.2832f;
            for (uint32_t i = first; i < first + count; i++) {
                Prim& q = prims[i];
                if (kind == TREE) {   // what has no give stands still, in the blocks like a rock
                    q.fa = std::max(q.fa, 0.0f);
                    q.fb = std::max(q.fb, 0.0f);
                    if (q.fa <= 0.0f && q.fb <= 0.0f) continue;
                }
                const float extra = q.kind == Prim::LEAF || q.kind == Prim::CAP ? q.ra : 0.0f;
                pl.reach = std::max({pl.reach, glm::length(q.a - root) + extra, q.kind == Prim::LEAF || q.kind == Prim::CAP ? 0.0f : glm::length(q.b - root)});
                primPlant[i] = uint32_t(plants.size());
            }
            pl.reach = std::max(pl.reach, 0.002f);
            plants.push_back(pl);
        }

        // Blobs and holes by 0.5 m cell (each lists those nearer than SHAPE_REACH to it), prims by 0.25 m cell.
        static constexpr float SHAPE_CELL = 0.5f, PRIM_CELL = 0.25f;
        vec3 shapeLow{0.0f};
        ivec3 shapeDims{0};
        std::vector<std::vector<uint16_t>> blobCells, holeCells;
        vec3 primLow{0.0f};
        ivec3 primDims{0};
        std::vector<std::vector<uint32_t>> primCells;

        // The island's span across: SPAN times the first diorama's (four times its area). HALF: the half-width
        // of everything, the wall's outer side and its warp included.
        static constexpr float SPAN = 2.0f, HALF = 5.2f, TOP = 3.0f, BOTTOM = -2.4f;

        struct Column { float top, edge, under; };
        Column column(float x, float z) const {
            const float r = std::sqrt(x * x + z * z), rs = r / SPAN;
            Column c;
            c.top = 0.2f * std::max(0.0f, 1.0f - rs * rs / (2.3f * 2.3f)) + 0.035f * perlin(x / 0.7f, 1.5f, z / 0.7f, seed + 5u);
            c.edge = SPAN * (1.9f + 0.35f * perlin(x / 2.2f, 5.5f, z / 2.2f, seed + 3u)) - r;
            c.under = -1.5f + 0.7f * rs + 0.15f * perlin(x / 0.9f, 9.5f, z / 0.9f, seed + 9u);
            return c;
        }

        // The wall: a ring of cliffs round the island's rim, the floor running in under it. Its inner face leans
        // out as it rises and its outer face slopes away; its top rises and falls round the ring in crags. Noise
        // round the ring is read on a circle, so it has no seam.
        //
        // Its faces are hard rock: fractured into vertical columns with sharp creases between them (ridged noise,
        // stretched up), stepped in beds whose ledges overhang, and its top in jagged crags. Those features are
        // steep, so near the wall the density's slope bound is WALL_SLOPE rather than SHAPE_SLOPE (slopeAt).
        static constexpr float WALL_IN = 3.3f, WALL_THICK = 0.95f;
        static constexpr float WALL_SLOPE = 4.8f;      // the wall's gradient bound, in warped space
        static constexpr float WALL_NEAR = 2.0f;       // closer to the axis than this, nothing of the wall can show
        float wall(vec3 w) const {
            const float r = std::sqrt(w.x * w.x + w.z * w.z);
            const float cx = r > 1e-4f ? w.x / r : 1.0f, cz = r > 1e-4f ? w.z / r : 0.0f;
            auto around = [&](float k, float y, uint32_t salt) { return perlin(cx * k, y, cz * k, seed + salt); };
            // Columns about 25 cm wide, a metre tall, with creases where the noise crosses zero.
            const float fracture = 0.14f * std::abs(around(14.0f, w.y / 0.8f, 227u)) - 0.05f;
            // Beds about 20 cm thick, tilted and wavering: each a ledge, sharp at its top edge, sloping back below.
            const float bed = w.y / 0.2f + 0.5f * around(2.5f, 11.5f, 229u);
            const float f = bed - std::floor(bed);
            const float ledge = 0.07f * (f < 0.2f ? f / 0.2f : (1.0f - f) / 0.8f);
            const float inner = WALL_IN + 0.3f * around(1.3f, 0.5f, 211u) + 0.12f * w.y + fracture - ledge;
            const float outer = WALL_IN + WALL_THICK + 0.2f * around(1.7f, 2.5f, 213u) - 0.3f * w.y - 0.8f * fracture;
            const float crags = 0.3f * (1.0f - std::abs(around(9.0f, 13.5f, 233u))) - 0.15f;
            const float top = 1.35f + 0.6f * around(1.5f, 4.5f, 217u) + 0.3f * around(4.0f, 6.5f, 219u) + crags;
            const float bottom = -1.2f + 0.25f * around(2.0f, 8.5f, 223u);
            return std::min(std::min(r - inner, outer - r), std::min(top - w.y, w.y - bottom));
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
        // max(-SHAPE_REACH, the blobs), min(SHAPE_REACH, the holes): the same function by cell or by all.
        float blobsAt(vec3 w, size_t cell, bool inside) const {
            float v = -SHAPE_REACH;
            if (inside) for (uint16_t i : blobCells[cell]) v = std::max(v, blobs[i].r - glm::length(w - blobs[i].c));
            else for (const Sphere& s : blobs) v = std::max(v, s.r - glm::length(w - s.c));
            return v;
        }
        float holesAt(vec3 w, size_t cell, bool inside) const {
            float v = SHAPE_REACH;
            if (inside) for (uint16_t i : holeCells[cell]) v = std::min(v, glm::length(w - holes[i].c) - holes[i].r);
            else for (const Sphere& s : holes) v = std::min(v, glm::length(w - s.c) - s.r);
            return v;
        }
        float ringsAt(vec3 w) const {
            float v = -SHAPE_REACH;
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
        // fine()'s octaves, largest first, and what the ones from each on can add at most: for fineSolid.
        struct FineOctaves {
            int n = 0;
            float wave[12], amp[12], tail[13];
            uint32_t seed[12];
        };
        FineOctaves fineOctaves(float shortest, float smallest) const {
            FineOctaves o;
            if (bouldersOnly) return o;
            float amp = AMPLITUDE, wave = WAVE;
            for (uint32_t i = 0; wave >= smallest && wave >= finest && o.n < 12; i++) {
                if (wave < shortest) {
                    o.wave[o.n] = wave;
                    o.amp[o.n] = amp;
                    o.seed[o.n] = seed + 7919u * (i + 3);
                    o.n++;
                }
                amp *= GAIN;
                wave *= 0.5f;
            }
            o.tail[o.n] = 0.0f;
            for (int k = o.n - 1; k >= 0; k--) o.tail[k] = o.tail[k + 1] + PERLIN_RANGE * o.amp[k];
            return o;
        }
        // Whether base + detail * fine(p) > 0, adding the octaves largest first and stopping once the rest cannot
        // change the answer: the same voxels as fine(), for a fraction of its noise.
        bool fineSolid(const FineOctaves& o, vec3 p, float base, float detail) const {
            for (int k = 0; k < o.n; k++) {
                const float rest = detail * o.tail[k];
                if (base > rest) return true;
                if (base <= -rest) return false;
                base += detail * o.amp[k] * perlin(p.x / o.wave[k], p.y / o.wave[k], p.z / o.wave[k], o.seed[k]);
            }
            return base > 0.0f;
        }
        // fineSolid at points[0..n) (n at most 8) with their bases, into solid[]: eight at a time where the CPU
        // can, the same answers.
        void fineSolids(const FineOctaves& o, const vec3* points, const float* bases, int n, float detail, bool* solid) const {
#if ULTRA_X86
            if (useSimd()) { fineSolids8(o, points, bases, n, detail, solid); return; }
#endif
            for (int i = 0; i < n; i++) solid[i] = fineSolid(o, points[i], bases[i], detail);
        }
#if ULTRA_X86
        // Each lane leaves once decided, as fineSolid returns; the octaves go on while any lane is open.
        ULTRA_AVX2 void fineSolids8(const FineOctaves& o, const vec3* points, const float* bases, int n, float detail, bool* solid) const {
            alignas(32) float px[8], py[8], pz[8], b[8];
            for (int i = 0; i < 8; i++) {
                const int k = i < n ? i : 0;
                px[i] = points[k].x; py[i] = points[k].y; pz[i] = points[k].z; b[i] = bases[k];
            }
            const __m256 x = _mm256_load_ps(px), y = _mm256_load_ps(py), z = _mm256_load_ps(pz);
            __m256 base = _mm256_load_ps(b);
            __m256 open = _mm256_castsi256_ps(_mm256_set1_epi32(-1));
            __m256 yes = _mm256_setzero_ps();
            for (int k = 0; k < o.n; k++) {
                const __m256 rest = _mm256_set1_ps(detail * o.tail[k]);
                const __m256 over = _mm256_and_ps(open, _mm256_cmp_ps(base, rest, _CMP_GT_OQ));
                const __m256 under = _mm256_cmp_ps(base, _mm256_sub_ps(_mm256_setzero_ps(), rest), _CMP_LE_OQ);
                yes = _mm256_or_ps(yes, over);
                open = _mm256_andnot_ps(_mm256_or_ps(over, under), open);
                if (_mm256_movemask_ps(open) == 0) break;
                const __m256 wave = _mm256_set1_ps(o.wave[k]);
                const __m256 add = _mm256_mul_ps(_mm256_set1_ps(detail * o.amp[k]),
                                                 perlin8(_mm256_div_ps(x, wave), _mm256_div_ps(y, wave), _mm256_div_ps(z, wave), o.seed[k]));
                base = _mm256_blendv_ps(base, _mm256_add_ps(base, add), open);
            }
            yes = _mm256_or_ps(yes, _mm256_and_ps(open, _mm256_cmp_ps(base, _mm256_setzero_ps(), _CMP_GT_OQ)));
            const int bits = _mm256_movemask_ps(yes);
            for (int i = 0; i < n; i++) solid[i] = (bits >> i) & 1;
        }
#endif
        float fineReach(float shortest, float smallest) const {
            float r = 0.0f, amp = AMPLITUDE, wave = WAVE;
            if (bouldersOnly) return 0.0f;
            while (wave >= smallest && wave >= finest) {
                if (wave < shortest) r += PERLIN_RANGE * amp;
                amp *= GAIN;
                wave *= 0.5f;
            }
            return r;
        }
        // The density's slope bound at that prefilter: the wall's, if `farthest` (from the vertical axis, before
        // the warp) reaches the wall's side of WALL_NEAR -- inside that the wall is too far below zero to matter.
        float slope(float shortest, float farthest = 1e9f) const {
            const float shapes = farthest >= WALL_NEAR ? std::max(SHAPE_SLOPE, WALL_SLOPE) : SHAPE_SLOPE;
            float s = shapes * (1.0f + WARP_SLOPE), amp = AMPLITUDE, wave = WAVE;
            while (wave >= shortest && wave >= finest) {
                s += amp * PERLIN_SLOPE / wave;
                amp *= GAIN;
                wave *= 0.5f;
            }
            return s;
        }

        // How far the density at prefilter `shortest` can be from its value at a point, anywhere within `dist` of
        // it: the shapes by their slope, each octave by the least of its slope times the distance and its whole
        // range. Past a few waves an octave's range is the tighter: a region far wider than its finest octave is
        // bounded by that octave's amplitude, not its steepness -- far fewer regions and bricks look like surface.
        float reach(float dist, float shortest, float farthest = 1e9f) const {
            const float shapesSlope = farthest >= WALL_NEAR ? std::max(SHAPE_SLOPE, WALL_SLOPE) : SHAPE_SLOPE;
            float r = shapesSlope * (1.0f + WARP_SLOPE) * dist, amp = AMPLITUDE, wave = WAVE;
            while (wave >= shortest && wave >= finest) {
                r += std::min(amp * PERLIN_SLOPE / wave * dist, 2.0f * PERLIN_RANGE * amp);
                amp *= GAIN;
                wave *= 0.5f;
            }
            return r;
        }

        float shapes(vec3 p) const {
            const vec3 w = warp(p);
            return shapesAt(w, column(w.x, w.z));
        }
        // The shapes at warped point w, its column c: the part a lane at a time (the lists, the wall's test).
        float shapesAt(vec3 w, const Column& c) const {
            bool inside = false;
            const size_t cell = shapeCell(w, inside);
            const float island = std::min(std::min(c.top - w.y, w.y - c.under), c.edge);
            const float rest = std::max(std::max(island, blobsAt(w, cell, inside)), ringsAt(w));
            // The wall is at most r - inner, and inner is never less than its least (each noise at its range, the
            // fracture at -0.05, the ledge at 0.07): where that is below the rest, the wall changes nothing -- the
            // whole basin, skipped for a few multiplies.
            const float r = std::sqrt(w.x * w.x + w.z * w.z);
            const float wallMost = r - (WALL_IN - 0.3f * PERLIN_RANGE - 0.05f - 0.07f + 0.12f * w.y);
            const float solid = wallMost <= rest ? rest : std::max(rest, wall(w));
            return std::min(solid, holesAt(w, cell, inside));
        }
        // ---- The river (docs/plans/river.md) ----
        // Its course: a line across the basin at an angle from the seed, bent by two meanders, from a cave at the
        // foot of the cliffs on one side to another on the far side. u runs along it, downstream.
        struct River {
            bool on = false;
            vec2 along{1.0f, 0.0f}, across{0.0f, 1.0f}, through{0.0f};   // its direction, the side, a point it crosses
            float a1 = 0.0f, k1 = 0.0f, p1 = 0.0f, a2 = 0.0f, k2 = 0.0f, p2 = 0.0f;   // the meanders: a sin(k u + p)
            float level = 0.0f, fall = 0.02f;   // the water's surface at u = 0, and its fall a metre downstream
        } river;
        static constexpr float RIVER_HALF = 0.2f, RIVER_DEPTH = 0.12f, RIVER_BANK = 1.2f;   // metres; the banks' slope
        static constexpr float RIVER_CAVE = 0.24f, RIVER_CAVE_FROM = WALL_IN - 0.45f, RIVER_CAVE_TO = WALL_IN + 0.55f;
        // Where p is against the course: u along it, d across (from its middle, metres), the half width there.
        void riverPlace(vec3 p, float& u, float& d, float& half) const {
            const vec2 q = vec2(p.x, p.z) - river.through;
            u = glm::dot(q, river.along);
            const float off = river.a1 * std::sin(river.k1 * u + river.p1) + river.a2 * std::sin(river.k2 * u + river.p2);
            const float slope = river.a1 * river.k1 * std::cos(river.k1 * u + river.p1) + river.a2 * river.k2 * std::cos(river.k2 * u + river.p2);
            d = std::abs(glm::dot(q, river.across) - off) / std::sqrt(1.0f + slope * slope);
            half = RIVER_HALF * (1.0f + 0.25f * std::sin(0.9f * u + river.p2));
        }
        float riverLevel(float u) const { return river.level - river.fall * u; }
        // The river's cut: positive where the ground may stay (below the bed and its banks; above a cave's roof).
        float riverKeeps(vec3 p) const {
            float u, d, half;
            riverPlace(p, u, d, half);
            const float r = std::sqrt(p.x * p.x + p.z * p.z);
            if (r > RIVER_CAVE_TO) return std::numeric_limits<float>::max();   // the caves end in the cliffs
            const float level = riverLevel(u);
            // The bed: a U to the depth in the middle, then the banks rising at RIVER_BANK.
            const float t = d / half;
            const float bed = t < 1.0f ? level - RIVER_DEPTH * (1.0f - t * t) : level + (d - half) * RIVER_BANK;
            // Toward the cliffs a roof comes down to the cave's height over the water, arched across.
            const float arch = 1.0f - (d / (1.3f * half)) * (d / (1.3f * half));
            const float roof = level + RIVER_CAVE * arch + 4.0f * std::max(0.0f, RIVER_CAVE_FROM - r);
            return std::max(bed - p.y, p.y - roof);
        }
        // Metres from the water's edge, across (negative in it; far away with no river).
        float riverBank(vec3 p) const {
            if (!river.on) return std::numeric_limits<float>::max();
            float u, d, half;
            riverPlace(p, u, d, half);
            return d - half;
        }
        float riverCut(float v, vec3 p) const { return river.on ? std::min(v, riverKeeps(p)) : v; }
        // In the water (its channel, below its surface).
        bool inRiver(vec3 p, float margin = 0.0f) const {
            if (!river.on) return false;
            float u, d, half;
            riverPlace(p, u, d, half);
            return d < half + margin && p.y < riverLevel(u) + margin;
        }
        // The course from the seed, and the water's level from the ground along it: below the lowest ground in the
        // basin by a little, so the bed is cut everywhere and the banks never stand over the water.
        void planRiver() {
            Rng g{seed * 2654435761u + 911u};   // its own stream: the rest of the island is drawn as before
            const float angle = g.range(0.0f, 3.1416f);
            river.along = vec2(std::cos(angle), std::sin(angle));
            river.across = vec2(-river.along.y, river.along.x);
            river.through = vec2(g.range(-0.4f, 0.4f), g.range(-0.4f, 0.4f));
            river.a1 = g.range(0.25f, 0.45f); river.k1 = 6.2832f / g.range(2.6f, 3.6f); river.p1 = g.range(0.0f, 6.2832f);
            river.a2 = g.range(0.08f, 0.18f); river.k2 = 6.2832f / g.range(1.0f, 1.6f); river.p2 = g.range(0.0f, 6.2832f);
            river.on = false;
            float lowest = std::numeric_limits<float>::max();
            for (float u = -2.6f; u <= 2.6f; u += 0.05f) {
                const vec2 c = river.through + river.along * u +
                               river.across * (river.a1 * std::sin(river.k1 * u + river.p1) + river.a2 * std::sin(river.k2 * u + river.p2));
                if (glm::length(c) > RIVER_CAVE_FROM) continue;
                float y = 2.0f;
                while (y > -1.5f && density(vec3(c.x, y, c.y), 0.05f) <= 0.0f) y -= 0.01f;
                if (y <= -1.5f) continue;   // a hole through the island: the water passes over it
                lowest = std::min(lowest, y + river.fall * u);
            }
            if (lowest == std::numeric_limits<float>::max()) return;   // no ground on the course: no river
            river.level = lowest - 0.03f;
            river.on = true;
        }

        // The density without the scanned models: the island's (or --boulders' floor), the river cut.
        float terrainAt(vec3 p, float shortest) const {
            return bouldersOnly ? std::min(-p.y, p.y + 0.1f) : riverCut(shapes(p) + noise(p, shortest), p);
        }
        float density(vec3 p, float shortest) const {
            if (bouldersOnly) return std::max(terrainAt(p, shortest), modelsAt(p));
            evaluations()++;
            return std::max(riverCut(shapes(p) + noise(p, shortest), p), modelsAt(p));   // a scanned model keeps its own shape
        }
        // density() at points[0..n), n at most 8: eight at a time where the CPU can (useSimd), the same values.
        void densities(const vec3* points, int n, float* out, float shortest) const {
#if ULTRA_X86
            if (useSimd() && !bouldersOnly) { densities8(points, n, out, shortest); return; }
#endif
            for (int i = 0; i < n; i++) out[i] = density(points[i], shortest);
        }
#if ULTRA_X86
        // warp(), column() and noise() eight at a time: the scalar ones' operations, in their order.
        ULTRA_AVX2 V8 warp8(const V8& p) const {
            const __m256 wa = _mm256_set1_ps(WARP_WAVE_A), wb = _mm256_set1_ps(WARP_WAVE_B);
            const __m256 ax = _mm256_div_ps(p.x, wa), ay = _mm256_div_ps(p.y, wa), az = _mm256_div_ps(p.z, wa);
            const __m256 bx = _mm256_div_ps(p.x, wb), by = _mm256_div_ps(p.y, wb), bz = _mm256_div_ps(p.z, wb);
            const __m256 ka = _mm256_set1_ps(WARP_A), kb = _mm256_set1_ps(WARP_B);
            V8 w;
            w.x = _mm256_add_ps(_mm256_add_ps(p.x, _mm256_mul_ps(ka, perlin8(ax, ay, az, seed + 101u))), _mm256_mul_ps(kb, perlin8(bx, by, bz, seed + 104u)));
            w.y = _mm256_add_ps(_mm256_add_ps(p.y, _mm256_mul_ps(ka, perlin8(ax, ay, az, seed + 102u))), _mm256_mul_ps(kb, perlin8(bx, by, bz, seed + 105u)));
            w.z = _mm256_add_ps(_mm256_add_ps(p.z, _mm256_mul_ps(ka, perlin8(ax, ay, az, seed + 103u))), _mm256_mul_ps(kb, perlin8(bx, by, bz, seed + 106u)));
            return w;
        }
        ULTRA_AVX2 void column8(__m256 x, __m256 z, __m256& top, __m256& edge, __m256& under) const {
            const __m256 r = _mm256_sqrt_ps(_mm256_add_ps(_mm256_mul_ps(x, x), _mm256_mul_ps(z, z)));
            const __m256 rs = _mm256_div_ps(r, _mm256_set1_ps(SPAN));
            const __m256 dome = _mm256_sub_ps(_mm256_set1_ps(1.0f), _mm256_div_ps(_mm256_mul_ps(rs, rs), _mm256_set1_ps(2.3f * 2.3f)));
            const __m256 n5 = perlin8(_mm256_div_ps(x, _mm256_set1_ps(0.7f)), _mm256_set1_ps(1.5f), _mm256_div_ps(z, _mm256_set1_ps(0.7f)), seed + 5u);
            top = _mm256_add_ps(_mm256_mul_ps(_mm256_set1_ps(0.2f), _mm256_max_ps(dome, _mm256_setzero_ps())), _mm256_mul_ps(_mm256_set1_ps(0.035f), n5));
            const __m256 n3 = perlin8(_mm256_div_ps(x, _mm256_set1_ps(2.2f)), _mm256_set1_ps(5.5f), _mm256_div_ps(z, _mm256_set1_ps(2.2f)), seed + 3u);
            edge = _mm256_sub_ps(_mm256_mul_ps(_mm256_set1_ps(SPAN), _mm256_add_ps(_mm256_set1_ps(1.9f), _mm256_mul_ps(_mm256_set1_ps(0.35f), n3))), r);
            const __m256 n9 = perlin8(_mm256_div_ps(x, _mm256_set1_ps(0.9f)), _mm256_set1_ps(9.5f), _mm256_div_ps(z, _mm256_set1_ps(0.9f)), seed + 9u);
            under = _mm256_add_ps(_mm256_add_ps(_mm256_set1_ps(-1.5f), _mm256_mul_ps(_mm256_set1_ps(0.7f), rs)), _mm256_mul_ps(_mm256_set1_ps(0.15f), n9));
        }
        ULTRA_AVX2 __m256 noise8(const V8& p, float shortest) const {
            __m256 d = _mm256_setzero_ps();
            float amp = AMPLITUDE, wave = WAVE;
            for (uint32_t i = 0; wave >= shortest && wave >= finest; i++) {
                const __m256 k = _mm256_set1_ps(wave);
                const __m256 n = perlin8(_mm256_div_ps(p.x, k), _mm256_div_ps(p.y, k), _mm256_div_ps(p.z, k), seed + 7919u * (i + 3));
                d = _mm256_add_ps(d, _mm256_mul_ps(_mm256_set1_ps(amp), n));
                amp *= GAIN;
                wave *= 0.5f;
            }
            return d;
        }
        ULTRA_AVX2 void densities8(const vec3* points, int n, float* out, float shortest) const {
            alignas(32) float px[8], py[8], pz[8];
            for (int i = 0; i < 8; i++) {
                const vec3& q = points[i < n ? i : 0];   // spare lanes repeat the first point
                px[i] = q.x; py[i] = q.y; pz[i] = q.z;
            }
            const V8 p{_mm256_load_ps(px), _mm256_load_ps(py), _mm256_load_ps(pz)};
            const V8 w = warp8(p);
            __m256 top, edge, under;
            column8(w.x, w.z, top, edge, under);
            alignas(32) float nz[8];
            _mm256_store_ps(nz, _mm256_add_ps(shapesAt8(w, top, edge, under), noise8(p, shortest)));
            for (int i = 0; i < n; i++) {
                const float v = riverCut(nz[i], points[i]);   // scalar, as density(): the paths stay bit for bit
                out[i] = modelCells.empty() ? v : std::max(v, modelsAt(points[i]));
            }
            evaluations() += uint64_t(n);
        }

        // std::min(a, b) and std::max(a, b) exactly ((b < a) ? b : a, (a < b) ? b : a), signed zeros included.
        ULTRA_AVX2 static __m256 min8(__m256 a, __m256 b) { return _mm256_min_ps(b, a); }
        ULTRA_AVX2 static __m256 max8(__m256 a, __m256 b) { return _mm256_max_ps(b, a); }
        ULTRA_AVX2 static __m256 abs8(__m256 a) { return _mm256_andnot_ps(_mm256_set1_ps(-0.0f), a); }
        ULTRA_AVX2 static __m256 length8(__m256 x, __m256 y, __m256 z) {
            return _mm256_sqrt_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(x, x), _mm256_mul_ps(y, y)), _mm256_mul_ps(z, z)));
        }
        ULTRA_AVX2 static __m256 dot8(__m256 x, __m256 y, __m256 z, vec3 v) {
            return _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(x, _mm256_set1_ps(v.x)), _mm256_mul_ps(y, _mm256_set1_ps(v.y))),
                                 _mm256_mul_ps(z, _mm256_set1_ps(v.z)));
        }

        // wall() eight at a time.
        ULTRA_AVX2 __m256 wall8(const V8& w) const {
            const __m256 r = _mm256_sqrt_ps(_mm256_add_ps(_mm256_mul_ps(w.x, w.x), _mm256_mul_ps(w.z, w.z)));
            const __m256 away = _mm256_cmp_ps(r, _mm256_set1_ps(1e-4f), _CMP_GT_OQ);
            const __m256 cx = _mm256_blendv_ps(_mm256_set1_ps(1.0f), _mm256_div_ps(w.x, r), away);
            const __m256 cz = _mm256_blendv_ps(_mm256_setzero_ps(), _mm256_div_ps(w.z, r), away);
            auto around = [&](float k, __m256 y, uint32_t salt) ULTRA_AVX2_LAMBDA {
                const __m256 kk = _mm256_set1_ps(k);
                return perlin8(_mm256_mul_ps(cx, kk), y, _mm256_mul_ps(cz, kk), seed + salt);
            };
            const __m256 fracture = _mm256_sub_ps(_mm256_mul_ps(_mm256_set1_ps(0.14f), abs8(around(14.0f, _mm256_div_ps(w.y, _mm256_set1_ps(0.8f)), 227u))),
                                                  _mm256_set1_ps(0.05f));
            const __m256 bed = _mm256_add_ps(_mm256_div_ps(w.y, _mm256_set1_ps(0.2f)),
                                             _mm256_mul_ps(_mm256_set1_ps(0.5f), around(2.5f, _mm256_set1_ps(11.5f), 229u)));
            const __m256 f = _mm256_sub_ps(bed, _mm256_floor_ps(bed));
            const __m256 rising = _mm256_cmp_ps(f, _mm256_set1_ps(0.2f), _CMP_LT_OQ);
            const __m256 ledge = _mm256_mul_ps(_mm256_set1_ps(0.07f),
                                               _mm256_blendv_ps(_mm256_div_ps(_mm256_sub_ps(_mm256_set1_ps(1.0f), f), _mm256_set1_ps(0.8f)),
                                                                _mm256_div_ps(f, _mm256_set1_ps(0.2f)), rising));
            const __m256 inner = _mm256_sub_ps(_mm256_add_ps(_mm256_add_ps(_mm256_add_ps(_mm256_set1_ps(WALL_IN),
                                                                                          _mm256_mul_ps(_mm256_set1_ps(0.3f), around(1.3f, _mm256_set1_ps(0.5f), 211u))),
                                                                            _mm256_mul_ps(_mm256_set1_ps(0.12f), w.y)),
                                                              fracture),
                                               ledge);
            const __m256 outer = _mm256_sub_ps(_mm256_sub_ps(_mm256_add_ps(_mm256_set1_ps(WALL_IN + WALL_THICK),
                                                                           _mm256_mul_ps(_mm256_set1_ps(0.2f), around(1.7f, _mm256_set1_ps(2.5f), 213u))),
                                                             _mm256_mul_ps(_mm256_set1_ps(0.3f), w.y)),
                                               _mm256_mul_ps(_mm256_set1_ps(0.8f), fracture));
            const __m256 crags = _mm256_sub_ps(_mm256_mul_ps(_mm256_set1_ps(0.3f), _mm256_sub_ps(_mm256_set1_ps(1.0f), abs8(around(9.0f, _mm256_set1_ps(13.5f), 233u)))),
                                               _mm256_set1_ps(0.15f));
            const __m256 top = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(_mm256_set1_ps(1.35f), _mm256_mul_ps(_mm256_set1_ps(0.6f), around(1.5f, _mm256_set1_ps(4.5f), 217u))),
                                                           _mm256_mul_ps(_mm256_set1_ps(0.3f), around(4.0f, _mm256_set1_ps(6.5f), 219u))),
                                             crags);
            const __m256 bottom = _mm256_add_ps(_mm256_set1_ps(-1.2f), _mm256_mul_ps(_mm256_set1_ps(0.25f), around(2.0f, _mm256_set1_ps(8.5f), 223u)));
            return min8(min8(_mm256_sub_ps(r, inner), _mm256_sub_ps(outer, r)), min8(_mm256_sub_ps(top, w.y), _mm256_sub_ps(w.y, bottom)));
        }

        // shapesAt() eight at a time: the blobs and holes wide when all eight points share a cell (the usual case:
        // a batch is a brick's corners or an octant's centres), a lane at a time otherwise.
        ULTRA_AVX2 __m256 shapesAt8(const V8& w, __m256 top, __m256 edge, __m256 under) const {
            alignas(32) float wx[8], wy[8], wz[8];
            _mm256_store_ps(wx, w.x); _mm256_store_ps(wy, w.y); _mm256_store_ps(wz, w.z);
            size_t cells[8];
            bool same = true;
            for (int i = 0; i < 8; i++) {
                bool inside = false;
                cells[i] = shapeCell(vec3(wx[i], wy[i], wz[i]), inside);
                same = same && inside && cells[i] == cells[0];
            }
            __m256 blob, hole;
            if (same) {
                blob = _mm256_set1_ps(-SHAPE_REACH);
                for (uint16_t i : blobCells[cells[0]]) {
                    const Sphere& b = blobs[i];
                    const __m256 l = length8(_mm256_sub_ps(w.x, _mm256_set1_ps(b.c.x)), _mm256_sub_ps(w.y, _mm256_set1_ps(b.c.y)), _mm256_sub_ps(w.z, _mm256_set1_ps(b.c.z)));
                    blob = max8(blob, _mm256_sub_ps(_mm256_set1_ps(b.r), l));
                }
                hole = _mm256_set1_ps(SHAPE_REACH);
                for (uint16_t i : holeCells[cells[0]]) {
                    const Sphere& h = holes[i];
                    const __m256 l = length8(_mm256_sub_ps(w.x, _mm256_set1_ps(h.c.x)), _mm256_sub_ps(w.y, _mm256_set1_ps(h.c.y)), _mm256_sub_ps(w.z, _mm256_set1_ps(h.c.z)));
                    hole = min8(hole, _mm256_sub_ps(l, _mm256_set1_ps(h.r)));
                }
            } else {
                alignas(32) float bl[8], ho[8];
                for (int i = 0; i < 8; i++) {
                    bool inside = false;
                    const vec3 p(wx[i], wy[i], wz[i]);
                    const size_t cell = shapeCell(p, inside);
                    bl[i] = blobsAt(p, cell, inside);
                    ho[i] = holesAt(p, cell, inside);
                }
                blob = _mm256_load_ps(bl);
                hole = _mm256_load_ps(ho);
            }
            __m256 ring = _mm256_set1_ps(-SHAPE_REACH);
            for (const Ring& g : rings) {
                const __m256 qx = _mm256_sub_ps(w.x, _mm256_set1_ps(g.c.x)), qy = _mm256_sub_ps(w.y, _mm256_set1_ps(g.c.y)), qz = _mm256_sub_ps(w.z, _mm256_set1_ps(g.c.z));
                const __m256 a = dot8(qx, qy, qz, g.u), b = dot8(qx, qy, qz, g.v), n = dot8(qx, qy, qz, g.n);
                const __m256 round = _mm256_sub_ps(_mm256_sqrt_ps(_mm256_add_ps(_mm256_mul_ps(a, a), _mm256_mul_ps(b, b))), _mm256_set1_ps(g.radius));
                ring = max8(ring, _mm256_sub_ps(_mm256_set1_ps(g.thick), _mm256_sqrt_ps(_mm256_add_ps(_mm256_mul_ps(round, round), _mm256_mul_ps(n, n)))));
            }
            const __m256 island = min8(min8(_mm256_sub_ps(top, w.y), _mm256_sub_ps(w.y, under)), edge);
            const __m256 rest = max8(max8(island, blob), ring);
            const __m256 r = _mm256_sqrt_ps(_mm256_add_ps(_mm256_mul_ps(w.x, w.x), _mm256_mul_ps(w.z, w.z)));
            const float least = WALL_IN - 0.3f * PERLIN_RANGE - 0.05f - 0.07f;
            const __m256 wallMost = _mm256_sub_ps(r, _mm256_add_ps(_mm256_set1_ps(least), _mm256_mul_ps(_mm256_set1_ps(0.12f), w.y)));
            const __m256 skip = _mm256_cmp_ps(wallMost, rest, _CMP_LE_OQ);
            __m256 solid = rest;
            if (_mm256_movemask_ps(skip) != 0xFF) solid = _mm256_blendv_ps(max8(rest, wall8(w)), rest, skip);
            return min8(solid, hole);
        }
#endif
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
            if (mottled) shade += 0.14f * perlin(p.x / 0.03f, p.y / 0.03f, p.z / 0.03f, seed + 57u) +
                                  0.09f * perlin(p.x / 0.009f, p.y / 0.009f, p.z / 0.009f, seed + 58u) +
                                  0.12f * perlin(p.x / 0.15f, p.y / 0.15f, p.z / 0.15f, seed + 56u);
            return {family, shade};
        }

        // ---- Building ----

        void build(unsigned threads) {
            Rng g{seed * 2654435761u + 1u};
            shapesFrom(g);
            indexShapes();
            if (!bouldersOnly) planRiver();
            placeModels();
            if (bouldersOnly) {
                prims.clear();
                plants.clear();
                primPlant.clear();
                primUnit.clear();
                low = vec3(-HALF, BOTTOM, -HALF);
                high = vec3(HALF, TOP, HALF);
                if (lab) {   // the meadow's own rule over a small square of the floor, and one bush
                    const float step = 0.02f;
                    std::vector<vec3> trees, bushes;
                    auto never = [](const std::vector<vec3>&, vec3, float) { return false; };
                    for (float z = -LAB_HALF; z < LAB_HALF; z += step)
                        for (float x = -LAB_HALF; x < LAB_HALF; x += step)
                            ground(g, vec3(x + 0.5f * step, 0.0f, z + 0.5f * step), vec3(0.0f, 1.0f, 0.0f), step, trees, bushes, never);
                    const vec3 root(0.08f, -0.02f, -0.06f);
                    asPlant(TREE, root, [&] { tree(g, root, 0.09f, 0.011f, 4, true); });
                    primPlant.resize(prims.size(), NO_PLANT);
                    primUnit.resize(prims.size(), 0);
                    low = vec3(-0.5f, -0.1f, -0.5f);
                    high = vec3(0.5f, 0.4f, 0.5f);
                }
                indexPrims();
                return;
            }

            // Every column's surfaces, on a 2 cm grid, scanned from the top on `threads` threads.
            struct Hit { vec3 p, n; };
            const float step = 0.02f;
            const int side = int(2.0f * HALF / step);
            std::vector<std::vector<Hit>> rows(size_t(side) * side);
            std::atomic<int> nextRow{0};
            auto scanRows = [&] {
                for (int z; (z = nextRow++) < side;)
                    for (int x = 0; x < side; x++)
                        for (const vec3& p : surfaces(-HALF + (float(x) + 0.5f) * step, -HALF + (float(z) + 0.5f) * step))
                            rows[size_t(x + side * z)].push_back({p, normal(p, 0.015f)});
            };
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < std::max(1u, threads); t++) pool.emplace_back(scanRows);
            for (std::thread& t : pool) t.join();

            prims.clear();
            plants.clear();
            primPlant.clear();
            primUnit.clear();
            units = 0;
            std::vector<vec3> treeSites, bushSites;
            struct Site { vec3 p, n; };
            std::vector<Site> heroSites;
            auto clear = [](const std::vector<vec3>& sites, vec3 p, float gap) {
                for (const vec3& s : sites) if (glm::length(s - p) < gap) return false;
                return true;
            };
            for (const auto& hits : rows)
                for (const Hit& h : hits) {
                    const bool heroHere = crystalZone(h.p) > 0.8f &&
                                          ((h.n.y > 0.6f && g.next() < 0.0012f) || (std::abs(h.n.y) < 0.5f && g.next() < 0.012f));
                    if (heroHere && heroSites.size() < 22) {
                        bool spaced = clear(treeSites, h.p, 0.5f);
                        for (const Site& s : heroSites) spaced = spaced && glm::length(s.p - h.p) > 0.9f;
                        if (spaced) heroSites.push_back({h.p, h.n});
                    }
                    if (h.n.y > 0.5f) ground(g, h.p, h.n, step, treeSites, bushSites, clear);
                    else if (h.n.y < -0.3f) ceiling(g, h.p, h.n);
                    else if (g.next() < 0.03f * crystalZone(h.p)) crystals(g, h.p, h.n);
                }
            for (const Site& s : heroSites) heroCrystals(g, s.p, s.n);
            for (const vec3& s : treeSites) {
                const vec3 root = s - vec3(0.0f, 0.06f, 0.0f);
                asPlant(TREE, root, [&] { tree(g, root, g.range(0.28f, 0.5f), g.range(0.04f, 0.065f), g.next() < 0.5f ? 6 : 5, false); });
            }
            for (const vec3& s : bushSites) {
                const vec3 root = s - vec3(0.0f, 0.02f, 0.0f);
                asPlant(TREE, root, [&] { tree(g, root, g.range(0.06f, 0.11f), g.range(0.008f, 0.013f), 4, true); });
            }
            primPlant.resize(prims.size(), NO_PLANT);
            primUnit.resize(prims.size(), 0);

            low = vec3(-HALF, BOTTOM, -HALF);
            high = vec3(HALF, TOP, HALF);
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
            const float shortest = 0.015f, s = slope(shortest, std::sqrt(x * x + z * z));
            float y = TOP, d = density(vec3(x, y, z), shortest);
            for (int i = 0; i < 4000 && y > BOTTOM; i++) {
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
            // The middle is kept open (lumps and floating rocks toward the walls), so a view across the basin
            // shows how big it is.
            auto onRing = [&](float inner, float outer) {
                const float a = g.range(0.0f, 6.2832f), r = std::sqrt(g.range(inner * inner, outer * outer));
                return std::pair<float, float>{r * std::cos(a), r * std::sin(a)};
            };
            for (int i = 0; i < 28; i++) {   // fused to the top: lumps and overhangs
                const auto [x, z] = onRing(1.9f, 3.1f);
                blobs.push_back({vec3(x, column(x, z).top + g.range(-0.1f, 0.25f), z), g.range(0.15f, 0.42f)});
            }
            for (int i = 0; i < 12; i++) {   // floating, with satellites
                const auto [x, z] = onRing(1.8f, 3.0f);
                const Sphere s{vec3(x, g.range(1.0f, 2.2f), z), g.range(0.12f, 0.32f)};
                blobs.push_back(s);
                for (int k = int(g.range(0.0f, 3.0f)); k > 0; k--)
                    blobs.push_back({s.c + glm::normalize(g.inBall() + vec3(0.0f, 0.001f, 0.0f)) * s.r * 0.9f, s.r * g.range(0.35f, 0.65f)});
            }
            for (int i = 0; i < 40; i++) {   // hanging under it
                const auto [x, z] = onDisc(2.8f);
                blobs.push_back({vec3(x, column(x, z).under - g.range(-0.05f, 0.2f), z), g.range(0.15f, 0.4f)});
            }
            for (int i = 0; i < 30; i++) {   // bulging from the wall's foot, outside
                const float a = g.range(0.0f, 6.2832f), r = g.range(WALL_IN + 0.7f, WALL_IN + 1.1f);
                blobs.push_back({vec3(r * std::cos(a), g.range(-0.5f, 0.15f), r * std::sin(a)), g.range(0.18f, 0.38f)});
            }
            for (int i = 0; i < 30; i++) {   // holes through it all: caves into the wall, windows through it
                const auto [x, z] = onRing(1.5f, 4.0f);
                holes.push_back({vec3(x, g.range(-0.7f, 0.5f), z), g.range(0.08f, 0.3f)});
            }
            auto ring = [&](vec3 c, vec3 n, float radius, float thick) {
                n = glm::normalize(n);
                const vec3 u = glm::normalize(glm::cross(n, std::abs(n.y) < 0.9f ? vec3(0, 1, 0) : vec3(1, 0, 0)));
                rings.push_back({c, u, glm::cross(n, u), n, radius, thick});
            };
            ring(vec3(0.3f, column(0.3f, -0.35f).top - 0.1f, -0.35f), vec3(-0.39f, 0.0f, 0.92f), 0.65f, 0.13f);   // an arch
            ring(vec3(-0.7f, 1.35f, 0.6f), vec3(0.4f, 0.8f, 0.3f), 0.38f, 0.06f);                                // tilted, floating
            ring(vec3(1.6f, -0.45f, -1.0f), vec3(0.8f, 0.2f, 0.5f), 0.42f, 0.09f);                               // through the floor
            ring(vec3(-2.0f, column(-2.0f, -1.4f).top - 0.15f, -1.4f), vec3(0.6f, 0.0f, -0.8f), 0.8f, 0.15f);  // a second arch
            ring(vec3(2.3f, 1.9f, 1.6f), vec3(-0.3f, 0.9f, 0.4f), 0.5f, 0.07f);                                // floating
            ring(vec3(-3.4f, 1.0f, 1.4f), vec3(0.3f, 0.1f, 0.95f), 0.7f, 0.14f);                               // out of the wall
        }

        void indexShapes() {
            shapeLow = vec3(-HALF - 0.6f, BOTTOM - 0.4f, -HALF - 0.6f);
            shapeDims = ivec3(glm::ceil(vec3(2.0f * HALF + 1.2f, TOP - BOTTOM + 0.8f, 2.0f * HALF + 1.2f) / SHAPE_CELL));
            const size_t n = size_t(shapeDims.x) * shapeDims.y * shapeDims.z;
            blobCells.assign(n, {});
            holeCells.assign(n, {});
            for (int z = 0; z < shapeDims.z; z++)
                for (int y = 0; y < shapeDims.y; y++)
                    for (int x = 0; x < shapeDims.x; x++) {
                        const vec3 lo = shapeLow + vec3(x, y, z) * SHAPE_CELL, hi = lo + vec3(SHAPE_CELL);
                        const size_t k = size_t(x + shapeDims.x * (y + shapeDims.y * z));
                        auto reaches = [&](const Sphere& s) { return glm::length(glm::clamp(s.c, lo, hi) - s.c) <= s.r + SHAPE_REACH; };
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
        void leaf(vec3 c, vec3 n, vec3 axis, float length, float width, int family, float shade, int sprite = -1) {
            Prim p;
            p.kind = Prim::LEAF;
            p.family = uint8_t(family);
            p.a = c; p.b = glm::normalize(n);
            p.axis = glm::normalize(axis - p.b * glm::dot(axis, p.b) + vec3(1e-4f, 0.0f, 0.0f));
            p.ra = length; p.rb = width; p.shadeA = p.shadeB = shade;
            if (sprite >= 0) {   // as wide as the scanned outline, whatever was asked
                p.variant = uint8_t(sprite + 1);
                p.rb = length * leafSprites().all[size_t(sprite)].aspect;
            }
            prims.push_back(p);
        }

        // Scanned boulders (solids) about the basin: each on the ground where it falls, turned any way (mostly
        // upright, a few tumbled), at a third to two thirds of the scan's size, sunk a third of its height.
        void placeModels() {
            placed.clear();
            if (solids.empty()) return;
            Rng g{seed * 2246822519u + 77u};   // its own stream: the rest of the island is drawn the same
            constexpr int BOULDERS = 16;
            for (int i = 0; i < BOULDERS * 4 && int(placed.size()) < BOULDERS; i++) {
                const SolidModel& model = bouldersOnly ? *solids[size_t(i) % solids.size()]
                                                       : *solids[size_t(g.range(0.0f, float(solids.size()) - 0.001f))];
                const float r = 2.9f * std::sqrt(g.next()), a = g.range(0.0f, 6.2832f);
                // --boulders: a 4 x 4 grid, 1.3 m apart; each row a size (0.25 to 0.6), the last column tumbled.
                const float x = bouldersOnly ? (float(i % 4) - 1.5f) * 1.3f : r * std::cos(a);
                const float z = bouldersOnly ? (float(i / 4) - 1.5f) * 1.3f : r * std::sin(a);
                // The ground: down from above until solid.
                float y = 2.5f;
                while (y > -2.0f && density(vec3(x, y, z), 0.05f) <= 0.0f) y -= 0.02f;
                if (y <= -2.0f) continue;
                if (inRiver(vec3(x, y, z), 0.25f)) continue;   // the stream's stones are its own (below)
                float scale = g.range(0.25f, 0.6f);
                float yaw = g.range(0.0f, 6.2832f);
                float tilt = g.next() < 0.2f ? g.range(0.6f, 1.6f) : g.range(0.0f, 0.3f);
                if (bouldersOnly) {
                    scale = 0.25f + 0.35f * float(i / 4) / 3.0f;
                    yaw = 0.7f * float(i);
                    tilt = i % 4 == 3 ? 1.2f : 0.0f;
                }
                if (model.open) tilt = std::min(tilt, 0.3f);   // its open underside stays in the ground
                const vec3 axis = glm::normalize(vec3(std::cos(yaw), 0.0f, std::sin(yaw)));
                const glm::mat3 R = glm::mat3(glm::rotate(glm::mat4(1.0f), tilt, axis) * glm::rotate(glm::mat4(1.0f), yaw, vec3(0, 1, 0)));
                ModelInstance m;
                m.model = &model;
                m.scale = scale;
                m.toModel = glm::transpose(R) / scale;
                const float sink = model.lo.y + 0.33f * (model.hi.y - model.lo.y);   // model space: this height at the ground
                m.at = vec3(x, y, z) - R * vec3(0.0f, sink, 0.0f) * scale;
                // Its box: the model's (and its band) turned and scaled.
                m.lo = vec3(std::numeric_limits<float>::max());
                m.hi = vec3(std::numeric_limits<float>::lowest());
                const vec3 mlo = model.lo - vec3(model.band + model.cell), mhi = model.hi + vec3(model.band + model.cell);
                for (int k = 0; k < 8; k++) {
                    const vec3 c((k & 1) ? mhi.x : mlo.x, (k & 2) ? mhi.y : mlo.y, (k & 4) ? mhi.z : mlo.z);
                    const vec3 w = m.at + R * c * scale;
                    m.lo = glm::min(m.lo, w);
                    m.hi = glm::max(m.hi, w);
                }
                bool clear = true;   // apart from the others
                for (const ModelInstance& o : placed)
                    if (glm::length(vec2(o.at.x - m.at.x, o.at.z - m.at.z)) < 0.5f) clear = false;
                if (clear) placed.push_back(m);
            }
            // Stepping stones across the river: small boulders on its bed, their tops out of the water.
            if (river.on && !bouldersOnly) {
                Rng sg{seed * 3266489917u + 131u};
                for (float u = -1.8f + sg.range(0.0f, 0.6f); u < 1.8f; u += sg.range(0.9f, 1.5f)) {
                    const float off = river.a1 * std::sin(river.k1 * u + river.p1) + river.a2 * std::sin(river.k2 * u + river.p2);
                    const int stones = sg.next() < 0.5f ? 2 : 3;
                    for (int k = 0; k < stones; k++) {
                        const vec2 c = river.through + river.along * (u + sg.range(-0.06f, 0.06f)) +
                                       river.across * (off + (float(k) - 0.5f * float(stones - 1)) * 0.16f);
                        if (glm::length(c) > RIVER_CAVE_FROM - 0.2f) continue;
                        float y = 2.5f;
                        while (y > -2.0f && density(vec3(c.x, y, c.y), 0.05f) <= 0.0f) y -= 0.01f;
                        if (y <= -2.0f) continue;
                        const SolidModel& model = *solids[size_t(sg.range(0.0f, float(solids.size()) - 0.001f))];
                        const float height = model.hi.y - model.lo.y;
                        const float scale = sg.range(0.16f, 0.22f) / std::max(height, 0.05f);   // 16-22 cm tall
                        const float yaw = sg.range(0.0f, 6.2832f);
                        const glm::mat3 R = glm::mat3(glm::rotate(glm::mat4(1.0f), yaw, vec3(0, 1, 0)));
                        ModelInstance m;
                        m.model = &model;
                        m.scale = scale;
                        m.toModel = glm::transpose(R) / scale;
                        m.at = vec3(c.x, y, c.y) - R * vec3(0.0f, model.lo.y + 0.15f * height, 0.0f) * scale;
                        m.lo = vec3(std::numeric_limits<float>::max());
                        m.hi = vec3(std::numeric_limits<float>::lowest());
                        const vec3 mlo = model.lo - vec3(model.band + model.cell), mhi = model.hi + vec3(model.band + model.cell);
                        for (int q = 0; q < 8; q++) {
                            const vec3 corner((q & 1) ? mhi.x : mlo.x, (q & 2) ? mhi.y : mlo.y, (q & 4) ? mhi.z : mlo.z);
                            const vec3 w = m.at + R * corner * scale;
                            m.lo = glm::min(m.lo, w);
                            m.hi = glm::max(m.hi, w);
                        }
                        placed.push_back(m);
                    }
                }
            }
            indexModels();
        }

        // A small plant (grass, a flower, a fern) as one plant: `root` worked out first, as it was before plants were
        // kept, so the generator draws the same numbers in the same order.
        template <typename Grow>
        void herb(vec3 root, Grow&& grow) { asPlant(HERB, root, [&] { grow(root); }); }
        // What stands on a surface facing up, around p (one 2 cm column's worth).
        template <typename Clear>
        void ground(Rng& g, vec3 p, vec3 n, float step, std::vector<vec3>& trees, std::vector<vec3>& bushes, Clear clear) {
            if (modelsAt(p) > -0.01f) return;   // a scanned boulder's top: bare
            if (inRiver(p, 0.01f)) return;        // the river's bed: nothing grows in the water
            const float bank = riverBank(p);      // metres from the water's edge
            if (bank < 0.12f) {                   // its edge: reeds, pebbles, moss-dark sedge
                auto at = [&](float sink) {
                    const float dx = g.range(-0.5f, 0.5f) * step, dz = g.range(-0.5f, 0.5f) * step;
                    return vec3(p.x + dx, p.y - (n.x * dx + n.z * dz) / n.y, p.z + dz) - n * sink;
                };
                if (g.next() < 0.05f) herb(at(0.006f), [&](vec3 r_) { reeds(g, r_, n); });
                if (g.next() < 0.06f) herb(at(0.004f), [&](vec3 r_) { sedge(g, r_, n); });
                if (g.next() < 0.5f) pebble(g, at(0.0f));
                if (g.next() < 0.08f) herb(at(0.003f), [&](vec3 r_) { clover(g, r_, n); });
                return;
            }
            const float meadow = perlin(p.x / 0.5f, p.y / 0.5f, p.z / 0.5f, seed + 61u) + 0.4f * perlin(p.x / 0.12f, p.y / 0.12f, p.z / 0.12f, seed + 67u);
            auto onSurface = [&](float dx, float dz, float sink) {   // a point of the surface's tangent plane, sunk
                return vec3(p.x + dx, p.y - (n.x * dx + n.z * dz) / n.y, p.z + dz) - n * sink;
            };
            if (n.y > 0.85f && bank > 0.5f && g.next() < 0.0009f && clear(trees, p, 0.7f)) trees.push_back(p);
            if (n.y > 0.75f && g.next() < 0.004f && clear(bushes, p, 0.25f) && clear(trees, p, 0.3f)) bushes.push_back(p);
            if (meadow > -0.35f) {
                // The meadow in patches, each mostly one cover -- clover, leaf rosettes, sedge or fine grass -- with
                // a blade here and there between: a lawn of separate blades in every 2 cm read as noise.
                const float cover = perlin(p.x / 0.3f, p.y / 0.3f, p.z / 0.3f, seed + 263u) + 0.3f * perlin(p.x / 0.1f, p.y / 0.1f, p.z / 0.1f, seed + 269u);
                const float lush = std::clamp(meadow + 0.45f, 0.2f, 1.0f);
                auto anywhere = [&] { return onSurface(g.range(-0.5f, 0.5f) * step, g.range(-0.5f, 0.5f) * step, 0.004f); };
                if (cover < -0.3f) {                                     // clover
                    if (g.next() < 0.16f) herb(onSurface(0.0f, 0.0f, 0.003f), [&](vec3 r_) { clover(g, r_, n); });
                } else if (cover < 0.0f) {                               // rosettes, flat to the ground
                    if (g.next() < 0.05f) herb(onSurface(0.0f, 0.0f, 0.002f), [&](vec3 r_) { rosette(g, r_, n); });
                    if (g.next() < 0.05f) herb(onSurface(0.0f, 0.0f, 0.003f), [&](vec3 r_) { clover(g, r_, n); });
                } else if (cover < 0.3f) {                               // sedge
                    if (g.next() < 0.07f) herb(anywhere(), [&](vec3 r_) { sedge(g, r_, n); });
                } else {                                                 // fine grass
                    if (g.next() < 0.5f) herb(anywhere(), [&](vec3 r_) { blade(g, r_, n, 0.35f * lush, 0.7f); });
                }
                if (g.next() < 0.15f) herb(anywhere(), [&](vec3 r_) { blade(g, r_, n, lush); });
                if (g.next() < 0.012f) herb(onSurface(0.0f, 0.0f, 0.005f), [&](vec3 r_) { flower(g, r_, n); });
                if (g.next() < 0.003f) herb(onSurface(0.0f, 0.0f, 0.004f), [&](vec3 r_) { tuft(g, r_, n); });
                if (n.y > 0.7f && g.next() < 0.003f) herb(onSurface(0.0f, 0.0f, 0.006f), [&](vec3 r_) { fern(g, r_, n); });
            } else {
                if (n.y > 0.7f && g.next() < 0.008f) herb(onSurface(0.0f, 0.0f, 0.006f), [&](vec3 r_) { fern(g, r_, n); });
                if (g.next() < 0.01f) herb(onSurface(0.0f, 0.0f, 0.003f), [&](vec3 r_) { clover(g, r_, n); });
                if (g.next() < 0.35f) pebble(g, onSurface(g.range(-0.5f, 0.5f) * step, g.range(-0.5f, 0.5f) * step, 0.0f));
                if (g.next() < 0.03f) mushrooms(g, onSurface(0.0f, 0.0f, 0.004f), n);
                if (g.next() < 0.012f * crystalZone(p)) crystals(g, p, n);
            }
        }
        void ceiling(Rng& g, vec3 p, vec3 n) {
            if (g.next() < 0.05f) asPlant(VINE, p - n * 0.006f, [&] { vine(g, p - n * 0.006f); });
            if (g.next() < 0.018f * crystalZone(p)) crystals(g, p, n);
        }

        // A blade of grass: a flat strip, widest a little above the root and pointed at the tip, arching over
        // across its face and turning a little along its length.
        void blade(Rng& g, vec3 root, vec3 n, float lush, float tall = 1.0f, int family = GRASS, float widthScale = 1.0f) {
            const float h = tall * (0.025f + 0.045f * lush) * g.range(0.7f, 1.25f);
            const float yaw = g.range(0.0f, 6.2832f);
            const vec3 up = glm::normalize(vec3(0.0f, 1.0f, 0.0f) + 0.35f * n);
            const vec3 lean(std::cos(yaw), 0.0f, std::sin(yaw));
            const float bend = g.range(0.15f, 0.7f);
            const float tone = g.range(-0.14f, 0.14f);
            const float width = widthScale * g.range(0.0016f, 0.0028f);   // half the blade's width at its widest
            const float twist = g.range(-0.5f, 0.5f);        // radians, root to tip
            const vec3 flat = glm::normalize(glm::cross(up, lean));
            auto at = [&](float t) { return root + up * (h * t) + lean * (bend * h * t * t); };
            auto wide = [&](float t) { return width * std::min(1.0f, 0.55f + 3.0f * t) * std::pow(1.0f - t, 0.7f); };
            constexpr int PIECES = 5;
            for (int i = 0; i < PIECES; i++) {
                const float t0 = float(i) / PIECES, t1 = float(i + 1) / PIECES, tm = 0.5f * (t0 + t1);
                const vec3 dir = glm::normalize(at(t1) - at(t0));
                const float a = twist * tm;
                vec3 across = std::cos(a) * flat + std::sin(a) * glm::cross(dir, flat);
                across = glm::normalize(across - dir * glm::dot(across, dir));
                Prim p;
                p.kind = Prim::BLADE;
                p.family = uint8_t(family);
                p.a = at(t0); p.b = at(t1); p.axis = across;
                p.ra = wide(t0); p.rb = wide(t1);
                p.shadeA = 0.22f + tone + 0.5f * t0; p.shadeB = 0.22f + tone + 0.5f * t1;
                prims.push_back(p);
            }
        }
        // A fern: fronds arching out from one crown, each a stem with pairs of leaflets, smaller toward its tip.
        void fern(Rng& g, vec3 root, vec3 n) {
            static constexpr int GREENS[3] = {LEAF, LEAF_DARK, MOSS};
            const int family = GREENS[int(g.range(0.0f, 2.999f))];
            const int fronds = int(g.range(5.0f, 10.0f));
            const float size = g.range(0.08f, 0.22f), phase = g.range(0.0f, 6.2832f), tone = g.range(0.35f, 0.6f);
            const vec3 up = glm::normalize(vec3(0.0f, 1.0f, 0.0f) + 0.3f * n);
            for (int f = 0; f < fronds; f++) {
                const float a = phase + 6.2832f * float(f) / float(fronds) + g.range(-0.25f, 0.25f);
                const vec3 out(std::cos(a), 0.0f, std::sin(a));
                const float length = size * g.range(0.75f, 1.15f), rise = g.range(0.6f, 1.1f), droop = g.range(0.9f, 1.5f);
                auto at = [&](float t) { return root + (out * t + up * (rise * t - droop * t * t)) * length; };
                constexpr int PIECES = 6;
                for (int i = 0; i < PIECES; i++) {
                    const float t0 = float(i) / PIECES, t1 = float(i + 1) / PIECES;
                    capsule(at(t0), at(t1), 0.0011f, 0.0007f, family, tone - 0.1f, tone - 0.05f);
                }
                const vec3 side = glm::normalize(glm::cross(up, out));
                const int pairs = int(length / 0.009f);
                for (int i = 1; i < pairs; i++) {
                    const float t = float(i) / float(pairs);
                    const vec3 c = at(t), along = glm::normalize(at(std::min(t + 0.02f, 1.0f)) - at(std::max(t - 0.02f, 0.0f)));
                    const float l = length * 0.14f * (1.0f - 0.8f * t) + 0.003f;
                    const vec3 face = glm::normalize(glm::cross(along, side) * (glm::dot(glm::cross(along, side), up) < 0.0f ? -1.0f : 1.0f));
                    for (float sgn : {-1.0f, 1.0f}) {
                        const vec3 dir = glm::normalize(side * sgn + along * 0.35f);
                        leaf(c + dir * l, face, dir, l, l * 0.3f, family, tone + g.range(-0.08f, 0.08f));
                    }
                }
            }
        }
        // Clover: a patch of short stems, each with three round leaflets facing up.
        void clover(Rng& g, vec3 at, vec3 n) {
            const int stems = int(g.range(5.0f, 14.0f));
            const int family = g.next() < 0.5f ? GRASS : LEAF_LIGHT;
            for (int i = 0; i < stems; i++) {
                const vec3 root = at + vec3(g.range(-0.03f, 0.03f), 0.0f, g.range(-0.03f, 0.03f));
                const vec3 top = root + glm::normalize(n + 0.3f * g.inBall()) * g.range(0.008f, 0.025f);
                capsule(root, top, 0.0007f, 0.0006f, family, 0.35f, 0.4f);
                const float l = g.range(0.004f, 0.007f), phase = g.range(0.0f, 6.2832f), shade = g.range(0.4f, 0.65f);
                for (int k = 0; k < 3; k++) {
                    const float a = phase + 2.0944f * float(k);
                    const vec3 dir(std::cos(a), 0.0f, std::sin(a));
                    leaf(top + dir * l, vec3(0.0f, 1.0f, 0.0f) + 0.2f * dir, dir, l, l * 0.85f, family, shade);
                }
            }
        }
        // A tuft of tall grass: a fan of long blades from one root, taller than the lawn round it.
        void tuft(Rng& g, vec3 root, vec3 n) {
            const int blades = int(g.range(10.0f, 22.0f));
            for (int i = 0; i < blades; i++) blade(g, root + vec3(g.range(-0.006f, 0.006f), 0.0f, g.range(-0.006f, 0.006f)), n, 1.0f, g.range(1.8f, 3.2f));
        }
        // A rosette (plantain-like): broad leaves from one crown, lying almost flat on the ground.
        void rosette(Rng& g, vec3 at, vec3 n) {
            const int leaves = int(g.range(5.0f, 9.0f));
            const int family = g.next() < 0.6f ? LEAF_DARK : LEAF;
            const float size = g.range(0.015f, 0.035f), phase = g.range(0.0f, 6.2832f), shade = g.range(0.35f, 0.6f);
            const vec3 side = glm::normalize(glm::cross(n, std::abs(n.x) < 0.9f ? vec3(1, 0, 0) : vec3(0, 0, 1)));
            const vec3 other = glm::cross(n, side);
            for (int i = 0; i < leaves; i++) {
                const float a = phase + 6.2832f * float(i) / float(leaves) + g.range(-0.2f, 0.2f);
                const float l = size * g.range(0.7f, 1.1f), rise = g.range(0.1f, 0.35f);
                const vec3 dir = glm::normalize(std::cos(a) * side + std::sin(a) * other + rise * n);
                const vec3 face = glm::normalize(n - dir * glm::dot(n, dir));
                leaf(at + dir * l, face, dir, l, l * g.range(0.35f, 0.5f), family, shade + g.range(-0.06f, 0.06f));
            }
        }
        // Sedge: a small, stiff, dark tuft of narrow blades.
        void sedge(Rng& g, vec3 root, vec3 n) {
            const int blades = int(g.range(5.0f, 10.0f));
            const int family = g.next() < 0.5f ? LEAF_DARK : MOSS;
            for (int i = 0; i < blades; i++)
                blade(g, root + vec3(g.range(-0.004f, 0.004f), 0.0f, g.range(-0.004f, 0.004f)), n, 0.3f, g.range(0.8f, 1.4f), family, 0.6f);
        }
        // Reeds at the water's edge: a clump of tall, stiff, dark blades, some with a brown head.
        void reeds(Rng& g, vec3 root, vec3 n) {
            const int blades = int(g.range(4.0f, 9.0f));
            for (int i = 0; i < blades; i++)
                blade(g, root + vec3(g.range(-0.006f, 0.006f), 0.0f, g.range(-0.006f, 0.006f)), n, 0.4f, g.range(2.6f, 4.0f),
                      g.next() < 0.7f ? LEAF_DARK : GRASS, 0.8f);
            if (g.next() < 0.5f) {
                const vec3 top = root + vec3(g.range(-0.01f, 0.01f), g.range(0.14f, 0.22f), g.range(-0.01f, 0.01f));
                capsule(root, top, 0.0012f, 0.001f, GRASS, 0.35f, 0.4f);
                capsule(top, top + vec3(0.0f, 0.025f, 0.0f), 0.0035f, 0.003f, BARK, 0.4f, 0.5f);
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
                c.family = uint8_t(g.next() < 0.7f ? PETAL_RED : OCHRE);   // the caps share the red petals' family: water took theirs
                c.a = top - up * (stem * 0.08f);
                c.b = up;
                c.ra = stem * g.range(0.45f, 0.75f);
                c.rb = c.ra * g.range(0.45f, 0.8f);
                c.shadeA = c.shadeB = g.range(0.4f, 0.65f);
                prims.push_back(c);
            }
        }
        // The crystals' hue by where they grow: zones a couple of metres across, so a hollow is all violet and
        // the far wall amber.
        // Where crystals grow, 0..1: zones a metre or two across (a third of the island or so), not everywhere.
        float crystalZone(vec3 p) const {
            const float z = perlin(p.x / 1.3f, p.y / 1.3f, p.z / 1.3f, seed + 251u) + 0.35f * perlin(p.x / 0.45f, p.y / 0.45f, p.z / 0.45f, seed + 257u);
            return std::clamp((z - 0.15f) / 0.3f, 0.0f, 1.0f);
        }
        int crystalHue(vec3 p) const {
            const float z = 0.5f + 0.5f * perlin(p.x / 1.8f, p.y / 1.8f, p.z / 1.8f, seed + 241u) + 0.15f * perlin(p.x / 0.6f, p.y / 0.6f, p.z / 0.6f, seed + 243u);
            return std::clamp(int(z * float(CRYSTAL_HUES)), 0, CRYSTAL_HUES - 1);
        }
        void prism(Rng& g, vec3 from, vec3 dir, float length, float radius, int hue) {
            Prim c;
            c.kind = Prim::PRISM;
            c.family = CRYSTAL;
            c.variant = uint8_t(hue);
            c.a = from;
            c.b = from + dir * length;
            c.ra = radius;
            c.axis = glm::normalize(glm::cross(dir, g.inBall() + vec3(0.0f, 0.0f, 0.01f)));
            prims.push_back(c);
        }
        void crystals(Rng& g, vec3 at, vec3 n) {
            const int count = int(g.range(4.0f, 10.0f));
            const float scale = g.range(0.6f, 1.6f);
            const int hue = crystalHue(at);
            for (int i = 0; i < count; i++) {
                const vec3 dir = glm::normalize(n + 0.55f * g.inBall());
                const float length = scale * g.range(0.025f, 0.11f);
                prism(g, at - n * 0.012f + g.inBall() * 0.015f, dir, length, length * g.range(0.12f, 0.2f), hue);
            }
        }
        // A great cluster: one crystal up to 60 cm, a fan of lesser ones round its foot, and shards hanging in
        // the air above it -- each two crystals point to point.
        void heroCrystals(Rng& g, vec3 at, vec3 n) {
            const int hue = crystalHue(at);
            const vec3 up = glm::normalize(0.65f * n + vec3(0.0f, 0.35f, 0.0f));
            const float tallest = g.range(0.25f, 0.6f);
            const vec3 mainDir = glm::normalize(up + 0.15f * g.inBall());
            prism(g, at - n * 0.05f, mainDir, tallest + 0.05f, tallest * g.range(0.13f, 0.18f), hue);
            const int lesser = int(g.range(6.0f, 14.0f));
            for (int i = 0; i < lesser; i++) {
                const float length = tallest * g.range(0.2f, 0.7f);
                const vec3 dir = glm::normalize(up + 0.85f * g.inBall());
                const vec3 base = at + (g.inBall() - n * glm::dot(g.inBall(), n)) * (tallest * 0.35f) - n * 0.03f;
                prism(g, base, dir, length + 0.03f, length * g.range(0.12f, 0.2f), hue);
            }
            const int shards = int(g.range(3.0f, 9.0f));
            for (int i = 0; i < shards; i++) {
                const vec3 c = at + up * (tallest * g.range(0.6f, 1.4f)) + g.inBall() * (tallest * 0.8f);
                const vec3 dir = glm::normalize(g.inBall() + vec3(0.0f, 0.5f, 0.0f));
                const float half = g.range(0.015f, 0.06f), r = half * g.range(0.25f, 0.4f);
                prism(g, c, dir, half, r, hue);
                prism(g, c, -dir, half * g.range(0.6f, 1.0f), r, hue);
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

        // Each tree its own kind: how wide it branches, how crooked, how fast its limbs shorten and thin, and its
        // leaves -- their size, shape, how many, which greens.
        struct TreeStyle {
            float spread, gnarl, lengthRatio, radiusRatio, leader;
            float leafSize, leafAspect, droop, tone, mix;
            int leaves, leafFamily, otherFamily;
            int leafSet = LEAF_SET_BEECH;   // the scanned leaves it wears
            // Character (the four kinds below): the trunk's belly (its radius grows by this much at mid-height), how
            // far each piece turns about the vertical (a corkscrew), how far it bends up (+) or down (-) from the
            // first split on, how much wider the upper splits spread (a flat top), and the trunk's one kink.
            float bulge = 0.0f, twist = 0.0f, curl = 0.0f, flatten = 0.0f, kink = 0.0f;
        };
        enum TreeKind { BOTTLE, CORKSCREW, PARASOL, PUFFBALL };
        // A trunk that splits two to four ways, `depth` times, each limb shorter and thinner, leaves on the outer
        // two levels; roots flaring out at its foot.
        void tree(Rng& g, vec3 root, float length, float radius, int depth, bool bush) {
            static constexpr int GREENS[3] = {LEAF, LEAF_LIGHT, LEAF_DARK};
            TreeStyle st;
            st.spread = g.range(0.35f, 0.85f);
            st.gnarl = g.range(0.1f, 0.4f);
            st.lengthRatio = g.range(0.64f, 0.8f);
            st.radiusRatio = g.range(0.66f, 0.78f);
            st.leader = g.range(0.2f, 0.8f);   // how much one child carries on the parent's line
            // Half a leaf's length. Small for the crown -- a 1 m tree's leaves a centimetre or two, a bush's under one and
            // a half -- and many of them (st.leaves), crowded on short twigs: a crown, not sticks holding up a few big
            // leaves.
            st.leafSize = bush ? g.range(0.0045f, 0.007f) : g.range(0.006f, 0.011f);
            st.leafAspect = g.range(0.3f, 0.6f);
            st.droop = g.range(-0.3f, 0.6f);
            st.tone = g.range(0.32f, 0.6f);
            st.mix = g.range(0.0f, 0.45f);
            st.leaves = bush ? int(g.range(54.0f, 90.0f)) : int(g.range(66.0f, 120.0f));
            st.leafFamily = GREENS[int(g.range(0.0f, 2.999f))];
            st.otherFamily = GREENS[int(g.range(0.0f, 2.999f))];
            // Every tree stouter than a plain split: thicker for its height, limbs that keep their girth. Then one of
            // four characters, so a grove has a few kinds in it rather than one tree drawn many ways.
            radius *= bush ? 1.2f : 1.45f;
            st.radiusRatio = g.range(0.72f, 0.84f);
            float lean = 0.15f;
            const TreeKind kind = TreeKind(int(g.range(0.0f, 3.999f)));
            if (!bush) switch (kind) {
                case BOTTLE:      // short and swollen, stubby limbs, a flat wide crown
                    length *= 0.7f;
                    radius *= 1.35f;
                    st.bulge = g.range(0.45f, 0.8f);
                    st.lengthRatio = g.range(0.55f, 0.66f);
                    st.spread = g.range(0.7f, 1.0f);
                    st.flatten = g.range(0.25f, 0.45f);
                    st.leader = 0.1f;
                    st.leaves = int(float(st.leaves) * 1.3f);
                    st.leafSet = LEAF_SET_LILAC;
                    depth = std::min(depth, 5);
                    break;
                case CORKSCREW:   // the trunk twists as it climbs, limbs curl up at their tips
                    st.twist = g.range(0.35f, 0.6f) * (g.next() < 0.5f ? -1.0f : 1.0f);
                    st.curl = g.range(0.25f, 0.45f);
                    st.gnarl = g.range(0.25f, 0.45f);
                    st.spread = g.range(0.6f, 0.9f);
                    st.lengthRatio = g.range(0.66f, 0.76f);
                    st.leafSet = LEAF_SET_WILLOW;
                    st.leafSize *= 1.5f;   // long and narrow
                    st.leaves = int(float(st.leaves) * 1.4f);
                    st.droop = g.range(0.6f, 1.0f);
                    break;
                case PARASOL:     // a leaning, bent trunk, splitting high into limbs that spread flat: a table-top
                    lean = 0.45f;
                    st.kink = g.range(0.5f, 0.8f);
                    st.spread = g.range(0.9f, 1.15f);
                    st.flatten = g.range(0.2f, 0.35f);
                    st.curl = -g.range(0.05f, 0.15f);
                    st.lengthRatio = g.range(0.6f, 0.7f);
                    st.leader = 0.0f;
                    st.droop = g.range(-0.4f, -0.1f);
                    st.leaves = int(float(st.leaves) * 1.4f);
                    st.leafSet = LEAF_SET_MAPLE;
                    st.leafSize *= 1.2f;
                    break;
                case PUFFBALL:    // short thick trunk, a big round crown
                    length *= 0.8f;
                    radius *= 1.15f;
                    st.bulge = g.range(0.1f, 0.25f);
                    st.spread = g.range(0.55f, 0.8f);
                    st.curl = g.range(0.1f, 0.2f);
                    st.lengthRatio = g.range(0.68f, 0.78f);
                    st.leafSize *= 1.15f;
                    st.leaves = int(float(st.leaves) * 1.5f);
                    st.leafSet = LEAF_SET_BEECH;
                    break;
            }
            const vec3 leanDir = glm::normalize(vec3(g.range(-lean, lean), 1.0f, g.range(-lean, lean)));
            if (!bush) {
                const int roots = int(g.range(3.0f, 6.0f));
                const float phase = g.range(0.0f, 6.2832f);
                for (int i = 0; i < roots; i++) {
                    const float a = phase + 6.2832f * float(i) / float(roots) + g.range(-0.3f, 0.3f);
                    const vec3 out(std::cos(a), 0.0f, std::sin(a));
                    const float reach = radius * g.range(2.0f, 3.5f);
                    capsule(root + leanDir * (radius * 2.2f), root + out * reach + vec3(0.0f, 0.03f, 0.0f), radius * 0.55f, radius * 0.2f, BARK, 0.45f, 0.4f);
                }
            }
            limb(g, st, root, leanDir, length, radius, 0, depth);
        }
        // `collar`: the parent's radius where this limb leaves it (0 for the trunk). The limb's first piece starts
        // that thick, inside the parent, and narrows to its own over a short flare -- a joint grows out of its
        // parent, not a stick pushed into it.
        // A limb's give at radius r: none at 8 mm and thicker (what a breeze does not move), all of it at 1 mm.
        static float give(float r) {
            const float w = std::clamp((0.008f - r) / 0.007f, 0.0f, 1.0f);
            return w * std::sqrt(w);
        }
        // Marks the last prim made with give fa at a and fb at b, in moving piece `unit` (primUnit).
        void gave(float fa, float fb, uint32_t unit) {
            prims.back().fa = fa;
            prims.back().fb = fb;
            primUnit.resize(prims.size(), 0);
            primUnit.back() = fa > 0.0f || fb > 0.0f ? unit : 0u;
        }

        void limb(Rng& g, const TreeStyle& st, vec3 from, vec3 dir, float length, float radius, int level, int depth, float collar = 0.0f,
                  float flex = 0.0f, uint32_t unit = 0) {
            constexpr int PIECES = 4;
            float pieceFlex[PIECES + 1];   // the give at each piece's end: never less than where the limb starts
            pieceFlex[0] = flex;
            vec3 at = from, d = dir;
            const float tone = g.range(-0.06f, 0.06f);
            const float end = radius * 0.8f;
            if (collar > radius) {
                const vec3 flare = from + d * std::min(collar * 2.5f, 0.4f * length);
                capsule(from - d * (collar * 0.5f), flare, collar * 0.92f, radius, BARK, 0.45f + tone, 0.47f + tone);
                gave(flex, flex, unit);
            }
            // The trunk's belly: its radius grows to (1 + bulge) times at mid-height.
            auto belly = [&](float t) { return level == 0 ? 1.0f + st.bulge * std::sin(3.14159f * t) : 1.0f; };
            const vec3 up(0.0f, 1.0f, 0.0f);
            for (int s = 0; s < PIECES; s++) {
                const vec3 next = at + d * (length / PIECES);
                const float t0 = float(s) / PIECES, t1 = float(s + 1) / PIECES;
                const float r0 = (radius + (end - radius) * t0) * belly(t0), r1 = (radius + (end - radius) * t1) * belly(t1);
                capsule(at, next, r0, r1, BARK, 0.45f + tone, 0.5f + tone);
                pieceFlex[s + 1] = std::max(pieceFlex[s], give(r1));
                if (pieceFlex[s + 1] > 0.0f && unit == 0) unit = ++units;   // where it starts to move: a piece of its own
                gave(pieceFlex[s], pieceFlex[s + 1], unit);
                at = next;
                d = glm::normalize(d + st.gnarl * vec3(g.range(-0.6f, 0.6f), g.range(-0.3f, 0.45f), g.range(-0.6f, 0.6f)));
                // A corkscrew: the direction turned about the vertical. A curl: bent up (or down) from the first split.
                if (st.twist != 0.0f) d = glm::normalize(d + st.twist * glm::cross(up, d));
                if (level > 0 && st.curl != 0.0f) d = glm::normalize(d + st.curl * up);
                // The trunk's kink: halfway up it turns aside, then climbs again.
                if (level == 0 && s == 1 && st.kink > 0.0f) {
                    const vec3 aside = glm::normalize(vec3(d.x, 0.0f, d.z) + vec3(1e-3f, 0.0f, 0.0f));
                    d = glm::normalize(d + st.kink * aside);
                }
                if (level == 0 && s == 2 && st.kink > 0.0f) d = glm::normalize(d + 0.6f * st.kink * up);
            }
            if (level >= depth - 1) {
                // Leaves on twigs: a spray of thin twigs off the limb, a leaf at each node on its own stalk,
                // alternating sides, smaller toward the twig's tip, faces turned to the sky.
                const int twigs = std::max(2, (level == depth ? st.leaves : st.leaves / 2) / 6);
                const std::vector<int>& kinds = leafSprites().bySet[st.leafSet];
                for (int i = 0; i < twigs; i++) {
                    const float along = 1.0f - 0.6f * g.next() * g.next();   // crowded toward the limb's end
                    const vec3 base = glm::mix(from, at, along);
                    // The twig's give: the limb's where it leaves it (between its pieces' ends), toward all of it at its tip.
                    const float piece = along * float(PIECES);
                    const int pi = std::min(int(piece), PIECES - 1);
                    const float baseFlex = glm::mix(pieceFlex[pi], pieceFlex[pi + 1], piece - float(pi));
                    auto twigFlex = [&](float u) { return baseFlex + (1.0f - baseFlex) * (1.0f - (1.0f - u) * (1.0f - u)); };
                    const uint32_t twigUnit = baseFlex > 0.0f && unit != 0 ? unit : ++units;   // off still wood: its own
                    const vec3 aside = glm::normalize(glm::cross(d, g.inBall() + vec3(1e-3f, 0.0f, 0.0f)));
                    const float hang = std::max(0.0f, st.droop - 0.3f);
                    vec3 td = glm::normalize(0.6f * d + aside + vec3(0.0f, 0.25f - 1.6f * hang, 0.0f));
                    const float twigLength = std::min(st.leafSize * g.range(2.5f, 4.5f) * (1.0f + 1.5f * hang), 0.7f * length);
                    const int nodes = int(g.range(4.0f, 7.0f));
                    const float spin = g.range(0.0f, 6.2832f), turn = g.next() < 0.6f ? 3.14159f : 2.39996f;   // two-ranked or spiral
                    const float twigTone = g.range(-0.05f, 0.05f);
                    vec3 tp = base;
                    for (int k = 0; k <= nodes; k++) {
                        const float t = float(k) / float(nodes);
                        const vec3 next = tp + td * (twigLength / float(nodes + 1));
                        capsule(tp, next, std::max(0.0007f, 0.2f * end) * (1.0f - 0.5f * t), 0.0005f, BARK, 0.4f + twigTone, 0.42f + twigTone);
                        const float nodeFlex = twigFlex(float(k + 1) / float(nodes + 1));
                        gave(twigFlex(float(k) / float(nodes + 1)), nodeFlex, twigUnit);
                        tp = next;
                        td = glm::normalize(td + vec3(0.0f, -0.08f * (0.5f + hang), 0.0f) + 0.12f * g.inBall());
                        if (k == 0) continue;
                        // The node's leaf: on the side its phyllotaxis turns to, out and a little forward.
                        const vec3 s1 = glm::normalize(glm::cross(td, std::abs(td.y) < 0.9f ? up : vec3(1.0f, 0.0f, 0.0f)));
                        const vec3 s2 = glm::cross(td, s1);
                        const float a = spin + turn * float(k);
                        const vec3 sideways = std::cos(a) * s1 + std::sin(a) * s2;
                        const float l = st.leafSize * g.range(0.8f, 1.15f) * (k == nodes ? 1.0f : 1.0f - 0.3f * t);
                        const vec3 stalk = glm::normalize(sideways + 0.6f * td + vec3(0.0f, 0.35f - hang, 0.0f));
                        const vec3 stalkEnd = tp + stalk * (0.35f * l);
                        capsule(tp, stalkEnd, 0.0005f, 0.0004f, GRASS, 0.32f + twigTone, 0.36f + twigTone);
                        gave(nodeFlex, nodeFlex, twigUnit);
                        vec3 axis = glm::normalize(stalk + vec3(0.0f, -st.droop - 0.2f, 0.0f) + 0.25f * g.inBall());
                        if (k == nodes) axis = glm::normalize(td + 0.3f * g.inBall());   // the twig's last leaf carries on its line
                        const vec3 normal = glm::normalize(up - axis * glm::dot(up, axis) + 0.35f * g.inBall() + vec3(1e-3f, 0.0f, 0.0f));
                        // Leaves out at the crown's edge in the sun: lighter; those further in, darker.
                        const float outer = std::clamp(t + g.range(-0.3f, 0.3f), 0.0f, 1.0f);
                        const int family = g.next() < st.mix ? st.otherFamily : st.leafFamily;
                        const int sprite = kinds.empty() ? -1 : kinds[size_t(g.range(0.0f, float(kinds.size()) - 0.001f))];
                        leaf(stalkEnd + axis * l, normal, axis, l, l * st.leafAspect, family,
                             st.tone - 0.12f + 0.22f * outer + g.range(-0.08f, 0.08f), sprite);
                        gave(nodeFlex, nodeFlex, twigUnit);
                    }
                }
            }
            if (level == depth) return;
            const vec3 side = glm::normalize(glm::cross(d, std::abs(d.y) < 0.9f ? vec3(0.0f, 1.0f, 0.0f) : vec3(1.0f, 0.0f, 0.0f)));
            const vec3 other = glm::cross(d, side);
            const int n = level == 0 ? int(g.range(2.0f, 4.999f)) : (g.next() < 0.35f ? 3 : 2);
            const float phase = g.range(0.0f, 6.2832f);
            for (int i = 0; i < n; i++) {
                if (level >= 2 && i > 0 && g.next() < 0.15f) continue;   // a limb left out: no two alike
                const bool leading = i == 0 && g.next() < st.leader;
                const float tilt = leading ? g.range(0.1f, 0.3f) : (st.spread + st.flatten * float(level)) * g.range(0.7f, 1.3f);
                const float around = phase + 6.2832f * float(i) / float(n) + g.range(-0.4f, 0.4f);
                const vec3 child = glm::normalize(std::cos(tilt) * d + std::sin(tilt) * (std::cos(around) * side + std::sin(around) * other));
                const float shorter = st.lengthRatio * (leading ? 1.1f : 1.0f) * g.range(0.85f, 1.12f);
                const float thinner = st.radiusRatio * (leading ? 1.08f : 0.95f);
                limb(g, st, at, child, length * shorter, std::max(end * thinner, 0.0012f), level + 1, depth, end, pieceFlex[PIECES],
                     pieceFlex[PIECES] > 0.0f ? unit : 0u);
            }
        }
    };

    // ---- The generator ----------------------------------------------------------------------------

    struct World {
        std::shared_ptr<const Diorama> diorama;
        float    voxel = 0.001f;              // the finest voxel, metres
        uint32_t resolution = 1024;           // a block's voxels across at full detail
        vec3     origin{0.0f};                // the grid's corner
        // Plants left out of full-detail blocks: sway.h draws them, moving, in chunks of their own.
        bool     plantsApart = false;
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
    // --bench-gen (one thread): the stamps' time, voxels tested and drawn, by primitive kind.
    struct StampStats { double ms[8] = {}; uint64_t tested[8] = {}, drawn[8] = {}, count[8] = {}; };
    inline StampStats*& stampStatsSlot() { static StampStats* s = nullptr; return s; }
    inline StampStats* stampStats() { return stampStatsSlot(); }

    template <typename VoxelSlot>
    inline uint64_t stampPrim(const Prim& p, vec3 bCorner, float vox, uint8_t lod, ivec3 global,
                              projv::utils::TileBlockCells& cells, VoxelSlot&& voxelSlot, const Scans* scans = nullptr) {
        vec3 plo, phi;
        p.box(vox, plo, phi);
        const ivec3 v0 = glm::clamp(ivec3(glm::floor((plo - bCorner) / vox - 0.5f)), ivec3(0), ivec3(15));
        const ivec3 v1 = glm::clamp(ivec3(glm::ceil((phi - bCorner) / vox - 0.5f)), ivec3(0), ivec3(15));
        if (glm::any(glm::greaterThan(v0, v1))) return 0;
        uint64_t drawn = 0;
        StampStats* stats = stampStats();
        const auto kindStart = std::chrono::steady_clock::now();
        struct Account {
            StampStats* s; int kind; std::chrono::steady_clock::time_point t; uint64_t& drawn; uint64_t tested = 0;
            ~Account() {
                if (!s) return;
                s->ms[kind] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
                s->tested[kind] += tested; s->drawn[kind] += drawn; s->count[kind]++;
            }
        } account{stats, int(p.kind), kindStart, drawn};
        // Slabs: lo <= dot(q - p.a, d) <= hi, conditions every voxel the test takes meets. Each row of the box is
        // cut to where they all hold, with a voxel's tolerance (float rounding is a millionth of that), so the
        // test still decides every voxel it would have, and is not asked about the rest.
        struct Slab { vec3 d; float lo, hi; };
        Slab slabs[3];
        int slabCount = 0;
        auto slab = [&](vec3 d, float lo, float hi) { slabs[slabCount++] = Slab{d, lo, hi}; };
        auto each = [&](auto&& test) {
            // A slab's value at voxel (x, y, z) is f0 + x sx + y sy + z sz (sx = vox d.x, ...), its range [lo, hi]
            // widened by the tolerance. A z plane keeps the y where some x of the box can be in every slab; a row
            // the x where it is.
            struct Lin { double f0, sx, sy, sz, lo, hi; };
            Lin lin[3];
            const vec3 start = bCorner + vec3(0.5f) * vox - p.a;
            const double tol = double(vox);
            for (int k = 0; k < slabCount; k++) {
                const Slab& b = slabs[k];
                lin[k] = Lin{double(start.x) * b.d.x + double(start.y) * b.d.y + double(start.z) * b.d.z, double(vox) * b.d.x,
                             double(vox) * b.d.y, double(vox) * b.d.z, double(b.lo) - tol, double(b.hi) + tol};
            }
            // Cuts [lo, hi] (of a variable with step `step`) to where base + step * t can be in [l.lo, l.hi], `spread`
            // the most the other variables can add or take away (as [spreadLo, spreadHi]).
            auto cut = [](double& lo, double& hi, double base, double step, double spreadLo, double spreadHi, const Lin& l) {
                const double a = l.lo - spreadHi - base, b = l.hi - spreadLo - base;
                if (std::abs(step) < 1e-12) {
                    if (a > 0.0 || b < 0.0) hi = lo - 1.0;
                    return;
                }
                const double t0 = a / step, t1 = b / step;
                lo = std::max(lo, std::floor(std::min(t0, t1)));
                hi = std::min(hi, std::ceil(std::max(t0, t1)));
            };
            for (int z = v0.z; z <= v1.z; z++) {
                double ylo = double(v0.y), yhi = double(v1.y);
                for (int k = 0; k < slabCount && ylo <= yhi; k++) {
                    const Lin& l = lin[k];
                    const double xa = l.sx * v0.x, xb = l.sx * v1.x;
                    cut(ylo, yhi, l.f0 + l.sz * z, l.sy, std::min(xa, xb), std::max(xa, xb), l);
                }
                for (int y = int(ylo); y <= int(yhi); y++) {
                    double xlo = double(v0.x), xhi = double(v1.x);
                    for (int k = 0; k < slabCount && xlo <= xhi; k++) {
                        const Lin& l = lin[k];
                        cut(xlo, xhi, l.f0 + l.sy * y + l.sz * z, l.sx, 0.0, 0.0, l);
                    }
                    if (xlo > xhi) continue;
                    if (stats) account.tested += uint64_t(xhi - xlo + 1.0);
                    for (int x = int(xlo); x <= int(xhi); x++) {
                        uint16_t& c = cells[size_t(x + 16 * (y + 16 * z))];
                        if (c) continue;
                        const vec3 q = bCorner + (vec3(float(x), float(y), float(z)) + vec3(0.5f)) * vox;
                        int family = p.family;
                        float shade = 0.5f;
                        if (!test(q, family, shade)) continue;
                        c = uint16_t(voxelSlot(family, shade, global + ivec3(x, y, z)) + 1);
                        drawn++;
                    }
                }
            }
        };
        // At full detail nothing is thinner than a line of voxels. Coarser, a plant (grass, leaves, twigs, moss)
        // still is not -- a coarse voxel is solid where any of the voxels it stands for is, as the engine's own
        // downsampling counts it, and a meadow or a crown far off reads as one; the rest (a pebble, a petal)
        // thinner than half a voxel is left out (its volume would be many times its own, and pebbles read as noise).
        const bool plant = p.family == GRASS || p.family == LEAF || p.family == LEAF_LIGHT || p.family == LEAF_DARK ||
                           p.family == BARK || p.family == MOSS;
        const float least = lod == 0 || plant ? 0.72f * vox : 0.0f;
        // A sheet (a blade, a leaf) a voxel thick at full detail; coarser, thick enough that every voxel it
        // passes through, at any angle, is hit.
        const float sheet = lod == 0 ? 0.6f * vox : 0.87f * vox;
        switch (p.kind) {
            case Prim::CAPSULE: {
                const vec3 ab = p.b - p.a;
                const float len2 = std::max(glm::dot(ab, ab), 1e-12f);
                // Bark: furrows running along the limb, cut in and darker, plates between them mottled. The noise is
                // squeezed along the limb's axis, so its features run with the grain.
                const bool bark = p.family == BARK && std::max(p.ra, p.rb) > 3.0f * vox;
                const vec3 grain = ab / std::sqrt(len2);
                // Scanned bark, wrapped round the limb: along it by distance, round it a whole number of repeats.
                const bool barkScan = bark && scans && scans->bark.ok();
                const Scan::Level barkLevel = barkScan ? scans->bark.level(vox) : Scan::Level{};
                const vec3 side1 = glm::normalize(std::abs(grain.y) < 0.9f ? glm::cross(grain, vec3(0, 1, 0)) : glm::cross(grain, vec3(1, 0, 0)));
                const vec3 side2 = glm::cross(grain, side1);
                {   // within R of the segment: a box round it
                    const float R = std::max(std::max(p.ra, p.rb), least), len = std::sqrt(len2);
                    const vec3 n1 = glm::normalize(std::abs(grain.y) < 0.9f ? glm::cross(grain, vec3(0, 1, 0)) : glm::cross(grain, vec3(1, 0, 0)));
                    slab(grain, -R, len + R);
                    slab(n1, -R, R);
                    slab(glm::cross(grain, n1), -R, R);
                }
                const bool moved = p.da != vec3(0.0f) || p.db != vec3(0.0f);
                each([&](vec3 q, int&, float& shade) {
                    const float t = std::clamp(glm::dot(q - p.a, ab) / len2, 0.0f, 1.0f);
                    const vec3 e = q - (p.a + ab * t);
                    if (moved) q -= p.da + (p.db - p.da) * t;   // the bark where it was made (e is the same either way)
                    float r = std::max(p.ra + (p.rb - p.ra) * t, least);
                    if (r < 0.5f * vox) return false;
                    if (glm::dot(e, e) > r * r) return false;   // outside before the furrows: they only narrow it
                    float furrow = 0.0f;
                    if (barkScan) {
                        const float tile = scans->bark.tile;
                        const float repeats = std::max(1.0f, std::round(6.2832f * r / tile));
                        const float around = (std::atan2(glm::dot(e, side2), glm::dot(e, side1)) + 3.14159265f) / 6.2832f;
                        const vec2 h = Scan::at(barkLevel, around * repeats * tile, glm::dot(q, grain));
                        const float cut = std::min(0.22f * r, 0.004f) * (0.5f - 0.5f * h.x);   // the furrows, cut in
                        if (glm::dot(e, e) > (r - cut) * (r - cut)) return false;
                        shade = p.shadeA + (p.shadeB - p.shadeA) * t + Scans::SHADE * h.y - 0.25f * (0.5f - 0.5f * h.x);
                        return true;
                    }
                    if (bark) {
                        const vec3 n = q - grain * (0.85f * glm::dot(q, grain));
                        const float f = perlin(n.x / 0.005f, n.y / 0.005f, n.z / 0.005f, 0xba4cu);
                        furrow = std::clamp(1.0f - 5.0f * std::abs(f), 0.0f, 1.0f);
                        r *= 1.0f - 0.16f * furrow;
                    }
                    if (glm::dot(e, e) > r * r) return false;
                    shade = p.shadeA + (p.shadeB - p.shadeA) * t;
                    if (bark) shade += -0.3f * furrow + 0.1f * perlin(q.x / 0.002f, q.y / 0.002f, q.z / 0.002f, 0xba4du);
                    return true;
                });
                break;
            }
            case Prim::LEAF: {
                if (lod > 0 && p.ra < 0.5f * vox) break;
                if (p.variant > 0) {   // a scanned leaf: its outline and its veins, cupped and curled a little
                    const LeafSprite& sprite = leafSprites().all[size_t(p.variant - 1)];
                    const vec3 across = glm::cross(p.b, p.axis);
                    const float half = std::max(sheet, 0.0006f);
                    const bool coarseLeaf = lod > 0 && p.ra < 6.0f * vox;   // a few voxels long: its whole outline
                    const float la = p.ra + 0.5f * vox, lb = p.rb + 0.5f * vox;
                    // A real leaf is not flat: its halves fold up from the midrib, its tip arches down, its edge
                    // ripples, it twists a little along its length, and its midrib stands thicker than the blade.
                    const vec3 made = p.a - p.da;   // where it was made: its shape stays its own as it moves
                    const uint32_t id = hash(int(made.x * 1.0e5f), int(made.y * 1.0e5f), int(made.z * 1.0e5f), 0x1eafu);
                    auto unit = [&](int k) { return float((id >> (k * 5)) & 31u) / 31.0f; };
                    const float aspect = lb / la;   // across in the leaf's own lengths
                    const float fold = (0.12f + 0.35f * unit(0)) * aspect, cup = 0.15f * unit(1) * aspect;
                    const float arch = 0.1f + 0.3f * unit(2), twist = 0.3f * (unit(3) - 0.5f) * aspect;
                    const float ripple = 0.035f * unit(4), waves = 3.0f + 4.0f * unit(5), phase = 6.2832f * unit(1);
                    const float mirror = (id >> 30) & 1u ? -1.0f : 1.0f;
                    const float rib = 1.0f * half;
                    slab(p.axis, -la, la);
                    slab(across, -lb, lb);
                    slab(p.b, -la * (arch + std::abs(twist) + ripple) - half,
                         la * (fold + cup + std::abs(twist) + ripple) + half + rib);
                    each([&](vec3 q, int&, float& shade) {
                        q -= p.a;
                        const float u = glm::dot(q, p.axis) / la, v = glm::dot(q, across) / lb;
                        if (std::abs(u) > 1.0f || std::abs(v) > 1.0f) return false;
                        const float tipward = 0.5f * (u + 1.0f);
                        const float bend = la * (fold * std::abs(v) + cup * v * v - arch * tipward * tipward + twist * u * v +
                                                 ripple * v * v * std::sin(waves * 3.14159f * u + phase));
                        const float off = glm::dot(q, p.b) - bend;
                        const bool onRib = std::abs(v) < 0.06f && u < 0.85f;
                        if (off < -half || off > half + (onRib ? rib : 0.0f)) return false;
                        uint8_t t = sprite.at(u, mirror * v);
                        if (t == 0 && coarseLeaf && u * u + v * v < 0.8f) t = 8;
                        if (t == 0) return false;
                        shade = p.shadeA + 0.38f * (float(t) - 8.0f) / 7.0f - 0.08f * (1.0f - tipward) + (onRib ? 0.06f : 0.0f);
                        return true;
                    });
                    break;
                }
                const vec3 across = glm::cross(p.b, p.axis);
                const float half = std::max(sheet, 0.0006f);
                const float la = p.ra + 0.5f * vox, lb = p.rb + 0.5f * vox;
                // Each leaf its own: from a hash of where it is, how it cups across and curls along, how lopsided
                // it is, and the noise its edge wavers by (with a finer, toothed one) -- no two the same outline.
                const vec3 made = p.a - p.da;   // where it was made: its shape stays its own as it moves
                    const uint32_t id = hash(int(made.x * 1.0e5f), int(made.y * 1.0e5f), int(made.z * 1.0e5f), 0x1eafu);
                auto unit = [&](int k) { return float((id >> (k * 5)) & 31u) / 31.0f; };
                const float cup = 0.25f * unit(0), curl = 0.3f * (unit(1) - 0.5f), lopsided = 0.25f * (unit(2) - 0.5f);
                const float seedf = float(id & 1023u);
                {   // |u| <= 1, |v| <= the widest the outline gets, and the plane within the bend's range
                    const float widest = (1.0f + std::abs(lopsided)) * (1.0f + 1.5f * 0.17f * PERLIN_RANGE);
                    slab(p.axis, -la, la);
                    slab(across, -lb * widest, lb * widest);
                    slab(p.b, la * std::min(0.0f, curl) - half, la * (cup * widest * widest + std::max(0.0f, curl)) + half);
                }
                each([&](vec3 q, int&, float& shade) {
                    q -= p.a;
                    const float u = glm::dot(q, p.axis) / la, v = glm::dot(q, across) / lb;
                    const float bend = la * (cup * v * v + curl * u * u);   // off the leaf's plane
                    if (std::abs(glm::dot(q, p.b) - bend) > half) return false;
                    // The edge's wobble is at most 0.17 of the outline (each noise within PERLIN_RANGE, half again
                    // for safety): well inside or well outside the outline without it, it cannot change the answer.
                    const float outline = (1.0f - 0.35f * std::max(u, 0.0f)) * (1.0f + (v > 0.0f ? lopsided : -lopsided));
                    constexpr float WOBBLE = 1.5f * 0.17f * PERLIN_RANGE;
                    const float narrow = outline * (1.0f - WOBBLE), wide = outline * (1.0f + WOBBLE);
                    if (u * u + (v / wide) * (v / wide) > 1.001f) return false;
                    if (u * u + (v / narrow) * (v / narrow) >= 0.999f) {   // near the edge: the noise decides
                        const float edge = 0.12f * perlin(u * 2.5f, seedf, v > 0.0f ? 1.5f : 7.5f, 0x1eb0u) +
                                           0.05f * perlin(u * 11.0f, seedf, v > 0.0f ? 3.5f : 9.5f, 0x1eb1u);
                        const float width = (1.0f - 0.35f * std::max(u, 0.0f)) * (1.0f + (v > 0.0f ? lopsided : -lopsided)) * (1.0f + edge);
                        if (u * u + (v / width) * (v / width) > 1.0f) return false;
                    }
                    shade = p.shadeA + (std::abs(v) < 0.1f ? -0.12f : 0.0f) + 0.08f * u +
                            0.07f * perlin(q.x / 0.003f, q.y / 0.003f, q.z / 0.003f, 0x1eb2u);   // the midrib darker, mottled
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
            case Prim::BLADE: {
                const vec3 ab = p.b - p.a;
                const float len2 = std::max(glm::dot(ab, ab), 1e-12f);
                const vec3 face = glm::normalize(glm::cross(ab, p.axis));
                const float half = std::max(sheet, 0.0006f);
                {   // its face's thickness, its width, and its length less half a thickness past each end
                    const float len = std::sqrt(len2), r = std::max(std::max(p.ra, p.rb), least);
                    slab(face, -half, half);
                    slab(p.axis, -r, r);
                    slab(ab / len, -half, len + half);
                }
                each([&](vec3 q, int&, float& shade) {
                    const float t = std::clamp(glm::dot(q - p.a, ab) / len2, 0.0f, 1.0f);
                    const vec3 e = q - (p.a + ab * t);
                    if (std::abs(glm::dot(e, face)) > half) return false;
                    const float r = std::max(p.ra + (p.rb - p.ra) * t, least);
                    const float across = std::abs(glm::dot(e, p.axis));
                    if (across > r) return false;
                    if (glm::dot(e, e) - across * across - glm::dot(e, face) * glm::dot(e, face) > half * half) return false;   // past the ends
                    shade = p.shadeA + (p.shadeB - p.shadeA) * t + (across < 0.25f * r ? -0.08f : 0.0f);
                    return true;
                });
                break;
            }
            case Prim::PRISM: {
                const vec3 ab = p.b - p.a;
                const float len2 = std::max(glm::dot(ab, ab), 1e-12f);
                const vec3 dir = ab / std::sqrt(len2);
                const vec3 s1 = p.axis, s2 = glm::cross(dir, p.axis);
                {   // t in [0, 1], and the hexagon's extent across
                    const float R = std::max(p.ra, least);
                    slab(dir, 0.0f, std::sqrt(len2));
                    slab(s1, -R / 0.866f, R / 0.866f);
                    slab(s2, -R, R);
                }
                each([&](vec3 q, int&, float& shade) {
                    const float t = glm::dot(q - p.a, ab) / len2;
                    if (t < 0.0f || t > 1.0f) return false;
                    const vec3 e = q - (p.a + ab * t);
                    const float u = std::abs(glm::dot(e, s1)), v = std::abs(glm::dot(e, s2));
                    const float r = std::max(p.ra * std::min(1.0f, (1.0f - t) / 0.25f), least);
                    if (std::max(u * 0.866f + v * 0.5f, v) > r) return false;
                    shade = crystalShade(p.variant, t < 0.55f ? 0 : t < 0.85f ? 1 : 2);
                    return true;
                });
                break;
            }
        }
        return drawn;
    }

    // The block of `cell` at `lod`, as a tile table of resolutionAtLOD(resolution, lod).
    // --bench-gen: where makeBlock's time goes, summed over the blocks it makes (one thread at a time).
    struct GenProfile {
        bool on = false;
        double bin = 0.0, surface = 0.0, stamp = 0.0, add = 0.0, finish = 0.0, parallel = 0.0, merge = 0.0, densities = 0.0;
        uint64_t fineCalls = 0, stampBlocks = 0, primStamps = 0, surfaceBlocks = 0;
    };
    inline GenProfile& genProfile() { static GenProfile p; return p; }

    // `threads`: how many share its regions out (the result is the same for any number).
    inline Made makeBlock(const World& w, ivec3 cell, uint8_t lod, unsigned threads = 1) {
        GenProfile& prof = genProfile();
        using ProfClock = std::chrono::steady_clock;
        auto profMs = [](ProfClock::time_point a) { return std::chrono::duration<double, std::milli>(ProfClock::now() - a).count(); };
        const auto profStart = ProfClock::now();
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
        // The farthest the block reaches from the vertical axis: past WALL_NEAR its slope bound is the wall's.
        const vec3 outermost = glm::max(glm::abs(corner), glm::abs(corner + vec3(float(res) * vox)));
        const float farthest = std::sqrt(outermost.x * outermost.x + outermost.z * outermost.z);
        // The density's reach over a half-span h (to a cube's corner: h * sqrt(3)), plus the fine octaves' reach.
        auto reachOver = [&](float h) { return d.reach(h * 1.7321f, shortest, farthest); };
        const Scans* scans = d.scans && d.scans->rock.ok() ? d.scans.get() : nullptr;
        const float fineReach = d.fineReach(shortest, smallest) + (scans ? Scans::ROCK_DEPTH : 0.0f);
        const Diorama::FineOctaves octaves = d.fineOctaves(shortest, smallest);
        const float jitter = 0.1f / float(1u << lod);
        vec3 traceAt(0.0f);
        const bool traceOn = std::getenv("ULTRA_TRACE") && std::sscanf(std::getenv("ULTRA_TRACE"), "%f,%f,%f", &traceAt.x, &traceAt.y, &traceAt.z) == 3;
        const bool mottled = 0.03f >= shortest && !scans;   // with scans, their brightness mottles instead
        // Each scan at the level for this block's voxel.
        Scan::Level rockLevel, boulderLevel, soilLevel, mossLevel;
        if (scans) {
            rockLevel = scans->rock.level(vox);
            boulderLevel = scans->boulder.ok() ? scans->boulder.level(vox) : rockLevel;
            soilLevel = scans->soil.ok() ? scans->soil.level(vox) : rockLevel;
            mossLevel = scans->moss.ok() ? scans->moss.level(vox) : rockLevel;
        }
        auto voxelSlot = [&](int family, float shade, ivec3 v) {
            // Crystal in three shades, unjittered: film merges emissive voxels into one light a brick and slot.
            if (family == CRYSTAL) return slotOf(family, shade);
            const float j = (float(hash(v.x, v.y, v.z, 0x5eedu + uint32_t(lod)) & 1023u) / 1023.0f - 0.5f) * 2.0f * jitter;
            return slotOf(family, shade + j);
        };
        auto solidSlot = [&](vec3 p) {
            const auto [family, shade] = d.rockColour(p, false);
            return slotOf(family, shade);
        };

        const int region = int(std::min(res, 64u));          // voxels a region spans
        const int blockSpan = int(std::min(res, 16u));       // voxels a block spans
        const int regions = int(res) / region;
        const int lattice = region / 4 + 1;                  // brick corners a region's lattice has a side
        const float unknown = std::numeric_limits<float>::quiet_NaN();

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
            const bool skipPlants = w.plantsApart && lod == 0;
            for (uint32_t i : nearby) {
                if (skipPlants && d.primPlant[i] != Diorama::NO_PLANT) continue;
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
        if (prof.on) prof.bin += profMs(profStart);

        static const std::array<float, 4> weight = {0.125f, 0.375f, 0.625f, 0.875f};

        // The regions, shared out among the threads: each takes the next from a counter, with its own builder,
        // cells and lattice; the builders merge at the end. A table block lies in one region, so the result does
        // not depend on who made what.
        struct Part {
            projv::utils::TileTableBuilder builder;
            projv::utils::TileBlockCells cells;
            std::vector<float> cache;
            uint64_t voxels = 0, evals = 0;
            Part(uint32_t resolution, size_t lattices) : builder(resolution), cache(lattices) {}
        };
        const int regionCount = regions * regions * regions;
        std::atomic<int> nextRegion{0};
        const bool deep = prof.on && threads <= 1;   // the per-voxel phases: one thread only (no races)
        auto work = [&](Part& part) {
            projv::utils::TileTableBuilder& builder = part.builder;
            projv::utils::TileBlockCells& cells = part.cells;
            std::vector<float>& cache = part.cache;
            uint64_t& voxels = part.voxels;
            const uint64_t evalStart = evaluations();
            // Draws the primitives of table block `block` into `cells` where they are empty.
            auto stamp = [&](ivec3 block) {
                if (tableBlocks == 0) return false;
                const uint32_t key = blockKey(block);
                auto it = std::lower_bound(binned.begin(), binned.end(), std::pair<uint32_t, uint32_t>{key, 0u});
                const vec3 bCorner = corner + vec3(block * 16) * vox;
                const ivec3 global = cell * int(res) + block * 16;
                uint64_t drawn = 0;
                const auto t0 = ProfClock::now();
                for (; it != binned.end() && it->first == key; ++it) {
                    drawn += stampPrim(d.prims[it->second], bCorner, vox, lod, global, cells, voxelSlot, scans);
                    prof.primStamps += deep;
                }
                if (deep) { prof.stamp += profMs(t0); prof.stampBlocks++; }
                voxels += drawn;
                return drawn > 0;
            };

            for (int i; (i = nextRegion.fetch_add(1)) < regionCount;) {
                    const int rx = i % regions, ry = (i / regions) % regions, rz = i / (regions * regions);
                    const ivec3 r(rx, ry, rz);
                    const bool primsHere = regionHasPrims[size_t(rx + regions * (ry + regions * rz))] != 0;
                    const vec3 rCorner = corner + vec3(r * region) * vox;
                    const float rHalf = 0.5f * float(region) * vox;
                    auto densityIn = [&](ivec3 v) { return d.density(rCorner + vec3(v) * vox, shortest); };
                    const float rd = densityIn(ivec3(region / 2));
                    const float rReach = reachOver(rHalf) + fineReach;
                    const bool regionEmpty = rd < -rReach, regionSolid = rd > rReach;
                    if (regionEmpty && !primsHere) continue;
                    std::fill(cache.begin(), cache.end(), unknown);
                    auto latticeAt = [&](ivec3 q) {   // q: brick corner in the region
                        float& c = cache[size_t(q.x) + size_t(lattice) * (size_t(q.y) + size_t(lattice) * size_t(q.z))];
                        if (std::isnan(c)) c = densityIn(q * 4);
                        return c;
                    };
                    // densityIn at many points, eight at a time (Diorama::densities): the same values.
                    auto densitiesIn = [&](const ivec3* v, int n, float* out) {
                        const auto densityStart = ProfClock::now();
                        for (int i = 0; i < n; i += 8) {
                            vec3 points[8];
                            const int m = std::min(8, n - i);
                            for (int k = 0; k < m; k++) points[k] = rCorner + vec3(v[i + k]) * vox;
                            d.densities(points, m, out + i, shortest);
                        }
                        if (deep) prof.densities += profMs(densityStart);
                    };
                    // Fills the lattice at the corners of bricks q[0..n) that it does not hold yet, eight at a time.
                    std::vector<ivec3> missing;
                    std::vector<float> found;
                    auto fillCorners = [&](const ivec3* q, int n) {
                        const float queued = std::numeric_limits<float>::infinity();
                        missing.clear();
                        for (int i = 0; i < n; i++)
                            for (int c = 0; c < 8; c++) {
                                const ivec3 at = q[i] + ivec3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
                                float& slot = cache[size_t(at.x) + size_t(lattice) * (size_t(at.y) + size_t(lattice) * size_t(at.z))];
                                if (!std::isnan(slot)) continue;
                                slot = queued;
                                missing.push_back(at * 4);
                            }
                        found.resize(missing.size());
                        densitiesIn(missing.data(), int(missing.size()), found.data());
                        for (size_t i = 0; i < missing.size(); i++) {
                            const ivec3 at = missing[i] / 4;
                            cache[size_t(at.x) + size_t(lattice) * (size_t(at.y) + size_t(lattice) * size_t(at.z))] = found[i];
                        }
                    };
                    const int blocks = region / blockSpan;
                    // Every block's centre, when the region is neither empty nor solid: they are all needed.
                    std::vector<float> blockCentres;
                    if (!regionEmpty && !regionSolid) {
                        std::vector<ivec3> centres;
                        for (int bz = 0; bz < blocks; bz++)
                            for (int by = 0; by < blocks; by++)
                                for (int bx = 0; bx < blocks; bx++) centres.push_back(ivec3(bx, by, bz) * blockSpan + ivec3(blockSpan / 2));
                        blockCentres.resize(centres.size());
                        densitiesIn(centres.data(), int(centres.size()), blockCentres.data());
                    }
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
                                // The river's water: the empty voxels of a block in its channel below its surface.
                                const bool wet = d.river.on && d.inRiver(bCentre, 1.75f * bHalf);
                                auto addWater = [&] {
                                    bool added = false;
                                    for (int z = 0; z < blockSpan; z++)
                                        for (int y = 0; y < blockSpan; y++)
                                            for (int x = 0; x < blockSpan; x++) {
                                                uint16_t& c = cells[size_t(x + 16 * (y + 16 * z))];
                                                if (c != 0) continue;
                                                const vec3 q = bCorner + (vec3(float(x), float(y), float(z)) + vec3(0.5f)) * vox;
                                                if (!d.inRiver(q)) continue;
                                                c = uint16_t(slotOf(WATER, 0.5f) + 1);
                                                voxels++;
                                                added = true;
                                            }
                                    return added;
                                };
                                auto emptyWhole = [&] {   // only what is drawn into it
                                    if (!primsHere && !wet) return;
                                    cells.fill(0);
                                    bool any = primsHere && stamp(block);
                                    if (wet && addWater()) any = true;
                                    if (any) builder.add(block, cells);
                                };
                                if (regionSolid) { solidWhole(); continue; }
                                if (regionEmpty) { emptyWhole(); continue; }
                                const float bd = blockCentres[size_t(bx + blocks * (by + blocks * bz))];
                                const float bReach = reachOver(bHalf) + fineReach;
                                if (bd < -bReach) { emptyWhole(); continue; }
                                if (bd > bReach) { solidWhole(); continue; }
                                cells.fill(0);
                                bool any = false;
                                const auto surfaceStart = ProfClock::now();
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
                                // Brick k of the block; kd its centre's density (blockSpan 16: decided from it when it
                                // can be), and its lattice corners already filled (fillCorners) or filled here.
                                auto doBrick = [&](ivec3 k, float kd) {
                                    const ivec3 q = b * (blockSpan / 4) + k;   // brick in the region
                                    const ivec3 inBlock = k * 4;
                                    const vec3 kCentre = rCorner + (vec3(q) + vec3(0.5f)) * brick;
                                    if (blockSpan == 16) {
                                        const float kReach = reachOver(0.5f * brick) + fineReach;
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
                                    // On a scanned model's surface (where its density, not the terrain's, decides the
                                    // brick): its own colour, and one relief for every brick of it. A relief chosen by
                                    // each brick's colour family steps from brick to brick (5 to 16 mm), and the steps
                                    // left brick-shaped holes and ledges all over the model.
                                    bool onModel = false;
                                    if (!d.placed.empty() && d.modelsNear(kCentre)) {
                                        // The model's density against the terrain's at the brick's centre. Not against
                                        // the corners' mean: past its band a model's density is constant over a brick
                                        // (a lower bound) and steps between bricks, so the mean missed it near their
                                        // edges and those bricks took the rock's 16 mm relief: sticks in the air.
                                        onModel = d.modelsAt(kCentre) >= d.terrainAt(kCentre, shortest);
                                        if (onModel)
                                            if (const uint8_t slot = d.modelSlotAt(kCentre, 2.0f * brick)) {
                                                family = slot / SHADES;
                                                shade = (float(slot % SHADES) + 0.5f) / float(SHADES);
                                            }
                                    }
                                    // The scan it wears, projected from the three axes by how much it faces each.
                                    const Scan::Level* scan = nullptr;
                                    float depth = 0.0f;
                                    vec3 w(0.0f);
                                    if (scans && length > 0.0f) {
                                        if (family == SOIL) { scan = &soilLevel; depth = Scans::SOIL_DEPTH; }
                                        else if (family == MOSS) { scan = &mossLevel; depth = Scans::MOSS_DEPTH; }
                                        else if (family == BASALT) { scan = &boulderLevel; depth = Scans::ROCK_DEPTH; }
                                        else { scan = &rockLevel; depth = Scans::ROCK_DEPTH; }
                                        if (onModel) { scan = &boulderLevel; depth = Scans::MODEL_DEPTH; }
                                        const vec3 n = vec3(dx, dy, dz) / length;
                                        w = n * n;
                                        w *= w;
                                        w /= w.x + w.y + w.z;
                                        for (int a = 0; a < 3; a++) w[a] = w[a] < 0.04f ? 0.0f : w[a];
                                        w /= w.x + w.y + w.z;
                                    }
                                    auto scanned = [&](vec3 p) {
                                        vec2 r(0.0f);
                                        if (w.x > 0.0f) r += w.x * Scan::at(*scan, p.z, p.y);
                                        if (w.y > 0.0f) r += w.y * Scan::at(*scan, p.x, p.z);
                                        if (w.z > 0.0f) r += w.z * Scan::at(*scan, p.x, p.y);
                                        return r;
                                    };
                                    const ivec3 global = cell * int(res) + r * region + q * 4;
                                    auto setVoxel = [&](ivec3 v, float voxelShade = -1.0f, bool modelVoxel = false) {
                                        const ivec3 at = inBlock + v;
                                        int f = family;
                                        float sh = voxelShade < 0.0f ? shade : voxelShade;
                                        if (onModel || modelVoxel) {   // a model's colour voxel by voxel, not one for the brick
                                            const vec3 p = kCentre + (vec3(v) - vec3(1.5f)) * vox;
                                            if (const uint8_t slot = d.modelSlotAt(p, 2.0f * brick)) {
                                                f = slot / SHADES;
                                                sh += (float(slot % SHADES) + 0.5f) / float(SHADES) - shade;   // keeps the scan's light and dark
                                            }
                                        }
                                        cells[size_t(at.x + 16 * (at.y + 16 * at.z))] = uint16_t(voxelSlot(f, std::max(0.0f, sh), global + v) + 1);
                                        voxels++;
                                        any = true;
                                    };
                                    // The voxels the lattice cannot decide alone go to the fine octaves, eight at a time.
                                    ivec3 pending[64];
                                    vec3 points[64];
                                    float bases[64], shades[64], dvs[64], models[64];
                                    int pendings = 0;
                                    for (int z = 0; z < 4; z++)
                                        for (int y = 0; y < 4; y++)
                                            for (int x = 0; x < 4; x++) {
                                                const float u = weight[size_t(x)], v = weight[size_t(y)], ww = weight[size_t(z)];
                                                const float x00 = c[0] + u * (c[1] - c[0]), x10 = c[2] + u * (c[3] - c[2]);
                                                const float x01 = c[4] + u * (c[5] - c[4]), x11 = c[6] + u * (c[7] - c[6]);
                                                const float y0 = x00 + v * (x10 - x00), y1 = x01 + v * (x11 - x01);
                                                const float dv = y0 + ww * (y1 - y0);
                                                if (dv <= -fineReach) continue;
                                                if (traceOn) {   // ULTRA_TRACE=x,y,z: how the voxel there was decided
                                                    const vec3 q = kCentre + (vec3(float(x), float(y), float(z)) - vec3(1.5f)) * vox;
                                                    if (glm::all(glm::lessThan(glm::abs(q - traceAt), vec3(0.5f * vox))))
                                                        std::printf("TRACE: %.4f %.4f %.4f lod %u: dv %.5f fineReach %.4f onModel %d family %d depth %.4f model %.5f terrain %.5f corners %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n",
                                                                    q.x, q.y, q.z, unsigned(lod), dv, fineReach, int(onModel), family, depth, d.modelsAt(q), d.terrainAt(q, shortest),
                                                                    c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
                                                }
                                                if (dv > fineReach) { setVoxel(ivec3(x, y, z)); continue; }
                                                pending[pendings] = ivec3(x, y, z);
                                                points[pendings] = kCentre + (vec3(float(x), float(y), float(z)) - vec3(1.5f)) * vox;
                                                bases[pendings] = dv;
                                                dvs[pendings] = dv;
                                                models[pendings] = d.placed.empty() ? std::numeric_limits<float>::lowest() : d.modelsAt(points[pendings]);
                                                shades[pendings] = -1.0f;
                                                if (scan) {   // the scan's relief lifts or sinks it, its brightness shades it
                                                    const vec2 r = scanned(points[pendings]);
                                                    bases[pendings] += depth * r.x;
                                                    shades[pendings] = std::max(0.0f, shade + Scans::SHADE * r.y);
                                                }
                                                pendings++;
                                            }
                                    prof.fineCalls += deep ? uint64_t(pendings) : 0u;
                                    for (int i = 0; i < pendings; i += 8) {
                                        bool solid[8];
                                        const int m = std::min(8, pendings - i);
                                        d.fineSolids(octaves, points + i, bases + i, m, detail, solid);
                                        for (int k = 0; k < m; k++) {
                                            const int j = i + k;
                                            // Where a scanned model's density decides the voxel, its own surface and the
                                            // model's relief only -- whatever the brick took: a brick that counts as
                                            // terrain (its centre off the model's box) gave the rock's 16 mm relief, which
                                            // lifted points a centimetre off the model into posts standing in the air.
                                            const bool modelVoxel = models[j] >= dvs[j] - 2.0f * vox;
                                            if (modelVoxel) {
                                                float r = 0.0f;
                                                if (scans && length > 0.0f) {
                                                    const vec3& q = points[j];
                                                    if (w.x > 0.0f) r += w.x * Scan::at(boulderLevel, q.z, q.y).x;
                                                    if (w.y > 0.0f) r += w.y * Scan::at(boulderLevel, q.x, q.z).x;
                                                    if (w.z > 0.0f) r += w.z * Scan::at(boulderLevel, q.x, q.y).x;
                                                }
                                                solid[k] = models[j] + Scans::MODEL_DEPTH * r > 0.0f;
                                            }
                                            if (solid[k]) setVoxel(pending[j], shades[j], modelVoxel);
                                        }
                                    }
                                };
                                if (blockSpan < 16) {
                                    doBrick(ivec3(0), 0.0f);
                                } else {
                                    // Octants of 2x2x2 bricks, then bricks, each decided from its centre when it can be:
                                    // the octants' centres together, an octant's bricks' centres together, and the
                                    // corners of the bricks left undecided together -- eight densities at a time.
                                    ivec3 at[8];
                                    float od[8];
                                    for (int o = 0; o < 8; o++) at[o] = b * blockSpan + ivec3(o & 1, (o >> 1) & 1, (o >> 2) & 1) * 8 + ivec3(4);
                                    densitiesIn(at, 8, od);
                                    const float oReach = reachOver(brick) + fineReach;
                                    const float kReach = reachOver(0.5f * brick) + fineReach;
                                    for (int oi = 0; oi < 8; oi++) {
                                        const ivec3 o(oi & 1, (oi >> 1) & 1, (oi >> 2) & 1);
                                        if (od[oi] < -oReach) continue;
                                        if (od[oi] > oReach) {
                                            for (int k = 0; k < 8; k++) fillWhole((o * 2 + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1)) * 4);
                                            continue;
                                        }
                                        float kd[8];
                                        for (int k = 0; k < 8; k++) at[k] = (b * (blockSpan / 4) + o * 2 + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1)) * 4 + ivec3(2);
                                        densitiesIn(at, 8, kd);
                                        ivec3 open[8];
                                        int opens = 0;
                                        for (int k = 0; k < 8; k++)
                                            if (kd[k] >= -kReach && kd[k] <= kReach) open[opens++] = b * (blockSpan / 4) + o * 2 + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
                                        fillCorners(open, opens);
                                        for (int k = 0; k < 8; k++) doBrick(o * 2 + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1), kd[k]);
                                    }
                                }
                                if (deep) { prof.surface += profMs(surfaceStart); prof.surfaceBlocks++; }
                                if (primsHere && stamp(block)) any = true;
                                if (wet && addWater()) any = true;
                                const auto addStart = ProfClock::now();
                                if (any) builder.add(block, cells);
                                if (deep) prof.add += profMs(addStart);
                            }
            }
            part.evals = evaluations() - evalStart;
        };
        const unsigned partCount = std::max(1u, std::min<unsigned>(threads, unsigned(regionCount)));
        std::vector<std::unique_ptr<Part>> parts;
        for (unsigned t = 0; t < partCount; t++) parts.push_back(std::make_unique<Part>(res, size_t(lattice) * lattice * lattice));
        const auto parallelStart = ProfClock::now();
        {
            std::vector<std::thread> helpers;
            for (unsigned t = 1; t < partCount; t++) helpers.emplace_back([&, t] { work(*parts[t]); });
            work(*parts[0]);
            for (std::thread& h : helpers) h.join();
        }
        if (prof.on) prof.parallel += profMs(parallelStart);
        const auto mergeStart = ProfClock::now();
        projv::utils::TileTableBuilder& builder = parts[0]->builder;
        uint64_t voxels = 0, evals = 0;
        for (unsigned t = 0; t < partCount; t++) {
            voxels += parts[t]->voxels;
            evals += parts[t]->evals;
            if (t > 0) builder.absorb(std::move(parts[t]->builder));
        }
        if (prof.on) prof.merge += profMs(mergeStart);
        Made made;
        const auto finishStart = ProfClock::now();
        made.data.tiles = builder.finish();
        if (prof.on) prof.finish += profMs(finishStart);
        made.data.tiles.resolution = res;
        made.voxels = voxels;
        made.evaluations = evals;
        return made;
    }
}
