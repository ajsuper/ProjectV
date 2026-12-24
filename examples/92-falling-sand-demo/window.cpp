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
// controls, F1 the dev panel. Arrows move the sun. C prints the camera. F walks in the world (D22): the mouse looks,
// W/A/S/D walk, Shift runs, Space jumps (in a liquid: swims up), the wheel sizes the brush, the tools point at the
// crosshair; F or Esc goes back to the orbit.
//
//   SAND_LOOK="x,y,z,tx,ty,tz"   a fixed camera
//   SAND_SPOUT=1                 the spout on from the start; SAND_PROBES=1: the probe grid's indirect light
//   --world WxHxD, SAND_WORLD    the world's size in cells (D23; each a multiple of 128; 256x128x256 unless asked)
//   SAND_RUN_SECONDS=n           close after n seconds (an unattended run); SAND_SIZE=WxH the window's size
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <vector>
#include <string>
#include <thread>
#include <utility>

#include "graphics/gpu/gpu.h"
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
#include "beside.h"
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

    // D22: walking. A person in the world: a box of cells, feet on whatever is solid (stone, wood, glass and the
    // powders), wading and swimming through liquids, passing through gases; up steps of a few cells as they come
    // (a heap of sand is a slope of one-cell steps). Sand poured over them buries them and they climb out of it.
    namespace walk {
        constexpr int kHalfWidth = 4;        // cells either side of the centre: 40 cm wide
        constexpr int kHeight = 34;          // 1.7 m
        constexpr float kEye = 32.0f;        // 1.6 m, in cells above the feet
        constexpr int kStep = 8;             // the highest step taken in stride: 40 cm
        constexpr float kSpeed = 3.0f, kRun = 6.0f;   // m/s
        constexpr float kGrip = 14.0f, kAirGrip = 2.0f, kSwimGrip = 4.0f;
        constexpr float kGravity = 9.8f, kJump = 3.6f, kSwimUp = 2.5f, kMaxFall = 20.0f;
        constexpr float kLook = 0.0025f;     // radians per screen unit of mouse
    }

    struct Camera {
        vec3 target{6.4f, 0.9f, 6.4f};
        float yaw = 2.3f, pitch = -0.55f, distance = 13.0f;
        bool fixed = false;
        vec3 fixedPosition{0.0f}, fixedTarget{0.0f};
        // D22: walking (F). `feet`, in cells: the middle of the box's bottom; `velocity` in m/s.
        bool walking = false, grounded = false;
        float swim = 0.0f;                   // how much of the body is in a liquid, 0-1
        vec3 feet{0.0f}, velocity{0.0f};
        float eyeLift = 0.0f;                // a step taken, eased out of the eye's height (cells)
        static vec3 dir(float yaw, float pitch) {
            return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)};
        }
        vec3 eye() const { return (feet + vec3(0.0f, walk::kEye - eyeLift, 0.0f)) * fs::kVoxel; }
        vec3 forward() const { return fixed && !walking ? glm::normalize(fixedTarget - fixedPosition) : dir(yaw, pitch); }
        vec3 position() const { return walking ? eye() : fixed ? fixedPosition : target - dir(yaw, pitch) * distance; }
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

    // What a tick leaves for the frame to show: the automaton itself is not to be read while the next one runs (D10).
    struct Figures {
        double ms = 0.0, worst = 0.0;   // its ticks, summed, and the slowest
        int ticks = 0;
        uint64_t tickCount = 0;
        size_t awake = 0, working = 0, workingBytes = 0, own = 0, waiting = 0, spawners = 0;
        fs::Automaton::PressureStats pressure;
        // Asked for by the dev panel, while it shows them.
        std::vector<uint64_t> counts;
        fs::Cell cursor;
    };

    struct Sandbox {
        std::unique_ptr<fs::Workers> workers = std::make_unique<fs::Workers>(fs::automatonThreads());
        std::unique_ptr<fs::Automaton> world;
        ivec3 cells{fs::kSceneX, fs::kSceneY, fs::kSceneZ};   // D23: the world's size, a run's choice (--world)
        std::vector<fs::Spout> spouts;                        // the map's (D23: lakes has a dozen)
        fs::SandScene sandScene;
        projv::Scene* scene = nullptr;   // the record's tables (D17)
        std::unique_ptr<fs::Structure> structure;   // D20: what stands and falls
        Camera camera;
        std::vector<uint8_t> around;   // D22: the cells round the walker, a frame's peek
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
        Figures figures, next;   // the last tick's; the running one's, its own until it lands
        std::vector<std::function<void()>> whenFree;   // what waits for the automaton
        bool wantFigures = false, wantCounts = false;  // the dev panel's, set each frame it shows them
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
        fs::Beside beside;   // D10: the ticks; last, so it is waited for before the rest goes

        vec3 sun() const {
            const float az = glm::radians(sunAzimuth), el = glm::radians(sunElevation);
            return {std::cos(el) * std::cos(az), std::sin(el), std::cos(el) * std::sin(az)};
        }
    };

    // D10: the tick beside the frame. The automaton is the frame's to read and change only while none runs.
    void land(Sandbox& s) {   // the running tick, waited for, and what it left
        s.beside.wait();
        if (s.next.ticks == 0) return;
        s.figures = std::move(s.next);
        s.next = {};
        s.tickMs += s.figures.ms;
        s.tickWorst = std::max(s.tickWorst, s.figures.worst);
        s.ticks += s.figures.ticks;
        fs::releaseRecord(s.sandScene);
    }
    bool isFree(Sandbox& s) {
        if (s.beside.running()) return false;
        land(s);
        for (auto& fn : std::exchange(s.whenFree, {})) fn();   // what waited, in order
        return true;
    }
    // `fn` now if the automaton is free, else as soon as it is.
    void change(Sandbox& s, std::function<void()> fn) {
        if (isFree(s)) fn();
        else s.whenFree.push_back(std::move(fn));
    }
    // The cells' materials in a box: the automaton's, or while it is busy the last ones drawn.
    void peek(Sandbox& s, ivec3 low, ivec3 high, std::vector<uint8_t>& out, uint8_t outside) {
        if (isFree(s)) s.world->peekMaterials(low, high, out, outside);
        else fs::peekDrawn(*s.scene, s.sandScene, low, high, out, outside);
    }

    std::unique_ptr<fs::Automaton> freshWorld(fs::Workers& workers, fs::Map map, ivec3 cells) {
        auto world = std::make_unique<fs::Automaton>(cells / fs::kBlock, fs::demoMaterials());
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
            .bind("controls", &s.hud.controls).bind("map", &s.hud.map).bind("walking", &s.camera.walking);
        app.events().on<projv::ui::UiAction>([&app](const projv::ui::UiAction& a) {
            Sandbox& sb = app.world.ctx().get<Sandbox>();
            if (a.name == "controls") sb.hud.controls = !sb.hud.controls;
            if (a.args.empty()) return;
            const int i = std::atoi(a.args[0].c_str());
            if (a.name == "tool" && i >= 0 && i < ToolCount) sb.tool = i;
            if (a.name == "material" && i >= 0 && i < kMaterialCount) sb.material = i;
            if (a.name == "map" && i >= 0 && i < int(fs::Map::Count)) change(sb, [&sb, i] { startOver(sb, fs::Map(i)); });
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
        std::vector<uint8_t> block;   // the block the ray is in
        ivec3 blockAt(-1);
        vec3 next, delta;
        for (int k = 0; k < 3; ++k) {
            delta[k] = std::abs(d[k]) < 1e-8f ? 1e30f : std::abs(1.0f / d[k]);
            const float edge = float(c[k] + (step[k] > 0 ? 1 : 0));
            next[k] = std::abs(d[k]) < 1e-8f ? 1e30f : (edge - o[k]) / d[k];
        }
        for (int i = 0, n = 4 * (s.world->size().x + s.world->size().y + s.world->size().z); i < n; ++i) {
            if (c.x < 0 || c.y < 0 || c.z < 0 || c.x >= s.world->size().x || c.y >= s.world->size().y || c.z >= s.world->size().z)
                return;
            if (c / fs::kBlock != blockAt) {
                blockAt = c / fs::kBlock;
                peek(s, blockAt * fs::kBlock, (blockAt + 1) * fs::kBlock, block, mat::Air);
            }
            const ivec3 l = c - blockAt * fs::kBlock;
            if (block[size_t(l.x + fs::kBlock * (l.y + fs::kBlock * l.z))] != mat::Air) {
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

    // D22: the walker's frame. The cells round it are peeked once (Automaton::peekMaterials: no block woken), then
    // it moves an axis at a time in steps under half a cell, stopping at what is solid and stepping up what is low.
    struct Around {
        const std::vector<uint8_t>& cells;
        const std::vector<fs::MaterialProps>& materials;
        ivec3 low, n;
        uint8_t at(ivec3 p) const {
            const ivec3 q = p - low;
            if (glm::any(glm::lessThan(q, ivec3(0))) || glm::any(glm::greaterThanEqual(q, n))) return mat::Stone;
            return cells[size_t(q.x) + size_t(n.x) * (size_t(q.y) + size_t(n.y) * size_t(q.z))];
        }
        bool solid(ivec3 p) const {
            const fs::Kind k = materials[at(p)].kind;
            return k == fs::Kind::Static || k == fs::Kind::Powder;
        }
        // Whether the walker's box with its feet at `feet` (cells) meets anything solid.
        bool blocked(vec3 feet) const {
            const ivec3 a(int(std::floor(feet.x - walk::kHalfWidth + 1e-3f)), int(std::floor(feet.y + 1e-3f)),
                          int(std::floor(feet.z - walk::kHalfWidth + 1e-3f)));
            const ivec3 b(int(std::floor(feet.x + walk::kHalfWidth - 1e-3f)), int(std::floor(feet.y + walk::kHeight - 1e-3f)),
                          int(std::floor(feet.z + walk::kHalfWidth - 1e-3f)));
            for (int z = a.z; z <= b.z; ++z)
                for (int y = a.y; y <= b.y; ++y)
                    for (int x = a.x; x <= b.x; ++x)
                        if (solid(ivec3(x, y, z))) return true;
            return false;
        }
    };

    void walkFrame(Sandbox& s, const projv::Input& input, float dt) {
        Camera& cam = s.camera;
        const fs::Automaton& w = *s.world;
        dt = std::min(dt, 0.05f);
        cam.yaw += input.cursorDelta.x * walk::kLook;
        cam.pitch = std::clamp(cam.pitch - input.cursorDelta.y * walk::kLook, -1.55f, 1.55f);

        // The cells it could reach this frame, above the world open air (the box can stand on the top of it).
        const int reach = int(std::ceil(glm::length(cam.velocity) * dt / fs::kVoxel)) + walk::kStep + 3;
        const ivec3 low = ivec3(glm::floor(cam.feet)) - ivec3(walk::kHalfWidth + reach, reach, walk::kHalfWidth + reach);
        const ivec3 high = ivec3(glm::floor(cam.feet)) + ivec3(walk::kHalfWidth + reach + 1, walk::kHeight + reach + 1,
                                                              walk::kHalfWidth + reach + 1);
        peek(s, low, high, s.around, mat::Stone);
        for (int z = 0; z < high.z - low.z; ++z)   // over the top of the world is air, not wall
            for (int y = std::max(0, w.size().y - low.y); y < high.y - low.y; ++y)
                for (int x = 0; x < high.x - low.x; ++x) {
                    const ivec3 p = low + ivec3(x, y, z);
                    if (p.x >= 0 && p.z >= 0 && p.x < w.size().x && p.z < w.size().z)
                        s.around[size_t(x) + size_t(high.x - low.x) * (size_t(y) + size_t(high.y - low.y) * size_t(z))] = mat::Air;
                }
        const Around around{s.around, w.materials(), low, high - low};

        // How much of it is in a liquid: its middle column, every other cell.
        int wet = 0, samples = 0;
        for (int y = 0; y < walk::kHeight; y += 2, ++samples)
            wet += w.materials()[around.at(ivec3(glm::floor(cam.feet)) + ivec3(0, y, 0))].kind == fs::Kind::Liquid;
        cam.swim = float(wet) / float(samples);
        const bool swimming = cam.swim > 0.45f;

        // Buried (sand poured over it, a wall placed through it): up out of it, quickly, but not in one jump.
        if (around.blocked(cam.feet)) {
            int up = 1;
            while (up <= reach && around.blocked(cam.feet + vec3(0.0f, float(up), 0.0f))) ++up;
            const float rise = std::min(float(up), 60.0f * dt);   // 3 m/s at most
            cam.feet.y = std::floor(cam.feet.y) + rise;
            cam.eyeLift = std::max(0.0f, cam.eyeLift);
            cam.velocity = vec3(0.0f);
            cam.grounded = true;
            return;
        }

        // Where it wants to go.
        const vec3 flat{std::cos(cam.yaw), 0.0f, std::sin(cam.yaw)}, right{-std::sin(cam.yaw), 0.0f, std::cos(cam.yaw)};
        vec3 want(0.0f);
        if (input.down(projv::Key::W)) want += flat;
        if (input.down(projv::Key::S)) want -= flat;
        if (input.down(projv::Key::D)) want += right;
        if (input.down(projv::Key::A)) want -= right;
        const bool run = input.down(projv::Key::LeftShift) || input.down(projv::Key::RightShift);
        if (glm::length(want) > 0.0f) want = glm::normalize(want) * (run ? walk::kRun : walk::kSpeed) * (swimming ? 0.6f : 1.0f);
        const float grip = swimming ? walk::kSwimGrip : cam.grounded ? walk::kGrip : walk::kAirGrip;
        const float g = 1.0f - std::exp(-grip * dt);
        cam.velocity.x += (want.x - cam.velocity.x) * g;
        cam.velocity.z += (want.z - cam.velocity.z) * g;
        if (swimming) {   // floating: gravity mostly borne, the water's drag, Space swims up
            cam.velocity.y -= walk::kGravity * 0.15f * dt;
            cam.velocity.y *= std::exp(-3.0f * dt);
            if (input.down(projv::Key::Space)) cam.velocity.y = std::min(walk::kSwimUp, cam.velocity.y + 12.0f * dt);
        } else {
            cam.velocity.y = std::max(-walk::kMaxFall, cam.velocity.y - walk::kGravity * dt);
            if (cam.grounded && input.pressed(projv::Key::Space)) cam.velocity.y = walk::kJump;
        }

        // The move, in cells, an axis at a time, in steps under half a cell.
        const vec3 move = cam.velocity * dt / fs::kVoxel;
        const int steps = std::max(1, int(std::ceil(glm::length(move) / 0.45f)));
        const vec3 each = move / float(steps);
        bool grounded = false;
        for (int i = 0; i < steps; ++i) {
            for (int k : {0, 2}) {   // across: stopped by a wall, up a low step when on the ground (or wading out)
                if (each[k] == 0.0f) continue;
                vec3 next = cam.feet;
                next[k] += each[k];
                if (!around.blocked(next)) { cam.feet = next; continue; }
                bool stepped = false;
                if (cam.grounded || swimming)   // swimming: out over a pool's edge
                    for (int up = 1; up <= walk::kStep * (swimming ? 2 : 1) && !stepped; ++up) {
                        const vec3 lifted = vec3(next.x, std::floor(cam.feet.y) + float(up), next.z);
                        if (!around.blocked(lifted) && !around.blocked(vec3(cam.feet.x, lifted.y, cam.feet.z))) {
                            cam.eyeLift += lifted.y - cam.feet.y;
                            cam.feet = lifted;
                            stepped = true;
                        }
                    }
                if (!stepped) cam.velocity[k] = 0.0f;
            }
            if (each.y != 0.0f) {
                vec3 next = cam.feet;
                next.y += each.y;
                if (!around.blocked(next)) cam.feet = next;
                else {
                    if (each.y < 0.0f) {   // landed: on the top of the cell it met
                        cam.feet.y = std::floor(next.y) + 1.0f;
                        grounded = true;
                    }
                    cam.velocity.y = 0.0f;
                }
            }
        }
        // On the ground: something solid just under its feet (a walk off an edge is a fall).
        if (!grounded && cam.velocity.y <= 0.0f) grounded = around.blocked(cam.feet - vec3(0.0f, 0.05f, 0.0f));
        if (grounded && cam.velocity.y < 0.0f) cam.velocity.y = 0.0f;
        // Down a low step in stride rather than a hop off it: a slope of sand walked down stays underfoot.
        if (!grounded && cam.grounded && cam.velocity.y <= 0.0f && !swimming)
            for (int down = 1; down <= walk::kStep; ++down) {
                const vec3 lower = vec3(cam.feet.x, std::floor(cam.feet.y) - float(down), cam.feet.z);
                if (around.blocked(lower)) break;
                if (around.blocked(lower - vec3(0.0f, 0.05f, 0.0f))) {
                    cam.eyeLift += lower.y - cam.feet.y;
                    cam.feet = lower;
                    grounded = true;
                    break;
                }
            }
        cam.grounded = grounded;
        cam.eyeLift *= std::exp(-14.0f * dt);   // the step eased out of the eye
    }

    // F: into the world where the orbit looks (dropped onto whatever is there), facing the same way; F or Esc again:
    // back to the orbit, round where it stood.
    void setWalking(projv::Application& app, Sandbox& s, bool on) {
        Camera& cam = s.camera;
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        if (on == cam.walking) return;
        cam.walking = on;
        projv::graphics::setCursorCaptured(app, renderInstance, on);
        if (on) {
            const ivec3 size = s.world->size();
            vec3 at = glm::clamp(cam.target / fs::kVoxel, vec3(walk::kHalfWidth + 1), vec3(size) - float(walk::kHalfWidth + 1));
            // The highest place it fits in its column, from the top down.
            std::vector<uint8_t> column;
            const ivec3 low(int(at.x) - walk::kHalfWidth, 0, int(at.z) - walk::kHalfWidth);
            const ivec3 high(int(at.x) + walk::kHalfWidth + 1, size.y + walk::kHeight + 1, int(at.z) + walk::kHalfWidth + 1);
            peek(s, low, high, column, mat::Air);
            const Around around{column, s.world->materials(), low, high - low};
            float y = float(size.y);
            while (y > 0.0f && !around.blocked(vec3(at.x, y - 1.0f, at.z))) y -= 1.0f;
            cam.feet = vec3(at.x, y, at.z);
            cam.velocity = vec3(0.0f);
            cam.eyeLift = 0.0f;
            cam.grounded = false;
            cam.pitch = std::clamp(cam.pitch * 0.3f, -0.4f, 0.4f);
        } else {
            cam.target = (cam.feet + vec3(0.0f, walk::kEye, 0.0f)) * fs::kVoxel;
            cam.pitch = std::clamp(cam.pitch, -1.5f, -0.25f);
            cam.distance = 4.0f;
        }
        projv::core::info("falling sand: {}", on ? "walking (F or Esc: back to the orbit)" : "orbiting");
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
        s.world = freshWorld(*s.workers, map, s.cells);
        s.spouts = fs::mapSpouts(map, s.cells);
        s.world->reactionsOn(reacting);
        s.world->markAllChanged();   // its blocks stay its own until drawn over the last map's
        if (s.scene) fs::attachRecord(*s.scene, s.sandScene, *s.world);
        if (s.structure) s.structure->reset(*s.scene, *s.world);
        s.hud.map = fs::mapName(map);
        projv::core::info("falling sand: the {} map, from its start", fs::mapName(map));
    }

    // A spawner where the cursor points, standing off the surface by one cell; the oldest goes past kMaxSpawners.
    void placeSpawner(Sandbox& s, ivec3 hit, ivec3 before) {
        fs::Automaton& w = *s.world;
        const ivec3 at = before + (before - hit);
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
        s.world = freshWorld(*s.workers, s.map, s.cells);
        s.spouts = fs::mapSpouts(s.map, s.cells);
        auto& scene = app.world.ctx().get<projv::Scene>();
        s.sandScene = fs::buildScene(scene, *s.world);
        s.scene = &scene;
        s.world->takeChanged(size_t(-1));   // the scene was built from every block: all drawn
        fs::attachRecord(scene, s.sandScene, *s.world);
        s.world->takeStructureChanged();
        s.structure = std::make_unique<fs::Structure>(app, scene, s.sandScene, *s.world);
        s.structure->beforeBreaking([&s] { land(s); });
        projv::core::info("falling sand: the {} map made in {:.0f} ms ({} x {} x {} cells at 5 cm)", fs::mapName(s.map),
                          std::chrono::duration<double, std::milli>(Clock::now() - t0).count(), s.cells.x, s.cells.y,
                          s.cells.z);
        projv::graphics::installSceneGpu(app, {.memory = projv::VoxelMemory{0, 256ull << 20}, .retireFrames = 3});

        s.filmScene.finest = fs::kVoxel;
        const vec3 extent = vec3(s.cells) * fs::kVoxel;   // D23: the scene's reach follows the world's size
        s.filmScene.radius = std::max(12.0f, 0.5f * std::max(extent.x, extent.z) * 0.94f);
        s.filmScene.ground = 0.0f;
        s.filmScene.height = extent.y;
        s.camera.target = vec3(extent.x * 0.5f, 0.9f, extent.z * 0.5f);
        s.camera.distance = 13.0f * std::max(1.0f, extent.x / 12.8f * 0.6f);
        s.filmSettings.waterClear = !(std::getenv("SAND_CLEAR") && std::string(std::getenv("SAND_CLEAR")) == "0");   // T
        // The indirect light: film's own (ReSTIR GI and DI) -- the user's choice over the probe grid, which L turns on
        // (docs/plans/probe-lighting.md: 20 cm apart, as the ultra-res demo has it). SAND_PROBES=1 starts with it.
        {
            film::ProbeVolume& probes = s.filmSettings.probeGrid;
            probes.on = std::getenv("SAND_PROBES") && std::string(std::getenv("SAND_PROBES")) == "1";
            probes.spacing = 0.2f;
            probes.origin = vec3(0.0f);
            const vec3 size = vec3(s.cells) * fs::kVoxel;
            for (;;) {   // D23: coarser in a big world, until the grid fits the atlas
                for (int k = 0; k < 3; ++k) probes.dims[k] = int(std::ceil(size[k] / probes.spacing)) + 1;
                if (probes.fits() || probes.spacing > 3.0f) break;
                probes.spacing *= 1.25f;
            }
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

        if (input.pressed(projv::Key::F)) setWalking(app, s, !cam.walking);
        else if (cam.walking && input.pressed(projv::Key::Escape)) setWalking(app, s, false);
        if (cam.walking) walkFrame(s, input, dt);   // before the aim: the tool points from where it now stands
        else if (input.pressed(projv::Key::Space)) s.spout = !s.spout;   // walking, Space jumps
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
            change(s, [&s] {
                s.world->reactionsOn(!s.world->reactionsAreOn());
                projv::core::info("falling sand: reactions {}", s.world->reactionsAreOn() ? "on" : "off");
            });
        }
        {   // where the cursor points, and the tool there while the left button is down
            auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
            int ww = 0, wh = 0;
            glfwGetWindowSize(renderInstance.window, &ww, &wh);
            // Walking, the tools point where it looks: the middle of the window, the crosshair.
            aim(s, cam.walking ? vec2(float(ww), float(wh)) * 0.5f : input.cursor, vec2(float(ww), float(wh)));
            // While a tick runs a click waits for it; a button held pours at the next frame that finds none.
            const bool click = input.pressed(projv::MouseButton::Left);
            if (s.aimed && click && s.tool == Spawn) change(s, [&s, hit = s.hit, before = s.before] { placeSpawner(s, hit, before); });
            else if (s.aimed && click && s.tool == Blast)   // D19: a click, the brush's radius
                change(s, [&s, hit = s.hit, radius = s.brush] { s.world->blast(hit, radius, kBlastStrength); });
            else if (s.aimed && s.tool != Spawn && s.tool != Blast && (click || (input.down(projv::MouseButton::Left) && isFree(s))))
                change(s, [&s] { useTool(s); });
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
            change(s, [&s] { startOver(s, s.map); });
        }
        if (input.pressed(projv::Key::M)) change(s, [&s] { startOver(s, fs::Map((int(s.map) + 1) % int(fs::Map::Count))); });
        if (input.pressed(projv::Key::C)) {
            const vec3 p = cam.position(), to = p + cam.forward() * 5.0f;
            projv::core::info("falling sand: SAND_LOOK={:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f}", p.x, p.y, p.z, to.x, to.y, to.z);
        }
        if (cam.walking) {   // the wheel: the brush
            if (input.scroll.y > 0.0f) s.brush = std::min(16, s.brush + 1);
            if (input.scroll.y < 0.0f) s.brush = std::max(1, s.brush - 1);
            return;
        }
        if (cam.fixed) return;
        if (input.scroll.y != 0.0f) cam.distance = std::clamp(cam.distance / std::pow(1.15f, input.scroll.y), 1.5f,
                                                                  std::max(40.0f, float(s.cells.x) * fs::kVoxel * 1.5f));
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

    // The automaton at 60 Hz, beside the frame (D10): when the last ticks are done, what they changed goes to the
    // scene and the next start, two at most; while they run the frame goes on without them (slow motion).
    void simulate(projv::Application& app) {
        Sandbox& s = app.world.ctx().get<Sandbox>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        if (!s.paused) s.behind = std::min(s.behind + double(app.time().unscaledDelta), 2.0 * kTickSeconds);
        if (!isFree(s)) return;
        if (s.structure) {
            s.structure->bake(scene);   // D20: bodies come to rest, back in the cells
            s.structure->sync(scene);
        }
        const auto t0 = Clock::now();
        s.written += fs::writeBack(scene, s.sandScene, *s.world, kWriteBudget);
        s.writeMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

        if (s.paused) s.behind = s.stepOnce ? kTickSeconds : 0.0;
        s.stepOnce = false;
        const int ticks = int(s.behind / kTickSeconds);
        if (ticks == 0) return;
        s.behind -= ticks * kTickSeconds;
        fs::holdRecord(scene, s.sandScene);
        s.next.ticks = ticks;
        s.beside.start([&s, ticks, spout = s.spout, speed = s.spoutSpeed, poured = kMaterials[s.material].material, hit = s.hit,
                        aimed = s.aimed, wantFigures = std::exchange(s.wantFigures, false), wantCounts = std::exchange(s.wantCounts, false)] {
            Figures& f = s.next;
            for (int i = 0; i < ticks; ++i) {
                const auto start = Clock::now();
                if (spout)
                    for (const fs::Spout& sp : s.spouts) {
                        const uint8_t m = sp.material >= 0 ? uint8_t(sp.material) : poured;
                        fs::pour(*s.world, sp, m, m == mat::Steam || m == mat::Fire ? 0 : speed);
                    }
                runSpawners(s);
                s.world->tick();
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                f.ms += ms;
                f.worst = std::max(f.worst, ms);
            }
            f.tickCount = s.world->tickCount();
            f.awake = s.world->awakeBlocks();
            f.working = s.world->workingBlocks();
            f.workingBytes = s.world->workingBytes();
            f.waiting = s.world->changedWaiting();
            f.spawners = s.spawners.size();
            f.pressure = s.world->lastPressure();
            if (wantFigures) {
                f.own = s.world->ownBlocks();
                if (aimed) f.cursor = s.world->cell(hit);
            }
            if (wantCounts) f.counts = s.world->counts();
        });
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
            if (!profiling) { projv::gpu::setProfiling(true); profiling = true; }
            for (const projv::gpu::PassTime& pass : projv::gpu::frameStats().passes) s.passMs[pass.name] += pass.gpuMs;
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
            s.hud.awake = fmt::format("{} blocks{}", s.figures.awake, s.world->reactionsAreOn() ? "" : ", no reactions");
            s.hud.spout = s.spout ? fmt::format("on, {} cells a tick", s.spoutSpeed) : std::string("off (Space)");
            s.lastTick = tick;
            s.lastWorst = s.tickWorst;
            projv::core::info("falling sand: {} fps, {} ticks, {:.2f} ms a tick (worst {:.2f}), {} blocks awake, {} working "
                              "({:.1f} MB), {} written back ({:.2f} ms a frame), {} waiting",
                              s.frames, s.ticks, tick, s.tickWorst, s.figures.awake, s.figures.working,
                              double(s.figures.workingBytes) / (1 << 20), s.written, s.writeMs / std::max(s.frames, 1),
                              s.figures.waiting);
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
        const fs::Automaton& w = *s.world;   // its settings and materials only: a tick may be running (D10)
        const Figures& f = s.figures;
        s.wantFigures = true;
        ImGui::Text("tick %llu: %.2f ms (worst %.2f), %zu blocks awake", (unsigned long long)f.tickCount, s.lastTick, s.lastWorst,
                    f.awake);
        ImGui::Text("%zu working blocks (%.1f MB), %zu held encoded by the automaton; the rest in the scene's tables",
                    f.working, double(f.workingBytes) / (1 << 20), f.own);
        for (int m = 0; m < int(fs::Map::Count); ++m) {
            if (m) ImGui::SameLine();
            if (ImGui::RadioButton(fs::mapName(fs::Map(m)), s.map == fs::Map(m))) change(s, [&s, m] { startOver(s, fs::Map(m)); });
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("map (M)");
        ImGui::Checkbox("paused (P)", &s.paused);
        ImGui::SameLine();
        if (ImGui::Button("one tick (N)")) s.stepOnce = true;
        bool reacting = w.reactionsAreOn();
        if (ImGui::Checkbox("reactions (R)", &reacting)) change(s, [&s, reacting] { s.world->reactionsOn(reacting); });
        bool pressing = w.pressureIsOn();
        if (ImGui::Checkbox("pressure", &pressing)) change(s, [&s, pressing] { s.world->pressureOn(pressing); });
        ImGui::SameLine();
        const auto& pr = f.pressure;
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
        ImGui::Text("%zu spawners (at most %zu)", f.spawners, kMaxSpawners);
        ImGui::SameLine();
        if (ImGui::Button("remove them"))
            change(s, [&s] {
                fs::Automaton& cells = *s.world;
                for (const Spawner& sp : s.spawners)
                    for (int z = -1; z <= 1; ++z)
                        for (int y = -1; y <= 1; ++y)
                            for (int x = -1; x <= 1; ++x)
                                if (cells.cell(sp.at + ivec3(x, y, z)).material == mat::Spawner) cells.set(sp.at + ivec3(x, y, z), mat::Air);
                s.spawners.clear();
            });
        if (s.aimed) {
            const fs::Cell& c = f.cursor;
            ImGui::Text("cursor: (%d, %d, %d) %s, velocity (%d, %d, %d)", s.hit.x, s.hit.y, s.hit.z,
                        w.materials()[c.material].name.c_str(), c.velocity[0], c.velocity[1], c.velocity[2]);
        }
        if (ImGui::CollapsingHeader("cells")) {
            s.wantCounts = true;
            for (size_t m = 1; m < f.counts.size(); ++m)
                if (f.counts[m]) ImGui::Text("%-8s %llu", w.materials()[m].name.c_str(), (unsigned long long)f.counts[m]);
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

int runWindow(const char* map, ivec3 cells) {
    projv::Application app;
    Sandbox& s = app.world.ctx().emplace<Sandbox>();
    s.cells = cells;
    if (map && !fs::mapByName(map, s.map)) {
        std::fprintf(stderr, "falling sand: no map \"%s\" (basin, cascade, empty, grove, lakes)\n", map);
        return 1;
    }
    s.hud.map = fs::mapName(s.map);
    app.world.ctx().emplace<projv::Scene>();
    fs::Structure::install(app, s.cells);   // D20: physics, before the first frame
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "controls", controls);
    app.addSystem(projv::Stage::Update, "simulate", simulate, {.before = "", .after = "controls", .group = ""});
    app.addSystem(projv::Stage::Render, "render", render, {.before = "", .after = "scene gpu", .group = ""});
    app.run();
    land(s);
    projv::core::info("falling sand: exiting");
    return 0;
}
