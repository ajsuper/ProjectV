// The logo demo's scene: a grey plaster wall, and the word "ProjectV" standing off it in voxel letters that
// light it. Built in memory from assets/glyphs.png (tools/make_glyphs.py), so it is the same on every platform.
//
//          camera (+z)
//            |
//            v
//     front layer   [FRONT voxels]   the glyph, each letter's pastel, barely emissive: the legible face
//     back layer    [BACK voxels]    the glyph grown by HALO voxels, strongly emissive: the light
//                    GAP voxels      air
//     wall relief   0..~5 voxels     plaster lumps and sand; the grain is in its eight greys
//     wall slab     SLAB voxels
//
// The back layer faces the wall across the gap, so its light lands on the wall behind and around each letter
// (a halo-lit sign's): every letter pools its own colour there, and the plaster shows in it. Its HALO-voxel rim,
// a dimmer material of its own, shows round the front layer's edges as a thin outline in the letter's colour.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "core/math.h"
#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_query.h"
#include "utils/tile_table.h"

namespace logo {
    using projv::core::ivec3;
    using projv::core::vec3;

    constexpr float VOXEL = 0.0065f;         // metres: a capital 100 voxels is 65 cm; ~4 px a voxel at 2560x1080,
                                             // so the voxels show on the letters' curves and in the plaster
    constexpr int   CHUNK = 256;             // every component's resolution: addComponent's most
    constexpr int   WALL_WIDTH = 1280;       // the wall, voxels: 8.3 x 4.2 m
    constexpr int   WALL_HEIGHT = 640;
    constexpr int   SLAB = 16;               // the wall's solid back, voxels
    constexpr int   RELIEF_MAX = 24;         // the plaster's bumps, at most, over the slab
    constexpr int   GAP = 45;                // from the slab's face to the back layer
    constexpr int   BACK = 4;                // the glowing layer's thickness
    constexpr int   FRONT = 4;               // the face's
    constexpr int   HALO = 2;                // how far the back layer reaches past the face, each way
    constexpr int   LETTERS = 8;
    constexpr int   WALL_SHADES = 8;
    // The faces' voxels are in three shades of their pastel, a few percent apart, picked per voxel: the voxels
    // show on the flat faces as a faint grid, as they do in the plaster.
    constexpr int   FACE_SHADES = 3;
    constexpr float FACE_SHADE[FACE_SHADES] = {1.0f, 0.95f, 0.90f};
    constexpr int   SLOTS_PER_LETTER = FACE_SHADES + 2;   // the face's shades, the light, the rim
    constexpr const char* WORD = "ProjectV";

    // Each letter's pastel, sRGB: P pink, r peach, o butter, j mint, e aqua, c sky, t lavender, V orchid.
    constexpr std::array<std::array<int, 3>, LETTERS> COLOURS = {{
        {255, 138, 160}, {255, 178, 128}, {255, 226, 132}, {150, 236, 160},
        {128, 222, 228}, {138, 178, 255}, {182, 150, 255}, {244, 146, 226},
    }};

    // How the letters glow (tuned by eye against docs/images/logo/; the README says why).
    struct Look {
        float backGlow = 55.0f;     // the back layer's emissive strength (packEmissiveStrength's scale)
        float frontGlow = 2.5f;    // the face's: a little, so it reads as its pastel (no other light falls on it)
        float rimGlow = 16.0f;     // the back layer's rim, seen round the face: at the light's strength it was white
        float glowSaturation = 1.6f;   // the light's colour, deeper than the face's pastel: sRGB channel ^ this
    };

    // The glyph mask: 1..8 the letter, 0 none; row 0 the top.
    struct Glyphs {
        int width = 0, height = 0;
        std::vector<uint8_t> labels;
        uint8_t at(int x, int y) const {
            return x < 0 || y < 0 || x >= width || y >= height ? 0 : labels[size_t(y) * size_t(width) + size_t(x)];
        }
    };

    // ---- Deterministic noise: integer hashes, floor, smoothstep (no libm: the same wall everywhere) ----

    inline uint32_t hash(uint32_t x, uint32_t y, uint32_t seed) {
        uint32_t h = x * 0x8DA6B343u ^ y * 0xD8163841u ^ seed * 0xCB1AB31Fu;
        h ^= h >> 13; h *= 0x5BD1E995u; h ^= h >> 15;
        return h;
    }
    inline float unit(uint32_t x, uint32_t y, uint32_t seed) { return float(hash(x, y, seed) >> 8) / 16777216.0f; }

    // Value noise in [0, 1], cells `scale` voxels wide.
    inline float valueNoise(float x, float y, float scale, uint32_t seed) {
        const float fx = x / scale, fy = y / scale;
        const float ix = std::floor(fx), iy = std::floor(fy);
        const float tx = fx - ix, ty = fy - iy;
        const float sx = tx * tx * (3.0f - 2.0f * tx), sy = ty * ty * (3.0f - 2.0f * ty);
        const uint32_t x0 = uint32_t(int32_t(ix) + 100000), y0 = uint32_t(int32_t(iy) + 100000);
        const float a = unit(x0, y0, seed), b = unit(x0 + 1, y0, seed);
        const float c = unit(x0, y0 + 1, seed), d = unit(x0 + 1, y0 + 1, seed);
        return (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sy;
    }
    inline float fbm(float x, float y, float scale, int octaves, uint32_t seed) {
        float sum = 0.0f, amp = 1.0f, norm = 0.0f;
        for (int o = 0; o < octaves; o++) {
            sum += amp * valueNoise(x, y, scale, seed + uint32_t(o) * 101u);
            norm += amp;
            amp *= 0.5f;
            scale *= 0.5f;
        }
        return sum / norm;
    }

    // The wall's surface over the slab at wall voxel (x, y), in voxels (0 .. ~5).
    inline int wallRelief(int x, int y) {
        const float fx = float(x), fy = float(y);
        const float gentle = 2.0f * fbm(fx, fy, 300.0f, 2, 11u);        // a slow swell
        const float bumps = 2.5f * fbm(fx, fy, 10.0f, 2, 23u);          // the plaster's lumps, ~4 cm
        const float grain = 1.2f * valueNoise(fx, fy, 2.5f, 37u);       // sand in it
        const float dither = unit(uint32_t(x), uint32_t(y), 41u) - 0.5f;   // breaks up the voxel terraces
        return std::clamp(int(std::floor(gentle + bumps + grain + dither + 0.5f)), 0, RELIEF_MAX);
    }
    // The lighting reaches the wall at a quarter of the screen's resolution and is filtered (film's emitter light),
    // so the relief shows as soft shading; the plaster's grain is in its colour, which is drawn per pixel: fine
    // flecks and lumps, the hollows darker.
    inline int wallShade(int x, int y, int relief) {
        const float fx = float(x), fy = float(y);
        const float blotch = fbm(fx, fy, 240.0f, 2, 53u);               // patches a little lighter or darker
        const float lumps = fbm(fx, fy, 5.0f, 2, 61u);                  // the grain's lumps
        const float speck = unit(uint32_t(x), uint32_t(y), 59u);        // single flecks
        const float v = 0.15f * blotch + 0.45f * lumps + 0.15f * speck + 0.25f * (float(relief) / 5.0f);
        return std::clamp(int((v - 0.15f) / 0.7f * float(WALL_SHADES)), 0, WALL_SHADES - 1);
    }
    // Shade s's grey, linear-ish sRGB in 0..1: a light plaster, a touch warm.
    inline projv::Color wallColour(int shade) {
        const float v = 0.44f + 0.26f * float(shade) / float(WALL_SHADES - 1);
        auto c = [](float f) { return uint8_t(std::clamp(int(f * 255.0f + 0.5f), 0, 255)); };
        return projv::Color{c(v), c(v * 0.985f), c(v * 0.955f)};
    }

    // ---- The scene -------------------------------------------------------------------------------------
    //
    // A chunk is at most 256 voxels a side (addComponent clamps), so the wall and the word are each a row of
    // chunks side by side ("tiles"), every tile of one its own component with the same palette.

    struct Built {
        std::vector<projv::ComponentHandle> letters, wall;
        // Letter i's palette slots, the same in every letters tile: its face's FACE_SHADES from frontSlot on (the
        // first the pastel itself), its light backSlot, the light's rim (the back layer past the face) rimSlot.
        uint8_t frontSlot[LETTERS] = {}, backSlot[LETTERS] = {}, rimSlot[LETTERS] = {};
        // What was made, for the check: voxels per letter and layer, and the wall's.
        uint64_t frontVoxels[LETTERS] = {}, backVoxels[LETTERS] = {}, wallVoxels = 0;
        vec3 wordCentre{0.0f};      // the glyphs' box centre, on the face
        float wordWidth = 0.0f, wordHeight = 0.0f;   // metres
        vec3 wallLow{0.0f}, wallHigh{0.0f};          // the wall's box, metres
    };

    inline uint32_t packSrgb(int r, int g, int b) { return projv::packColor(projv::Color{uint8_t(r), uint8_t(g), uint8_t(b)}); }

    // Letter i's light colour: the pastel deepened (each sRGB channel's 0..1 raised to a power), so what lands on
    // the grey wall still reads as the letter's hue rather than as a whitish wash.
    inline uint32_t lightColour(int i, const Look& look) {
        const auto& c = COLOURS[size_t(i)];
        auto deep = [&](int v) { return int(std::pow(float(v) / 255.0f, look.glowSaturation) * 255.0f + 0.5f); };
        return packSrgb(deep(c[0]), deep(c[1]), deep(c[2]));
    }

    // Sets the letters' emission and surface from a Look (at build, and when the demo's keys change it).
    inline void applyLook(projv::Scene& scene, const Built& b, const Look& look) {
        using namespace projv;
        for (ComponentHandle h : b.letters)
            for (int i = 0; i < LETTERS; i++) {
                for (int k = 0; k < FACE_SHADES; k++)
                    utils::setMaterialProperties(scene, h, uint8_t(b.frontSlot[i] + k), 0u, packSurfaceWord(0.3f, 0.0f, 0.0f, 1.0f),
                                                 packExtraWord(look.frontGlow, 0.0f, 0u));
                utils::setMaterialProperties(scene, h, b.backSlot[i], lightColour(i, look), packSurfaceWord(0.3f, 0.0f, 0.0f, 1.0f),
                                             packExtraWord(look.backGlow, 0.0f, 0u));
                utils::setMaterialProperties(scene, h, b.rimSlot[i], lightColour(i, look), packSurfaceWord(0.3f, 0.0f, 0.0f, 1.0f),
                                             packExtraWord(look.rimGlow, 0.0f, 0u));
            }
    }

    // Letter i's face, shade k: the pastel a little darker.
    inline uint32_t faceColour(int i, int k) {
        const auto& c = COLOURS[size_t(i)];
        auto shade = [&](int v) { return int(float(v) * FACE_SHADE[k] + 0.5f); };
        return packSrgb(shade(c[0]), shade(c[1]), shade(c[2]));
    }

    // One letters tile's palette: per letter its face's shades, then its light and its rim (in the pastel: they
    // emit deeper, lightColour), SLOTS_PER_LETTER slots a letter. addMaterial appends, so the slots come out in order.
    inline void letterPalette(projv::Scene& scene, projv::ComponentHandle h) {
        using namespace projv;
        for (int i = 0; i < LETTERS; i++) {
            const std::string name(1, WORD[i]);
            for (int k = 0; k < FACE_SHADES; k++) {
                const std::string entry = name + " face " + std::to_string(k);
                if (i == 0 && k == 0) {   // addComponent's default entry becomes P's face
                    utils::setMaterialColor(scene, h, 0, faceColour(i, k));
                    utils::setMaterialName(scene, h, 0, entry);
                } else {
                    utils::addMaterial(scene, h, entry, faceColour(i, k));
                }
            }
            utils::addMaterial(scene, h, name + " light", faceColour(i, 0));
            utils::addMaterial(scene, h, name + " rim", faceColour(i, 0));
        }
    }
    inline void wallPalette(projv::Scene& scene, projv::ComponentHandle h) {
        using namespace projv;
        utils::setMaterialColor(scene, h, 0, packColor(wallColour(0)));
        utils::setMaterialName(scene, h, 0, "plaster 0");
        for (int s = 1; s < WALL_SHADES; s++) utils::addMaterial(scene, h, "plaster " + std::to_string(s), packColor(wallColour(s)));
    }

    // A row of tiles over `size` voxels (x, y; z at most a tile), its corner at `corner`: each tile a chunk
    // component of CHUNK^3, its palette set by `palette(handle)`, its voxels by `voxel(x, y, z)` in the row's
    // coordinates (0 empty, slot + 1 solid). Empty tiles are not made.
    template <typename Palette, typename Voxel>
    std::vector<projv::ComponentHandle> addTiles(projv::Scene& scene, const std::string& name, ivec3 size, vec3 corner,
                                                 Palette&& palette, Voxel&& voxel) {
        using namespace projv;
        std::vector<ComponentHandle> made;
        const int depthBlocks = std::min((size.z + 15) / 16, CHUNK / 16);
        for (int ty = 0; ty * CHUNK < size.y; ty++)
            for (int tx = 0; tx * CHUNK < size.x; tx++) {
                utils::TileTableBuilder builder(CHUNK);
                utils::TileBlockCells cells;
                bool anyBlock = false;
                for (int bz = 0; bz < depthBlocks; bz++)
                    for (int by = 0; by < CHUNK / 16; by++)
                        for (int bx = 0; bx < CHUNK / 16; bx++) {
                            bool any = false;
                            for (int z = 0; z < 16; z++)
                                for (int y = 0; y < 16; y++)
                                    for (int x = 0; x < 16; x++) {
                                        const int gx = tx * CHUNK + bx * 16 + x, gy = ty * CHUNK + by * 16 + y, gz = bz * 16 + z;
                                        const uint16_t v = gx < size.x && gy < size.y && gz < size.z ? voxel(gx, gy, gz) : uint16_t(0);
                                        cells[size_t(x + 16 * (y + 16 * z))] = v;
                                        any = any || v != 0;
                                    }
                            if (any) { builder.add({bx, by, bz}, cells); anyBlock = true; }
                        }
                if (!anyBlock) continue;
                const ComponentHandle h = utils::addComponent(scene, ComponentKind::Chunk, name + " " + std::to_string(made.size()),
                                                              INVALID_COMPONENT_HANDLE, CHUNK, VOXEL);
                palette(h);
                utils::setComponentTransform(scene, h, corner + vec3(float(tx * CHUNK), float(ty * CHUNK), 0.0f) * VOXEL,
                                             projv::core::quat(1.0f, 0.0f, 0.0f, 0.0f), 1.0f);
                utils::replaceChunkTiles(scene, scene.components[h].chunkHandle, builder.finish());
                made.push_back(h);
            }
        return made;
    }

    // Builds the wall and the letters into `scene` (which may already hold other things).
    inline Built build(projv::Scene& scene, const Glyphs& glyphs, const Look& look = {}) {
        using namespace projv;
        Built b;

        // The wall: WALL_WIDTH x WALL_HEIGHT voxels centred on x = 0, y = 0; the slab's face at z = 0.
        std::vector<uint8_t> relief(size_t(WALL_WIDTH) * WALL_HEIGHT), shade(relief.size());
        for (int y = 0; y < WALL_HEIGHT; y++)
            for (int x = 0; x < WALL_WIDTH; x++) {
                const int r = wallRelief(x, y);
                relief[size_t(y) * WALL_WIDTH + size_t(x)] = uint8_t(r);
                shade[size_t(y) * WALL_WIDTH + size_t(x)] = uint8_t(wallShade(x, y, r));
            }
        b.wallLow = vec3(float(-WALL_WIDTH / 2) * VOXEL, float(-WALL_HEIGHT / 2) * VOXEL, float(-SLAB) * VOXEL);
        b.wallHigh = vec3(float(WALL_WIDTH / 2) * VOXEL, float(WALL_HEIGHT / 2) * VOXEL, float(RELIEF_MAX + 1) * VOXEL);
        b.wall = addTiles(scene, "wall", {WALL_WIDTH, WALL_HEIGHT, SLAB + RELIEF_MAX + 1}, b.wallLow,
                          [&](ComponentHandle h) { wallPalette(scene, h); },
                          [&](int x, int y, int z) -> uint16_t {
                              const size_t c = size_t(y) * WALL_WIDTH + size_t(x);
                              if (z >= SLAB + relief[c]) return 0;
                              b.wallVoxels++;
                              return uint16_t(shade[c] + 1);
                          });

        // The back layer's label at each glyph pixel: the nearest letter within HALO (a disc), the glyph's own first.
        std::vector<uint8_t> grown(size_t(glyphs.width) * glyphs.height, 0);
        for (int y = 0; y < glyphs.height; y++)
            for (int x = 0; x < glyphs.width; x++) {
                uint8_t l = glyphs.at(x, y);
                int best = 1 << 30;
                if (!l)
                    for (int dy = -HALO; dy <= HALO; dy++)
                        for (int dx = -HALO; dx <= HALO; dx++) {
                            const int d = dx * dx + dy * dy;
                            if (d > HALO * HALO || d >= best) continue;
                            if (const uint8_t n = glyphs.at(x + dx, y + dy)) { l = n; best = d; }
                        }
                grown[size_t(y) * glyphs.width + size_t(x)] = l;
            }
        // The letters' slots, as letterPalette makes them.
        for (int i = 0; i < LETTERS; i++) {
            b.frontSlot[i] = uint8_t(SLOTS_PER_LETTER * i);
            b.backSlot[i] = uint8_t(SLOTS_PER_LETTER * i + FACE_SHADES);
            b.rimSlot[i] = uint8_t(SLOTS_PER_LETTER * i + FACE_SHADES + 1);
        }
        // The letters: the glyphs centred on x = 0, y = 0; the back layer GAP voxels off the slab's face.
        const vec3 corner(-0.5f * float(glyphs.width) * VOXEL, -0.5f * float(glyphs.height) * VOXEL, float(GAP) * VOXEL);
        b.letters = addTiles(scene, "letters", {glyphs.width, glyphs.height, BACK + FRONT}, corner,
                             [&](ComponentHandle h) { letterPalette(scene, h); },
                             [&](int x, int y, int z) -> uint16_t {
                                 const int gy = glyphs.height - 1 - y;   // glyph row 0 is the top
                                 if (z < BACK) {
                                     const uint8_t l = grown[size_t(gy) * glyphs.width + size_t(x)];
                                     if (!l) return 0;
                                     b.backVoxels[l - 1]++;
                                     const bool rim = glyphs.at(x, gy) == 0;   // past the face: seen round it
                                     return uint16_t((rim ? b.rimSlot[l - 1] : b.backSlot[l - 1]) + 1);
                                 }
                                 const uint8_t l = glyphs.at(x, gy);
                                 if (!l) return 0;
                                 b.frontVoxels[l - 1]++;
                                 const int k = int(hash(uint32_t(x), uint32_t(y), 71u) % uint32_t(FACE_SHADES));
                                 return uint16_t(b.frontSlot[l - 1] + k + 1);
                             });
        applyLook(scene, b, look);
        b.wordWidth = float(glyphs.width) * VOXEL;
        b.wordHeight = float(glyphs.height) * VOXEL;
        b.wordCentre = vec3(0.0f, 0.0f, corner.z + float(BACK + FRONT) * VOXEL);
        return b;
    }
}
