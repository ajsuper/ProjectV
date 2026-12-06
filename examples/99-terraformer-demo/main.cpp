// ProjectV Terraformer demo (docs/plans/terraformer.md)
//
// A god's-eye view of a landscape 512 m across at 5 cm voxels: a valley with a river and a lake, foothills, a
// ridge with strata under it, made on worker threads at startup. Drawn with the renderer gallery's film.
//
//   ./terraformer_demo                  a fresh seed (printed); --seed n repeats one
//   ./terraformer_demo --size 128       a smaller world, metres (a multiple of 6.4; default 512)
//   ./terraformer_demo --sun 120,22     the sun's azimuth and elevation, degrees
//   ./terraformer_demo --headless-check (or TERRA_SELFTEST=1) no window: generation, its hash on one thread and
//                                       on all; prints TERRATEST lines, exits 0 or 1
//   ./terraformer_demo --bench          no window: generation of the whole world and its memory; prints
//                                       TERRABENCH lines
//
// Controls: the orbit camera -- middle drag turns, the wheel zooms, W/A/S/D pan, Q/E turn; F flies (W/A/S/D,
// R/E up and down, Shift fast, middle drag looks; F again: back to the orbit). Arrows: the sun. G: frame
// generation. C prints the camera as TERRA_LOOK. F1: the dev layer.
//
//   TERRA_VIEW=overview|working|low   where the camera starts (default overview)
//   TERRA_LOOK="x,y,z,tx,ty,tz"       a fixed camera
//   TERRA_CAPTURE=path                once every cell is on the GPU, a second more, then path.tga; exits

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include <bgfx/bgfx.h>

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

#include "film.h"
#include "world.h"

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

    // ---- The headless check (D18) --------------------------------------------------------------------------

    int fails = 0;
    void check(bool ok, const std::string& what) {
        std::printf("TERRATEST: %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
        if (!ok) fails++;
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

        std::printf("TERRATEST: %s\n", fails ? "FAIL" : "PASS");
        return fails ? 1 : 0;
    }

    // ---- --bench ------------------------------------------------------------------------------------------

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

    struct Hud {
        std::string seed;
        std::string loadingTitle = "Making the land", loadingDetail;
    };

    struct Demo {
        Options options;
        // The world: made on a thread at startup, taken in when done.
        std::thread loader;
        std::atomic<bool> loaded{false};
        Built pending;
        std::unique_ptr<terra::Terrain> terrain;
        std::unique_ptr<terra::WorldScene> world;
        std::unique_ptr<terra::Workers> workers;
        bool ready = false;
        Clock::time_point began = Clock::now();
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
        Hud hud;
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
        return float(d.terrain->height[d.terrain->column(vx, vz)]) * terra::VOXEL;
    }

    // Where a ray first meets the ground (the heightmap): marched in steps, then bisected.
    bool pickGround(Demo& d, vec3 origin, vec3 dir, vec3& hit) {
        if (!d.terrain) return false;
        const float size = worldSize(d);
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
        projv::ui::user::model(app, "hud").bind("seed", &d.hud.seed);
        projv::ui::user::model(app, "loading").bind("title", &d.hud.loadingTitle).bind("detail", &d.hud.loadingDetail);
        projv::ui::user::open(app, "loading", (here / "ui/loading.rml").string());
    }

    void startup(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
        renderInstance.initialize(1600, 900, "ProjectV Terraformer");
        projv::graphics::installPlatform(app, renderInstance);
        projv::ui::UiOptions ui;
        ui.devShown = false;
        projv::ui::installUi(app, renderInstance, ui);
        if (!film::install(renderInstance, 1)) std::exit(1);
        openUi(app, d);
        app.world.ctx().emplace<projv::Scene>();
        app.world.ctx().emplace<projv::GPUData>(projv::graphics::createTexturesForScene(app.world.ctx().get<projv::Scene>(), projv::VoxelMemory{0, 64ull << 20}));
        d.sunAzimuth = d.options.sunAzimuth;
        d.sunElevation = d.options.sunElevation;
        d.hud.seed = "seed " + std::to_string(d.options.seed);
        projv::core::info("terraformer: seed {} (--seed {} repeats it), {} x {} cells, {} threads", d.options.seed, d.options.seed,
                          d.options.cells, d.options.cells, d.options.threads);
        d.workers = std::make_unique<terra::Workers>(d.options.threads);
        d.began = Clock::now();
        d.loader = std::thread([&d] {
            d.pending = build(d.options.seed, d.options.cells, *d.workers);
            d.loaded = true;
        });
    }

    // The world made: taken into the scene, the GPU's copy made again, the camera set.
    void takeWorld(projv::Application& app, Demo& d) {
        d.loader.join();
        auto& scene = app.world.ctx().get<projv::Scene>();
        scene = std::move(*d.pending.scene);
        d.terrain = std::move(d.pending.terrain);
        d.world = std::move(d.pending.world);
        const terra::GenStats& g = d.pending.gen;
        const terra::MemoryStats m = terra::memoryStats(scene, *d.terrain, *d.world);
        projv::core::info("terraformer: made in {:.1f} s (maps {:.1f}, cells {:.1f}): {} surface cells, {} deep, {} water; ground {:.0f} MB, "
                          "water {:.0f} MB, maps {:.0f} MB", g.totalMs / 1000.0, g.mapsMs / 1000.0, g.cellsMs / 1000.0, g.surfaceCells,
                          g.deepCells, g.waterCells, m.groundBytes / 1048576.0, m.waterBytes / 1048576.0, m.mapBytes / 1048576.0);

        // Film at 5 cm: its reach in metres as the island's.
        const float size = worldSize(d);
        d.filmScene.finest = terra::VOXEL;
        d.filmScene.radius = 0.75f * size;
        d.filmScene.ground = 0.0f;
        d.filmScene.height = float(terra::HEIGHT) * terra::VOXEL;
        d.filmSettings.skyReach = 8.0f / terra::VOXEL;
        d.filmSettings.farReach = 64.0f / terra::VOXEL;
        d.filmSettings.shaftFalloff = 30.0f;
        d.filmSettings.shaftStrength = 0.1f;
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

        // The scene changed whole: the GPU's copy is made again; far cells start coarse.
        applyLevels(d, scene);
        auto& gpu = app.world.ctx().get<projv::GPUData>();
        projv::graphics::destroyGPUData(gpu);
        app.world.ctx().insert_or_assign<projv::GPUData>(projv::graphics::createTexturesForScene(scene, projv::VoxelMemory{0, 64ull << 20}));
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

    // ---- Controls ----

    void controls(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        if (!d.ready) return;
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
        if (input.scroll.y != 0.0f && !cam.flying) cam.distance = std::clamp(cam.distance / std::pow(1.15f, input.scroll.y), 15.0f, 750.0f);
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
        }
        const vec3 position = d.camera.position(), direction = d.camera.forward();
        projv::graphics::setVoxelStreamingFocus(gpu, position);
        const auto t0 = Clock::now();
        projv::graphics::flushSceneUpdates(scene, gpu);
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
            projv::graphics::renderConstructedRenderer(renderInstance, renderer, &gpu);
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
        d.logAge += seconds;
        d.logFrames++;
        if (d.logAge >= 1.0) {
            const projv::VoxelMemoryStats p = projv::graphics::voxelMemoryStats(gpu);
            projv::core::info("terraformer: frame mean {:.1f} ms worst {:.1f}; flush mean {:.1f} worst {:.1f} ms; pool {:.0f} MB in use, {} blobs, "
                              "{} waiting", 1000.0 * d.logAge / std::max(d.logFrames, 1), d.worstMs, d.flushMs / std::max(d.logFrames, 1),
                              d.flushWorst, double(p.allocatedBytes[0] + p.allocatedBytes[1]) / 1048576.0, p.blobs, p.pendingBlobs);
            d.logAge = 0.0;
            d.logFrames = 0;
            d.worstMs = d.flushMs = d.flushWorst = 0.0;
        }
        // A frame over 3 s ends the run, rather than leaving a window that does not answer.
        if (d.ready && d.frame > 30 && ms > 3000.0) {
            projv::core::error("terraformer: a frame took {:.0f} ms; stopping", ms);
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
        ImGui::Text("camera %.1f %.1f %.1f", d.camera.position().x, d.camera.position().y, d.camera.position().z);
        ImGui::SliderFloat("contrast", &d.filmSettings.contrast, 0.3f, 2.0f);
    }

    void shutdown(projv::Application& app) {
        Demo& d = app.world.ctx().get<Demo>();
        if (d.loader.joinable()) d.loader.join();
        projv::graphics::destroyGPUData(app.world.ctx().get<projv::GPUData>());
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
    app.addSystem(projv::Stage::Startup,   "startup",  startup);
    app.addSystem(projv::Stage::PreUpdate, "loading",  loading);
    app.addSystem(projv::Stage::Update,    "controls", controls);
    app.addSystem(projv::Stage::Render,    "render",   render);
    app.addSystem(projv::Stage::Shutdown,  "shutdown", shutdown);
    projv::ui::dev::addPanel(app, "Terraformer", panel);
    app.run();
    return 0;
}
