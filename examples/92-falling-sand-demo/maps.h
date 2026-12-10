// The demo's maps (docs/plans/falling-sand.md, D16), all 256 x 128 x 256 cells at 5 cm, made in code:
//   basin    the test scene (test_scene.h): a pool, a dune, an oil cup, a lava pit
//   cascade  no pool: a tower with an empty reservoir that spills down a switchback chute to terraces, a funnel over
//            a bin under the spout, a wooden house to burn, an oil cistern, trees
//   empty    a stone floor and nothing else
//   grove    a stand of leaning trees, close enough that one burnt through falls into the next (D20)
#pragma once

#include <algorithm>
#include <cmath>
#include <string>

#include "automaton.h"
#include "test_scene.h"

namespace falling_sand {

    enum class Map { Basin, Cascade, Empty, Grove, Count };
    inline const char* mapName(Map m) {
        switch (m) {
        case Map::Basin: return "basin";
        case Map::Cascade: return "cascade";
        case Map::Empty: return "empty";
        case Map::Grove: return "grove";
        default: return "?";
        }
    }
    inline bool mapByName(const std::string& name, Map& out) {
        for (int i = 0; i < int(Map::Count); ++i)
            if (name == mapName(Map(i))) { out = Map(i); return true; }
        return false;
    }

    namespace cascade {   // the floor's top is the basin's, kFloor (4)
        inline void fill(Automaton& w, int x0, int y0, int z0, int x1, int y1, int z1, uint8_t m) {   // inclusive
            for (int z = std::max(z0, 0); z <= std::min(z1, kSceneZ - 1); ++z)
                for (int y = std::max(y0, 0); y <= std::min(y1, kSceneY - 1); ++y)
                    for (int x = std::max(x0, 0); x <= std::min(x1, kSceneX - 1); ++x) w.set(core::ivec3(x, y, z), m);
        }
        // A chute: a floor two cells thick from (a, yA) to (b, yB) along x (alongX) or z, `w0`..`w1` across, with
        // walls eight cells high on both long sides (a splash goes over four).
        inline void chute(Automaton& w, bool alongX, int a, int b, int yA, int yB, int w0, int w1) {
            const int lo = std::min(a, b), hi = std::max(a, b);
            for (int s = lo; s <= hi; ++s) {
                const float t = float(s - a) / float(b - a);
                const int top = int(std::lround(float(yA) + (float(yB) - float(yA)) * t));
                for (int c = w0; c <= w1; ++c) {
                    const bool wall = c < w0 + 2 || c > w1 - 2;
                    const int y1 = wall ? top + 8 : top;
                    for (int y = top - 2; y <= y1; ++y) {
                        const core::ivec3 p = alongX ? core::ivec3(s, y, c) : core::ivec3(c, y, s);
                        w.set(p, mat::Stone);
                    }
                }
            }
        }
        // A landing: a floor at `top` walled all round, two thick and eight high (openings are cut after).
        inline void landing(Automaton& w, int x0, int z0, int x1, int z1, int top) {
            fill(w, x0, top - 4, z0, x1, top, z1, mat::Stone);
            fill(w, x0, top + 1, z0, x1, top + 8, z1, mat::Stone);
            fill(w, x0 + 2, top + 1, z0 + 2, x1 - 2, top + 8, z1 - 2, mat::Air);
        }
        inline void tree(Automaton& w, int cx, int cz, int height) {
            fill(w, cx - 1, kFloor, cz - 1, cx + 1, kFloor + height, cz + 1, mat::Wood);
            const int cy = kFloor + height + 4, r = 7;
            for (int z = -r; z <= r; ++z)
                for (int y = -r; y <= r; ++y)
                    for (int x = -r; x <= r; ++x)
                        if (x * x + y * y * 2 + z * z <= r * r) w.set(core::ivec3(cx + x, cy + y, cz + z), mat::Wood);
        }
    }

    inline void buildCascade(Automaton& w) {
        using namespace cascade;
        fill(w, 0, 0, 0, kSceneX - 1, kFloor - 1, kSceneZ - 1, mat::Stone);   // the floor
        // A low rim, so what reaches the floor stays on it.
        for (int z = 0; z < kSceneZ; ++z)
            for (int x = 0; x < kSceneX; ++x)
                if (x < 6 || z < 6 || x >= kSceneX - 6 || z >= kSceneZ - 6) fill(w, x, kFloor, z, x, 12, z, mat::Stone);

        // The tower, its reservoir hollowed out of the top, a notch in its east wall onto the chute.
        fill(w, 44, kFloor, 44, 84, 80, 84, mat::Stone);
        fill(w, 48, 72, 48, 80, 80, 80, mat::Air);
        fill(w, 81, 75, 60, 84, 80, 70, mat::Air);
        // The switchback: east along z 60-70, then south along x 200-214, then west along z 150-164.
        chute(w, true, 84, 196, 74, 50, 58, 72);
        landing(w, 196, 54, 218, 78, 48);
        fill(w, 196, 49, 60, 197, 56, 70, mat::Air);    // in from the first chute
        fill(w, 202, 49, 77, 214, 56, 78, mat::Air);    // out to the second
        chute(w, false, 78, 146, 47, 34, 200, 216);
        landing(w, 196, 146, 220, 170, 32);
        fill(w, 202, 33, 146, 214, 40, 147, mat::Air);  // in from the second chute
        fill(w, 196, 33, 152, 197, 40, 164, mat::Air);  // out to the third
        chute(w, true, 196, 127, 31, 24, 150, 166);
        // The terraces, stepping down to the west, each with a lip notched in the middle.
        const int tops[4] = {20, 15, 10, 6};
        for (int k = 0; k < 4; ++k) {
            const int x1 = 126 - k * 24, x0 = x1 - 23;
            fill(w, x0, kFloor, 144, x1, tops[k], 170, mat::Stone);
            fill(w, x0, tops[k] + 1, 144, x0 + 1, tops[k] + 3, 170, mat::Stone);   // the lip
            fill(w, x0, tops[k] + 1, 154, x0 + 1, tops[k] + 3, 160, mat::Air);     // its notch
            fill(w, x0, tops[k] + 1, 144, x1, tops[k] + 4, 145, mat::Stone);       // the sides
            fill(w, x0, tops[k] + 1, 169, x1, tops[k] + 4, 170, mat::Stone);
            fill(w, x1 + 1, kFloor, 144, x1 + 2, tops[k] + 4, 170, mat::Stone);   // the back, under the chute
        }

        // The funnel under the spout, narrowing to a hole of radius 2, and a bin below it.
        for (int y = 50; y <= 70; ++y) {
            const float r = 3.0f + float(y - 50) * 0.8f;
            for (int z = -24; z <= 24; ++z)
                for (int x = -24; x <= 24; ++x) {
                    const float d = std::sqrt(float(x * x + z * z));
                    if (d >= r && d < r + 2.5f) w.set(core::ivec3(kSpoutX + x, y, kSpoutZ + z), mat::Stone);
                }
        }
        fill(w, kSpoutX - 16, kFloor, kSpoutZ - 16, kSpoutX + 16, kFloor + 14, kSpoutZ + 16, mat::Stone);
        fill(w, kSpoutX - 13, kFloor, kSpoutZ - 13, kSpoutX + 13, kFloor + 14, kSpoutZ + 13, mat::Air);

        // A wooden house: walls, a door, a window, a roof; a stone hearth with a sand heap inside.
        fill(w, 150, kFloor, 192, 190, kFloor + 20, 230, mat::Wood);
        fill(w, 151, kFloor, 193, 189, kFloor + 19, 229, mat::Air);
        fill(w, 166, kFloor, 192, 174, kFloor + 12, 192, mat::Air);   // the door
        fill(w, 190, kFloor + 8, 206, 190, kFloor + 13, 216, mat::Air);   // the window
        fill(w, 148, kFloor + 21, 190, 192, kFloor + 22, 232, mat::Wood);   // the roof
        fill(w, 178, kFloor, 218, 186, kFloor + 3, 226, mat::Stone);
        for (int z = 200; z < 214; ++z)
            for (int x = 154; x < 168; ++x) {
                const int h = 6 - std::max(std::abs(x - 161), std::abs(z - 207)) * 6 / 7;
                for (int y = kFloor; y < kFloor + h; ++y) w.set(core::ivec3(x, y, z), sandAt(core::ivec3(x, y, z)));
            }

        // An oil cistern beside the house.
        fill(w, 212, kFloor, 200, 240, kFloor + 14, 236, mat::Stone);
        fill(w, 215, kFloor, 203, 237, kFloor + 14, 233, mat::Air);
        fill(w, 215, kFloor, 203, 237, kFloor + 9, 233, mat::Oil);

        // Trees.
        tree(w, 26, 26, 22);
        tree(w, 230, 28, 18);
        tree(w, 234, 118, 24);
        tree(w, 26, 110, 20);
        tree(w, 110, 222, 22);
    }

    inline void buildEmpty(Automaton& w) { cascade::fill(w, 0, 0, 0, kSceneX - 1, kFloor - 1, kSceneZ - 1, mat::Stone); }

    // D20: seven rows of seven trees 30 cells (1.5 m) apart, each 36-55 cells tall, leaning one cell in five toward one
    // of four sides, its crown out over the lean -- so one whose foot burns through topples into its neighbours.
    inline void buildGrove(Automaton& w) {
        using cascade::fill;
        fill(w, 0, 0, 0, kSceneX - 1, kFloor - 1, kSceneZ - 1, mat::Stone);
        static const core::ivec3 lean[4] = {{1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
        for (int j = 0; j < 7; ++j)
            for (int i = 0; i < 7; ++i) {
                const int cx = 38 + i * 30, cz = 38 + j * 30;
                uint32_t h = uint32_t(i * 73856093) ^ uint32_t(j * 19349663);
                h ^= h >> 13, h *= 0x5bd1e995u, h ^= h >> 15;
                const int height = 36 + int(h % 20);
                const core::ivec3 d = lean[(h >> 8) & 3];
                core::ivec3 top(cx, kFloor, cz);
                for (int y = 0; y <= height; ++y) {
                    top = core::ivec3(cx, kFloor + y, cz) + d * (y / 5);
                    fill(w, top.x - 1, top.y, top.z - 1, top.x + 1, top.y, top.z + 1, mat::Wood);
                }
                const core::ivec3 c = top + d * 4 + core::ivec3(0, 3, 0);
                const int r = 8;
                for (int z = -r; z <= r; ++z)
                    for (int y = -r; y <= r; ++y)
                        for (int x = -r; x <= r; ++x)
                            if (x * x + y * y * 2 + z * z <= r * r) w.set(c + core::ivec3(x, y, z), mat::Wood);
            }
    }

    inline void buildMap(Automaton& w, Map m) {
        switch (m) {
        case Map::Cascade: buildCascade(w); break;
        case Map::Empty: buildEmpty(w); break;
        case Map::Grove: buildGrove(w); break;
        default: buildTestScene(w); break;
        }
    }

} // namespace falling_sand
