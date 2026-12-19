// ProjectV Logo Demo
//
// The project's logo, rendered by the engine: the word "ProjectV" in voxel letters a few centimetres off a
// grey plaster wall, each letter its own pastel and its own light. The letters are two layers (logo_scene.h):
// a strongly emissive back layer facing the wall, which lights it, and a barely emissive face in front, which
// reads as the letter. Drawn with the renderer gallery's film, whose ReSTIR DI turns every emissive voxel into
// a light (examples/shared/film_emitters.h): the coloured pools on the wall are each letter's own light, with
// its shadows, and the plaster's relief catches it at a grazing angle.
//
// The glyphs come from assets/glyphs.png (tools/make_glyphs.py, from Inter Display Black, SIL OFL 1.1), so
// nothing reads a font at run time.
//
//   ./logo_demo                     the framed view, drifting slowly
//   ./logo_demo --headless-check    (or LOGO_SELFTEST=1) no window: builds the scene and checks it; prints
//                                   LOGOTEST lines, exits 0 or 1
//
// Controls: Space stops and restarts the drift. W/S/A/D/R/F fly (Shift fast, Ctrl slow), the mouse looks
// (a click captures it, Esc frees it); flying stops the drift. Home goes back to the framed view. C prints the
// camera as LOGO_LOOK. 1/2 the back layer's glow down/up, 3/4 the face's, 5/6 the light's saturation, 7/8 the rim's. F1 stats.
//
// Environment:
//   LOGO_LOOK="x,y,z,tx,ty,tz"   a fixed camera, looking from x,y,z at tx,ty,tz (no drift)
//   LOGO_CAPTURE=dir             a fixed window (LOGO_SIZE=WxH, default 2560x1080), the framed view still for
//                                LOGO_SETTLE frames (300), saved as dir/projectv-logo.png; then exits
//   LOGO_LOOP=seconds            with LOGO_CAPTURE: then one drift period of that length (the drift's period
//                                becomes it, so the loop is seamless), LOGO_LOOP_FPS (30) frames a second, each
//                                pose held LOGO_LOOP_HOLD frames (12) so film's histories settle; the period
//                                runs twice and the second is saved, as dir/loop_0000.png ...
//   LOGO_BACK_GLOW, LOGO_FRONT_GLOW, LOGO_RIM_GLOW, LOGO_SATURATION   the Look's values (logo_scene.h)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "graphics/gpu/gpu.h"

#include "core/application.h"
#include "core/log.h"
#include "core/paths.h"
#include "graphics/scene_gpu.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "ui/ui.h"
#include "utils/blob_voxels.h"
#include "utils/editing.h"
#include "utils/scene_query.h"

#include "film.h"
#include "logo_scene.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_TGA
#include "stb_image.h"
// stb_image_write: the PNGs, its code compiled here, static.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include <stb_image_write.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

using projv::core::vec3;

namespace {
    constexpr float FOV_DEGREES = 30.0f;     // a long lens: the wall flat, the letters' depth still shows in the drift
    constexpr float FRAME_WIDTH = 1.42f;     // the view's width, in the word's widths
    constexpr float DRIFT_PERIOD = 10.0f;    // seconds round the drift's figure of eight
    constexpr float DRIFT_X = 0.30f, DRIFT_Y = 0.10f;   // metres either way
    // The sun: behind the wall, its sky overcast -- a dim grey fill on the wall's face, which the sun never reaches,
    // so the plaster shows past the letters' light.
    constexpr float SUN_ELEVATION = 25.0f;

    float envFloat(const char* name, float fallback) {
        const char* v = std::getenv(name);
        return v ? float(std::atof(v)) : fallback;
    }
    int envInt(const char* name, int fallback) {
        const char* v = std::getenv(name);
        return v ? std::atoi(v) : fallback;
    }

    bool loadGlyphs(const std::filesystem::path& path, logo::Glyphs& out) {
        int w = 0, h = 0, channels = 0;
        stbi_uc* texels = stbi_load(path.string().c_str(), &w, &h, &channels, 1);
        if (!texels) {
            projv::core::error("logo: cannot read {} (the build stages assets/ beside the binary)", path.string());
            return false;
        }
        out.width = w;
        out.height = h;
        out.labels.assign(texels, texels + size_t(w) * size_t(h));
        stbi_image_free(texels);
        return true;
    }

    // A TGA bgfx wrote (requestScreenShot) as a PNG beside it; the TGA removed.
    bool tgaToPng(const std::string& base) {
        const std::string tga = base + ".tga", png = base + ".png";
        int w = 0, h = 0, channels = 0;
        stbi_uc* texels = stbi_load(tga.c_str(), &w, &h, &channels, 4);
        if (!texels) return false;
        for (size_t i = 0; i < size_t(w) * size_t(h); i++) texels[i * 4 + 3] = 255;   // opaque
        const bool ok = stbi_write_png(png.c_str(), w, h, 4, texels, w * 4) != 0;
        stbi_image_free(texels);
        if (ok) std::filesystem::remove(tga);
        return ok;
    }

    struct Camera {
        vec3 position{0.0f};
        float yaw = -1.5707963f, pitch = 0.0f;   // yaw -pi/2: looking down -z, at the wall
        vec3 forward() const { return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)}; }
        void lookAt(vec3 target) {
            const vec3 d = glm::normalize(target - position);
            yaw = std::atan2(d.z, d.x);
            pitch = std::asin(std::clamp(d.y, -1.0f, 1.0f));
        }
    };

    struct Capture {
        std::string dir;
        int width = 2560, height = 1080;
        int settle = 300;
        float loopSeconds = 0.0f, loopFps = 30.0f;
        int hold = 12;
        // Where it is: the still's frames, then the loop's poses.
        int stillFrames = 0;
        bool stillTaken = false;
        int loopFrame = -1, held = 0, waitFrames = 0;
        std::vector<std::string> written;   // screenshots requested, converted at the end
        bool on() const { return !dir.empty(); }
        int loopFrames() const { return int(std::lround(loopSeconds * loopFps)); }
    };

    struct Demo {
        logo::Glyphs glyphs;
        logo::Look look;
        logo::Built built;
        Camera camera;
        vec3 framedPosition{0.0f}, target{0.0f};
        bool drifting = true, freeFly = false, fixedLook = false;
        float driftClock = 0.0f, driftPeriod = DRIFT_PERIOD;
        film::Settings filmSettings;
        film::SceneScale filmScene;
        Capture capture;
        bool has = false, lookChanged = false;
        int frame = 0;
        vec3 prevPosition{0.0f}, prevDirection{0.0f, 0.0f, -1.0f};
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
        double logAge = 0.0, msSum = 0.0;
        int logFrames = 0;
    };

    vec3 driftOffset(float t, float period) {
        const float a = 6.2831853f * t / period;
        return {DRIFT_X * std::sin(a), DRIFT_Y * std::sin(2.0f * a), 0.0f};
    }

    // The framed view: the word FRAME_WIDTH of the view's width, centred a little above its box's middle (the
    // j's descender hangs below the line).
    void frame(Demo& demo, float aspect) {
        const float viewWidth = demo.built.wordWidth * FRAME_WIDTH;
        const float viewHeight = viewWidth / std::max(aspect, 0.1f);
        const float distance = 0.5f * viewHeight / std::tan(0.5f * FOV_DEGREES * 3.14159265f / 180.0f);
        demo.target = demo.built.wordCentre + vec3(0.0f, 0.04f * demo.built.wordHeight, 0.0f);
        demo.target.z = 0.0f;
        demo.framedPosition = demo.target + vec3(0.0f, 0.0f, distance);
        demo.camera.position = demo.framedPosition;
        demo.camera.lookAt(demo.target);
    }

    void startup(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        auto& renderInstance = app.world.ctx().emplace<projv::graphics::RenderInstance>();
        if (demo.capture.on()) {
            renderInstance.resizable = false;
            renderInstance.initialize(demo.capture.width, demo.capture.height, "ProjectV Logo");
        } else {
            renderInstance.initialize(1920, 810, "ProjectV Logo");
        }
        projv::graphics::installPlatform(app, renderInstance);
        projv::ui::UiOptions ui;
        ui.devShown = false;
        projv::ui::installUi(app, renderInstance, ui);
        if (!film::install(renderInstance, 1)) std::exit(1);

        auto& scene = app.world.ctx().emplace<projv::Scene>();
        const auto t0 = std::chrono::steady_clock::now();
        demo.built = logo::build(scene, demo.glyphs, demo.look);
        projv::utils::updateScene(scene);
        projv::core::info("logo: built the wall ({} voxels) and the letters in {:.0f} ms", demo.built.wallVoxels,
                          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        projv::graphics::installSceneGpu(app);   // built now, flushed each frame before "render", released at the end

        // Film, for a night scene lit by its own letters: no sun, no fog or shafts; the exposure fixed (the
        // auto-exposure meters a dark frame and lifts it to grey); a clean lens -- no distortion, little
        // aberration, no depth of field or motion blur, a fine grain.
        film::Settings& s = demo.filmSettings;
        s.fog = false;
        s.shafts = false;
        s.air = false;
        s.post.exposure = false;
        s.post.dof = false;
        s.post.motionBlur = false;
        s.distortion = 0.0f;
        s.aberration = 0.6f;
        s.grain = envFloat("LOGO_GRAIN", 0.006f);
        s.vignette = envFloat("LOGO_VIGNETTE", 0.45f);
        s.bloom = envFloat("LOGO_BLOOM", 0.3f);
        s.halation = envFloat("LOGO_HALATION", 0.5f);
        s.contrast = envFloat("LOGO_CONTRAST", 1.0f);
        s.softness = envFloat("LOGO_SOFTNESS", 1.0f);   // film's reconstruction pixel: 1 keeps the voxels' edges
        s.emitterBrick = 4;
        s.normalBlur = envFloat("LOGO_NORMAL_BLUR", 0.0f);
        s.restirTemporal = envInt("LOGO_RESTIR_TEMPORAL", 1) != 0;
        s.restirNeighbours = envInt("LOGO_RESTIR_NEIGHBOURS", film::RESTIR_NEIGHBOURS);
        s.restirRadius = envFloat("LOGO_RESTIR_RADIUS", film::RESTIR_RADIUS);
        s.view = envInt("LOGO_VIEW", 0);
        demo.filmScene.finest = logo::VOXEL;
        demo.filmScene.radius = 6.0f;
        demo.filmScene.ground = demo.built.wallLow.y;
        demo.filmScene.height = 10.0f;
        s.skyReach = 1.0f / logo::VOXEL;    // a metre
        s.farReach = 6.0f / logo::VOXEL;

        const projv::core::vec2 window = renderInstance.getWindowResolution();
        frame(demo, window.x / std::max(window.y, 1.0f));
        if (const char* at = std::getenv("LOGO_LOOK")) {
            float v[6];
            if (std::sscanf(at, "%f,%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
                demo.camera.position = vec3(v[0], v[1], v[2]);
                demo.camera.lookAt(vec3(v[3], v[4], v[5]));
                demo.fixedLook = true;
                demo.drifting = false;
            }
        }
        if (demo.capture.on()) {
            demo.drifting = false;
            if (demo.capture.loopSeconds > 0.0f) demo.driftPeriod = demo.capture.loopSeconds;
            std::filesystem::create_directories(demo.capture.dir);
        }
        projv::core::info("logo: word {:.2f} x {:.2f} m, camera {:.2f} m from the wall; Space stops the drift, C prints the camera",
                          demo.built.wordWidth, demo.built.wordHeight, demo.framedPosition.z);
    }

    void controls(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        const auto& input = app.world.ctx().get<projv::Input>();
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        const float dt = std::min(app.time().unscaledDelta, 0.1f);
        if (demo.capture.on()) return;   // the capture drives the camera

        // The look's keys.
        auto nudge = [&](projv::Key down, projv::Key up, float& value, float factor, float lo, float hi, const char* name) {
            if (input.pressed(down)) value = std::max(lo, value / factor);
            else if (input.pressed(up)) value = std::min(hi, value * factor);
            else return;
            demo.lookChanged = true;
            projv::core::info("logo: {} {:.3f}", name, value);
        };
        nudge(projv::Key::Num1, projv::Key::Num2, demo.look.backGlow, 1.25f, 0.05f, 200.0f, "back glow (LOGO_BACK_GLOW)");
        nudge(projv::Key::Num3, projv::Key::Num4, demo.look.frontGlow, 1.25f, 0.004f, 50.0f, "front glow (LOGO_FRONT_GLOW)");
        nudge(projv::Key::Num5, projv::Key::Num6, demo.look.glowSaturation, 1.1f, 1.0f, 4.0f, "light saturation (LOGO_SATURATION)");
        nudge(projv::Key::Num7, projv::Key::Num8, demo.look.rimGlow, 1.25f, 0.05f, 200.0f, "rim glow (LOGO_RIM_GLOW)");

        if (input.pressed(projv::Key::Space)) {
            demo.drifting = !demo.drifting;
            if (demo.drifting) {   // from the framed view
                demo.freeFly = false;
                demo.fixedLook = false;
            }
            projv::core::info("logo: drift {}", demo.drifting ? "on" : "off");
        }
        if (input.pressed(projv::Key::Home)) {
            demo.freeFly = false;
            demo.fixedLook = false;
            demo.drifting = true;
            demo.driftClock = 0.0f;
        }
        Camera& camera = demo.camera;
        if (input.cursorCaptured && input.pressed(projv::Key::Escape)) projv::graphics::setCursorCaptured(app, renderInstance, false);
        else if (!input.cursorCaptured && input.pressed(projv::MouseButton::Left)) projv::graphics::setCursorCaptured(app, renderInstance, true);
        bool flew = false;
        if (input.cursorCaptured && (input.cursorDelta.x != 0.0f || input.cursorDelta.y != 0.0f)) {
            camera.yaw += input.cursorDelta.x * 0.0025f;
            camera.pitch = std::clamp(camera.pitch - input.cursorDelta.y * 0.0025f, -1.55f, 1.55f);
            flew = true;
        }
        float speed = 1.2f;
        if (input.down(projv::Key::LeftShift)) speed = 5.0f;
        if (input.down(projv::Key::LeftControl)) speed = 0.15f;
        speed *= dt;
        const vec3 forward = camera.forward();
        const vec3 right = glm::normalize(glm::cross(forward, vec3(0.0f, 1.0f, 0.0f)));
        const vec3 before = camera.position;
        if (input.down(projv::Key::W)) camera.position += forward * speed;
        if (input.down(projv::Key::S)) camera.position -= forward * speed;
        if (input.down(projv::Key::D)) camera.position += right * speed;
        if (input.down(projv::Key::A)) camera.position -= right * speed;
        if (input.down(projv::Key::R)) camera.position.y += speed;
        if (input.down(projv::Key::F)) camera.position.y -= speed;
        flew = flew || camera.position != before;
        if (flew && (demo.drifting || !demo.freeFly)) {
            demo.drifting = false;
            demo.freeFly = true;
        }
        if (input.pressed(projv::Key::C)) {
            const vec3 to = camera.position + camera.forward() * 4.0f;
            projv::core::info("logo: LOGO_LOOK={:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f}", camera.position.x, camera.position.y,
                              camera.position.z, to.x, to.y, to.z);
        }
        if (demo.drifting) {
            demo.driftClock = std::fmod(demo.driftClock + dt, demo.driftPeriod);
            camera.position = demo.framedPosition + driftOffset(demo.driftClock, demo.driftPeriod);
            camera.lookAt(demo.target);
        } else if (!demo.freeFly && !demo.fixedLook) {
            camera.position = demo.framedPosition + driftOffset(demo.driftClock, demo.driftPeriod);
            camera.lookAt(demo.target);
        }
    }

    // LOGO_CAPTURE: the still, then the loop's poses, then the PNGs.
    void captureStep(projv::Application& app, Demo& demo) {
        Capture& c = demo.capture;
        Camera& camera = demo.camera;
        if (!c.stillTaken) {
            if (!demo.fixedLook) {
                camera.position = demo.framedPosition;
                camera.lookAt(demo.target);
            }
            if (++c.stillFrames == c.settle) {
                const std::string base = c.dir + "/projectv-logo";
                projv::gpu::requestScreenshot(base.c_str());
                c.written.push_back(base);
                c.stillTaken = true;
                c.loopFrame = c.loopSeconds > 0.0f ? 0 : -1;
                c.held = 0;
            }
            return;
        }
        // The loop: the drift's period twice, pose by pose, each held c.hold frames; only the second time round is
        // saved, so its first frame has the same history behind it as the rest (the seam does not show).
        if (c.loopFrame >= 0 && c.loopFrame < 2 * c.loopFrames()) {
            const float t = float(c.loopFrame % c.loopFrames()) / c.loopFps;
            camera.position = demo.framedPosition + driftOffset(t, demo.driftPeriod);
            camera.lookAt(demo.target);
            if (++c.held == c.hold) {
                if (c.loopFrame >= c.loopFrames()) {
                    char name[32];
                    std::snprintf(name, sizeof(name), "/loop_%04d", c.loopFrame - c.loopFrames());
                    const std::string base = c.dir + name;
                    projv::gpu::requestScreenshot(base.c_str());
                    c.written.push_back(base);
                }
                c.loopFrame++;
                c.held = 0;
            }
            return;
        }
        // A few frames for the last screenshots to be written, then convert them all.
        if (++c.waitFrames == 6) {
            int converted = 0;
            for (const std::string& base : c.written) converted += tgaToPng(base) ? 1 : 0;
            projv::core::info("logo: wrote {} of {} PNGs to {}", converted, c.written.size(), c.dir);
            app.closeRequested = true;
        }
    }

    // A new look recolours the letters: before "scene gpu", so it is uploaded this frame.
    void look(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        if (!demo.lookChanged) return;
        logo::applyLook(app.world.ctx().get<projv::Scene>(), demo.built, demo.look);
        demo.lookChanged = false;
    }

    void render(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        auto& renderInstance = app.world.ctx().get<projv::graphics::RenderInstance>();
        auto& scene = app.world.ctx().get<projv::Scene>();
        auto& gpu = app.world.ctx().get<projv::GPUData>();
        if (demo.capture.on()) captureStep(app, demo);

        const auto renderer = renderInstance.getActiveRenderer();
        const vec3 position = demo.camera.position, direction = demo.camera.forward();
        if (!demo.has) {
            demo.prevPosition = position;
            demo.prevDirection = direction;
        }
        const auto now = std::chrono::steady_clock::now();
        const float seconds = std::chrono::duration<float>(now - demo.last).count();
        demo.last = now;
        const float sunEl = glm::radians(envFloat("LOGO_SUN", SUN_ELEVATION));
        film::Frame f;
        f.position = position;
        f.direction = direction;
        f.sunDirection = glm::normalize(vec3(0.3f * std::cos(sunEl), std::sin(sunEl), -std::cos(sunEl)));   // behind the wall
        f.overcast = envFloat("LOGO_OVERCAST", 1.0f);
        f.moved = glm::length(position - demo.prevPosition) > 1e-6f || glm::length(direction - demo.prevDirection) > 1e-7f;
        f.first = !demo.has;
        f.count = demo.frame;
        f.window = renderInstance.getWindowResolution();
        f.seconds = demo.capture.on() ? 1.0f / 60.0f : seconds;   // a capture: film's time by the frame
        f.fovDegrees = FOV_DEGREES;
        film::upload(renderer, f, demo.filmScene, demo.filmSettings, &app.world);
        projv::graphics::renderConstructedRenderer(renderInstance, renderer, &gpu);
        demo.prevPosition = position;
        demo.prevDirection = direction;
        demo.has = true;
        demo.frame++;
        if (renderInstance.shouldClose) app.closeRequested = true;

        // Once a second: the frame time.
        demo.msSum += double(seconds) * 1000.0;
        demo.logAge += seconds;
        demo.logFrames++;
        if (demo.logAge >= 1.0) {
            projv::core::info("logo: frame {} mean {:.2f} ms ({}x{})", demo.frame, demo.msSum / std::max(demo.logFrames, 1),
                              int(f.window.x), int(f.window.y));
            demo.logAge = 0.0;
            demo.msSum = 0.0;
            demo.logFrames = 0;
        }
    }

    // ---- --headless-check ------------------------------------------------------------------------------

    int headlessCheck(const logo::Glyphs& glyphs) {
        using namespace projv;
        int failures = 0;
        auto check = [&](bool ok, const std::string& what) {
            std::printf("LOGOTEST: %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
            failures += ok ? 0 : 1;
        };
        Scene scene;
        const logo::Look look;
        const logo::Built b = logo::build(scene, glyphs, look);
        utils::updateScene(scene);
        // The glyphs: eight letters, each present, in reading order left to right.
        uint64_t glyphCount[logo::LETTERS] = {};
        double glyphX[logo::LETTERS] = {};
        for (int y = 0; y < glyphs.height; y++)
            for (int x = 0; x < glyphs.width; x++)
                if (const uint8_t l = glyphs.at(x, y); l >= 1 && l <= logo::LETTERS) {
                    glyphCount[l - 1]++;
                    glyphX[l - 1] += x;
                }
        bool ordered = true;
        for (int i = 0; i < logo::LETTERS; i++) {
            glyphX[i] /= double(std::max<uint64_t>(glyphCount[i], 1));
            if (i > 0 && glyphX[i] <= glyphX[i - 1]) ordered = false;
        }
        check(ordered, "the glyphs' letters run left to right");

        // Each letter's voxels, read back from the letters' tables: per slot.
        std::vector<uint64_t> perSlot(256, 0);
        for (ComponentHandle h : b.letters) {
            const GeometryBlob& blob = scene.geometryPool[size_t(scene.chunks[scene.components[h].chunkHandle].geometryPoolIndex)];
            utils::forEachTileVoxel(utils::blobTiles(blob), [&](const core::ivec3&, uint8_t slot) { perSlot[slot]++; });
        }
        check(!b.letters.empty(), std::to_string(b.letters.size()) + " letters tiles");
        const ComponentRecord& letters = scene.components[b.letters.front()];
        for (int i = 0; i < logo::LETTERS; i++) {
            const std::string name(1, logo::WORD[i]);
            uint64_t front = 0;
            for (int k = 0; k < logo::FACE_SHADES; k++) front += perSlot[size_t(b.frontSlot[i] + k)];
            const uint64_t back = perSlot[b.backSlot[i]] + perSlot[b.rimSlot[i]];
            check(glyphCount[i] > 1500, name + ": " + std::to_string(glyphCount[i]) + " glyph voxels");
            check(front == glyphCount[i] * uint64_t(logo::FRONT) && front == b.frontVoxels[i],
                  name + ": face " + std::to_string(front) + " voxels (" + std::to_string(logo::FRONT) + " deep)");
            check(back > glyphCount[i] * uint64_t(logo::BACK) && back == b.backVoxels[i] && perSlot[b.backSlot[i]] == glyphCount[i] * uint64_t(logo::BACK),
                  name + ": light " + std::to_string(back) + " voxels (its rim " + std::to_string(logo::HALO) + " past the face)");
            const Material& faceM = letters.materialPalette[b.frontSlot[i]];
            const Material& backM = letters.materialPalette[b.backSlot[i]];
            const auto& c = logo::COLOURS[size_t(i)];
            const Color fc = unpackColor(faceM.packedColor);
            check(std::abs(int(fc.r) - c[0]) <= 1 && std::abs(int(fc.g) - c[1]) <= 1 && std::abs(int(fc.b) - c[2]) <= 1,
                  name + ": face colour " + std::to_string(fc.r) + "," + std::to_string(fc.g) + "," + std::to_string(fc.b));
            const Color lc = unpackColor(materialEffectiveEmissionColor(backM));
            // The light's hue is the face's: its strongest channel the same one.
            auto strongest = [](int r, int g, int bl) { return r >= g && r >= bl ? 0 : g >= bl ? 1 : 2; };
            check(strongest(lc.r, lc.g, lc.b) == strongest(c[0], c[1], c[2]),
                  name + ": light colour " + std::to_string(lc.r) + "," + std::to_string(lc.g) + "," + std::to_string(lc.b));
            const float backGlow = materialEmissiveStrength(backM), faceGlow = materialEmissiveStrength(faceM);
            check(backGlow > 1.0f && faceGlow < 0.25f * backGlow,
                  name + ": glow " + fmt::format("{:.2f}", backGlow) + ", face " + fmt::format("{:.2f}", faceGlow));
        }
        // Every letter distinct: no two share a face colour.
        bool distinct = true;
        for (int i = 0; i < logo::LETTERS; i++)
            for (int j = i + 1; j < logo::LETTERS; j++)
                if (letters.materialPalette[b.frontSlot[i]].packedColor == letters.materialPalette[b.frontSlot[j]].packedColor) distinct = false;
        check(distinct, "eight distinct letter colours");

        // The film emitter list finds the lights: every letter's back layer.
        film::Emitters emitters;
        film::updateEmitters(scene, emitters, 4);
        check(emitters.count > 1000 && !emitters.truncated, "film finds " + std::to_string(emitters.count) + " lights from " +
              std::to_string(emitters.voxels) + " emissive voxels");

        // The wall: its extent covers the framed view (with the drift) round the word, and its relief stays
        // behind the letters.
        const float viewWidth = b.wordWidth * FRAME_WIDTH + 2.0f * DRIFT_X, viewHeight = viewWidth / 2.0f;
        check(b.wall.size() == size_t((logo::WALL_WIDTH + logo::CHUNK - 1) / logo::CHUNK) * size_t((logo::WALL_HEIGHT + logo::CHUNK - 1) / logo::CHUNK),
              std::to_string(b.wall.size()) + " wall tiles");
        check(b.wallHigh.x - b.wallLow.x > 1.15f * viewWidth && b.wallHigh.y - b.wallLow.y > 1.15f * viewHeight,
              fmt::format("wall {:.2f} x {:.2f} m covers the view ({:.2f} x {:.2f} m)", b.wallHigh.x - b.wallLow.x,
                          b.wallHigh.y - b.wallLow.y, viewWidth, viewHeight));
        uint64_t wall = 0;
        int highest = 0;
        for (ComponentHandle h : b.wall) {
            const ComponentRecord& rec = scene.components[h];
            const utils::TileTable& tiles = utils::blobTiles(scene.geometryPool[size_t(scene.chunks[rec.chunkHandle].geometryPoolIndex)]);
            wall += utils::tileTableVoxelCount(tiles);
            core::ivec3 lo, hi;
            if (utils::tileTableBounds(tiles, lo, hi)) highest = std::max(highest, hi.z);
        }
        check(wall == b.wallVoxels && wall > uint64_t(logo::WALL_WIDTH) * logo::WALL_HEIGHT * logo::SLAB,
              "wall " + std::to_string(wall) + " voxels");
        check(highest - logo::SLAB < logo::GAP, "the wall's relief (" + std::to_string(highest - logo::SLAB) + " voxels) stays clear of the letters");
        // Relief: the wall's face is not flat.
        int lowest = 99, top = 0;
        for (int y = 0; y < 512; y += 7)
            for (int x = 0; x < 512; x += 5) { const int r = logo::wallRelief(x, y); lowest = std::min(lowest, r); top = std::max(top, r); }
        check(top - lowest >= 4, "the wall's relief spans " + std::to_string(top - lowest) + " voxels");
        std::printf("LOGOTEST: %s\n", failures == 0 ? "passed" : "FAILED");
        return failures == 0 ? 0 : 1;
    }
}

int main(int argc, char** argv) {
    projv::ui::setCommandLine(argc, argv);
    bool headless = std::getenv("LOGO_SELFTEST") != nullptr;
    for (int i = 1; i < argc; i++)
        if (std::string(argv[i]) == "--headless-check") headless = true;

    logo::Glyphs glyphs;
    std::filesystem::path assets = "assets";
    if (!std::filesystem::exists(assets / "glyphs.png")) assets = projv::core::executableDirectory() / "assets";
    if (!loadGlyphs(assets / "glyphs.png", glyphs)) return 1;
    if (headless) return headlessCheck(glyphs);

    projv::Application app;
    Demo& demo = app.world.ctx().emplace<Demo>();
    demo.glyphs = std::move(glyphs);
    demo.look.backGlow = envFloat("LOGO_BACK_GLOW", demo.look.backGlow);
    demo.look.frontGlow = envFloat("LOGO_FRONT_GLOW", demo.look.frontGlow);
    demo.look.glowSaturation = envFloat("LOGO_SATURATION", demo.look.glowSaturation);
    demo.look.rimGlow = envFloat("LOGO_RIM_GLOW", demo.look.rimGlow);
    if (const char* dir = std::getenv("LOGO_CAPTURE")) {
        Capture& c = demo.capture;
        c.dir = dir;
        if (const char* size = std::getenv("LOGO_SIZE")) std::sscanf(size, "%dx%d", &c.width, &c.height);
        c.settle = std::max(envInt("LOGO_SETTLE", c.settle), 2);
        c.loopSeconds = std::max(envFloat("LOGO_LOOP", 0.0f), 0.0f);
        c.loopFps = std::clamp(envFloat("LOGO_LOOP_FPS", c.loopFps), 1.0f, 120.0f);
        c.hold = std::max(envInt("LOGO_LOOP_HOLD", c.hold), 1);
    }
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "controls", controls);
    app.addSystem(projv::Stage::Render, "look", look, {.before = "scene gpu", .after = "", .group = ""});
    app.addSystem(projv::Stage::Render, "render", render, {.before = "", .after = "scene gpu", .group = ""});
    app.run();
    return 0;
}
