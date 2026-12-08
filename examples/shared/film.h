// The renderer gallery's film renderer (examples/30-renderers/renderers/film/): its per-frame uniforms, for
// every program that draws with it, so they draw it the same way. Direct light only -- a soft sun and the
// sky, the sky's occlusion traced -- and a film's look on top. Plan: docs/plans/film-renderer.md.
//
//     film::install(renderInstance, slot);            // at startup, from the binary's directory
//     film::upload(renderer, frame, scene, settings, &world);   // each frame
//
// The folder is the gallery's, staged beside each binary that uses it as renderers/film/ (its resources.json
// names its shaders there); the gallery compiles its shaders. Much of it is restir_pt.h's, copied: the
// gallery's renderers each read alone.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cmath>
#include <filesystem>
#include <memory>
#include <vector>

#include "core/log.h"
#include "core/math.h"
#include "core/world.h"
#include "graphics/disk_io.h"
#include "graphics/engine_shaders.h"
#include "graphics/camera.h"
#include "graphics/manage_resources.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "voxel_renderer.h"
#include "film_emitters.h"

namespace film {
    using projv::core::vec2;
    using projv::core::vec3;
    using projv::core::vec4;

    // The light (plan D3-D6b).
    constexpr float SUN_HALF_ANGLE = 0.04f;          // radians: twice restir-pt's disc, so penumbrae are wide (D3)
    constexpr float SUN_OVERCAST_HALF_ANGLE = 0.15f; // ...widened by cloud to this under a closed deck
    constexpr float SKY_REACH_VOXELS = 64.0f;        // how far a sky ray looks, in the finest voxels (D4)
    constexpr float SKY_HISTORY = 64.0f;             // frames the sky's light is averaged over, at most
    constexpr float GROUND_BOUNCE = 1.0f;            // the ground bounce's strength: 1 the sun's light as it is (D6b)
    constexpr float CONTACT_AO_VOXELS = 4.0f;        // the contact AO's radius scale, finest voxels: ssao.frag's
                                                     // two scales are half and twice it (2 and 8 voxels) (D5)
    constexpr float CONTACT_AO = 0.8f;               // how far it darkens the sky light
    // ReSTIR GI on the sky's light (D10; gi_sample, gi_spatial): a reservoir's M at most (its age, in
    // candidates), the neighbours the spatial reuse draws and the disc it draws them from, in render texels.
    constexpr float RESTIR_M_CAP = 32.0f;
    constexpr int   RESTIR_NEIGHBOURS = 8;
    constexpr float RESTIR_RADIUS = 16.0f;   // lighting texels (32 render texels)
    // The sky probes (D11; sky_probes): how far past the near rays they look, in the finest voxels, and the
    // frames their far visibility is averaged over.
    constexpr float FAR_REACH_VOXELS = 512.0f;
    constexpr float SPECULAR_BLUR = 1.0f;            // the glossy reflection's spread, times the lobe's own
    constexpr int   DI_CANDIDATES = 8;               // emitters drawn a texel a frame (di_sample; D13)
    // The least light an emitter may give a point to be drawn there, as a share of what the sun gives a white
    // surface (di_light.sc's filmLightTargetAt): one glowing voxel reaches ~10 m in daylight, any distance at night.
    constexpr float DI_FLOOR = 1.0e-4f;
    // Every material's least glossiness: a little specular everywhere -- the sun's highlight and the sky's
    // sheen. Under reflect.frag's 0.3, so it adds no screen-space reflections (from 0.3 every texel reflects,
    // and pays for it).
    constexpr float BASE_GLOSS = 0.25f;
    // Foliage (D14): the glow of light through leaves (materials with transmission 0.25 and up), Santa Fe's
    // leaf light in this look. 0 turns all of it off: no wrap, no glow, no light through leaves or grass.
    constexpr float LEAF_GLOW = 0.6f;
    // The camera hit's sun ray is traced coarse past this many finest voxels (gbuffer; film_trace.sc's
    // filmPreset.z): far penumbrae are wide and soft anyway, and the exact march cost most of the G-buffer.
    constexpr float CAMERA_SHADOW_LOD_VOXELS = 64.0f;
    constexpr float PROBE_HISTORY = 32.0f;
    // The film chain (D7; display.frag), in its order. Lens: the barrel distortion (the corners' extra
    // magnification) and the chromatic aberration at the corners, pixels at 1080 lines. The film's scatter:
    // halation (its glow against the highlight's own brightness) and the bloom's share. The vignette. The
    // print: its contrast (the sigmoid's slope per stop of exposure) and its split tone. The grain and its
    // clumps' size. The depth of field: the blur's radius at 1080 lines, far from the focus. And the
    // reconstruction's pixel (softer edges), the motion blur's shutter and longest streak.
    constexpr float DISTORTION = 0.03f;
    constexpr float ABERRATION_PIXELS = 2.5f;
    constexpr float HALATION = 0.5f;
    constexpr float BLOOM = 0.3f;
    constexpr float VIGNETTE = 0.3f;
    constexpr float PRINT_CONTRAST = 1.3f;
    constexpr float SPLIT_TONE = 0.5f;
    constexpr float GRAIN = 0.015f;
    constexpr float GRAIN_PIXELS = 1.6f;
    constexpr float DOF_PIXELS = 2.5f;
    constexpr float SOFTNESS = 1.6f;
    constexpr float SHUTTER = 0.5f;
    constexpr float BLUR_PIXELS = 12.0f;
    // The fog, the haze and the shafts: restir-pt's.
    constexpr float SHAFT_STRENGTH = 0.2f;
    constexpr float SHAFT_FALLOFF_VOXELS = 48.0f;
    constexpr float SHAFT_PHASE_G = 0.6f;
    constexpr float SHAFT_HISTORY = 4.0f;
    constexpr float SUN_JUMP_DEGREES = 2.0f;
    constexpr float AIR_DEPTH = 2.0f;
    constexpr float AIR_HEIGHT = 0.5f;
    constexpr float AIR_SHAFT_STRENGTH = 0.12f;
    constexpr float NORMAL_BLUR = 0.1f;
    constexpr int   VIEWS = 7;
    constexpr float RENDER_SCALE = 0.5f;             // its G-buffer, each way; resources.json's 0.5 targets

    // The probe grid (docs/plans/probe-lighting.md): a box of probes in world space that carries the indirect light
    // -- the sky's, the bounce's and the emitters' -- in place of the per-pixel ReSTIR GI and DI. Off by default.
    // The atlas holds PROBE_ATLAS_WIDTH x PROBE_ATLAS_HEIGHT probes: dims.x x dims.y a z layer, layers side by side.
    constexpr int PROBE_ATLAS_WIDTH = 2048, PROBE_ATLAS_HEIGHT = 1024;
    struct ProbeVolume {
        bool  on = false;
        vec3  origin{0.0f};       // the probe (0,0,0)'s position
        float spacing = 0.1f;     // world units between probes
        int   dims[3] = {0, 0, 0};
        int   rays = 24;          // an update's rays (at most 64)
        int   budget = 1536;      // probe updates a frame, about (rock and first fills aside): the bands' periods are
                                  // slowed by a power of two until the expected count fits (probeSlowdown)
        float blend = 0.08f;      // the least an update blends into a probe's history
        float reach = 8.0f;       // a probe ray's reach, world units
        // The z layers an atlas row holds, and whether the grid fits the atlas at all.
        int layers() const { return dims[0] > 0 ? PROBE_ATLAS_WIDTH / dims[0] : 0; }
        bool fits() const {
            const int l = layers();
            return dims[0] > 0 && dims[1] > 0 && dims[2] > 0 && l > 0 && ((dims[2] + l - 1) / l) * dims[1] <= PROBE_ATLAS_HEIGHT;
        }
    };

    // The factor probe_update slows its distance bands' periods (4, 16 and 64 frames within 1.5, 4 and beyond) by:
    // the least power of two that keeps the expected updates a frame within the budget. Counts every eighth probe
    // each way (a 512th), from the camera's position.
    inline int probeSlowdown(const ProbeVolume& g, vec3 camera) {
        double expected = 0.0;
        const int step = 8;
        for (int z = 0; z < g.dims[2]; z += step)
            for (int y = 0; y < g.dims[1]; y += step)
                for (int x = 0; x < g.dims[0]; x += step) {
                    const vec3 p = g.origin + vec3(float(x), float(y), float(z)) * g.spacing;
                    const float d = glm::length(p - camera);
                    expected += d < 1.5f ? 1.0 / 4.0 : d < 4.0f ? 1.0 / 16.0 : 1.0 / 64.0;
                }
        expected *= double(step * step * step);
        int factor = 1;
        while (factor < 64 && expected / factor > double(std::max(g.budget, 1))) factor *= 2;
        return factor;
    }

    struct Settings {
        int   view = 0;             // the image, the sky light, the direct, the contact AO, the sky before albedo, the bounce, the shafts
        bool  softShadow = true;    // the sun's penumbra (D3); off: hard
        bool  skyTraced = true;     // the sky's occlusion traced (D4); off: the open sky everywhere
        float groundBounce = GROUND_BOUNCE;   // 0: off (D6b)
        float contactAO = CONTACT_AO;         // 0: off (D5)
        bool  restirTemporal = true;          // ReSTIR GI's temporal reuse (D10)
        int   restirNeighbours = RESTIR_NEIGHBOURS;   // its spatial reuse; 0: none
        float restirRadius = RESTIR_RADIUS;
        bool  probes = true;                  // the far sky occlusion (D11); off: open past the near reach
        float farReach = FAR_REACH_VOXELS;
        bool  specular = true;                // screen-space specular (D12); off: the sky as a rough reflection
        float specularBlur = SPECULAR_BLUR;   // how far a glossy reflection is spread (reflect_spatial): 1 the lobe's own
        bool  emitters = true;                // ReSTIR DI on the emissive voxels (D13); off: the sky rays find them
        int   emitterBrick = EMITTER_BRICK;   // voxels one light merges, each way: more for very fine voxels
        float baseGloss = BASE_GLOSS;         // every material's least glossiness (gbuffer.frag)
        float leafGlow = LEAF_GLOW;           // foliage light (D14); 0: off
        float skyReach = SKY_REACH_VOXELS;    // in the finest voxels
        float skyHistory = SKY_HISTORY;
        float normalBlur = NORMAL_BLUR;
        float waterFlowX = 0.0f, waterFlowZ = 0.0f;   // the water's current, world units a second: its waves drift with it (0: still)
        float softness = SOFTNESS;
        float grain = GRAIN;
        float aberration = ABERRATION_PIXELS;
        float distortion = DISTORTION;
        float halation = HALATION;
        float contrast = PRINT_CONTRAST;
        float splitTone = SPLIT_TONE;
        float vignette = VIGNETTE;
        float bloom = BLOOM;
        float dof = DOF_PIXELS;
        // Each step of the chain on or off (D7); print off is the engine's neutral curve.
        struct Post { bool on = true, lens = true, halation = true, bloom = true, vignette = true, exposure = true,
                      print = true, grain = true, dof = true, motionBlur = true; } post;
        bool  fog = true, shafts = true, air = true;
        // The near haze the shafts scatter in: its strength, and how far from the camera it builds up, in world
        // units (0: SHAFT_FALLOFF_VOXELS of the finest voxel -- right for centimetre voxels; at millimetres it is
        // a few centimetres, and every surface past them wears the whole veil).
        float shaftStrength = SHAFT_STRENGTH;
        float shaftFalloff = 0.0f;
        // Frame generation (docs/plans/frame-generation.md): every other frame the last real one warped to the
        // camera's newest pose (beginGenerated / endGenerated, called by the program). Needs vsync.
        bool  frameGen = false;
        ProbeVolume probeGrid;   // the world-space probe grid (not `probes`: the screen-space sky probes)
    };

    // The scene's scale: the finest voxel (what surfaces are offset by, and the sky's reach is counted in),
    // and its size, lowest point and height (the fog's and the haze's). As restir_pt::SceneScale.
    struct SceneScale {
        float finest = 1.0f, radius = 100.0f, ground = 0.0f, height = 0.0f, fogLength = 0.0f;
    };

    struct Frame {
        vec3  position{0.0f}, direction{0.0f, 0.0f, 1.0f};
        vec3  sunDirection{0.0f, 1.0f, 0.0f};   // normalized
        float overcast = 0.0f;
        bool  moved = false;      // the camera
        bool  sunMoved = false;
        bool  first = false;      // the first frame drawn, or a restart: every history starts over
        int   count = 0;
        vec2  window{1.0f};
        float seconds = 0.0f;
        float fovDegrees = 60.0f; // vertical
    };

    // Loads it as renderer `slot` and makes it the active one; false (logged) when it is not staged beside
    // the binary. Run from the binary's directory: its folders are named relative to it.
    inline bool install(projv::graphics::RenderInstance& renderInstance, int slot = 1) {
        if (!std::filesystem::exists("renderers/film/render.json")) {
            projv::core::error("film: no renderers/film beside the binary (the build stages it there)");
            return false;
        }
        renderInstance.addRendererSpecification(slot, projv::graphics::loadRendererSpecification("./renderers/film/"));
        bgfx::ShaderHandle vs = projv::graphics::loadEngineShader("vs_quad");
        renderInstance.setActiveRenderer(projv::graphics::constructRendererSpecification(renderInstance.getRendererSpecification(slot), vs));
        return true;
    }

    // ---- Frame generation (docs/plans/frame-generation.md) ----------------------------------------------------
    //
    // A generated frame runs framegen and display_gen alone: the last real frame's image warped to the camera's
    // pose now. Every other pass is off, so every history -- the ping-pong targets, the frame count, the drawn
    // camera (the real frame's: framegen reads it as pjvPrevView*) -- is still the real frame's when the next
    // one is drawn. Between the two calls the program draws the frame (renderConstructedRenderer).
    struct Generated {
        std::vector<bool> enabled;     // every pass's state, put back by endGenerated
        projv::CameraView drawn;       // the drawn camera, ditto
        bool hadDrawn = false;
    };
    // `share`: how far past the real frame this one is shown, in real frames' intervals (objects' own motion is
    // carried on by that much); `before`: the camera at the real frame before (unknown: objects stay put).
    inline Generated beginGenerated(std::shared_ptr<projv::ConstructedRenderer> renderer, vec3 position, vec3 direction,
                                    float share, bool beforeKnown, vec3 beforePosition, vec3 beforeDirection) {
        Generated saved;
        saved.drawn = renderer->drawnCamera;
        saved.hadDrawn = renderer->hasDrawnCamera;
        for (projv::BGFXDependencyGraph& pass : renderer->dependencyGraph) {
            saved.enabled.push_back(pass.enabled);
            pass.enabled = pass.name == "framegen" || pass.name == "display_gen";
        }
        projv::CameraView camera;
        camera.position = position;
        camera.forward = direction;
        projv::graphics::setCamera(*renderer, camera);
        auto set = [&](const char* name, vec4 value) { projv::graphics::setUniformToValue(renderer, name, value); };
        set("filmFrameGen", vec4{std::clamp(share, 0.0f, 1.0f), beforeKnown ? 1.0f : 0.0f, 0.0f, 0.0f});
        set("filmFrameGenPrevPos", vec4{beforePosition, 0.0f});
        set("filmFrameGenPrevDir", vec4{beforeDirection, 0.0f});
        return saved;
    }
    inline void endGenerated(std::shared_ptr<projv::ConstructedRenderer> renderer, const Generated& saved) {
        for (size_t i = 0; i < renderer->dependencyGraph.size() && i < saved.enabled.size(); i++)
            renderer->dependencyGraph[i].enabled = saved.enabled[i];
        renderer->drawnCamera = saved.drawn;
        renderer->hasDrawnCamera = saved.hadDrawn;
    }

    // What a program keeps to generate frames: which frame is which (every other one, while on), and the real
    // frames' poses and times a generated frame is made from. Once a frame: generate(on) says which this one is;
    // a generated frame is drawGenerated (the real one's draw left out: no upload, no scene change); a real one is
    // drawn as ever, then realDrawn. The program turns vsync on with it (RenderInstance::setVsync).
    struct FrameGenerator {
        bool  turn = false;   // the next frame is a generated one, while on
        std::chrono::steady_clock::time_point realAt = std::chrono::steady_clock::now();
        float realInterval = 0.0f;
        vec3  realPosition{0.0f}, realDirection{0.0f, 0.0f, 1.0f};
        vec3  beforePosition{0.0f}, beforeDirection{0.0f, 0.0f, 1.0f};   // the real frame before the last
        int   realPoses = 0;  // real frames drawn while on: two before objects' own motion is known

        bool generate(bool on) {
            const bool generated = on && turn;
            turn = on && !generated;
            return generated;
        }
        // A generated frame, drawn at the camera's pose now: `draw` draws the renderer (renderConstructedRenderer).
        template <typename Draw>
        void drawGenerated(std::shared_ptr<projv::ConstructedRenderer> renderer, vec3 position, vec3 direction, Draw&& draw) {
            const float since = std::chrono::duration<float>(std::chrono::steady_clock::now() - realAt).count();
            const float share = realInterval > 0.0f ? since / realInterval : 0.5f;
            const Generated saved = beginGenerated(renderer, position, direction, share, realPoses >= 2, beforePosition, beforeDirection);
            draw();
            endGenerated(renderer, saved);
        }
        void realDrawn(vec3 position, vec3 direction, bool on) {
            const auto now = std::chrono::steady_clock::now();
            realInterval = std::chrono::duration<float>(now - realAt).count();
            realAt = now;
            beforePosition = realPosition;
            beforeDirection = realDirection;
            realPosition = position;
            realDirection = direction;
            realPoses = on ? realPoses + 1 : 0;
        }
    };

    inline void upload(std::shared_ptr<projv::ConstructedRenderer> renderer, const Frame& frame, const SceneScale& scene,
                       const Settings& s, projv::World* world) {
        using projv::graphics::setUniformToValue;
        auto set = [&](const char* name, vec4 value) { setUniformToValue(renderer, name, value); };   // takes a reference
        // The bloom's chain is skipped when nothing reads it; the halation reads its first two levels.
        const bool bloom = s.post.on && s.post.bloom, halation = s.post.on && s.post.halation, shaftsOn = s.post.on && s.shafts;
        for (const char* pass : {"bloom_down1", "bloom_down2"})
            projv::graphics::setPassEnabled(*renderer, pass, bloom || halation);
        for (const char* pass : {"bloom_down3", "bloom_down4", "bloom_down5", "bloom_up4", "bloom_up3", "bloom_up2", "bloom_up1"})
            projv::graphics::setPassEnabled(*renderer, pass, bloom);
        projv::graphics::setPassEnabled(*renderer, "shafts", shaftsOn);
        // The probe grid in place of the sky's ReSTIR GI, the emitters' DI and their histories and filters (the
        // screen-space sky probes stay: the reflections read them).
        const bool probesOn = s.probeGrid.on && s.probeGrid.fits();
        for (const char* pass : {"gi_candidate", "gi_sample", "di_sample", "gi_spatial", "gi_upsample", "sky_accumulate",
                                 "sky_filter1", "sky_filter2", "sky_filter3", "sky_filter4"})
            projv::graphics::setPassEnabled(*renderer, pass, !probesOn);
        projv::graphics::setPassEnabled(*renderer, "probe_update", probesOn);
        projv::graphics::setPassEnabled(*renderer, "probe_gather", probesOn);
        set("filmProbeGrid", vec4{s.probeGrid.origin, s.probeGrid.spacing});
        set("filmProbeDims", vec4{float(s.probeGrid.dims[0]), float(s.probeGrid.dims[1]), float(s.probeGrid.dims[2]), float(s.probeGrid.layers())});
        set("filmProbeUpdate", vec4{probesOn ? float(probeSlowdown(s.probeGrid, frame.position)) : 0.0f,
                                    float(std::clamp(s.probeGrid.rays, 1, 64)), s.probeGrid.blend, s.probeGrid.reach});
        // A real frame: the generated frame's two passes are off (beginGenerated turns them on, alone).
        projv::graphics::setPassEnabled(*renderer, "framegen", false);
        projv::graphics::setPassEnabled(*renderer, "display_gen", false);
        set("filmFrameGen", vec4{0.0f});
        set("filmFrameGenPrevPos", vec4{0.0f});
        set("filmFrameGenPrevDir", vec4{0.0f, 0.0f, 1.0f, 0.0f});

        const float finest = scene.finest;
        const bool finalRender = s.post.on;
        const float overcast = std::clamp(frame.overcast, 0.0f, 1.0f);
        const float sunHalfAngle = SUN_HALF_ANGLE + (SUN_OVERCAST_HALF_ANGLE - SUN_HALF_ANGLE) * overcast;
        const float fogLength = scene.fogLength > 0.0f ? scene.fogLength : std::clamp(1.6f * scene.radius, 300.0f, 3000.0f);

        // The sky: its reach in world units, its history, the bounce, the tracing.
        vec4 sky{s.skyReach * finest, s.skyHistory, s.groundBounce, s.skyTraced ? 1.0f : 0.0f};
        setUniformToValue(renderer, "filmSky", sky);
        set("filmProbes", vec4{s.probes && s.skyTraced ? 1.0f : 0.0f, std::max(s.farReach, s.skyReach) * finest, PROBE_HISTORY, 0.0f});
        set("filmRestir", vec4{s.restirTemporal ? 1.0f : 0.0f, float(std::clamp(s.restirNeighbours, 0, 8)), RESTIR_M_CAP, s.restirRadius});
        // The contact AO's radius scale and strength; the sun's penumbra per unit of blocker distance; the
        // leaves' glow (D14).
        // Under the probe grid the AO reaches to half a probe spacing: the grid has no occlusion finer than that
        // (docs/plans/probe-lighting.md Q2).
        const float aoScale = s.probeGrid.on && s.probeGrid.fits() ? std::max(CONTACT_AO_VOXELS * finest, 0.25f * s.probeGrid.spacing)
                                                                   : CONTACT_AO_VOXELS * finest;
        vec4 look{aoScale, finalRender ? s.contactAO : 0.0f, s.softShadow ? 2.0f * std::tan(sunHalfAngle) : 0.0f,
                  std::max(s.leafGlow, 0.0f)};
        setUniformToValue(renderer, "filmLook", look);

        vec4 haze{finalRender && s.fog ? 0.6f / fogLength : 0.0f, scene.ground, 0.15f * fogLength, 0.9f};
        setUniformToValue(renderer, "filmHaze", haze);
        const float airHeight = std::max(scene.height, AIR_HEIGHT * fogLength);
        const float airDensity = finalRender && s.fog && s.air ? AIR_DEPTH / fogLength : 0.0f;
        vec4 air{airDensity, scene.ground, airHeight, fogLength};
        setUniformToValue(renderer, "filmAir", air);
        const float shaftFalloff = s.shaftFalloff > 0.0f ? s.shaftFalloff : SHAFT_FALLOFF_VOXELS * finest;
        vec4 shafts{shaftsOn ? s.shaftStrength : 0.0f, 1.0f / shaftFalloff, SHAFT_PHASE_G, SHAFT_HISTORY};
        setUniformToValue(renderer, "filmShafts", shafts);
        const float airAtCamera = airDensity * std::exp(-std::max(frame.position.y - scene.ground, 0.0f) / airHeight);
        vec4 shaftsAir{AIR_SHAFT_STRENGTH, airAtCamera, fogLength, 0.0f};
        setUniformToValue(renderer, "filmShaftsAir", shaftsAir);
        static float clock = 0.0f;
        clock = std::fmod(clock + frame.seconds, 3600.0f);
        // The current's drift, summed here so a change of speed moves the waves on from where they are.
        static float driftX = 0.0f, driftZ = 0.0f;
        driftX = std::fmod(driftX + s.waterFlowX * frame.seconds, 1.0e4f);
        driftZ = std::fmod(driftZ + s.waterFlowZ * frame.seconds, 1.0e4f);
        vec4 normals{s.normalBlur, clock, driftX, driftZ};
        setUniformToValue(renderer, "filmNormals", normals);

        projv::CameraView camera;
        camera.position = frame.position;
        camera.forward = frame.direction;
        camera.verticalFovDegrees = frame.fovDegrees;
        projv::graphics::setCamera(*renderer, camera);
        vec4 sunDir{frame.sunDirection, overcast};
        static vec3 lastSun = frame.sunDirection;
        const float sunStep = std::acos(std::clamp(dot(lastSun, frame.sunDirection), -1.0f, 1.0f)) * 180.0f / 3.14159265f;
        lastSun = frame.sunDirection;
        const bool sunJumped = frame.sunMoved && sunStep > SUN_JUMP_DEGREES;
        // w: emitters moving -- found below, after the emitter list's update, so it is last frame's finding.
        static bool emittersMoving = false;
        vec4 frameCount{float(frame.count), frame.moved ? 1.0f : 0.0f, sunJumped ? 2.0f : frame.sunMoved ? 1.0f : 0.0f,
                        emittersMoving ? 1.0f : 0.0f};
        setUniformToValue(renderer, "sunDir", sunDir);
        setUniformToValue(renderer, "frameCount", frameCount);
        set("filmDenoise", vec4{0.0f, 0.0f, float(s.view), 0.0f});
        set("filmJitter", vec4{0.0f, 0.0f, 2.0f, frame.first ? 1.0f : 0.0f});   // z: the shafts' stride
        set("filmPreset", vec4{s.specular ? 1.0f : 0.0f, std::max(s.specularBlur, 0.0f), CAMERA_SHADOW_LOD_VOXELS,
                               std::clamp(s.baseGloss, 0.0f, 0.95f)});
        set("filmUpscale", vec4{0.0f, 0.0f, 0.0f, 0.0f});

        // TAA: a 16-phase Halton sequence over each render texel (restir_pt.h's).
        auto halton = [](int index, int base) {
            float f = 1.0f, r = 0.0f;
            for (; index > 0; index /= base) { f /= float(base); r += f * float(index % base); }
            return r;
        };
        const int phase = frame.count % 16 + 1;
        set("jitterParams", vec4{halton(phase, 2) - 0.5f, halton(phase, 3) - 0.5f, 0.0f, 0.0f});
        set("renderParams", vec4{0.0f, 0.0f, 0.0f, 0.0f});

        const float renderHeight = std::max(frame.window.y * RENDER_SCALE, 1.0f);
        const float pixelWidth = 2.0f * std::tan(camera.verticalFovDegrees * 0.5f * 3.14159265f / 180.0f) / renderHeight;
        // The image's history (the resolve): none after a jump, short while the sun or the camera moves, 64 still.
        const float imageHistory = !finalRender || sunJumped ? 1.0f : frame.sunMoved ? 3.0f : frame.moved ? 24.0f
                                 : emittersMoving ? 24.0f : 64.0f;
        set("filmSettings", vec4{6.0f, finest * 0.05f, imageHistory, pixelWidth});

        const Settings::Post& post = s.post;
        set("filmPost", vec4{post.on && post.vignette ? s.vignette : 0.0f, post.on && post.print ? 1.0f : 0.0f,
                             post.on && post.exposure ? 1.0f : 0.0f, frame.seconds});
        set("filmDof", vec4{post.on && post.dof ? s.dof * frame.window.y / 1080.0f : 0.0f, bloom ? s.bloom : 0.0f,
                            post.on && post.motionBlur ? SHUTTER : 0.0f, BLUR_PIXELS * frame.window.y / 1080.0f});
        set("filmLens", vec4{post.on ? std::max(s.softness, 1.0f) : 1.0f, post.on && post.grain ? s.grain : 0.0f,
                             GRAIN_PIXELS, post.on && post.lens ? s.aberration : 0.0f});
        set("filmPrint", vec4{s.contrast, s.splitTone, halation ? s.halation : 0.0f, post.on && post.lens ? s.distortion : 0.0f});
        if (world) voxel_renderer::uploadPoses(*world, renderer, 99);
        // The emitter list (D13): rebuilt when the scene's voxels, chunks or palettes change, and uploaded then
        // or when this renderer is new (its texture is too).
        static Emitters emitters;
        static const projv::ConstructedRenderer* uploadedTo = nullptr;
        bool rebuilt = false;
        if (world)
            if (const projv::Scene* scene = world->ctx().find<projv::Scene>(); scene && !probesOn)   // the probes find emitters by their rays
                rebuilt = updateEmitters(*scene, emitters, s.emitterBrick);
        if ((rebuilt || uploadedTo != renderer.get()) && emitters.count > 0) {
            auto handle = renderer->resources.textures.textureHandles.find(42);
            if (handle != renderer->resources.textures.textureHandles.end() && bgfx::isValid(handle->second)) {
                // Only the rows the lights fill; the texture is EMITTER_TEXTURE_WIDTH x HEIGHT whatever the count.
                const auto u0 = std::chrono::steady_clock::now();
                const uint32_t rows = (emitters.count * EMITTER_TEXELS + EMITTER_TEXTURE_WIDTH - 1) / EMITTER_TEXTURE_WIDTH;
                std::vector<float> sent = emitters.texels;
                sent.resize(size_t(rows) * EMITTER_TEXTURE_WIDTH * 4, 0.0f);
                bgfx::updateTexture2D(handle->second, 0, 0, 0, 0, uint16_t(EMITTER_TEXTURE_WIDTH), uint16_t(rows),
                                      bgfx::copy(sent.data(), uint32_t(sent.size() * sizeof(float))));
                uploadedTo = renderer.get();
                static uint32_t uploads = 0;
                if ((uploads++ % 120) == 0)
                    projv::core::info("film: emitter upload {} rows ({} KB) queued in {:.2f} ms", rows, sent.size() * 4 / 1024,
                                      std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - u0).count());
            }
        }
        // Emitters moving (a chunk that carries lights moved since last frame, within the last 8 frames):
        // frameCount.w, for the image's resolve and the emitters' history (di_accumulate) to keep short, clamped
        // histories -- the light on still things changes.
        static uint64_t lastPoses = 0;
        static int movingFrames = 0;
        if (world)
            if (const projv::Scene* scene = world->ctx().find<projv::Scene>()) {
                uint64_t poses = 1469598103934665603ull;
                for (uint32_t h : emitters.hosts) {
                    if (h >= scene->chunks.size()) continue;
                    const projv::ChunkHeader& header = scene->chunks[h].header;
                    const float values[7] = {header.position.x, header.position.y, header.position.z,
                                             header.rotation.x, header.rotation.y, header.rotation.z, header.rotation.w};
                    for (float v : values) { uint32_t bits; std::memcpy(&bits, &v, 4); poses = (poses ^ bits) * 1099511628211ull; }
                }
                movingFrames = poses != lastPoses && !rebuilt ? 8 : std::max(movingFrames - 1, 0);
                lastPoses = poses;
            }
        emittersMoving = movingFrames > 0;
        // The sun's light on a white surface (pjv_sun_sky.sc's pjvSunColorClear: 8 at noon, none below the horizon).
        const float sunUp = std::clamp((frame.sunDirection.y + 0.05f) / 0.2f, 0.0f, 1.0f);
        const float sunOnWhite = 8.0f * sunUp * sunUp * (3.0f - 2.0f * sunUp) / 3.14159265f;
        set("filmLights", vec4{s.emitters && uploadedTo == renderer.get() ? float(emitters.count) : 0.0f, emitters.totalPower,
                               float(DI_CANDIDATES), DI_FLOOR * sunOnWhite});
    }
}
