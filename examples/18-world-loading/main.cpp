// ProjectV World Loading
//
// A terrain 768 m across, loaded around you as you fly: only the blocks near the camera are in
// memory, and they come and go as it moves. The world is a compose folder like any other; what is
// loaded is decided by one rule (runtime::openWorld, utils::loadNear), and the engine does the rest
// -- reading blocks on a worker thread, nearest first, a budget per frame.
//
//   1. Startup  window, platform; write the terrain the first time (terrain/ beside the binary);
//               openWorld opens it with no voxels loaded
//   2. Update   the camera flies; its position is the viewer the rule judges blocks by
//   3. PreUpdate (next frame) "world loading" asks the rule, starts reads, makes and frees chunks
//   4. Render   flushSceneUpdates uploads the blocks that arrived and draws
//
//   ./world_loading                   run
//   ./world_loading --regenerate      write the terrain again
//   ./world_loading --headless-check  no window: fly the self-test's course with the loader alone
//
// Controls: W/S/A/D move, R/F up/down, Shift fast, mouse looks (Esc releases, click recaptures).
// 1: loadNear(96, 192)   2: loadNear(32, 64)   3: loadEverything   4: loadByDistance, the whole terrain
// drawn, coarser with distance (bands())   -- stats are logged each second.
//
// WORLD_LOADING_SELFTEST=1 flies a fixed course with rule 1 and checks that resident memory stays
// bounded and every block near the camera is loaded when it gets there; prints WORLDTEST lines and
// exits 0 or 1. WORLD_LOADING_RULE=n starts with rule n; WORLD_LOADING_CAPTURE=path saves frame 400 as
// path.tga and exits.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "core/application.h"
#include "core/log.h"
#include "core/paths.h"
#include "graphics/disk_io.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/manage_resources.h"
#include "graphics/perform_renderer.h"
#include "graphics/basic_renderer.h"
#include "graphics/render_instance.h"
#include "ui/ui.h"
#include "runtime/loading.h"
#include "runtime/physics.h"
#include "utils/compose_io.h"
#include "utils/material.h"
#include "utils/voxel_management.h"
#include "utils/voxel_math.h"

using projv::core::vec3;

// Rule 4: full detail and physics within 96 m, full detail to 192 m, then 4x coarser per axis to 384 m
// and 16x to 768 m -- the whole terrain in view, at a fraction of its memory.
// The terrain on disk is written again when missing, or older than the stored coarse levels (.data v5).
bool terrainStale(const std::filesystem::path& folder) {
    if (!std::filesystem::exists(folder / "compose.json")) return true;
    return projv::utils::readDataFileHeader((folder / "terrain.data").string()).version < 5;
}

projv::utils::LoadPolicy bands() {
    static const projv::utils::DetailBand list[] = {
        {96.0f, 0, projv::utils::Presence::Active}, {192.0f, 0}, {384.0f, 1}, {768.0f, 2}};
    return projv::utils::loadByDistance(list);
}

projv::utils::LoadPolicy ruleNumber(int n) {
    switch (n) {
        case 2: return projv::utils::loadNear(32.0f, 64.0f);
        case 3: return projv::utils::loadEverything();
        case 4: return bands();
        default: return projv::utils::loadNear(96.0f, 192.0f);
    }
}

// -----------------------------------------------------------------------------------------
// The terrain, written once
// -----------------------------------------------------------------------------------------

namespace terrain {
    constexpr int   CELLS = 24;           // per side
    constexpr int   LAYERS = 3;           // cells high
    constexpr int   RES = 64;             // voxels per cell edge
    constexpr float VOXEL = 0.5f;         // metres
    constexpr float CELL = RES * VOXEL;   // 32 m
    constexpr int   SHELL = 3;            // voxels of ground under the surface; hollow below

    enum Slot : uint8_t { Grass, Dirt, Rock, Snow };

    float height(float x, float z) {
        return 38.0f + 22.0f * std::sin(x * 0.011f) * std::cos(z * 0.013f) + 9.0f * std::sin(x * 0.037f + z * 0.021f) +
               4.0f * std::sin(x * 0.09f) * std::sin(z * 0.08f);
    }

    uint8_t slotAt(float y, float surface, float slope) {
        if (y < surface - 1.0f) return Dirt;
        if (surface > 62.0f) return Snow;
        if (slope > 0.9f) return Rock;
        return Grass;
    }

    bool write(const std::filesystem::path& folder) {
        projv::core::info("World loading: writing the terrain ({} x {} x {} cells) to {}", CELLS, LAYERS, CELLS, folder.string());
        projv::DataFile file;
        file.resolution = RES;
        file.voxelScale = VOXEL;
        const projv::core::ivec3 brickDims = projv::utils::computeBrickDims(RES);
        for (int cz = 0; cz < CELLS; cz++)
            for (int cy = 0; cy < LAYERS; cy++)
                for (int cx = 0; cx < CELLS; cx++) {
                    auto map = projv::utils::createVoxelBrickMap(brickDims);
                    bool any = false;
                    for (int z = 0; z < RES; z++)
                        for (int x = 0; x < RES; x++) {
                            float wx = (cx * RES + x + 0.5f) * VOXEL, wz = (cz * RES + z + 0.5f) * VOXEL;
                            float surface = height(wx, wz);
                            float slope = std::abs(height(wx + 1.0f, wz) - surface) + std::abs(height(wx, wz + 1.0f) - surface);
                            int top = int(std::floor(surface / VOXEL)) - cy * RES;
                            for (int y = std::max(0, top - SHELL); y <= std::min(RES - 1, top); y++) {
                                projv::utils::brickMapSetVoxel(*map, x, y, z, slotAt((cy * RES + y) * VOXEL, surface, slope));
                                any = true;
                            }
                        }
                    if (!any) continue;
                    projv::DataBlock block;
                    block.gridX = cx;
                    block.gridY = cy;
                    block.gridZ = cz;
                    block.geometry = projv::utils::buildTree64FromBrickMap(*map, RES);
                    projv::utils::bakeMaterialsFromBrickMap(block.geometry, block.materialIDs, *map);
                    file.blocks.push_back(std::move(block));
                }
        std::filesystem::create_directories(folder);
        if (!projv::utils::writeDataFile((folder / "terrain.data").string(), file)) return false;
        std::ofstream(folder / "compose.json") << R"({
    "version": 1,
    "name": "terrain",
    "components": [
        { "type": "data", "source": "terrain.data", "id": 1, "name": "terrain",
          "palette": [
              { "name": "grass", "color": [330, 620, 250] },
              { "name": "dirt",  "color": [450, 330, 210] },
              { "name": "rock",  "color": [480, 470, 460] },
              { "name": "snow",  "color": [960, 970, 1000] }
          ] }
    ]
})";
        projv::core::info("World loading: {} blocks written", file.blocks.size());
        return true;
    }
}

// -----------------------------------------------------------------------------------------
// Camera, rules, stats
// -----------------------------------------------------------------------------------------

struct Camera {
    vec3 position{40.0f, 90.0f, 40.0f};
    float yaw = 0.785f;
    float pitch = -0.35f;
};

struct Stats {
    double windowStart = 0.0;
    double worstFrameMs = 0.0;
    size_t peakResident = 0;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};

// The self-test's course: out across the terrain and back, at 60 m/s, 60 m up.
struct SelfTest {
    bool  on = false;
    int   frame = 0;
    bool  failed = false;
    size_t peakResident = 0;
    size_t wholeWorld = 0;
};

vec3 coursePoint(float t) {
    float s = std::fmod(t * 60.0f, 1400.0f);
    float along = s < 700.0f ? s : 1400.0f - s;
    return vec3(40.0f + along, 0.0f, 40.0f + along * 0.8f) + vec3(0.0f, 60.0f + terrain::height(40.0f + along, 40.0f + along * 0.8f), 0.0f);
}

void cameraSystem(projv::Application& app) {
    auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
    const auto& input = app.world.ctx().get<projv::Input>();
    auto& camera = app.world.ctx().get<Camera>();
    auto& test = app.world.ctx().get<SelfTest>();

    if (test.on) {
        float t = float(test.frame) / 60.0f;
        vec3 next = coursePoint(t + 1.0f / 60.0f);
        camera.position = coursePoint(t);
        vec3 d = glm::normalize(next - camera.position);
        camera.yaw = std::atan2(d.z, d.x);
        camera.pitch = -0.3f;
    } else {
        if (input.cursorCaptured && input.pressed(projv::Key::Escape)) {
            projv::graphics::setCursorCaptured(app, renderInstance, false);
        } else if (!input.cursorCaptured && input.pressed(projv::MouseButton::Left)) {
            projv::graphics::setCursorCaptured(app, renderInstance, true);
        }
        if (input.cursorCaptured) {
            camera.yaw += input.cursorDelta.x * 0.0025f;
            camera.pitch = std::clamp(camera.pitch - input.cursorDelta.y * 0.0025f, -1.55f, 1.55f);
        }
        const float speed = (input.down(projv::Key::LeftShift) ? 160.0f : 40.0f) * app.time().unscaledDelta;
        const vec3 forward{std::cos(camera.yaw), 0.0f, std::sin(camera.yaw)};
        const vec3 right{-std::sin(camera.yaw), 0.0f, std::cos(camera.yaw)};
        if (input.down(projv::Key::W)) camera.position += forward * speed;
        if (input.down(projv::Key::S)) camera.position -= forward * speed;
        if (input.down(projv::Key::D)) camera.position += right * speed;
        if (input.down(projv::Key::A)) camera.position -= right * speed;
        if (input.down(projv::Key::R)) camera.position.y += speed;
        if (input.down(projv::Key::F)) camera.position.y -= speed;

        if (input.pressed(projv::Key::Num1)) projv::runtime::setLoadRule(app.world, ruleNumber(1));
        if (input.pressed(projv::Key::Num2)) projv::runtime::setLoadRule(app.world, ruleNumber(2));
        if (input.pressed(projv::Key::Num3)) projv::runtime::setLoadRule(app.world, ruleNumber(3));
        if (input.pressed(projv::Key::Num4)) projv::runtime::setLoadRule(app.world, ruleNumber(4));
    }
    // The camera is the viewer. A game would more likely give its player entity a LoadViewer.
    projv::runtime::setViewers(app.world, {{camera.position, 0}});
}

// Every block within `radius` of the camera is loaded.
bool nearIsLoaded(projv::World& world, float radius) {
    const auto& scene = world.ctx().get<projv::Scene>();
    const auto& loader = projv::runtime::worldLoader(world);
    const vec3 at = world.ctx().get<Camera>().position;
    for (projv::utils::BlockId id = 0; id < loader.blocks().size(); id++) {
        if (projv::utils::distanceToBox(loader.blocks().bounds(scene, id), at) <= radius && !loader.blocks().loaded(id)) return false;
    }
    return true;
}

void statsSystem(projv::Application& app) {
    auto& stats = app.world.ctx().get<Stats>();
    auto& test = app.world.ctx().get<SelfTest>();
    const auto& scene = app.world.ctx().get<projv::Scene>();
    auto now = std::chrono::steady_clock::now();
    double frameMs = std::chrono::duration<double, std::milli>(now - stats.last).count();
    stats.last = now;
    stats.worstFrameMs = std::max(stats.worstFrameMs, frameMs);
    size_t resident = projv::utils::residentVoxelBytes(scene);
    stats.peakResident = std::max(stats.peakResident, resident);

    stats.windowStart += app.time().unscaledDelta;
    if (stats.windowStart >= 1.0) {
        projv::utils::LoaderStats s = projv::runtime::worldLoader(app.world).stats();
        projv::core::info("World loading: {}/{} blocks loaded, {} coarse, {} wanted, {} reading, {:.1f} MB resident, worst frame {:.1f} ms",
                          s.loaded, s.blocks, s.coarse, s.wanted, s.pendingReads, resident / 1048576.0, stats.worstFrameMs);
        stats.windowStart = 0.0;
        stats.worstFrameMs = 0.0;
    }

    static int frame = 0;
    if (const char* capture = std::getenv("WORLD_LOADING_CAPTURE")) {
        if (++frame == 400) bgfx::requestScreenShot(BGFX_INVALID_HANDLE, capture);
        if (frame == 404) app.closeRequested = true;
    }
    if (!test.on) return;
    test.frame++;
    test.peakResident = std::max(test.peakResident, resident);
    // Every second, once the first loads are done: is everything within 64 m there?
    if (test.frame > 120 && test.frame % 60 == 0 && !nearIsLoaded(app.world, 64.0f)) {
        std::printf("WORLDTEST: frame %d: blocks within 64 m of the camera were not loaded\n", test.frame);
        test.failed = true;
    }
    if (test.frame == 60 * 25) {
        double share = double(test.peakResident) / double(std::max<size_t>(test.wholeWorld, 1));
        std::printf("WORLDTEST: peak resident %.1f MB of %.1f MB for the whole world (%.0f%%)\n",
                    test.peakResident / 1048576.0, test.wholeWorld / 1048576.0, share * 100.0);
        if (share > 0.5) {
            std::printf("WORLDTEST: more than half the world was resident at once\n");
            test.failed = true;
        }
        std::printf("WORLDTEST: %s\n", test.failed ? "FAIL" : "PASS");
        std::exit(test.failed ? 1 : 0);
    }
}

// -----------------------------------------------------------------------------------------
// Stages
// -----------------------------------------------------------------------------------------

bool g_regenerate = false;

void startup(projv::Application& app) {
    const std::filesystem::path here = projv::core::executableDirectory();
    auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
    renderInstance.initialize(1280, 720, "ProjectV World Loading");
    projv::graphics::installPlatform(app, renderInstance);
    projv::ui::installUi(app, renderInstance);   // the dev layer: F1
    app.world.ctx().emplace<Camera>();
    app.world.ctx().emplace<Stats>();
    auto& test = app.world.ctx().emplace<SelfTest>();
    test.on = std::getenv("WORLD_LOADING_SELFTEST") != nullptr;
    if (!test.on) projv::graphics::setCursorCaptured(app, renderInstance, true);

    const std::filesystem::path folder = here / "terrain";
    if (g_regenerate || terrainStale(folder)) {
        if (!terrain::write(folder)) {
            projv::core::error("World loading: could not write the terrain");
            std::exit(1);
        }
    }
    if (test.on) test.wholeWorld = projv::utils::residentVoxelBytes(projv::utils::loadComposeFromDisk(folder.string()));

    projv::runtime::WorldLoadingConfig config;
    const char* rule = std::getenv("WORLD_LOADING_RULE");
    config.policy = ruleNumber(rule ? std::atoi(rule) : 1);
    if (!projv::runtime::openWorld(app, folder.string(), config)) std::exit(1);

    // The engine's basic renderer. Blocks that arrived are new chunks, blocks that went are freed ones:
    // each frame it uploads both, then draws from the CameraView in world.ctx().
    projv::graphics::installBasicRenderer(app, renderInstance);

    auto& scene = app.world.ctx().get<projv::Scene>();
    app.world.ctx().emplace<projv::GPUData>(projv::graphics::createTexturesForScene(scene));
    projv::core::info("World loading: {} blocks in the world, none loaded yet", projv::runtime::worldLoader(app.world).blocks().size());
}

void view(projv::Application& app) {
    const auto& camera = app.world.ctx().get<Camera>();
    auto& view = app.world.ctx().get<projv::CameraView>();
    view.position = camera.position;
    view.forward = {std::cos(camera.pitch) * std::cos(camera.yaw), std::sin(camera.pitch),
                    std::cos(camera.pitch) * std::sin(camera.yaw)};
}

void shutdown(projv::Application& app) {
    projv::graphics::destroyGPUData(app.world.ctx().get<projv::GPUData>());
}

// The self-test's course with no window, GPU or Application: the loader alone, as a program that
// only wants the voxels (a server, a tool) would use it.
int headlessCheck() {
    const std::filesystem::path folder = projv::core::executableDirectory() / "terrain";
    if (terrainStale(folder) && !terrain::write(folder)) return 1;
    const size_t whole = projv::utils::residentVoxelBytes(projv::utils::loadComposeFromDisk(folder.string()));

    projv::Scene scene;
    projv::utils::SceneLoader loader;
    if (!loader.open(scene, folder.string())) return 1;
    loader.setRule(projv::utils::loadNear(96.0f, 192.0f));
    size_t peak = 0;
    bool failed = false;
    auto start = std::chrono::steady_clock::now();
    double worstUpdateMs = 0.0;
    for (int frame = 0; frame < 60 * 25; frame++) {
        vec3 at = coursePoint(float(frame) / 60.0f);
        loader.setViewers({{at, 0}});
        auto t0 = std::chrono::steady_clock::now();
        loader.update(scene);
        worstUpdateMs = std::max(worstUpdateMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        peak = std::max(peak, projv::utils::residentVoxelBytes(scene));
        if (frame > 120 && frame % 60 == 0) {
            for (projv::utils::BlockId id = 0; id < loader.blocks().size(); id++) {
                if (projv::utils::distanceToBox(loader.blocks().bounds(scene, id), at) <= 64.0f && !loader.blocks().loaded(id)) {
                    std::printf("WORLDTEST: frame %d: block %u within 64 m not loaded\n", frame, id);
                    failed = true;
                    break;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));   // a frame's worth of time for the worker
    }
    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("WORLDTEST: %zu blocks, peak resident %.1f MB of %.1f MB (%.0f%%), worst update %.2f ms, %.1f s\n",
                loader.blocks().size(), peak / 1048576.0, whole / 1048576.0, 100.0 * double(peak) / double(whole),
                worstUpdateMs, seconds);
    if (double(peak) > 0.5 * double(whole)) failed = true;

    // The same course with rule 4: the whole terrain drawn, coarse past 192 m, full detail near.
    {
        // What a level costs on disk, from the block table: the bytes a block is read in at each level.
        const projv::DataFileHeader header = projv::utils::readDataFileHeader((folder / "terrain.data").string());
        uint64_t perLevel[3] = {0, 0, 0};
        for (const projv::BlockEntry& e : header.blocks) {
            perLevel[0] += uint64_t(e.geometryLength) * 4 + e.materialLength;
            for (uint32_t l = 0; l < 2 && l < e.levelCount; l++)
                perLevel[l + 1] += uint64_t(e.levels[l].tableLength) * 4 + e.levels[l].materialLength;
        }
        std::printf("WORLDTEST: bands: a block reads %.1f KB at full detail, %.2f KB at level 1 (1/%.0f), %.2f KB at "
                    "level 2 (1/%.0f)\n", perLevel[0] / 1024.0 / header.blocks.size(),
                    perLevel[1] / 1024.0 / header.blocks.size(), double(perLevel[0]) / std::max<uint64_t>(perLevel[1], 1),
                    perLevel[2] / 1024.0 / header.blocks.size(), double(perLevel[0]) / std::max<uint64_t>(perLevel[2], 1));
        if (perLevel[1] * 8 > perLevel[0]) failed = true;   // a level reads far less than the block

        const uint64_t readBefore = projv::utils::dataBytesRead();
        projv::Scene banded;
        projv::utils::SceneLoader bandLoader;
        if (!bandLoader.open(banded, folder.string())) return 1;
        bandLoader.setRule(bands());
        size_t bandPeak = 0, mostCoarse = 0;
        double worstBandMs = 0.0;
        for (int frame = 0; frame < 60 * 25; frame++) {
            vec3 at = coursePoint(float(frame) / 60.0f);
            bandLoader.setViewers({{at, 0}});
            auto t0 = std::chrono::steady_clock::now();
            bandLoader.update(banded);
            worstBandMs = std::max(worstBandMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            bandPeak = std::max(bandPeak, projv::utils::residentVoxelBytes(banded));
            mostCoarse = std::max(mostCoarse, bandLoader.stats().coarse);
            if (frame > 120 && frame % 60 == 0) {
                for (projv::utils::BlockId id = 0; id < bandLoader.blocks().size(); id++) {
                    if (projv::utils::distanceToBox(bandLoader.blocks().bounds(banded, id), at) <= 64.0f &&
                        bandLoader.blocks().loadedLod(id) != 0) {
                        std::printf("WORLDTEST: bands: frame %d: block %u within 64 m not at full detail\n", frame, id);
                        failed = true;
                        break;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        bandLoader.setViewers({{coursePoint(0.0f), 0}});
        bandLoader.settle(banded);
        const projv::utils::LoaderStats st = bandLoader.stats();
        std::printf("WORLDTEST: bands: %zu full, %zu coarse of %zu blocks at the start; peak resident %.1f MB "
                    "(%.0f%% of the whole world, all within 768 m drawn), %zu coarse at most, worst update %.2f ms\n",
                    st.loaded, st.coarse, st.blocks, bandPeak / 1048576.0, 100.0 * double(bandPeak) / double(whole),
                    mostCoarse, worstBandMs);
        if (st.coarse == 0) failed = true;
        std::printf("WORLDTEST: bands: %.1f MB read for the course, the whole world is %.1f MB\n",
                    (projv::utils::dataBytesRead() - readBefore) / 1048576.0, perLevel[0] / 1048576.0);
        for (projv::utils::BlockId id = 0; id < bandLoader.blocks().size(); id++) {
            if (projv::utils::distanceToBox(bandLoader.blocks().bounds(banded, id), coursePoint(0.0f)) <= 768.0f &&
                bandLoader.blocks().loadedLod(id) == projv::utils::SceneBlocks::NOT_LOADED) {
                std::printf("WORLDTEST: bands: block %u within 768 m not drawn\n", id);
                failed = true;
                break;
            }
        }
        if (double(bandPeak) > 0.5 * double(whole)) failed = true;

        // Again with a detail budget of half what the bands want at the start (D11): far blocks coarser,
        // nothing within 64 m less than full detail, and resident bytes held near the budget throughout.
        const uint64_t budget = st.plannedBytes / 2;
        projv::Scene budgeted;
        projv::utils::LoaderConfig budgetConfig;
        budgetConfig.detailBudgetBytes = budget;
        projv::utils::SceneLoader budgetLoader(budgetConfig);
        if (!budgetLoader.open(budgeted, folder.string())) return 1;
        budgetLoader.setRule(bands());
        size_t budgetPeak = 0, mostCoarsened = 0;
        uint64_t mostPlanned = 0, overActive = 0;   // the most planned past what Active blocks alone hold
        for (int frame = 0; frame < 60 * 25; frame++) {
            vec3 at = coursePoint(float(frame) / 60.0f);
            budgetLoader.setViewers({{at, 0}});
            budgetLoader.update(budgeted);
            budgetPeak = std::max(budgetPeak, projv::utils::residentVoxelBytes(budgeted));
            const uint64_t planned = budgetLoader.stats().plannedBytes;
            mostPlanned = std::max(mostPlanned, planned);
            if (planned > uint64_t(0.9 * double(budget))) {
                uint64_t active = 0;
                for (projv::utils::BlockId id = 0; id < budgetLoader.blocks().size(); id++)
                    if (budgetLoader.presence(id) == projv::utils::Presence::Active)
                        active += budgetLoader.blocks().voxelBytesAt(budgeted, id, 0);
                overActive = std::max(overActive, planned - std::min(planned, active));
            }
            mostCoarsened = std::max(mostCoarsened, budgetLoader.stats().budgetCoarsened);
            if (frame > 120 && frame % 60 == 0) {
                for (projv::utils::BlockId id = 0; id < budgetLoader.blocks().size(); id++) {
                    if (projv::utils::distanceToBox(budgetLoader.blocks().bounds(budgeted, id), at) <= 64.0f &&
                        budgetLoader.blocks().loadedLod(id) != 0) {
                        std::printf("WORLDTEST: budget: frame %d: block %u within 64 m not at full detail\n", frame, id);
                        failed = true;
                        break;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        budgetLoader.setViewers({{coursePoint(0.0f), 0}});
        budgetLoader.settle(budgeted);
        const projv::utils::LoaderStats bs = budgetLoader.stats();
        std::printf("WORLDTEST: budget: %.2f MB; settled at %.2f MB planned, %.2f MB resident, %zu blocks coarser than "
                    "the rule asks (%zu at most); peak %.2f MB planned, %.2f MB resident; over the high mark, at most %.2f MB "
                    "beyond the Active blocks\n", budget / 1048576.0,
                    bs.plannedBytes / 1048576.0, projv::utils::residentVoxelBytes(budgeted) / 1048576.0,
                    bs.budgetCoarsened, mostCoarsened, mostPlanned / 1048576.0, budgetPeak / 1048576.0, overActive / 1048576.0);
        if (bs.plannedBytes > uint64_t(0.9 * double(budget)) || bs.budgetCoarsened == 0 ||
            projv::utils::residentVoxelBytes(budgeted) > uint64_t(0.9 * double(budget))) failed = true;
    }

    // The same course with physics: the terrain one static collider, rebuilt as its blocks come and
    // go. What a frame costs then -- loader, rebuilds and the step together.
    {
        projv::Application app;
        double now = 0.0;
        app.clock = [&] { return now; };
        projv::runtime::WorldLoadingConfig config;
        config.policy = projv::utils::loadNear(96.0f, 192.0f);
        if (!projv::runtime::openWorld(app, folder.string(), config)) return 1;
        projv::runtime::installPhysics(app);
        projv::Entity ground = projv::runtime::spawnComponent(app.world, 0);
        app.world.emplace<projv::StaticCollider>(ground);
        app.runStartup();
        app.runFrame();
        double worst = 0.0, worstAfter = 0.0, total = 0.0;
        int frames = 60 * 25;
        for (int frame = 0; frame < frames; frame++) {
            projv::runtime::setViewers(app.world, {{coursePoint(float(frame) / 60.0f), 0}});
            now += 1.0 / 60.0;
            auto t0 = std::chrono::steady_clock::now();
            app.runFrame();
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            worst = std::max(worst, ms);
            if (frame >= 120) worstAfter = std::max(worstAfter, ms);   // after the first loads around the start
            total += ms;
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        std::printf("WORLDTEST: with physics: %.2f ms a frame on average, %.2f ms at worst (%.2f ms after the first "
                    "two seconds); the terrain %s a body\n",
                    total / frames, worst, worstAfter, projv::runtime::hasBody(app.world, ground) ? "has" : "has no");
        if (!projv::runtime::hasBody(app.world, ground)) failed = true;
    }
    std::printf("WORLDTEST: %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}

int main(int argc, char** argv) {
    projv::ui::setCommandLine(argc, argv);
    g_regenerate = argc >= 2 && std::strcmp(argv[1], "--regenerate") == 0;
    if (argc >= 2 && std::strcmp(argv[1], "--headless-check") == 0) return headlessCheck();

    projv::Application app;
    app.addSystem(projv::Stage::Startup,  "startup", startup);
    app.addSystem(projv::Stage::Update,   "camera",  cameraSystem);
    app.addSystem(projv::Stage::Update,   "stats",   statsSystem);
    app.addSystem(projv::Stage::Render,   "view",    view, {.before = "basic renderer"});
    app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
    app.run();
    return 0;
}
