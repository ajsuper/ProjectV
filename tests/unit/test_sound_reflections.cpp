#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <thread>
#include <vector>

#include "../../src/runtime/sound_reflections.h"
#include "core/application.h"
#include "data_structures/camera_view.h"
#include "runtime/audio.h"
#include "runtime/scene_bridge.h"
#include "utils/editing.h"
#include "utils/material.h"
#include "utils/scene_query.h"
#include "utils/voxel_management.h"

using namespace projv;

// The echo traced through voxels, against what room acoustics says of a room that shape (docs/plans/audio.md, S5).
namespace {
    using namespace projv::runtime;
    constexpr float VOXEL = 0.5f;
    constexpr const char* CLIP = "chill_lofi.ogg";

    // Voxels `size` big where solid(voxel), of the material "wall".
    ComponentHandle build(Scene& scene, core::ivec3 size, core::vec3 at, auto solid) {
        const ComponentHandle h = utils::addComponent(scene, ComponentKind::Chunk, "room", INVALID_COMPONENT_HANDLE, 16, VOXEL);
        std::vector<PendingVoxelOp> ops;
        for (int z = 0; z < size.z; z++)
            for (int y = 0; y < size.y; y++)
                for (int x = 0; x < size.x; x++)
                    if (solid(core::ivec3(x, y, z))) ops.push_back({true, core::ivec3(x, y, z), packRGB10(0.5f, 0.5f, 0.5f)});
        utils::queueVoxelAdd(scene, h, ops);
        utils::updateScene(scene);
        utils::setComponentTransform(scene, h, at, core::quat(1, 0, 0, 0), 1.0f);
        for (size_t slot = 0; slot < scene.components[h].materialPalette.size(); slot++)
            utils::setMaterialPhysics(scene, h, uint8_t(slot), "wall");
        return h;
    }
    // A closed box, `inside` voxels within, its inner corner at 0.
    ComponentHandle box(Scene& scene, core::ivec3 inside) {
        return build(scene, inside + 2, core::vec3(-VOXEL), [=](core::ivec3 v) {
            return glm::any(glm::equal(v, core::ivec3(0))) || glm::any(glm::equal(v, inside + 1));
        });
    }
    OcclusionConfig wall(core::vec3 absorption) {
        OcclusionConfig config;
        config.materials["wall"].absorption = absorption;
        return config;
    }
    Reflections trace(const Scene& scene, const OcclusionConfig& materials, core::vec3 ears, core::vec3 source, int rays = 2000) {
        ReflectionJob job;
        job.ears = ears;
        job.rays = rays;
        job.bounces = 16;
        job.reach = 60.0f;
        SoundPath path;
        path.at = source;
        job.paths.push_back(path);
        gatherReflectionVolumes(scene, materials, job);
        return traceReflections(std::move(job));
    }
}

TEST_CASE("sound reflections: a closed room's decay and loudness are the formulas'") {
    for (core::ivec3 inside : {core::ivec3(20, 20, 20), core::ivec3(12, 6, 10), core::ivec3(40, 16, 30)}) {
        CAPTURE(inside.x);
        Scene scene;
        box(scene, inside);
        const core::vec3 size = core::vec3(inside) * VOXEL;
        const float volume = size.x * size.y * size.z, surface = 2.0f * (size.x * size.y + size.y * size.z + size.z * size.x);
        const core::vec3 absorption(0.05f, 0.2f, 0.5f);
        const Reflections room = trace(scene, wall(absorption), size * core::vec3(0.4f, 0.5f, 0.35f), size * core::vec3(0.7f, 0.4f, 0.7f));
        for (int b = 0; b < 3; b++) {
            CAPTURE(b);
            // Eyring: 0.161 V / (-S ln(1 - a)). Ours is the mean of the decay, which Sabine's has the a of.
            const float sabine = 0.161f * volume / (surface * absorption[b]), eyring = 0.161f * volume / (-surface * std::log(1.0f - absorption[b]));
            CHECK(room.decay[b] > 0.85f * eyring);
            CHECK(room.decay[b] < 1.15f * sabine);
            // The field a source fills a room with: 4 P / R, R = S a / (1 - a), where straight at a metre is P / 4 pi.
            const float field = 16.0f * 3.14159265f * (1.0f - absorption[b]) / (surface * absorption[b]);
            const float energy = room.heard[0].bands[b] * room.heard[0].bands[b];
            CHECK(energy > 0.75f * field);   // the low band with more than a third of it past the last bounce traced
            CHECK(energy < 1.35f * field);
        }
        CHECK(room.delay > 0.0f);
    }
}

TEST_CASE("sound reflections: a field, a hole, a dead room and a shut one") {
    const OcclusionConfig materials = wall(core::vec3(0.05f));
    Scene field;
    build(field, {60, 1, 60}, {-15.0f, -0.5f, -15.0f}, [](core::ivec3) { return true; });
    const Reflections open = trace(field, materials, {0.0f, 1.7f, 0.0f}, {4.0f, 1.0f, 0.0f});
    CHECK(open.decay.y < 0.15f);
    CHECK(open.heard[0].bands.y > 0.0f);   // the ground's

    Scene closed, holed;
    box(closed, {20, 8, 20});
    build(holed, {22, 10, 22}, core::vec3(-VOXEL), [](core::ivec3 v) {   // no roof
        return v.x == 0 || v.y == 0 || v.z == 0 || v.x == 21 || v.z == 21;
    });
    const core::vec3 ears(4.0f, 1.7f, 4.0f), source(7.0f, 1.0f, 7.0f);
    const Reflections shut = trace(closed, materials, ears, source), roofless = trace(holed, materials, ears, source);
    CHECK(roofless.decay.y < 0.4f * shut.decay.y);
    CHECK(roofless.heard[0].bands.y < 0.7f * shut.heard[0].bands.y);
    CHECK(roofless.heard[0].bands.y > open.heard[0].bands.y);

    // Nothing given back by what no one named; and a source outside a room that lets nothing in.
    const Reflections dead = trace(closed, OcclusionConfig{}, ears, source);
    CHECK(dead.heard[0].bands == core::vec3(0.0f));
    CHECK(trace(closed, materials, ears, {30.0f, 1.0f, 7.0f}).heard[0].bands == core::vec3(0.0f));
    // Nowhere at all.
    Scene empty;
    const Reflections nowhere = trace(empty, materials, ears, source);
    CHECK(nowhere.decay == core::vec3(0.0f));
    CHECK(nowhere.heard[0].bands == core::vec3(0.0f));
}

TEST_CASE("sound reflections: a sound in the next room comes round by the doorway") {
    // Two rooms, a wall between them with a door at one end, or none.
    auto rooms = [](Scene& scene, bool door) {
        build(scene, {32, 8, 18}, core::vec3(-VOXEL), [=](core::ivec3 v) {
            const bool shell = v.x == 0 || v.y == 0 || v.z == 0 || v.x == 31 || v.y == 7 || v.z == 17;
            return shell || (v.x == 16 && !(door && v.z > 12 && v.y < 5));
        });
    };
    Scene with, without;
    rooms(with, true);
    rooms(without, false);
    const core::vec3 ears(4.0f, 1.7f, 2.0f), source(11.0f, 1.0f, 2.0f);
    const float through = trace(with, wall(core::vec3(0.1f)), ears, source).heard[0].bands.y;
    CHECK(through > 0.02f);
    CHECK(trace(without, wall(core::vec3(0.1f)), ears, source).heard[0].bands.y == 0.0f);
    // Louder in the room it is in; and a sound asked about later is told the same, near enough.
    const Reflections beside = trace(with, wall(core::vec3(0.1f)), {13.0f, 1.7f, 5.0f}, source);
    CHECK(beside.heard[0].bands.y > 2.0f * through);
    CHECK(echoOf(beside, source, {}, 100000).y == doctest::Approx(beside.heard[0].bands.y).epsilon(0.001));
    CHECK(echoOf(beside, source, {}, 400).y == doctest::Approx(beside.heard[0].bands.y).epsilon(0.3));
}

TEST_CASE("audio: with reflections on, a room is heard, on this thread or the worker, and off it is not") {
    for (bool threaded : {false, true}) {
        CAPTURE(threaded);
        Application app;
        double now = 0.0;
        app.clock = [&now] { return now; };
        World& world = app.world;
        Scene& scene = world.ctx().emplace<Scene>();
        world.ctx().emplace<CameraView>().position = {4.0f, 1.7f, 4.0f};
        runtime::installSceneBridge(app);
        runtime::AudioConfig config;
        config.mixer.device = false;
        config.folder = PROJV_AUDIO_ASSETS;
        config.occlusion.materials["wall"].absorption = core::vec3(0.05f);
        config.reflections.on = true;
        config.reflections.threaded = threaded;
        REQUIRE(runtime::installAudio(app, config));
        box(scene, {20, 8, 20});
        const Entity speaker = world.create();
        world.emplace<Transform>(speaker, Transform{{7.0f, 1.0f, 7.0f}});
        world.emplace<AudioSource>(speaker, AudioSource{.clip = CLIP, .loop = true});
        std::vector<float> out(2 * 800);
        double heard = 0.0;
        auto run = [&](int frames) {
            heard = 0.0;
            for (int i = 0; i < frames; i++) {
                now += 1.0 / 60.0;
                app.runFrame();
                if (threaded) std::this_thread::sleep_for(std::chrono::milliseconds(2));
                runtime::audioMixer(world)->render(out);
                for (float s : out) heard += double(s) * s;
            }
        };
        run(90);
        CHECK(runtime::soundRoom(world).decay.y > 1.0f);
        // The song stopped, the room rings on; with reflections off it does not.
        world.get<AudioSource>(speaker).playing = false;
        run(10);
        run(10);
        CHECK(heard > 0.0);
        runtime::audioReflections(world)->on = false;
        run(40);   // it dies away, not cut
        run(10);
        CHECK(heard == 0.0);
        CHECK(runtime::soundRoom(world).decay == core::vec3(0.0f));
        // Edited while it is traced.
        runtime::audioReflections(world)->on = true;
        world.get<AudioSource>(speaker).playing = true;
        for (int i = 0; i < 40; i++) {
            utils::queueVoxelAdd(scene, 0, {{false, core::ivec3(5 + i % 10, 9, 5 + i / 10), 0u}});
            utils::updateScene(scene);
            run(1);
        }
    }
}
