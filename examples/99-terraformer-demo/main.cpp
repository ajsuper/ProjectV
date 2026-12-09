// ProjectV Terraformer demo (docs/plans/terraformer.md)
//
// A god's-eye view of a landscape 512 m across at 5 cm voxels: a valley with a river and a lake, foothills, a
// ridge with strata under it. Huge brushes raise and lower it by millions of voxels, built on worker threads and
// installed as whole cells; soil and sand slump to rest after them. Drawn with the renderer gallery's film.
//
//   ./terraformer_demo                  a fresh seed (printed); --seed n repeats one
//   ./terraformer_demo --size 128       a smaller world, metres (a multiple of 6.4; default 512)
//   ./terraformer_demo --sun 120,22     the sun's azimuth and elevation, degrees
//   ./terraformer_demo --headless-check (or TERRA_SELFTEST=1) no window: generation, strokes and the settle,
//                                       their hashes twice; prints TERRATEST lines, exits 0 or 1
//   ./terraformer_demo --bench          no window: generation of the whole world, its memory, and voxels a
//                                       second per brush and radius; prints TERRABENCH lines
//                                       (--bench-case physics: physics' cases; bigfall: a ball of TERRA_BIGFALL_R m,
//                                       6 by default, undercut, its fall timed)
//
// Controls: the orbit camera -- middle drag turns, the wheel zooms, W/A/S/D pan, Q/E turn; F flies (W/A/S/D,
// R/E up and down, Shift fast, middle drag looks; F again: back to the orbit). Tools (the bar at the bottom, or
// 1-7): Raise, Lower, Flatten, Mountain, Sphere add, Sphere remove, Excavate; M Sphere add's material. P physics. The left button
// applies, the right button the inverse; Ctrl+wheel the radius, Shift+wheel the strength, H the falloff's
// hardness. Arrows: the sun. G: frame generation. C prints the camera as TERRA_LOOK. F1: the dev layer.
//
//   TERRA_VIEW=overview|working|low   where the camera starts (default overview)
//   TERRA_LOOK="x,y,z,tx,ty,tz"       a fixed camera
//   TERRA_CAPTURE=path                once every cell is on the GPU, a second more, then path.tga; exits
//   TERRA_SIZE=WxH                    the window's size, held (default 1600x900; a capture 2560x1440)
//   TERRA_FOG=metres                  the air's length (default 6x the world's size: clear, a little blue far off)
//   TERRA_RING_GLOW=n                 the brush ring's emission (default 1.5; 0 a plain ring)
//   TERRA_EMITTERS=0                  film's emissive-voxel lights off (the ring then glows unlit)
//   TERRA_UPLOAD_MB=n                 voxel bytes a frame uploads at most (default: the engine's ceiling)
//   TERRA_AUTOEDIT=sphere|carve|mountain  one edit at the view's target, timed from its tick to its cells on the GPU; exits
//                                     (carve-drag, mountain-drag: held 3 s while the cursor crosses the ground at 4 m/s)
//   TERRA_PHYSICS=1                   start with physics on (P toggles it; D34). TERRA_AUTOEDIT=cap: a sandstone ball
//                                     set on the ground and excavated under; logs its fall and bake, then exits
//                                     (TERRA_BIGFALL_R=m: a ball of m metres, the ground under it carved away)
//   TERRA_FALL_MAX=n                  the most voxels a piece cut loose may be (default 67M)
//   TERRA_BREAK_MAX=n                 pieces of more voxels land whole, not breaking (default 1M)
//   TERRA_LATENCY=1                   log every brush tick's latency, part by part (D31), when sculpting by hand
//   TERRA_TICK=20|free                start with the 20 Hz tick clock on, or off (the default; T toggles it)
//   TERRA_GPU_PROFILE=1               a slow frame's report names the GPU views that took the time
//   TERRA_GUARD_MS=n                  a frame longer than this ends the run, exit 3 (default 3000)
//   TERRA_AUTOSTROKE=seconds          a stroke plays itself (a raise round a circle, then a lower) for the frame
//                                     time while stroking; the log says what it cost; exits after

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include <bgfx/bgfx.h>
#include <GLFW/glfw3.h>

#include "core/application.h"
#include "core/log.h"
#include "core/paths.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "ui/dev.h"
#include "ui/ui.h"
#include "ui/user.h"
#include "utils/editing.h"

#include "film.h"
#include "ground_physics.h"
#include "sculpt.h"

using projv::core::vec2;
using projv::core::vec3;
using projv::core::ivec3;
namespace fs = std::filesystem;

namespace {
    using Clock = std::chrono::steady_clock;
    double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

    struct Options {
        uint32_t seed = 0;
        bool     seeded = false;
        int      cells = 80;   // 512 m
        unsigned threads = 0;
        bool     headless = false, bench = false;
        std::string benchCase;   // --bench-case name: only that case of --bench
        float    sunAzimuth = 120.0f, sunElevation = 24.0f;
    };

    Options parse(int argc, char** argv) {
        Options o;
        for (int i = 1; i < argc; i++) {
            const std::string a = argv[i];
            auto next = [&] { return i + 1 < argc ? argv[++i] : "0"; };
            if (a == "--seed") { o.seed = uint32_t(std::strtoul(next(), nullptr, 10)); o.seeded = true; }
            else if (a == "--size") o.cells = std::clamp(int(std::lround(std::atof(next()) / (terra::CELL * terra::VOXEL))), 2, 80);
            else if (a == "--threads") o.threads = unsigned(std::max(1, std::atoi(next())));
            else if (a == "--headless-check") o.headless = true;
            else if (a == "--bench") o.bench = true;
            else if (a == "--bench-case") { o.bench = true; o.benchCase = next(); }
            else if (a == "--sun") {
                float az = 0.0f, el = 0.0f;
                if (std::sscanf(next(), "%f,%f", &az, &el) == 2) { o.sunAzimuth = az; o.sunElevation = std::clamp(el, -10.0f, 90.0f); }
            }
        }
        if (std::getenv("TERRA_SELFTEST")) o.headless = true;
        // A fresh seed each run (D20), from the clock; --seed repeats one.
        if (!o.seeded) o.seed = uint32_t(std::chrono::system_clock::now().time_since_epoch().count() % 1000000);
        if (o.threads == 0) o.threads = terra::defaultThreads();
        return o;
    }

    // A world made: the scene, its maps, which cells are which.
    struct Built {
        std::unique_ptr<projv::Scene> scene;
        std::unique_ptr<terra::Terrain> terrain;
        std::unique_ptr<terra::WorldScene> world;
        terra::GenStats gen;
    };
    // `riverside`: the world's middle on the river (a small world that has water in it), else the landscape's.
    Built build(uint32_t seed, int cells, terra::Workers& workers, bool riverside = false) {
        Built b;
        b.scene = std::make_unique<projv::Scene>();
        b.scene->slots.enabled = false;   // the cells keep their rows: chunk handles in the grids stay put
        const terra::Landscape land(seed);
        const float centre = 0.5f * terra::LANDSCAPE;
        b.terrain = std::make_unique<terra::Terrain>(seed, cells, riverside ? land.riverX(centre) + 12.0f : centre, centre);
        b.world = std::make_unique<terra::WorldScene>();
        terra::createComponents(*b.scene, *b.terrain, *b.world);
        b.gen = terra::generate(*b.scene, *b.terrain, *b.world, workers);
        return b;
    }

    // A stroke as ticks of 1/20 s (D10), settling as it goes; then `settleTicks` more of the settle alone (until
    // nothing is active). The sum of the ticks' stats.
    struct StrokeTotals {
        terra::TickStats sum;
        double jobMs = 0, installMs = 0, wallMs = 0;
        int ticks = 0;
    };
    StrokeTotals playStroke(terra::Sculptor& s, projv::Scene& scene, const terra::Stroke& stroke, float seconds, bool settle,
                            int settleTicks) {
        StrokeTotals tot;
        const auto t0 = Clock::now();
        auto add = [&](const terra::TickStats& st) {
            tot.sum.added += st.added;
            tot.sum.removed += st.removed;
            tot.sum.slid += st.slid;
            tot.sum.materialized += st.materialized;
            tot.sum.skipped += st.skipped;
            tot.sum.cells += st.cells;
            for (int i = 0; i < 5; i++) tot.sum.ms[i] += st.ms[i];
            for (int i = 0; i < 4; i++) tot.sum.part[i] += st.part[i];
            tot.jobMs += st.jobMs;
            tot.installMs += st.ms[4];
            tot.ticks++;
        };
        const int ticks = std::max(1, int(std::lround(seconds * 20.0f)));
        for (int i = 0; i < ticks; i++) {
            terra::TickRequest r;
            r.brush = true;
            r.stroke = stroke;
            r.seconds = 0.05f;
            r.settle = settle;
            add(s.tick(scene, r));
        }
        static const bool debug = std::getenv("TERRA_DEBUG") != nullptr;
        for (int i = 0; i < settleTicks && settle && s.activeColumns() > 0; i++) {
            terra::TickRequest r;
            r.settle = true;
            const terra::TickStats st = s.tick(scene, r);
            add(st);
            if (debug && i % 50 == 0)
                std::printf("TERRADEBUG: settle tick %d: %zu columns looked at, %llu slid, %zu active, %zu cells, %.1f ms\n", i, st.settleColumns,
                            (unsigned long long)st.slid, st.activeLeft, st.cells, st.jobMs);
        }
        tot.wallMs = msSince(t0);
        return tot;
    }

    // ---- The headless check (D18) --------------------------------------------------------------------------

    int fails = 0;
    void check(bool ok, const std::string& what) {
        std::printf("TERRATEST: %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
        if (!ok) fails++;
    }

    // Columns that changed between two heightmaps, and of those, how many have a loose top standing over the
    // settle's angle (a drop of 2 to the next column, or of 3 over three: what D19 leaves none of).
    size_t unsettled(const terra::Terrain& t, const projv::Scene& scene, const terra::WorldScene& ws, const std::vector<uint16_t>& before,
                     size_t* changedOut) {
        size_t changed = 0, bad = 0;
        for (int z = 0; z < t.nz; z++)
            for (int x = 0; x < t.nx; x++) {
                const size_t c = t.column(x, z);
                if (t.height[c] == before[c]) continue;
                changed++;
                const int h = t.height[c];
                if (h <= terra::Sculptor::MIN_HEIGHT) continue;
                const auto tiles = terra::cellTiles(scene, ws.groundGrid, ws.cellIndex(x / terra::CELL, (h - 1) / terra::CELL, z / terra::CELL));
                uint8_t slot = 0;
                if (!tiles || !projv::utils::tileTableVoxel(*tiles, ivec3(x % terra::CELL, (h - 1) % terra::CELL, z % terra::CELL), &slot)) continue;
                const int8_t m = ws.matOf[slot];
                if (m < 0 || !terra::info(terra::Mat(m)).loose) continue;
                static const int DX[4] = {1, -1, 0, 0}, DZ[4] = {0, 0, 1, -1};
                for (int d = 0; d < 4; d++) {
                    const int x1 = x + DX[d], z1 = z + DZ[d], x3 = x + 3 * DX[d], z3 = z + 3 * DZ[d];
                    if (x1 < 0 || z1 < 0 || x1 >= t.nx || z1 >= t.nz) continue;
                    if (h - t.height[t.column(x1, z1)] >= 2) { bad++; break; }
                    if (x3 < 0 || z3 < 0 || x3 >= t.nx || z3 >= t.nz) continue;
                    if (h - t.height[t.column(x3, z3)] >= 3) { bad++; break; }
                }
            }
        if (changedOut) *changedOut = changed;
        return bad;
    }

    // The heightmap agrees with the voxels: each column's top voxel is where the heightmap says, and the one over
    // it is empty. Sampled every `step` columns.
    size_t heightMismatches(const terra::Terrain& t, const projv::Scene& scene, const terra::WorldScene& ws, int step) {
        size_t bad = 0;
        for (int z = 0; z < t.nz; z += step)
            for (int x = 0; x < t.nx; x += step) {
                const int h = t.height[t.column(x, z)];
                auto solid = [&](int y) {
                    if (y < 0 || y >= terra::HEIGHT) return false;
                    const auto tiles = terra::cellTiles(scene, ws.groundGrid, ws.cellIndex(x / terra::CELL, y / terra::CELL, z / terra::CELL));
                    return tiles && projv::utils::tileTableVoxel(*tiles, ivec3(x % terra::CELL, y % terra::CELL, z % terra::CELL));
                };
                if (!solid(h - 1) || solid(h)) bad++;
            }
        return bad;
    }

    vec2 meadow(const Built& w, float x, float z);

    // Physics (D34-D36): a sandstone cap standing on the ground by a neck, excavated under; it falls, and once at
    // rest it is baked back into the ground, the heightmap matching the voxels.
    void physicsCheck(const Options& o, terra::Workers& workers) {
        Built w = build(o.seed, 10, workers, true);
        const float size = 10.0f * terra::CELL * terra::VOXEL;
        const vec2 at = meadow(w, 0.5f * size, 0.5f * size);
        projv::Application app;
        double now = 0.0;
        app.clock = [&now] { return now; };
        projv::Scene& scene = app.world.ctx().emplace<projv::Scene>(std::move(*w.scene));
        terra::GroundPhysics::install(app, size, (projv::core::executableDirectory() / "physics_materials.json").string());
        app.runStartup();
        terra::Sculptor s(*w.terrain, *w.world, workers);
        terra::GroundPhysics gp(app, *w.terrain, *w.world, s, workers);
        auto frame = [&] {
            now += 1.0 / 60.0;
            const auto t0 = Clock::now();
            app.runFrame();
            gp.stepped(msSince(t0));
            gp.update(1.0 / 60.0, false);
        };
        auto tickOf = [&](terra::Stroke st) {
            terra::TickRequest r;
            r.brush = true; r.stroke = st; r.settle = false;
            const bool carving = st.kind != terra::BrushKind::SphereAdd;
            if (carving) gp.carving(st.x, st.y, st.z, st.radius);
            s.tick(scene, r);
            gp.installed();
        };
        const float ground = float(w.terrain->height[w.terrain->column(int(at.x / terra::VOXEL), int(at.y / terra::VOXEL))]) * terra::VOXEL;
        std::printf("TERRATEST: physics: the cap's meadow at %.1f, %.1f, %.1f m\n", at.x, ground, at.y);
        // The cap: a sandstone ball whose foot sinks 0.1 m into the meadow.
        terra::Stroke cap;
        cap.kind = terra::BrushKind::SphereAdd;
        cap.x = at.x; cap.z = at.y; cap.y = ground + 2.9f; cap.radius = 3.0f; cap.material = terra::Sandstone2;
        tickOf(cap);
        gp.setEnabled(true);
        int frames = 0;
        while (!projv::runtime::hasBody(app.world, gp.ground()) && frames < 600) { frame(); frames++; }
        check(projv::runtime::hasBody(app.world, gp.ground()), "physics: the ground's collider is made, warmed over " +
              std::to_string(gp.numbers().shapeFrames) + " frames");
        for (int i = 0; i < 10; i++) frame();
        check(gp.numbers().falls == 0, "physics: a cap on its neck stands");
        // A bowl carved from the open meadow, away from the cap: nothing over it, nothing asked about, nothing falls.
        terra::Stroke bowl;
        bowl.kind = terra::BrushKind::SphereRemove;
        bowl.x = at.x + 10.0f; bowl.z = at.y; bowl.radius = 2.0f;
        bowl.y = float(w.terrain->height[w.terrain->column(int(bowl.x / terra::VOXEL), int(bowl.z / terra::VOXEL))]) * terra::VOXEL;
        if (bowl.x < size - 3.0f) {
            tickOf(bowl);
            for (int i = 0; i < 10; i++) frame();
            check(gp.numbers().falls == 0, "physics: a bowl carved in the open cuts nothing loose");
        }
        // Excavated under: the neck goes, and the cap with it.
        terra::Stroke dig;
        dig.kind = terra::BrushKind::Excavate;
        dig.x = at.x; dig.z = at.y; dig.y = ground; dig.radius = 3.0f;
        tickOf(dig);
        for (int i = 0; i < 5; i++) frame();
        const terra::PhysicsNumbers& n = gp.numbers();
        check(n.falls >= 1 && n.fallenVoxels > 500000, "physics: the excavate cut the cap loose (" + std::to_string(n.falls) + " falls, " +
              std::to_string(n.fallenVoxels) + " voxels)");
        check(gp.livePieces() + gp.liveDebris() > 0, "physics: the cap is a body");
        // It falls, lands, sleeps 3 s, and is baked back.
        int waited = 0;
        while ((gp.livePieces() + gp.liveDebris()) > 0 && waited < 60 * 60) { frame(); waited++; }
        check(gp.livePieces() + gp.liveDebris() == 0, "physics: the cap is baked back once at rest (" + std::to_string(waited / 60) + " s, " +
              std::to_string(n.baked) + " pieces, " + std::to_string(n.bakedVoxels) + " voxels; " +
              std::to_string(n.dustVoxels) + " voxels of dust from breaks where they landed)");
        check(n.bakedVoxels == n.fallenVoxels, "physics: every voxel that fell is back in the ground");
        check(heightMismatches(*w.terrain, scene, *w.world, 2) == 0, "physics: the heightmap matches the voxels after the fall and the bake");
        gp.setEnabled(false);
        for (int i = 0; i < 3; i++) frame();
        check(gp.state() == terra::GroundPhysics::State::Off && !projv::runtime::hasBody(app.world, gp.ground()),
              "physics: off again, the ground has no body");
        std::printf("TERRATEST: physics: warm %.0f ms (bounds) + %.0f ms (shapes, %d frames), the body's step %.1f ms; steps after a change "
                    "%.1f ms mean, %.1f worst (%d); bake %.1f ms, cuts %.1f ms\n", n.warmMs, n.shapesMs, n.shapeFrames, n.bodyMs,
                    n.changedSteps ? n.changedStepMs / n.changedSteps : 0.0, n.changedStepWorst, n.changedSteps, n.bakeMs, n.cutMs);
    }

    int headlessCheck(Options o) {
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        if (!o.seeded) o.seed = 7;
        const int cells = o.cells == 80 ? 10 : o.cells;   // 64 m unless --size says
        std::printf("TERRATEST: seed %u, %d x %d x %d cells (%.1f m), %u threads\n", o.seed, cells, terra::CELLS_Y, cells,
                    float(cells) * terra::CELL * terra::VOXEL, o.threads);
        terra::Workers workers(o.threads);
        auto t0 = Clock::now();
        Built a = build(o.seed, cells, workers, true);
        const double genMs = msSince(t0);
        const uint64_t hashA = terra::voxelHash(*a.scene, *a.terrain, *a.world);
        std::printf("TERRATEST: generated in %.0f ms (maps %.0f, classify %.0f, cells %.0f, install %.0f): %zu surface cells, %zu deep, "
                    "%zu water; %.1f M voxels, %.2f M water; hash %016llx\n", genMs, a.gen.mapsMs, a.gen.classifyMs, a.gen.cellsMs,
                    a.gen.installMs, a.gen.surfaceCells, a.gen.deepCells, a.gen.waterCells, a.gen.voxels / 1e6, a.gen.waterVoxels / 1e6,
                    (unsigned long long)hashA);
        {
            terra::Workers one(1);
            Built b = build(o.seed, cells, one, true);
            check(terra::voxelHash(*b.scene, *b.terrain, *b.world) == hashA, "generation is the same on one thread as on all");
            Built c = build(o.seed + 1, cells, workers, true);
            check(terra::voxelHash(*c.scene, *c.terrain, *c.world) != hashA, "another seed makes another world");
        }
        bool wellFormed = true;
        for (const projv::Chunk& ch : a.scene->chunks)
            if (ch.alive && ch.geometryPoolIndex >= 0 && !projv::utils::tileTableWellFormed(projv::utils::blobTiles(a.scene->geometryPool[size_t(ch.geometryPoolIndex)])))
                wellFormed = false;
        check(wellFormed, "every cell's tile table is well formed");
        check(a.gen.surfaceCells > 0 && a.gen.deepCells > 0 && a.gen.waterCells > 0, "the world has surface, deep and water cells");
        check(heightMismatches(*a.terrain, *a.scene, *a.world, 7) == 0, "the heightmap matches the voxels");
        {
            const terra::MemoryStats m = terra::memoryStats(*a.scene, *a.terrain, *a.world);
            std::printf("TERRATEST: memory: ground %.1f MB in %zu chunks, water %.1f MB in %zu, maps %.1f MB; %llu partial bricks, "
                        "%llu full bricks, %llu full blocks\n", m.groundBytes / 1048576.0, m.groundChunks, m.waterBytes / 1048576.0,
                        m.waterChunks, m.mapBytes / 1048576.0, (unsigned long long)m.partialBricks, (unsigned long long)m.fullBricks,
                        (unsigned long long)m.fullBlocks);
        }

        // The strokes, on two worlds made alike: the same hashes after each.
        Built b = build(o.seed, cells, workers, true);
        terra::Sculptor sa(*a.terrain, *a.world, workers), sb(*b.terrain, *b.world, workers);
        const float mid = 0.5f * float(cells) * terra::CELL * terra::VOXEL;
        // Find a flat, grassy place for the soil cut: the brick column nearest the middle with grass on top.
        // `place`: 1 the sphere's centre on the ground, 2 buried `depth` metres under it; Flatten's target is the ground
        // at its centre plus `depth`.
        struct Step { const char* name; terra::Stroke stroke; float seconds; int place = 0; float depth = 0.0f; };
        std::vector<Step> steps;
        {
            terra::Stroke raise;
            raise.kind = terra::BrushKind::Raise;
            raise.x = mid - 12.0f; raise.z = mid - 8.0f; raise.radius = 10.0f; raise.rate = 2.0f;
            steps.push_back({"raise r10 2 m/s 2 s", raise, 2.0f});
            terra::Stroke lower = raise;
            lower.kind = terra::BrushKind::Lower;
            lower.x = mid + 10.0f; lower.z = mid + 6.0f; lower.radius = 8.0f; lower.rate = 1.5f;
            steps.push_back({"lower r8 1.5 m/s 2 s", lower, 2.0f});
            terra::Stroke cut = lower;   // a hard-edged pit: vertical walls through the soil, which must slump
            cut.x = mid - 10.0f; cut.z = mid + 12.0f; cut.radius = 3.0f; cut.rate = 4.0f; cut.hardness = 0.95f;
            steps.push_back({"cut r3 hard 4 m/s 0.5 s", cut, 0.5f});
            // The T2b tools (D23-D25).
            terra::Stroke flat;
            flat.kind = terra::BrushKind::Flatten;
            flat.x = mid + 14.0f; flat.z = mid - 14.0f; flat.radius = 6.0f; flat.rate = 2.0f;   // on a hillside: 2 m either way at half the radius
            steps.push_back({"flatten r6 2 m/s 4 s", flat, 4.0f, 0, 0.5f});
            terra::Stroke peak;
            peak.kind = terra::BrushKind::Mountain;
            peak.x = mid - 16.0f; peak.z = mid + 18.0f; peak.radius = 12.0f; peak.rate = 3.0f; peak.seed = 1234u;
            steps.push_back({"mountain r12 3 m/s 3 s", peak, 3.0f});
            terra::Stroke cave = peak;   // under the new peak: a carve with rock over it
            cave.kind = terra::BrushKind::SphereRemove;
            cave.radius = 2.5f;
            steps.push_back({"sphere remove r2.5 buried", cave, 0.25f, 2, 4.0f});
            terra::Stroke into = cave;   // a lower through its roof: the tops read down through the hollow (D26)
            into.kind = terra::BrushKind::Lower;
            into.radius = 1.5f; into.rate = 4.0f; into.hardness = 0.9f;
            steps.push_back({"lower into the cave", into, 0.75f});
            terra::Stroke ball;
            ball.kind = terra::BrushKind::SphereAdd;
            ball.x = mid - 2.0f; ball.z = mid - 22.0f; ball.radius = 3.0f; ball.material = terra::Granite;
            steps.push_back({"sphere add r3 granite", ball, 0.25f, 1});
            terra::Stroke bowl = ball;
            bowl.kind = terra::BrushKind::SphereRemove;
            bowl.x = mid + 20.0f; bowl.z = mid + 20.0f;
            steps.push_back({"sphere remove r3 at the surface", bowl, 0.25f, 1});
            terra::Stroke big = ball;   // a big one: the whole ball in one tick (D27)
            big.x = mid - 4.0f; big.z = mid; big.radius = 12.0f; big.material = terra::Limestone;
            steps.push_back({"sphere add r12", big, 1.5f, 1});
            terra::Stroke pit = big;   // carved in one tick (D27)
            pit.kind = terra::BrushKind::SphereRemove;
            pit.x = mid + 16.0f; pit.z = mid - 4.0f;
            steps.push_back({"sphere remove r12", pit, 0.05f, 1});
        }
        auto heightAt = [&](const Built& w, float x, float z) {
            return int(w.terrain->height[w.terrain->column(int(x / terra::VOXEL), int(z / terra::VOXEL))]);
        };
        auto solidAt = [&](const Built& w, int x, int y, int z) {
            const auto tiles = terra::cellTiles(*w.scene, w.world->groundGrid, w.world->cellIndex(x / terra::CELL, y / terra::CELL, z / terra::CELL));
            uint8_t slot = 0;
            const bool solid = tiles && projv::utils::tileTableVoxel(*tiles, ivec3(x % terra::CELL, y % terra::CELL, z % terra::CELL), &slot);
            return solid ? int(slot) : -1;
        };
        for (Step st : steps) {
            const int groundAtCentre = heightAt(a, st.stroke.x, st.stroke.z);
            if (st.place) st.stroke.y = float(groundAtCentre) * terra::VOXEL - (st.place == 2 ? st.depth : 0.0f);
            if (st.stroke.kind == terra::BrushKind::Flatten) st.stroke.target = float(groundAtCentre) * terra::VOXEL + st.depth;
            const std::vector<uint16_t> before = a.terrain->height;
            const uint64_t h0 = terra::voxelHash(*a.scene, *a.terrain, *a.world);
            // A carve's points outside the ball, under its centre: what they were before (D27's check, below).
            const int pcx = int(st.stroke.x / terra::VOXEL), pcz = int(st.stroke.z / terra::VOXEL), pr = int(st.stroke.reach() / terra::VOXEL);
            const int pcy = int(st.stroke.y / terra::VOXEL), pcorner = int(0.75f * float(pr)), paxis = int(1.05f * float(pr)) + 1;
            std::vector<int> outsideBefore;
            if (st.stroke.kind == terra::BrushKind::SphereRemove && st.place == 1) {
                for (int sx : {-1, 1})
                    for (int sz : {-1, 1}) outsideBefore.push_back(solidAt(a, pcx + sx * pcorner, pcy - pcorner, pcz + sz * pcorner));
                outsideBefore.push_back(solidAt(a, pcx, pcy - paxis, pcz));
                outsideBefore.push_back(solidAt(a, pcx + paxis, pcy - 2, pcz));
            }
            const StrokeTotals ta = playStroke(sa, *a.scene, st.stroke, st.seconds, true, 2000);
            const StrokeTotals tb = playStroke(sb, *b.scene, st.stroke, st.seconds, true, 2000);
            const uint64_t ha = terra::voxelHash(*a.scene, *a.terrain, *a.world), hb = terra::voxelHash(*b.scene, *b.terrain, *b.world);
            size_t changed = 0;
            const size_t bad = unsettled(*a.terrain, *a.scene, *a.world, before, &changed);
            const double rate = ta.jobMs > 0 ? double(ta.sum.voxels()) / (ta.jobMs + ta.installMs) * 1000.0 : 0.0;
            std::printf("TERRATEST: %s: %d ticks, +%llu -%llu voxels, %llu slid, %zu cells made real; %zu columns changed, %zu over the "
                        "angle, %zu still settling; %.0f ms of jobs (A %.0f B %.0f C %.0f D %.0f) + %.0f ms installs = %.2f M voxels/s; "
                        "hash %016llx\n", st.name, ta.ticks, (unsigned long long)ta.sum.added, (unsigned long long)ta.sum.removed,
                        (unsigned long long)ta.sum.slid, ta.sum.materialized, changed, bad, sa.activeColumns(), ta.jobMs, ta.sum.ms[0],
                        ta.sum.ms[1], ta.sum.ms[2], ta.sum.ms[3], ta.installMs, rate / 1e6, (unsigned long long)ha);
            check(ha == hb, std::string(st.name) + ": the same voxels in both runs");
            check(ha != h0 && ta.sum.added + ta.sum.removed > 0, std::string(st.name) + ": changed the voxels");
            check(sa.activeColumns() == 0 && bad == 0, std::string(st.name) + ": settled, no loose top over its angle");
            check(ta.sum.skipped == 0 && tb.sum.skipped == 0, std::string(st.name) + ": every cell it touched was in its snapshot");
            check(heightMismatches(*a.terrain, *a.scene, *a.world, 3) == 0, std::string(st.name) + ": the heightmap matches the voxels");
            if (std::strncmp(st.name, "cut", 3) == 0) check(ta.sum.slid > 0, "the cut's soil walls slumped");
            const int cx = int(st.stroke.x / terra::VOXEL), cz = int(st.stroke.z / terra::VOXEL), r = int(st.stroke.reach() / terra::VOXEL);
            if (st.stroke.kind == terra::BrushKind::Flatten) {
                // The middle of the pad at the press's height (a voxel either way: the settle's slides at its rim).
                const int target = int(std::lround(st.stroke.target / terra::VOXEL));
                size_t at = 0, all = 0;
                for (int z = cz - r / 2; z <= cz + r / 2; z++)
                    for (int x = cx - r / 2; x <= cx + r / 2; x++) {
                        if ((x - cx) * (x - cx) + (z - cz) * (z - cz) > r * r / 4) continue;
                        all++;
                        if (std::abs(int(a.terrain->height[a.terrain->column(x, z)]) - target) <= 1) at++;
                    }
                check(at * 100 >= all * 95, "flatten: the pad's middle is at the press's height (" + std::to_string(at) + " of " + std::to_string(all) + ")");
            }
            if (st.stroke.kind == terra::BrushKind::Mountain) {
                int rose = 0, rock = 0;
                for (int z = cz - r; z <= cz + r; z += 2)
                    for (int x = cx - r; x <= cx + r; x += 2) {
                        const size_t c = a.terrain->column(x, z);
                        rose = std::max(rose, int(a.terrain->height[c]) - int(before[c]));
                        const int slot = solidAt(a, x, a.terrain->height[c] - 1, z);
                        if (slot >= 0 && a.world->matOf[size_t(slot)] >= 0 && !terra::info(terra::Mat(a.world->matOf[size_t(slot)])).loose) rock++;
                    }
                check(float(rose) * terra::VOXEL >= 3.0f, "mountain: the peak rose " + std::to_string(float(rose) * terra::VOXEL) + " m");
                check(rock > 0, "mountain: rock shows on its steep faces");
                // A round crown (D29): what it built drops a few percent at most within 0.1r of the summit.
                const int rise0 = int(a.terrain->height[a.terrain->column(cx, cz)]) - int(before[a.terrain->column(cx, cz)]);
                int lowest = rise0;
                const int tenth = std::max(1, r / 10);
                for (int z = cz - tenth; z <= cz + tenth; z++)
                    for (int x = cx - tenth; x <= cx + tenth; x++)
                        if ((x - cx) * (x - cx) + (z - cz) * (z - cz) <= tenth * tenth)
                            lowest = std::min(lowest, int(a.terrain->height[a.terrain->column(x, z)]) - int(before[a.terrain->column(x, z)]));
                char line[160];
                std::snprintf(line, sizeof line, "mountain: a round crown (built %d voxels at the summit, %d less at most within 0.1r: %.1f%%)", rise0,
                              rise0 - lowest, rise0 > 0 ? 100.0 * double(rise0 - lowest) / double(rise0) : 0.0);
                check(rise0 > 0 && (rise0 - lowest) * 100 <= rise0 * 5, line);
            }
            if (st.place == 2) {
                const int top = heightAt(a, st.stroke.x, st.stroke.z), cy = int(st.stroke.y / terra::VOXEL);
                check(ta.sum.removed > 0 && top == groundAtCentre, "sphere remove buried: carved, and no column's top moved");
                check(solidAt(a, cx, cy, cz) < 0, "sphere remove buried: the middle is hollow");
                check(solidAt(a, cx, cy + r + 10, cz) >= 0 && solidAt(a, cx, top - 1, cz) >= 0, "sphere remove buried: the overhang over it stands");
            }
            if (!outsideBefore.empty()) {
                // A bowl, not a box: empty at 0.9r on the diagonals under the centre, and nothing carved at 1.05r along
                // an axis or in the corners a cube would take (0.75r each way, under the centre).
                const int cy = int(st.stroke.y / terra::VOXEL), diag = int(0.9f * float(r) / 1.7320508f);
                bool round = true;
                for (int sx : {-1, 1})
                    for (int sz : {-1, 1})
                        if (solidAt(a, cx + sx * diag, cy - diag, cz + sz * diag) >= 0) round = false;
                std::vector<int> outsideAfter;
                for (int sx : {-1, 1})
                    for (int sz : {-1, 1}) outsideAfter.push_back(solidAt(a, cx + sx * pcorner, cy - pcorner, cz + sz * pcorner));
                outsideAfter.push_back(solidAt(a, cx, cy - paxis, cz));
                outsideAfter.push_back(solidAt(a, cx + paxis, cy - 2, cz));
                size_t solidOutside = 0;
                for (int v : outsideBefore) solidOutside += v >= 0;
                check(round && outsideAfter == outsideBefore && solidOutside >= 4,
                      std::string(st.name) + ": a bowl, not a box (empty at 0.9r on the diagonals, " + std::to_string(solidOutside) +
                          " solid points outside it untouched)");
            }
            if (st.stroke.kind == terra::BrushKind::SphereAdd) {
                const int cy = int(st.stroke.y / terra::VOXEL);
                const int slot = int(a.world->slot[st.stroke.material]);
                check(solidAt(a, cx, cy, cz) == slot && heightAt(a, st.stroke.x, st.stroke.z) > groundAtCentre + r / 2,
                      std::string(st.name) + ": the ball stands over the ground");
                // Its rim, every way: all of it done, however many ticks it took.
                bool whole = true;
                for (int k = 0; k < 6; k++) {
                    const int dxv = k == 0 ? 1 : k == 1 ? -1 : 0, dyv = k == 2 ? 1 : k == 3 ? -1 : 0, dzv = k == 4 ? 1 : k == 5 ? -1 : 0;
                    const int e = r - 3;
                    if (solidAt(a, cx + dxv * e, cy + dyv * e, cz + dzv * e) < 0) whole = false;
                }
                check(whole, std::string(st.name) + ": the whole ball is there");
                // A ball, not a cube: inside at 0.9r along a diagonal, nothing at 1.05r along an axis above it or in
                // the corner a cube would fill (0.75r each way, above the ground).
                const int diag = int(0.9f * float(r) / 1.7320508f), corner = int(0.75f * float(r));
                bool round = solidAt(a, cx + diag, cy + diag, cz + diag) == slot && solidAt(a, cx - diag, cy + diag, cz + diag) == slot;
                for (int sx : {-1, 1})
                    for (int sz : {-1, 1})
                        if (solidAt(a, cx + sx * corner, cy + corner, cz + sz * corner) >= 0) round = false;
                if (solidAt(a, cx, cy + int(1.05f * float(r)) + 1, cz) >= 0) round = false;
                check(round, std::string(st.name) + ": a ball, not a cube (inside at 0.9r on a diagonal, empty in a cube's corners)");
            }
        }
        // A mountain dragged: its ridges kept per column for the press (D31, revised) give the voxels computing them
        // afresh gives.
        {
            terra::Stroke drag;
            drag.kind = terra::BrushKind::Mountain;
            drag.radius = 8.0f; drag.rate = 3.0f; drag.seed = 4321u;
            sb.cacheRidges = false;
            for (int i = 0; i < 12; i++) {
                drag.x = mid + 6.0f + 0.7f * float(i); drag.z = mid - 20.0f;
                playStroke(sa, *a.scene, drag, 0.05f, true, 0);
                playStroke(sb, *b.scene, drag, 0.05f, true, 0);
            }
            sb.cacheRidges = true;
            check(terra::voxelHash(*a.scene, *a.terrain, *a.world) == terra::voxelHash(*b.scene, *b.terrain, *b.world),
                  "mountain dragged: the ridges kept per column give the voxels computed afresh");
            for (int i = 0; i < 400 && (sa.activeColumns() || sb.activeColumns()); i++) {
                terra::TickRequest r;
                r.settle = true;
                sa.tick(*a.scene, r);
                sb.tick(*b.scene, r);
            }
        }
        // D28: the settle ends. A deep hard cut, then the settle alone: the sum of squared heights falls with every
        // tick that moves a voxel, the active columns reach none, and an idle world stays still.
        {
            terra::Stroke cut;
            cut.kind = terra::BrushKind::Lower;
            cut.x = mid + 2.0f; cut.z = mid + 24.0f; cut.radius = 7.0f; cut.rate = 8.0f; cut.hardness = 0.95f;
            playStroke(sa, *a.scene, cut, 0.5f, true, 0);
            auto energy = [&] {
                uint64_t e = 0;
                for (uint16_t h : a.terrain->height) e += uint64_t(h) * uint64_t(h);
                return e;
            };
            const size_t startActive = sa.activeColumns();
            uint64_t e = energy(), slid = 0;
            bool falls = true;
            int ticks = 0, rises = 0;
            size_t lastActive = startActive, peakActive = startActive;
            for (; ticks < 1000 && sa.activeColumns() > 0; ticks++) {
                terra::TickRequest r;
                r.settle = true;
                const terra::TickStats ts = sa.tick(*a.scene, r);
                const uint64_t e2 = energy();
                if (ts.slid > 0 ? e2 >= e : e2 != e) falls = false;
                e = e2;
                slid += ts.slid;
                rises += sa.activeColumns() > lastActive;
                lastActive = sa.activeColumns();
                peakActive = std::max(peakActive, lastActive);
            }
            std::printf("TERRATEST: settle after a deep cut: %zu columns active at first (%zu at most), %d ticks to rest, %llu voxels slid, "
                        "the count rose on %d ticks (neighbours woken)\n", startActive, peakActive, ticks, (unsigned long long)slid, rises);
            check(startActive > 0 && slid > 0, "settle: the deep cut gave it work");
            check(falls, "settle: every tick that slid lowered the sum of squared heights (D28)");
            check(sa.activeColumns() == 0, "settle: at rest within 1000 ticks (" + std::to_string(ticks) + ")");
            // D32: what slides runs on down to where it rests, so a deep cut rests in a few ticks (62 a column a pass).
            check(ticks <= 20, "settle: the deep cut rests in 20 ticks or fewer (" + std::to_string(ticks) + ": slides avalanche)");
            const uint64_t still = terra::voxelHash(*a.scene, *a.terrain, *a.world);
            size_t idleActive = 0;
            for (int i = 0; i < 20; i++) {
                terra::TickRequest r;
                r.settle = true;
                sa.tick(*a.scene, r);
                idleActive += sa.activeColumns();
            }
            check(idleActive == 0 && terra::voxelHash(*a.scene, *a.terrain, *a.world) == still, "settle: an idle world stays at rest");
            check(heightMismatches(*a.terrain, *a.scene, *a.world, 3) == 0, "settle: the heightmap matches the voxels");
        }
        bool formed = true;
        for (const projv::Chunk& ch : a.scene->chunks)
            if (ch.alive && ch.geometryPoolIndex >= 0 && !projv::utils::tileTableWellFormed(projv::utils::blobTiles(a.scene->geometryPool[size_t(ch.geometryPoolIndex)])))
                formed = false;
        check(formed, "every tile table is well formed after the strokes");
        physicsCheck(o, workers);
        std::printf("TERRATEST: %s\n", fails ? "FAIL" : "PASS");
        return fails ? 1 : 0;
    }

    // ---- --bench ------------------------------------------------------------------------------------------

    // The grassy column nearest (x, z), metres, searched outward on a 2 m grid: where a carve has soil to slide.
    vec2 meadow(const Built& w, float x, float z) {
        const terra::Terrain& t = *w.terrain;
        for (int ring = 0; ring < 60; ring++)
            for (int k = -ring; k <= ring; k++)
                for (int side = 0; side < 4; side++) {
                    const int i = side < 2 ? k : (side == 2 ? -ring : ring), j = side < 2 ? (side == 0 ? -ring : ring) : k;
                    const float px = x + 2.0f * float(i), pz = z + 2.0f * float(j);
                    const int vx = int(px / terra::VOXEL), vz = int(pz / terra::VOXEL);
                    if (vx < 400 || vz < 400 || vx >= t.nx - 400 || vz >= t.nz - 400) continue;
                    const int h = t.height[t.column(vx, vz)];
                    const auto tiles = terra::cellTiles(*w.scene, w.world->groundGrid, w.world->cellIndex(vx / terra::CELL, (h - 1) / terra::CELL, vz / terra::CELL));
                    uint8_t slot = 0;
                    if (tiles && projv::utils::tileTableVoxel(*tiles, ivec3(vx % terra::CELL, (h - 1) % terra::CELL, vz % terra::CELL), &slot) &&
                        w.world->matOf[slot] == terra::Grass && t.brick(vx, vz).water == 0)
                        return vec2(px, pz);
                }
        return vec2(x, z);
    }

    int bench(Options o) {
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        if (!o.seeded) o.seed = 7;
        std::printf("TERRABENCH: seed %u, %d x %d x %d cells (%.0f m), %u threads\n", o.seed, o.cells, terra::CELLS_Y, o.cells,
                    float(o.cells) * terra::CELL * terra::VOXEL, o.threads);
        terra::Workers workers(o.threads);
        Built a = build(o.seed, o.cells, workers);
        std::printf("TERRABENCH: generation %.2f s: maps %.2f, classify %.2f, cells %.2f, install %.2f; %zu surface cells, %zu deep, "
                    "%zu water; %.0f M voxels made, %.1f M water\n", a.gen.totalMs / 1000.0, a.gen.mapsMs / 1000.0, a.gen.classifyMs / 1000.0,
                    a.gen.cellsMs / 1000.0, a.gen.installMs / 1000.0, a.gen.surfaceCells, a.gen.deepCells, a.gen.waterCells,
                    a.gen.voxels / 1e6, a.gen.waterVoxels / 1e6);
        const terra::MemoryStats m = terra::memoryStats(*a.scene, *a.terrain, *a.world);
        std::printf("TERRABENCH: memory: ground %.0f MB (%zu chunks, %zu blobs), water %.0f MB (%zu chunks), maps %.0f MB; %.1f M partial "
                    "bricks, %.1f M full bricks, %.2f M full blocks\n", m.groundBytes / 1048576.0, m.groundChunks, m.uniqueBlobs,
                    m.waterBytes / 1048576.0, m.waterChunks, m.mapBytes / 1048576.0, m.partialBricks / 1e6, m.fullBricks / 1e6, m.fullBlocks / 1e6);
        terra::Sculptor s(*a.terrain, *a.world, workers);
        const float mid = 0.5f * float(o.cells) * terra::CELL * terra::VOXEL;
        const float reach = std::min(mid * 0.8f, 75.0f);
        // A mountain dragged (the user's: 141 ms a tick, the heights 40-49 ms of it -- the ridges' noise recomputed
        // whenever the centre moved): r50 at 5 m/s, the centre a metre on each tick, 40 ticks; A (the heights) a tick.
        if (o.benchCase == "mountain-drag") {
            terra::Stroke st;
            st.kind = terra::BrushKind::Mountain;
            st.radius = std::min(50.0f, reach); st.rate = 5.0f; st.seed = 99u;
            double a0 = 0.0, aWorst = 0.0, job = 0.0;
            for (int i = 0; i < 40; i++) {
                st.x = mid - 20.0f + float(i); st.z = mid;
                terra::TickRequest r;
                r.brush = true; r.stroke = st; r.settle = true;
                const terra::TickStats ts = s.tick(*a.scene, r);
                a0 += ts.ms[0]; aWorst = std::max(aWorst, ts.ms[0]); job += ts.jobMs;
            }
            std::printf("TERRABENCH: mountain r50 dragged 1 m a tick, 40 ticks: A (heights) %.1f ms a tick, worst %.1f; job %.1f ms a tick; hash %016llx\n",
                        a0 / 40, aWorst, job / 40, (unsigned long long)terra::voxelHash(*a.scene, *a.terrain, *a.world));
            return 0;
        }
        // The hand session's carve (the user's: 119 ms a tick, 547 at worst): a 20 m ball carved and dragged across a
        // meadow -- a new stamp each time the cursor has gone half the radius, the ticks between the settle's alone
        // (one pass each, the brush held) -- for 60 ticks, then the settle to rest; the job a tick.
        if (o.benchCase == "drag") {
            vec2 at = meadow(a, mid, mid);
            terra::Stroke st;
            st.kind = terra::BrushKind::SphereRemove;
            st.radius = terra::SPHERE_MAX;
            double sum = 0.0, worst = 0.0, settle = 0.0;
            int n = 0;
            for (int i = 0; i < 60; i++) {
                st.x = at.x + 10.0f * float(i / 4); st.z = at.y;
                if (i % 4 == 0)   // between, the same stamp: the sculptor does nothing new for it
                    st.y = float(a.terrain->height[a.terrain->column(int(st.x / terra::VOXEL), int(st.z / terra::VOXEL))]) * terra::VOXEL;
                terra::TickRequest r;
                r.brush = true; r.stroke = st; r.settle = true;
                const terra::TickStats ts = s.tick(*a.scene, r);
                sum += ts.jobMs; worst = std::max(worst, ts.jobMs); settle += ts.ms[2] + ts.ms[3]; n++;
            }
            int ticks = 0;
            double rest = 0.0, restWorst = 0.0;
            while (s.activeColumns() > 0 && ticks < 4000) {
                terra::TickRequest q;
                q.settle = true;
                const terra::TickStats ts = s.tick(*a.scene, q);
                rest += ts.jobMs; restWorst = std::max(restWorst, ts.jobMs);
                ticks++;
            }
            std::printf("TERRABENCH: drag-carve r20, 60 ticks: job %.1f ms a tick (settle %.1f), worst %.1f; then %d settle ticks to rest, %.1f ms "
                        "a tick, worst %.1f\n", sum / n, settle / n, worst, ticks, ticks ? rest / ticks : 0.0, restWorst);
            return 0;
        }
        // A 20 m carve on a meadow, then the settle alone to rest, tick by tick: what the soil sliding into the hole
        // costs (the user's hand session: settle-only ticks of 55-60 ms after a carve).
        // Physics on the ground (D14, D34): turning it on (bounds, shapes, the body's step), a 20 m carve's step, and a
        // sandstone cap excavated under -- its fall, its pieces, the bake -- each timed, at 512 m.
        if (o.benchCase == "physics" || o.benchCase == "bigfall") {
            const vec2 at = meadow(a, mid, mid);
            projv::Application app;
            double now = 0.0;
            app.clock = [&now] { return now; };
            projv::Scene& scene = app.world.ctx().emplace<projv::Scene>(std::move(*a.scene));
            terra::GroundPhysics::install(app, 2.0f * mid, (projv::core::executableDirectory() / "physics_materials.json").string());
            app.runStartup();
            terra::GroundPhysics gp(app, *a.terrain, *a.world, s, workers);
            double worst = 0.0;
            auto frame = [&] {
                now += 1.0 / 60.0;
                const auto t0 = Clock::now();
                app.runFrame();
                const double ms = msSince(t0);
                worst = std::max(worst, ms);
                gp.stepped(ms);
                gp.update(1.0 / 60.0, false);
                return ms;
            };
            auto tickOf = [&](terra::Stroke st) {
                terra::TickRequest r;
                r.brush = true; r.stroke = st; r.settle = false;
                if (st.kind != terra::BrushKind::SphereAdd) gp.carving(st.x, st.y, st.z, st.radius);
                const terra::TickStats ts = s.tick(scene, r);
                gp.installed();
                return ts;
            };
            gp.setEnabled(true);
            int frames = 0;
            while (!projv::runtime::hasBody(app.world, gp.ground()) && frames < 2000) { frame(); frames++; }
            frame();
            const terra::PhysicsNumbers& n = gp.numbers();
            std::printf("TERRABENCH: physics on: bounds %.0f ms on the workers, shapes %.0f ms over %d frames (worst frame %.1f ms), the "
                        "body's step %.0f ms; %zu parts\n", n.warmMs, n.shapesMs, n.shapeFrames, worst, n.bodyMs,
                        app.world.get<projv::PhysicsBody>(gp.ground()).voxelParts.size());
            double idle = 0.0;
            for (int i = 0; i < 20; i++) idle += frame();
            std::printf("TERRABENCH: physics: an idle step %.2f ms\n", idle / 20.0);
            const float ground = float(a.terrain->height[a.terrain->column(int(at.x / terra::VOXEL), int(at.y / terra::VOXEL))]) * terra::VOXEL;
            terra::Stroke carve;
            carve.kind = terra::BrushKind::SphereRemove;
            carve.x = at.x + 40.0f; carve.z = at.y; carve.radius = terra::SPHERE_MAX;
            carve.y = float(a.terrain->height[a.terrain->column(int(carve.x / terra::VOXEL), int(carve.z / terra::VOXEL))]) * terra::VOXEL;
            const terra::TickStats ts = tickOf(carve);
            const double carveMs = frame();
            std::printf("TERRABENCH: physics: a 20 m carve (%zu cells, %.1f M voxels): the step after it %.0f ms, %zu falls\n", ts.cells,
                        (ts.added + ts.removed) / 1e6, carveMs, n.falls);
            // bigfall: a ball of TERRA_BIGFALL_R m (6) instead, the ground under it carved away.
            const bool big = o.benchCase == "bigfall";
            const float capR = big ? (std::getenv("TERRA_BIGFALL_R") ? float(std::atof(std::getenv("TERRA_BIGFALL_R"))) : 6.0f) : 3.0f;
            terra::Stroke cap;
            cap.kind = terra::BrushKind::SphereAdd;
            cap.x = at.x; cap.z = at.y; cap.y = ground + capR - 0.1f; cap.radius = capR; cap.material = terra::Sandstone2;
            tickOf(cap);
            const double capMs = frame();
            terra::Stroke dig;
            dig.kind = terra::BrushKind::Excavate;
            dig.x = at.x; dig.z = at.y; dig.y = ground; dig.radius = 3.0f;
            if (big) {   // a ball as big as the cap, its centre half of it under the ground: the ground around its foot gone
                dig.kind = terra::BrushKind::SphereRemove;
                dig.y = ground - 0.5f * capR;
                dig.radius = capR;
            }
            tickOf(dig);
            worst = 0.0;
            const double fallMs = frame();
            double sum = 0.0;
            int count = 0;
            size_t most = 0;
            while (gp.livePieces() + gp.liveDebris() > 0 && count < 60 * 60) {
                sum += frame();
                count++;
                most = std::max(most, gp.livePieces() + gp.liveDebris());
            }
            std::printf("TERRABENCH: physics: a %.0f m sandstone cap added (step %.0f ms) and excavated under: the step that cut it loose %.0f ms "
                        "(%zu voxels); then %d frames (%.1f s) to rest and baked, %.1f ms a frame, worst %.0f; %zu pieces and debris at most, "
                        "%zu baked; bakes %.0f ms, cuts %.0f ms in all\n", capR, capMs, fallMs, n.fallenVoxels, count, count / 60.0,
                        count ? sum / count : 0.0, worst, most, n.baked, n.bakeMs, n.cutMs);
            return 0;
        }
        if (o.benchCase.empty() || o.benchCase == "carve") {
            vec2 at = meadow(a, mid, mid);
            terra::Stroke st;
            st.kind = terra::BrushKind::SphereRemove;
            st.x = at.x; st.z = at.y; st.radius = terra::SPHERE_MAX;
            st.y = float(a.terrain->height[a.terrain->column(int(st.x / terra::VOXEL), int(st.z / terra::VOXEL))]) * terra::VOXEL;
            terra::TickRequest r;
            r.brush = true; r.stroke = st; r.settle = true;
            const terra::TickStats first = s.tick(*a.scene, r);
            std::printf("TERRABENCH: carve r20 at %.0f,%.0f: job %.1f ms (B %.1f, C %.1f, D %.1f: copies %.1f, edits %.1f), %zu cells, %zu active\n",
                        st.x, st.z, first.jobMs, first.ms[1], first.ms[2], first.ms[3], first.settlePart[0], first.settlePart[1], first.cells,
                        first.activeLeft);
            const std::vector<uint16_t> carved = a.terrain->height;
            int ticks = 0;
            double total = 0.0, worst = 0.0, c = 0.0, dCopies = 0.0, dEdits = 0.0, dAll = 0.0, install = 0.0;
            uint64_t slid = 0;
            size_t cells = 0;
            int passes = 0;
            const auto t0 = Clock::now();
            while (s.activeColumns() > 0 && ticks < 4000) {
                terra::TickRequest q;
                q.settle = true;
                const terra::TickStats ts = s.tick(*a.scene, q);
                ticks++;
                total += ts.jobMs; worst = std::max(worst, ts.jobMs);
                c += ts.ms[2]; dAll += ts.ms[3]; dCopies += ts.settlePart[0]; dEdits += ts.settlePart[1]; install += ts.ms[4];
                slid += ts.slid; cells += ts.cells; passes += ts.passes;
                if (std::getenv("TERRA_DEBUG") && (ticks <= 10 || ticks % 25 == 0))
                    std::printf("TERRADEBUG: settle tick %d: %d passes, %zu columns, %llu slid, %zu cells, %zu active; job %.1f (C %.1f, D %.1f: walks %.1f, copies "
                                "%.1f, edits %.1f), install %.1f\n", ticks, ts.passes, ts.settleColumns, (unsigned long long)ts.slid, ts.cells,
                                ts.activeLeft, ts.jobMs, ts.ms[2], ts.ms[3], ts.settlePart[2], ts.settlePart[0], ts.settlePart[1], ts.ms[4]);
            }
            {
                uint64_t moved = 0;
                size_t columns = 0;
                for (size_t i = 0; i < carved.size(); i++)
                    if (carved[i] != a.terrain->height[i]) { moved += uint64_t(std::abs(int(carved[i]) - int(a.terrain->height[i]))); columns++; }
                std::printf("TERRABENCH: the carve's settle changed %zu columns by %.2f M voxels in all (half of it moved)\n", columns, moved / 1e6);
            }
            std::printf("TERRABENCH: the carve's settle: %d ticks to rest (%.1f s at 20 Hz, %.1f s wall), %d passes, %.2f M voxels slid, %.1f cells a "
                        "tick; job %.1f ms a tick, worst %.1f (C %.1f, D %.1f: copies %.1f, edits %.1f), install %.1f\n", ticks, ticks / 20.0,
                        msSince(t0) / 1000.0, passes, slid / 1e6, ticks ? double(cells) / ticks : 0.0, ticks ? total / ticks : 0.0, worst,
                        ticks ? c / ticks : 0.0, ticks ? dAll / ticks : 0.0, ticks ? dCopies / ticks : 0.0, ticks ? dEdits / ticks : 0.0,
                        ticks ? install / ticks : 0.0);
            if (o.benchCase == "carve") return 0;
        }
        for (terra::BrushKind kind : {terra::BrushKind::Raise, terra::BrushKind::Lower})
            for (float radius : {5.0f, 20.0f, 50.0f, 75.0f}) {
                if (radius > reach) continue;
                for (bool settle : {false, true}) {
                    terra::Stroke st;
                    st.kind = kind;
                    st.x = mid + (kind == terra::BrushKind::Raise ? -0.3f : 0.3f) * reach;
                    st.z = mid;
                    st.radius = radius;
                    st.rate = 1.0f;
                    const StrokeTotals t = playStroke(s, *a.scene, st, 1.0f, settle, 0);
                    const double rate = double(t.sum.voxels()) / ((t.jobMs + t.installMs) / 1000.0);
                    std::printf("TERRABENCH: %-5s r%-3.0f 1 m/s %-9s %2d ticks: %6.2f M voxels changed (+%.2f -%.2f, %.2f slid), %3zu cells "
                                "(%zu made real); job %.1f ms a tick (A %.1f B %.1f C %.1f D %.1f), install %.2f ms: %.2f M voxels/s\n",
                                terra::brushName(kind), radius, settle ? "settling" : "", t.ticks, t.sum.voxels() / 1e6, t.sum.added / 1e6,
                                t.sum.removed / 1e6, t.sum.slid / 1e6, t.sum.cells / size_t(std::max(t.ticks, 1)), t.sum.materialized,
                                t.jobMs / t.ticks, t.sum.ms[0] / t.ticks, t.sum.ms[1] / t.ticks, t.sum.ms[2] / t.ticks, t.sum.ms[3] / t.ticks,
                                t.installMs / t.ticks, rate / 1e6);
                }
            }
        // D27's defaults and ceilings: Raise at the default 5 m/s and the top 20 m/s at r75 (cut to the tick's budget).
        for (float rate : {5.0f, 20.0f}) {
            terra::Stroke st;
            st.kind = terra::BrushKind::Raise;
            st.x = mid; st.z = mid; st.radius = std::min(75.0f, reach); st.rate = rate;
            const StrokeTotals t = playStroke(s, *a.scene, st, 1.0f, true, 0);
            std::printf("TERRABENCH: Raise r%.0f %.0f m/s, 20 ticks: %.2f M voxels, job %.1f ms a tick: %.2f M voxels/s\n", st.radius, rate,
                        t.sum.voxels() / 1e6, t.jobMs / t.ticks, double(t.sum.voxels()) / ((t.jobMs + t.installMs) / 1000.0) / 1e6);
        }
        // A sphere at its largest, stamped once: the whole ball in one tick (D27), the job and the install timed, and
        // the bytes its cells' tables hold (what the GPU then uploads).
        for (terra::BrushKind kind : {terra::BrushKind::SphereAdd, terra::BrushKind::SphereRemove}) {
            terra::Stroke st;
            st.kind = kind;
            st.x = mid - 0.3f * reach; st.z = mid + 0.3f * reach; st.radius = terra::SPHERE_MAX;
            st.y = float(a.terrain->height[a.terrain->column(int(st.x / terra::VOXEL), int(st.z / terra::VOXEL))]) * terra::VOXEL;
            for (projv::GeometryBlob& blob : a.scene->geometryPool) blob.dirty = false;
            terra::TickRequest r;
            r.brush = true; r.stroke = st; r.settle = false;
            const auto t0 = Clock::now();
            const terra::TickStats ts = s.tick(*a.scene, r);
            const double wall = msSince(t0);
            uint64_t bytes = 0;
            size_t blobs = 0;
            for (const projv::GeometryBlob& blob : a.scene->geometryPool)
                if (blob.refCount > 0 && blob.dirty) {
                    const projv::utils::TileTable& t = projv::utils::blobTiles(blob);
                    bytes += t.texels.size() * 4 + t.materials.size();
                    blobs++;
                }
            std::printf("TERRABENCH: %-13s r%.0f once: %.1f M voxels, %zu cells; job %.1f ms (B %.1f: copies %.1f, voxels %.1f, tops %.1f, "
                        "water %.1f), install %.1f ms, %.0f ms in all; %zu blobs dirty, %.1f MB of tables\n", terra::brushName(kind), st.radius,
                        (ts.added + ts.removed) / 1e6, ts.cells, ts.jobMs, ts.ms[1], ts.part[0], ts.part[1], ts.part[2], ts.part[3], ts.ms[4], wall,
                        blobs, bytes / 1048576.0);
        }
        // The T2b tools: a mountain held, and the spheres at their largest dragged half a metre a tick (D24, D25).
        for (terra::BrushKind kind : {terra::BrushKind::Mountain, terra::BrushKind::SphereAdd, terra::BrushKind::SphereRemove}) {
            terra::Stroke st;
            st.kind = kind;
            st.x = mid;
            st.z = mid + (kind == terra::BrushKind::Mountain ? -0.4f : 0.4f) * reach;
            st.radius = kind == terra::BrushKind::Mountain ? std::min(50.0f, reach) : terra::SPHERE_MAX;
            st.rate = 3.0f;
            StrokeTotals sum;
            double worst = 0.0;
            for (int i = 0; i < 20; i++) {
                if (terra::isSphere(kind)) st.y = float(a.terrain->height[a.terrain->column(int(st.x / terra::VOXEL), int(st.z / terra::VOXEL))]) * terra::VOXEL;
                const StrokeTotals t = playStroke(s, *a.scene, st, 0.05f, true, 0);
                sum.sum.added += t.sum.added; sum.sum.removed += t.sum.removed; sum.sum.slid += t.sum.slid;
                sum.jobMs += t.jobMs; sum.installMs += t.installMs;
                for (int k = 0; k < 5; k++) sum.sum.ms[k] += t.sum.ms[k];
                for (int k = 0; k < 4; k++) sum.sum.part[k] += t.sum.part[k];
                worst = std::max(worst, t.jobMs);
                if (terra::isSphere(kind)) st.x += 0.5f;
            }
            std::printf("TERRABENCH: %-13s r%-3.0f a tick: A %.1f, B %.1f (copies %.1f, voxels %.1f, tops %.1f, water %.1f), C %.1f, D %.1f ms\n",
                        terra::brushName(kind), st.radius, sum.sum.ms[0] / 20, sum.sum.ms[1] / 20, sum.sum.part[0] / 20, sum.sum.part[1] / 20,
                        sum.sum.part[2] / 20, sum.sum.part[3] / 20, sum.sum.ms[2] / 20, sum.sum.ms[3] / 20);
            std::printf("TERRABENCH: %-13s r%-3.0f %d ticks: %.2f M voxels (+%.2f -%.2f, %.2f slid); job %.1f ms a tick, worst %.1f: %.2f M voxels/s\n",
                        terra::brushName(kind), st.radius, 20, (sum.sum.added + sum.sum.removed + 2 * sum.sum.slid) / 1e6, sum.sum.added / 1e6,
                        sum.sum.removed / 1e6, sum.sum.slid / 1e6, sum.jobMs / 20.0, worst,
                        double(sum.sum.added + sum.sum.removed + 2 * sum.sum.slid) / ((sum.jobMs + sum.installMs) / 1000.0) / 1e6);
        }
        // What the settle does to a raised disc left to itself (D19's cap: columns a tick).
        {
            size_t ticks = 0;
            uint64_t slid = 0;
            double ms = 0;
            const auto t0 = Clock::now();
            while (s.activeColumns() > 0 && ticks < 4000) {
                terra::TickRequest r;
                r.settle = true;
                const terra::TickStats st = s.tick(*a.scene, r);
                slid += st.slid;
                ms += st.jobMs + st.ms[4];
                ticks++;
            }
            std::printf("TERRABENCH: the settle after: %zu ticks to rest, %.2f M voxels slid, %.1f ms a tick (%.1f s wall)\n", ticks, slid / 1e6,
                        ticks ? ms / double(ticks) : 0.0, msSince(t0) / 1000.0);
        }
        // The baseline (D10): a voxel more on every column of a 20 m disc, through the engine's edit queue on this
        // thread (utils::queueVoxelAdd + updateScene, what runtime::editVoxels applies at a step), then the same
        // through the workers (a hard-edged raise of one voxel, one tick, no settle).
        {
            const float bx = mid + 0.3f * reach, bz = mid - 0.3f * reach, r = std::min(20.0f, reach);
            std::vector<projv::PendingVoxelOp> ops;
            for (int z = int((bz - r) / terra::VOXEL); z <= int((bz + r) / terra::VOXEL); z++)
                for (int x = int((bx - r) / terra::VOXEL); x <= int((bx + r) / terra::VOXEL); x++) {
                    const float dx = (float(x) + 0.5f) * terra::VOXEL - bx, dz = (float(z) + 0.5f) * terra::VOXEL - bz;
                    if (dx * dx + dz * dz > r * r * 0.9f) continue;
                    ops.push_back({true, ivec3(x, a.terrain->height[a.terrain->column(x, z)], z), 0u, a.world->slot[terra::Soil]});
                }
            auto t0 = Clock::now();
            projv::utils::queueVoxelAdd(*a.scene, a.world->ground, ops);
            projv::utils::updateScene(*a.scene);
            const double queueMs = msSince(t0);
            for (const projv::PendingVoxelOp& op : ops) a.terrain->height[a.terrain->column(op.position.x, op.position.z)]++;
            terra::Stroke st;
            st.kind = terra::BrushKind::Raise;
            st.x = bx; st.z = bz; st.radius = r; st.hardness = 0.95f;
            st.rate = terra::VOXEL / 0.05f;   // one voxel a tick
            terra::TickRequest req;
            req.brush = true;
            req.stroke = st;
            req.settle = false;
            t0 = Clock::now();
            const terra::TickStats ts = s.tick(*a.scene, req);
            const double workerMs = msSince(t0);
            std::printf("TERRABENCH: baseline: %.2f M voxels through the edit queue on one thread: %.0f ms (%.2f M voxels/s); %.2f M through "
                        "the workers: %.1f ms (%.1f M voxels/s)\n", ops.size() / 1e6, queueMs, ops.size() / 1e6 / (queueMs / 1000.0),
                        ts.voxels() / 1e6, workerMs, ts.voxels() / 1e6 / (workerMs / 1000.0));
        }
        const terra::MemoryStats after = terra::memoryStats(*a.scene, *a.terrain, *a.world);
        std::printf("TERRABENCH: memory after: ground %.0f MB, water %.0f MB\n", after.groundBytes / 1048576.0, after.waterBytes / 1048576.0);
        return 0;
    }

    // ---- The program --------------------------------------------------------------------------------------

    // The camera (D16): an orbit round a target on the ground, or a free flight.
    struct Camera {
        vec3  target{0.0f};
        float yaw = 0.6f, pitch = -0.6f, distance = 450.0f;
        bool  flying = false;
        vec3  flyPosition{0.0f};
        float flyYaw = 0.0f, flyPitch = -0.2f;
        bool  fixed = false;   // TERRA_LOOK
        vec3  fixedPosition{0.0f}, fixedTarget{0.0f};

        static vec3 dir(float yaw, float pitch) { return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)}; }
        vec3 forward() const {
            if (fixed) return glm::normalize(fixedTarget - fixedPosition);
            return flying ? dir(flyYaw, flyPitch) : dir(yaw, pitch);
        }
        vec3 position() const {
            if (fixed) return fixedPosition;
            return flying ? flyPosition : target - dir(yaw, pitch) * distance;
        }
    };

    // Sphere add's materials (D25), M cycles.
    constexpr terra::Mat SPHERE_MATERIALS[] = {terra::Granite, terra::Limestone, terra::Sandstone2, terra::Soil, terra::Sand};
    constexpr const char* SPHERE_MATERIAL_NAMES[] = {"granite", "limestone", "sandstone", "soil", "sand"};

    // What a flush uploads at most (D2): no cap of the demo's own -- the engine's (three quarters of bgfx's staging
    // buffer, known-latent-issues #35) rules. TERRA_UPLOAD_MB sets a lower one.
    projv::VoxelMemory voxelMemory() {
        const char* mb = std::getenv("TERRA_UPLOAD_MB");
        const uint64_t perFrame = mb ? uint64_t(std::max(1, std::atoi(mb))) : 1024ull;
        return projv::VoxelMemory{0, perFrame << 20};
    }

    struct Hud {
        std::string brush = "Raise", radius, strength, detailLabel, detail, rate, statusLabel, status, seed, tick, physics = "off";
        bool controls = true;   // the controls panel, unfolded (K)
        std::string loadingTitle = "Making the land", loadingDetail;
    };

    struct Demo {
        Options options;
        projv::Application* app = nullptr;
        // The world: made on a thread at startup, taken in when done.
        std::thread loader;
        std::atomic<bool> loaded{false};
        Built pending;
        std::unique_ptr<terra::Terrain> terrain;
        std::unique_ptr<terra::WorldScene> world;
        std::unique_ptr<terra::Workers> workers;
        std::unique_ptr<terra::Sculptor> sculptor;
        std::unique_ptr<terra::GroundPhysics> physics;   // P (D34); off by default
        bool physicsAtStart = false;                      // TERRA_PHYSICS=1
        Clock::time_point stepsFrom;                      // the fixed steps' clock (beforeSteps)
        uint64_t stepsBefore = 0;
        bool ready = false;
        Clock::time_point began = Clock::now();
        // The brush.
        terra::BrushKind brush = terra::BrushKind::Raise;
        int   materialIndex = 0;          // Sphere add's material, in SPHERE_MATERIALS (M)
        bool  wasApplying = false;        // the button was down last frame: a press starts when it goes down
        float flattenTarget = 0.0f;       // the height under the press (D23)
        uint32_t presses = 0;             // a mountain's ridges are seeded per press (D24)
        int   toolIndex = 0;              // the tool bar's highlighted slot (D22), the brush as an int for the HUD
        float radius = 20.0f, rate = 5.0f, hardness = 0.0f;   // D27: 5 m/s by default, Shift+wheel 0.25-20
        bool  cursorHit = false;
        vec3  cursorPoint{0.0f};
        double tickClock = 0.0;      // simulated seconds since the last tick was started
        double brushClock = 0.0;     // ... since the last brush tick (the brush's step, D10)
        bool   tickClockOn = false;  // T: ticks at most 20 a second; off (the default), the next starts once the last is installed (D31)
        // What a wanted brush tick waits for (D31): the tick clock, back-pressure, a settle tick running.
        bool   wanted = false;
        int    waitReason = 0;       // 1 clock, 2 back-pressure, 3 a settle tick
        double waitMs[4] = {};
        Clock::time_point wantedAt;
        double lastTickAt = 0.0;
        uint64_t voxelsThisSecond = 0;
        double ratePerSecond = 0.0;
        double waitedMs = 0.0;       // back-pressure this second
        int    installedFrame = -1;  // a tick installed this frame: the next waits for its flush (D31)
        std::vector<char> leftDirty;  // per blob: still dirty after the last flush -- what back-pressure waits for (D31)
        // The brush ring (D16): a loose chunk of its own.
        projv::ComponentHandle ringComponent = projv::INVALID_COMPONENT_HANDLE;
        projv::ChunkHandle ringChunk = projv::INVALID_CHUNK_HANDLE;
        uint8_t ringSlot[2] = {0, 0};
        vec3 ringAt{-1.0f};
        float ringRadius = -1.0f, ringThick = -1.0f;
        int ringInverse = -1;
        // The GPU levels by distance (D2).
        double lodAge = 1.0;
        // Drawing.
        Camera camera;
        float sunAzimuth = 120.0f, sunElevation = 24.0f;
        film::Settings filmSettings;
        film::SceneScale filmScene;
        film::FrameGenerator generator;
        bool  has = false;
        int   frame = 0;
        vec3  prevPosition{0.0f}, prevDirection{0.0f, 0.0f, 1.0f}, prevSun{0.0f};
        Clock::time_point last = Clock::now();
        double logAge = 0.0, worstMs = 0.0, flushMs = 0.0, flushWorst = 0.0;
        int    logFrames = 0, settledFrames = 0;
        double renderCallMs = 0.0;
        std::vector<uint32_t> dirtyBefore;
        uint32_t flushBlobs = 0, flushUpdates = 0;
        uint64_t flushBytes = 0;
        bool  firstLoadDone = false, gpuProfile = false, guardTripped = false;
        Clock::time_point readyAt;
        // Each brush tick, from its start to its cells on the GPU (the edit's latency, logged each second).
        struct EditTrack {
            Clock::time_point wantedAt, start, installedAt, cleanAt;
            int startFrame = 0, installFrame = 0, cleanFrame = 0;
            double jobMs = 0.0;
            double waitMs[4] = {};        // [1] clock, [2] back-pressure, [3] a settle tick
            double part[4] = {};          // the edit's: copies, voxels, tops, water
            double heightsMs = 0.0;       // the brush's new heights (A)
            uint64_t voxels = 0;
            double prepareMs = 0.0, editMs = 0.0, settleMs = 0.0, pollMs = 0.0, installMs = 0.0, flushMs = 0.0;
            int flushes = 0;
            bool installed = false, clean = false;
            std::vector<projv::ChunkHandle> chunks;
        };
        std::list<EditTrack> edits;
        EditTrack* collecting = nullptr;   // the brush tick whose job is running: its installs go here
        size_t editCount = 0;
        int    settleTicks = 0;           // settle ticks of their own this second (no brush), and their jobs
        double settleMsSum = 0.0, settleWorstMs = 0.0;
        double editMsSum = 0.0, editWorstMs = 0.0;
        int editWorstFrames = 0;
        // TERRA_AUTOEDIT
        std::string autoEdit;
        double autoEditAt = 0.0;
        int   readyFrame = 0;
        float  capGround = 0.0f;          // TERRA_AUTOEDIT=cap: the ground under the target before the ball
        vec3   sphereAt{0.0f};            // where the sphere is stamped: the press, moved only by a drag
        int    slowReports = 0;   // 1: the frame after a slow one reports too
        Hud hud;
        // TERRA_AUTOSTROKE
        double autoSeconds = 0.0, autoAt = 0.0;
        double strokeFrameMs = 0.0, strokeWorstMs = 0.0;
        int strokeFrames = 0;
        uint64_t strokeVoxels = 0;
        vec3 sun() const {
            const float az = glm::radians(sunAzimuth), el = glm::radians(sunElevation);
            return {std::cos(el) * std::cos(az), std::sin(el), std::cos(el) * std::sin(az)};
        }
    };

    float worldSize(const Demo& d) { return float(d.options.cells) * terra::CELL * terra::VOXEL; }

    // The ground's height at x, z (metres), from the heightmap; 0 outside the world.
    float groundAt(Demo& d, float x, float z) {
        if (!d.terrain) return 0.0f;
        const int vx = int(std::floor(x / terra::VOXEL)), vz = int(std::floor(z / terra::VOXEL));
        if (vx < 0 || vz < 0 || vx >= d.terrain->nx || vz >= d.terrain->nz) return 0.0f;
        std::shared_lock lock(d.sculptor->heightLock());
        return float(d.terrain->height[d.terrain->column(vx, vz)]) * terra::VOXEL;
    }

    // Where a ray first meets the ground (the heightmap): marched in steps, then bisected.
    bool pickGround(Demo& d, vec3 origin, vec3 dir, vec3& hit) {
        if (!d.terrain) return false;
        const float size = worldSize(d);
        std::shared_lock lock(d.sculptor->heightLock());
        auto below = [&](vec3 p) {
            const int vx = int(std::floor(p.x / terra::VOXEL)), vz = int(std::floor(p.z / terra::VOXEL));
            if (vx < 0 || vz < 0 || vx >= d.terrain->nx || vz >= d.terrain->nz) return false;
            return p.y < float(d.terrain->height[d.terrain->column(vx, vz)]) * terra::VOXEL;
        };
        float t = 0.0f, step = 0.5f;
        vec3 prev = origin;
        for (int i = 0; i < 8000 && t < 3000.0f; i++) {
            t += step;
            const vec3 p = origin + dir * t;
            if (p.y < -10.0f) return false;
            if (p.x > -50.0f && p.z > -50.0f && p.x < size + 50.0f && p.z < size + 50.0f && below(p)) {
                vec3 a = prev, b = p;
                for (int k = 0; k < 16; k++) {
                    const vec3 m = 0.5f * (a + b);
                    (below(m) ? b : a) = m;
                }
                hit = b;
                return true;
            }
            prev = p;
            step = std::min(2.0f, 0.5f + t * 0.002f);
        }
        return false;
    }

    // Where a ray first meets a solid voxel (Excavate, D36: a cliff's face under its overhang, which the heightmap
    // cannot see): marched in half-voxel steps where it is under the heightmap, in longer ones over it.
    bool pickVoxel(Demo& d, vec3 origin, vec3 dir, vec3& hit) {
        if (!d.terrain) return false;
        const auto& scene = d.app->world.ctx().get<projv::Scene>();
        const float size = worldSize(d);
        std::shared_lock lock(d.sculptor->heightLock());
        float t = 0.0f;
        for (int i = 0; i < 400000 && t < 3000.0f; i++) {
            const vec3 p = origin + dir * t;
            if (p.y < -1.0f) return false;
            const int vx = int(std::floor(p.x / terra::VOXEL)), vy = int(std::floor(p.y / terra::VOXEL)), vz = int(std::floor(p.z / terra::VOXEL));
            if (p.x < 0.0f || p.z < 0.0f || p.x >= size || p.z >= size) { t += 0.5f; continue; }
            const float over = p.y - float(d.terrain->height[d.terrain->column(vx, vz)]) * terra::VOXEL;
            if (over > 0.0f) { t += std::clamp(over * 0.5f, 0.5f * terra::VOXEL, 1.0f); continue; }
            if (vy >= 0 && vy < terra::HEIGHT) {
                const auto tiles = terra::cellTiles(scene, d.world->groundGrid,
                                                    d.world->cellIndex(vx / terra::CELL, vy / terra::CELL, vz / terra::CELL));
                if (tiles && projv::utils::tileTableVoxel(*tiles, ivec3(vx % terra::CELL, vy % terra::CELL, vz % terra::CELL))) {
                    hit = p;
                    return true;
                }
            }
            t += 0.5f * terra::VOXEL;
        }
        return false;
    }

    // The ring's voxels where the brush meets the ground: a circle of `radius` round `at`, its line `thick` metres
    // wide, gold or red (the inverse).
    void updateRing(Demo& d, projv::Scene& scene, bool show, bool inverse, float radius) {
        if (d.ringChunk == projv::INVALID_CHUNK_HANDLE) return;
        projv::Chunk& chunk = scene.chunks[d.ringChunk];
        const float dist = glm::length(d.camera.position() - d.cursorPoint);
        const float thick = std::max(0.1f, dist * 0.003f);
        const bool moved = glm::length(d.cursorPoint - d.ringAt) > thick * 0.5f || std::abs(radius - d.ringRadius) > 1e-3f ||
                           std::abs(thick - d.ringThick) > thick * 0.25f || int(inverse) != d.ringInverse;
        auto hide = [&] {
            auto& loose = scene.looseChunks;
            loose.erase(std::remove(loose.begin(), loose.end(), d.ringChunk), loose.end());
            scene.looseChunkCount = uint32_t(loose.size());
        };
        if (!show) { hide(); d.ringRadius = -1.0f; return; }
        if (!moved) return;
        d.ringAt = d.cursorPoint;
        d.ringRadius = radius;
        d.ringThick = thick;
        d.ringInverse = int(inverse);
        constexpr int RES = 256;
        const float span = 2.0f * (radius + thick) * 1.08f;
        const float voxel = span / float(RES);
        const vec3 corner = d.cursorPoint - vec3(0.5f * span);
        projv::utils::TileTableBuilder builder(RES);
        std::map<int, projv::utils::TileBlockCells> blocks;
        const int line = std::max(1, int(std::ceil(thick / voxel)));
        const int samples = int(std::ceil(6.2832f * radius / (voxel * 0.5f)));
        const uint8_t slot = d.ringSlot[inverse ? 1 : 0];
        for (int i = 0; i < samples; i++) {
            const float a = 6.2832f * float(i) / float(samples);
            const float x = d.cursorPoint.x + radius * std::cos(a), z = d.cursorPoint.z + radius * std::sin(a);
            const float y = groundAt(d, x, z) + 0.5f * thick;
            const ivec3 v(int((x - corner.x) / voxel), int((y - corner.y) / voxel), int((z - corner.z) / voxel));
            for (int dy = 0; dy < line; dy++)
                for (int dz = 0; dz < line; dz++)
                    for (int dx = 0; dx < line; dx++) {
                        const ivec3 p = v + ivec3(dx - line / 2, dy, dz - line / 2);
                        if (p.x < 0 || p.y < 0 || p.z < 0 || p.x >= RES || p.y >= RES || p.z >= RES) continue;
                        const int key = (p.x >> 4) + 16 * ((p.y >> 4) + 16 * (p.z >> 4));
                        auto it = blocks.find(key);
                        if (it == blocks.end()) { it = blocks.emplace(key, projv::utils::TileBlockCells{}).first; it->second.fill(0); }
                        it->second[size_t((p.x & 15) + 16 * ((p.y & 15) + 16 * (p.z & 15)))] = uint16_t(slot + 1);
                    }
        }
        for (auto& [key, cells] : blocks) builder.add(ivec3(key % 16, (key / 16) % 16, key / 256), cells);
        chunk.header.position = corner;
        chunk.header.scale = span;
        chunk.header.voxelScale = voxel;
        chunk.nativeScale = span;
        chunk.headerDirty = true;
        projv::utils::replaceChunkTiles(scene, d.ringChunk, builder.finish());
        if (std::find(scene.looseChunks.begin(), scene.looseChunks.end(), d.ringChunk) == scene.looseChunks.end()) {
            scene.looseChunks.push_back(d.ringChunk);
            scene.looseChunkCount = uint32_t(scene.looseChunks.size());
        }
    }

    // The level a ground cell is drawn at by its distance from the camera (D2): full detail to 100 m, level 1
    // (0.2 m) to 300 m, level 2 (0.8 m) past it; 10% of margin either way so a cell at a border does not flicker.
    uint32_t levelFor(float distance, uint32_t current) {
        const float edges[2] = {100.0f, 300.0f};
        uint32_t level = 0;
        for (float e : edges) if (distance > e) level++;
        if (level != current) {
            const float edge = edges[std::min(level, current)];
            if (std::abs(distance - edge) < 0.1f * edge) return current;
        }
        return level;
    }

    float cellDistance(const Demo& d, const projv::Chunk& c, vec3 eye) {
        const vec3 centre = c.header.position + vec3(0.5f * c.header.scale);
        const vec3 offset = glm::max(glm::abs(eye - centre) - vec3(0.5f * c.header.scale), vec3(0.0f));
        (void)d;
        return glm::length(offset);
    }

    // A finished tick: installed (main thread). Called before a tick may start, and again just before the flush, so
    // a job that ends mid-frame goes up in this frame's flush rather than the next one's (D31).
    void takeTick(Demo& d, projv::Scene& scene) {
        terra::TickStats done;
        if (!d.sculptor || !d.sculptor->poll(scene, done)) return;
        if (d.physics) d.physics->installed();
        d.installedFrame = d.frame;
        if (d.collecting) {
            Demo::EditTrack& e = *d.collecting;
            e.installed = true;
            e.installFrame = d.frame;
            e.installedAt = Clock::now();
            e.jobMs = done.jobMs;
            e.editMs = done.ms[0] + done.ms[1];
            e.settleMs = done.ms[2] + done.ms[3];
            for (int i = 0; i < 4; i++) e.part[i] = done.part[i];
            e.heightsMs = done.ms[0];
            e.voxels = done.added + done.removed;
            e.installMs = done.ms[4];
            e.pollMs = std::chrono::duration<double, std::milli>(e.installedAt - done.finished).count() - done.ms[4];
            d.collecting = nullptr;
            if (e.chunks.empty()) d.edits.remove_if([&](const Demo::EditTrack& x) { return &x == &e; });   // changed nothing
        }
        else {   // a settle tick of its own
            d.settleTicks++;
            d.settleMsSum += done.jobMs;
            d.settleWorstMs = std::max(d.settleWorstMs, done.jobMs);
        }
        d.voxelsThisSecond += done.voxels();
        if (d.autoSeconds > 0.0) d.strokeVoxels += done.voxels();
    }

    void applyLevels(Demo& d, projv::Scene& scene) {
        const vec3 eye = d.camera.position();
        for (int32_t gi : {d.world->groundGrid, d.world->waterGrid})
            for (int32_t h : scene.grids[size_t(gi)].cellToChunk) {
                if (h < 0) continue;
                projv::Chunk& c = scene.chunks[size_t(h)];
                if (c.geometryPoolIndex == d.world->placeholderBlob) continue;   // never seen; shared by thousands
                const uint32_t level = levelFor(cellDistance(d, c, eye), c.requestedLOD);
                if (level != c.requestedLOD) projv::requestChunkLOD(scene, projv::ChunkHandle(h), terra::CELL >> (2 * level));
            }
    }

    // ---- Startup and loading ----

    void openUi(projv::Application& app, Demo& d) {
        const fs::path here = projv::core::executableDirectory();
        projv::ui::user::loadFont(app, (here / "shared_ui/fonts/LatoLatin-Regular.ttf").string());
        projv::ui::user::loadFont(app, (here / "shared_ui/fonts/LatoLatin-Bold.ttf").string());
        projv::ui::user::model(app, "hud")
            .bind("brush", &d.hud.brush).bind("radius", &d.hud.radius).bind("strength", &d.hud.strength)
            .bind("detailLabel", &d.hud.detailLabel).bind("detail", &d.hud.detail).bind("rate", &d.hud.rate)
            .bind("statusLabel", &d.hud.statusLabel).bind("status", &d.hud.status).bind("seed", &d.hud.seed).bind("tick", &d.hud.tick).bind("physics", &d.hud.physics).bind("tool", &d.toolIndex)
            .bind("controls", &d.hud.controls);
        projv::ui::user::model(app, "loading").bind("title", &d.hud.loadingTitle).bind("detail", &d.hud.loadingDetail);
        // The tool bar's slots send "tool n" when clicked (D22).
        app.events().on<projv::ui::UiAction>([&app](const projv::ui::UiAction& a) {
            if (a.name == "controls") { app.world.ctx().get<Demo>().hud.controls = !app.world.ctx().get<Demo>().hud.controls; return; }
            if (a.name != "tool" || a.args.empty()) return;
            const int i = std::atoi(a.args[0].c_str());
            if (i >= 0 && i < terra::BRUSH_COUNT) app.world.ctx().get<Demo>().brush = terra::BrushKind(i);
        });
        projv::ui::user::open(app, "loading", (here / "ui/loading.rml").string());
    }

    void startup(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
        // An unattended run's window keeps its size (a tiling window manager would give it whatever shape the
        // screen has room for): 1600 x 900, a capture 2560 x 1440, or TERRA_SIZE=WxH.
        const bool unattended = std::getenv("TERRA_CAPTURE") || std::getenv("TERRA_AUTOSTROKE") || std::getenv("TERRA_AUTOEDIT");
        int width = 1600, height = 900;
        if (std::getenv("TERRA_CAPTURE")) width = 2560, height = 1440;
        if (const char* v = std::getenv("TERRA_SIZE")) std::sscanf(v, "%dx%d", &width, &height);
        renderInstance.initialize(width, height, "ProjectV Terraformer");
        if (unattended || std::getenv("TERRA_SIZE")) {
            glfwSetWindowAttrib(renderInstance.window, GLFW_RESIZABLE, GLFW_FALSE);
            glfwSetWindowSize(renderInstance.window, width, height);
        }
        projv::graphics::installPlatform(app, renderInstance);
        projv::ui::UiOptions ui;
        ui.devShown = false;
        projv::ui::installUi(app, renderInstance, ui);
        if (!film::install(renderInstance, 1)) std::exit(1);
        // TERRA_GPU_PROFILE=1: bgfx's GPU timers, for a slow frame's report (off by default: the NVIDIA driver's
        // timer queries crash now and then, known-latent-issues #25).
        d.gpuProfile = std::getenv("TERRA_GPU_PROFILE") != nullptr;
        if (d.gpuProfile) bgfx::setDebug(BGFX_DEBUG_PROFILER);
        openUi(app, d);
        app.world.ctx().emplace<projv::Scene>();
        app.world.ctx().emplace<projv::GPUData>(projv::graphics::createTexturesForScene(app.world.ctx().get<projv::Scene>(), voxelMemory()));
        d.sunAzimuth = d.options.sunAzimuth;
        d.sunElevation = d.options.sunElevation;
        d.hud.seed = "seed " + std::to_string(d.options.seed);
        projv::core::info("terraformer: seed {} (--seed {} repeats it), {} x {} cells, {} threads", d.options.seed, d.options.seed,
                          d.options.cells, d.options.cells, d.options.threads);
        d.workers = std::make_unique<terra::Workers>(d.options.threads);
        if (const char* p = std::getenv("TERRA_PHYSICS")) d.physicsAtStart = std::atoi(p) != 0;
        d.began = Clock::now();
        d.loader = std::thread([&d] {
            d.pending = build(d.options.seed, d.options.cells, *d.workers);
            d.loaded = true;
        });
    }

    // The world made: taken into the scene, the GPU's copy made again, the ring and the camera set.
    void takeWorld(projv::Application& app, Demo& d) {
        d.loader.join();
        auto& scene = app.world.ctx().get<projv::Scene>();
        scene = std::move(*d.pending.scene);
        d.terrain = std::move(d.pending.terrain);
        d.world = std::move(d.pending.world);
        d.sculptor = std::make_unique<terra::Sculptor>(*d.terrain, *d.world, *d.workers);
        d.physics = std::make_unique<terra::GroundPhysics>(app, *d.terrain, *d.world, *d.sculptor, *d.workers);
        if (d.physicsAtStart) d.physics->setEnabled(true);
        d.sculptor->onInstalled = [&d](projv::Scene& s, projv::ChunkHandle h) {
            const uint32_t level = levelFor(cellDistance(d, s.chunks[h], d.camera.position()), 0);
            if (level) projv::requestChunkLOD(s, h, terra::CELL >> (2 * level));
            if (d.collecting) d.collecting->chunks.push_back(h);
        };
        const terra::GenStats& g = d.pending.gen;
        const terra::MemoryStats m = terra::memoryStats(scene, *d.terrain, *d.world);
        projv::core::info("terraformer: made in {:.1f} s (maps {:.1f}, cells {:.1f}): {} surface cells, {} deep, {} water; ground {:.0f} MB, "
                          "water {:.0f} MB, maps {:.0f} MB", g.totalMs / 1000.0, g.mapsMs / 1000.0, g.cellsMs / 1000.0, g.surfaceCells,
                          g.deepCells, g.waterCells, m.groundBytes / 1048576.0, m.waterBytes / 1048576.0, m.mapBytes / 1048576.0);

        // The brush ring: a loose chunk of its own, gold or red, glowing a little (no collider: nothing spawns it).
        {
            projv::ComponentRecord rec;
            rec.kind = projv::ComponentKind::Chunk;
            rec.name = "brush ring";
            rec.sourcePath = "internal/terraformer";
            d.ringComponent = projv::utils::reserveComponentSlot(scene);
            projv::utils::placeComponent(scene, d.ringComponent, std::move(rec));
            const uint32_t gold = projv::packRGB10(1.0f, 0.72f, 0.18f), red = projv::packRGB10(0.95f, 0.16f, 0.10f);
            d.ringSlot[0] = projv::utils::internMaterial(scene, scene.components[d.ringComponent], "ring", gold);
            d.ringSlot[1] = projv::utils::internMaterial(scene, scene.components[d.ringComponent], "ring inverse", red);
            const char* glow = std::getenv("TERRA_RING_GLOW");
            const float ringGlow = glow ? std::max(0.0f, float(std::atof(glow))) : 1.5f;
            for (int i = 0; i < 2; i++)
                projv::utils::setMaterialProperties(scene, d.ringComponent, d.ringSlot[i], i ? red : gold, projv::packSurfaceWord(0.3f, 0.0f, 0.0f, 1.0f),
                                                    projv::packExtraWord(ringGlow, 0.0f, 0u));
            projv::ChunkHeader hdr;
            hdr.position = vec3(0.0f);
            hdr.scale = 1.0f;
            hdr.voxelScale = 1.0f / 256.0f;
            hdr.resolution = 256;
            projv::Chunk chunk = projv::utils::createChunk(hdr);
            chunk.componentHandle = d.ringComponent;
            chunk.alive = true;
            projv::internChunkGeometry(scene, chunk);
            d.ringChunk = projv::utils::allocateChunkSlot(scene, std::move(chunk));
        }

        // Film at 5 cm: its reach in metres as the island's.
        const float size = worldSize(d);
        d.filmScene.finest = terra::VOXEL;
        d.filmScene.radius = 0.75f * size;
        d.filmScene.ground = 0.0f;
        d.filmScene.height = float(terra::HEIGHT) * terra::VOXEL;
        d.filmSettings.skyReach = 8.0f / terra::VOXEL;
        d.filmSettings.farReach = 64.0f / terra::VOXEL;
        d.filmSettings.shaftFalloff = 30.0f;
        // The air at 512 m: film's default length (1.6x the scene's radius, ~600 m) puts most of the world under
        // a grey veil from the overview. Six times the size keeps the far side clear with a little blue in it;
        // the shafts' near haze, built up over 30 m, would veil every surface past that.
        const char* fog = std::getenv("TERRA_FOG");
        d.filmScene.fogLength = fog ? std::max(50.0f, float(std::atof(fog))) : 6.0f * size;
        d.filmSettings.shaftStrength = 0.04f;
        if (const char* e = std::getenv("TERRA_EMITTERS")) d.filmSettings.emitters = std::atoi(e) != 0;
        d.filmSettings.waterFlowX = 0.0f;
        d.filmSettings.waterFlowZ = 0.15f;

        // Where the camera starts (TERRA_VIEW): the whole world from above, a working view of a valley side, or
        // low over the river.
        Camera& cam = d.camera;
        cam.target = vec3(0.5f * size, 0.0f, 0.5f * size);
        cam.target.y = groundAt(d, cam.target.x, cam.target.z);
        cam.distance = std::min(450.0f, size * 0.9f);
        const char* view = std::getenv("TERRA_VIEW");
        if (view && std::string(view) == "working") { cam.distance = std::min(110.0f, size * 0.6f); cam.pitch = -0.55f; }
        if (view && std::string(view) == "low") {
            cam.flying = true;
            cam.flyPosition = vec3(0.3f * size, 0.0f, 0.35f * size);
            cam.flyPosition.y = groundAt(d, cam.flyPosition.x, cam.flyPosition.z) + 12.0f;
            cam.flyYaw = 0.8f;
            cam.flyPitch = -0.12f;
        }
        if (const char* at = std::getenv("TERRA_LOOK")) {
            float v[6];
            if (std::sscanf(at, "%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
                cam.fixed = true;
                cam.fixedPosition = vec3(v[0], v[1], v[2]);
                cam.fixedTarget = vec3(v[3], v[4], v[5]);
            }
        }
        if (const char* s = std::getenv("TERRA_AUTOSTROKE")) d.autoSeconds = std::max(1.0, std::atof(s));
        if (const char* s = std::getenv("TERRA_AUTOEDIT")) d.autoEdit = s;
        if (const char* s = std::getenv("TERRA_TICK")) d.tickClockOn = std::string(s) == "20";

        // The scene changed whole: the GPU's copy is made again; far cells start coarse.
        applyLevels(d, scene);
        auto& gpu = app.world.ctx().get<projv::GPUData>();
        projv::graphics::destroyGPUData(gpu);
        app.world.ctx().insert_or_assign<projv::GPUData>(projv::graphics::createTexturesForScene(scene, voxelMemory()));
        d.readyFrame = d.frame;
        d.readyAt = Clock::now();
        projv::ui::user::hide(app, "loading");
        projv::ui::user::open(app, "hud", (projv::core::executableDirectory() / "ui/hud.rml").string());
        d.ready = true;
        d.has = false;
    }

    void loading(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        if (d.ready) return;
        d.hud.loadingDetail = std::to_string(int(msSince(d.began) / 1000.0)) + " s  -  seed " + std::to_string(d.options.seed);
        if (d.loaded) takeWorld(app, d);
    }

    // The last PreUpdate system: the fixed steps (physics) run between it and the controls, which time them.
    void beforeSteps(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        d.stepsFrom = Clock::now();
        d.stepsBefore = app.time().fixedStep;
    }

    // ---- Controls ----

    void controls(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        if (!d.ready) return;
        if (d.physics && app.time().fixedStep != d.stepsBefore) d.physics->stepped(msSince(d.stepsFrom));
        const auto& input = app.world.ctx().get<projv::Input>();
        const float dt = app.time().unscaledDelta;
        Camera& cam = d.camera;
        // The sun.
        const float sunRate = input.down(projv::Key::LeftShift) ? 4.0f : 1.0f;
        if (input.down(projv::Key::Left))  d.sunAzimuth -= 40.0f * sunRate * dt;
        if (input.down(projv::Key::Right)) d.sunAzimuth += 40.0f * sunRate * dt;
        if (input.down(projv::Key::Up))    d.sunElevation = std::min(90.0f, d.sunElevation + 25.0f * sunRate * dt);
        if (input.down(projv::Key::Down))  d.sunElevation = std::max(-5.0f, d.sunElevation - 25.0f * sunRate * dt);
        if (input.pressed(projv::Key::G)) d.filmSettings.frameGen = !d.filmSettings.frameGen;
        if (input.pressed(projv::Key::F) && !cam.fixed) {
            if (!cam.flying) { cam.flyPosition = cam.position(); cam.flyYaw = cam.yaw; cam.flyPitch = cam.pitch; }
            else {
                // Back to the orbit, round the point the flight looks at.
                vec3 hit;
                if (pickGround(d, cam.flyPosition, cam.forward(), hit)) { cam.target = hit; cam.distance = glm::length(hit - cam.flyPosition); }
                cam.yaw = cam.flyYaw;
                cam.pitch = std::clamp(cam.flyPitch, -1.45f, -0.1f);
            }
            cam.flying = !cam.flying;
        }
        const bool ctrl = input.down(projv::Key::LeftControl) || input.down(projv::Key::RightControl);
        const bool shift = input.down(projv::Key::LeftShift) || input.down(projv::Key::RightShift);
        // The brush.
        static const projv::Key toolKeys[terra::BRUSH_COUNT] = {projv::Key::Num1, projv::Key::Num2, projv::Key::Num3,
                                                               projv::Key::Num4, projv::Key::Num5, projv::Key::Num6, projv::Key::Num7};
        for (int i = 0; i < terra::BRUSH_COUNT; i++)
            if (input.pressed(toolKeys[i])) d.brush = terra::BrushKind(i);
        if (input.pressed(projv::Key::M)) d.materialIndex = (d.materialIndex + 1) % int(std::size(SPHERE_MATERIALS));
        if (input.pressed(projv::Key::K)) d.hud.controls = !d.hud.controls;
        if (input.pressed(projv::Key::T)) d.tickClockOn = !d.tickClockOn;
        if (input.pressed(projv::Key::P) && d.physics) d.physics->setEnabled(d.physics->state() == terra::GroundPhysics::State::Off);
        if (input.pressed(projv::Key::H)) d.hardness = d.hardness > 0.5f ? 0.0f : (d.hardness > 0.0f ? 0.9f : 0.5f);
        if (input.scroll.y != 0.0f) {
            const float k = std::pow(1.15f, input.scroll.y);
            if (ctrl) d.radius = std::clamp(d.radius * k, 2.5f, 75.0f);
            else if (shift) d.rate = std::clamp(d.rate * k, 0.25f, 20.0f);
            else if (!cam.flying) cam.distance = std::clamp(cam.distance / k, 15.0f, 750.0f);
        }
        if (cam.fixed) return;
        // Middle drag turns (the orbit) or looks (the flight).
        if (input.down(projv::MouseButton::Middle)) {
            float& yaw = cam.flying ? cam.flyYaw : cam.yaw;
            float& pitch = cam.flying ? cam.flyPitch : cam.pitch;
            yaw += input.cursorDelta.x * 0.005f;
            pitch = std::clamp(pitch - input.cursorDelta.y * 0.005f, cam.flying ? -1.5f : -1.45f, cam.flying ? 1.5f : -0.1f);
        }
        if (cam.flying) {
            float speed = (shift ? 60.0f : 12.0f) * (ctrl ? 0.1f : 1.0f) * dt;
            const vec3 fwd = Camera::dir(cam.flyYaw, cam.flyPitch), right{-std::sin(cam.flyYaw), 0.0f, std::cos(cam.flyYaw)};
            if (input.down(projv::Key::W)) cam.flyPosition += fwd * speed;
            if (input.down(projv::Key::S)) cam.flyPosition -= fwd * speed;
            if (input.down(projv::Key::D)) cam.flyPosition += right * speed;
            if (input.down(projv::Key::A)) cam.flyPosition -= right * speed;
            if (input.down(projv::Key::R)) cam.flyPosition.y += speed;
            if (input.down(projv::Key::E)) cam.flyPosition.y -= speed;
            cam.flyPosition.y = std::max(cam.flyPosition.y, groundAt(d, cam.flyPosition.x, cam.flyPosition.z) + 0.5f);
        } else {
            if (input.down(projv::Key::Q)) cam.yaw -= 1.2f * dt;
            if (input.down(projv::Key::E)) cam.yaw += 1.2f * dt;
            const float speed = cam.distance * 0.8f * dt * (shift ? 3.0f : 1.0f);
            const vec3 fwd{std::cos(cam.yaw), 0.0f, std::sin(cam.yaw)}, right{-std::sin(cam.yaw), 0.0f, std::cos(cam.yaw)};
            if (input.down(projv::Key::W)) cam.target += fwd * speed;
            if (input.down(projv::Key::S)) cam.target -= fwd * speed;
            if (input.down(projv::Key::D)) cam.target += right * speed;
            if (input.down(projv::Key::A)) cam.target -= right * speed;
            const float size = worldSize(d);
            cam.target.x = std::clamp(cam.target.x, 0.0f, size);
            cam.target.z = std::clamp(cam.target.z, 0.0f, size);
            // The target eases to the ground under it.
            const float g = groundAt(d, cam.target.x, cam.target.z);
            cam.target.y += (g - cam.target.y) * std::min(1.0f, 6.0f * dt);
            // And the eye stays over the ground.
            const vec3 eye = cam.position();
            const float under = groundAt(d, eye.x, eye.z) + 2.0f;
            if (eye.y < under) cam.pitch = std::max(-1.45f, cam.pitch - 0.5f * dt);
        }
        if (input.pressed(projv::Key::C)) {
            const vec3 p = cam.position(), to = p + cam.forward() * 50.0f;
            projv::core::info("terraformer: TERRA_LOOK={:.1f},{:.1f},{:.1f},{:.1f},{:.1f},{:.1f} --sun {:.0f},{:.0f} --seed {}", p.x, p.y, p.z,
                              to.x, to.y, to.z, d.sunAzimuth, d.sunElevation, d.options.seed);
        }
    }

    // ---- The stroke (D10) ----

    void sculpting(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        if (!d.ready) return;
        auto& scene = app.world.ctx().get<projv::Scene>();
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        const auto& input = app.world.ctx().get<projv::Input>();
        const float dt = app.time().unscaledDelta;

        // Where the cursor meets the ground.
        const vec2 window = renderInstance.getWindowResolution();
        vec2 cursor = input.cursor;
        bool applying = !input.wantCaptureMouse && (input.down(projv::MouseButton::Left) || input.down(projv::MouseButton::Right));
        bool inverse = input.down(projv::MouseButton::Right) && !input.down(projv::MouseButton::Left);
        terra::BrushKind kind = d.brush;
        // TERRA_AUTOSTROKE: a raise round a circle for the first half, a lower for the second.
        if (!d.autoEdit.empty() && d.firstLoadDone) {
            // TERRA_AUTOEDIT: a second after everything is on the GPU, one edit at the view's target -- a 20 m ball
            // added or carved (pressed for one tick), or a 50 m mountain held 3 s -- then a second to watch it, and out.
            // "carve-drag" and "mountain-drag": held 3 s while the cursor crosses the ground at 4 m/s (the hand
            // session's dragged carve and ridge).
            d.autoEditAt += dt;
            const bool drag = d.autoEdit.size() > 5 && d.autoEdit.compare(d.autoEdit.size() - 5, 5, "-drag") == 0;
            const std::string what = drag ? d.autoEdit.substr(0, d.autoEdit.size() - 5) : d.autoEdit;
            const bool mountain = what == "mountain";
            const double hold = mountain || drag ? 3.0 : 0.1;
            // "cap" (with TERRA_PHYSICS=1): a 3 m sandstone ball set on the ground at the view's target, then excavated
            // under 1.5 s later; out once every piece is baked back (D34-D36).
            if (what == "cap") {
                if (d.physics && d.physicsAtStart && !d.physics->on()) d.autoEditAt = 0.0;   // the collider first
                if (d.autoEditAt < 1.0) d.capGround = groundAt(d, d.camera.target.x, d.camera.target.z);
                const bool add = d.autoEditAt > 1.0 && d.autoEditAt < 1.1, dig = d.autoEditAt > 2.5 && d.autoEditAt < 2.6;
                // TERRA_BIGFALL_R=m: a ball of that radius, a sphere of it carved away under it (as --bench-case bigfall).
                static const float bigR = std::getenv("TERRA_BIGFALL_R") ? float(std::atof(std::getenv("TERRA_BIGFALL_R"))) : 0.0f;
                const float capR = bigR > 0.0f ? bigR : 3.0f;
                kind = dig ? (bigR > 0.0f ? terra::BrushKind::SphereRemove : terra::BrushKind::Excavate) : terra::BrushKind::SphereAdd;
                applying = add || dig;
                inverse = false;
                d.brush = kind;
                d.materialIndex = 2;   // sandstone
                d.radius = capR;
                d.cursorPoint = vec3(d.camera.target.x, d.capGround + (add ? capR - 0.1f : bigR > 0.0f ? -0.5f * capR : 0.0f), d.camera.target.z);
                d.cursorHit = true;
                const size_t live = d.physics ? d.physics->livePieces() + d.physics->liveDebris() : 0;
                if (d.autoEditAt > 4.0 && live == 0 && d.edits.empty() && !d.sculptor->busy() && (d.sculptor->activeColumns() == 0 || d.autoEditAt > 40.0)) {
                    const terra::PhysicsNumbers& n = d.physics->numbers();
                    projv::core::info("terraformer: autoedit done, {:.1f} s after the excavate: {} falls, {} voxels, {} pieces baked ({} voxels); "
                                      "steps after a change {:.1f} ms mean, {:.0f} worst ({}); bakes {:.0f} ms, cuts {:.0f} ms; turning on: "
                                      "bounds {:.0f} ms, shapes {:.0f} ms over {} frames, the body's step {:.0f} ms", d.autoEditAt - 2.5, n.falls,
                                      n.fallenVoxels, n.baked, n.bakedVoxels, n.changedSteps ? n.changedStepMs / n.changedSteps : 0.0,
                                      n.changedStepWorst, n.changedSteps, n.bakeMs, n.cutMs, n.warmMs, n.shapesMs, n.shapeFrames, n.bodyMs);
                    app.closeRequested = true;
                }
            } else {
            applying = d.autoEditAt > 1.0 && d.autoEditAt < 1.0 + hold;
            inverse = false;
            kind = mountain ? terra::BrushKind::Mountain : (what == "carve" ? terra::BrushKind::SphereRemove : terra::BrushKind::SphereAdd);
            d.brush = kind;
            d.radius = mountain ? 50.0f : terra::SPHERE_MAX;
            d.cursorPoint = d.camera.target;
            if (drag) d.cursorPoint.x += 4.0f * float(std::clamp(d.autoEditAt - 1.0, 0.0, hold));
            d.cursorPoint.y = groundAt(d, d.cursorPoint.x, d.cursorPoint.z);
            d.cursorHit = true;
            if (d.autoEditAt > 2.5 + hold && d.edits.empty() && !d.sculptor->busy() && (d.sculptor->activeColumns() == 0 || d.autoEditAt > 12.0 + hold)) {
                projv::core::info("terraformer: autoedit done, {:.1f} s after its press; the ground {}", d.autoEditAt - 1.0,
                                  d.sculptor->activeColumns() ? "still settling" : "at rest");
                app.closeRequested = true;
            }
            }
        } else if (d.autoSeconds > 0.0) {
            d.autoAt += dt;
            const double phase = d.autoAt / d.autoSeconds;
            applying = phase > 0.1 && phase < 1.1;
            inverse = false;
            kind = phase < 0.6 ? terra::BrushKind::Raise : terra::BrushKind::Lower;
            const float a = float(d.autoAt) * 0.8f;
            const float size = worldSize(d);
            d.cursorPoint = vec3(0.5f * size + 0.15f * size * std::cos(a), 0.0f, 0.5f * size + 0.15f * size * std::sin(a));
            d.cursorPoint.y = groundAt(d, d.cursorPoint.x, d.cursorPoint.z);
            d.cursorHit = true;
            d.radius = std::min(30.0f, 0.1f * size);
            if (phase > 1.3) {
                projv::core::info("terraformer: autostroke: {} frames while stroking, mean {:.1f} ms, worst {:.1f} ms; {:.1f} M voxels changed "
                                  "({:.2f} M/s)", d.strokeFrames, d.strokeFrames ? d.strokeFrameMs / d.strokeFrames : 0.0, d.strokeWorstMs,
                                  d.strokeVoxels / 1e6, d.strokeVoxels / 1e6 / d.autoSeconds);
                app.closeRequested = true;
            }
        } else {
            const Camera& cam = d.camera;
            const vec3 fwd = glm::normalize(cam.forward());
            const vec3 right = glm::normalize(glm::cross(fwd, vec3(0.0f, 1.0f, 0.0f)));
            const vec3 up = glm::cross(right, fwd);
            const float tanHalf = std::tan(glm::radians(30.0f));
            const float nx = 2.0f * cursor.x / std::max(window.x, 1.0f) - 1.0f, ny = 1.0f - 2.0f * cursor.y / std::max(window.y, 1.0f);
            const vec3 ray = glm::normalize(fwd + right * (nx * tanHalf * window.x / std::max(window.y, 1.0f)) + up * (ny * tanHalf));
            d.cursorHit = kind == terra::BrushKind::Excavate ? pickVoxel(d, cam.position(), ray, d.cursorPoint)
                                                             : pickGround(d, cam.position(), ray, d.cursorPoint);
        }
        if (!d.cursorHit) applying = false;
        // A press: Flatten takes the height under it, Mountain a fresh seed for its ridges.
        const float reach = terra::isSphere(kind) ? std::min(d.radius, terra::SPHERE_MAX) : d.radius;
        if (applying && !d.wasApplying) {
            d.flattenTarget = d.cursorPoint.y;
            d.presses++;
            d.sphereAt = d.cursorPoint;
        }
        // A sphere stays where it was pressed (the cursor climbs onto the ball it adds) until the cursor moves half
        // its radius away across the ground: a drag lays whole balls, not slices of many (D27).
        if (applying && glm::length(vec2(d.cursorPoint.x - d.sphereAt.x, d.cursorPoint.z - d.sphereAt.z)) > 0.5f * reach) d.sphereAt = d.cursorPoint;
        d.wasApplying = applying;

        // A finished tick: installed; then physics' part (D34): the collider warming, cuts settled, pieces baked.
        takeTick(d, scene);
        if (d.physics) d.physics->update(dt, d.sculptor->busy(), applying || d.sculptor->busy() || d.sculptor->activeColumns() > 0);

        // The next tick, on the 20 Hz step (T turns it off: the next starts once the last is installed): its amount
        // is the time since the last one (D10), at most a quarter of a second. A cell whose last edit is not on the
        // GPU yet holds it back (back-pressure) -- one the last flush could not take: a cell installed this frame goes
        // up in this frame's flush, so it holds nothing back (D31).
        if (d.wanted && d.waitReason) d.waitMs[d.waitReason] += dt * 1000.0;
        if (applying && !d.collecting && !d.wanted) {
            d.wanted = true;
            d.wantedAt = Clock::now();
            for (double& w : d.waitMs) w = 0.0;
        }
        if (!applying) d.wanted = false;
        d.waitReason = 0;
        if (!applying) d.brushClock = std::min(d.brushClock, 0.05);
        d.tickClock += dt;
        d.brushClock += dt;
        const bool settling = d.sculptor->activeColumns() > 0;
        const double step = d.tickClockOn ? 0.05 : 0.0;
        if (d.sculptor->busy()) {
            d.waitReason = d.collecting ? 0 : 3;
            if (applying && !d.collecting) d.sculptor->yieldSoon();   // a settle tick ends after its pass: the brush goes first
        }
        // A tick installed this frame is flushed before the next starts: run together, the workers and the flush's
        // threads share the cores and frames went from 11 to 20 ms for no gain in latency (D31).
        else if (d.installedFrame == d.frame) d.waitReason = 2;
        else if ((applying || settling) && d.tickClock < step) d.waitReason = 1;
        else if (applying || settling) {
            terra::TickRequest r;
            r.brush = applying;
            r.settle = true;
            r.stroke.kind = kind;
            r.stroke.inverse = inverse;
            const vec3 at = terra::isSphere(kind) ? d.sphereAt : d.cursorPoint;
            r.stroke.x = at.x;
            r.stroke.y = at.y;
            r.stroke.z = at.z;
            r.stroke.target = d.flattenTarget;
            r.stroke.seed = d.options.seed * 0x9E3779B1u + d.presses * 0x85EBCA77u;
            r.stroke.material = SPHERE_MATERIALS[d.materialIndex];
            r.stroke.radius = d.radius;
            r.stroke.rate = d.rate;
            r.stroke.hardness = d.hardness;
            r.seconds = float(std::min(r.brush ? d.brushClock : d.tickClock, 0.25));
            bool held = false;
            for (size_t col : d.sculptor->cellColumns(r)) {
                const int cx = int(col % size_t(d.world->cellsX)), cz = int(col / size_t(d.world->cellsX));
                for (int cy = 0; cy < terra::CELLS_Y && !held; cy++)
                    for (int32_t gi : {d.world->groundGrid, d.world->waterGrid}) {
                        const int32_t h = scene.grids[size_t(gi)].cellToChunk[d.world->cellIndex(cx, cy, cz)];
                        if (h < 0) continue;
                        const int32_t pool = scene.chunks[size_t(h)].geometryPoolIndex;
                        if (pool >= 0 && pool != d.world->placeholderBlob && scene.geometryPool[size_t(pool)].dirty &&
                            size_t(pool) < d.leftDirty.size() && d.leftDirty[size_t(pool)]) { held = true; break; }
                    }
                if (held) break;
            }
            if (held) {
                d.waitedMs += dt * 1000.0;
                d.waitReason = 2;
            } else {
                const auto p0 = Clock::now();
                const bool carving = r.brush && terra::isSphere(kind) && ((kind != terra::BrushKind::SphereAdd) != inverse);
                if (carving && d.physics) d.physics->carving(r.stroke.x, r.stroke.y, r.stroke.z, reach);
                d.sculptor->start(scene, r, !r.brush);
                if (r.brush) {
                    d.edits.push_back({});
                    Demo::EditTrack& e = d.edits.back();
                    e.wantedAt = d.wanted ? d.wantedAt : p0;
                    e.start = p0;
                    e.startFrame = d.frame;
                    for (int i = 0; i < 4; i++) e.waitMs[i] = d.waitMs[i];
                    e.prepareMs = std::chrono::duration<double, std::milli>(Clock::now() - p0).count();
                    d.collecting = &e;
                    d.wanted = false;
                    d.brushClock = 0.0;
                }
                d.tickClock = 0.0;
            }
        }
        if (!applying && !settling && !d.sculptor->busy()) d.tickClock = std::min(d.tickClock, 0.05);

        const bool removing = kind == terra::BrushKind::Lower || kind == terra::BrushKind::SphereRemove || kind == terra::BrushKind::Excavate;
        const bool twoWay = kind == terra::BrushKind::Raise || kind == terra::BrushKind::Lower || terra::isSphere(kind);
        updateRing(d, scene, d.cursorHit, twoWay && inverse != removing, reach);

        // The HUD.
        d.hud.brush = terra::brushName(kind);
        // Fixed decimals and fixed fields: the readout's box never reflows (its rows are fixed in hud.rml).
        char buf[160];
        std::snprintf(buf, sizeof buf, terra::isSphere(kind) && d.radius > terra::SPHERE_MAX ? "%.1f m (a sphere's most)" : "%.1f m", reach);
        d.hud.radius = buf;
        if (terra::isSphere(kind)) std::snprintf(buf, sizeof buf, "whole ball");
        else std::snprintf(buf, sizeof buf, "%.2f m/s", d.rate * (kind == terra::BrushKind::Mountain ? terra::MOUNTAIN_RATE : 1.0f));
        d.hud.strength = buf;
        if (kind == terra::BrushKind::SphereAdd) { d.hud.detailLabel = "material"; std::snprintf(buf, sizeof buf, "%s", SPHERE_MATERIAL_NAMES[d.materialIndex]); }
        else if (kind == terra::BrushKind::SphereRemove) { d.hud.detailLabel = "right button"; std::snprintf(buf, sizeof buf, "adds"); }
        else if (kind == terra::BrushKind::Excavate) { d.hud.detailLabel = "where"; std::snprintf(buf, sizeof buf, d.cursorHit ? "the face under the cursor" : "no face"); }
        else if (kind == terra::BrushKind::Mountain) { d.hud.detailLabel = "drag"; std::snprintf(buf, sizeof buf, "a ridge"); }
        else if (kind == terra::BrushKind::Flatten) { d.hud.detailLabel = "to"; std::snprintf(buf, sizeof buf, "%.1f m, hardness %.1f", d.flattenTarget, d.hardness); }
        else { d.hud.detailLabel = "hardness"; std::snprintf(buf, sizeof buf, "%.1f", d.hardness); }
        d.hud.detail = buf;
        d.toolIndex = int(kind);
        std::snprintf(buf, sizeof buf, "%.2f M/s", d.ratePerSecond / 1e6);
        d.hud.rate = buf;
        d.hud.tick = d.tickClockOn ? "20 a second" : "free running";
        if (!d.physics || d.physics->state() == terra::GroundPhysics::State::Off) d.hud.physics = "off";
        else if (d.physics->state() == terra::GroundPhysics::State::Warming) {
            std::snprintf(buf, sizeof buf, "building the collider %d%%", int(100.0f * d.physics->progress()));
            d.hud.physics = buf;
        } else {
            std::snprintf(buf, sizeof buf, "on, %zu pieces, %zu debris", d.physics->livePieces(), d.physics->liveDebris());
            d.hud.physics = buf;
        }
        if (d.sculptor->activeColumns() > 0) { d.hud.statusLabel = "settling"; std::snprintf(buf, sizeof buf, "%zu columns", d.sculptor->activeColumns()); }
        else { d.hud.statusLabel = "ground"; std::snprintf(buf, sizeof buf, "at rest"); }
        d.hud.status = buf;
    }

    // ---- Drawing ----

    void render(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        auto& gpu = app.world.ctx().get<projv::GPUData>();
        const auto now = Clock::now();
        const float seconds = std::chrono::duration<float>(now - d.last).count();
        d.last = now;
        if (d.ready) {
            d.lodAge += seconds;
            if (d.lodAge > 0.25) { applyLevels(d, scene); d.lodAge = 0.0; }
            takeTick(d, scene);   // a job done since the controls ran: into this frame's flush
        }
        const vec3 position = d.camera.position(), direction = d.camera.forward();
        projv::graphics::setVoxelStreamingFocus(gpu, d.cursorHit ? d.cursorPoint : position);
        const auto t0 = Clock::now();
        // What the flush uploads: the blobs dirty before it and clean after, their bytes, and the texture updates
        // the engine makes for them (uploadPoolSpan's: a partial first row, bands of whole rows, a partial last).
        d.dirtyBefore.clear();
        for (size_t b = 0; b < scene.geometryPool.size(); b++)
            if (scene.geometryPool[b].dirty) d.dirtyBefore.push_back(uint32_t(b));
        if (d.ready && !d.firstLoadDone && gpu.pendingBlobs == 0 && d.frame > d.readyFrame + 2) {
            d.firstLoadDone = true;
            projv::core::info("terraformer: everything on the GPU at frame {}, {:.0f} ms after the world was taken in", d.frame,
                              std::chrono::duration<double, std::milli>(Clock::now() - d.readyAt).count());
        }
        // A brush tick whose cells went clean in the last flush: that frame has been handed to bgfx now -- its
        // latency, logged (D31): from the tick wanted (the press, or the last tick installed) to the frame submitted.
        for (auto it = d.edits.begin(); it != d.edits.end();) {
            if (!it->clean) { ++it; continue; }
            auto msBetween = [](Clock::time_point x, Clock::time_point y) { return std::chrono::duration<double, std::milli>(y - x).count(); };
            const Clock::time_point shown = Clock::now();
            const double total = msBetween(it->wantedAt, shown);
            d.editCount++;
            d.editMsSum += total;
            d.editWorstMs = std::max(d.editWorstMs, total);
            d.editWorstFrames = std::max(d.editWorstFrames, d.frame - it->startFrame);
            if (d.autoEdit.size() || std::getenv("TERRA_LATENCY"))
                projv::core::info("terraformer: edit {} ({}): {:.0f} ms from wanted to submitted ({} frames): waits {:.0f} (clock {:.0f}, "
                                  "back-pressure {:.0f}, a settle tick {:.0f}), prepare {:.1f}, job {:.1f} (edit {:.1f}: heights {:.1f}, copies {:.1f}, voxels {:.1f}, "
                                  "tops {:.1f}, water {:.1f}, the rest {:.1f}; settle {:.1f}), "
                                  "to the poll {:.1f}, install {:.1f}, then {} flushes {:.1f} ms over {:.0f} ms, submitted {:.0f} ms after; "
                                  "{} chunks, {:.1f} M voxels", d.editCount, d.autoEdit.size() ? d.autoEdit : terra::brushName(d.brush), total,
                                  d.frame - it->startFrame, msBetween(it->wantedAt, it->start), it->waitMs[1], it->waitMs[2], it->waitMs[3],
                                  it->prepareMs, it->jobMs, it->editMs, it->heightsMs, it->part[0], it->part[1], it->part[2], it->part[3],
                                  it->editMs - it->heightsMs - it->part[0] - it->part[1] - it->part[2] - it->part[3], it->settleMs, it->pollMs, it->installMs, it->flushes, it->flushMs,
                                  msBetween(it->installedAt, it->cleanAt), msBetween(it->cleanAt, shown), it->chunks.size(), it->voxels / 1e6);
            it = d.edits.erase(it);
        }
        const auto flushStart = Clock::now();
        projv::graphics::flushSceneUpdates(scene, gpu);
        d.leftDirty.assign(scene.geometryPool.size(), 0);
        for (size_t b = 0; b < scene.geometryPool.size(); b++) d.leftDirty[b] = scene.geometryPool[b].dirty ? 1 : 0;
        const double thisFlushMs = std::chrono::duration<double, std::milli>(Clock::now() - flushStart).count();
        // Each brush tick's cells: on the GPU when none of their blobs is dirty any more.
        for (Demo::EditTrack& e : d.edits) {
            if (!e.installed || e.clean) continue;
            e.flushes++;
            e.flushMs += thisFlushMs;
            bool clean = true;
            for (projv::ChunkHandle h : e.chunks) {
                const int32_t pool = h < scene.chunks.size() ? scene.chunks[h].geometryPoolIndex : -1;
                if (pool >= 0 && size_t(pool) < scene.geometryPool.size() && scene.geometryPool[size_t(pool)].dirty) { clean = false; break; }
            }
            if (!clean) continue;
            e.clean = true;
            e.cleanAt = Clock::now();
            e.cleanFrame = d.frame;
        }
        {
            auto spanUpdates = [](uint32_t index, uint32_t count) {
                if (count == 0) return 0u;
                uint32_t n = 0, x = (index & (projv::GPU_POOL_PAGE_TEXELS - 1u)) & (projv::GPU_POOL_WIDTH - 1u);
                if (x != 0) { const uint32_t k = std::min(count, projv::GPU_POOL_WIDTH - x); n++; count -= k; }
                n += (count / projv::GPU_POOL_WIDTH + 1023u) / 1024u;
                if (count % projv::GPU_POOL_WIDTH) n++;
                return n;
            };
            d.flushBlobs = 0; d.flushUpdates = 0; d.flushBytes = 0;
            for (uint32_t b : d.dirtyBefore) {
                if (b >= scene.geometryPool.size() || scene.geometryPool[b].dirty || b >= gpu.blobRanges.size()) continue;
                const projv::GPUBlobRange& r = gpu.blobRanges[b];
                d.flushBlobs++;
                d.flushBytes += (uint64_t(r.geomTexelLen) + r.matTexelLen + r.envTexelLen + r.envMotionTexelLen) * 16u;
                d.flushUpdates += spanUpdates(r.geomTexelOffset, r.geomTexelLen) + spanUpdates(r.matTexelOffset, r.matTexelLen) +
                                  spanUpdates(r.envTexelOffset, r.envTexelLen) + spanUpdates(r.envMotionTexelOffset, r.envMotionTexelLen);
            }
            if (d.flushBytes > (1u << 20))
                projv::core::info("terraformer: flush at frame {}: {} blobs, {:.1f} MB in {} texture updates", d.frame, d.flushBlobs,
                                  double(d.flushBytes) / 1048576.0, d.flushUpdates);
        }
        const double flush = msSince(t0);
        d.flushMs += flush;
        d.flushWorst = std::max(d.flushWorst, flush);

        const auto renderer = renderInstance.getActiveRenderer();
        const bool generating = d.filmSettings.frameGen && !std::getenv("TERRA_CAPTURE");
        renderInstance.setVsync(generating);
        if (d.generator.generate(generating && d.has)) {
            d.generator.drawGenerated(renderer, position, direction, [&] { projv::graphics::renderConstructedRenderer(renderInstance, renderer, &gpu); });
        } else {
            if (!d.has) { d.prevPosition = position; d.prevDirection = direction; }
            const vec3 sun = d.sun();
            film::Frame f;
            f.position = position;
            f.direction = direction;
            f.sunDirection = sun;
            f.sunMoved = d.has && glm::length(sun - d.prevSun) > 1e-6f;
            f.moved = glm::length(position - d.prevPosition) > 1e-5f || glm::length(direction - d.prevDirection) > 1e-6f;
            f.first = !d.has;
            f.count = d.frame;
            f.window = renderInstance.getWindowResolution();
            f.seconds = seconds;
            film::upload(renderer, f, d.filmScene, d.filmSettings, &app.world);
            const auto r0 = Clock::now();
            projv::graphics::renderConstructedRenderer(renderInstance, renderer, &gpu);
            d.renderCallMs = msSince(r0);
            d.generator.realDrawn(position, direction, generating);
            d.prevPosition = position;
            d.prevDirection = direction;
            d.prevSun = sun;
            d.has = d.ready;
        }
        d.frame++;
        if (renderInstance.shouldClose) app.closeRequested = true;

        // Once a second: the frame time, the flush, the stroke's rate, the GPU's pool.
        const double ms = double(seconds) * 1000.0;
        d.worstMs = std::max(d.worstMs, d.frame > 2 ? ms : 0.0);
        if (d.autoSeconds > 0.0 && d.sculptor && (d.sculptor->busy() || d.sculptor->activeColumns() > 0)) {
            d.strokeFrameMs += ms;
            d.strokeWorstMs = std::max(d.strokeWorstMs, ms);
            d.strokeFrames++;
        }
        d.logAge += seconds;
        d.logFrames++;
        if (d.logAge >= 1.0) {
            const projv::VoxelMemoryStats p = projv::graphics::voxelMemoryStats(gpu);
            d.ratePerSecond = double(d.voxelsThisSecond) / d.logAge;
            projv::core::info("terraformer: frame mean {:.1f} ms worst {:.1f}; flush mean {:.1f} worst {:.1f} ms; {:.2f} M voxels/s, {:.0f} ms "
                              "held back; pool {:.0f} MB in use, {} blobs, {} waiting", 1000.0 * d.logAge / std::max(d.logFrames, 1), d.worstMs,
                              d.flushMs / std::max(d.logFrames, 1), d.flushWorst, d.ratePerSecond / 1e6, d.waitedMs,
                              double(p.allocatedBytes[0] + p.allocatedBytes[1]) / 1048576.0, p.blobs, p.pendingBlobs);
            if (d.editCount)
                projv::core::info("terraformer: edits: {} ticks on the GPU {:.0f} ms after they started on average, {:.0f} ms ({} frames) at "
                                  "worst", d.editCount, d.editMsSum / double(d.editCount), d.editWorstMs, d.editWorstFrames);
            if (d.settleTicks)
                projv::core::info("terraformer: settle ticks: {}, job {:.1f} ms mean, {:.1f} worst; {} columns active", d.settleTicks,
                                  d.settleMsSum / d.settleTicks, d.settleWorstMs, d.sculptor ? d.sculptor->activeColumns() : 0);
            d.settleTicks = 0;
            d.settleMsSum = d.settleWorstMs = 0.0;
            d.editCount = 0;
            d.editMsSum = d.editWorstMs = 0.0;
            d.editWorstFrames = 0;
            d.logAge = 0.0;
            d.logFrames = 0;
            d.worstMs = d.flushMs = d.flushWorst = d.waitedMs = 0.0;
            d.voxelsThisSecond = 0;
        }
        // A slow frame says where its time went: this frame's flush and render call, and the systems of the last
        // frame the application finished (a frame's own Render systems after this one are in the next report).
        if (d.ready && (ms > 500.0 || d.slowReports == 1)) {
            std::string systems;
            for (int stage = 0; stage < int(projv::STAGE_COUNT); stage++) {
                const auto& names = app.systemNames(projv::Stage(stage));
                const std::vector<double> secs = app.systemSeconds(projv::Stage(stage));
                for (size_t i = 0; i < names.size() && i < secs.size(); i++)
                    if (secs[i] > 0.02) systems += " " + names[i] + " " + std::to_string(int(secs[i] * 1000.0)) + " ms;";
            }
            projv::core::warn("terraformer: frame {} took {:.0f} ms: flush {:.0f} ms ({} blobs, {:.1f} MB, {} updates), render call {:.0f} ms; "
                              "last frame's systems over 20 ms:{}", d.frame, ms, flush, d.flushBlobs, double(d.flushBytes) / 1048576.0,
                              d.flushUpdates, d.renderCallMs, systems.empty() ? " none" : systems);
            // TERRA_GPU_PROFILE=1: the views that took the GPU's time in the last frame bgfx finished.
            if (d.gpuProfile) {
                const bgfx::Stats* gs = bgfx::getStats();
                const double toMs = 1000.0 / double(std::max<int64_t>(gs->gpuTimerFreq, 1));
                std::vector<std::pair<double, std::string>> views;
                for (uint16_t v = 0; v < gs->numViews; v++)
                    views.push_back({double(gs->viewStats[v].gpuTimeEnd - gs->viewStats[v].gpuTimeBegin) * toMs, gs->viewStats[v].name});
                std::sort(views.begin(), views.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                std::string top;
                for (size_t i = 0; i < views.size() && i < 8; i++) top += " " + views[i].second + " " + std::to_string(int(views[i].first)) + " ms;";
                projv::core::warn("terraformer: GPU frame {:.0f} ms (bgfx: wait for the GPU {:.0f} ms); views:{}",
                                  double(gs->gpuTimeEnd - gs->gpuTimeBegin) * toMs, double(gs->waitRender) * 1000.0 / double(std::max<int64_t>(gs->cpuTimerFreq, 1)),
                                  top);
            }
            d.slowReports = ms > 500.0 ? 1 : 2;
        }
        // A frame over the guard (3 s; TERRA_GUARD_MS) ends the run with exit code 3, rather than leaving a window
        // that does not answer.
        static const double guard = std::getenv("TERRA_GUARD_MS") ? std::atof(std::getenv("TERRA_GUARD_MS")) : 3000.0;
        if (d.ready && d.frame > 30 && ms > guard) {
            projv::core::error("terraformer: a frame took {:.0f} ms, over the {:.0f} ms guard; stopping (exit 3, no capture)", ms, guard);
            d.guardTripped = true;
            app.closeRequested = true;
        }
        // TERRA_CAPTURE: once nothing waits to upload, a second more, then the frame.
        if (const char* capture = std::getenv("TERRA_CAPTURE"); capture && d.ready) {
            const bool settled = gpu.pendingBlobs == 0 && d.frame > 30;
            d.settledFrames = settled ? d.settledFrames + 1 : 0;
            if (d.settledFrames == 60) bgfx::requestScreenShot(BGFX_INVALID_HANDLE, capture);
            if (d.settledFrames == 64) app.closeRequested = true;
        }
    }

    void panel(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        if (!d.ready) { ImGui::Text("making the land..."); return; }
        const auto& gpu = app.world.ctx().get<projv::GPUData>();
        const projv::VoxelMemoryStats p = projv::graphics::voxelMemoryStats(gpu);
        const double mb = 1.0 / 1048576.0;
        ImGui::Text("seed %u, %.0f m at %.0f cm", d.options.seed, worldSize(d), terra::VOXEL * 100.0f);
        ImGui::Text("pool %.0f MB in use, %u blobs, %u waiting", double(p.allocatedBytes[0] + p.allocatedBytes[1]) * mb, p.blobs, p.pendingBlobs);
        ImGui::Text("by level: %.0f / %.0f / %.0f MB", p.bytesPerLevel[0] * mb, p.bytesPerLevel[1] * mb, p.bytesPerLevel[2] * mb);
        ImGui::Text("camera %.1f %.1f %.1f, cursor %.1f %.1f %.1f", d.camera.position().x, d.camera.position().y, d.camera.position().z,
                    d.cursorPoint.x, d.cursorPoint.y, d.cursorPoint.z);
        ImGui::SliderFloat("contrast", &d.filmSettings.contrast, 0.3f, 2.0f);
    }

    void shutdown(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        if (d.loader.joinable()) d.loader.join();
        if (d.sculptor) d.sculptor->wait(app.world.ctx().get<projv::Scene>());
        // In a known order, while the scene and the threads' owners are all still here: the sculptor (its job
        // done), then the pool's threads, then what they read.
        d.physics.reset();
        d.sculptor.reset();
        d.workers.reset();
        d.world.reset();
        d.terrain.reset();
        projv::graphics::destroyGPUData(app.world.ctx().get<projv::GPUData>());
        projv::core::info("terraformer: shut down");
    }
}

int main(int argc, char** argv) {
    projv::ui::setCommandLine(argc, argv);
    const Options options = parse(argc, argv);
    if (options.headless) return headlessCheck(options);
    if (options.bench) return bench(options);

    projv::Application app;
    Demo& demo = app.world.ctx().emplace<Demo>();
    demo.options = options;
    demo.app = &app;
    // The physics world (D34), its systems added before the first frame; nothing in it until P.
    terra::GroundPhysics::install(app, float(options.cells) * terra::CELL * terra::VOXEL,
                                  (projv::core::executableDirectory() / "physics_materials.json").string());
    app.addSystem(projv::Stage::Startup,   "startup",  startup);
    app.addSystem(projv::Stage::PreUpdate, "loading",  loading);
    app.addSystem(projv::Stage::PreUpdate, "before steps", beforeSteps);
    app.addSystem(projv::Stage::Update,    "controls", controls);
    app.addSystem(projv::Stage::Update,    "sculpt",   sculpting);
    app.addSystem(projv::Stage::Render,    "render",   render);
    app.addSystem(projv::Stage::Shutdown,  "shutdown", shutdown);
    projv::ui::dev::addPanel(app, "Terraformer", panel);
    app.run();
    projv::core::info("terraformer: exiting");   // a crash after this line is in static teardown or the driver
    return demo.guardTripped ? 3 : 0;
}
