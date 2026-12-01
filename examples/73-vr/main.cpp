// ProjectV VR
//
// hello_voxel in a headset: a voxel diorama, in metres, around the play space, drawn by the basic
// renderer for each eye through OpenXR (xr/xr.h). Connect the headset first (WiVRn: `quest-vr`).
//
// What it shows, beyond hello_voxel:
//
//   1. xr::prepareXr before RenderInstance::initialize: the runtime creates bgfx's Vulkan device,
//      on the GPU the headset is wired to.
//   2. Two basic renderers, one per eye, handed to xr::installXr with a setup callback that gives
//      each its look (setBasicRendererUniforms).
//   3. Reading xr::Headset in Update for the controllers, and moving the player by its Rig.
//
// The window mirrors the left eye. Without a headset the program says why and runs flat, drawn by
// the basic renderer from a fixed camera.
//
// Controls (Touch controllers):
//   Left stick   — fly along the floor, the way you are looking, 30 m/s (click: 3x)
//   Right stick  — left/right turns, up/down rises and sinks
//   Right trigger — teleport to where the right controller points (maps)
//   A / X        — back to the start
//
// Arguments:
//   ./vr                       the diorama
//   ./vr <compose folder>      a scene instead, e.g. a Teardown map from TeardownConverter
//                              (10 world units per metre, its default); you start on whatever is
//                              under the map's centre
//   --renderer <name>          film-fast (the default): the gallery's film with its lean light (the sky
//                              from filtered probes, the lamps flood-filled through the walls), one per
//                              eye; film: film's own light (ReSTIR GI, reflections), costing about
//                              twice as much; basic: the engine's one-pass renderer
//   --scale <f>                each eye's resolution as a fraction of the headset's (default 1; film: 0.6)
//   --foveation <k>            each eye drawn dense in the middle, sparse at the edges (film: 1; 0 off)
//   --sharpen <f>              the eyes' contrast-adaptive sharpening, 0 (off) to 1 (default 0.5)
//   --no-stereo                film without its stereo reprojection (each eye's TAA its own samples only)
//   --film-internal <f>        film's lighting (its G-buffer) as a fraction of each eye's image (default
//                              0.5, film's own); the image itself stays at --scale
//   --units-per-metre <f>      for a scene at another scale
//   Close the window, or quit from the headset's menu, to exit

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "core/application.h"
#include "core/log.h"
#include "core/math.h"
#include "graphics/basic_renderer.h"
#include "graphics/disk_io.h"
#include "graphics/engine_shaders.h"
#include "graphics/manage_resources.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/render_instance.h"
#include "utils/blob_voxels.h"
#include "utils/compose_io.h"
#include "utils/picking.h"
#include "utils/material.h"
#include "utils/voxel_management.h"
#include "xr/xr.h"

#include "film.h"   // examples/shared: the gallery's film renderer's uniforms

namespace {

constexpr int   CHUNK_RESOLUTION = 64;     // a power of four (tree64)
constexpr float VOXEL_SCALE      = 0.05f;  // metres: the chunk is 3.2 m on a side

// The diorama: a floor, a ring of pillars around the play space, and hello_voxel's sphere and axes
// floating at eye height in front of you. The chunk's corner sits so its floor's top is at y = 0
// (the real floor, in the STAGE space) and the play space's centre is the chunk's.
projv::Scene buildScene() {
    projv::Scene scene;

    const float size = CHUNK_RESOLUTION * VOXEL_SCALE;
    projv::Chunk chunk;
    chunk.header.chunkID = 1;
    chunk.header.position = projv::core::vec3(-size * 0.5f, -VOXEL_SCALE, -size * 0.5f);
    chunk.header.scale = size;
    chunk.header.voxelScale = VOXEL_SCALE;
    chunk.header.resolution = CHUNK_RESOLUTION;
    chunk.header.rotation = projv::core::quat(1.0f, 0.0f, 0.0f, 0.0f);
    chunk.requestedLOD = 0;
    chunk.alive = true;
    chunk.componentHandle = 0;

    scene.components.push_back(projv::ComponentRecord{projv::ComponentKind::Chunk, 0, -1, "internal/vr", false, {}, -1});
    projv::ComponentRecord& component = scene.components[0];
    auto material = [&](const char* name, uint8_t r, uint8_t g, uint8_t b) {
        return projv::utils::internMaterial(scene, component, name, projv::packColor({r, g, b}));
    };
    const uint8_t grassLight = material("grass light", 96, 160, 72);
    const uint8_t grassDark  = material("grass dark", 78, 138, 60);
    const uint8_t stone      = material("stone", 150, 146, 140);
    const uint8_t white      = material("white", 230, 230, 230);
    const uint8_t red        = material("red", 220, 60, 60);
    const uint8_t green      = material("green", 70, 190, 90);
    const uint8_t blue       = material("blue", 70, 120, 220);
    const uint8_t gold       = material("gold", 235, 185, 60);

    auto bricks = projv::utils::createVoxelBrickMap(projv::utils::computeBrickDims(CHUNK_RESOLUTION));
    auto set = [&](int x, int y, int z, uint8_t m) {
        if (x >= 0 && y >= 0 && z >= 0 && x < CHUNK_RESOLUTION && y < CHUNK_RESOLUTION && z < CHUNK_RESOLUTION)
            projv::utils::brickMapSetVoxel(*bricks, x, y, z, m);
    };
    // Voxel index of a point in the play space, metres.
    auto cell = [&](float metres) { return int(std::floor(metres / VOXEL_SCALE + CHUNK_RESOLUTION * 0.5f)); };
    const int floorY = 0;   // the layer whose top is the floor

    // Floor: a 25 cm checker.
    for (int z = 0; z < CHUNK_RESOLUTION; ++z)
        for (int x = 0; x < CHUNK_RESOLUTION; ++x)
            set(x, floorY, z, ((x / 5 + z / 5) & 1) ? grassLight : grassDark);

    // Eight pillars on a 1.3 m circle, 1.5 m tall, gold-topped.
    for (int i = 0; i < 8; ++i) {
        const float angle = float(i) * 3.14159265f / 4.0f;
        const int cx = cell(1.3f * std::cos(angle)), cz = cell(1.3f * std::sin(angle));
        for (int y = 1; y <= 30; ++y)
            for (int dz = -1; dz <= 1; ++dz)
                for (int dx = -1; dx <= 1; ++dx) set(cx + dx, y, cz + dz, y == 30 ? gold : stone);
    }

    // hello_voxel's shell and axes: 40 cm across, 1.3 m up, 80 cm in front (-z is forward).
    const int sx = cell(0.0f), sy = cell(1.3f) - CHUNK_RESOLUTION / 2 + 1, sz = cell(-0.8f);
    const float radius = 8.0f;
    for (int z = -9; z <= 9; ++z)
        for (int y = -9; y <= 9; ++y)
            for (int x = -9; x <= 9; ++x) {
                const float d = std::sqrt(float(x * x + y * y + z * z));
                if (d < radius && d > radius - 1.5f) set(sx + x, sy + y, sz + z, white);
            }
    for (int i = 0; i < 12; ++i) {
        set(sx + i, sy, sz, red);
        set(sx, sy + i, sz, green);
        set(sx, sy, sz + i, blue);
    }

    projv::utils::updateChunkFromBrickMap(chunk, *bricks);
    std::vector<uint8_t> baked;
    projv::utils::bakeMaterialsFromBrickMap(chunk.geometryData, baked, *bricks);
    const int32_t blob = projv::internChunkGeometry(scene, chunk, std::move(bricks));
    if (blob >= 0 && size_t(blob) < scene.geometryPool.size())
        projv::utils::setBlobTreeMaterials(scene.geometryPool[blob], std::move(baked));
    scene.chunks.push_back(std::move(chunk));
    scene.looseChunks.push_back(0);
    scene.looseChunkCount = 1;
    return scene;
}

// What the command line asked for.
struct Arguments {
    std::string scenePath;              // empty: the diorama
    bool film = true;                   // else the basic renderer
    bool stereo = true;                 // film's stereo reprojection (--no-stereo: off)
    bool lean = true;                   // film-fast: film's lean light (--renderer film: film's own, ReSTIR GI and all)
    float sharpen = -1.0f;              // the eyes' sharpening, 0..1; below 0: xr::Options' default
    float foveation = -1.0f;            // below 0: film 1, basic 0
    float resolutionScale = 0.0f;       // 0: the renderer's default
    float filmInternal = 0.5f;          // film's G-buffer, of each eye's image (its own ratio: its reconstruction and
                                        // TAA are built for 2x; 0.25 under a headset was soft and unstable)
    float unitsPerMetre = 10.0f;        // a loaded scene's; the diorama is in metres
};
Arguments g_arguments;

// Whether the program is in the headset or flat on the desktop, and where the player starts.
struct Mode {
    bool vr = false;
    bool teleportHeld = false;  // the right trigger is down
    projv::xr::Rig start;
};

// The scene's extent, for where to start and for film's fog and haze.
struct SceneExtent {
    projv::core::vec3 lo{0.0f}, hi{0.0f};
    float finest = 1.0f;
};

SceneExtent measure(const projv::Scene& scene) {
    SceneExtent e;
    e.lo = projv::core::vec3(1e30f);
    e.hi = projv::core::vec3(-1e30f);
    e.finest = 1e30f;
    for (const projv::Chunk& chunk : scene.chunks) {
        if (!chunk.alive) continue;
        e.lo = glm::min(e.lo, chunk.header.position);
        e.hi = glm::max(e.hi, chunk.header.position + projv::core::vec3(chunk.header.scale));
        if (chunk.header.voxelScale > 0.0f) e.finest = std::min(e.finest, chunk.header.voxelScale);
    }
    if (e.lo.x > e.hi.x) e.lo = e.hi = projv::core::vec3(0.0f);
    if (e.finest > 1e29f) e.finest = 1.0f;
    return e;
}

// Film's state for the headset: its settings, the scene's scale, and each eye's last pose.
struct FilmEyes {
    film::Settings settings;
    film::SceneScale scale;
    projv::core::vec3 sun{0.0f, 1.0f, 0.0f};
    std::array<projv::CameraView, 2> last;
    std::array<int, 2> frames{0, 0};
    std::shared_ptr<projv::ConstructedRenderer> left;   // for the bench's pass names
    std::array<std::shared_ptr<projv::ConstructedRenderer>, 2> eyes;
    bool stereo = true;                                   // each eye's TAA takes the other's image (film::linkStereo)
    float renderScale = film::RENDER_SCALE;              // its G-buffer, of each eye's image
};

// Before each eye draws: film's uniforms for that eye's camera.
void setupFilmEye(projv::Application& app, int eye, const std::shared_ptr<projv::ConstructedRenderer>& renderer) {
    FilmEyes& state = app.world.ctx().get<FilmEyes>();
    const projv::xr::Headset& headset = app.world.ctx().get<projv::xr::Headset>();
    const projv::CameraView& view = headset.eyes[eye];
    projv::CameraView& last = state.last[eye];
    film::Frame frame;
    frame.view = &view;
    frame.position = view.position;
    frame.direction = view.forward;
    frame.sunDirection = state.sun;
    frame.first = state.frames[eye] == 0;
    frame.moved = glm::length(view.position - last.position) > 1e-4f * headset.rig.worldUnitsPerMetre ||
                  glm::dot(glm::normalize(view.forward), glm::normalize(last.forward)) < 0.999999f;
    // The right eye eight frames along the jitter's sixteen points and the noise's seeds: the two eyes' samples
    // fall between each other's, so the stereo pass's second sample is a new one, not the same one again.
    frame.count = state.frames[eye]++ + (eye == 1 ? 8 : 0);
    frame.window = projv::core::vec2(headset.eyeResolution);
    frame.seconds = float(app.time().delta);
    frame.renderScale = state.renderScale;
    film::upload(renderer, frame, state.scale, state.settings, &app.world);
    // VR_STEREO_WEIGHT=<f>: how much of the other eye is taken (film's 0.5). 1 shows the other eye's image wherever
    // both see a surface: what checks the reprojection, since a misplaced one shows as doubled edges.
    static const float stereoWeight = [] {
        const char* v = std::getenv("VR_STEREO_WEIGHT");
        return v ? std::strtof(v, nullptr) : film::STEREO_WEIGHT;
    }();
    if (state.eyes[0] && state.eyes[1]) film::linkStereo(renderer, state.eyes[1 - eye], state.stereo, stereoWeight);
    last = view;
    if (frame.count == 0) {
        // What the display pass will see: filmPrint.w the barrel distortion, filmLens.w the aberration.
        auto value = [&](const char* name) {
            auto it = renderer->resources.uniformValues.find(name);
            projv::core::vec4 v(-1.0f);
            if (it != renderer->resources.uniformValues.end() && it->second.size() >= sizeof(v))
                std::memcpy(&v, it->second.data(), sizeof(v));
            return v;
        };
        const projv::core::vec4 print = value("filmPrint"), lens = value("filmLens");
        projv::core::info("film eye {}: barrel distortion {}, chromatic aberration {}", eye, print.w, lens.w);
    }
}

// Where to stand in a loaded scene: on whatever a ray straight down through its centre meets first.
projv::core::vec3 findSpawn(const projv::Scene& scene) {
    const SceneExtent extent = measure(scene);
    const projv::core::vec3 lo = extent.lo, hi = extent.hi;
    const projv::core::vec3 centre = (lo + hi) * 0.5f;
    projv::core::info("Scene bounds ({:.0f}, {:.0f}, {:.0f}) to ({:.0f}, {:.0f}, {:.0f})", lo.x, lo.y, lo.z, hi.x, hi.y, hi.z);
    const projv::utils::VoxelPick hit =
        // Not exactly vertical: pickVoxel returns a bogus hit (NaN distance) for a ray with a zero component.
        projv::utils::pickVoxel(scene, projv::core::vec3(centre.x, hi.y + 1.0f, centre.z), projv::core::vec3(1e-4f, -1.0f, 1e-4f));
    if (!hit.hit) return projv::core::vec3(centre.x, lo.y, centre.z);
    const projv::ChunkHeader& h = scene.chunks[hit.chunk].header;
    projv::core::info("Spawn ray hit chunk {} at ({:.1f}, {:.1f}, {:.1f}) scale {} voxel {} res {} rot ({:.3f}, {:.3f}, {:.3f}, {:.3f}), "
                      "voxel ({}, {}, {}), distance {:.1f}",
                      hit.chunk, h.position.x, h.position.y, h.position.z, h.scale, h.voxelScale, h.resolution,
                      h.rotation.w, h.rotation.x, h.rotation.y, h.rotation.z, hit.voxelCoord.x, hit.voxelCoord.y,
                      hit.voxelCoord.z, hit.distance);
    const float voxel = h.voxelScale;
    return hit.worldPosition + projv::core::vec3(0.0f, voxel * 0.5f, 0.0f);
}

void startup(projv::Application& app) {
    auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
    auto& mode = app.world.ctx().emplace<Mode>();

    projv::xr::Options options;
    options.applicationName = "ProjectV VR";
    if (g_arguments.sharpen >= 0.0f) options.sharpen = g_arguments.sharpen;
    options.foveation = g_arguments.foveation >= 0.0f ? g_arguments.foveation : g_arguments.film ? 1.0f : 0.0f;
    options.resolutionScale = g_arguments.resolutionScale > 0.0f ? g_arguments.resolutionScale
                            : g_arguments.film                ? 0.6f
                                                              : 1.0f;
    // Film's two eyes take about 13 ms: they fit 72 Hz, not 90 or 120.
    if (g_arguments.film) options.displayRefreshRate = 72.0f;
    mode.vr = projv::xr::prepareXr(app, renderInstance, options);   // before initialize
    if (!mode.vr) projv::core::warn("No headset: running flat.");

    renderInstance.initialize(1280, 720, mode.vr ? "ProjectV VR (left eye)" : "ProjectV VR (no headset)");
    projv::graphics::installPlatform(app, renderInstance);

    auto& scene = app.world.ctx().emplace<projv::Scene>();
    auto& gpuData = app.world.ctx().emplace<projv::GPUData>();
    if (g_arguments.scenePath.empty()) {
        scene = buildScene();
    } else {
        projv::core::info("Loading {}", g_arguments.scenePath);
        scene = projv::utils::loadComposeFromDisk(g_arguments.scenePath);
        mode.start.worldUnitsPerMetre = g_arguments.unitsPerMetre;
        mode.start.position = findSpawn(scene);
        projv::core::info("Starting at ({:.1f}, {:.1f}, {:.1f})", mode.start.position.x, mode.start.position.y,
                          mode.start.position.z);
    }
    gpuData = projv::graphics::createTexturesForScene(scene);

    const projv::graphics::BasicRendererOptions look;
    if (mode.vr && g_arguments.film && !std::filesystem::exists("renderers/film/render.json")) {
        projv::core::warn("No renderers/film beside the binary: drawing with the basic renderer");
        g_arguments.film = false;
    }
    if (mode.vr && g_arguments.film) {
        // Film, one per eye, each with its own histories (TAA, ReSTIR, the sky's accumulation).
        projv::RendererSpecification specification = projv::graphics::loadRendererSpecification("./renderers/film/");
        const bool lean = g_arguments.lean && film::makeLean(specification);
        const bool stereo = g_arguments.stereo && film::addStereoPass(specification);
        const bgfx::ShaderHandle quad = projv::graphics::loadEngineShader("vs_quad");
        std::array<std::shared_ptr<projv::ConstructedRenderer>, 2> eyes = {
            projv::graphics::constructRendererSpecification(specification, quad),
            projv::graphics::constructRendererSpecification(specification, quad)};
        // Sharp eyes, cheap light: the lighting under each eye's image at filmInternal of it, not film's 0.5.
        for (const auto& eye : eyes)
            if (eye) projv::graphics::scaleReducedTargets(eye->resources.textures, g_arguments.filmInternal / film::RENDER_SCALE);
        FilmEyes& state = app.world.ctx().emplace<FilmEyes>();
        state.renderScale = g_arguments.filmInternal;
        // A headset has its own lens: the film's camera effects (distortion, aberration, vignette), depth of
        // field round an autofocus, motion blur and grain (different in each eye) all hurt in it.
        state.settings.post.lens = state.settings.post.vignette = state.settings.post.dof = false;
        state.settings.post.motionBlur = state.settings.post.grain = false;
        // Two eyes in 13.9 ms (72 Hz): the light shafts off, half the ReSTIR neighbours; and by default the lean light
        // and foveation, with which 60% eyes over film's own half-size G-buffer cost about 4.7 ms each on an RTX 3070
        // (Quilez Security; 9.9 with film's full light and no foveation).
        state.settings.shafts = false;
        state.settings.restirNeighbours = 4;
        if (lean) film::leanSettings(state.settings);
        // VR_FILM_VIEW=<n>: one of film's views (G) instead of the image -- 1 the sky light, 2 the direct, 3 the contact
        // AO -- for seeing which part of the light is noisy.
        if (const char* v = std::getenv("VR_FILM_VIEW")) state.settings.view = std::atoi(v);
        state.settings.distortion = 0.0f;   // no barrel distortion, whatever the lens switch says
        state.settings.aberration = 0.0f;
        const SceneExtent extent = measure(scene);
        state.scale.finest = extent.finest;
        state.scale.radius = std::max(glm::length(extent.hi - extent.lo) * 0.5f, 1.0f);
        state.scale.ground = extent.lo.y;
        state.scale.height = extent.hi.y - extent.lo.y;
        // The renderer gallery's default sun: its angle 0.86 rad, toward normalize(-0.5, 0.6) on the ground.
        state.sun = glm::normalize(projv::core::vec3(std::cos(0.86f) * -0.6402f, std::sin(0.86f), std::cos(0.86f) * 0.7682f));
        if (lean) {
            // The emitters' light, flood-filled through the walls (film_flood.h): smooth, and built once.
            const film::FloodLight flood = film::buildFloodLight(scene);
            film::logFloodLight(flood);
            for (const auto& eye : eyes)
                if (eye) film::uploadFloodLight(eye, flood);
        }
        state.left = eyes[0];
        state.eyes = eyes;
        state.stereo = stereo;
        // One exposure for both eyes: the left eye meters, the right uses what it found.
        if (eyes[0] && eyes[1]) film::shareExposure(eyes[0], eyes[1]);
        mode.vr = eyes[0] && eyes[1] && projv::xr::installXr(app, renderInstance, eyes, setupFilmEye);
        if (!mode.vr) {
            projv::core::error("The headset could not be set up; closing.");
            app.closeRequested = true;
            return;
        }
        // Where the player starts, and the scene's scale: without it a scene in tenths of a metre moves a tenth as
        // far as the head does.
        app.world.ctx().get<projv::xr::Headset>().rig = mode.start;
        if (std::getenv("VR_BENCH")) bgfx::setDebug(BGFX_DEBUG_PROFILER);
    } else if (mode.vr) {
        // One renderer per eye. Each needs the look set before it draws.
        std::array<std::shared_ptr<projv::ConstructedRenderer>, 2> eyes = {projv::graphics::createBasicRenderer(),
                                                                            projv::graphics::createBasicRenderer()};
        mode.vr = eyes[0] && eyes[1] &&
                  projv::xr::installXr(app, renderInstance, eyes,
                                       [look](projv::Application&, int, const std::shared_ptr<projv::ConstructedRenderer>& r) {
                                           projv::graphics::setBasicRendererUniforms(r, look);
                                       });
        if (!mode.vr) {
            projv::core::error("The headset could not be set up; closing.");
            app.closeRequested = true;
            return;
        }
        app.world.ctx().get<projv::xr::Headset>().rig = mode.start;
        return;
    }
    // Flat: the basic renderer from where the play space's centre would be, at standing height.
    projv::graphics::installBasicRenderer(app, renderInstance, look);
    auto& camera = app.world.ctx().get<projv::CameraView>();
    camera.position = mode.start.position + projv::core::vec3(0.0f, 1.6f, 0.6f) * mode.start.worldUnitsPerMetre;
    camera.forward = projv::core::vec3(0.0f, -0.2f, -1.0f);
}

// Thumbstick locomotion: walk with the left stick, snap-turn with the right, A/X to reset.
void move(projv::Application& app) {
    auto& mode = app.world.ctx().get<Mode>();
    if (!mode.vr) return;
    auto& headset = app.world.ctx().get<projv::xr::Headset>();
    if (!headset.focused) return;
    projv::xr::Rig& rig = headset.rig;
    const projv::xr::Hand& left = headset.hand(projv::xr::HandSide::Left);
    const projv::xr::Hand& right = headset.hand(projv::xr::HandSide::Right);

    if (left.primaryButton || right.primaryButton) {
        rig = mode.start;
        return;
    }

    // Teleport: the right trigger puts your feet where the right controller's ray meets the scene.
    if (!mode.teleportHeld && right.tracked && right.trigger > 0.8f) {
        mode.teleportHeld = true;
        const projv::core::vec3 aim = right.aimOrientation * projv::core::vec3(0.0f, 0.0f, -1.0f);
        const projv::utils::VoxelPick hit = projv::utils::pickVoxel(app.world.ctx().get<projv::Scene>(), right.aimPosition, aim,
                                                                    200.0f * rig.worldUnitsPerMetre);
        if (hit.hit) {
            // Keep where you stand within the play space: move the rig so the head lands over the hit.
            projv::core::vec3 offset = headset.headPosition - rig.position;
            offset.y = 0.0f;
            const float voxel = app.world.ctx().get<projv::Scene>().chunks[hit.chunk].header.voxelScale;
            rig.position = hit.worldPosition + projv::core::vec3(0.0f, voxel * 0.5f, 0.0f) - offset;
            projv::xr::vibrate(app, projv::xr::HandSide::Right, 0.5f, 0.05f);
        }
    } else if (right.trigger < 0.5f) {
        mode.teleportHeld = false;
    }

    // Fly: the left stick moves along the floor, the way you are looking (its +y forward); clicked, three
    // times as fast. The right stick turns you (x) and lifts you (y).
    const float dt = float(app.time().delta);
    const float metres = rig.worldUnitsPerMetre;
    projv::core::vec3 forward = headset.headOrientation * projv::core::vec3(0.0f, 0.0f, -1.0f);
    forward.y = 0.0f;
    if (glm::dot(forward, forward) > 1e-6f) {
        forward = glm::normalize(forward);
        const projv::core::vec3 sideways(-forward.z, 0.0f, forward.x);
        const float speed = 30.0f * metres * (left.thumbstickClick ? 3.0f : 1.0f);   // 30 m/s
        rig.position += (forward * left.thumbstick.y + sideways * left.thumbstick.x) * speed * dt;
    }
    rig.position.y += right.thumbstick.y * 15.0f * metres * dt;   // 15 m/s up or down

    // Smooth turn about the head, not the play space's centre, so the view turns in place.
    const float x = std::abs(right.thumbstick.x) > 0.15f ? right.thumbstick.x : 0.0f;   // a dead zone
    if (x != 0.0f) {
        const float step = -x * glm::radians(90.0f) * dt;   // 90 degrees a second at full tilt
        const projv::core::quat turn = glm::angleAxis(step, projv::core::vec3(0.0f, 1.0f, 0.0f));
        const projv::core::vec3 head = headset.headPosition;
        rig.position = head + turn * (rig.position - head);
        rig.yaw += step;
    }
}

// Frame timing every 100 frames: in the headset a frame should take the display's period (13.9 ms
// at 72 Hz, 8.3 ms at 120 Hz). Longer, and the runtime is reprojecting stale frames.
void frameStats(projv::Application& app) {
    static double total = 0.0, worst = 0.0;
    static int frames = 0;
    const double ms = app.time().unscaledDelta * 1000.0;
    total += ms;
    worst = std::max(worst, ms);
    // VR_BENCH=1: the GPU time of each renderer pass, one eye's (the last bgfx frame is the right eye).
    static std::array<double, 64> passMs{};
    static double gpuFrameMs = 0.0, cpuFrameMs = 0.0;   // bgfx's whole frame (the last eye's), GPU and CPU
    const bool bench = std::getenv("VR_BENCH") != nullptr;
    if (bench) {
        const bgfx::Stats* stats = bgfx::getStats();
        const double toMs = 1000.0 / double(stats->gpuTimerFreq);
        gpuFrameMs += double(stats->gpuTimeEnd - stats->gpuTimeBegin) * toMs;
        cpuFrameMs += double(stats->cpuTimeEnd - stats->cpuTimeBegin) * 1000.0 / double(stats->cpuTimerFreq);
        for (uint16_t v = 0; v < stats->numViews; ++v)
            if (stats->viewStats[v].view < 64)
                passMs[stats->viewStats[v].view] += double(stats->viewStats[v].gpuTimeEnd - stats->viewStats[v].gpuTimeBegin) * toMs;
    }
    if (++frames == 100) {
        projv::core::info("frames: {:.2f} ms average, {:.2f} ms worst", total / frames, worst);
        if (const projv::xr::Headset* h = app.world.ctx().find<projv::xr::Headset>(); h && std::getenv("VR_BENCH")) {
            const auto& e = h->eyes;
            projv::core::info("head ({:.2f}, {:.2f}, {:.2f}) eyes ({:.2f}, {:.2f}, {:.2f}) ({:.2f}, {:.2f}, {:.2f}) apart {:.3f} units; "
                              "rig ({:.1f}, {:.1f}, {:.1f}) x{}", h->headPosition.x, h->headPosition.y, h->headPosition.z,
                              e[0].position.x, e[0].position.y, e[0].position.z, e[1].position.x, e[1].position.y,
                              e[1].position.z, glm::length(e[0].position - e[1].position), h->rig.position.x,
                              h->rig.position.y, h->rig.position.z, h->rig.worldUnitsPerMetre);
        }
        if (FilmEyes* film = app.world.ctx().find<FilmEyes>(); bench && film && film->left) {
            std::vector<std::pair<double, std::string>> ranked;
            double sum = 0.0;
            for (const auto& pass : film->left->dependencyGraph) {
                const double ms = passMs[pass.renderPassID % 64] / frames;
                sum += ms;
                ranked.push_back({ms, pass.name});
            }
            std::sort(ranked.rbegin(), ranked.rend());
            std::string top;
            for (size_t i = 0; i < std::min<size_t>(ranked.size(), 10); ++i)
                top += fmt::format(" {} {:.2f}", ranked[i].second, ranked[i].first);
            projv::core::info("bench, one eye: {:.2f} ms GPU in passes, {:.2f} ms GPU frame, {:.2f} ms bgfx CPU;{}", sum,
                              gpuFrameMs / frames, cpuFrameMs / frames, top);
        }
        passMs.fill(0.0);
        gpuFrameMs = cpuFrameMs = 0.0;
        total = worst = 0.0;
        frames = 0;
    }
}

void shutdown(projv::Application& app) {
    projv::graphics::destroyGPUData(app.world.ctx().get<projv::GPUData>());
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--no-stereo") g_arguments.stereo = false;
        else if (arg == "--foveation" && i + 1 < argc) g_arguments.foveation = std::strtof(argv[++i], nullptr);
        else if (arg == "--sharpen" && i + 1 < argc) g_arguments.sharpen = std::strtof(argv[++i], nullptr);
        else if (arg == "--film-internal" && i + 1 < argc) g_arguments.filmInternal = std::strtof(argv[++i], nullptr);
        else if (arg == "--renderer" && i + 1 < argc) {
            const std::string name = argv[++i];
            if (name != "film-fast" && name != "film" && name != "basic") {
                std::fprintf(stderr, "Unknown renderer '%s': film-fast, film or basic\n", name.c_str());
                return 1;
            }
            g_arguments.film = name != "basic";
            g_arguments.lean = name == "film-fast";
        }
        else if (arg == "--scale" && i + 1 < argc) g_arguments.resolutionScale = std::strtof(argv[++i], nullptr);
        else if (arg == "--units-per-metre" && i + 1 < argc) g_arguments.unitsPerMetre = std::strtof(argv[++i], nullptr);
        else g_arguments.scenePath = arg.back() == '/' ? arg : arg + "/";
    }
    projv::Application app;
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "move", move);
    app.addSystem(projv::Stage::Update, "frame stats", frameStats);
    app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
    app.run();
    return 0;
}
