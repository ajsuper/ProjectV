// ProjectV Ultra-Res Demo (docs/plans/scene-optimization.md, D14)
//
// A diorama at a millimetre a voxel, every block at full detail: a floating chunk of ground a few metres
// across with a rock arch, grass blade by blade and two small trees leaf by leaf (diorama.h). Nothing
// is on disk: the world is one grid of 1 m blocks (1024^3 voxels at full detail) that the loader asks
// for (loadByDistance) and makes on worker threads (SceneLoader::openGenerated), each at the level it
// is drawn at -- prefiltered, not downsampled. Past the budget the farthest blocks go coarser (LoaderConfig::detailBudgetBytes); the
// voxel pool streams them to the GPU nearest first (VoxelMemory). Drawn with the gallery's fast (or film).
//
//   ./ultra_res_demo                 fly
//   ./ultra_res_demo --vram-gb 3     the voxels' budget (default 5)
//   ./ultra_res_demo --voxel-mm 2    the finest voxel (default 1)
//   ./ultra_res_demo --seed 11
//   ./ultra_res_demo --renderer film     the gallery's film (default: its fast -- the sun and SSAO)
//   ./ultra_res_demo --headless-check   (or ULTRA_SELFTEST=1) no window: the generator and the loader
//                                       at 4 mm voxels; prints ULTRATEST lines, exits 0 or 1
//
// Controls: W/S/A/D move, R/F up/down, Shift fast, Ctrl slow (to look at single voxels), mouse looks
// (Esc releases, click recaptures). F1: the stats.
//
// ULTRA_LOOK="x,y,z,tx,ty,tz" puts the camera there; ULTRA_CAPTURE=path saves a frame once every
// block is in and uploaded (path.tga), then exits.

#include <algorithm>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "core/application.h"
#include "core/log.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "ui/dev.h"
#include "ui/ui.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_loading.h"

#include "film.h"
#include "diorama.h"

using projv::core::vec3;
using projv::core::ivec3;
namespace utils = projv::utils;

namespace {
    struct Options {
        double   vramGB = 5.0;
        float    voxelMm = 1.0f;
        uint32_t seed = 7;
        bool     headless = false;
        bool     film = false;   // --renderer film; else the gallery's fast
    };

    Options parse(int argc, char** argv) {
        Options o;
        for (int i = 1; i < argc; i++) {
            const std::string a = argv[i];
            auto next = [&] { return i + 1 < argc ? argv[++i] : "0"; };
            if (a == "--vram-gb") o.vramGB = std::max(0.25, std::atof(next()));
            else if (a == "--voxel-mm") o.voxelMm = std::clamp(float(std::atof(next())), 0.5f, 500.0f);
            else if (a == "--seed") o.seed = uint32_t(std::atoi(next()));
            else if (a == "--headless-check") o.headless = true;
            else if (a == "--renderer") o.film = std::string(next()) == "film";
        }
        if (std::getenv("ULTRA_SELFTEST")) o.headless = true;
        return o;
    }

    // What the generator has made: per block and level, its solid voxels; per level, the time spent.
    struct Ledger {
        std::mutex mutex;
        std::unordered_map<uint64_t, uint64_t> voxels;   // key: block id << 8 | lod
        double   ms[8] = {};
        uint64_t made[8] = {};
        static uint64_t key(uint64_t cellIndex, uint8_t lod) { return cellIndex << 8 | lod; }
    };

    // The world: the grid, the cells that can hold voxels (those the surface's band crosses), the bands.
    struct Setup {
        ultra::World world;
        ivec3 dims{1};
        std::vector<ivec3> cells;
        std::vector<utils::DetailBand> bands;
    };

    Setup makeSetup(const Options& o) {
        Setup s;
        auto diorama = std::make_shared<ultra::Diorama>();
        diorama->seed = o.seed;
        s.world.voxel = o.voxelMm / 1000.0f;
        diorama->finest = 2.0f * s.world.voxel;
        diorama->build(std::max(1u, std::thread::hardware_concurrency()));
        s.world.diorama = diorama;
        // Every cell of the diorama's box: an empty one is made as an empty table.
        const float cell = s.world.cell();
        s.world.origin = glm::floor(diorama->low / cell) * cell;
        s.dims = glm::max(ivec3(1), ivec3(glm::ceil((diorama->high - s.world.origin) / cell)));
        for (int cz = 0; cz < s.dims.z; cz++)
            for (int cy = 0; cy < s.dims.y; cy++)
                for (int cx = 0; cx < s.dims.x; cx++) s.cells.push_back({cx, cy, cz});
        // Full detail everywhere (past the budget, the farthest blocks go coarser).
        s.bands = {{1000.0f, 0}};
        return s;
    }

    utils::GeneratedGrid generatedGrid(const Setup& s, std::shared_ptr<Ledger> ledger) {
        utils::GeneratedGrid g;
        g.name = "ultra";
        g.origin = s.world.origin;
        g.dims = s.dims;
        g.resolution = s.world.resolution;
        g.voxelScale = s.world.voxel;
        g.cells = s.cells;
        const ultra::World world = s.world;
        const ivec3 dims = s.dims;
        g.generate = [world, dims, ledger](const utils::SceneBlockSource& src, uint8_t lod) {
            const ivec3 cell(src.entry.gridX, src.entry.gridY, src.entry.gridZ);
            const auto t0 = std::chrono::steady_clock::now();
            ultra::Made made = ultra::makeBlock(world, cell, lod);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            const uint64_t index = uint64_t(cell.x) + uint64_t(dims.x) * (uint64_t(cell.y) + uint64_t(dims.y) * uint64_t(cell.z));
            std::lock_guard lock(ledger->mutex);
            ledger->voxels[Ledger::key(index, lod)] = made.voxels;
            ledger->ms[lod] += ms;
            ledger->made[lod]++;
            return std::move(made.data);
        };
        return g;
    }

    utils::LoaderConfig loaderConfig(uint64_t budget) {
        utils::LoaderConfig c;
        c.workerThreads = std::max(1u, std::thread::hardware_concurrency() - 2u);
        c.maxPendingReads = 2 * c.workerThreads;
        c.detailBudgetBytes = budget;
        return c;
    }

    // The GPU pool pads each range by a quarter (gpu_interface.cpp's paddedAlloc), and the loader keeps
    // its planned bytes under 90% of its budget: so the loader's budget is the pool's / 1.25, less a margin.
    uint64_t loaderBudget(uint64_t vram) { return uint64_t(double(vram) * 0.72); }

    // ---- The program ------------------------------------------------------------------------------

    struct Camera {
        vec3  position{0.0f};
        float yaw = 0.0f, pitch = -0.15f;
        vec3 forward() const { return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)}; }
    };

    struct Demo {
        Options options;
        Setup setup;
        std::shared_ptr<Ledger> ledger = std::make_shared<Ledger>();
        std::unique_ptr<utils::SceneLoader> loader;
        projv::ComponentHandle component = projv::INVALID_COMPONENT_HANDLE;
        uint64_t vram = 0;
        Camera camera;
        bool fixedLook = false;
        // Drawing (film).
        film::Settings filmSettings;
        film::SceneScale filmScene;
        bool  has = false;
        int   frame = 0;
        vec3  prevPosition{0.0f}, prevDirection{0.0f, 0.0f, 1.0f};
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
        double logAge = 0.0, worstMs = 0.0;
        // Capture.
        int settledFrames = 0;
        uint64_t sceneStamp = ~0ull;   // what is drawn: when it changes, the TAA history starts over
        // The stats, refreshed each half second.
        double statsAge = 1.0;
        struct Level { size_t blocks = 0; uint64_t bytes = 0, voxels = 0; };
        Level levels[8];
        projv::VoxelMemoryStats pool;
        utils::LoaderStats loaded;
    };

    void startup(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
        renderInstance.initialize(1600, 900, "ProjectV Ultra-Res");
        projv::graphics::installPlatform(app, renderInstance);
        projv::ui::UiOptions ui;
        ui.devShown = std::getenv("ULTRA_CAPTURE") == nullptr;   // the stats (not in a capture)
        projv::ui::installUi(app, renderInstance, ui);
        if (demo.options.film) {
            if (!film::install(renderInstance, 1)) std::exit(1);
        } else {
            if (!std::filesystem::exists("renderers/fast/render.json")) {
                projv::core::error("ultra: no renderers/fast beside the binary (the build stages it there)");
                std::exit(1);
            }
            renderInstance.addRendererSpecification(1, projv::graphics::loadRendererSpecification("./renderers/fast/"));
            static const bgfx::ShaderHandle vsh = projv::graphics::loadEngineShader("vs_quad");
            renderInstance.setActiveRenderer(projv::graphics::constructRendererSpecification(renderInstance.getRendererSpecification(1), vsh));
        }

        auto& scene = app.world.ctx().emplace<projv::Scene>();
        demo.vram = uint64_t(demo.options.vramGB * double(1ull << 30));
        demo.loader = std::make_unique<utils::SceneLoader>(loaderConfig(loaderBudget(demo.vram)));
        demo.component = demo.loader->openGenerated(scene, generatedGrid(demo.setup, demo.ledger));
        if (demo.component == projv::INVALID_COMPONENT_HANDLE) std::exit(1);
        for (int slot = 0; slot < ultra::FAMILIES * ultra::SHADES; slot++)
            utils::addMaterial(scene, demo.component, "", projv::packColor(ultra::paletteColor(slot)));
        demo.loader->setRule(utils::loadByDistance(demo.setup.bands));

        // The film's scale: its reach in metres as the island's, whatever the voxel.
        const float voxel = demo.setup.world.voxel;
        demo.filmScene.finest = voxel;
        demo.filmScene.radius = 0.5f * float(demo.setup.dims.x) * demo.setup.world.cell();
        demo.filmScene.ground = demo.setup.world.origin.y;
        demo.filmScene.height = 200.0f;
        demo.filmSettings.skyReach = 8.0f / voxel;
        demo.filmSettings.farReach = 64.0f / voxel;

        // Off its edge, looking at the arch.
        demo.camera.position = vec3(2.6f, 1.1f, 2.9f);
        {
            const vec3 d = glm::normalize(vec3(0.0f, 0.2f, 0.0f) - demo.camera.position);
            demo.camera.yaw = std::atan2(d.z, d.x);
            demo.camera.pitch = std::asin(std::clamp(d.y, -1.0f, 1.0f));
        }
        if (const char* at = std::getenv("ULTRA_LOOK")) {
            float v[6];
            if (std::sscanf(at, "%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
                demo.camera.position = vec3(v[0], v[1], v[2]);
                const vec3 d = glm::normalize(vec3(v[3], v[4], v[5]) - demo.camera.position);
                demo.camera.yaw = std::atan2(d.z, d.x);
                demo.camera.pitch = std::asin(std::clamp(d.y, -1.0f, 1.0f));
                demo.fixedLook = true;
            }
        }
        if (!std::getenv("ULTRA_CAPTURE")) projv::graphics::setCursorCaptured(app, renderInstance, true);

        app.world.ctx().emplace<projv::GPUData>(projv::graphics::createTexturesForScene(scene, projv::VoxelMemory{demo.vram, 128ull << 20}));
        projv::core::info("ultra: {} x {} x {} cells of {:.2f} m ({} can hold voxels), voxel {:.1f} mm, VRAM budget {:.1f} GB, {} worker threads",
                          demo.setup.dims.x, demo.setup.dims.y, demo.setup.dims.z, demo.setup.world.cell(), demo.setup.cells.size(),
                          voxel * 1000.0f, demo.options.vramGB, loaderConfig(0).workerThreads);
    }

    void cameraSystem(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        if (demo.fixedLook) return;
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        const auto& input = app.world.ctx().get<projv::Input>();
        Camera& camera = demo.camera;
        if (input.cursorCaptured && input.pressed(projv::Key::Escape)) projv::graphics::setCursorCaptured(app, renderInstance, false);
        else if (!input.cursorCaptured && input.pressed(projv::MouseButton::Left)) projv::graphics::setCursorCaptured(app, renderInstance, true);
        if (input.cursorCaptured) {
            camera.yaw += input.cursorDelta.x * 0.0025f;
            camera.pitch = std::clamp(camera.pitch - input.cursorDelta.y * 0.0025f, -1.55f, 1.55f);
        }
        float speed = 1.5f;
        if (input.down(projv::Key::LeftShift)) speed = 8.0f;
        if (input.down(projv::Key::LeftControl)) speed = 0.05f;
        speed *= app.time().unscaledDelta;
        const vec3 forward{std::cos(camera.yaw), 0.0f, std::sin(camera.yaw)};
        const vec3 right{-std::sin(camera.yaw), 0.0f, std::cos(camera.yaw)};
        if (input.down(projv::Key::W)) camera.position += forward * speed;
        if (input.down(projv::Key::S)) camera.position -= forward * speed;
        if (input.down(projv::Key::D)) camera.position += right * speed;
        if (input.down(projv::Key::A)) camera.position -= right * speed;
        if (input.down(projv::Key::R)) camera.position.y += speed;
        if (input.down(projv::Key::F)) camera.position.y -= speed;
        if (input.pressed(projv::Key::C)) {
            const vec3 to = camera.position + camera.forward() * 10.0f;
            projv::core::info("ultra: ULTRA_LOOK={:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f}", camera.position.x, camera.position.y,
                              camera.position.z, to.x, to.y, to.z);
        }
    }

    void loading(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        demo.loader->setViewers({{demo.camera.position, 0}});
        demo.loader->update(app.world.ctx().get<projv::Scene>());
    }

    void render(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        auto& gpu = app.world.ctx().get<projv::GPUData>();
        projv::graphics::setVoxelStreamingFocus(gpu, demo.camera.position);
        projv::graphics::flushSceneUpdates(scene, gpu);

        const auto renderer = renderInstance.getActiveRenderer();
        const vec3 position = demo.camera.position, direction = demo.camera.forward();
        if (!demo.has) {
            demo.prevPosition = position;
            demo.prevDirection = direction;
        }
        const auto now = std::chrono::steady_clock::now();
        const float seconds = std::chrono::duration<float>(now - demo.last).count();
        demo.last = now;
        const vec3 sun = glm::normalize(vec3(-0.55f, 0.62f, 0.42f));
        const bool moved = glm::length(position - demo.prevPosition) > 1e-5f || glm::length(direction - demo.prevDirection) > 1e-6f;
        // A block just drawn has no history: blended in, it would fade in over the history's 64 frames.
        uint64_t stamp = uint64_t(gpu.pendingBlobs) << 40;
        if (demo.loader) {
            const utils::LoaderStats ls = demo.loader->stats();
            stamp ^= uint64_t(ls.loaded) | uint64_t(ls.coarse) << 20;
        }
        const bool fresh = !demo.has || stamp != demo.sceneStamp;
        demo.sceneStamp = stamp;
        if (demo.options.film) {
            film::Frame f;
            f.position = position;
            f.direction = direction;
            f.sunDirection = sun;
            f.moved = moved;
            f.first = fresh;
            f.count = demo.frame;
            f.window = renderInstance.getWindowResolution();
            f.seconds = seconds;
            film::upload(renderer, f, demo.filmScene, demo.filmSettings, &app.world);
        } else {
            // The gallery's fast (examples/30-renderers, uploadReprojectionUniforms): the camera, the sun, its SSAO
            // at a few centimetres, TAA.
            auto setUniformToValue = [](std::shared_ptr<projv::ConstructedRenderer> r, const char* name, auto value) {
                projv::graphics::setUniformToValue(r, name, value);
            };
            projv::CameraView view;
            view.position = position;
            view.forward = direction;
            view.nearPlane = 0.0005f;
            projv::graphics::setCamera(*renderer, view);
            const projv::core::vec2 window = renderInstance.getWindowResolution();
            setUniformToValue(renderer, "windowRes", window);
            setUniformToValue(renderer, "frameCount", projv::core::vec4(float(demo.frame), moved ? 1.0f : 0.0f, 0.0f, 0.0f));
            setUniformToValue(renderer, "texelSize", projv::core::vec2(1.0f / window.x, 1.0f / window.y));
            setUniformToValue(renderer, "sunDir", projv::core::vec4(sun, 0.0f));
            setUniformToValue(renderer, "fastSettings", projv::core::vec4(0.25f, 1.0f, 2.0f, 1.0f));
            auto halton = [](int index, int base) {
                float f = 1.0f, r = 0.0f;
                for (; index > 0; index /= base) { f /= float(base); r += f * float(index % base); }
                return r;
            };
            const int phase = demo.frame % 16 + 1;
            setUniformToValue(renderer, "jitterParams", projv::core::vec4(halton(phase, 2) - 0.5f, halton(phase, 3) - 0.5f, 0.0f, 0.0f));
            setUniformToValue(renderer, "renderParams", projv::core::vec4(0.0f));
            setUniformToValue(renderer, "fastTemporal", projv::core::vec4(64.0f, fresh ? 1.0f : 0.0f, 0.0f, 0.0f));
        }
        projv::graphics::renderConstructedRenderer(renderInstance, renderer, &gpu);
        demo.prevPosition = position;
        demo.prevDirection = direction;
        demo.has = true;
        demo.frame++;
        if (renderInstance.shouldClose) app.closeRequested = true;

        // Once a second: the frame time and what is loading. A frame over ULTRA_MAX_FRAME_MS (default 3000)
        // ends the run, rather than leaving a window that does not answer.
        const double ms = double(seconds) * 1000.0;
        demo.worstMs = std::max(demo.worstMs, demo.frame > 2 ? ms : 0.0);
        demo.logAge += seconds;
        if (demo.logAge >= 1.0) {
            const utils::LoaderStats s = demo.loader->stats();
            projv::core::info("ultra: frame {} worst {:.1f} ms; {} blocks drawn ({} coarse), {} making, {} to upload, {:.0f} MB planned",
                              demo.frame, demo.worstMs, s.loaded + s.coarse, s.coarse, s.pendingReads, gpu.pendingBlobs,
                              s.plannedBytes / 1048576.0);
            demo.logAge = 0.0;
            demo.worstMs = 0.0;
        }
        const char* limit = std::getenv("ULTRA_MAX_FRAME_MS");
        if (demo.frame > 2 && ms > (limit ? std::atof(limit) : 3000.0)) {
            projv::core::error("ultra: a frame took {:.0f} ms; stopping", ms);
            app.closeRequested = true;
        }

        // ULTRA_CAPTURE: once nothing is loading or waiting to upload, a second more, then the frame.
        if (const char* capture = std::getenv("ULTRA_CAPTURE")) {
            const utils::LoaderStats s = demo.loader->stats();
            const bool settled = s.pendingReads == 0 && gpu.pendingBlobs == 0 && demo.frame > 30;
            demo.settledFrames = settled ? demo.settledFrames + 1 : 0;
            if (demo.settledFrames == 60) bgfx::requestScreenShot(BGFX_INVALID_HANDLE, capture);
            if (demo.settledFrames == 64) app.closeRequested = true;
        }
    }

    void refreshStats(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        demo.statsAge += app.time().unscaledDelta;
        if (demo.statsAge < 0.5) return;
        demo.statsAge = 0.0;
        const auto& scene = app.world.ctx().get<projv::Scene>();
        const utils::SceneBlocks& blocks = demo.loader->blocks();
        for (auto& l : demo.levels) l = {};
        std::lock_guard lock(demo.ledger->mutex);
        for (utils::BlockId id = 0; id < blocks.size(); id++) {
            const uint8_t lod = blocks.loadedLod(id);
            if (lod == utils::SceneBlocks::NOT_LOADED || lod >= 8) continue;
            const auto& e = blocks.source(id).entry;
            const uint64_t index = uint64_t(e.gridX) + uint64_t(demo.setup.dims.x) * (uint64_t(e.gridY) + uint64_t(demo.setup.dims.y) * uint64_t(e.gridZ));
            demo.levels[lod].blocks++;
            demo.levels[lod].bytes += blocks.voxelBytesAt(scene, id, lod);
            auto it = demo.ledger->voxels.find(Ledger::key(index, lod));
            if (it != demo.ledger->voxels.end()) demo.levels[lod].voxels += it->second;
        }
        demo.pool = projv::graphics::voxelMemoryStats(app.world.ctx().get<projv::GPUData>());
        demo.loaded = demo.loader->stats();
    }

    void panel(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        const double mb = 1.0 / double(1 << 20);
        const auto& p = demo.pool;
        const uint64_t allocated = p.allocatedBytes[0] + p.allocatedBytes[1], reserved = p.reservedBytes[0] + p.reservedBytes[1];
        ImGui::Text("voxel %.1f mm, blocks %.2f m, world %.1f m", demo.setup.world.voxel * 1000.0f, demo.setup.world.cell(),
                    float(demo.setup.dims.x) * demo.setup.world.cell());
        ImGui::Text("VRAM budget %.2f GB: pages %.0f MB, in use %.0f MB (%.0f%%), %u blobs, %u waiting", double(demo.vram) / double(1 << 30),
                    reserved * mb, allocated * mb, demo.vram ? 100.0 * double(allocated) / double(demo.vram) : 0.0, p.blobs, p.pendingBlobs);
        ImGui::Text("  geometry %.0f MB, materials %.0f MB, fragmented %.0f%% / %.0f%%", p.allocatedBytes[0] * mb, p.allocatedBytes[1] * mb,
                    100.0 * p.fragmentation[0], 100.0 * p.fragmentation[1]);
        const auto& s = demo.loaded;
        ImGui::Text("loader: %.0f of %.0f MB planned, %zu blocks coarser than asked, %zu making", s.plannedBytes * mb,
                    double(demo.loader ? loaderBudget(demo.vram) : 0) * mb, s.budgetCoarsened, s.pendingReads);
        uint64_t voxels = 0;
        if (ImGui::BeginTable("levels", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit)) {
            for (const char* h : {"level", "voxel", "blocks", "MB", "voxels (M)", "ms to make"}) ImGui::TableSetupColumn(h);
            ImGui::TableHeadersRow();
            std::lock_guard lock(demo.ledger->mutex);
            for (int l = 0; l < 5; l++) {
                const auto& L = demo.levels[l];
                voxels += L.voxels;
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::Text("%d", l);
                ImGui::TableNextColumn(); ImGui::Text("%.0f mm", demo.setup.world.voxel * 1000.0f * float(1u << (2 * l)));
                ImGui::TableNextColumn(); ImGui::Text("%zu", L.blocks);
                ImGui::TableNextColumn(); ImGui::Text("%.0f", L.bytes * mb);
                ImGui::TableNextColumn(); ImGui::Text("%.0f", double(L.voxels) / 1e6);
                ImGui::TableNextColumn(); ImGui::Text("%.1f", demo.ledger->made[l] ? demo.ledger->ms[l] / double(demo.ledger->made[l]) : 0.0);
            }
            ImGui::EndTable();
        }
        ImGui::Text("%.2f billion voxels resident", double(voxels) / 1e9);
        ImGui::Text("camera %.2f, %.2f, %.2f   (C prints it as ULTRA_LOOK)", demo.camera.position.x, demo.camera.position.y, demo.camera.position.z);
    }

    void shutdown(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        demo.loader.reset();   // its workers first: they write the ledger
        projv::graphics::destroyGPUData(app.world.ctx().get<projv::GPUData>());
    }

    // ---- The headless check ------------------------------------------------------------------------

    int headlessCheck(Options o) {
        bool failed = false;
        o.voxelMm = std::max(o.voxelMm, 4.0f);   // the whole diorama in seconds
        const Setup setup = makeSetup(o);
        std::printf("ULTRATEST: %d x %d x %d cells of %.2f m, %zu can hold voxels\n", setup.dims.x, setup.dims.y, setup.dims.z,
                    setup.world.cell(), setup.cells.size());

        // One block on the surface below the start, at every level: made, well formed, smaller each level,
        // and holding about the same solid volume (prefiltered, the surface stays where it is).
        const float cell = setup.world.cell();
        const float h = setup.world.diorama->column(0.0f, 0.0f).top;
        const ivec3 at(int(std::floor((0.0f - setup.world.origin.x) / cell)), int(std::floor((h - setup.world.origin.y) / cell)),
                       int(std::floor((0.0f - setup.world.origin.z) / cell)));
        double fullVolume = 0.0;
        size_t previous = ~size_t(0);
        for (uint8_t lod = 0; lod <= 3; lod++) {
            const auto t0 = std::chrono::steady_clock::now();
            ultra::Made made = ultra::makeBlock(setup.world, at, lod);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            const utils::TileTable& t = made.data.tiles;
            const size_t bytes = t.texels.size() * 4 + t.materials.size();
            const double edge = double(setup.world.voxel) * double(1u << (2 * lod));
            const double volume = double(made.voxels) * edge * edge * edge;
            if (lod == 0) fullVolume = volume;
            const double share = fullVolume > 0.0 ? volume / fullVolume : 0.0;
            std::printf("ULTRATEST: level %u: %u^3, %.1f ms (%.2f M densities), %.2f MB, %llu voxels, solid volume %.3f of full detail's\n", lod,
                        projv::resolutionAtLOD(setup.world.resolution, lod), ms, made.evaluations / 1e6, bytes / 1048576.0,
                        (unsigned long long)made.voxels, share);
            if (!utils::tileTableWellFormed(t) || (lod <= 2 && made.voxels == 0) || utils::tileTableVoxelCount(t) != made.voxels) failed = true;
            if (bytes >= previous) failed = true;
            if (lod == 1 && std::abs(share - 1.0) > 0.2) failed = true;   // what grows is thinner than a coarse voxel: it goes first
            previous = bytes;
        }

        // The loader at the start: everything the bands want, made on the workers; then a quarter of that
        // as the budget -- far blocks coarser, settled under the high mark.
        auto settleWith = [&](uint64_t budget, utils::LoaderStats& out, double& seconds) {
            auto ledger = std::make_shared<Ledger>();
            projv::Scene scene;
            utils::SceneLoader loader(loaderConfig(budget));
            if (loader.openGenerated(scene, generatedGrid(setup, ledger)) == projv::INVALID_COMPONENT_HANDLE) return false;
            loader.setRule(utils::loadByDistance(setup.bands));
            loader.setViewers({{vec3(0.0f, h + 1.2f, 0.0f), 0}});
            const auto t0 = std::chrono::steady_clock::now();
            loader.settle(scene);
            seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            out = loader.stats();
            const uint64_t resident = utils::residentVoxelBytes(scene);
            std::printf("ULTRATEST: budget %.0f MB: %zu blocks wanted, %zu at full detail, %zu coarse, %zu coarser than the rule asks; "
                        "%.0f MB planned, %.0f MB resident; %.1f s on %u threads\n", budget * (1.0 / 1048576.0), out.wanted, out.loaded,
                        out.coarse, out.budgetCoarsened, out.plannedBytes / 1048576.0, resident / 1048576.0, seconds,
                        loaderConfig(0).workerThreads);
            for (int l = 0; l < 4; l++)
                if (ledger->made[l]) std::printf("ULTRATEST:   level %d: %llu blocks made, %.1f ms each\n", l,
                                                 (unsigned long long)ledger->made[l], ledger->ms[l] / double(ledger->made[l]));
            return true;
        };
        utils::LoaderStats all, budgeted;
        double seconds = 0.0;
        if (!settleWith(0, all, seconds)) return 1;
        const uint64_t budget = all.plannedBytes / 4;
        if (!settleWith(budget, budgeted, seconds)) return 1;
        if (budgeted.plannedBytes > uint64_t(0.9 * double(budget)) || budgeted.budgetCoarsened == 0 || budgeted.wanted != all.wanted) failed = true;
        std::printf("ULTRATEST: %s\n", failed ? "FAIL" : "PASS");
        return failed ? 1 : 0;
    }
}

int main(int argc, char** argv) {
    projv::ui::setCommandLine(argc, argv);
    const Options options = parse(argc, argv);
    if (options.headless) return headlessCheck(options);

    projv::Application app;
    Demo& demo = app.world.ctx().emplace<Demo>();
    demo.options = options;
    demo.setup = makeSetup(options);
    app.addSystem(projv::Stage::Startup,   "startup", startup);
    app.addSystem(projv::Stage::PreUpdate, "loading", loading);
    app.addSystem(projv::Stage::Update,    "camera",  cameraSystem);
    app.addSystem(projv::Stage::Update,    "stats",   refreshStats);
    app.addSystem(projv::Stage::Render,    "render",  render);
    app.addSystem(projv::Stage::Shutdown,  "shutdown", shutdown);
    projv::ui::dev::addPanel(app, "Ultra-res", panel);
    app.run();
    return 0;
}
