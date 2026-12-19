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
#include <unordered_map>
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
#include "scene_rebuilt.h"
#include "voxel_renderer.h"
#include "film_emitters.h"
#include "film_flood.h"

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
        int   probeRays = 0;                  // a probe's rays a frame; 0: sky_probes.frag's own (4)
        float probeHistory = PROBE_HISTORY;   // frames a probe's visibility is averaged over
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
        bool  waterWaves = true;   // the water's moving waves (docs/plans/film-water.md D1); off: its faces' flat normals
        bool  waterWavesPerVoxel = true;   // D1b: each voxel's face one flat facet of the waves (voxely); off: smooth
        // See-through water (film-water D2-D7): the camera's ray goes on through water, and what it reaches shows
        // through, faded by the length in water (waterAbsorb per world unit, red first, for water of transparency
        // 0.6: clearer water less, cloudier more) up to waterReach world units of it (past that: deep, the water's
        // own colour). Off: water is opaque, as it was.
        bool  waterClear = true;   // on by default (film-water Q1); a program that wants water opaque turns it off
        vec3  waterAbsorb{1.4f, 0.45f, 0.35f};   // the user's "a little too clear" at (0.45, 0.09, 0.06)
        float waterReach = 3.0f;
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
        // A headset eye (xr/): the whole camera -- its roll and off-centre frustum -- in place of position and
        // direction. The window is then the eye's image.
        const projv::CameraView* view = nullptr;
        // Its G-buffer's size as a fraction of the window: RENDER_SCALE, as resources.json declares it, unless
        // the program shrank its lighting below that (graphics::scaleReducedTargets: RENDER_SCALE times the factor).
        float renderScale = RENDER_SCALE;
    };

    // What upload keeps between frames, per renderer: a program drawing two (a headset's eyes) keeps two
    // histories, not one shared and stepped twice a frame.
    struct History {
        float clock = 0.0f;
        float driftX = 0.0f, driftZ = 0.0f;   // the water's drift (Settings::waterFlowX, Z), summed
        bool  sunKnown = false;
        vec3  lastSun{0.0f, 1.0f, 0.0f};
        bool  emittersMoving = false;
        uint64_t lastPoses = 0;
        int   movingFrames = 0;
        uint64_t emittersUploaded = 0;   // the emitter list's version this renderer's texture holds; 0 none
    };

    // ---- Stereo reprojection (headsets; docs/plans/xr.md, S1) -------------------------------------------------
    //
    // stereo.frag between reconstruct and resolve: each eye's TAA takes the other eye's resolved image,
    // reprojected through the surface, as a second sample. addStereoPass puts the pass into a specification before
    // it is constructed (the gallery's film never has it); linkStereo, every frame before an eye is drawn, points it
    // at the other eye's renderer.

    constexpr uint32_t STEREO_SHADER = 900;          // ids past resources.json's
    constexpr int      STEREO_FRAMEBUFFER = 900;
    constexpr uint32_t STEREO_COLOUR = 900;          // the pass's output, resolve's input
    constexpr uint32_t STEREO_OTHER_RESOLVED = 901;  // placeholders linkStereo aliases the other eye's textures into
    constexpr uint32_t STEREO_OTHER_POSITION = 902;
    constexpr uint32_t RECONSTRUCTED = 70, RESOLVED = 71, GBUFFER_POSITION = 1, GBUFFER_DIRECT = 4;   // resources.json
    constexpr int      RECONSTRUCT_FRAMEBUFFER = 13;
    constexpr uint32_t RESOLVE_SHADER = 14;
    constexpr float    STEREO_WEIGHT = 0.5;          // the most of the other eye taken
    constexpr float    STEREO_SETTLED_FRAMES = 4.0f; // a history this long is trusted fully

    // Adds the stereo pass to film's specification (as loadRendererSpecification read it from renderers/film).
    // False (logged) when the specification is not film's, or stereo.spv is not beside the binary.
    inline bool addStereoPass(projv::RendererSpecification& spec) {
        auto& passes = spec.dependencyGraph.renderPasses;
        auto resolve = std::find_if(passes.begin(), passes.end(), [](const projv::RenderPass& p) { return p.shaderID == RESOLVE_SHADER; });
        if (resolve == passes.end()) {
            projv::core::error("film: no resolve pass to put the stereo pass before");
            return false;
        }
        projv::Shader shader;
        shader.shaderID = STEREO_SHADER;
        shader.filePath = "./renderers/film/shaders/stereo.spv";
        shader.shaderFileContents = projv::graphics::readFile(shader.filePath);
        if (shader.shaderFileContents.empty()) {
            projv::core::error("film: {} is missing", shader.filePath);
            return false;
        }
        spec.resources.shaders.push_back(std::move(shader));

        projv::Texture colour{};
        colour.textureID = STEREO_COLOUR;
        colour.name = "stereoColour";
        colour.format = projv::gpu::Format::RGBA16F;
        colour.sizeMode = projv::TextureSizeMode::Relative;
        colour.scale = 1.0f;
        colour.origin = projv::CreateNew;
        spec.resources.textures.push_back(colour);
        for (auto [id, name] : {std::pair{STEREO_OTHER_RESOLVED, "otherResolved"}, std::pair{STEREO_OTHER_POSITION, "otherPos"}}) {
            projv::Texture placeholder{};
            placeholder.textureID = id;
            placeholder.name = name;
            placeholder.format = projv::gpu::Format::RGBA32F;
            placeholder.resolutionX = placeholder.resolutionY = 1;
            placeholder.sizeMode = projv::TextureSizeMode::Fixed;
            placeholder.origin = projv::CreateNew;
            spec.resources.textures.push_back(placeholder);
        }
        spec.resources.FrameBuffers.push_back(projv::FrameBuffer{STEREO_FRAMEBUFFER, {STEREO_COLOUR}, false});
        for (const char* name : {"filmStereo", "filmOtherPos", "filmOtherDir", "filmOtherUp", "filmOtherFrustum"})
            spec.resources.uniforms.push_back(projv::Uniform{0, projv::UniformType::Vec4, name});

        // Resolve reads the stereo pass's colour where it read the reconstruction's (the same one texture).
        for (uint32_t& input : resolve->frameBufferInputIDs)
            if (int(input) == RECONSTRUCT_FRAMEBUFFER) input = uint32_t(STEREO_FRAMEBUFFER);
        projv::RenderPass stereo{STEREO_SHADER, {},
                                 {RECONSTRUCTED, GBUFFER_POSITION, STEREO_OTHER_RESOLVED, STEREO_OTHER_POSITION, GBUFFER_DIRECT},
                                 STEREO_FRAMEBUFFER, 0, 0};
        passes.insert(resolve, stereo);
        return true;
    }

    // The handle a pass reading `texture` would sample now: the copy last written, for a ping-pong one (the
    // driver's own rule, perform_renderer.cpp).
    inline projv::gpu::Texture latestTexture(const projv::ConstructedRenderer& renderer, uint32_t texture) {
        const auto& textures = renderer.resources.textures;
        if (!textures.pingPongFlags.at(texture)) return textures.textureHandles.at(texture);
        const int framebuffer = textures.textureIDToFrameBufferID.at(texture);
        return renderer.resources.framebuffers.primaryWasLastRenderedToo.at(framebuffer) ? textures.textureHandles.at(texture)
                                                                                         : textures.textureHandlesAlternate.at(texture);
    }

    // Before `self` draws: its stereo pass reads `other`'s latest resolved image and G-buffer, through the camera
    // `other` drew them from (its drawnCamera: this frame's for the eye drawn first, last frame's for the second).
    // Off until `other` has drawn once.
    inline void linkStereo(const std::shared_ptr<projv::ConstructedRenderer>& self,
                           const std::shared_ptr<projv::ConstructedRenderer>& other, bool on = true,
                           float weight = STEREO_WEIGHT) {
        auto set = [&](const char* name, vec4 value) { projv::graphics::setUniformToValue(self, name, value); };
        auto& textures = self->resources.textures;
        on = on && other->hasDrawnCamera && textures.textureHandles.count(STEREO_OTHER_RESOLVED);
        if (on) {
            textures.textureHandles[STEREO_OTHER_RESOLVED] = latestTexture(*other, RESOLVED);
            textures.textureHandles[STEREO_OTHER_POSITION] = latestTexture(*other, GBUFFER_POSITION);
        }
        const projv::CameraView& camera = other->drawnCamera;
        set("filmStereo", vec4{on ? 1.0f : 0.0f, weight, STEREO_SETTLED_FRAMES, camera.foveation});
        set("filmOtherPos", vec4{camera.position, 0.0f});
        set("filmOtherDir", vec4{camera.forward, 0.0f});
        set("filmOtherUp", vec4{camera.up, 0.0f});
        set("filmOtherFrustum", camera.frustum);
    }

    // ---- Lean light (headsets; docs/plans/xr.md, L1) ---------------------------------------------------------
    //
    // The sky from the sky probes alone (composite_lean.frag), the sun through the soft shadow, the contact AO: no
    // ReSTIR GI chain (gi_*, di_sample, sky_accumulate, sky_filter*), no screen-space reflection (reflect*). The
    // passes are taken out of the graph, not switched off, so they cost nothing and hold no views. Emissive voxels
    // still glow, but light nothing. With leanSettings: the probes' rays start at the surface. The world-space probe
    // grid (Settings::probeGrid) goes too: composite_lean does not read it, so a lean renderer ignores probeGrid.on.

    constexpr uint32_t LEAN_COMPOSITE_SHADER = 901;
    constexpr uint32_t PROBE_FILTER_SHADER = 902;
    constexpr uint32_t PROBE_SH_FILTERED = 903;      // probe_filter's output, composite_lean's sky
    constexpr int      PROBE_FILTER_FRAMEBUFFER = 903;
    // The flood light's atlas (FLOOD_LIGHT, its size): film_flood.h.

    inline bool makeLean(projv::RendererSpecification& spec) {
        auto shaderNamed = [&](const char* name) -> int64_t {
            for (const projv::Shader& shader : spec.resources.shaders)
                if (std::filesystem::path(shader.filePath).stem() == name) return shader.shaderID;
            return -1;
        };
        auto textureNamed = [&](const char* name) -> int64_t {
            for (const projv::Texture& texture : spec.resources.textures)
                if (texture.name == name) return texture.textureID;
            return -1;
        };
        const int64_t composite = shaderNamed("composite");
        const int64_t skyProbes = shaderNamed("sky_probes");
        const int64_t probeSH = textureNamed("probeSH"), probePos = textureNamed("probePos");
        const int64_t gPos = textureNamed("gPos"), gNormal = textureNamed("gNormal"), gAlbedo = textureNamed("gAlbedo"),
                      gDirect = textureNamed("gDirect");
        if (composite < 0 || skyProbes < 0 || probeSH < 0 || probePos < 0 || gPos < 0 || gNormal < 0 || gAlbedo < 0 || gDirect < 0) {
            projv::core::error("film: not film's specification; it cannot be made lean");
            return false;
        }
        projv::Shader shader;
        shader.shaderID = LEAN_COMPOSITE_SHADER;
        shader.filePath = "./renderers/film/shaders/composite_lean.spv";
        shader.shaderFileContents = projv::graphics::readFile(shader.filePath);
        if (shader.shaderFileContents.empty()) {
            projv::core::error("film: {} is missing", shader.filePath);
            return false;
        }
        spec.resources.shaders.push_back(std::move(shader));

        // The probes, filtered over their neighbours on the same surface (probe_filter.frag), at their own size.
        projv::Shader filter;
        filter.shaderID = PROBE_FILTER_SHADER;
        filter.filePath = "./renderers/film/shaders/probe_filter.spv";
        filter.shaderFileContents = projv::graphics::readFile(filter.filePath);
        if (filter.shaderFileContents.empty()) {
            projv::core::error("film: {} is missing", filter.filePath);
            return false;
        }
        spec.resources.shaders.push_back(std::move(filter));
        for (const projv::Texture& texture : spec.resources.textures)
            if (int64_t(texture.textureID) == probeSH) {
                projv::Texture filtered = texture;
                filtered.textureID = PROBE_SH_FILTERED;
                filtered.name = "probeSHFiltered";
                filtered.pingPongFlag = false;
                spec.resources.textures.push_back(filtered);
                break;
            }
        spec.resources.FrameBuffers.push_back(projv::FrameBuffer{PROBE_FILTER_FRAMEBUFFER, {PROBE_SH_FILTERED}, false});
        projv::Texture flood{};
        flood.textureID = FLOOD_LIGHT;
        flood.name = "floodLight";
        flood.format = projv::gpu::Format::RGBA16F;
        flood.resolutionX = FLOOD_ATLAS_WIDTH;
        flood.resolutionY = FLOOD_ATLAS_HEIGHT;
        flood.sizeMode = projv::TextureSizeMode::Fixed;
        flood.origin = projv::CreateNew;
        spec.resources.textures.push_back(flood);
        projv::Texture closeLamps = flood;
        closeLamps.textureID = FLOOD_CLOSE;
        closeLamps.name = "floodClose";
        closeLamps.format = projv::gpu::Format::RGBA16;
        spec.resources.textures.push_back(closeLamps);
        projv::Texture lampData = flood;
        lampData.textureID = FLOOD_LAMPS;
        lampData.name = "floodLamps";
        lampData.format = projv::gpu::Format::RGBA32F;
        lampData.resolutionX = FLOOD_LAMPS_WIDTH;
        lampData.resolutionY = FLOOD_LAMPS_HEIGHT;
        spec.resources.textures.push_back(lampData);
        spec.resources.uniforms.push_back(projv::Uniform{0, projv::UniformType::Vec4, "filmFlood"});

        std::vector<int64_t> dropped;
        for (const char* name : {"gi_candidate", "gi_sample", "di_sample", "gi_spatial", "gi_upsample", "sky_accumulate",
                                 "sky_filter1", "sky_filter2", "sky_filter3", "sky_filter4", "reflect", "reflect_trace",
                                 "reflect_spatial", "probe_update", "probe_gather"})
            dropped.push_back(shaderNamed(name));
        auto& passes = spec.dependencyGraph.renderPasses;
        passes.erase(std::remove_if(passes.begin(), passes.end(), [&](const projv::RenderPass& p) {
                         return std::find(dropped.begin(), dropped.end(), int64_t(p.shaderID)) != dropped.end();
                     }), passes.end());
        for (projv::RenderPass& pass : passes)
            if (int64_t(pass.shaderID) == composite) {
                pass.shaderID = LEAN_COMPOSITE_SHADER;
                pass.frameBufferInputIDs.clear();
                pass.textureResourceIDs = {PROBE_SH_FILTERED, uint32_t(probePos), uint32_t(gPos), uint32_t(gNormal),
                                           uint32_t(gAlbedo), uint32_t(gDirect), FLOOD_LIGHT, FLOOD_CLOSE, FLOOD_LAMPS};
            }
        auto probes = std::find_if(passes.begin(), passes.end(), [&](const projv::RenderPass& p) { return int64_t(p.shaderID) == skyProbes; });
        passes.insert(probes + 1, projv::RenderPass{PROBE_FILTER_SHADER, {}, {uint32_t(probeSH), uint32_t(probePos)},
                                                    PROBE_FILTER_FRAMEBUFFER, 0, 0});
        return true;
    }

    // The settings lean mode needs: the probes trace from the surface (the near rays they took over are gone), with
    // three times the rays and a quarter of the history -- a headset's view is never still, and smooth beats faithful.
    inline void leanSettings(Settings& s) {
        s.skyReach = 0.0f;
        s.probeRays = 12;
        s.probeHistory = 8.0f;
        s.probes = true;
        s.skyTraced = true;
    }

    inline void logFloodLight(const FloodLight& flood) {
        projv::core::info("Flood light: {} lights ({} lit close up, {} cells), cells of {:.1f} units; walls {:.0f} ms, flood {:.0f} ms",
                          flood.lights, flood.lamps, flood.merged, flood.cell, flood.wallsMs, flood.floodMs);
    }

    // Puts the flood light in a lean renderer's texture and tells composite_lean where its grid is.
    inline void uploadFloodLight(const std::shared_ptr<projv::ConstructedRenderer>& renderer, const FloodLight& flood) {
        vec4 placement{flood.origin, flood.cell};
        projv::graphics::setUniformToValue(renderer, "filmFlood", placement);
        if (flood.cell <= 0.0f) return;
        auto put = [&](uint32_t id, int width, int height, const void* data, size_t bytes) {
            auto handle = renderer->resources.textures.textureHandles.find(id);
            if (handle == renderer->resources.textures.textureHandles.end() || !projv::gpu::isValid(handle->second)) return;
            projv::gpu::updateTexture(handle->second, 0, 0, 0, width, height, {static_cast<const uint8_t*>(data), bytes});
        };
        put(FLOOD_LIGHT, FLOOD_ATLAS_WIDTH, FLOOD_ATLAS_HEIGHT, flood.texels.data(), uint32_t(flood.texels.size() * sizeof(uint16_t)));
        put(FLOOD_CLOSE, FLOOD_ATLAS_WIDTH, FLOOD_ATLAS_HEIGHT, flood.closeTexels.data(), uint32_t(flood.closeTexels.size() * sizeof(uint16_t)));
        put(FLOOD_LAMPS, FLOOD_LAMPS_WIDTH, FLOOD_LAMPS_HEIGHT, flood.lampTexels.data(), uint32_t(flood.lampTexels.size() * sizeof(float)));
    }

    // One exposure for two renderers drawing the same moment (a headset's eyes): `to` stops metering and adapting
    // (its meter and exposure passes off) and its passes read `from`'s exposure texture (texture 81: x the
    // exposure, y the focus). Each eye metering its own image -- centre-weighted, and an eye's image is not
    // centred on where the head looks -- settles at its own exposure, and the bloom follows it: one eye brighter
    // than the other. `from`'s exposure is ping-pong, so `to` may read it a frame old; it moves too slowly to show.
    inline bool shareExposure(const std::shared_ptr<projv::ConstructedRenderer>& from,
                              const std::shared_ptr<projv::ConstructedRenderer>& to) {
        constexpr uint32_t EXPOSURE = 81;   // resources.json
        auto& source = from->resources.textures;
        auto& target = to->resources.textures;
        if (!source.textureHandles.count(EXPOSURE) || !target.textureHandles.count(EXPOSURE)) {
            projv::core::error("film: no exposure texture ({}) to share", EXPOSURE);
            return false;
        }
        target.textureHandles[EXPOSURE] = source.textureHandles[EXPOSURE];
        if (source.textureHandlesAlternate.count(EXPOSURE) && target.textureHandlesAlternate.count(EXPOSURE))
            target.textureHandlesAlternate[EXPOSURE] = source.textureHandlesAlternate[EXPOSURE];
        projv::graphics::setPassEnabled(*to, "meter", false);
        projv::graphics::setPassEnabled(*to, "exposure", false);
        return true;
    }

    // Loads it as renderer `slot` and makes it the active one; false (logged) when it is not staged beside
    // the binary. Run from the binary's directory: its folders are named relative to it.
    inline bool install(projv::graphics::RenderInstance& renderInstance, int slot = 1) {
        if (!std::filesystem::exists("renderers/film/render.json")) {
            projv::core::error("film: no renderers/film beside the binary (the build stages it there)");
            return false;
        }
        renderInstance.addRendererSpecification(slot, projv::graphics::loadRendererSpecification("./renderers/film/"));
        projv::gpu::Shader vs = projv::graphics::loadEngineShader("vs_quad");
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
        for (projv::ConstructedPass& pass : renderer->dependencyGraph) {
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

    inline void upload(std::shared_ptr<projv::ConstructedRenderer> renderer, const Frame& given, const SceneScale& scene,
                       const Settings& s, projv::World* world) {
        // A new build of the scene's GPU data (another world): the histories and probes hold the old one.
        Frame frame = given;
        frame.first = given.first || projv_examples::sceneRebuilt(renderer.get(), world);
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
        set("filmProbes", vec4{s.probes && s.skyTraced ? 1.0f : 0.0f, std::max(s.farReach, s.skyReach) * finest, s.probeHistory,
                               float(std::max(s.probeRays, 0))});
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
        vec4 water{s.waterAbsorb, s.waterClear ? s.waterReach : 0.0f};
        setUniformToValue(renderer, "filmWater", water);
        vec4 waterWaves{s.waterWavesPerVoxel ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
        setUniformToValue(renderer, "filmWaterWaves", waterWaves);
        static std::unordered_map<const projv::ConstructedRenderer*, History> histories;
        History& history = histories[renderer.get()];
        history.clock = std::fmod(history.clock + frame.seconds, 3600.0f);
        // The current's drift, summed here so a change of speed moves the waves on from where they are.
        history.driftX = std::fmod(history.driftX + s.waterFlowX * frame.seconds, 1.0e4f);
        history.driftZ = std::fmod(history.driftZ + s.waterFlowZ * frame.seconds, 1.0e4f);
        vec4 normals{s.normalBlur, s.waterWaves ? history.clock : -1.0f, history.driftX, history.driftZ};   // y < 0: no waves
        setUniformToValue(renderer, "filmNormals", normals);

        projv::CameraView camera;
        if (frame.view) {
            camera = *frame.view;
        } else {
            camera.position = frame.position;
            camera.forward = frame.direction;
            camera.verticalFovDegrees = frame.fovDegrees;
        }
        projv::graphics::setCamera(*renderer, camera);
        vec4 sunDir{frame.sunDirection, overcast};
        if (!history.sunKnown) history.lastSun = frame.sunDirection;
        history.sunKnown = true;
        const float sunStep = std::acos(std::clamp(dot(history.lastSun, frame.sunDirection), -1.0f, 1.0f)) * 180.0f / 3.14159265f;
        history.lastSun = frame.sunDirection;
        const bool sunJumped = frame.sunMoved && sunStep > SUN_JUMP_DEGREES;
        // w: emitters moving -- found below, after the emitter list's update, so it is last frame's finding.
        const bool emittersMoving = history.emittersMoving;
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

        const float renderHeight = std::max(frame.window.y * frame.renderScale, 1.0f);
        // A pixel's angular size: an eye's off-centre frustum's height, or the centred field of view's.
        const bool frustum = camera.frustum.z > camera.frustum.w && camera.frustum.y > camera.frustum.x;
        const float pixelWidth = (frustum ? camera.frustum.z - camera.frustum.w
                                          : 2.0f * std::tan(camera.verticalFovDegrees * 0.5f * 3.14159265f / 180.0f)) / renderHeight;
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
        // The emitter list (D13): one for the scene, rebuilt when its voxels, chunks or palettes change; each
        // renderer's texture uploaded when it holds an older version (or none: a new renderer).
        static Emitters emitters;
        static uint64_t emittersVersion = 1;
        bool rebuilt = false;
        if (world)
            if (const projv::Scene* scene = world->ctx().find<projv::Scene>(); scene && !probesOn)   // the probes find emitters by their rays
                rebuilt = updateEmitters(*scene, emitters, s.emitterBrick);
        if (rebuilt) emittersVersion++;
        if (history.emittersUploaded != emittersVersion && emitters.count > 0) {
            auto handle = renderer->resources.textures.textureHandles.find(42);
            if (handle != renderer->resources.textures.textureHandles.end() && projv::gpu::isValid(handle->second)) {
                // Only the rows the lights fill; the texture is EMITTER_TEXTURE_WIDTH x HEIGHT whatever the count.
                const auto u0 = std::chrono::steady_clock::now();
                const uint32_t rows = (emitters.count * EMITTER_TEXELS + EMITTER_TEXTURE_WIDTH - 1) / EMITTER_TEXTURE_WIDTH;
                std::vector<float> sent = emitters.texels;
                sent.resize(size_t(rows) * EMITTER_TEXTURE_WIDTH * 4, 0.0f);
                projv::gpu::updateTexture(handle->second, 0, 0, 0, int(EMITTER_TEXTURE_WIDTH), int(rows),
                                   {reinterpret_cast<const uint8_t*>(sent.data()), sent.size() * sizeof(float)});
                history.emittersUploaded = emittersVersion;
                static uint32_t uploads = 0;
                if ((uploads++ % 120) == 0)
                    projv::core::info("film: emitter upload {} rows ({} KB) queued in {:.2f} ms", rows, sent.size() * 4 / 1024,
                                      std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - u0).count());
            }
        }
        // Emitters moving (a chunk that carries lights moved since last frame, within the last 8 frames):
        // frameCount.w, for the image's resolve and the emitters' history (di_accumulate) to keep short, clamped
        // histories -- the light on still things changes.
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
                history.movingFrames = poses != history.lastPoses && !rebuilt ? 8 : std::max(history.movingFrames - 1, 0);
                history.lastPoses = poses;
            }
        history.emittersMoving = history.movingFrames > 0;
        // The sun's light on a white surface (pjv_sun_sky.sc's pjvSunColorClear: 8 at noon, none below the horizon).
        const float sunUp = std::clamp((frame.sunDirection.y + 0.05f) / 0.2f, 0.0f, 1.0f);
        const float sunOnWhite = 8.0f * sunUp * sunUp * (3.0f - 2.0f * sunUp) / 3.14159265f;
        set("filmLights", vec4{s.emitters && history.emittersUploaded == emittersVersion ? float(emitters.count) : 0.0f, emitters.totalPower,
                               float(DI_CANDIDATES), DI_FLOOR * sunOnWhite});
    }
}
