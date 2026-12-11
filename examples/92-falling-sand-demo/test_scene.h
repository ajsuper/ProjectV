// The test scene (docs/plans/falling-sand.md, D9): 256 x 128 x 256 cells at 5 cm (a plot; in a bigger world, D23, in
// its middle). A stone basin about 10 m across;
// on its west side a ledge with a dune of sand too steep to stand, slumping into the pool below; a cup of oil; a lava
// pit in a corner; and a spout above the pool. Made in code, from this layout.
#pragma once

#include <algorithm>
#include <cmath>

#include "automaton.h"

namespace falling_sand {

    // The classic maps' plot, and the world's size unless a run asks for another (D23: --world).
    constexpr int kSceneX = 256, kSceneY = 128, kSceneZ = 256;

    // D23: where a map built for the plot writes: offset to the plot's place in the world.
    struct Canvas {
        Automaton& w;
        core::ivec3 o{0};
        void set(core::ivec3 p, uint8_t m) { w.set(p + o, m); }
    };
    // The plot's place in a world of `cells`: in the middle, on the floor.
    inline core::ivec3 plotOrigin(core::ivec3 cells) { return core::ivec3((cells.x - kSceneX) / 2, 0, (cells.z - kSceneZ) / 2); }
    constexpr int kRim = 24;              // the basin's wall, thick, to x/z 24 and 232
    constexpr int kWallTop = 44;          // its height
    constexpr int kFloor = 4;             // the floor's top: cells below are stone
    constexpr int kLedgeEnd = 92;         // the ledge: x from the wall to here, top at kLedgeTop
    constexpr int kLedgeTop = 28;
    constexpr int kPoolTop = 18;          // the pool's surface

    // The lava pit's and the oil cup's boxes (x, z, inclusive), their stone walls four cells thick.
    struct Box { int x0, z0, x1, z1, top; };
    constexpr Box kLavaPit{176, 172, 226, 226, 26};
    constexpr Box kOilCup{150, 36, 200, 76, 34};

    inline bool inBox(const Box& b, int x, int z) { return x >= b.x0 && x <= b.x1 && z >= b.z0 && z <= b.z1; }
    inline bool boxWall(const Box& b, int x, int z) {
        return inBox(b, x, z) && (x < b.x0 + 4 || x > b.x1 - 4 || z < b.z0 + 4 || z > b.z1 - 4);
    }

    inline void buildTestScene(Canvas& world) {
        for (int z = 0; z < kSceneZ; ++z)
            for (int x = 0; x < kSceneX; ++x) {
                const bool rim = x < kRim || z < kRim || x >= kSceneX - kRim || z >= kSceneZ - kRim;
                const bool ledge = !rim && x < kLedgeEnd;
                int stoneTop = kFloor;
                if (rim) stoneTop = kWallTop;
                else if (ledge) stoneTop = kLedgeTop;
                if (boxWall(kLavaPit, x, z)) stoneTop = kLavaPit.top;
                if (boxWall(kOilCup, x, z)) stoneTop = kOilCup.top;
                if (inBox(kOilCup, x, z) && !boxWall(kOilCup, x, z)) stoneTop = kOilCup.top - 14;   // the cup's floor
                for (int y = 0; y < stoneTop; ++y) world.set(core::ivec3(x, y, z), mat::Stone);

                if (ledge) {
                    // A dune on the ledge, steepest at its east face, which stands past the ledge's edge's angle.
                    const float dx = float(kLedgeEnd - x), dz = float(z - 128);
                    const float crest = 26.0f - std::abs(dz) * 0.16f;
                    const float h = std::min(crest, dx * 1.6f);   // a face of slope 1.6 at the edge: it slumps
                    for (int y = stoneTop; y < stoneTop + int(h); ++y)
                        world.set(core::ivec3(x, y, z), sandAt(core::ivec3(x, y, z)));
                } else if (!rim) {
                    if (inBox(kLavaPit, x, z) && !boxWall(kLavaPit, x, z)) {
                        for (int y = stoneTop; y < kLavaPit.top - 6; ++y) world.set(core::ivec3(x, y, z), mat::Lava);
                    } else if (inBox(kOilCup, x, z) && !boxWall(kOilCup, x, z)) {
                        for (int y = stoneTop; y < kOilCup.top - 3; ++y) world.set(core::ivec3(x, y, z), mat::Oil);
                    } else if (!inBox(kLavaPit, x, z) && !inBox(kOilCup, x, z)) {
                        for (int y = stoneTop; y < kPoolTop; ++y) world.set(core::ivec3(x, y, z), mat::Water);
                    }
                }
            }
    }

    // The spout (D9): a disc of `material` above the pool, poured down at `speed` cells a tick where it is air. D23: a
    // map may have several, each with its own material (or the one picked: -1).
    constexpr int kSpoutX = 160, kSpoutY = 112, kSpoutZ = 128, kSpoutRadius = 3;
    struct Spout {
        core::ivec3 at;
        int material = -1;   // a material, or -1: the one picked
        int radius = kSpoutRadius;
    };
    inline void pour(Automaton& world, const Spout& spout, uint8_t material, int speed) {
        const int r = spout.radius;
        for (int dz = -r; dz <= r; ++dz)
            for (int dx = -r; dx <= r; ++dx) {
                if (dx * dx + dz * dz > r * r) continue;
                const core::ivec3 p = spout.at + core::ivec3(dx, 0, dz);
                if (world.cell(p).material != mat::Air) continue;
                const uint8_t m = material == mat::Sand ? sandAt(p + core::ivec3(0, int(world.tickCount() & 1023), 0)) : material;
                world.set(p, m, core::ivec3(0, -speed * kVelocityOne, 0));
            }
    }

} // namespace falling_sand
