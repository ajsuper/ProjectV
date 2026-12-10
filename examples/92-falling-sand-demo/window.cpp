// The falling-sand demo's window (docs/plans/falling-sand.md, F3): the test scene drawn with film, the automaton
// ticking at 60 Hz, the blocks that changed written back to the voxels each frame (D8), and a spout above the pool.
//
// Controls: right or middle drag orbits, the wheel zooms, W/A/S/D pan, Q/E turn. Space starts and stops the
// spout; 1-6 its material (sand, water, oil, lava, steam, fire); [ and ] its speed. P pauses, Backspace starts the
// scene over. V: the water's waves per voxel, smooth or off. T: the water see-through or opaque. L: the probe grid's indirect light or film's own. Arrows move the sun. C prints the camera.
//
//   SAND_LOOK="x,y,z,tx,ty,tz"   a fixed camera
//   SAND_SPOUT=1                 the spout on from the start; SAND_PROBES=1: the probe grid's indirect light
//   SAND_RUN_SECONDS=n           close after n seconds (an unattended run); SAND_SIZE=WxH the window's size
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <vector>
#include <string>
#include <thread>

#include <bgfx/bgfx.h>
#include <GLFW/glfw3.h>

#include "core/application.h"
#include "core/log.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "graphics/scene_gpu.h"

#include "automaton.h"
#include "film.h"
#include "sand_scene.h"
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

    struct SpoutChoice {
        const char* name;
        uint8_t material;
    };
    constexpr SpoutChoice kSpout[] = {{"sand", mat::Sand}, {"water", mat::Water}, {"oil", mat::Oil},
                                      {"lava", mat::Lava}, {"steam", mat::Steam}, {"fire", mat::Fire}};

    struct Sandbox {
        std::unique_ptr<fs::Workers> workers = std::make_unique<fs::Workers>(fs::automatonThreads());
        std::unique_ptr<fs::Automaton> world;
        fs::SandScene sandScene;
        Camera camera;
        float sunAzimuth = 140.0f, sunElevation = 38.0f;
        bool spout = false, paused = false;
        int spoutChoice = 1;
        int spoutSpeed = 2;   // cells a tick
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

    std::unique_ptr<fs::Automaton> freshWorld(fs::Workers& workers) {
        auto world = std::make_unique<fs::Automaton>(ivec3(fs::kSceneX, fs::kSceneY, fs::kSceneZ) / fs::kBlock,
                                                     fs::demoMaterials());
        fs::buildTestScene(*world);
        world->setWorkers(&workers);
        return world;
    }

    void startup(projv::Application& app) {
        Sandbox& s = app.world.ctx().get<Sandbox>();
        auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
        int width = 1600, height = 900;
        if (const char* v = std::getenv("SAND_SIZE")) std::sscanf(v, "%dx%d", &width, &height);
        renderInstance.initialize(width, height, "ProjectV Falling Sand");
        projv::graphics::installPlatform(app, renderInstance);
        if (!film::install(renderInstance, 1)) std::exit(1);

        const auto t0 = Clock::now();
        s.world = freshWorld(*s.workers);
        auto& scene = app.world.ctx().emplace<projv::Scene>();
        s.sandScene = fs::buildScene(scene, *s.world);
        s.world->takeChanged(size_t(-1));   // the scene was built from every block: all drawn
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
        static const projv::Key keys[] = {projv::Key::Num1, projv::Key::Num2, projv::Key::Num3,
                                          projv::Key::Num4, projv::Key::Num5, projv::Key::Num6};
        for (int i = 0; i < 6; ++i)
            if (input.pressed(keys[i])) s.spoutChoice = i;
        if (input.pressed(projv::Key::LeftBracket)) s.spoutSpeed = std::max(0, s.spoutSpeed - 1);
        if (input.pressed(projv::Key::RightBracket)) s.spoutSpeed = std::min(8, s.spoutSpeed + 1);
        if (input.pressed(projv::Key::P)) s.paused = !s.paused;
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
            s.world = freshWorld(*s.workers);
            s.world->markAllChanged();
            projv::core::info("falling sand: the scene started over");
        }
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
        if (!s.paused) {
            s.behind = std::min(s.behind + double(app.time().unscaledDelta), 2.0 * kTickSeconds);
            while (s.behind >= kTickSeconds) {
                s.behind -= kTickSeconds;
                const auto t0 = Clock::now();
                if (s.spout) {
                    const uint8_t m = kSpout[s.spoutChoice].material;
                    const bool gas = m == mat::Steam || m == mat::Fire;
                    fs::pour(*s.world, m, gas ? 0 : s.spoutSpeed);
                }
                s.world->tick();
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                s.tickMs += ms;
                s.tickWorst = std::max(s.tickWorst, ms);
                s.ticks++;
            }
        }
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
            std::snprintf(title, sizeof title,
                          "ProjectV Falling Sand  |  %d fps  |  tick %.1f ms (worst %.1f), %zu blocks awake  |  spout %s: %s, "
                          "%d cells/tick  |  %s  |  %s",
                          s.frames, tick, s.tickWorst, s.world->awakeBlocks(), s.spout ? "on" : "off",
                          kSpout[s.spoutChoice].name, s.spoutSpeed, s.filmSettings.probeGrid.on ? "probes (L)" : "ReSTIR (L)",
                          s.paused ? "paused" : "Space spout, 1-6 material");
            glfwSetWindowTitle(renderInstance.window, title);
            projv::core::info("falling sand: {} fps, {} ticks, {:.2f} ms a tick (worst {:.2f}), {} blocks awake, {} written back "
                              "({:.2f} ms a frame), {} waiting",
                              s.frames, s.ticks, tick, s.tickWorst, s.world->awakeBlocks(), s.written, s.writeMs / std::max(s.frames, 1),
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

} // namespace

int runWindow() {
    projv::Application app;
    app.world.ctx().emplace<Sandbox>();
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "controls", controls);
    app.addSystem(projv::Stage::Update, "simulate", simulate, {.before = "", .after = "controls", .group = ""});
    app.addSystem(projv::Stage::Render, "render", render, {.before = "", .after = "scene gpu", .group = ""});
    app.run();
    projv::core::info("falling sand: exiting");
    return 0;
}
