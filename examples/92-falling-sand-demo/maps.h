// The demo's maps (docs/plans/falling-sand.md, D16), made in code at 5 cm a cell. The first four are built for a plot
// of 256 x 128 x 256 cells, in the middle of a bigger world (D23) on a floor across all of it; lakes fills any world:
//   basin    the test scene (test_scene.h): a pool, a dune, an oil cup, a lava pit
//   cascade  no pool: a tower with an empty reservoir that spills down a switchback chute to terraces, a funnel over
//            a bin under the spout, a wooden house to burn, an oil cistern, trees
//   empty    a stone floor and nothing else
//   grove    a stand of leaning trees, close enough that one burnt through falls into the next (D20)
//   lakes    D23's stress test, for a big world (1024 x 256 x 1024): dunes over all of it, a lake in a hollow, a
//            reservoir on a plateau spilling down to it, trees, a lava pit, an oil cup, and a dozen spouts
#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "automaton.h"
#include "test_scene.h"

namespace falling_sand {

    enum class Map { Basin, Cascade, Empty, Grove, Lakes, Count };
    inline const char* mapName(Map m) {
        switch (m) {
        case Map::Basin: return "basin";
        case Map::Cascade: return "cascade";
        case Map::Empty: return "empty";
        case Map::Grove: return "grove";
        case Map::Lakes: return "lakes";
        default: return "?";
        }
    }
    inline bool mapByName(const std::string& name, Map& out) {
        for (int i = 0; i < int(Map::Count); ++i)
            if (name == mapName(Map(i))) { out = Map(i); return true; }
        return false;
    }

    namespace cascade {   // the floor's top is the basin's, kFloor (4)
        inline void fill(Canvas& w, int x0, int y0, int z0, int x1, int y1, int z1, uint8_t m) {   // inclusive
            for (int z = std::max(z0, 0); z <= std::min(z1, kSceneZ - 1); ++z)
                for (int y = std::max(y0, 0); y <= std::min(y1, kSceneY - 1); ++y)
                    for (int x = std::max(x0, 0); x <= std::min(x1, kSceneX - 1); ++x) w.set(core::ivec3(x, y, z), m);
        }
        // A chute: a floor two cells thick from (a, yA) to (b, yB) along x (alongX) or z, `w0`..`w1` across, with
        // walls eight cells high on both long sides (a splash goes over four).
        inline void chute(Canvas& w, bool alongX, int a, int b, int yA, int yB, int w0, int w1) {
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
        inline void landing(Canvas& w, int x0, int z0, int x1, int z1, int top) {
            fill(w, x0, top - 4, z0, x1, top, z1, mat::Stone);
            fill(w, x0, top + 1, z0, x1, top + 8, z1, mat::Stone);
            fill(w, x0 + 2, top + 1, z0 + 2, x1 - 2, top + 8, z1 - 2, mat::Air);
        }
        inline void tree(Canvas& w, int cx, int cz, int height) {
            fill(w, cx - 1, kFloor, cz - 1, cx + 1, kFloor + height, cz + 1, mat::Wood);
            const int cy = kFloor + height + 4, r = 7;
            for (int z = -r; z <= r; ++z)
                for (int y = -r; y <= r; ++y)
                    for (int x = -r; x <= r; ++x)
                        if (x * x + y * y * 2 + z * z <= r * r) w.set(core::ivec3(cx + x, cy + y, cz + z), mat::Wood);
        }
    }

    inline void buildCascade(Canvas& w) {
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

    inline void buildEmpty(Canvas& w) { cascade::fill(w, 0, 0, 0, kSceneX - 1, kFloor - 1, kSceneZ - 1, mat::Stone); }

    // D20: seven rows of seven trees 30 cells (1.5 m) apart, each 36-55 cells tall, leaning one cell in five toward one
    // of four sides, its crown out over the lean -- so one whose foot burns through topples into its neighbours.
    inline void buildGrove(Canvas& w) {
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

    // D23: the stress test. Everything is placed by the world's size, so it fills any world; it is meant for
    // 1024 x 256 x 1024 (51 x 13 x 51 m). Heights in cells.
    namespace lakes {
        constexpr float kPi = 3.14159265f;
        constexpr int kLevel = 22;      // the lake's surface; every dune stands above it, so the lake keeps in
        constexpr int kSandDepth = 6;   // sand over the stone
        inline uint32_t hash(int a, int b) {
            uint32_t h = uint32_t(a) * 73856093u ^ uint32_t(b) * 19349663u;
            h ^= h >> 13, h *= 0x5bd1e995u, h ^= h >> 15;
            return h;
        }
        // The dunes: two crossing swells, gentle (slope under 0.5) so they stand at rest.
        inline float dune(float x, float z) {
            const float a = 8.0f * (0.5f + 0.5f * std::sin((x * 0.8f + z * 0.6f) * 2.0f * kPi / 200.0f + std::sin(z * 0.013f) * 1.5f));
            const float b = 5.0f * (0.5f + 0.5f * std::sin((z * 0.9f - x * 0.4f) * 2.0f * kPi / 130.0f));
            return 25.0f + a + b;   // 25-38
        }
        struct Layout {
            core::ivec3 size;
            float lakeX, lakeZ, lakeRX, lakeRZ;                         // the lake: an ellipse
            int resX0, resZ0, resX1, resZ1, resTop, resWater, spill;    // the reservoir on its plateau
            explicit Layout(core::ivec3 s) : size(s) {
                lakeX = 0.42f * float(s.x), lakeZ = 0.56f * float(s.z), lakeRX = 0.34f * float(s.x), lakeRZ = 0.2f * float(s.z);
                resX0 = int(0.76f * float(s.x)), resX1 = int(0.96f * float(s.x)) - 1;
                resZ0 = int(0.05f * float(s.z)), resZ1 = int(0.25f * float(s.z)) - 1;
                resTop = std::min(110, s.y - 40), resWater = resTop - 6, spill = resTop - 10;
            }
            // How far into the lake (x, z) is: under 1 inside.
            float r(int x, int z) const {
                const float dx = (float(x) - lakeX) / lakeRX, dz = (float(z) - lakeZ) / lakeRZ;
                return std::sqrt(dx * dx + dz * dz);
            }
            // The ground's top (the first air cell above it): the lake's bowl inside, rising to the dunes past its shore.
            int ground(int x, int z) const {
                const float d = dune(float(x), float(z)), q = r(x, z);
                if (q < 1.0f) return int(float(kLevel) - 16.0f * (1.0f - q * q));
                const float t = std::clamp((q - 1.0f) / 0.2f, 0.0f, 1.0f), s = t * t * (3.0f - 2.0f * t);
                return int(float(kLevel + 1) + (d - float(kLevel + 1)) * s);
            }
        };
        // A column of `m` from y0 up to (not including) y1.
        inline void column(Automaton& w, int x, int z, int y0, int y1, uint8_t m) {
            for (int y = std::max(y0, 0); y < std::min(y1, w.size().y); ++y) w.set(core::ivec3(x, y, z), m);
        }
        inline void tree(Automaton& w, int cx, int cz, int base, int height) {
            for (int y = base - 3; y <= base + height; ++y)
                for (int z = -1; z <= 1; ++z)
                    for (int x = -1; x <= 1; ++x) w.set(core::ivec3(cx + x, y, cz + z), mat::Wood);
            const core::ivec3 c(cx, base + height + 3, cz);
            const int r = 8;
            for (int z = -r; z <= r; ++z)
                for (int y = -r; y <= r; ++y)
                    for (int x = -r; x <= r; ++x)
                        if (x * x + y * y * 2 + z * z <= r * r) w.set(c + core::ivec3(x, y, z), mat::Wood);
        }
        // A stone cup of `m` standing `rise` over the ground: walls four thick, filled to three under the rim.
        inline void cup(Automaton& w, const Layout& L, int x0, int z0, int x1, int z1, int rise, uint8_t m) {
            int top = 0;
            for (int z = z0; z <= z1; ++z)
                for (int x = x0; x <= x1; ++x) top = std::max(top, L.ground(x, z));
            top += rise;
            for (int z = z0; z <= z1; ++z)
                for (int x = x0; x <= x1; ++x) {
                    const bool wall = x < x0 + 4 || x > x1 - 4 || z < z0 + 4 || z > z1 - 4;
                    const int floor = top - rise - 4;
                    if (wall) column(w, x, z, 0, top, mat::Stone);
                    else {
                        column(w, x, z, 0, floor, mat::Stone);
                        column(w, x, z, floor, top - 3, m);
                        column(w, x, z, top - 3, top + 8, mat::Air);
                    }
                }
        }
    }

    inline void buildLakes(Automaton& w) {
        using namespace lakes;
        const Layout L(w.size());
        const core::ivec3 n = w.size();
        // The ground: stone, sand over it (under the lake too: a sandy bed), water to the lake's level.
        for (int z = 0; z < n.z; ++z)
            for (int x = 0; x < n.x; ++x) {
                const int g = L.ground(x, z);
                const int sand = L.r(x, z) < 1.0f ? 3 : kSandDepth;
                column(w, x, z, 0, g - sand, mat::Stone);
                for (int y = std::max(g - sand, 0); y < g; ++y) w.set(core::ivec3(x, y, z), sandAt(core::ivec3(x, y, z)));
                if (g < kLevel) column(w, x, z, g, kLevel, mat::Water);
            }
        // The reservoir: a stone plateau, hollowed and full, a spillway cut in its west wall: it spills at once,
        // down the dunes toward the lake, until it is down to the spillway.
        for (int z = L.resZ0; z <= L.resZ1; ++z)
            for (int x = L.resX0; x <= L.resX1; ++x) {
                const bool wall = x < L.resX0 + 8 || x > L.resX1 - 8 || z < L.resZ0 + 8 || z > L.resZ1 - 8;
                if (wall) column(w, x, z, 0, L.resTop, mat::Stone);
                else {
                    column(w, x, z, 0, L.resTop - 40, mat::Stone);
                    column(w, x, z, L.resTop - 40, L.resWater, mat::Water);
                }
            }
        const int mid = (L.resZ0 + L.resZ1) / 2;
        for (int z = mid - 10; z <= mid + 10; ++z)
            for (int x = L.resX0; x < L.resX0 + 8; ++x) column(w, x, z, L.spill, L.resTop, mat::Air);
        // A lava pit and an oil cup on the dunes.
        const int lx = int(0.08f * float(n.x)), lz = int(0.10f * float(n.z));
        cup(w, L, lx, lz, lx + 60, lz + 60, 10, mat::Lava);
        const int ox = int(0.80f * float(n.x)), oz = int(0.78f * float(n.z));
        cup(w, L, ox, oz, ox + 50, oz + 40, 16, mat::Oil);
        // Trees on the dunes, one in three places on a 64-cell grid, where the ground is dry and clear.
        for (int j = 0; j * 64 + 32 < n.z; ++j)
            for (int i = 0; i * 64 + 32 < n.x; ++i) {
                const uint32_t h = hash(i, j);
                if (h % 3 != 0) continue;
                const int cx = i * 64 + 32 + int((h >> 4) % 21) - 10, cz = j * 64 + 32 + int((h >> 12) % 21) - 10;
                if (L.r(cx, cz) < 1.25f) continue;
                if (cx > L.resX0 - 20 && cx < L.resX1 + 20 && cz > L.resZ0 - 20 && cz < L.resZ1 + 20) continue;
                if (cx > lx - 16 && cx < lx + 76 && cz > lz - 16 && cz < lz + 76) continue;
                if (cx > ox - 16 && cx < ox + 66 && cz > oz - 16 && cz < oz + 56) continue;
                if (cx < 24 || cz < 24 || cx >= n.x - 24 || cz >= n.z - 24) continue;
                tree(w, cx, cz, L.ground(cx, cz), 36 + int((h >> 20) % 20));
            }
    }

    // D23: a map's spouts. The plot's maps have the one over the pool, in the picked material; lakes has a dozen.
    inline std::vector<Spout> mapSpouts(Map m, core::ivec3 size) {
        if (m != Map::Lakes) return {Spout{plotOrigin(size) + core::ivec3(kSpoutX, kSpoutY, kSpoutZ)}};
        const int y = size.y - 16;
        auto at = [&](float fx, float fz) { return core::ivec3(int(fx * float(size.x)), y, int(fz * float(size.z))); };
        return {
            {at(0.86f, 0.15f), mat::Water, 4},   // into the reservoir: it keeps spilling
            {at(0.30f, 0.50f), mat::Water, 3}, {at(0.55f, 0.62f), mat::Water, 3}, {at(0.15f, 0.80f), mat::Water, 3},
            {at(0.20f, 0.30f), mat::Sand, 3},  {at(0.65f, 0.30f), mat::Sand, 3},  {at(0.45f, 0.88f), mat::Sand, 3},
            {at(0.90f, 0.50f), mat::Sand, 3},  {at(0.11f, 0.13f), mat::Lava, 2},  {at(0.42f, 0.36f), mat::Lava, 2},
            {at(0.40f, 0.56f), mat::Oil, 2},   {at(0.70f, 0.55f), mat::Steam, 3},
        };
    }

    inline void buildMap(Automaton& w, Map m) {
        if (m == Map::Lakes) {
            buildLakes(w);
            return;
        }
        // The floor, across the whole world (the plot's maps build their own over it).
        for (int z = 0; z < w.size().z; ++z)
            for (int x = 0; x < w.size().x; ++x)
                for (int y = 0; y < kFloor; ++y) w.set(core::ivec3(x, y, z), mat::Stone);
        Canvas c{w, plotOrigin(w.size())};
        switch (m) {
        case Map::Cascade: buildCascade(c); break;
        case Map::Empty: buildEmpty(c); break;
        case Map::Grove: buildGrove(c); break;
        default: buildTestScene(c); break;
        }
    }

} // namespace falling_sand
