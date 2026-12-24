#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "core/application.h"
#include "data_structures/camera_view.h"
#include "runtime/audio.h"
#include "runtime/scene_bridge.h"
#include "utils/editing.h"
#include "utils/material.h"
#include "utils/scene_query.h"
#include "utils/voxel_management.h"

using namespace projv;

// Sources and a listener as entities, the mix pulled by hand (docs/plans/audio.md, S2).
namespace {
    constexpr const char* SONG = "chill_lofi.ogg";

    struct Stage60 {
        Application app;
        double now = 0.0;
        int finished = 0;

        explicit Stage60(uint32_t voices = 64) {
            app.clock = [this] { return now; };
            runtime::AudioConfig config;
            config.mixer.device = false;
            config.mixer.hrtf = false;
            config.mixer.voices = voices;
            config.folder = PROJV_AUDIO_ASSETS;
            REQUIRE(runtime::installAudio(app, config));
            app.events().on<AudioFinished>([this](const AudioFinished&) { finished++; });
            app.runFrame();
        }
        audio::Mixer& mixer() { return *runtime::audioMixer(app.world); }

        // One frame of the program and the sound that goes with it.
        std::vector<float> frame() {
            now += 1.0 / 60.0;
            app.runFrame();
            std::vector<float> out(2 * 800);
            REQUIRE(mixer().render(out));
            return out;
        }
        // Left and right, root mean square, over `frames`.
        core::vec2 hear(int frames) {
            core::vec2 sum(0.0f);
            for (int i = 0; i < frames; i++) {
                auto out = frame();
                for (size_t s = 0; s < out.size(); s += 2) sum += core::vec2(out[s] * out[s], out[s + 1] * out[s + 1]);
            }
            return core::vec2(std::sqrt(sum.x), std::sqrt(sum.y));
        }
        Entity source(core::vec3 position, const AudioSource& source) {
            Entity e = app.world.create();
            app.world.emplace<Transform>(e, Transform{position});
            app.world.emplace<AudioSource>(e, source);
            return e;
        }
    };
}

TEST_CASE("runtime audio: a source is heard from where its entity is, by the camera or a listener") {
    Stage60 stage;
    World& world = stage.app.world;
    world.ctx().emplace<CameraView>();   // at the origin, looking along +z: +x is to the left
    Entity speaker = stage.source({3.0f, 0.0f, 0.0f}, {.clip = SONG, .loop = true});
    core::vec2 heard = stage.hear(60);
    CHECK(heard.x > 10.0f * heard.y);

    world.patch<Transform>(speaker, [](Transform& t) { t.position.x = -3.0f; });
    stage.frame();
    heard = stage.hear(60);
    CHECK(heard.y > 10.0f * heard.x);

    // A listener takes over from the camera: turned round, it has the speaker on its left.
    Entity ears = world.create();
    world.emplace<Transform>(ears, Transform{core::vec3(0.0f), glm::angleAxis(3.14159265f, core::vec3(0.0f, 1.0f, 0.0f))});
    world.emplace<AudioListener>(ears);
    stage.frame();
    heard = stage.hear(60);
    CHECK(heard.x > 10.0f * heard.y);
    world.get<AudioListener>(ears).active = false;
    stage.frame();
    heard = stage.hear(60);
    CHECK(heard.y > 10.0f * heard.x);
}

TEST_CASE("runtime audio: a source stops with its flag, its component or its entity") {
    Stage60 stage;
    World& world = stage.app.world;
    Entity a = stage.source({}, {.clip = SONG, .loop = true}), b = stage.source({}, {.clip = SONG, .loop = true}),
           c = stage.source({}, {.clip = SONG, .loop = true});
    stage.frame();
    CHECK(stage.mixer().voiceCount() == 3);
    world.get<AudioSource>(a).playing = false;
    world.remove<AudioSource>(b);
    world.destroy(c);
    CHECK(stage.mixer().voiceCount() == 2);   // the entity's at once
    stage.frame();
    CHECK(stage.mixer().voiceCount() == 0);
    world.get<AudioSource>(a).playing = true;
    stage.frame();
    CHECK(stage.mixer().voiceCount() == 1);
    CHECK(stage.finished == 0);

    // Out and in again: the sources are data, and play again.
    runtime::uninstallAudio(stage.app);
    CHECK(runtime::audioMixer(world) == nullptr);
    CHECK_FALSE(runtime::playSound(world, SONG));
    stage.app.runFrame();
    runtime::AudioConfig config;
    config.mixer.device = false;
    config.folder = PROJV_AUDIO_ASSETS;
    REQUIRE(runtime::installAudio(stage.app, config));
    stage.frame();
    CHECK(stage.mixer().voiceCount() == 1);
}

TEST_CASE("runtime audio: a clip that ends says so once, and one that cannot be read does not try for ever") {
    Stage60 stage;
    World& world = stage.app.world;
    Entity song = stage.source({}, {.clip = SONG});
    Entity missing = stage.source({}, {.clip = "no such file.wav", .loop = true});
    stage.frame();
    stage.frame();
    CHECK(stage.finished == 1);   // the missing one
    CHECK_FALSE(world.get<AudioSource>(missing).playing);
    CHECK(world.get<AudioSource>(song).playing);
    std::vector<float> second(2 * 48000);
    for (int i = 0; i < 600 && stage.mixer().voiceCount() > 0; i++) stage.mixer().render(second);
    stage.frame();
    stage.frame();
    CHECK(stage.finished == 2);
    CHECK_FALSE(world.get<AudioSource>(song).playing);
}

TEST_CASE("runtime audio: a looped source that lost its voice gets it back") {
    Stage60 stage(1);
    World& world = stage.app.world;
    Entity ambience = stage.source({}, {.clip = SONG, .loop = true});
    stage.frame();
    audio::VoiceHandle shout = runtime::playSound(world, SONG, {.loop = true, .priority = 1});
    REQUIRE(shout);
    stage.frame();
    CHECK(world.get<AudioSource>(ambience).playing);   // waiting
    CHECK(stage.mixer().playing(shout));
    stage.mixer().stop(shout);
    CHECK(stage.mixer().voiceCount() == 0);
    stage.frame();
    CHECK(stage.mixer().voiceCount() == 1);
    CHECK(stage.finished == 0);
}

TEST_CASE("runtime audio: what comes nearer is higher, and what leaves is lower") {
    // A tone, counted by how often it crosses zero.
    auto crossings = [](float speed, float doppler) {
        Stage60 stage;
        World& world = stage.app.world;
        std::vector<float> tone(48000);
        for (size_t i = 0; i < tone.size(); i++) tone[i] = 0.5f * std::sin(6.2831853f * 1000.0f * float(i) / 48000.0f);
        const std::string file = (std::filesystem::temp_directory_path() / ("projv_test_tone_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav")).string();
        {
            std::vector<int16_t> pcm(tone.size());
            for (size_t i = 0; i < tone.size(); i++) pcm[i] = int16_t(tone[i] * 32767.0f);
            const uint32_t bytes = uint32_t(pcm.size() * 2), riff = 36 + bytes, size = 16, rate = 48000, second = 96000;
            const uint16_t format = 1, channels = 1, block = 2, bits = 16;
            std::ofstream out(file, std::ios::binary);
            auto put = [&](const auto& v) { out.write(reinterpret_cast<const char*>(&v), sizeof v); };
            out << "RIFF"; put(riff); out << "WAVEfmt "; put(size); put(format); put(channels); put(rate); put(second); put(block);
            put(bits); out << "data"; put(bytes);
            out.write(reinterpret_cast<const char*>(pcm.data()), std::streamsize(bytes));
        }
        const float start = speed > 0.0f ? 10.0f : 110.0f;
        Entity siren = stage.source({0.0f, 0.0f, start}, {.clip = file, .referenceDistance = 200.0f, .loop = true, .doppler = doppler});
        int count = 0;
        float last = 0.0f;
        for (int i = 0; i < 90; i++) {
            world.patch<Transform>(siren, [&](Transform& t) { t.position.z += speed / 60.0f; });
            auto out = stage.frame();
            if (i < 30) continue;   // until its speed is known
            for (size_t s = 0; s < out.size(); s += 2) {
                if ((out[s] > 0.0f) != (last > 0.0f)) count++;
                last = out[s];
            }
        }
        return count / 2.0;   // over one second: hertz
    };
    CHECK(crossings(0.0f, 1.0f) == doctest::Approx(1000.0).epsilon(0.005));
    CHECK(crossings(34.3f, 0.0f) == doctest::Approx(1000.0).epsilon(0.005));
    CHECK(crossings(34.3f, 1.0f) == doctest::Approx(1000.0 / 1.1).epsilon(0.01));
    CHECK(crossings(-34.3f, 1.0f) == doctest::Approx(1000.0 / 0.9).epsilon(0.01));
}

TEST_CASE("runtime audio: a source is saved as it is") {
    AudioSource source{.clip = "hum.ogg", .gain = 0.5f, .referenceDistance = 2.0f, .loop = true, .stream = true, .playing = false,
                       .priority = 3, .bus = "machines", .offset = {1.0f, 2.0f, 3.0f}, .doppler = 0.25f};
    Stage60 stage;
    World& world = stage.app.world;
    Entity from = world.create(), to = world.create();
    world.emplace<AudioSource>(from, source);
    world.emplace<AudioListener>(from, false);
    runtime::applyEntityComponents(world, to, runtime::entityComponents(world, from));
    REQUIRE(world.all_of<AudioSource, AudioListener>(to));
    const AudioSource& read = world.get<AudioSource>(to);
    CHECK(read.clip == source.clip);
    CHECK(read.gain == source.gain);
    CHECK(read.referenceDistance == source.referenceDistance);
    CHECK(read.loop);
    CHECK(read.stream);
    CHECK_FALSE(read.playing);
    CHECK(read.priority == 3);
    CHECK(read.bus == "machines");
    CHECK(read.offset == source.offset);
    CHECK(read.doppler == source.doppler);
    CHECK_FALSE(world.get<AudioListener>(to).active);
}

namespace {
    // A wall across z = 5, `thick` voxels of a quarter metre, 8 m wide and high about the origin.
    ComponentHandle buildWall(Scene& scene, int thick, const char* physics) {
        const ComponentHandle wall = utils::addComponent(scene, ComponentKind::Chunk, "wall", INVALID_COMPONENT_HANDLE, 16, 0.25f);
        std::vector<PendingVoxelOp> ops;
        for (int z = 0; z < thick; z++)
            for (int y = 0; y < 32; y++)
                for (int x = 0; x < 32; x++) ops.push_back({true, core::ivec3(x, y, z), packRGB10(0.5f, 0.5f, 0.5f)});
        utils::queueVoxelAdd(scene, wall, ops);
        utils::updateScene(scene);
        utils::setComponentTransform(scene, wall, {-4.0f, -4.0f, 5.0f}, core::quat(1, 0, 0, 0), 1.0f);
        for (size_t slot = 0; slot < scene.components[wall].materialPalette.size(); slot++)
            utils::setMaterialPhysics(scene, wall, uint8_t(slot), physics);
        return wall;
    }
    runtime::OcclusionConfig plaster(bool threaded) {
        runtime::OcclusionConfig config;
        config.on = true;
        config.threaded = threaded;
        config.materials["plaster"] = {core::vec3(20.0f, 40.0f, 80.0f)};
        return config;
    }
    core::vec3 mean(const std::vector<runtime::SoundRay>& rays) {
        core::vec3 sum(0.0f);
        for (const auto& ray : rays) sum += ray.through;
        return rays.empty() ? core::vec3(-1.0f) : sum / float(rays.size());
    }
}

TEST_CASE("runtime audio: a wall takes from a sound by what it is and how thick, and a hole lets it through") {
    for (bool threaded : {false, true}) {
        CAPTURE(threaded);
        Stage60 stage;
        World& world = stage.app.world;
        Scene& scene = world.ctx().emplace<Scene>();
        const ComponentHandle wall = buildWall(scene, 2, "plaster");   // half a metre
        world.ctx().emplace<CameraView>();
        *runtime::audioOcclusion(world) = plaster(threaded);
        stage.source({0.0f, 0.0f, 10.0f}, {.clip = SONG, .referenceDistance = 10.0f, .loop = true});
        auto settle = [&] {
            for (int i = 0; i < 40; i++) {
                if (threaded) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                stage.frame();
            }
        };
        settle();
        REQUIRE(runtime::soundRays(world).size() == 16);
        core::vec3 through = mean(runtime::soundRays(world));
        CHECK(-20.0 * std::log10(through.x) == doctest::Approx(10.0).epsilon(0.002));   // 20 dB a metre, half a metre
        CHECK(-20.0 * std::log10(through.y) == doctest::Approx(20.0).epsilon(0.002));
        CHECK(-20.0 * std::log10(through.z) == doctest::Approx(40.0).epsilon(0.002));

        // Broken through where the sound comes.
        std::vector<PendingVoxelOp> hole;
        for (int z = 0; z < 2; z++)
            for (int y = 12; y < 20; y++)
                for (int x = 12; x < 20; x++) hole.push_back({false, core::ivec3(x, y, z), 0});
        utils::queueVoxelRemove(scene, wall, hole);
        utils::updateScene(scene);
        settle();
        CHECK(mean(runtime::soundRays(world)) == core::vec3(1.0f));

        // From beside the hole, some rays through it and some not: neither one nor the other.
        world.ctx().get<CameraView>().position = {2.0f, 0.0f, 0.0f};
        settle();
        through = mean(runtime::soundRays(world));
        CHECK(through.z > 0.05f);
        CHECK(through.z < 0.95f);

        runtime::audioOcclusion(world)->on = false;
        settle();
        CHECK(runtime::soundRays(world).empty());
    }
}

TEST_CASE("runtime audio: what a wall takes is not heard, from the first moment, one-shots too") {
    auto heard = [](bool wall, bool shot) {
        Stage60 stage;
        World& world = stage.app.world;
        Scene& scene = world.ctx().emplace<Scene>();
        if (wall) buildWall(scene, 2, "");   // of nothing the program has named: nothing gets through
        world.ctx().emplace<CameraView>();
        *runtime::audioOcclusion(world) = plaster(false);
        stage.frame();
        if (shot) runtime::playSound(world, SONG, {.position = {0.0f, 0.0f, 10.0f}});
        else stage.source({0.0f, 0.0f, 10.0f}, {.clip = SONG});
        return stage.hear(60).x;
    };
    for (bool shot : {false, true}) {
        CHECK(heard(false, shot) > 0.0f);
        CHECK(heard(true, shot) == 0.0f);
    }
}

TEST_CASE("runtime audio: a source is not in its own way") {
    Stage60 stage;
    World& world = stage.app.world;
    runtime::installSceneBridge(stage.app);
    Scene& scene = world.ctx().emplace<Scene>();
    const Entity box = runtime::spawnComponent(world, buildWall(scene, 4, "plaster"));
    world.emplace<AudioSource>(box, AudioSource{.clip = SONG, .loop = true, .offset = {4.0f, 4.0f, 0.5f}});   // in its middle
    world.ctx().emplace<CameraView>();
    *runtime::audioOcclusion(world) = plaster(false);
    stage.frame();
    CHECK(mean(runtime::soundRays(world)) == core::vec3(1.0f));
}
