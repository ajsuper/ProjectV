// The falling-sand demo's window (docs/plans/falling-sand.md, F3-F5): the test scene drawn with film, the automaton
// ticking at 60 Hz with its reactions, the blocks that changed written back to the voxels each frame (D8), tools at
// the cursor (D13), the HUD and the dev panel (D15).
//
// Controls: the left button uses the tool at the cursor; Tab (or the bar) picks the tool -- pour, place, erase, or a
// spawner (a click: a block that pours the material out every tick; erase it to stop it), blast (a click) --
// and 1-9, 0, -, =, G the material (sand, water, oil, lava, steam, fire, stone, wood, glass, burning wood, oxygen,
// fuel gas, gunpowder); [ and ] the brush. Right or middle
// drag orbits, the wheel zooms, W/A/S/D pan, Q/E turn. Space starts and stops the spout over the pool. P pauses, N
// one tick while paused, R reactions on or off, M the next map (basin, cascade, empty, grove; --map or SAND_MAP to start
// on one), Backspace starts the map over. V: the water's waves per voxel,
// smooth or off. T: the water see-through or opaque. L: the probe grid's indirect light or film's own. K folds the
// controls, F1 the dev panel. Arrows move the sun. C prints the camera.
//
//   SAND_LOOK="x,y,z,tx,ty,tz"   a fixed camera
//   SAND_SPOUT=1                 the spout on from the start; SAND_PROBES=1: the probe grid's indirect light
//   SAND_RUN_SECONDS=n           close after n seconds (an unattended run); SAND_SIZE=WxH the window's size
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <vector>
#include <string>
#include <thread>

#include <bgfx/bgfx.h>
#include <GLFW/glfw3.h>
#include <imgui.h>

#include "core/application.h"
#include "core/log.h"
#include "core/paths.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "graphics/scene_gpu.h"
#include "ui/dev.h"
#include "ui/ui.h"
#include "ui/user.h"

#include "automaton.h"
#include "film.h"
#include "sand_scene.h"
#include "structure.h"
#include "maps.h"
#include "test_scene.h"
#include "workers.h"

namespace {

    namespace fs = falling_sand;
    namespace mat = falling_sand::mat;
    using projv::core::ivec3;
    using projv::core::vec2;
    using projv::core::vec3;
    using Clock = std::chrono::steady_clock;

    constexpr double kTickSeconds = 1.0 / 60.0;
    constexpr size_t kWriteBudget = 512;   // blocks written back a frame (Q2)

    struct Camera {
        vec3 target{6.4f, 0.9f, 6.4f};
        float yaw = 2.3f, pitch = -0.55f, distance = 13.0f;
        bool fixed = false;
        vec3 fixedPosition{0.0f}, fixedTarget{0.0f};
        static vec3 dir(float yaw, float pitch) {
            return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)};
        }
        vec3 forward() const { return fixed ? glm::normalize(fixedTarget - fixedPosition) : dir(yaw, pitch); }
        vec3 position() const { return fixed ? fixedPosition : target - dir(yaw, pitch) * distance; }
    };

    // The bar's materials (1-9) and tools (D13).
    struct MaterialChoice {
        const char* name;
        uint8_t material;
    };
    constexpr int kMaterialCount = 13;
    constexpr MaterialChoice kMaterials[kMaterialCount] = {
        {"sand", mat::Sand},   {"water", mat::Water}, {"oil", mat::Oil},     {"lava", mat::Lava},   {"steam", mat::Steam},
        {"fire", mat::Fire},   {"stone", mat::Stone}, {"wood", mat::Wood},   {"glass", mat::Glass}, {"burning wood", mat::Burning},
        {"oxygen", mat::Oxygen}, {"fuel gas", mat::FuelGas}, {"gunpowder", mat::Gunpowder}};
    enum Tool { Pour, Place, Erase, Spawn, Blast, ToolCount };
    constexpr const char* kTools[ToolCount] = {"pour", "place", "erase", "spawner", "blast"};
    constexpr int kBlastStrength = 8;   // D19: the Blast tool's, at its centre (stone breaks at 4)

    // A spawner (the spawner tool): a 3^3 block of the spawner material, pouring its material out into the air round
    // it every tick, until the block's centre is erased.
    struct Spawner {
        ivec3 at;
        int material;   // an index into kMaterials
    };
    constexpr size_t kMaxSpawners = 32;

    // What the HUD shows (ui/hud.rml's model).
    struct Hud {
        std::string fps, tick, awake, radius, spout, map;
        bool controls = true;
    };

    struct Sandbox {
        std::unique_ptr<fs::Workers> workers = std::make_unique<fs::Workers>(fs::automatonThreads());
        std::unique_ptr<fs::Automaton> world;
        fs::SandScene sandScene;
        projv::Scene* scene = nullptr;   // the record's tables (D17)
        std::unique_ptr<fs::Structure> structure;   // D20: what stands and falls
        Camera camera;
        float sunAzimuth = 140.0f, sunElevation = 38.0f;
        fs::Map map = fs::Map::Basin;   // D16: M cycles them
        bool spout = false, paused = false, stepOnce = false;
        int spoutSpeed = 2;   // cells a tick
        // The tools (D13): which, the material (an index into kMaterials), the brush's radius in cells, and where
        // the cursor points -- the first cell that is not air, and the air cell before it.
        int tool = Pour, material = 1, brush = 4;
        bool aimed = false;
        ivec3 hit{0}, before{0};
        uint64_t strokes = 0;   // the pour's hash, a stroke at a time
        std::vector<Spawner> spawners;
        Hud hud;
        double lastTick = 0.0, lastWorst = 0.0;
        double behind = 0.0;  // simulated time owed
        // Film's history.
        film::SceneScale filmScene;
        film::Settings filmSettings;
        bool has = false;
        vec3 prevPosition{0.0f}, prevDirection{0.0f}, prevSun{0.0f};
        int frame = 0;
        Clock::time_point last = Clock::now(), started = Clock::now();
        // A second's figures, for the title and the log.
        double tickMs = 0.0, tickWorst = 0.0, writeMs = 0.0, statAge = 0.0;
        int ticks = 0, frames = 0;
        std::map<std::string, double> passMs;   // SAND_PASS_MS
        size_t written = 0;
        double runSeconds = 0.0;

        vec3 sun() const {
            const float az = glm::radians(sunAzimuth), el = glm::radians(sunElevation);
            return {std::cos(el) * std::cos(az), std::sin(el), std::cos(el) * std::sin(az)};
        }
    };

    std::unique_ptr<fs::Automaton> freshWorld(fs::Workers& workers, fs::Map map) {
        auto world = std::make_unique<fs::Automaton>(ivec3(fs::kSceneX, fs::kSceneY, fs::kSceneZ) / fs::kBlock,
                                                     fs::demoMaterials());
        fs::buildMap(*world, map);
        world->setWorkers(&workers);
        world->setReactions(fs::demoReactions());
        return world;
    }

    void devPanel(projv::Application& app);
    void startOver(Sandbox& s, fs::Map map);

    // The HUD (D15): its model, the bar's clicks, the document.
    void openUi(projv::Application& app, Sandbox& s) {
        const std::filesystem::path here = projv::core::executableDirectory();
        projv::ui::user::loadFont(app, (here / "shared_ui/fonts/LatoLatin-Regular.ttf").string());
        projv::ui::user::loadFont(app, (here / "shared_ui/fonts/LatoLatin-Bold.ttf").string());
        projv::ui::user::model(app, "hud")
            .bind("tool", &s.tool).bind("material", &s.material).bind("radius", &s.hud.radius).bind("fps", &s.hud.fps)
            .bind("tick", &s.hud.tick).bind("awake", &s.hud.awake).bind("spout", &s.hud.spout).bind("paused", &s.paused)
            .bind("controls", &s.hud.controls).bind("map", &s.hud.map);
        app.events().on<projv::ui::UiAction>([&app](const projv::ui::UiAction& a) {
            Sandbox& sb = app.world.ctx().get<Sandbox>();
            if (a.name == "controls") sb.hud.controls = !sb.hud.controls;
            if (a.args.empty()) return;
            const int i = std::atoi(a.args[0].c_str());
            if (a.name == "tool" && i >= 0 && i < ToolCount) sb.tool = i;
            if (a.name == "material" && i >= 0 && i < kMaterialCount) sb.material = i;
            if (a.name == "map" && i >= 0 && i < int(fs::Map::Count)) startOver(sb, fs::Map(i));
        });
        projv::ui::user::open(app, "hud", (here / "ui/hud.rml").string());
        projv::ui::dev::addPanel(app, "Falling sand", devPanel);
    }

    // The first cell that is not air along the ray from the camera through the cursor, and the cell before it: a
    // walk cell by cell (Amanatides and Woo) -- the cells are on the CPU, so no readback (D13).
    void aim(Sandbox& s, vec2 cursor, vec2 window) {
        s.aimed = false;
        if (window.x <= 0.0f || window.y <= 0.0f) return;
        const vec3 f = s.camera.forward();
        const vec3 r = glm::normalize(glm::cross(f, vec3(0.0f, 1.0f, 0.0f)));
        const vec3 u = glm::cross(r, f);
        const float tanHalf = std::tan(glm::radians(film::Frame{}.fovDegrees) * 0.5f);
        const float x = (2.0f * cursor.x / window.x - 1.0f) * tanHalf * window.x / window.y;
        const float y = (1.0f - 2.0f * cursor.y / window.y) * tanHalf;
        const vec3 d = glm::normalize(f + r * x + u * y);
        vec3 o = s.camera.position() / fs::kVoxel;   // in cells
        const vec3 size = vec3(s.world->size());
        // Into the box first, if outside it.
        float enter = 0.0f, leave = 1e30f;
        for (int k = 0; k < 3; ++k) {
            if (std::abs(d[k]) < 1e-8f) {
                if (o[k] < 0.0f || o[k] > size[k]) return;
                continue;
            }
            float a = (0.0f - o[k]) / d[k], b = (size[k] - o[k]) / d[k];
            if (a > b) std::swap(a, b);
            enter = std::max(enter, a);
            leave = std::min(leave, b);
        }
        if (enter > leave) return;
        o += d * (enter + 1e-4f);
        ivec3 c = ivec3(glm::floor(o)), prev = c;
        const ivec3 step(d.x > 0 ? 1 : -1, d.y > 0 ? 1 : -1, d.z > 0 ? 1 : -1);
        vec3 next, delta;
        for (int k = 0; k < 3; ++k) {
            delta[k] = std::abs(d[k]) < 1e-8f ? 1e30f : std::abs(1.0f / d[k]);
            const float edge = float(c[k] + (step[k] > 0 ? 1 : 0));
            next[k] = std::abs(d[k]) < 1e-8f ? 1e30f : (edge - o[k]) / d[k];
        }
        for (int i = 0; i < 2048; ++i) {
            if (c.x < 0 || c.y < 0 || c.z < 0 || c.x >= s.world->size().x || c.y >= s.world->size().y || c.z >= s.world->size().z)
                return;
            if (s.world->cell(c).material != mat::Air) {
                s.aimed = true;
                s.hit = c;
                s.before = prev;
                return;
            }
            prev = c;
            const int k = next.x < next.y ? (next.x < next.z ? 0 : 2) : (next.y < next.z ? 1 : 2);
            c[k] += step[k];
            next[k] += delta[k];
        }
    }

    // The tool at the cursor, once a frame while the left button is down (D13): pour -- a share of the brush's air
    // cells, above where it points, become the material, falling -- place a ball of it, or erase a ball of anything.
    void useTool(Sandbox& s) {
        fs::Automaton& w = *s.world;
        const uint8_t m = kMaterials[s.material].material;
        const bool still = w.materials()[m].kind == fs::Kind::Static;   // stone, wood, glass: placed, never poured
        const int r = s.brush;
        const ivec3 centre = s.tool == Erase ? s.hit : s.tool == Pour && !still ? s.before + ivec3(0, r, 0) : s.before;
        s.strokes++;
        for (int z = -r; z <= r; ++z)
            for (int y = -r; y <= r; ++y)
                for (int x = -r; x <= r; ++x) {
                    if (x * x + y * y + z * z > r * r + r) continue;
                    const ivec3 p = centre + ivec3(x, y, z);
                    if (p.x < 0 || p.y < 0 || p.z < 0 || p.x >= w.size().x || p.y >= w.size().y || p.z >= w.size().z) continue;
                    const uint8_t here = w.cell(p).material;
                    if (s.tool == Erase) {
                        if (here != mat::Air) w.set(p, mat::Air);
                        continue;
                    }
                    if (here != mat::Air) continue;
                    if (s.tool == Pour && !still) {   // about one in six a frame, by hash
                        uint64_t h = (uint64_t(uint32_t(p.x)) * 73856093u) ^ (uint64_t(uint32_t(p.y)) * 19349663u) ^
                                     (uint64_t(uint32_t(p.z)) * 83492791u) ^ (s.strokes * 0x9e3779b97f4a7c15ull);
                        h ^= h >> 29;
                        h *= 0xbf58476d1ce4e5b9ull;
                        h ^= h >> 32;
                        if (h % 6 != 0) continue;
                    }
                    const uint8_t put = m == mat::Sand ? fs::sandAt(p + ivec3(0, int(s.strokes & 1023), 0)) : m;
                    w.set(p, put, s.tool == Pour ? ivec3(0, -fs::kVelocityOne / 2, 0) : ivec3(0));
                }
    }

    // A map, from its start (Backspace: the same one; M, the HUD or the dev panel: another).
    void startOver(Sandbox& s, fs::Map map) {
        const bool reacting = s.world->reactionsAreOn();
        s.map = map;
        s.world = freshWorld(*s.workers, map);
        s.world->reactionsOn(reacting);
        s.world->markAllChanged();   // its blocks stay its own until drawn over the last map's
        if (s.scene) fs::attachRecord(*s.scene, s.sandScene, *s.world);
        if (s.structure) s.structure->reset(*s.scene, *s.world);
        s.hud.map = fs::mapName(map);
        projv::core::info("falling sand: the {} map, from its start", fs::mapName(map));
    }

    // A spawner where the cursor points, standing off the surface by one cell; the oldest goes past kMaxSpawners.
    void placeSpawner(Sandbox& s) {
        fs::Automaton& w = *s.world;
        const ivec3 at = s.before + (s.before - s.hit);
        auto inside = [&](ivec3 p) { return glm::all(glm::greaterThanEqual(p, ivec3(0))) && glm::all(glm::lessThan(p, w.size())); };
        if (!inside(at - 2) || !inside(at + 2)) return;
        if (s.spawners.size() >= kMaxSpawners) {
            const ivec3 old = s.spawners.front().at;
            for (int z = -1; z <= 1; ++z)
                for (int y = -1; y <= 1; ++y)
                    for (int x = -1; x <= 1; ++x)
                        if (w.cell(old + ivec3(x, y, z)).material == mat::Spawner) w.set(old + ivec3(x, y, z), mat::Air);
            s.spawners.erase(s.spawners.begin());
        }
        for (int z = -1; z <= 1; ++z)
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x)
                    if (w.cell(at + ivec3(x, y, z)).material == mat::Air) w.set(at + ivec3(x, y, z), mat::Spawner);
        w.set(at, mat::Spawner);
        s.spawners.push_back({at, s.material});
    }

    // Every tick: each spawner pours its material into the air of the shell round its block, a cell in six (a
    // gas not out of its bottom, a powder or liquid not out of its top); a spawner whose centre is gone is dropped.
    void runSpawners(Sandbox& s) {
        fs::Automaton& w = *s.world;
        std::erase_if(s.spawners, [&](const Spawner& sp) { return w.cell(sp.at).material != mat::Spawner; });
        const uint64_t tick = w.tickCount();
        for (const Spawner& sp : s.spawners) {
            const uint8_t m = kMaterials[sp.material].material;
            const fs::Kind kind = w.materials()[m].kind;
            for (int z = -2; z <= 2; ++z)
                for (int y = -2; y <= 2; ++y)
                    for (int x = -2; x <= 2; ++x) {
                        if (std::max({std::abs(x), std::abs(y), std::abs(z)}) != 2) continue;
                        if (kind == fs::Kind::Gas && y == -2) continue;
                        if ((kind == fs::Kind::Powder || kind == fs::Kind::Liquid) && y == 2) continue;
                        const ivec3 p = sp.at + ivec3(x, y, z);
                        if (glm::any(glm::lessThan(p, ivec3(0))) || glm::any(glm::greaterThanEqual(p, w.size()))) continue;
                        if (w.cell(p).material != mat::Air) continue;
                        uint64_t h = (uint64_t(uint32_t(p.x)) * 73856093u) ^ (uint64_t(uint32_t(p.y)) * 19349663u) ^
                                     (uint64_t(uint32_t(p.z)) * 83492791u) ^ (tick * 0x9e3779b97f4a7c15ull);
                        h ^= h >> 29;
                        h *= 0xbf58476d1ce4e5b9ull;
                        h ^= h >> 32;
                        if (h % 6 != 0) continue;
                        w.set(p, m == mat::Sand ? fs::sandAt(p + ivec3(0, int(tick & 1023), 0)) : m);
                    }
        }
    }

    void startup(projv::Application& app) {
        Sandbox& s = app.world.ctx().get<Sandbox>();
        auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
        int width = 1600, height = 900;
        if (const char* v = std::getenv("SAND_SIZE")) std::sscanf(v, "%dx%d", &width, &height);
        renderInstance.initialize(width, height, "ProjectV Falling Sand");
        projv::graphics::installPlatform(app, renderInstance);
        projv::ui::UiOptions ui;
        ui.devShown = false;
        projv::ui::installUi(app, renderInstance, ui);
        if (!film::install(renderInstance, 1)) std::exit(1);
        openUi(app, s);

        const auto t0 = Clock::now();
        s.world = freshWorld(*s.workers, s.map);
        auto& scene = app.world.ctx().get<projv::Scene>();
        s.sandScene = fs::buildScene(scene, *s.world);
        s.scene = &scene;
        s.world->takeChanged(size_t(-1));   // the scene was built from every block: all drawn
        fs::attachRecord(scene, s.sandScene, *s.world);
        s.world->takeStructureChanged();
        s.structure = std::make_unique<fs::Structure>(app, scene, s.sandScene, *s.world);
        projv::core::info("falling sand: the test scene made in {:.0f} ms ({} x {} x {} cells at 5 cm)",
                          std::chrono::duration<double, std::milli>(Clock::now() - t0).count(), fs::kSceneX, fs::kSceneY,
                          fs::kSceneZ);
        projv::graphics::installSceneGpu(app, {.memory = projv::VoxelMemory{0, 256ull << 20}, .retireFrames = 3});

        s.filmScene.finest = fs::kVoxel;
        s.filmScene.radius = 12.0f;
        s.filmScene.ground = 0.0f;
        s.filmScene.height = float(fs::kSceneY) * fs::kVoxel;
        s.filmSettings.waterClear = !(std::getenv("SAND_CLEAR") && std::string(std::getenv("SAND_CLEAR")) == "0");   // T
        // The indirect light: film's own (ReSTIR GI and DI) -- the user's choice over the probe grid, which L turns on
        // (docs/plans/probe-lighting.md: 20 cm apart, as the ultra-res demo has it). SAND_PROBES=1 starts with it.
        {
            film::ProbeVolume& probes = s.filmSettings.probeGrid;
            probes.on = std::getenv("SAND_PROBES") && std::string(std::getenv("SAND_PROBES")) == "1";
            probes.spacing = 0.2f;
            probes.origin = vec3(0.0f);
            const vec3 size = vec3(float(fs::kSceneX), float(fs::kSceneY), float(fs::kSceneZ)) * fs::kVoxel;
            for (int k = 0; k < 3; ++k) probes.dims[k] = int(std::ceil(size[k] / probes.spacing)) + 1;
            probes.reach = 6.0f;
            if (!probes.fits()) probes.on = false;
        }
        if (const char* look = std::getenv("SAND_LOOK")) {
            float v[6];
            if (std::sscanf(look, "%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
                s.camera.fixed = true;
                s.camera.fixedPosition = vec3(v[0], v[1], v[2]);
                s.camera.fixedTarget = vec3(v[3], v[4], v[5]);
            }
        }
        if (const char* v = std::getenv("SAND_IGNITE")) {   // x,y,z: a 3 x 2 x 3 patch of burning wood there (the grove: 127,4,127)
            ivec3 p;
            if (std::sscanf(v, "%d,%d,%d", &p.x, &p.y, &p.z) == 3)
                for (int z = 0; z < 3; ++z)
                    for (int y = 0; y < 2; ++y)
                        for (int x = 0; x < 3; ++x) s.world->set(p + ivec3(x, y, z), mat::Burning);
        }
        s.spout = std::getenv("SAND_SPOUT") != nullptr;
        if (const char* r = std::getenv("SAND_RUN_SECONDS")) s.runSeconds = std::atof(r);
        s.last = s.started = Clock::now();
    }

    void controls(projv::Application& app) {
        Sandbox& s = app.world.ctx().get<Sandbox>();
        const auto& input = app.world.ctx().get<projv::Input>();
        const float dt = app.time().unscaledDelta;
        Camera& cam = s.camera;

        if (input.down(projv::Key::Left)) s.sunAzimuth -= 40.0f * dt;
        if (input.down(projv::Key::Right)) s.sunAzimuth += 40.0f * dt;
        if (input.down(projv::Key::Up)) s.sunElevation = std::min(89.0f, s.sunElevation + 25.0f * dt);
        if (input.down(projv::Key::Down)) s.sunElevation = std::max(2.0f, s.sunElevation - 25.0f * dt);

        if (input.pressed(projv::Key::Space)) s.spout = !s.spout;
        static const projv::Key keys[] = {projv::Key::Num1, projv::Key::Num2, projv::Key::Num3, projv::Key::Num4, projv::Key::Num5,
                                          projv::Key::Num6, projv::Key::Num7, projv::Key::Num8, projv::Key::Num9, projv::Key::Num0,
                                          projv::Key::Minus, projv::Key::Equal, projv::Key::G};
        for (int i = 0; i < kMaterialCount; ++i)
            if (input.pressed(keys[i])) s.material = i;
        if (input.pressed(projv::Key::Tab)) s.tool = (s.tool + 1) % ToolCount;
        if (input.pressed(projv::Key::LeftBracket)) s.brush = std::max(1, s.brush - 1);
        if (input.pressed(projv::Key::RightBracket)) s.brush = std::min(16, s.brush + 1);
        if (input.pressed(projv::Key::K)) s.hud.controls = !s.hud.controls;
        if (input.pressed(projv::Key::P)) s.paused = !s.paused;
        if (input.pressed(projv::Key::N)) s.stepOnce = true;
        if (input.pressed(projv::Key::R)) {
            s.world->reactionsOn(!s.world->reactionsAreOn());
            projv::core::info("falling sand: reactions {}", s.world->reactionsAreOn() ? "on" : "off");
        }
        {   // where the cursor points, and the tool there while the left button is down
            auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
            int ww = 0, wh = 0;
            glfwGetWindowSize(renderInstance.window, &ww, &wh);
            aim(s, input.cursor, vec2(float(ww), float(wh)));
            if (s.aimed && s.tool == Spawn && input.pressed(projv::MouseButton::Left)) placeSpawner(s);
            else if (s.aimed && s.tool == Blast && input.pressed(projv::MouseButton::Left))
                s.world->blast(s.hit, s.brush, kBlastStrength);   // D19: a click, the brush's radius
            else if (s.aimed && s.tool != Spawn && s.tool != Blast && input.down(projv::MouseButton::Left)) useTool(s);
        }
        if (input.pressed(projv::Key::T)) {
            s.filmSettings.waterClear = !s.filmSettings.waterClear;
            projv::core::info("falling sand: the water {}", s.filmSettings.waterClear ? "see-through" : "opaque");
        }
        if (input.pressed(projv::Key::V)) {   // the waves: per voxel, smooth, off, round again
            if (s.filmSettings.waterWaves && s.filmSettings.waterWavesPerVoxel) s.filmSettings.waterWavesPerVoxel = false;
            else if (s.filmSettings.waterWaves) s.filmSettings.waterWaves = false;
            else s.filmSettings.waterWaves = s.filmSettings.waterWavesPerVoxel = true;
            projv::core::info("falling sand: the water's waves {}", !s.filmSettings.waterWaves ? "off"
                              : s.filmSettings.waterWavesPerVoxel ? "per voxel" : "smooth");
        }
        if (input.pressed(projv::Key::L)) {
            s.filmSettings.probeGrid.on = !s.filmSettings.probeGrid.on && s.filmSettings.probeGrid.fits();
            projv::core::info("falling sand: indirect light from {}",
                              s.filmSettings.probeGrid.on ? "the probe grid" : "film's ReSTIR GI and DI");
        }
        if (input.pressed(projv::Key::Backspace)) {
            startOver(s, s.map);
        }
        if (input.pressed(projv::Key::M)) startOver(s, fs::Map((int(s.map) + 1) % int(fs::Map::Count)));
        if (input.pressed(projv::Key::C)) {
            const vec3 p = cam.position(), to = p + cam.forward() * 5.0f;
            projv::core::info("falling sand: SAND_LOOK={:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f}", p.x, p.y, p.z, to.x, to.y, to.z);
        }
        if (cam.fixed) return;
        if (input.scroll.y != 0.0f) cam.distance = std::clamp(cam.distance / std::pow(1.15f, input.scroll.y), 1.5f, 40.0f);
        if (input.down(projv::MouseButton::Middle) || input.down(projv::MouseButton::Right)) {
            cam.yaw += input.cursorDelta.x * 0.005f;
            cam.pitch = std::clamp(cam.pitch - input.cursorDelta.y * 0.005f, -1.5f, -0.05f);
        }
        if (input.down(projv::Key::Q)) cam.yaw -= 1.2f * dt;
        if (input.down(projv::Key::E)) cam.yaw += 1.2f * dt;
        const float speed = cam.distance * 0.6f * dt;
        const vec3 fwd{std::cos(cam.yaw), 0.0f, std::sin(cam.yaw)}, right{-std::sin(cam.yaw), 0.0f, std::cos(cam.yaw)};
        if (input.down(projv::Key::W)) cam.target += fwd * speed;
        if (input.down(projv::Key::S)) cam.target -= fwd * speed;
        if (input.down(projv::Key::D)) cam.target += right * speed;
        if (input.down(projv::Key::A)) cam.target -= right * speed;
    }

    // The automaton at 60 Hz, two ticks a frame at most (slower than that, the sand goes in slow motion rather than
    // the frame stalling, D10), then what changed written back.
    void simulate(projv::Application& app) {
        Sandbox& s = app.world.ctx().get<Sandbox>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        if (s.structure) s.structure->bake(scene);   // D20: bodies come to rest since the last frame, back in the cells
        if (!s.paused || s.stepOnce) {
            s.behind = s.paused ? kTickSeconds : std::min(s.behind + double(app.time().unscaledDelta), 2.0 * kTickSeconds);
            s.stepOnce = false;
            while (s.behind >= kTickSeconds) {
                s.behind -= kTickSeconds;
                const auto t0 = Clock::now();
                if (s.spout) {
                    const uint8_t m = kMaterials[s.material].material;
                    const bool gas = m == mat::Steam || m == mat::Fire;
                    fs::pour(*s.world, m, gas ? 0 : s.spoutSpeed);
                }
                runSpawners(s);
                s.world->tick();
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                s.tickMs += ms;
                s.tickWorst = std::max(s.tickWorst, ms);
                s.ticks++;
            }
        }
        if (s.structure) s.structure->sync(scene);
        const auto t0 = Clock::now();
        s.written += fs::writeBack(scene, s.sandScene, *s.world, kWriteBudget);
        s.writeMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    }

    void render(projv::Application& app) {
        Sandbox& s = app.world.ctx().get<Sandbox>();
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        auto& gpu = app.world.ctx().get<projv::GPUData>();
        const auto now = Clock::now();
        const float seconds = std::chrono::duration<float>(now - s.last).count();
        s.last = now;

        s.hud.radius = fmt::format("{} {}, {} cells", kTools[s.tool], kMaterials[s.material].name, s.brush);
        const vec3 position = s.camera.position(), direction = s.camera.forward(), sun = s.sun();
        if (!s.has) {
            s.prevPosition = position;
            s.prevDirection = direction;
        }
        const auto renderer = renderInstance.getActiveRenderer();
        film::Frame f;
        f.position = position;
        f.direction = direction;
        f.sunDirection = sun;
        f.sunMoved = s.has && glm::length(sun - s.prevSun) > 1e-6f;
        f.moved = glm::length(position - s.prevPosition) > 1e-5f || glm::length(direction - s.prevDirection) > 1e-6f;
        f.first = !s.has;
        f.count = s.frame;
        f.window = renderInstance.getWindowResolution();
        f.seconds = seconds;
        film::upload(renderer, f, s.filmScene, s.filmSettings, &app.world);
        projv::graphics::renderConstructedRenderer(renderInstance, renderer, &gpu);
        s.prevPosition = position;
        s.prevDirection = direction;
        s.prevSun = sun;
        s.has = true;
        s.frame++;
        s.frames++;
        if (std::getenv("SAND_PASS_MS")) {   // GPU ms by pass, logged each second (bgfx's profiler)
            static bool profiling = false;
            if (!profiling) { bgfx::setDebug(BGFX_DEBUG_PROFILER); profiling = true; }
            if (const bgfx::Stats* gs = bgfx::getStats(); gs && gs->gpuTimerFreq > 0)
                for (uint16_t v = 0; v < gs->numViews; v++)
                    s.passMs[gs->viewStats[v].name] += double(gs->viewStats[v].gpuTimeEnd - gs->viewStats[v].gpuTimeBegin) *
                                                       1000.0 / double(gs->gpuTimerFreq);
        }

        // Once a second: the figures, in the title and the log.
        s.statAge += seconds;
        if (s.statAge >= 1.0) {
            const double tick = s.ticks ? s.tickMs / s.ticks : 0.0;
            char title[256];
            std::snprintf(title, sizeof title, "ProjectV Falling Sand  |  %d fps  |  tick %.1f ms  |  %s %s", s.frames, tick,
                          kTools[s.tool], kMaterials[s.material].name);
            glfwSetWindowTitle(renderInstance.window, title);
            s.hud.fps = fmt::format("{} fps", s.frames);
            s.hud.tick = fmt::format("{:.1f} ms (worst {:.1f})", tick, s.tickWorst);
            s.hud.awake = fmt::format("{} blocks{}", s.world->awakeBlocks(), s.world->reactionsAreOn() ? "" : ", no reactions");
            s.hud.spout = s.spout ? fmt::format("on, {} cells a tick", s.spoutSpeed) : std::string("off (Space)");
            s.lastTick = tick;
            s.lastWorst = s.tickWorst;
            projv::core::info("falling sand: {} fps, {} ticks, {:.2f} ms a tick (worst {:.2f}), {} blocks awake, {} working "
                              "({:.1f} MB), {} written back ({:.2f} ms a frame), {} waiting",
                              s.frames, s.ticks, tick, s.tickWorst, s.world->awakeBlocks(), s.world->workingBlocks(),
                              double(s.world->workingBytes()) / (1 << 20), s.written, s.writeMs / std::max(s.frames, 1),
                              s.world->changedWaiting());
            if (!s.passMs.empty()) {
                std::vector<std::pair<double, std::string>> byCost;
                double total = 0.0;
                for (const auto& [name, sum] : s.passMs) {
                    byCost.emplace_back(sum / std::max(s.frames, 1), name);
                    total += sum / std::max(s.frames, 1);
                }
                std::sort(byCost.rbegin(), byCost.rend());
                std::string line;
                for (size_t i = 0; i < std::min<size_t>(byCost.size(), 6); i++) line += fmt::format(" {} {:.2f}", byCost[i].second, byCost[i].first);
                projv::core::info("falling sand: GPU {:.2f} ms a frame:{}", total, line);
                s.passMs.clear();
            }
            s.statAge = 0.0;
            s.tickMs = s.tickWorst = s.writeMs = 0.0;
            s.ticks = s.frames = 0;
            s.written = 0;
        }
        if (s.runSeconds > 0.0 && std::chrono::duration<double>(now - s.started).count() > s.runSeconds)
            app.closeRequested = true;
    }

    // The dev panel (F1, D15): the automaton's figures and switches, the spout, film's water.
    void devPanel(projv::Application& app) {
        Sandbox& s = app.world.ctx().get<Sandbox>();
        fs::Automaton& w = *s.world;
        ImGui::Text("tick %llu: %.2f ms (worst %.2f), %zu blocks awake", (unsigned long long)w.tickCount(), s.lastTick, s.lastWorst,
                    w.awakeBlocks());
        ImGui::Text("%zu working blocks (%.1f MB), %zu held encoded by the automaton; the rest in the scene's tables",
                    w.workingBlocks(), double(w.workingBytes()) / (1 << 20), w.ownBlocks());
        for (int m = 0; m < int(fs::Map::Count); ++m) {
            if (m) ImGui::SameLine();
            if (ImGui::RadioButton(fs::mapName(fs::Map(m)), s.map == fs::Map(m))) startOver(s, fs::Map(m));
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("map (M)");
        ImGui::Checkbox("paused (P)", &s.paused);
        ImGui::SameLine();
        if (ImGui::Button("one tick (N)")) s.stepOnce = true;
        bool reacting = w.reactionsAreOn();
        if (ImGui::Checkbox("reactions (R)", &reacting)) w.reactionsOn(reacting);
        bool pressing = w.pressureIsOn();
        if (ImGui::Checkbox("pressure", &pressing)) w.pressureOn(pressing);
        ImGui::SameLine();
        const auto& pr = w.lastPressure();
        ImGui::Text("last pass %.2f ms: %zu bodies over %zu blocks, %zu summaries made, %zu cells moved", pr.ms, pr.bodies,
                    pr.blocks, pr.summarised, pr.moved);
        if (s.structure) {   // D20
            const fs::StructureStats& st = s.structure->stats();
            ImGui::Text("structure: %zu falling; %zu fell (%zu cells), %zu baked back (%zu cells, %zu lost), %zu cells crumbled",
                        s.structure->falling(), st.falls, st.fallen, st.baked, st.bakedCells, st.lost, st.crumbled);
            ImGui::Text("  %zu blocks synced (%.1f ms in all), %zu rechecked; bakes %.1f ms in all", st.synced, st.syncMs,
                        st.rechecked, st.bakeMs);
        }
        ImGui::Checkbox("spout (Space)", &s.spout);
        ImGui::SliderInt("spout speed, cells a tick", &s.spoutSpeed, 0, 8);
        ImGui::SliderInt("brush radius ([ ])", &s.brush, 1, 16);
        ImGui::Text("%zu spawners (at most %zu)", s.spawners.size(), kMaxSpawners);
        ImGui::SameLine();
        if (ImGui::Button("remove them")) {
            for (const Spawner& sp : s.spawners)
                for (int z = -1; z <= 1; ++z)
                    for (int y = -1; y <= 1; ++y)
                        for (int x = -1; x <= 1; ++x)
                            if (w.cell(sp.at + ivec3(x, y, z)).material == mat::Spawner) w.set(sp.at + ivec3(x, y, z), mat::Air);
            s.spawners.clear();
        }
        if (s.aimed) {
            const auto& c = w.cell(s.hit);
            ImGui::Text("cursor: (%d, %d, %d) %s, velocity (%d, %d, %d)", s.hit.x, s.hit.y, s.hit.z,
                        w.materials()[c.material].name.c_str(), c.velocity[0], c.velocity[1], c.velocity[2]);
        }
        if (ImGui::CollapsingHeader("cells")) {
            const auto counts = w.counts();
            for (size_t m = 1; m < counts.size(); ++m)
                if (counts[m]) ImGui::Text("%-8s %llu", w.materials()[m].name.c_str(), (unsigned long long)counts[m]);
        }
        if (ImGui::CollapsingHeader("film's water", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::Checkbox("see-through (T)", &s.filmSettings.waterClear);
            ImGui::Checkbox("waves (V)", &s.filmSettings.waterWaves);
            ImGui::SameLine();
            ImGui::Checkbox("per voxel", &s.filmSettings.waterWavesPerVoxel);
            ImGui::SliderFloat3("absorbed a metre (r g b)", &s.filmSettings.waterAbsorb.x, 0.0f, 5.0f);
            ImGui::SliderFloat("reach, metres", &s.filmSettings.waterReach, 0.5f, 6.0f);
        }
        ImGui::Checkbox("probe grid's light (L)", &s.filmSettings.probeGrid.on);
    }

} // namespace

int runWindow(const char* map) {
    projv::Application app;
    Sandbox& s = app.world.ctx().emplace<Sandbox>();
    if (map && !fs::mapByName(map, s.map)) {
        std::fprintf(stderr, "falling sand: no map \"%s\" (basin, cascade, empty, grove)\n", map);
        return 1;
    }
    s.hud.map = fs::mapName(s.map);
    app.world.ctx().emplace<projv::Scene>();
    fs::Structure::install(app, ivec3(fs::kSceneX, fs::kSceneY, fs::kSceneZ));   // D20: physics, before the first frame
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "controls", controls);
    app.addSystem(projv::Stage::Update, "simulate", simulate, {.before = "", .after = "controls", .group = ""});
    app.addSystem(projv::Stage::Render, "render", render, {.before = "", .after = "scene gpu", .group = ""});
    app.run();
    projv::core::info("falling sand: exiting");
    return 0;
}
