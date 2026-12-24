#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/application.h"
#include "data_structures/camera_view.h"
#include "runtime/impact_sounds.h"
#include "runtime/physics.h"
#include "runtime/scene_bridge.h"
#include "utils/editing.h"
#include "utils/material.h"
#include "utils/scene_query.h"
#include "utils/voxel_management.h"

using namespace projv;

// Hits and breaks heard (docs/plans/audio.md, S4), the mix pulled by hand.
namespace {
    constexpr const char* CLIP = "chill_lofi.ogg";   // any clip will do

    struct Yard {
        Application app;
        double now = 0.0;
        Entity floor = NullEntity;

        explicit Yard(bool sounds = true, runtime::ImpactSoundConfig config = {}, uint32_t dustVoxels = 0, bool occlusion = false) {
            app.clock = [this] { return now; };
            World& world = app.world;
            world.ctx().emplace<Scene>();
            world.ctx().emplace<CameraView>().position = {0.0f, 2.0f, -6.0f};
            runtime::installSceneBridge(app);
            runtime::PhysicsConfig physics;
            physics.dustVoxels = dustVoxels;
            runtime::installPhysics(app, physics);
            runtime::PhysicsMaterial wood, stone;
            wood.density = 600.0f;
            stone.density = 2400.0f;
            stone.strength = 2e4f;
            stone.shardSize = 0.25f;
            runtime::definePhysicsMaterial(world, "wood", wood);
            runtime::definePhysicsMaterial(world, "stone", stone);
            if (sounds) {
                runtime::AudioConfig audio;
                audio.mixer.device = false;
                audio.occlusion.on = occlusion;   // everything opaque
                audio.folder = PROJV_AUDIO_ASSETS;
                REQUIRE(runtime::installAudio(app, audio));
                REQUIRE(runtime::installImpactSounds(app, config));
            }
            floor = block({40, 2, 40}, {-5.0f, -0.5f, -5.0f}, "stone");
            world.emplace<StaticCollider>(floor);
        }
        // Of quarter-metre voxels.
        Entity block(core::ivec3 size, core::vec3 at, const char* physics) {
            Scene& scene = app.world.ctx().get<Scene>();
            const ComponentHandle h = utils::addComponent(scene, ComponentKind::Chunk, physics, INVALID_COMPONENT_HANDLE, 16, 0.25f);
            std::vector<PendingVoxelOp> ops;
            for (int z = 0; z < size.z; z++)
                for (int y = 0; y < size.y; y++)
                    for (int x = 0; x < size.x; x++) ops.push_back({true, core::ivec3(x, y, z), packRGB10(0.5f, 0.5f, 0.5f)});
            utils::queueVoxelAdd(scene, h, ops);
            utils::updateScene(scene);
            utils::setComponentTransform(scene, h, at, core::quat(1, 0, 0, 0), 1.0f);
            const size_t slots = scene.components[h].materialPalette.size();
            for (size_t slot = 0; slot < slots; slot++) utils::setMaterialPhysics(scene, h, uint8_t(slot), physics);
            return runtime::spawnComponent(app.world, h);
        }
        void run(int frames) {
            for (int i = 0; i < frames; i++) {
                now += 1.0 / 60.0;
                app.runFrame();
            }
        }
        runtime::ImpactSoundStats stats() { return runtime::impactSoundStats(app.world); }
        uint32_t voices() { return runtime::audioMixer(app.world)->voiceCount(); }
    };

    runtime::ImpactSoundConfig only(const char* material, bool hits, bool breaks) {
        runtime::ImpactSoundConfig config;
        if (hits) config.materials[material].hits = {CLIP};
        if (breaks) config.materials[material].breaks = {CLIP};
        return config;
    }
}

TEST_CASE("impact sounds: what lands is heard once, as what it is and what it lands on") {
    for (const char* material : {"wood", "stone"}) {
        CAPTURE(material);
        Yard yard(true, only(material, true, false));
        yard.app.world.emplace<RigidBody>(yard.block({2, 2, 2}, {0.0f, 1.5f, 0.0f}, "wood"));
        yard.run(10);
        CHECK(yard.stats().played == 0);   // still falling
        yard.run(120);
        CHECK(yard.stats().played >= 1);
        CHECK(yard.stats().played <= 3);   // it may rock once or twice
        const auto settled = yard.stats().played;
        yard.run(120);
        CHECK(yard.stats().played == settled);
    }
    Yard yard(true, only("glass", true, true));   // of nothing here
    yard.app.world.emplace<RigidBody>(yard.block({2, 2, 2}, {0.0f, 1.5f, 0.0f}, "wood"));
    yard.run(120);
    CHECK(yard.stats().played == 0);
}

TEST_CASE("impact sounds: neither what struck nor what it struck muffles it, and a softer knock is duller") {
    // The loudest tenth of a second of a crate landing, and its treble's share of it.
    auto landing = [](bool occlusion, float height, float softTone) {
        runtime::ImpactSoundConfig config = only("wood", true, false);
        config.pitchVariation = config.volumeVariation = 0.0f;
        config.softTone = softTone;
        config.loudEnergy = 20000.0f;
        Yard yard(true, config, 0, occlusion);
        yard.app.world.emplace<RigidBody>(yard.block({2, 2, 2}, {0.0f, height, 0.0f}, "wood"));
        std::vector<float> out(2 * 800);
        double most = 0.0, treble = 0.0;
        for (int i = 0; i < 90; i++) {
            yard.run(1);
            runtime::audioMixer(yard.app.world)->render(out);
            double sum = 0.0, bent = 0.0;
            for (size_t s = 4; s < out.size(); s++) {
                sum += double(out[s]) * out[s];
                const double bend = double(out[s]) - 2.0 * out[s - 2] + out[s - 4];
                bent += bend * bend;
            }
            if (sum > most) { most = sum; treble = bent / sum; }
        }
        return std::pair{std::sqrt(most), treble};
    };
    const auto open = landing(false, 1.5f, 1.0f), muffled = landing(true, 1.5f, 1.0f);
    CHECK(open.first > 0.0);
    CHECK(muffled.first > 0.9 * open.first);
    CHECK(landing(false, 1.5f, 0.2f).second < 0.7 * open.second);
    CHECK(landing(false, 2.5f, 1.0f).first > 1.1 * open.first);
}

TEST_CASE("impact sounds: a break is heard, and a cut is not") {
    uint32_t dust = 0;
    SUBCASE("in pieces") {}
    SUBCASE("all to dust") { dust = 4096; }
    Yard yard(true, only("stone", false, true), dust);
    World& world = yard.app.world;
    const Entity wall = yard.block({12, 12, 3}, {-1.5f, 0.0f, 0.0f}, "stone");
    world.emplace<StaticCollider>(wall);
    yard.run(5);
    runtime::editVoxels(world, wall, runtime::voxelsInSphere(world, wall, {-1.0f, 2.5f, 0.4f}, 0.4f));
    yard.run(5);
    CHECK(yard.stats().played == 0);
    runtime::Strike strike;
    strike.at = {0.5f, 1.5f, 0.1f};
    strike.reach = 0.7f;
    runtime::fracture(world, wall, strike);
    yard.run(3);
    CHECK(yard.stats().played == 1);
    CHECK(yard.voices() == 1);
}

TEST_CASE("impact sounds: a break is of what broke, not of what else its body is made of") {
    for (const char* heard : {"stone", "wood"}) {
        CAPTURE(heard);
        Yard yard(true, only(heard, false, true));
        World& world = yard.app.world;
        Scene& scene = world.ctx().get<Scene>();
        const Entity wall = yard.block({12, 12, 3}, {-1.5f, 0.0f, 0.0f}, "wood");   // wood does not break here
        const ComponentHandle h = world.get<VoxelComponent>(wall).handle;
        std::vector<PendingVoxelOp> ops;
        for (int z = 0; z < 3; z++)
            for (int y = 4; y < 12; y++)
                for (int x = 0; x < 12; x++) ops.push_back({true, core::ivec3(x, y, z), packRGB10(0.9f, 0.1f, 0.1f)});
        const size_t before = scene.components[h].materialPalette.size();
        utils::queueVoxelAdd(scene, h, ops);
        utils::updateScene(scene);
        for (size_t slot = before; slot < scene.components[h].materialPalette.size(); slot++)
            utils::setMaterialPhysics(scene, h, uint8_t(slot), "stone");
        world.emplace<StaticCollider>(wall);
        yard.run(5);
        runtime::Strike strike;
        strike.at = {0.0f, 2.2f, 0.1f};
        strike.reach = 0.5f;
        runtime::fracture(world, wall, strike);
        yard.run(3);
        CHECK(yard.stats().played == (std::string(heard) == "stone" ? 1 : 0));
    }
}

TEST_CASE("impact sounds: a walker's steps, one a stride, of the ground under it") {
    runtime::ImpactSoundConfig config;
    config.materials["stone"].steps = {CLIP};
    config.materials["wood"].hits = {CLIP};
    Yard yard(true, config);
    World& world = yard.app.world;
    const Entity walker = world.create();
    world.emplace<Transform>(walker, Transform{{-3.0f, 0.01f, 0.0f}});
    world.emplace<CharacterController>(walker);
    world.emplace<runtime::Footsteps>(walker);
    auto walk = [&](float speed, int frames) {
        const auto before = yard.stats().played;
        for (int i = 0; i < frames; i++) {
            runtime::setCharacterInput(world, walker, {speed, 0.0f, 0.0f});
            yard.run(1);
        }
        return yard.stats().played - before;
    };
    walk(0.0f, 30);
    CHECK(walk(0.0f, 60) == 0);
    const auto steps = walk(3.0f, 90);   // 4.5 m: at 0.75, 2.25 and 3.75
    CHECK(steps == 3);
    CHECK(walk(0.0f, 60) == 0);

    runtime::setCharacterInput(world, walker, core::vec3(0.0f), true, 4.0f);
    const auto before = yard.stats().played;
    yard.run(20);
    CHECK(yard.stats().played == before);   // in the air
    yard.run(60);
    CHECK(yard.stats().played == before + 1);

    // At a wall: it gets nowhere, so nothing. And on wood, which has no steps here.
    const Entity wall = yard.block({2, 8, 16}, {2.2f, 0.0f, -2.0f}, "wood");
    world.emplace<StaticCollider>(wall);
    walk(3.0f, 60);
    CHECK(walk(3.0f, 90) == 0);
    world.get<Transform>(walker).position = {2.45f, 2.05f, 0.0f};
    world.remove<PhysicsCharacter, CharacterController>(walker);   // made again there
    world.emplace<CharacterController>(walker);
    walk(0.0f, 30);
    const auto onWood = yard.stats().played;
    for (int i = 0; i < 40; i++) {
        runtime::setCharacterInput(world, walker, {0.0f, 0.0f, 1.0f});
        yard.run(1);
    }
    CHECK(runtime::characterState(world, walker).onGround);
    CHECK(runtime::characterState(world, walker).position.y > 1.9f);
    CHECK(runtime::characterState(world, walker).position.z > 0.5f);
    CHECK(yard.stats().played == onWood);
}

TEST_CASE("impact sounds: a crowd landing at once is a few sounds, not one each") {
    runtime::ImpactSoundConfig config = only("wood", true, false);
    config.perFrame = 4;
    Yard yard(true, config);
    for (int x = 0; x < 8; x++)
        for (int z = 0; z < 8; z++)
            yard.app.world.emplace<RigidBody>(yard.block({1, 1, 1}, {-3.0f + 0.5f * float(x), 1.5f, -3.0f + 0.5f * float(z)}, "wood"));
    uint64_t before = 0;
    for (int i = 0; i < 90; i++) {
        yard.run(1);
        CHECK(yard.stats().played - before <= 4);
        before = yard.stats().played;
    }
    CHECK(yard.stats().heard >= 64);
    CHECK(yard.stats().played >= 4);
    CHECK(yard.stats().played * 4 <= yard.stats().heard);
}

TEST_CASE("impact sounds: the simulation is the same with them as without") {
    auto end = [](bool sounds) {
        runtime::ImpactSoundConfig config = only("wood", true, true);
        config.materials["stone"] = config.materials["wood"];
        Yard yard(sounds, config);
        std::vector<Entity> crates;
        for (int i = 0; i < 6; i++) {
            crates.push_back(yard.block({2, 2, 2}, {0.1f * float(i), 1.0f + 0.7f * float(i), 0.07f * float(i)}, i % 2 ? "stone" : "wood"));
            yard.app.world.emplace<RigidBody>(crates.back());
        }
        yard.run(150);
        std::vector<core::vec3> places;
        for (Entity e : crates) places.push_back(yard.app.world.get<Transform>(e).position);
        return places;
    };
    CHECK(end(true) == end(false));
}

TEST_CASE("impact sounds: out with audio, and refused without it") {
    Yard yard(true, only("wood", true, true));
    runtime::uninstallAudio(yard.app);
    CHECK_FALSE(yard.app.hasModule("impact sounds"));
    CHECK_FALSE(runtime::installImpactSounds(yard.app));
    yard.app.world.emplace<RigidBody>(yard.block({2, 2, 2}, {0.0f, 1.5f, 0.0f}, "wood"));
    yard.run(60);
    CHECK(yard.stats().played == 0);
}

TEST_CASE("impact sounds: a material's sound is read from beside the rest of it") {
    const auto path = std::filesystem::temp_directory_path() /
        ("projv_test_materials_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json");
    auto write = [&](const char* text) { std::ofstream(path) << text; };
    write(R"({ "v": 1, "materials": [
        { "name": "oak", "density": 700, "sound": { "lossPerMetre": [1, 2, 3], "hits": ["a.ogg", "b.ogg"], "gain": 0.5 } },
        { "name": "air brick", "sound": { "breaks": ["c.ogg"], "steps": ["d.ogg"] } },
        { "name": "plain", "density": 5 } ] })");
    runtime::OcclusionConfig occlusion;
    runtime::ImpactSoundConfig impacts;
    REQUIRE(runtime::loadMaterialSounds(path.string(), &occlusion, &impacts));
    CHECK(occlusion.materials.size() == 1);
    CHECK(occlusion.materials["oak"].lossPerMetre == core::vec3(1.0f, 2.0f, 3.0f));
    CHECK(impacts.materials.size() == 2);
    CHECK(impacts.materials["oak"].hits.size() == 2);
    CHECK(impacts.materials["oak"].gain == 0.5f);
    CHECK(impacts.materials["air brick"].breaks == std::vector<std::string>{"c.ogg"});
    CHECK(impacts.materials["air brick"].steps == std::vector<std::string>{"d.ogg"});
    CHECK(runtime::loadMaterialSounds(path.string(), nullptr, nullptr));
    Application app;   // the physics reader takes the same file
    app.world.ctx().emplace<Scene>();
    runtime::installPhysics(app);
    CHECK(runtime::loadPhysicsMaterials(app.world, path.string()));
    write(R"({ "v": 1, "materials": [ { "name": "bad", "sound": { "lossPerMetre": [1, 2] } } ] })");
    CHECK_FALSE(runtime::loadMaterialSounds(path.string(), &occlusion, &impacts));
    CHECK_FALSE(runtime::loadMaterialSounds("no such file.json", &occlusion, &impacts));
    std::filesystem::remove(path);
}
