// ProjectV Ultra-Res Demo (docs/plans/scene-optimization.md, D14)
//
// A diorama at a millimetre a voxel, every block at full detail: a floating chunk of ground eight metres
// across, walled in by a ring of cliffs, with rock arches, grass blade by blade and trees leaf by leaf (diorama.h). Nothing
// is on disk: the world is one grid of 1 m blocks (1024^3 voxels at full detail) that the loader asks
// for (loadByDistance) and makes on worker threads (SceneLoader::openGenerated), each at the level it
// is drawn at -- prefiltered, not downsampled. Past the budget the farthest blocks go coarser (LoaderConfig::detailBudgetBytes); the
// voxel pool streams them to the GPU nearest first (VoxelMemory). Drawn with the gallery's fast (or film).
//
//   ./ultra_res_demo                 fly
//   ./ultra_res_demo --vram-gb 3     the voxels' budget (default: what the GPU has free, less 1 GB for the renderer)
//   ./ultra_res_demo --voxel-mm 2    the finest voxel (default 1)
//   ./ultra_res_demo --seed 11
//   ./ultra_res_demo --renderer film     the gallery's film (default: its fast -- the sun and SSAO)
//   ./ultra_res_demo --sun 140,40        the sun's azimuth and elevation, degrees (default 142.6,41.9)
//   ./ultra_res_demo --headless-check   (or ULTRA_SELFTEST=1) no window: the generator and the loader
//                                       at 4 mm voxels; prints ULTRATEST lines, exits 0 or 1
//
// Controls: W/S/A/D move, R/F up/down, Shift fast, Ctrl slow (to look at single voxels), mouse looks
// (Esc releases, click recaptures). F1: the stats. The sun: Left/Right turn it round, Up/Down raise and lower
// it (Shift: faster), T plays a day (again: stops). [ and ]: the film's contrast (default 0.9). H: the light shafts on/off. P: the probe grid's indirect light or film's own. C prints the camera's ULTRA_LOOK and the sun's --sun.
//
// ULTRA_LOOK="x,y,z,tx,ty,tz" puts the camera there; ULTRA_CAPTURE=path saves a frame once every
// block is in and uploaded (path.tga), then exits.
//
// ULTRA_RECORD=fps (with ULTRA_CAPTURE=prefix): a fixed window (ULTRA_RECORD_SIZE=WxH, 2560x1440), every frame
// 1/fps s of film's time; once every block is in and uploaded and ULTRA_RECORD_SETTLE s (2) more have passed,
// ULTRA_RECORD_SECONDS s (5) of frames saved as prefix_00000.tga, ..., then it exits. ULTRA_GLIDE=m/s moves the
// camera forward along its look while it records, the look held.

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
#include <map>
#include <string>
#include <thread>
#include <unordered_map>

#include <bgfx/bgfx.h>

#include "core/application.h"
#include "core/log.h"
#include "graphics/scene_gpu.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "graphics/voxel_pool_sizing.h"
#include "ui/dev.h"
#include "ui/ui.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_loading.h"

#include "film.h"
#include "diorama.h"
#include "sway_layer.h"

// The scans' PNGs and the models' JPEGs: stb_image from bimg's third-party folder (it builds with bgfx), this
// file its one definition; the models' glTF: cgltf (external/cgltf, the demo's own).
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"
#define CGLTF_IMPLEMENTATION
#include "models.h"

using projv::core::vec3;
using projv::core::ivec3;
namespace utils = projv::utils;

namespace {
    struct Options {
        double   vramGB = 0.0;   // 0: safeVoxelBudget
        float    voxelMm = 1.0f;
        uint32_t seed = 7;
        bool     headless = false;
        bool     benchGen = false;
        bool     swayBench = false;   // --sway-bench: the moving plants round the start, one thread, where the time goes   // --bench-gen: full-detail blocks round the start, one thread, where the time goes
        bool     film = false;   // --renderer film; else the gallery's fast
        bool     boulders = false;
        bool     lab = false;        // --sway-lab: a small square of meadow and a bush on a flat floor, to try the motion   // --boulders: the scanned models alone on a flat floor (ultra::Diorama::bouldersOnly)
        float    sunAzimuth = 142.6f, sunElevation = 41.9f;   // degrees: --sun az,el
    };

    Options parse(int argc, char** argv) {
        Options o;
        for (int i = 1; i < argc; i++) {
            const std::string a = argv[i];
            auto next = [&] { return i + 1 < argc ? argv[++i] : "0"; };
            if (a == "--vram-gb") o.vramGB = std::max(0.25, std::atof(next()));
            else if (a == "--voxel-mm") o.voxelMm = std::clamp(float(std::atof(next())), 0.1f, 500.0f);
            else if (a == "--seed") o.seed = uint32_t(std::atoi(next()));
            else if (a == "--headless-check") o.headless = true;
            else if (a == "--bench-gen") o.benchGen = true;
            else if (a == "--sway-bench") o.swayBench = true;
            else if (a == "--boulders") o.boulders = true;
            else if (a == "--sway-lab") o.lab = true;
            else if (a == "--renderer") o.film = std::string(next()) == "film";
            else if (a == "--sun") {
                float az = 0.0f, el = 0.0f;
                if (std::sscanf(next(), "%f,%f", &az, &el) == 2) { o.sunAzimuth = az; o.sunElevation = std::clamp(el, -10.0f, 90.0f); }
            }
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

    // The scanned surfaces, from the PNGs staged beside the program (assets/, tools/make_scans.py). Missing: the
    // noise does the fine relief, as before.
    std::shared_ptr<const ultra::Scans> loadScans(const std::string& folder) {
        auto scans = std::make_shared<ultra::Scans>();
        auto load = [&](const char* name, float tile, ultra::Scan& into) {
            const std::string path = folder + "/" + name;
            int w = 0, h = 0, channels = 0;
            stbi_uc* texels = stbi_load(path.c_str(), &w, &h, &channels, 2);
            if (!texels || w != h || (w & (w - 1)) != 0) {
                projv::core::warn("ultra: no scan {} (a square power of two): the noise in its place", path);
                if (texels) stbi_image_free(texels);
                return;
            }
            into = ultra::Scan::from(texels, w, tile);
            stbi_image_free(texels);
        };
        load("scan_rock.png", 0.8f, scans->rock);
        load("scan_boulder.png", 0.6f, scans->boulder);
        load("scan_soil.png", 0.5f, scans->soil);
        load("scan_moss.png", 0.2f, scans->moss);
        load("scan_bark.png", 0.12f, scans->bark);
        if (!scans->rock.ok()) return nullptr;
        projv::core::info("ultra: scanned surfaces from {}", folder);
        return scans;
    }

    Setup makeSetup(const Options& o) {
        Setup s;
        auto diorama = std::make_shared<ultra::Diorama>();
        diorama->seed = o.seed;
        diorama->bouldersOnly = o.boulders || o.lab;
        diorama->lab = o.lab;
        s.world.voxel = o.voxelMm / 1000.0f;
        diorama->scans = loadScans("assets");
        // The scanned boulders, at the lattice's spacing (4 voxels): from cache/ if made at this size before.
        for (const char* name : {"boulder_01", "namaqualand_boulder_02"}) {
            if (o.lab) break;   // the lab: plants only
            const auto start = std::chrono::steady_clock::now();
            bool made = false;
            auto model = ultra::models::solid("assets/models", name, 4.0f * s.world.voxel, "cache",
                                              std::max(1u, std::thread::hardware_concurrency()), made);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (!model) { projv::core::warn("ultra: no model {} in assets/models", name); continue; }
            projv::core::info("ultra: model {} {} in {:.0f} ms ({} surface bricks)", name, made ? "made" : "from the cache", ms,
                              model->dist.size() / 512);
            diorama->solids.push_back(std::move(model));
        }
        // The scans carry the relief below Scans::NOISE_FLOOR; the noise stops there.
        diorama->finest = std::max(2.0f * s.world.voxel, diorama->scans ? ultra::Scans::NOISE_FLOOR : 0.0f);
        diorama->build(std::max(1u, std::thread::hardware_concurrency()));
        if (diorama->river.on)
            projv::core::info("ultra: the river runs along ({:.2f}, {:.2f}) through ({:.2f}, {:.2f}), its water at {:.3f} m in the middle",
                              diorama->river.along.x, diorama->river.along.y, diorama->river.through.x, diorama->river.through.y,
                              diorama->river.level);
        if (!diorama->placed.empty())
            projv::core::info("ultra: {} scanned boulders placed (the first at {:.2f}, {:.2f}, {:.2f}, {:.2f} m across)", diorama->placed.size(),
                              diorama->placed[0].at.x, diorama->placed[0].at.y, diorama->placed[0].at.z,
                              diorama->placed[0].hi.x - diorama->placed[0].lo.x);
        s.world.diorama = diorama;
        // Every cell of the diorama's box: an empty one is made as an empty table.
        const float cell = s.world.cell();
        s.world.origin = glm::floor(diorama->low / cell) * cell;
        s.dims = glm::max(ivec3(1), ivec3(glm::ceil((diorama->high - s.world.origin) / cell)));
        for (int cz = 0; cz < s.dims.z; cz++)
            for (int cy = 0; cy < s.dims.y; cy++)
                for (int cx = 0; cx < s.dims.x; cx++) s.cells.push_back({cx, cy, cz});
        // Full detail everywhere (past the budget, the farthest blocks go coarser): the headless check's rule.
        // The window streams by distance instead (streamingBands).
        s.bands = {{1000.0f, 0}};
        return s;
    }

    // What the window loads: full detail within 1.5 blocks of the camera (to a block's nearest point), a level
    // coarser (4x the voxel: under a pixel past a few metres) everywhere else. Two coarser (16x) showed as chunks. As the camera moves, blocks it comes near are made
    // again at full detail and those it leaves go coarse; the budget still coarsens the farthest if it must.
    std::vector<utils::DetailBand> streamingBands(const Setup& s) {
        const float cell = s.world.cell();
        return {{1.5f * cell, 0}, {1000.0f, 1}};
    }

    // The threads one full-detail block is made on (ultra::makeBlock shares its regions out), and how many such
    // blocks at once: 0.48 s a block at 8 threads, 2.7 s at 1, measured with --bench-gen (AVX2). Past 8 a block
    // gains little (the P-cores are 8), so two at once. Coarse blocks are quick and stay on one.
    constexpr unsigned GEN_THREADS = 8, DETAIL_AT_ONCE = 2;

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
            ultra::Made made = ultra::makeBlock(world, cell, lod, lod == 0 ? GEN_THREADS : 1u);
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
        // A full-detail block is shared out among GEN_THREADS (makeBlock): two at a time, so the nearest arrives
        // in half a second rather than all of them in several.
        c.maxDetailReads = DETAIL_AT_ONCE;
        c.detailBudgetBytes = budget;
        return c;
    }

    // The voxels' budget the GPU has room for: what it has free now, less what the renderer's targets, bgfx's
    // staging and a resized window may still take. The pool may then fill it: a bank grows by copy, holding
    // the old one meanwhile, but only as far as the GPU's free memory allows at the time (graphics::bankGrowth),
    // so the copy needs no room of its own here. Unknown free memory: 3 GB.
    constexpr uint64_t RENDER_RESERVE = 1ull << 30;
    uint64_t safeVoxelBudget() {
        constexpr uint64_t GB = 1ull << 30;
        const bgfx::Stats* stats = bgfx::getStats();
        const int64_t freeNow = stats ? projv::graphics::gpuFreeBytes(stats->gpuMemoryMax, stats->gpuMemoryUsed) : -1;
        if (freeNow < 0) return 3 * GB;
        const uint64_t safe = std::max<uint64_t>(uint64_t(freeNow) > RENDER_RESERVE ? uint64_t(freeNow) - RENDER_RESERVE : 0, GB);
        projv::core::info("ultra: GPU memory {:.1f} GB free of {:.1f} GB, less {:.1f} GB for the renderer: voxel budget {:.1f} GB",
                          double(freeNow) / double(GB), double(stats->gpuMemoryMax) / double(GB), double(RENDER_RESERVE) / double(GB),
                          double(safe) / double(GB));
        return safe;
    }

    // ---- The program ------------------------------------------------------------------------------

    struct Camera {
        vec3  position{0.0f};
        float yaw = 0.0f, pitch = -0.15f;
        vec3 forward() const { return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)}; }
    };

    // ULTRA_RECORD: a recording's settings and where it is (see the header).
    struct Record {
        float fps = 0.0f, settle = 2.0f, seconds = 5.0f, glide = 0.0f;
        bool active = false;   // past the settle: saving frames, the camera gliding
        int settledFrames = 0, saved = 0;
    };
    Record& record() {
        static Record r = [] {
            Record r;
            if (const char* v = std::getenv("ULTRA_RECORD")) r.fps = std::clamp(float(std::atof(v)), 10.0f, 120.0f);
            if (const char* v = std::getenv("ULTRA_RECORD_SETTLE")) r.settle = std::max(0.0f, float(std::atof(v)));
            if (const char* v = std::getenv("ULTRA_RECORD_SECONDS")) r.seconds = std::max(0.1f, float(std::atof(v)));
            if (const char* v = std::getenv("ULTRA_GLIDE")) r.glide = float(std::atof(v));
            return r;
        }();
        return r;
    }

    struct Demo {
        Options options;
        Setup setup;
        std::shared_ptr<Ledger> ledger = std::make_shared<Ledger>();
        std::unique_ptr<utils::SceneLoader> loader;
        projv::ComponentHandle component = projv::INVALID_COMPONENT_HANDLE;
        // The plants, moving (sway_layer.h): on unless ULTRA_SWAY=0. Its clock runs as film's does.
        std::unique_ptr<ultra::sway::Layer> sway;
        float swayClock = 0.0f;
        float groupCell = ultra::sway::GROUP_CELL;   // N cycles it (the layer made again)
        uint64_t vram = 0;
        Camera camera;
        bool fixedLook = false;
        // The sun, degrees: azimuth round from +x towards +z, elevation above the horizon. T plays a day.
        float sunAzimuth = 0.0f, sunElevation = 0.0f;
        bool  sunCycle = false;
        vec3  prevSun{0.0f};
        vec3 sun() const {
            const float az = glm::radians(sunAzimuth), el = glm::radians(sunElevation);
            return {std::cos(el) * std::cos(az), std::sin(el), std::cos(el) * std::sin(az)};
        }
        // Drawing (film).
        film::Settings filmSettings;
        float riverFlow = 0.06f;   // the river's current, metres a second (, and . change it)
        film::SceneScale filmScene;
        bool  has = false;
        int   frame = 0;
        vec3  prevPosition{0.0f}, prevDirection{0.0f, 0.0f, 1.0f};
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
        double logAge = 0.0, worstMs = 0.0;
        int logFrames = 0;
        double stepMs[3] = {0.0, 0.0, 0.0};   // this frame's loader update, scene flush, film upload (main thread)
        std::map<std::string, double> passMs;   // ULTRA_PASS_MS: GPU ms by pass, summed over the log's second
        // Capture.
        int settledFrames = 0;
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
        if (record().fps > 0.0f) {   // a recording: one fixed size (a tiling window manager would fit it to its layout)
            int w = 2560, h = 1440;
            if (const char* v = std::getenv("ULTRA_RECORD_SIZE")) std::sscanf(v, "%dx%d", &w, &h);
            renderInstance.resizable = false;
            renderInstance.initialize(w, h, "ProjectV Ultra-Res");
        } else {
            renderInstance.initialize(1600, 900, "ProjectV Ultra-Res");
        }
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
        demo.vram = demo.options.vramGB > 0.0 ? uint64_t(demo.options.vramGB * double(1ull << 30)) : safeVoxelBudget();
        demo.options.vramGB = double(demo.vram) / double(1ull << 30);
        // A block changing level keeps drawing what it had until the new level's voxels are on the GPU (the
        // window's flush uploads them; the headless check has none, so it does not hold).
        // The loader's budget is the pool's, counted as the pool counts it (graphics::blobPoolBytes): its
        // high mark (90%) leaves the pool room for fragmentation and for a block's two levels while it changes.
        utils::LoaderConfig config = loaderConfig(demo.vram);
        config.poolBytes = [&app](int32_t pool) -> uint64_t {
            const projv::GPUData* gpu = app.world.ctx().find<projv::GPUData>();
            return gpu ? projv::graphics::blobPoolBytes(*gpu, pool) : 0;
        };
        config.holdUntilUploaded = true;
        demo.loader = std::make_unique<utils::SceneLoader>(config);
        demo.component = demo.loader->openGenerated(scene, generatedGrid(demo.setup, demo.ledger));
        if (demo.component == projv::INVALID_COMPONENT_HANDLE) std::exit(1);
        // The component starts with one entry (addComponent's white default): it becomes slot 0, the rest follow.
        utils::setMaterialColor(scene, demo.component, 0, projv::packColor(ultra::paletteColor(0)));
        for (int slot = 1; slot < ultra::FAMILIES * ultra::SHADES; slot++)
            utils::addMaterial(scene, demo.component, "", projv::packColor(ultra::paletteColor(slot)));
        // The crystals glow in their own colour (five hues, three brightnesses each), the tips most.
        for (int shade = 0; shade < ultra::SHADES; shade++) {
            const int slot = ultra::CRYSTAL * ultra::SHADES + shade;
            const uint32_t colour = projv::packColor(ultra::paletteColor(slot));
            utils::setMaterialProperties(scene, demo.component, uint8_t(slot), colour, projv::packSurfaceWord(0.8f, 0.0f, 0.0f, 1.5f),
                                         projv::packExtraWord(ultra::CRYSTAL_GLOW * (0.6f + 0.5f * float(shade % 3)), 0.0f, 0u));
        }
        // The river's water: see-through and polished almost to a mirror -- film's water (filmIsWaterMaterial), its
        // waves on the upward faces.
        for (int shade = 0; shade < ultra::SHADES; shade++) {
            const int slot = ultra::WATER * ultra::SHADES + shade;
            utils::setMaterialProperties(scene, demo.component, uint8_t(slot), projv::packColor(ultra::paletteColor(slot)),
                                         projv::packSurfaceWord(0.95f, 0.0f, 0.6f, 1.33f), projv::packExtraWord(0.0f, 0.0f, 0u));
        }
        demo.loader->setRule(utils::loadByDistance(streamingBands(demo.setup)));

        // The film's scale: its reach in metres as the island's, whatever the voxel.
        const float voxel = demo.setup.world.voxel;
        demo.filmScene.finest = voxel;
        demo.filmScene.radius = 0.5f * float(demo.setup.dims.x) * demo.setup.world.cell();
        demo.filmScene.ground = demo.setup.world.origin.y;
        demo.filmScene.height = 200.0f;
        demo.filmSettings.skyReach = 8.0f / voxel;
        demo.filmSettings.farReach = 64.0f / voxel;
        // A light a 32-voxel brick (3.2 cm at 1 mm): at film's default 4 the crystals are millions of lights.
        demo.filmSettings.emitterBrick = 32;
        // The shafts' haze builds up over metres, not 48 voxels (4.8 cm here: every surface wore its whole veil,
        // greying the shade), and at half film's strength. H turns the shafts off.
        demo.filmSettings.shaftFalloff = 3.0f;
        demo.filmSettings.shaftStrength = 0.1f;
        // The indirect light from a probe grid over the whole diorama (docs/plans/probe-lighting.md): 20 cm apart,
        // steady while flying, at any voxel size. P switches back to film's own per-pixel light.
        {
            film::ProbeVolume& probes = demo.filmSettings.probeGrid;
            probes.on = !(std::getenv("ULTRA_PROBES") && std::string(std::getenv("ULTRA_PROBES")) == "0");
            if (const char* view = std::getenv("ULTRA_VIEW")) demo.filmSettings.view = std::atoi(view);   // film's debug views
            probes.spacing = std::getenv("ULTRA_PROBE_SPACING") ? float(std::atof(std::getenv("ULTRA_PROBE_SPACING"))) : 0.2f;
            probes.origin = demo.setup.world.origin;
            const vec3 size = vec3(demo.setup.dims) * demo.setup.world.cell();
            for (int k = 0; k < 3; k++) probes.dims[k] = int(std::ceil(size[k] / probes.spacing)) + 1;
            probes.reach = 6.0f;
            if (const char* rays = std::getenv("ULTRA_PROBE_RAYS")) probes.rays = std::atoi(rays);
            if (const char* reach = std::getenv("ULTRA_PROBE_REACH")) probes.reach = float(std::atof(reach));
            if (!probes.fits()) projv::core::warn("ultra: the probe grid ({} x {} x {}) does not fit film's atlas: probes off",
                                                  probes.dims[0], probes.dims[1], probes.dims[2]);
        }
        // A softer print than film's 1.3, so the walled-in shade still reads; [ and ] change it.
        demo.filmSettings.contrast = 0.9f;

        // Inside the walls, looking across the island at the arch.
        demo.camera.position = demo.options.boulders ? vec3(0.0f, 1.1f, 3.4f) : vec3(1.9f, 0.75f, 2.1f);   // --boulders: over the grid
        if (demo.options.lab) demo.camera.position = vec3(0.0f, 0.11f, 0.33f);                            // --sway-lab: low, close
        {
            const vec3 target = demo.options.lab ? vec3(0.0f, 0.02f, 0.0f) : demo.options.boulders ? vec3(0.0f, 0.0f, 0.3f) : vec3(0.0f, 0.2f, 0.0f);
            const vec3 d = glm::normalize(target - demo.camera.position);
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

        // The scene's GPU data as the module: built now (streamed, 128 MB a frame), flushed each frame before
        // "render", released before "shutdown".
        projv::graphics::installSceneGpu(app, {.memory = projv::VoxelMemory{demo.vram, 128ull << 20}, .retireFrames = 3});
        if (demo.setup.world.plantsApart) {
            const unsigned hw = std::max(2u, std::thread::hardware_concurrency());
            const char* threads = std::getenv("ULTRA_SWAY_THREADS");
            const auto t0 = std::chrono::steady_clock::now();
            if (const char* c = std::getenv("ULTRA_GROUP_CELL")) demo.groupCell = std::max(0.004f, float(std::atof(c)));
            // Most of the machine: the drawing is what sets how often a plant moves (the main thread and the GPU's
            // feeding keep a few).
            demo.sway = std::make_unique<ultra::sway::Layer>(demo.setup.world, threads ? unsigned(std::max(1, std::atoi(threads))) : std::max(2u, hw - 6),
                                                             demo.groupCell);
            if (const char* hz = std::getenv("ULTRA_SWAY_HZ")) demo.sway->maxHz = std::max(0.0f, float(std::atof(hz)));
            if (const char* s = std::getenv("ULTRA_LEAF_SAMPLES")) ultra::sway::leafSamples = std::atoi(s);
            if (const char* c = std::getenv("ULTRA_SWAY_COARSE")) demo.sway->coarseFrom = std::max(0.0f, float(std::atof(c)));
            if (const char* c = std::getenv("ULTRA_COHERENCE")) demo.sway->wind.coherence = std::clamp(float(std::atof(c)), 0.0f, 1.0f);
            projv::core::info("ultra: the moving plants in {} groups ({:.0f} ms)", demo.sway->groupCount(),
                              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            if (const char* r = std::getenv("ULTRA_SWAY_RADIUS")) demo.sway->radius = std::max(0.0f, float(std::atof(r)));
            if (const char* w = std::getenv("ULTRA_WIND")) demo.sway->wind.strength = std::clamp(float(std::atof(w)), 0.0f, ultra::sway::MAX_STRENGTH);
            size_t moving = 0;
            for (const auto& pl : demo.setup.world.diorama->plants) moving += pl.count;
            projv::core::info("ultra: {} plants ({} prims) move with the wind within {:.1f} m, on {} threads", demo.setup.world.diorama->plants.size(),
                              moving, demo.sway->radius, threads ? std::atoi(threads) : int(std::max(2u, hw - 6)));
        }
        projv::core::info("ultra: {} x {} x {} cells of {:.2f} m ({} can hold voxels), voxel {:.1f} mm, VRAM budget {:.1f} GB, {} worker threads",
                          demo.setup.dims.x, demo.setup.dims.y, demo.setup.dims.z, demo.setup.world.cell(), demo.setup.cells.size(),
                          voxel * 1000.0f, demo.options.vramGB, loaderConfig(0).workerThreads);
    }

    // The sun: arrows move it, T plays a day -- round the sky at 6 degrees a second, rising and setting.
    void sunControls(Demo& demo, const projv::Input& input, float dt) {
        const float rate = input.down(projv::Key::LeftShift) ? 4.0f : 1.0f;
        if (input.down(projv::Key::Left))  demo.sunAzimuth -= 40.0f * rate * dt;
        if (input.down(projv::Key::Right)) demo.sunAzimuth += 40.0f * rate * dt;
        if (input.down(projv::Key::Up))    demo.sunElevation += 25.0f * rate * dt;
        if (input.down(projv::Key::Down))  demo.sunElevation -= 25.0f * rate * dt;
        if (input.pressed(projv::Key::T)) demo.sunCycle = !demo.sunCycle;
        if (input.pressed(projv::Key::P)) {
            demo.filmSettings.probeGrid.on = !demo.filmSettings.probeGrid.on;
            projv::core::info("ultra: indirect light from {}", demo.filmSettings.probeGrid.on ? "the probe grid" : "film's ReSTIR GI and DI");
        }
        if (input.pressed(projv::Key::Comma) || input.pressed(projv::Key::Period)) {   // the river's current
            const float step = input.pressed(projv::Key::Period) ? 0.02f : -0.02f;
            demo.riverFlow = std::clamp(demo.riverFlow + step, 0.0f, 0.3f);
            projv::core::info("ultra: the river's current {:.2f} m/s", demo.riverFlow);
        }
        if (const ultra::Diorama* d = demo.setup.world.diorama.get(); d && d->river.on) {
            demo.filmSettings.waterFlowX = demo.riverFlow * d->river.along.x;
            demo.filmSettings.waterFlowZ = demo.riverFlow * d->river.along.y;
        }
        // The sway's knobs (sway.h): Z/X its coherence, V the most drawings a second, N the groups' size.
        if (demo.sway && (input.pressed(projv::Key::Z) || input.pressed(projv::Key::X))) {
            float& c = demo.sway->wind.coherence;
            c = std::clamp(c + (input.pressed(projv::Key::X) ? 0.25f : -0.25f), 0.0f, 1.0f);
            projv::core::info("ultra: sway coherence {:.2f} (0: every plant on its own, 1: the gusts lean patches together)", c);
        }
        if (demo.sway && input.pressed(projv::Key::V)) {
            static const float steps[] = {0.0f, 60.0f, 30.0f, 15.0f, 8.0f, 4.0f};
            float& hz = demo.sway->maxHz;
            size_t i = 0;
            while (i < std::size(steps) && steps[i] != hz) i++;
            hz = steps[(i + 1) % std::size(steps)];
            projv::core::info("ultra: sway at most {} drawings a second", hz > 0.0f ? fmt::format("{:.0f}", hz) : std::string("as many as possible"));
        }
        if (input.pressed(projv::Key::G) && demo.sway) {   // the wind: still, a breeze, a wind, a gale
            float& s = demo.sway->wind.strength;
            s = s <= 0.0f ? 0.5f : s <= 0.5f ? 1.0f : s <= 1.0f ? 2.0f : 0.0f;
            projv::core::info("ultra: wind {:.1f}", s);
        }
        if (input.pressed(projv::Key::H)) {
            demo.filmSettings.shafts = !demo.filmSettings.shafts;
            projv::core::info("ultra: light shafts {}", demo.filmSettings.shafts ? "on" : "off");
        }
        if (input.pressed(projv::Key::LeftBracket) || input.pressed(projv::Key::RightBracket)) {
            const float step = input.pressed(projv::Key::RightBracket) ? 0.1f : -0.1f;
            demo.filmSettings.contrast = std::clamp(demo.filmSettings.contrast + step, 0.3f, 2.0f);
            projv::core::info("ultra: contrast {:.1f}", demo.filmSettings.contrast);
        }
        if (demo.sunCycle) {
            demo.sunAzimuth += 6.0f * dt;
            demo.sunElevation = 8.0f + 52.0f * std::sin(glm::radians(demo.sunAzimuth - 90.0f));
        }
        demo.sunAzimuth = std::fmod(demo.sunAzimuth + 360.0f, 360.0f);
        demo.sunElevation = std::clamp(demo.sunElevation, -10.0f, 90.0f);
    }

    void cameraSystem(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        const auto& input = app.world.ctx().get<projv::Input>();
        sunControls(demo, input, app.time().unscaledDelta);
        // ULTRA_FLY=speed: the camera circles the basin 2.5 m out at that speed (m/s), looking ahead -- streaming
        // without hands on the keys, for measuring.
        if (const char* fly = std::getenv("ULTRA_FLY")) {
            static float angle = 0.0f;
            angle += float(std::atof(fly)) / 2.5f * app.time().unscaledDelta;
            demo.camera.position = vec3(2.5f * std::cos(angle), 0.8f, 2.5f * std::sin(angle));
            demo.camera.yaw = angle + 1.5708f;
            demo.camera.pitch = -0.1f;
            return;
        }
        if (const Record& r = record(); r.saved > 0 && r.glide != 0.0f)   // ULTRA_GLIDE: forward along the look from frame 1
            demo.camera.position += demo.camera.forward() * (r.glide / r.fps);
        if (demo.fixedLook) return;
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        Camera& camera = demo.camera;
        if (input.cursorCaptured && input.pressed(projv::Key::Escape)) projv::graphics::setCursorCaptured(app, renderInstance, false);
        else if (!input.cursorCaptured && input.pressed(projv::MouseButton::Left)) projv::graphics::setCursorCaptured(app, renderInstance, true);
        if (input.cursorCaptured) {
            camera.yaw += input.cursorDelta.x * 0.0025f;
            camera.pitch = std::clamp(camera.pitch - input.cursorDelta.y * 0.0025f, -1.55f, 1.55f);
        }
        // Slow by default, for the scale: the island is a few metres across, and crossing it in two seconds made it
        // read as a toy. Shift for the long way round, Ctrl to look at single voxels.
        float speed = 0.35f;
        if (input.down(projv::Key::LeftShift)) speed = 2.5f;
        if (input.down(projv::Key::LeftControl)) speed = 0.04f;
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
            projv::core::info("ultra: ULTRA_LOOK={:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f} --sun {:.1f},{:.1f}", camera.position.x, camera.position.y,
                              camera.position.z, to.x, to.y, to.z, demo.sunAzimuth, demo.sunElevation);
        }
    }

    // The moving plants: last round in, the next out (sway_layer.h). After the loader: its blocks say where.
    void sway(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        if (!demo.sway) return;
        {   // Left click (the cursor caught): blow, from just ahead of the eye along the look.
            const auto& input = app.world.ctx().get<projv::Input>();
            ultra::sway::Blow& b = demo.sway->wind.blow;
            b.from = demo.camera.position + demo.camera.forward() * 0.04f;
            b.dir = demo.camera.forward();
            b.set(input.cursorCaptured && input.down(projv::MouseButton::Left), demo.swayClock);
        }
        if (app.world.ctx().get<projv::Input>().pressed(projv::Key::N)) {   // the groups' size: 25.6 cm, 6.4 cm, 1.6 cm (about a plant each)
            auto& scene = app.world.ctx().get<projv::Scene>();
            demo.groupCell = demo.groupCell > 0.1f ? 0.064f : demo.groupCell > 0.03f ? 0.016f : ultra::sway::GROUP_CELL;
            const ultra::sway::Wind wind = demo.sway->wind;
            const float hz = demo.sway->maxHz, radius = demo.sway->radius;
            demo.sway->release(scene);
            const unsigned hw = std::max(2u, std::thread::hardware_concurrency());
            demo.sway = std::make_unique<ultra::sway::Layer>(demo.setup.world, std::max(2u, hw - 6), demo.groupCell);
            demo.sway->wind = wind;
            demo.sway->maxHz = hz;
            demo.sway->radius = radius;
            projv::core::info("ultra: sway groups {:.1f} cm across: {} groups", demo.groupCell * 100.0f, demo.sway->groupCount());
        }
        demo.swayClock += record().fps > 0.0f ? 1.0f / record().fps : app.time().unscaledDelta;
        demo.sway->update(app.world.ctx().get<projv::Scene>(), demo.loader->blocks(), demo.component, demo.camera.position, demo.swayClock);
    }

    void loading(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        demo.loader->setViewers({{demo.camera.position, 0}});
        const auto t0 = std::chrono::steady_clock::now();
        demo.loader->update(app.world.ctx().get<projv::Scene>());
        demo.stepMs[0] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }

    // How long "scene gpu" (the flush) took last frame, in ms.
    double sceneGpuMs(const projv::Application& app) {
        const auto names = app.systemNames(projv::Stage::Render);
        const auto seconds = app.systemSeconds(projv::Stage::Render);
        for (size_t i = 0; i < names.size() && i < seconds.size(); i++)
            if (names[i] == "scene gpu") return seconds[i] * 1000.0;
        return 0.0;
    }

    // Uploads nearest the camera first: before "scene gpu" flushes.
    void focus(projv::Application& app) {
        if (auto* gpu = app.world.ctx().find<projv::GPUData>())
            projv::graphics::setVoxelStreamingFocus(*gpu, app.world.ctx().get<Demo>().camera.position);
    }

    void render(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        auto& gpu = app.world.ctx().get<projv::GPUData>();
        const auto t1 = std::chrono::steady_clock::now();
        demo.stepMs[1] = sceneGpuMs(app);   // last frame's flush: "scene gpu" ran before this system

        const auto renderer = renderInstance.getActiveRenderer();
        const vec3 position = demo.camera.position, direction = demo.camera.forward();
        if (!demo.has) {
            demo.prevPosition = position;
            demo.prevDirection = direction;
        }
        const auto now = std::chrono::steady_clock::now();
        const float seconds = std::chrono::duration<float>(now - demo.last).count();
        demo.last = now;
        const vec3 sun = demo.sun();
        const bool sunMoved = demo.has && glm::length(sun - demo.prevSun) > 1e-6f;
        demo.prevSun = sun;
        const bool moved = glm::length(position - demo.prevPosition) > 1e-5f || glm::length(direction - demo.prevDirection) > 1e-6f;
        // Only the first frame starts the histories over. Blocks arrive all the time while flying (streaming by
        // distance), and restarting film's sky, GI, emitter and image histories on each one made the light
        // boil; where a block's surface changes, each pass's reprojection rejects its old history per pixel.
        const bool fresh = !demo.has;
        if (demo.options.film) {
            film::Frame f;
            f.position = position;
            f.direction = direction;
            f.sunDirection = sun;
            f.sunMoved = sunMoved;
            f.moved = moved;
            f.first = fresh;
            f.count = demo.frame;
            f.window = renderInstance.getWindowResolution();
            f.seconds = record().fps > 0.0f ? 1.0f / record().fps : seconds;   // a recording: film's time by the frame
            film::upload(renderer, f, demo.filmScene, demo.filmSettings, &app.world);
            demo.stepMs[2] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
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
            setUniformToValue(renderer, "frameCount", projv::core::vec4(float(demo.frame), moved || sunMoved ? 1.0f : 0.0f, 0.0f, 0.0f));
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
        if (demo.frame > 30 && ms > 50.0)
            projv::core::info("ultra: slow frame {:.0f} ms: loader {:.1f}, scene flush {:.1f}, film upload {:.1f} (main thread)", ms,
                              demo.stepMs[0], demo.stepMs[1], demo.stepMs[2]);
        demo.logAge += seconds;
        demo.logFrames++;
        if (std::getenv("ULTRA_PASS_MS")) {
            static bool profiling = false;
            if (!profiling) { bgfx::setDebug(BGFX_DEBUG_PROFILER); profiling = true; }
            if (const bgfx::Stats* gs = bgfx::getStats(); gs && gs->gpuTimerFreq > 0)
                for (uint16_t v = 0; v < gs->numViews; v++)
                    demo.passMs[gs->viewStats[v].name] += double(gs->viewStats[v].gpuTimeEnd - gs->viewStats[v].gpuTimeBegin) * 1000.0 / double(gs->gpuTimerFreq);
        }
        if (demo.logAge >= 1.0) {
            const utils::LoaderStats s = demo.loader->stats();
            projv::core::info("ultra: frame {} mean {:.1f} ms worst {:.1f} ms; {} blocks drawn ({} coarse, {} coarser than asked: the budget), {} making, "
                              "{} to upload, {:.0f} MB planned, {} wanted of {}", demo.frame, 1000.0 * demo.logAge / std::max(demo.logFrames, 1), demo.worstMs, s.loaded + s.coarse, s.coarse, s.budgetCoarsened,
                              s.pendingReads, gpu.pendingBlobs, s.plannedBytes / 1048576.0, s.wanted, s.blocks);
            if (demo.sway) {
                const auto& w = demo.sway->stats();
                projv::core::info("ultra: sway: {} groups drawn of {} wanted ({} chunks), {} moving, each drawn again {:.1f} times a second, "
                                  "{:.0f} ms old when in; {:.0f} groups a second, {:.1f} Mvox/s, {:.0f} MB/s",
                                  w.shown, w.wanted, w.chunks, w.moving, w.movingRate, w.meanAgeMs, w.updatesPerSecond, w.voxelsPerSecond / 1e6,
                                  w.bytesPerSecond / 1048576.0);
            }
            if (std::getenv("ULTRA_LEVELS")) {
                const auto& p = demo.pool;
                std::string row;
                for (int l = 0; l < 5; l++)
                    row += fmt::format(" L{}: {} blocks {:.0f} MB {:.0f} Mvox;", l, demo.levels[l].blocks, demo.levels[l].bytes / 1048576.0, demo.levels[l].voxels / 1e6);
                projv::core::info("ultra levels:{} pool reserved {:.0f}+{:.0f} MB allocated {:.0f}+{:.0f} MB", row, p.reservedBytes[0] / 1048576.0,
                                  p.reservedBytes[1] / 1048576.0, p.allocatedBytes[0] / 1048576.0, p.allocatedBytes[1] / 1048576.0);
            }
            if (!demo.passMs.empty()) {
                std::vector<std::pair<double, std::string>> byCost;
                for (const auto& [name, total] : demo.passMs) byCost.emplace_back(total / std::max(demo.logFrames, 1), name);
                std::sort(byCost.rbegin(), byCost.rend());
                std::string line;
                for (size_t i = 0; i < std::min<size_t>(byCost.size(), 8); i++) line += fmt::format(" {} {:.2f}", byCost[i].second, byCost[i].first);
                projv::core::info("ultra: GPU ms by pass:{}", line);
                demo.passMs.clear();
            }
            demo.logAge = 0.0;
            demo.logFrames = 0;
            demo.worstMs = 0.0;
        }
        const char* limit = std::getenv("ULTRA_MAX_FRAME_MS");
        if (demo.frame > 2 && ms > (limit ? std::atof(limit) : 3000.0)) {
            projv::core::error("ultra: a frame took {:.0f} ms; stopping", ms);
            app.closeRequested = true;
        }

        // ULTRA_CAPTURE: once nothing is loading or waiting to upload, a second more, then the frame.
        if (const char* capture = std::getenv("ULTRA_CAPTURE"); capture && record().fps > 0.0f) {
            Record& r = record();
            const utils::LoaderStats s = demo.loader->stats();
            const bool settled = s.pendingReads == 0 && gpu.pendingBlobs == 0 && demo.frame > 30;
            if (!r.active) {
                r.settledFrames = settled ? r.settledFrames + 1 : 0;
                if (float(r.settledFrames) >= r.settle * r.fps) r.active = true;   // saving from the next frame
            } else if (float(r.saved) < r.seconds * r.fps) {
                bgfx::requestScreenShot(BGFX_INVALID_HANDLE, fmt::format("{}_{:05d}", capture, r.saved++).c_str());
            } else if (++r.saved > int(r.seconds * r.fps) + 4) {   // a few frames for the last screenshots
                app.closeRequested = true;
            }
        } else if (const char* capture = std::getenv("ULTRA_CAPTURE")) {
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
                    double(demo.loader ? demo.vram : 0) * mb, s.budgetCoarsened, s.pendingReads);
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
        demo.sway.reset();
        demo.loader.reset();   // its workers first: they write the ledger (the GPU data went before "shutdown")
    }

    // ---- --sway-bench --------------------------------------------------------------------------------

    // The moving tiles round the start camera (within ULTRA_SWAY_RADIUS, 1 m) built once on this thread, moved: where
    // the time goes, by plant kind and by phase (ultra::sway::Profile).
    int swayBench(Options o) {
        namespace sway = ultra::sway;
        if (const char* s = std::getenv("ULTRA_LEAF_SAMPLES")) sway::leafSamples = std::atoi(s);
        const uint32_t benchLod = std::getenv("ULTRA_SWAY_LOD") ? uint32_t(std::atoi(std::getenv("ULTRA_SWAY_LOD"))) : 0u;
        Setup setup = makeSetup(o);
        const ultra::World& world = setup.world;
        const ultra::Diorama& d = *world.diorama;
        const vec3 start(1.9f, 0.75f, 2.1f);
        const float radius = std::getenv("ULTRA_SWAY_RADIUS") ? float(std::atof(std::getenv("ULTRA_SWAY_RADIUS"))) : 1.5f;
        auto t0 = std::chrono::steady_clock::now();
        const std::vector<sway::Group> groups = sway::makeGroups(world);
        const double groupMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        size_t stillPrims = 0;
        for (uint32_t p : d.primPlant) stillPrims += p == ultra::Diorama::NO_PLANT;
        sway::Wind wind;
        wind.voxel = world.voxel;
        sway::Profile prof;
        size_t closeGroups = 0, chunks = 0, filled = 0;
        uint64_t maskBytes = 0, leafBytes = 0, materialBytes = 0, blockEntries = 0, partial = 0;
        uint64_t voxels = 0, bytes = 0;
        std::vector<double> ms;
        double firstMs = 0.0;
        struct Slow { double ms; size_t prims, chunks; uint64_t voxels; bool tree; float reach, thickest; };
        std::vector<Slow> slow;
        std::vector<const sway::Group*> nearGroups;
        for (const sway::Group& g : groups)
            if (glm::length(g.centre - start) < radius) nearGroups.push_back(&g);
        std::vector<sway::LeafCache> caches(nearGroups.size());
        for (size_t gi = 0; gi < nearGroups.size(); gi++) {
            const sway::Group& g = *nearGroups[gi];
            closeGroups++;
            chunks += g.chunkCount();
            uint64_t v = 0;
            sway::LeafCache& cache = caches[gi];
            t0 = std::chrono::steady_clock::now();
            sway::buildGroup(world, g, wind, 1.1f, false, &cache, &v, nullptr, benchLod);   // the first: its leaves drawn once, for the cache
            firstMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            t0 = std::chrono::steady_clock::now();
            const auto tables = sway::buildGroup(world, g, wind, 1.3f, false, &cache, &v, &prof, benchLod);
            ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            voxels += v;
            {
                float reach = 0.0f, thickest = 0.0f;
                for (uint32_t i : g.prims) {
                    reach = std::max(reach, d.plants[d.primPlant[i]].reach);
                    if (d.prims[i].kind == ultra::Prim::CAPSULE) thickest = std::max({thickest, d.prims[i].ra, d.prims[i].rb});
                }
                slow.push_back({ms.back(), g.prims.size(), g.chunkCount(), v, g.tree, reach, thickest});
            }
            for (const auto& t : tables) {
                bytes += t.texels.size() * 4 + t.materials.size();
                filled += !t.texels.empty();
                if (t.texels.empty()) continue;
                maskBytes += uint64_t(t.leafStart) * 16;
                leafBytes += (t.texels.size() / 4 - t.leafStart) * 16;   // texels.size() counts words, four a texel
                materialBytes += t.materials.size();
                const projv::utils::TileLayout l = projv::utils::tileTableLayout(t);
                blockEntries += l.blockCount;
                partial += t.partialBricks;
            }
        }
        double total = 0.0;
        for (double m : ms) total += m;
        std::sort(ms.begin(), ms.end());
        std::printf("SWAYBENCH: %zu groups (made in %.0f ms; %zu prims stay in the blocks); %zu within %.2f m of the start: %zu chunks (%zu hold voxels), "
                    "%.1f M voxels, %.1f MB\n", groups.size(), groupMs, stillPrims, closeGroups, radius, chunks, filled, voxels / 1e6, bytes / 1048576.0);
        std::printf("SWAYBENCH: all of them once %.0f ms on one thread (the first time, the leaves cached: %.0f ms); a group: median %.1f ms, slowest %.1f ms\n", total, firstMs,
                    ms.empty() ? 0.0 : ms[ms.size() / 2], ms.empty() ? 0.0 : ms.back());
        std::printf("SWAYBENCH: bytes: masks and starts %.1f MB (%.0f K block entries), leaves %.1f MB (%.0f K partial bricks), materials %.1f MB\n",
                    maskBytes / 1048576.0, blockEntries / 1e3, leafBytes / 1048576.0, partial / 1e3, materialBytes / 1048576.0);
        std::printf("SWAYBENCH: phases: move %.0f ms, bin %.0f ms, encode %.0f ms\n", prof.moveMs, prof.binMs, prof.encodeMs);
        std::sort(slow.begin(), slow.end(), [](const Slow& a, const Slow& b) { return a.ms > b.ms; });
        for (size_t i = 0; i < std::min<size_t>(8, slow.size()); i++)
            std::printf("SWAYBENCH:   slow: %s %.1f ms, %zu prims, %zu chunks, %.2f M voxels, reach %.2f m, thickest capsule %.1f mm\n",
                        slow[i].tree ? "tree" : "herbs", slow[i].ms, slow[i].prims, slow[i].chunks, slow[i].voxels / 1e6, slow[i].reach,
                        slow[i].thickest * 1000.0f);
        const char* names[3] = {"herb", "vine", "tree"};
        for (int k = 0; k < 3; k++)
            std::printf("SWAYBENCH: %-4s %8.0f stamps %8.0f ms %7.1f M voxels\n", names[k], prof.stamps[k], prof.stampMs[k], prof.voxels[k] / 1e6);
        // The same groups on many threads, as the layer draws them: how near to the one thread's rate times the threads.
        const unsigned hw = std::max(2u, std::thread::hardware_concurrency());
        for (unsigned threads : {1u, 8u, 16u, std::max(2u, hw - 6)}) {
            constexpr int ROUNDS = 3;
            std::atomic<size_t> next{0};
            const size_t jobs = nearGroups.size() * ROUNDS;
            const auto p0 = std::chrono::steady_clock::now();
            std::vector<std::thread> pool;
            std::vector<std::mutex> locks(nearGroups.size());   // a group's cache is one worker's at a time, as in the layer
            for (unsigned k = 0; k < threads; k++)
                pool.emplace_back([&] {
                    for (size_t j; (j = next++) < jobs;) {
                        const size_t gi = j % nearGroups.size();
                        std::lock_guard lock(locks[gi]);
                        sway::buildGroup(world, *nearGroups[gi], wind, 1.5f + 0.1f * float(j / nearGroups.size()), false, &caches[gi], nullptr,
                                         nullptr, benchLod);
                    }
                });
            for (std::thread& t : pool) t.join();
            const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - p0).count();
            std::printf("SWAYBENCH: %2u threads: %.0f groups a second (%.1f each), each group %.1f times a second\n", threads,
                        double(jobs) / wall, double(jobs) / wall / threads, double(ROUNDS) / wall);
        }
        return 0;
    }

    // ---- --bench-gen ---------------------------------------------------------------------------------

    // The full-detail blocks of the 3 x 2 x 3 cells round the start camera, made one at a time on this thread,
    // the time by phase (ultra::GenProfile). What the loader's workers pay a block near the viewer.
    int benchGen(Options o) {
        const Setup setup = makeSetup(o);
        const float cell = setup.world.cell();
        const vec3 start(1.9f, 0.75f, 2.1f);
        const ivec3 at = ivec3(glm::floor((start - setup.world.origin) / cell));
        {   // What one density costs, and its parts, at points near the start's surface.
            const ultra::Diorama& d = *setup.world.diorama;
            const float shortest = 16.0f * setup.world.voxel;
            std::vector<vec3> pts;
            ultra::Rng g{7u};
            for (int i = 0; i < 400000; i++) pts.push_back(start + vec3(g.range(-1.f, 1.f), g.range(-1.f, 0.2f), g.range(-1.f, 1.f)));
            auto time = [&](const char* name, auto&& f) {
                volatile float sink = 0.0f;
                const auto t0 = std::chrono::steady_clock::now();
                for (const vec3& p : pts) sink = sink + f(p);
                const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / pts.size();
                std::printf("BENCHGEN: %s %.0f ns\n", name, ns);
            };
            time("density", [&](vec3 p) { return d.density(p, shortest); });
            time("shapes", [&](vec3 p) { return d.shapes(p); });
            time("noise", [&](vec3 p) { return d.noise(p, shortest); });
            time("warp", [&](vec3 p) { return d.warp(p).x; });
            time("perlin", [&](vec3 p) { return ultra::perlin(p.x * 37.0f, p.y * 37.0f, p.z * 37.0f, 5u); });
        }
        // ULTRA_GEN_THREADS: the threads a block is shared out among (1: the phases are timed too).
        const unsigned threads = std::getenv("ULTRA_GEN_THREADS") ? unsigned(std::max(1, std::atoi(std::getenv("ULTRA_GEN_THREADS")))) : 1u;
        {   // The eight-wide density against the scalar one, bit for bit, at random points over the island.
            const ultra::Diorama& d = *setup.world.diorama;
            uint32_t state = 12345u;
            auto unit = [&] { state = state * 1664525u + 1013904223u; return float(state >> 8) / 16777216.0f; };
            uint64_t points = 0, differ = 0;
            float worst = 0.0f;
            for (int shortest = 0; shortest < 3; shortest++) {
                const float wave = shortest == 0 ? 0.0f : (shortest == 1 ? 0.004f : 0.016f);
                for (int i = 0; i < 125000; i++) {
                    vec3 p[8];
                    float wide[8];
                    for (vec3& q : p) q = d.low + (d.high - d.low) * vec3(unit(), unit(), unit());
                    d.densities(p, 8, wide, wave);
                    for (int k = 0; k < 8; k++) {
                        const float one = d.density(p[k], wave);
                        points++;
                        if (std::memcmp(&one, &wide[k], 4) != 0) { differ++; worst = std::max(worst, std::abs(one - wide[k])); }
                    }
                }
            }
            std::printf("BENCHGEN: simd %s: %llu points, %llu differ (worst %g)\n", ultra::useSimd() ? "on" : "off",
                        (unsigned long long)points, (unsigned long long)differ, worst);
            const int timed = 2000000;
            std::vector<vec3> ps(static_cast<size_t>(timed));
            for (vec3& q : ps) q = d.low + (d.high - d.low) * vec3(unit(), unit(), unit());
            float sink = 0.0f;
            auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < timed; i++) sink += d.density(ps[size_t(i)], 0.004f);
            auto t1 = std::chrono::steady_clock::now();
            for (int i = 0; i < timed; i += 8) { float o[8]; d.densities(&ps[size_t(i)], 8, o, 0.004f); sink += o[0] + o[7]; }
            auto t2 = std::chrono::steady_clock::now();
            std::printf("BENCHGEN: density one at a time %.0f ns, eight at a time %.0f ns a point (%g)\n",
                        std::chrono::duration<double, std::nano>(t1 - t0).count() / timed,
                        std::chrono::duration<double, std::nano>(t2 - t1).count() / timed, sink * 0.0f);
            if (std::getenv("ULTRA_SIMD_CHECK_ONLY")) return 0;
        }
        if (const char* dump = std::getenv("ULTRA_MODEL_SLICE")) {   // each model's field across x at its middle
            const ultra::Diorama& d = *setup.world.diorama;
            for (size_t i = 0; i < d.solids.size(); i++) {
                const ultra::SolidModel& m = *d.solids[i];
                const ivec3 n = m.bricks * 8;
                const std::string path = std::string(dump) + "_" + std::to_string(i) + ".ppm";
                if (FILE* out = std::fopen(path.c_str(), "wb")) {
                    std::fprintf(out, "P6 %d %d 255\n", n.z, n.y);
                    for (int y = n.y - 1; y >= 0; y--)
                        for (int z = 0; z < n.z; z++) {
                            const float v = m.at(ivec3(n.x / 2, y, z));
                            const int32_t k = m.brickOf[m.brickIndex(ivec3(n.x / 2, y, z) >> 3)];
                            // inside white, outside black, the band grey by its value; red: an INSIDE brick, blue: OUTSIDE
                            uint8_t g = uint8_t(std::clamp(128.0f + 127.0f * v / (4.0f * m.band), 0.0f, 255.0f));
                            uint8_t px[3] = {g, g, g};
                            if (k == ultra::SolidModel::INSIDE) px[0] = 255;
                            if (k == ultra::SolidModel::OUTSIDE) px[2] = std::max<uint8_t>(px[2], 90);
                            std::fwrite(px, 1, 3, out);
                        }
                    std::fclose(out);
                }
            }
            return 0;
        }
        if (std::getenv("ULTRA_RIVER_PROFILE")) {   // the ground's height across the river, at points along it
            const ultra::Diorama& d = *setup.world.diorama;
            const auto& rv = d.river;
            for (float u : {-2.0f, -1.0f, 0.0f, 1.0f, 2.0f}) {
                const float off = rv.a1 * std::sin(rv.k1 * u + rv.p1) + rv.a2 * std::sin(rv.k2 * u + rv.p2);
                const glm::vec2 c = rv.through + rv.along * u + rv.across * off;
                std::printf("RIVER: u %.1f at (%.2f, %.2f) r %.2f, water %.3f; ground across (cm from the middle: height):", u, c.x, c.y,
                            glm::length(c), d.riverLevel(u));
                for (float x = -0.6f; x <= 0.61f; x += 0.1f) {
                    const glm::vec2 q = c + rv.across * x;
                    float y = 2.0f;
                    while (y > -1.5f && d.density(vec3(q.x, y, q.y), 0.016f) <= 0.0f) y -= 0.005f;
                    std::printf(" %+.0f:%.3f", x * 100.0f, y);
                }
                std::printf("\n");
            }
            return 0;
        }
        if (std::getenv("ULTRA_STRAY")) {   // --boulders: solid voxels a model says are well outside it, and why
            const ultra::Diorama& d = *setup.world.diorama;
            const float vox = setup.world.voxel;
            // Every block at the floor's height over the grid of models (ULTRA_STRAY=all), or each model's own.
            std::vector<std::pair<ivec3, size_t>> blocks;
            if (std::string(std::getenv("ULTRA_STRAY")) == "all") {
                const int fy = int(std::floor((0.004f - setup.world.origin.y) / cell));
                for (int bz = 0; bz < setup.dims.z; bz++)
                    for (int bx = 0; bx < setup.dims.x; bx++) {
                        const vec3 mid = setup.world.origin + (vec3(bx, fy, bz) + vec3(0.5f)) * cell;
                        ivec3 only(-1);   // ULTRA_STRAY_BLOCK=x,y,z: that block alone
                        if (const char* o = std::getenv("ULTRA_STRAY_BLOCK")) std::sscanf(o, "%d,%d,%d", &only.x, &only.y, &only.z);
                        if (only.x >= 0 ? ivec3(bx, fy, bz) == only : (std::abs(mid.x) < 2.8f && std::abs(mid.z) < 2.8f))
                            blocks.push_back({ivec3(bx, fy, bz), 0});
                    }
            } else
                for (size_t i = 0; i < std::min<size_t>(d.placed.size(), 8); i++)
                    blocks.push_back({ivec3(glm::floor((0.5f * (d.placed[i].lo + d.placed[i].hi) - setup.world.origin) / cell)), i});
            for (const auto& [c, i] : blocks) {
                const ultra::ModelInstance& inst = d.placed[i];
                const ultra::Made made = ultra::makeBlock(setup.world, c, 0, 8u);
                const int res = int(made.data.tiles.resolution);
                const vec3 corner = setup.world.origin + vec3(c) * cell;
                uint64_t solid = 0, stray = 0;
                int shown = 0;
                for (int z = 0; z < res; z += 1)
                    for (int y = 0; y < res; y++)
                        for (int x = 0; x < res; x++) {
                            const vec3 p = corner + (vec3(x, y, z) + vec3(0.5f)) * vox;
                            if (p.y < 0.008f) continue;   // the floor and its soil relief
                            if (!projv::utils::tileTableVoxel(made.data.tiles, ivec3(x, y, z))) continue;
                            solid++;
                            const float m = d.modelsAt(p);
                            if (m > -(0.004f + 3.0f * vox)) continue;   // the model, its relief, a voxel or two
                            stray++;
                            if (shown < 6) {
                                shown++;
                                // Model space: which brick, its kind, the cell's stored value and steps.
                                const ultra::SolidModel& sm = *inst.model;
                                const vec3 local = inst.toModel * (p - inst.at);
                                const ivec3 cl = ivec3(glm::floor((local - sm.origin) / sm.cell));
                                const ivec3 b = cl >> 3;
                                int kind = -9, q = 0, st = -1;
                                if (glm::all(glm::greaterThanEqual(cl, ivec3(0))) && glm::all(glm::lessThan(b, sm.bricks))) {
                                    kind = sm.brickOf[sm.brickIndex(b)];
                                    if (kind >= 0) {
                                        const ivec3 l = cl & 7;
                                        q = sm.dist[size_t(kind) * 512 + size_t(l.x + 8 * (l.y + 8 * l.z))];
                                        st = sm.steps[size_t(kind) * 512 + size_t(l.x + 8 * (l.y + 8 * l.z))];
                                    } else st = sm.brickSteps[sm.brickIndex(b)];
                                }
                                std::printf("STRAY: model %zu at %.4f %.4f %.4f: model density %.4f, at() %.4f; cell %d %d %d brick kind %d q %d steps %d\n",
                                            i, p.x, p.y, p.z, m, sm.at(cl), cl.x, cl.y, cl.z, kind, q, st);
                            }
                        }
                std::printf("STRAY: model %zu (block %d,%d,%d): %llu solid above the floor, %llu well outside the model\n", i, c.x, c.y, c.z,
                            (unsigned long long)solid, (unsigned long long)stray);
            }
            return 0;
        }
        if (std::getenv("ULTRA_LOD_CHECK")) {   // a coarse level made against full detail downsampled to it
            // ULTRA_LOD_MODELS=1: the blocks holding the first scanned models instead of those round the start.
            std::vector<ivec3> cells;
            if (std::getenv("ULTRA_LOD_MODELS")) {
                const ultra::Diorama& d = *setup.world.diorama;
                for (size_t i = 0; i < d.placed.size() && cells.size() < 4; i++) {
                    const ivec3 c = ivec3(glm::floor((0.5f * (d.placed[i].lo + d.placed[i].hi) - setup.world.origin) / cell));
                    if (std::find(cells.begin(), cells.end(), c) == cells.end()) cells.push_back(c);
                }
            } else
                for (int z = -1; z <= 1; z++)
                    for (int y = -1; y <= 0; y++)
                        for (int x = -1; x <= 1; x++) cells.push_back(at + ivec3(x, y, z));
            for (uint32_t lod = 1; lod <= 2; lod++) {
                uint64_t full = 0, coarse = 0, both = 0;
                double roughMs = 0.0;
                for (size_t n = 0; n < cells.size(); n++) {
                            const ivec3 c = cells[n];
                            const int x = c.x - at.x, y = c.y - at.y, z = c.z - at.z;
                            if (glm::any(glm::lessThan(c, ivec3(0))) || glm::any(glm::greaterThanEqual(c, setup.dims))) continue;
                            const ultra::Made fine = ultra::makeBlock(setup.world, c, 0, 8u);
                            const auto r0 = std::chrono::steady_clock::now();
                            const ultra::Made rough = ultra::makeBlock(setup.world, c, uint8_t(lod), 1u);
                            roughMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count();
                            const projv::utils::TileTable down = projv::utils::downsampleTileTable(fine.data.tiles, lod);
                            const int res = int(rough.data.tiles.resolution);
                            uint64_t f = 0, r = 0, b = 0;
                            for (int vz = 0; vz < res; vz++)
                                for (int vy = 0; vy < res; vy++)
                                    for (int vx = 0; vx < res; vx++) {
                                        const bool a = projv::utils::tileTableVoxel(down, ivec3(vx, vy, vz));
                                        const bool q = projv::utils::tileTableVoxel(rough.data.tiles, ivec3(vx, vy, vz));
                                        f += a; r += q; b += a && q;
                                    }
                            if (const char* dump = std::getenv("ULTRA_LOD_SLICE"); dump && lod == 1 && n == 0 && std::getenv("ULTRA_LOD_MODELS")) {
                                // Full detail across x through the first model's centre: white solid.
                                const int fres = int(fine.data.tiles.resolution);
                                const float vx = (0.5f * (setup.world.diorama->placed[0].lo.x + setup.world.diorama->placed[0].hi.x) - setup.world.origin.x) / setup.world.voxel - float(c.x * fres);
                                const int sx = std::clamp(int(vx), 0, fres - 1);
                                if (FILE* out = std::fopen((std::string(dump) + "_full.pgm").c_str(), "wb")) {
                                    std::fprintf(out, "P5 %d %d 255\n", fres, fres);
                                    for (int vy = fres - 1; vy >= 0; vy--)
                                        for (int vz = 0; vz < fres; vz++) {
                                            const uint8_t px = projv::utils::tileTableVoxel(fine.data.tiles, ivec3(sx, vy, vz)) ? 230 : 20;
                                            std::fwrite(&px, 1, 1, out);
                                        }
                                    std::fclose(out);
                                }
                            }
                            if (const char* dump = std::getenv("ULTRA_LOD_SLICE"); dump && (std::getenv("ULTRA_LOD_MODELS") ? n == 0 : (x == 1 && y == 0 && z == -1))) {
                                // A slice across x at the middle: grey both, blue only downsampled, red only made coarse.
                                const std::string path = std::string(dump) + "_l" + std::to_string(lod) + ".ppm";
                                if (FILE* out = std::fopen(path.c_str(), "wb")) {
                                    std::fprintf(out, "P6 %d %d 255\n", res, res);
                                    for (int vy = res - 1; vy >= 0; vy--)
                                        for (int vz = 0; vz < res; vz++) {
                                            const bool a = projv::utils::tileTableVoxel(down, ivec3(res / 2, vy, vz));
                                            const bool q = projv::utils::tileTableVoxel(rough.data.tiles, ivec3(res / 2, vy, vz));
                                            const uint8_t px[3] = {uint8_t(a && q ? 128 : q ? 230 : 20), uint8_t(a && q ? 128 : 20),
                                                                   uint8_t(a && q ? 128 : a ? 230 : 20)};
                                            std::fwrite(px, 1, 3, out);
                                        }
                                    std::fclose(out);
                                }
                            }
                            uint64_t lone = 0;   // made coarse, with no solid face neighbour: specks floating in the air
                            for (int vz = 1; vz < res - 1; vz++)
                                for (int vy = 1; vy < res - 1; vy++)
                                    for (int vx = 1; vx < res - 1; vx++) {
                                        const ivec3 v(vx, vy, vz);
                                        if (!projv::utils::tileTableVoxel(rough.data.tiles, v)) continue;
                                        bool alone = true;
                                        for (int a = 0; a < 6 && alone; a++) {
                                            ivec3 n = v;
                                            n[a / 2] += (a & 1) ? 1 : -1;
                                            alone = !projv::utils::tileTableVoxel(rough.data.tiles, n);
                                        }
                                        lone += alone;
                                    }
                            std::printf("LODCHECK: level %u cell %d,%d,%d: res %d / %u, full-detail downsampled %llu, made coarse %llu, both %llu, lone %llu\n", lod,
                                        c.x, c.y, c.z, res, down.resolution, (unsigned long long)f, (unsigned long long)r, (unsigned long long)b,
                                        (unsigned long long)lone);
                            full += f; coarse += r; both += b;
                }
                std::printf("LODCHECK: level %u: %.0f ms a block (one thread); downsampled %llu, made %llu, both %llu: %.1f%% of the made voxels are not in the downsampled, %.1f%% of those missing\n",
                            lod, roughMs / double(cells.size()), (unsigned long long)full, (unsigned long long)coarse, (unsigned long long)both,
                            100.0 * double(coarse - both) / double(std::max<uint64_t>(coarse, 1)), 100.0 * double(full - both) / double(std::max<uint64_t>(full, 1)));
            }
            return 0;
        }
        ultra::GenProfile& prof = ultra::genProfile();
        ultra::StampStats stampStats;
        if (threads == 1) ultra::stampStatsSlot() = &stampStats;
        prof = {};
        prof.on = true;
        double total = 0.0;
        int made = 0, nonEmpty = 0;
        uint64_t evaluations = 0, bytes = 0;
        for (int z = -1; z <= 1; z++)
            for (int y = -1; y <= 0; y++)
                for (int x = -1; x <= 1; x++) {
                    const ivec3 c = at + ivec3(x, y, z);
                    if (glm::any(glm::lessThan(c, ivec3(0))) || glm::any(glm::greaterThanEqual(c, setup.dims))) continue;
                    const auto t0 = std::chrono::steady_clock::now();
                    const ultra::Made m = ultra::makeBlock(setup.world, c, 0, threads);
                    uint64_t h = 1469598103934665603ull;
                    for (uint32_t t : m.data.tiles.texels) h = (h ^ t) * 1099511628211ull;
                    for (uint8_t t : m.data.tiles.materials) h = (h ^ t) * 1099511628211ull;
                    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    total += ms;
                    made++;
                    nonEmpty += m.voxels > 0;
                    evaluations += m.evaluations;
                    bytes += m.data.tiles.texels.size() * 4 + m.data.tiles.materials.size();
                    std::printf("BENCHGEN: cell %d,%d,%d: %.0f ms, %.1f M voxels, %.2f M densities, table %016llx\n", c.x, c.y, c.z, ms,
                                m.voxels / 1e6, m.evaluations / 1e6, (unsigned long long)h);
                }
        std::printf("BENCHGEN: %d blocks (%d with voxels), %.0f ms in all, %.0f ms a block; %.2f M densities, %.0f MB\n", made, nonEmpty,
                    total, total / std::max(made, 1), evaluations / 1e6, bytes / 1048576.0);
        std::printf("BENCHGEN: phases: binning %.0f, surface bricks %.0f (%llu blocks, %.1f M fine calls), prims %.0f (%llu blocks, "
                    "%.2f M prim stamps), builder.add %.0f, finish %.0f, other %.0f ms\n",
                    prof.bin, prof.surface, (unsigned long long)prof.surfaceBlocks, prof.fineCalls / 1e6, prof.stamp,
                    (unsigned long long)prof.stampBlocks, prof.primStamps / 1e6, prof.add, prof.finish,
                    total - prof.bin - prof.surface - prof.stamp - prof.add - prof.finish);
        {
            static const char* names[] = {"capsule", "leaf", "cap", "prism", "blade", "5", "6", "7"};
            for (int k = 0; k < 8; k++)
                if (stampStats.count[k])
                    std::printf("BENCHGEN: stamp %-8s %7.0f ms  %9llu stamps  %6.1f M tested  %6.1f M drawn\n", names[k], stampStats.ms[k],
                                (unsigned long long)stampStats.count[k], stampStats.tested[k] / 1e6, stampStats.drawn[k] / 1e6);
            ultra::stampStatsSlot() = nullptr;
        }
        std::printf("BENCHGEN: densities (batched) %.0f ms of the surface phase\n", prof.densities);
        std::printf("BENCHGEN: wall: binning %.0f, regions (all threads) %.0f, merge %.0f, finish %.0f ms\n", prof.bin, prof.parallel,
                    prof.merge, prof.finish);
        return 0;
    }

    // ---- The headless check ------------------------------------------------------------------------

    int headlessCheck(Options o) {
        bool failed = false;
        o.voxelMm = std::max(o.voxelMm, 4.0f);   // the whole diorama in seconds
        const Setup setup = makeSetup(o);
        std::printf("ULTRATEST: %d x %d x %d cells of %.2f m, %zu can hold voxels\n", setup.dims.x, setup.dims.y, setup.dims.z,
                    setup.world.cell(), setup.cells.size());

        // One block on the surface below the start, at every level: made, well formed, smaller each level,
        // and level 1 about full detail downsampled (a coarse voxel solid where any it stands for is: the plants
        // kept, a voxel thick, as the engine's own downsampling keeps them).
        const float cell = setup.world.cell();
        const float h = setup.world.diorama->column(0.0f, 0.0f).top;
        const ivec3 at(int(std::floor((0.0f - setup.world.origin.x) / cell)), int(std::floor((h - setup.world.origin.y) / cell)),
                       int(std::floor((0.0f - setup.world.origin.z) / cell)));
        double fullVolume = 0.0;
        size_t previous = ~size_t(0);
        utils::TileTable fullTable;
        for (uint8_t lod = 0; lod <= 3; lod++) {
            const auto t0 = std::chrono::steady_clock::now();
            ultra::Made made = ultra::makeBlock(setup.world, at, lod);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            const utils::TileTable& t = made.data.tiles;
            const size_t bytes = t.texels.size() * 4 + t.materials.size();
            const double edge = double(setup.world.voxel) * double(1u << (2 * lod));
            const double volume = double(made.voxels) * edge * edge * edge;
            if (lod == 0) { fullVolume = volume; fullTable = t; }
            const double share = fullVolume > 0.0 ? volume / fullVolume : 0.0;
            const uint64_t downsampled = lod == 0 ? made.voxels : utils::tileTableVoxelCount(utils::downsampleTileTable(fullTable, lod));
            const double ofDownsampled = downsampled ? double(made.voxels) / double(downsampled) : 0.0;
            std::printf("ULTRATEST: level %u: %u^3, %.1f ms (%.2f M densities), %.2f MB, %llu voxels, solid volume %.3f of full detail's, "
                        "voxels %.3f of full detail downsampled\n", lod, projv::resolutionAtLOD(setup.world.resolution, lod), ms,
                        made.evaluations / 1e6, bytes / 1048576.0, (unsigned long long)made.voxels, share, ofDownsampled);
            if (!utils::tileTableWellFormed(t) || (lod <= 2 && made.voxels == 0) || utils::tileTableVoxelCount(t) != made.voxels) failed = true;
            if (bytes >= previous) failed = true;
            if (lod == 1 && std::abs(ofDownsampled - 1.0) > 0.2) failed = true;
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
    if (options.benchGen) return benchGen(options);
    if (options.swayBench) return swayBench(options);

    projv::Application app;
    Demo& demo = app.world.ctx().emplace<Demo>();
    demo.options = options;
    demo.sunAzimuth = options.sunAzimuth;
    demo.sunElevation = options.sunElevation;
    demo.setup = makeSetup(options);
    // The plants out of the full-detail blocks, drawn moving beside them (sway_layer.h).
    demo.setup.world.plantsApart = !(std::getenv("ULTRA_SWAY") && std::string(std::getenv("ULTRA_SWAY")) == "0");
    app.addSystem(projv::Stage::Startup,   "startup", startup);
    app.addSystem(projv::Stage::PreUpdate, "loading", loading);
    app.addSystem(projv::Stage::PreUpdate, "sway",    sway);
    app.addSystem(projv::Stage::Update,    "camera",  cameraSystem);
    app.addSystem(projv::Stage::Update,    "stats",   refreshStats);
    app.addSystem(projv::Stage::Render,    "focus",   focus, {.before = "scene gpu", .after = "", .group = ""});
    app.addSystem(projv::Stage::Render,    "render",  render, {.before = "", .after = "scene gpu", .group = ""});
    app.addSystem(projv::Stage::Shutdown,  "shutdown", shutdown);
    projv::ui::dev::addPanel(app, "Ultra-res", panel);
    app.run();
    return 0;
}
