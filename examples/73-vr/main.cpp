// ProjectV VR: a voxel sculptor
//
// Sculpt in a headset: a voxel brush in the right hand, an eraser in the left, and a menu of colours and
// sizes over the left hand. A small floating island waits in front of you, generated (terrain.h) in the
// sculpture's own voxels, to carve and paint. It starts in the sandbox's arena (16-sandbox/scene, staged here as arena/), drawn
// for each eye through OpenXR (xr/xr.h). Connect the headset first (WiVRn: `quest-vr`). Plan: docs/plans/xr.md.
//
// What it shows:
//
//   1. xr::prepareXr before RenderInstance::initialize: the runtime creates bgfx's Vulkan device, on the GPU the
//      headset is wired to; two renderers, one per eye, handed to xr::installXr.
//   2. Reading xr::Headset in Update for the controllers, and moving the player by its Rig.
//   3. Editing voxels from the hands: the sculpture is its own component, changed through the edit queue
//      (queueVoxelAdd / queueVoxelRemove, then updateScene; the XR module uploads the change before it draws).
//      What it holds, the strokes and their undo are sculpt.h's, apart from the engine and unit-tested.
//   4. Things that follow the hands -- the tools, the menu, the pointer -- as components of their own, moved every
//      frame by their transform and rebuilt by the voxels that change.
//
// Without a headset the program says why and shows the arena flat, from a fixed camera, with the basic renderer.
//
// Controls (Touch controllers):
//   Right trigger  paint (the dotted sphere at the controller's tip is the brush)
//   Left trigger   erase
//   Y              the menu, over the left hand: point with the right hand, pull its trigger to pick a colour,
//                  the brush's or the eraser's size, Undo or Clear
//   B              undo the last stroke (32 kept)
//   Right stick    left/right turns; up/down grows and shrinks the brush
//   Left stick     flies along the floor the way you look (click: 3x); with the left grip held, up/down rises and sinks
//   A / X          back to the start
//
// Arguments:
//   ./vr                       the arena
//   ./vr <compose folder>      a scene instead, e.g. a Teardown map from TeardownConverter (10 world units per metre,
//                              its default); you start on whatever is under the map's centre
//   --renderer <name>          film-fast (the default): the gallery's film with its lean light (the sky from filtered
//                              probes, the lamps flood-filled through the walls), one per eye; film: film's own light
//                              (ReSTIR GI, reflections), costing about twice as much; basic: the engine's one-pass renderer
//   --scale <f>                each eye's resolution as a fraction of the headset's (default 1; film: 0.6)
//   --foveation <k>            each eye drawn dense in the middle, sparse at the edges (film: 1; 0 off)
//   --sharpen <f>              the eyes' contrast-adaptive sharpening, 0 (off) to 1 (default 0.5)
//   --no-stereo                film without its stereo reprojection (each eye's TAA its own samples only)
//   --film-internal <f>        film's lighting (its G-buffer) as a fraction of each eye's image (default 0.5, film's
//                              own); the image itself stays at --scale
//   --units-per-metre <f>      for a scene at another scale (the arena: 1; a folder: 10)
//   --empty                    no island: start from nothing
//   Close the window, or quit from the headset's menu, to exit
//
// Testing without a headset: PROJV_XR_SIMULATE=1 VR_SELFTEST=1 ./vr --renderer basic -- scripted hands paint, erase,
// use the menu and undo, each step checked; the exit status says whether all passed.

#include <algorithm>
#include <chrono>
#include <csignal>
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
#include "utils/editing.h"
#include "utils/picking.h"
#include "utils/scene_query.h"
#include "utils/material.h"
#include "utils/voxel_management.h"
#include "xr/xr.h"

#include "film.h"   // examples/shared: the gallery's film renderer's uniforms
#include "sculpt.h"
#include "terrain.h"

namespace {

using projv::core::quat;
using projv::core::vec2;
using projv::core::vec3;

// What the command line asked for.
struct Arguments {
    std::string scenePath;              // empty: the arena
    bool film = true;                   // else the basic renderer
    bool stereo = true;                 // film's stereo reprojection (--no-stereo: off)
    bool lean = true;                   // film-fast: film's lean light (--renderer film: film's own, ReSTIR GI and all)
    float sharpen = -1.0f;              // the eyes' sharpening, 0..1; below 0: xr::Options' default
    float foveation = -1.0f;            // below 0: film 1, basic 0
    float resolutionScale = 0.0f;       // 0: the renderer's default
    float filmInternal = 0.5f;          // film's G-buffer, of each eye's image (its own ratio: its reconstruction and
                                        // TAA are built for 2x; 0.25 under a headset was soft and unstable)
    float unitsPerMetre = 0.0f;         // 0: the arena's 1 (it is in metres), a folder's 10 (Teardown's maps)
    bool island = true;                 // the starting island (--empty: none; the self-test starts empty)
};
Arguments g_arguments;

// Whether the program is in the headset or flat on the desktop, and where the player starts.
struct Mode {
    bool vr = false;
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

// ---- The sculptor -------------------------------------------------------------------------------

using VoxelMap = std::unordered_map<projv::core::ivec3, uint32_t, sculpt::VoxelHash>;

constexpr float SCULPT_VOXEL  = 0.01f;    // metres: the sculpture's voxels
constexpr float TIP           = 0.08f;    // metres out along the controller's aim: where a tool works
constexpr float HANDLE_VOXEL  = 0.005f;   // the handle, HANDLE of these (8 cm): from the aim to the tip
constexpr float PANEL_VOXEL   = 0.006f;   // the menu, PANEL of these (38 cm)
constexpr float POINTER_VOXEL = 0.008f;   // the pointer, up to POINTER - 1 of these (50 cm)
constexpr int   POINTER       = 64;
// The starting island (terrain.h), in sculpture voxels: its rim this high above the floor, its near coast this far ahead.
constexpr int   ISLAND_RIM_HEIGHT = 85;
constexpr int   ISLAND_REACH      = 25;

// A component that follows something -- a hand, the menu -- and the voxels it shows, rebuilt by the ones that change.
struct Model {
    projv::ComponentHandle handle = projv::INVALID_COMPONENT_HANDLE;
    VoxelMap shown;
};

struct Sculptor {
    sculpt::Sculpture sculpture;
    projv::ComponentHandle component = projv::INVALID_COMPONENT_HANDLE;   // the sculpture's voxels
    vec3 origin{0.0f};       // where its voxel (0, 0, 0)'s corner is, world units
    float voxel = 1.0f;      // its voxel, world units
    float metres = 1.0f;     // world units a metre
    std::array<Model, 2> handles, tools;   // by HandSide
    Model menu, pointer;
    float brushRadius = sculpt::SIZES[1];  // sculpture voxels
    float eraserRadius = sculpt::SIZES[1];
    sculpt::MenuState menuState{0, 1, 1, -1};
    bool menuOpen = false;
    float pointerLength = 0.0f;            // world units to what the pointer is on, 0 when nothing
    std::array<bool, 2> stroking{false, false};
    std::array<vec3, 2> lastTip{vec3(0.0f), vec3(0.0f)};   // sculpture voxels
    bool lastY = false, lastB = false, lastTrigger = false;
};

// Queues `changes` into a component's edit queue; updateScene applies them, the XR module uploads them.
void queueChanges(projv::Scene& scene, projv::ComponentHandle handle, const std::vector<sculpt::Change>& changes) {
    if (changes.empty()) return;
    std::vector<projv::PendingVoxelOp> removes;
    const std::vector<projv::PendingVoxelOp> adds = sculpt::toOps(changes, &removes);
    if (!adds.empty()) projv::utils::queueVoxelAdd(scene, handle, adds);
    if (!removes.empty()) projv::utils::queueVoxelRemove(scene, handle, removes);
}

Model newModel(projv::Scene& scene, const char* name, uint32_t resolution, float voxel) {
    return Model{projv::utils::addComponent(scene, projv::ComponentKind::Chunk, name, projv::INVALID_COMPONENT_HANDLE, resolution, voxel), {}};
}

void show(projv::Scene& scene, Model& model, VoxelMap next) {
    queueChanges(scene, model.handle, sculpt::diff(model.shown, next));
    model.shown = std::move(next);
}

void place(projv::Scene& scene, const Model& model, vec3 position, quat rotation, float scale = 1.0f) {
    projv::utils::setComponentTransform(scene, model.handle, position, rotation, scale);
}

// The sculpture and the models that follow the hands, all empty, in the scene before its first upload.
void createSculptor(projv::Application& app, projv::Scene& scene, const projv::xr::Rig& start) {
    Sculptor& s = app.world.ctx().emplace<Sculptor>();
    s.metres = start.worldUnitsPerMetre;
    s.voxel = SCULPT_VOXEL * s.metres;
    s.origin = start.position;
    // A 64-voxel chunk (64 cm) that the edit queue turns into a grid of them as the sculpture grows past it, either way.
    s.component = projv::utils::addComponent(scene, projv::ComponentKind::Chunk, "sculpture", projv::INVALID_COMPONENT_HANDLE, 64, s.voxel);
    projv::utils::setComponentTransform(scene, s.component, s.origin, quat(1.0f, 0.0f, 0.0f, 0.0f), 1.0f);
    if (g_arguments.island) {
        // The island ahead of where you stand (-z), its rim at your waist, its near coast within reach.
        const auto started = std::chrono::steady_clock::now();
        const sculpt::IslandShape shape;
        const sculpt::ivec3 place(0, ISLAND_RIM_HEIGHT - shape.rim, -(shape.radius + ISLAND_REACH));
        VoxelMap piece;
        for (const auto& [v, colour] : sculpt::islandVoxels(shape)) piece.emplace(v + place, colour);
        queueChanges(scene, s.component, s.sculpture.load(piece));
        projv::utils::updateScene(scene);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        projv::core::info("The island: {} voxels in {:.0f} ms", s.sculpture.size(), ms);
    }
    const char* handleNames[2] = {"left handle", "right handle"};
    const char* toolNames[2] = {"eraser", "brush"};
    for (int i = 0; i < 2; ++i) {
        s.handles[i] = newModel(scene, handleNames[i], sculpt::HANDLE, HANDLE_VOXEL * s.metres);
        s.tools[i] = newModel(scene, toolNames[i], sculpt::TOOL, s.voxel);
    }
    s.menu = newModel(scene, "menu", sculpt::PANEL, PANEL_VOXEL * s.metres);
    s.pointer = newModel(scene, "pointer", POINTER, POINTER_VOXEL * s.metres);
}

// Where a tool works: TIP out along the controller's aim.
vec3 tipOf(const projv::xr::Hand& hand, float metres) {
    return hand.aimPosition + hand.aimOrientation * vec3(0.0f, 0.0f, -TIP * metres);
}

// The menu's panel over the left hand: standing in the controller's grip plane, its face (+z) toward you, its
// lowest row 5 cm above the grip.
struct PanelPose {
    vec3 origin{0.0f};
    quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    float voxel = 1.0f;
};

PanelPose panelPose(const Sculptor& s, const projv::xr::Hand& left) {
    PanelPose pose;
    pose.voxel = PANEL_VOXEL * s.metres;
    pose.rotation = left.gripOrientation;
    pose.origin = left.gripPosition +
                  pose.rotation * vec3(-sculpt::PANEL * 0.5f * pose.voxel, 0.05f * s.metres - sculpt::PLATE_BOTTOM * pose.voxel, 0.0f);
    return pose;
}

// A point on the panel's face (panel voxels) in the world: the buttons' face is z = 2.
vec3 panelPoint(const PanelPose& pose, vec2 p) {
    return pose.origin + pose.rotation * (vec3(p, 2.0f) * pose.voxel);
}

// Where a ray meets the panel's face, in panel voxels, and how far along it (world units). False when it points away.
bool pointAt(const PanelPose& pose, vec3 origin, vec3 direction, vec2& point, float& distance) {
    const quat inverse = glm::inverse(pose.rotation);
    const vec3 o = inverse * (origin - pose.origin) / pose.voxel;
    const vec3 d = inverse * direction;
    if (d.z > -1e-4f) return false;
    const float t = (2.0f - o.z) / d.z;
    if (t <= 0.0f) return false;
    point = vec2(o + d * t);
    distance = t * pose.voxel;
    return true;
}

void select(projv::Application& app, Sculptor& s, int index) {
    const sculpt::Button& button = sculpt::menuButtons()[size_t(index)];
    projv::Scene& scene = app.world.ctx().get<projv::Scene>();
    switch (button.kind) {
        case sculpt::ButtonKind::Colour: s.menuState.colour = button.index; break;
        case sculpt::ButtonKind::BrushSize:
            s.brushRadius = sculpt::SIZES[size_t(button.index)];
            s.menuState.brushSize = button.index;
            break;
        case sculpt::ButtonKind::EraserSize:
            s.eraserRadius = sculpt::SIZES[size_t(button.index)];
            s.menuState.eraserSize = button.index;
            break;
        case sculpt::ButtonKind::Undo: queueChanges(scene, s.component, s.sculpture.undo()); break;
        case sculpt::ButtonKind::Clear: queueChanges(scene, s.component, s.sculpture.clear()); break;
    }
    projv::xr::vibrate(app, projv::xr::HandSide::Right, 0.4f, 0.03f);
}

// The hands' tools and handles, the menu and the pointer: placed every frame, rebuilt when what they show changes.
void updateModels(Sculptor& s, projv::Scene& scene, const projv::xr::Headset& headset) {
    const uint32_t eraserColour = projv::packColor({240, 110, 140});
    const uint32_t handleColour = projv::packColor({60, 62, 70});
    for (int i = 0; i < 2; ++i) {
        const projv::xr::Hand& hand = headset.hands[i];
        if (!hand.tracked) {
            show(scene, s.handles[i], {});
            show(scene, s.tools[i], {});
            continue;
        }
        const bool brush = i == int(projv::xr::HandSide::Right);
        const uint32_t colour = brush ? sculpt::paletteColour(s.menuState.colour) : eraserColour;
        const vec3 tip = tipOf(hand, s.metres);
        // The handle: from the tip back along +z to the aim's origin, centred on the aim's axis.
        const float hv = HANDLE_VOXEL * s.metres;
        show(scene, s.handles[i], sculpt::handleVoxels(handleColour, colour));
        place(scene, s.handles[i], tip + hand.aimOrientation * vec3(-8.0f * hv, -8.0f * hv, 0.0f), hand.aimOrientation);
        // The tool: rings the tool's radius, scaled from TOOL_SHELL voxels of the sculpture's size.
        const float radius = brush ? s.brushRadius : s.eraserRadius;
        const float scale = radius / sculpt::TOOL_SHELL;
        show(scene, s.tools[i], sculpt::toolVoxels(colour, colour));
        place(scene, s.tools[i], tip - vec3(sculpt::TOOL * 0.5f) * s.voxel * scale, quat(1.0f, 0.0f, 0.0f, 0.0f), scale);
    }

    const projv::xr::Hand& left = headset.hand(projv::xr::HandSide::Left);
    const projv::xr::Hand& right = headset.hand(projv::xr::HandSide::Right);
    if (s.menuOpen && left.tracked) {
        show(scene, s.menu, sculpt::menuVoxels(s.menuState));
        const PanelPose pose = panelPose(s, left);
        place(scene, s.menu, pose.origin, pose.rotation);
    } else {
        show(scene, s.menu, {});
    }
    if (s.menuOpen && right.tracked) {
        // A line out of the right hand's aim, to what it is on (or 30 cm), yellow over a button.
        const float pv = POINTER_VOXEL * s.metres;
        const int length = std::clamp(int(s.pointerLength > 0.0f ? s.pointerLength / pv : 0.3f * s.metres / pv), 1, POINTER - 1);
        const uint32_t colour = s.menuState.hovered >= 0 ? projv::packColor({255, 220, 60}) : projv::packColor({240, 240, 240});
        VoxelMap line;
        for (int k = 0; k < length; ++k) line[projv::core::ivec3(POINTER / 2, POINTER / 2, POINTER - 1 - k)] = colour;
        show(scene, s.pointer, std::move(line));
        place(scene, s.pointer, right.aimPosition + right.aimOrientation * vec3(-(POINTER / 2 + 0.5f) * pv, -(POINTER / 2 + 0.5f) * pv, -POINTER * pv),
              right.aimOrientation);
    } else {
        show(scene, s.pointer, {});
    }
}

// "sculpt", Update: the tools, the menu and undo, from the controllers.
void sculptSystem(projv::Application& app) {
    const Mode& mode = app.world.ctx().get<Mode>();
    Sculptor* sculptor = app.world.ctx().find<Sculptor>();
    if (!mode.vr || !sculptor) return;
    Sculptor& s = *sculptor;
    projv::Scene& scene = app.world.ctx().get<projv::Scene>();
    const projv::xr::Headset& headset = app.world.ctx().get<projv::xr::Headset>();
    const projv::xr::Hand& left = headset.hand(projv::xr::HandSide::Left);
    const projv::xr::Hand& right = headset.hand(projv::xr::HandSide::Right);
    const float dt = float(app.time().delta);
    const bool input = headset.focused;

    // Y opens and closes the menu; B undoes.
    const bool y = input && left.secondaryButton, b = input && right.secondaryButton;
    if (y && !s.lastY) {
        s.menuOpen = !s.menuOpen;
        projv::xr::vibrate(app, projv::xr::HandSide::Left, 0.3f, 0.03f);
    }
    if (b && !s.lastB) {
        queueChanges(scene, s.component, s.sculpture.undo());
        projv::xr::vibrate(app, projv::xr::HandSide::Right, 0.3f, 0.03f);
    }
    s.lastY = y;
    s.lastB = b;

    // The right stick's y grows and shrinks the brush, by 4.5x a second at full tilt, 1 to 40 cm.
    if (input && std::abs(right.thumbstick.y) > 0.3f) {
        s.brushRadius = std::clamp(s.brushRadius * std::exp(right.thumbstick.y * 1.5f * dt), sculpt::MIN_RADIUS, sculpt::MAX_RADIUS);
        s.menuState.brushSize = -1;
    }

    // The trigger, with some hysteresis so a half-pull does not flicker.
    const bool trigger = input && right.trigger > (s.lastTrigger ? 0.4f : 0.6f);
    const bool pressed = trigger && !s.lastTrigger;
    s.lastTrigger = trigger;

    // Over the menu the right hand points; its trigger picks.
    s.menuState.hovered = -1;
    s.pointerLength = 0.0f;
    if (s.menuOpen && left.tracked && right.tracked) {
        const PanelPose pose = panelPose(s, left);
        vec2 point;
        float distance = 0.0f;
        if (pointAt(pose, right.aimPosition, right.aimOrientation * vec3(0.0f, 0.0f, -1.0f), point, distance) &&
            distance < 2.0f * s.metres) {
            s.menuState.hovered = sculpt::menuHit(point);
            if (point.x >= 0.0f && point.y >= float(sculpt::PLATE_BOTTOM) && point.x < float(sculpt::PANEL) && point.y < float(sculpt::PANEL))
                s.pointerLength = distance;
        }
        if (pressed && s.menuState.hovered >= 0) select(app, s, s.menuState.hovered);
    }

    // Strokes: the right hand paints, the left erases, each a sphere at its tip and along the way since last frame.
    // Both at once are one stroke: one undo.
    const bool active[2] = {input && !s.menuOpen && left.tracked && left.trigger > 0.5f,
                            input && !s.menuOpen && right.tracked && trigger};
    if ((active[0] || active[1]) && !s.sculpture.inStroke()) s.sculpture.beginStroke();
    std::vector<sculpt::Change> changes;
    for (int i = 0; i < 2; ++i) {
        if (!active[i]) {
            s.stroking[i] = false;
            continue;
        }
        const bool brush = i == int(projv::xr::HandSide::Right);
        const vec3 tip = (tipOf(headset.hands[i], s.metres) - s.origin) / s.voxel;
        const float radius = brush ? s.brushRadius : s.eraserRadius;
        const uint32_t colour = brush ? sculpt::paletteColour(s.menuState.colour) : 0u;
        std::vector<sculpt::Change> c = s.stroking[i] ? s.sculpture.segment(s.lastTip[i], tip, radius, colour)
                                                      : s.sculpture.stamp(tip, radius, colour);
        if (!c.empty()) projv::xr::vibrate(app, projv::xr::HandSide(i), 0.08f, 0.02f);
        changes.insert(changes.end(), c.begin(), c.end());
        s.stroking[i] = true;
        s.lastTip[i] = tip;
    }
    if (!active[0] && !active[1] && s.sculpture.inStroke()) s.sculpture.endStroke();
    queueChanges(scene, s.component, changes);

    updateModels(s, scene, headset);
    projv::utils::updateScene(scene);   // the XR module uploads what changed before it draws
}

// ---- The self-test (VR_SELFTEST=1, with PROJV_XR_SIMULATE=1) -----------------------------------
//
// Scripted hands, written into Headset before "sculpt" reads it: a stroke, half of it erased, the menu opened, a
// colour, a size and Undo picked from it, the menu closed, a stroke in the new colour, B to undo it. Each step is
// checked against the sculpture -- what sculpt.h holds, and what the engine's component holds.

struct SelfTest {
    int frame = 0;
    int failures = 0;
    int checks = 0;
    size_t painted = 0, erased = 0;
    double strokeMs = 0.0, strokeWorstMs = 0.0;   // frame times during the big stroke
};
int g_exitCode = 0;

void expect(SelfTest& t, bool ok, const char* what) {
    ++t.checks;
    if (ok) {
        projv::core::info("selftest: ok   {}", what);
    } else {
        ++t.failures;
        projv::core::error("selftest: FAIL {}", what);
    }
}

void selfTestSystem(projv::Application& app) {
    SelfTest* test = app.world.ctx().find<SelfTest>();
    Sculptor* sculptor = app.world.ctx().find<Sculptor>();
    if (!test || !sculptor || !app.world.ctx().get<Mode>().vr) return;
    SelfTest& t = *test;
    Sculptor& s = *sculptor;
    projv::xr::Headset& headset = app.world.ctx().get<projv::xr::Headset>();
    const projv::Scene& scene = app.world.ctx().get<projv::Scene>();
    const int f = t.frame++;
    const float m = s.metres;
    const vec3 head = headset.headPosition;
    const quat level(1.0f, 0.0f, 0.0f, 0.0f);

    headset.focused = true;
    projv::xr::Hand& left = headset.hands[size_t(projv::xr::HandSide::Left)];
    projv::xr::Hand& right = headset.hands[size_t(projv::xr::HandSide::Right)];
    left = projv::xr::Hand{};
    right = projv::xr::Hand{};
    left.tracked = right.tracked = true;
    left.gripPosition = left.aimPosition = head + vec3(-0.2f, -0.35f, -0.35f) * m;
    right.gripPosition = right.aimPosition = head + vec3(0.2f, -0.3f, -0.4f) * m;

    const uint32_t engineCount = projv::utils::getComponentVoxelCount(scene, s.component);
    auto pointAtButton = [&](sculpt::ButtonKind kind, int index) {
        const auto& buttons = sculpt::menuButtons();
        for (const sculpt::Button& b : buttons)
            if (b.kind == kind && b.index == index) {
                const PanelPose pose = panelPose(s, left);
                const vec2 centre = (vec2(b.lo) + vec2(b.hi) + 1.0f) * 0.5f;
                right.aimOrientation = right.gripOrientation = pose.rotation;
                right.aimPosition = right.gripPosition = panelPoint(pose, centre) + pose.rotation * vec3(0.0f, 0.0f, 0.3f * m);
            }
    };
    auto stroke = [&](projv::xr::Hand& hand, float from, float to, float height, int first, int last) {
        const float a = float(f - first) / float(last - first);
        hand.aimPosition = hand.gripPosition = head + vec3(glm::mix(from, to, a), height, -0.5f) * m;
        hand.trigger = 1.0f;
    };

    if (f >= 30 && f < 60) stroke(right, -0.2f, 0.2f, -0.2f, 30, 59);
    if (f == 62) {
        t.painted = s.sculpture.size();
        expect(t, t.painted > 0, "the right trigger paints");
        bool white = true;
        for (const auto& [v, colour] : s.sculpture.voxels()) white = white && colour == sculpt::paletteColour(0);
        expect(t, white, "in the first colour");
        expect(t, engineCount == t.painted, "the engine's component holds the stroke");
        expect(t, projv::utils::getComponentVoxelCount(scene, s.tools[1].handle) > 0, "the brush is drawn");
        expect(t, projv::utils::getComponentVoxelCount(scene, s.handles[0].handle) > 0, "the left hand is drawn");
    }
    if (f >= 70 && f < 90) stroke(left, 0.0f, 0.25f, -0.2f, 70, 89);
    if (f == 92) {
        t.erased = s.sculpture.size();
        expect(t, t.erased > 0 && t.erased < t.painted, "the left trigger erases part of it");
        expect(t, engineCount == t.erased, "the engine's component lost the erased voxels");
    }
    if (f == 100) left.secondaryButton = true;
    if (f == 105) {
        expect(t, s.menuOpen, "Y opens the menu");
        expect(t, engineCount == t.erased, "...without painting");
        expect(t, projv::utils::getComponentVoxelCount(scene, s.menu.handle) > 0, "the menu is drawn");
    }
    if (f >= 110 && f < 116) pointAtButton(sculpt::ButtonKind::Colour, 4);
    if (f == 112) right.trigger = 1.0f;
    if (f == 116) expect(t, s.menuState.colour == 4, "pointing at a colour and pulling the trigger picks it");
    if (f >= 120 && f < 126) pointAtButton(sculpt::ButtonKind::BrushSize, 3);
    if (f == 121) expect(t, s.menuState.hovered >= 0, "the pointer is on a button");
    if (f == 122) right.trigger = 1.0f;
    if (f == 126) expect(t, s.brushRadius == sculpt::SIZES[3], "...and a size");
    if (f >= 130 && f < 136) pointAtButton(sculpt::ButtonKind::Undo, 0);
    if (f == 132) right.trigger = 1.0f;
    if (f == 138) expect(t, s.sculpture.size() == t.painted && engineCount == t.painted, "the menu's Undo puts the erased voxels back");
    if (f == 140) left.secondaryButton = true;
    if (f == 145) {
        expect(t, !s.menuOpen, "Y closes the menu");
        expect(t, projv::utils::getComponentVoxelCount(scene, s.menu.handle) == 0, "...and it is no longer drawn");
    }
    if (f >= 150 && f < 170) stroke(right, -0.2f, 0.2f, -0.45f, 150, 169);
    if (f > 150 && f <= 171) {   // the frames that drew the stroke's edits
        const double ms = app.time().unscaledDelta * 1000.0;
        t.strokeMs += ms / 21.0;
        t.strokeWorstMs = std::max(t.strokeWorstMs, ms);
    }
    if (f == 172) {
        size_t red = 0;
        for (const auto& [v, colour] : s.sculpture.voxels()) red += colour == sculpt::paletteColour(4);
        expect(t, red > 0 && s.sculpture.size() > t.painted, "a stroke in the picked colour");
        expect(t, s.sculpture.size() - t.painted > t.painted, "...at the picked size, thicker than the first");
        expect(t, engineCount == s.sculpture.size(), "the engine's component holds it");
    }
    if (f == 180) right.secondaryButton = true;
    if (f == 184) expect(t, s.sculpture.size() == t.painted && engineCount == t.painted, "B undoes the stroke");
#ifdef SIGUSR1
    // With PROJV_XR_CAPTURE=<dir>, both eyes saved with the menu open and pointed at (VR_SELFTEST_CAPTURE_LATE=1: after
    // the second stroke).
    if (f == (std::getenv("VR_SELFTEST_CAPTURE_LATE") ? 175 : 124) && std::getenv("PROJV_XR_CAPTURE")) std::raise(SIGUSR1);
#endif
    if (f == 190) {
        projv::core::info("selftest: frames during the 30 cm stroke {:.2f} ms average, {:.2f} ms worst", t.strokeMs, t.strokeWorstMs);
        projv::core::info("selftest: {} of {} checks passed", t.checks - t.failures, t.checks);
        g_exitCode = t.failures == 0 ? 0 : 1;
        app.closeRequested = true;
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
    const bool arena = g_arguments.scenePath.empty();
    const std::string path = arena ? std::string("arena/") : g_arguments.scenePath;
    projv::core::info("Loading {}", path);
    scene = projv::utils::loadComposeFromDisk(path);
    if (scene.chunks.empty()) projv::core::warn("{} has no voxels: sculpting in the void", path);
    mode.start.worldUnitsPerMetre = g_arguments.unitsPerMetre > 0.0f ? g_arguments.unitsPerMetre : arena ? 1.0f : 10.0f;
    mode.start.position = findSpawn(scene);
    projv::core::info("Starting at ({:.1f}, {:.1f}, {:.1f})", mode.start.position.x, mode.start.position.y,
                      mode.start.position.z);
    createSculptor(app, scene, mode.start);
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

// Thumbstick locomotion: fly with the left stick (rise and sink with the left grip held), turn with the right's
// x (its y is the brush's size: sculptSystem), A/X to go back to the start.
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

    // Fly: the left stick moves along the floor, the way you are looking (its +y forward), 3 m/s; clicked, three
    // times as fast. With the left grip held its y rises and sinks instead.
    const float dt = float(app.time().delta);
    const float metres = rig.worldUnitsPerMetre;
    const float speed = 3.0f * metres * (left.thumbstickClick ? 3.0f : 1.0f);
    if (left.squeeze > 0.5f) {
        rig.position.y += left.thumbstick.y * speed * dt;
    } else {
        vec3 forward = headset.headOrientation * vec3(0.0f, 0.0f, -1.0f);
        forward.y = 0.0f;
        if (glm::dot(forward, forward) > 1e-6f) {
            forward = glm::normalize(forward);
            const vec3 sideways(-forward.z, 0.0f, forward.x);
            rig.position += (forward * left.thumbstick.y + sideways * left.thumbstick.x) * speed * dt;
        }
    }

    // Smooth turn about the head, not the play space's centre, so the view turns in place.
    const float x = std::abs(right.thumbstick.x) > 0.3f ? right.thumbstick.x : 0.0f;   // a dead zone
    if (x != 0.0f) {
        const float step = -x * glm::radians(90.0f) * dt;   // 90 degrees a second at full tilt
        const quat turn = glm::angleAxis(step, vec3(0.0f, 1.0f, 0.0f));
        const vec3 head = headset.headPosition;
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
        else if (arg == "--empty") g_arguments.island = false;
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
    if (const char* v = std::getenv("VR_SELFTEST"); v && v[0] == '1') {
        app.world.ctx().emplace<SelfTest>();
        g_arguments.island = false;   // its checks count the sculpture's voxels from nothing
        app.addSystem(projv::Stage::Update, "selftest", selfTestSystem, {.before = "sculpt"});
    }
    app.addSystem(projv::Stage::Update, "move", move);
    app.addSystem(projv::Stage::Update, "sculpt", sculptSystem);
    app.addSystem(projv::Stage::Update, "frame stats", frameStats);
    app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
    app.run();
    return g_exitCode;
}
