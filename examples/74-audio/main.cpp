// ProjectV Audio
//
// A house of two rooms and a speaker playing a song. Walk around and hear where it is: over headphones the
// song comes from the speaker's direction, through an HRTF, and fades as you leave it.
//
//   The speaker is an entity.   Its voxels, a Transform and an AudioSource{.clip, .loop}. The audio module
//                               plays it from wherever the entity is; nothing here moves a sound.
//   You are the camera.         With no AudioListener entity, the CameraView in world.ctx() hears.
//   Walls muffle.               Rays from you to about the speaker go through the voxels between; what each
//                               material takes a metre, low, middle and high, is in assets/materials.json.
//                               Break a hole and the song comes through it.
//   Places echo.                Rays from the listener bounce about, and what they find is how long and how loud each
//                               sound rings: a cave, a room, the open yard (ReflectionConfig). Nothing says "cave".
//   Things sound.               What lands or breaks plays a clip of what it is made of, from the same file
//                               (installImpactSounds). So does each step the walker takes (Footsteps).
//                               No line here plays a knock.
//
// Controls:
//   W/S/A/D, Space, mouse — walk, jump, look (Esc releases the cursor, left click takes it back)
//   Left click — break the wall across the house; B builds it again and clears up
//   Right click — throw a crate
//   O        — occlusion on or off: with it off, walls are not there for sound
//   F1, R    — the dev layer shows the rays; R leaves them where they are, to look at from the side
//   E        — pick the speaker up, or set it down
//   P        — the speaker on or off
//   L        — the other song: phonk, and back
//   V        — the echo on or off
//   T        — to the yard, to the cave, and back to the house
//   H        — HRTF or plain panning, to compare
//   [ and ]  — how far apart the HRTF sets the ears (wider, for headphones that sound narrow)
//
// --headless-check: no window and no sound device. Walks the house and checks what each ear is sent.
// AUDIO_MIX=<file> with it: what was heard, as raw 32-bit floats, two channels at 48 kHz.
// AUDIO_CAPTURE=<file>: saves a frame and closes.

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "core/application.h"
#include "core/log.h"
#include "core/math.h"
#include "core/paths.h"
#include "data_structures/camera_view.h"
#include "graphics/basic_renderer.h"
#include "graphics/camera.h"
#include "graphics/gpu_interface.h"
#include "graphics/input.h"
#include "graphics/render_instance.h"
#include "graphics/scene_gpu.h"
#include "runtime/audio.h"
#include "runtime/impact_sounds.h"
#include "runtime/physics.h"
#include "runtime/scene_bridge.h"
#include "ui/dev.h"
#include "ui/ui.h"
#include "utils/material.h"
#include "utils/picking.h"
#include "utils/scene_query.h"
#include "utils/voxel_management.h"

namespace {
    namespace runtime = projv::runtime;
    namespace graphics = projv::graphics;
    namespace utils = projv::utils;
    using projv::Application;
    using projv::Entity;
    using projv::World;
    namespace audio = projv::audio;
    using projv::core::ivec3;
    using projv::core::vec3;

    constexpr float VOXEL = 0.125f;   // metres
    constexpr float EYES = 1.65f, WALK = 3.0f;
    constexpr const char* SONG = "chill_lofi.ogg";
    constexpr const char* PHONK = "phonk.ogg";

    // The house, in voxels: 16 by 10 metres and 3 high, a wall across it with a doorway at one end. Half of
    // that wall is thin wood and half thick brick.
    constexpr ivec3 HOUSE{128, 26, 80};
    constexpr int WALL_X = 72, DOOR_FROM = 58, DOOR_TO = 70, DOOR_HEIGHT = 18;
    const vec3 SPEAKER_AT{13.0f, 0.25f, 3.5f};
    const vec3 START{2.5f, 0.3f, 5.0f};
    // A door out of it opposite that wall, a paved yard under the sky, and across the yard a cave.
    constexpr int OUT_FROM = 34, OUT_TO = 46;
    constexpr ivec3 YARD{112, 2, 176}, CAVE{176, 72, 132};
    const vec3 YARD_AT{-14.0f, 0.0f, -6.0f}, CAVE_AT{-36.0f, 0.0f, -3.25f};
    const vec3 PLACES[] = {START, {-7.0f, 0.3f, 5.0f}, {-25.0f, 0.3f, 5.0f}};

    struct Walker {
        Entity entity = projv::NullEntity;
        float yaw = 0.0f, pitch = 0.0f;   // yaw 0 looks along +x, at the wall with the speaker behind it
        vec3 velocity{0.0f};
        int place = 0;   // of PLACES, the last T went to
        vec3 forward() const {
            return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)};
        }
        vec3 flat() const { return {std::cos(yaw), 0.0f, std::sin(yaw)}; }
        vec3 right() const { return {-std::sin(yaw), 0.0f, std::cos(yaw)}; }
    };

    struct Crate {};   // thrown by the player

    struct House {
        Entity walls = projv::NullEntity, speaker = projv::NullEntity;
        std::vector<runtime::SoundRay> pinned;   // R: rays left where they were
        bool carrying = false;
        bool headless = false;
    };

    // A component of voxels, `colourAt` each (0: none). Started as a 16-voxel chunk, whatever its size: the edit
    // queue makes what outgrows it a grid.
    projv::ComponentHandle shape(projv::Scene& scene, const char* name, ivec3 size, vec3 position, auto colourAt) {
        const auto handle = utils::addComponent(scene, projv::ComponentKind::Chunk, name, projv::INVALID_COMPONENT_HANDLE, 16, VOXEL);
        std::vector<projv::PendingVoxelOp> voxels;
        for (int z = 0; z < size.z; z++)
            for (int y = 0; y < size.y; y++)
                for (int x = 0; x < size.x; x++)
                    if (const uint32_t colour = colourAt(x, y, z)) voxels.push_back({true, ivec3(x, y, z), colour});
        utils::queueVoxelAdd(scene, handle, voxels);
        utils::updateScene(scene);
        utils::setComponentTransform(scene, handle, position, projv::core::quat(1, 0, 0, 0), 1.0f);
        return handle;
    }

    uint32_t houseVoxel(int x, int y, int z) {
        using projv::packRGB10;
        if (y < 2) return (x / 8 + z / 8) % 2 ? packRGB10(0.55f, 0.40f, 0.26f) : packRGB10(0.50f, 0.36f, 0.23f);
        if (x < 2 && z >= OUT_FROM && z < OUT_TO && y < DOOR_HEIGHT) return 0u;
        if (x < 2 || z < 2 || x >= HOUSE.x - 2 || z >= HOUSE.z - 2 || y >= HOUSE.y - 1) {
            return y >= HOUSE.y - 1 ? packRGB10(0.80f, 0.80f, 0.78f) : packRGB10(0.72f, 0.74f, 0.70f);
        }
        const bool door = z >= DOOR_FROM && z < DOOR_TO && y < DOOR_HEIGHT;
        if (door) return 0u;
        if (z < 28) return x == WALL_X ? (z % 6 ? packRGB10(0.74f, 0.54f, 0.32f) : packRGB10(0.58f, 0.40f, 0.22f)) : 0u;
        if (x < WALL_X || x >= WALL_X + 3) return 0u;
        const bool mortar = y % 3 == 0 || (z + (y / 3 % 2) * 3) % 6 == 0;
        return mortar ? packRGB10(0.62f, 0.58f, 0.54f) : packRGB10(0.62f, 0.27f, 0.20f);
    }

    uint32_t yardVoxel(int x, int, int z) {
        using projv::packRGB10;
        const bool joint = x % 8 == 0 || (z + (x / 8 % 2) * 6) % 12 == 0;
        return joint ? packRGB10(0.42f, 0.44f, 0.38f) : (x / 8 + z / 12) % 3 ? packRGB10(0.58f, 0.58f, 0.55f) : packRGB10(0.53f, 0.54f, 0.52f);
    }

    // A dome of rough rock half a metre thick, hollow, on a floor, with a mouth toward the house.
    uint32_t caveVoxel(int x, int y, int z) {
        const vec3 middle(84.0f, 0.0f, 66.0f), radius(80.0f, 58.0f, 58.0f);
        const vec3 at{float(x), float(y), float(z)};
        const float lumps = std::sin(at.x * 0.21f) * std::sin(at.y * 0.27f + 1.0f) * std::sin(at.z * 0.24f) * 0.05f +
                            std::sin(at.x * 0.071f + 2.0f) * std::sin(at.z * 0.083f + at.y * 0.09f) * 0.08f;
        const float out = glm::length((at - middle) / radius) + lumps;
        if (out > 1.0f) return 0u;
        const bool mouth = x > 120 && std::abs(at.z - middle.z) < 13.0f && y < 24;
        if (y >= 2 && (out < 0.93f || mouth)) return 0u;
        const float shade = 0.30f + 0.04f * float((x / 5 * 7 + y / 4 * 13 + z / 5 * 11) % 4);
        return projv::packRGB10(shade * 1.05f, shade, shade * 0.92f);
    }

    // A box with two cones on the side facing -x, where the listener comes from.
    constexpr ivec3 BOX{4, 11, 6};
    uint32_t speakerVoxel(int x, int y, int z) {
        using projv::packRGB10;
        const bool woofer = z >= 1 && z <= 4 && y >= 2 && y <= 5, tweeter = z >= 2 && z <= 3 && y >= 7 && y <= 8;
        if (x == 0 && woofer) return (z == 2 || z == 3) && (y == 3 || y == 4) ? packRGB10(0.95f, 0.62f, 0.15f) : packRGB10(0.35f, 0.36f, 0.40f);
        if (x == 0 && tweeter) return packRGB10(0.80f, 0.82f, 0.86f);
        return packRGB10(0.10f, 0.10f, 0.12f);
    }

    void build(World& world) {
        auto& scene = world.ctx().get<projv::Scene>();
        auto& house = world.ctx().get<House>();
        const auto voxels = shape(scene, "house", HOUSE, vec3(0.0f), houseVoxel);
        // What its colours are made of (assets/materials.json), for physics and for sound. Only the wall across it
        // has a strength, so only that breaks.
        const std::pair<uint32_t, const char*> made[] = {
            {houseVoxel(WALL_X, 5, 6), "wood"}, {houseVoxel(WALL_X, 5, 7), "wood"},
            {houseVoxel(WALL_X, 5, 40), "brick"}, {houseVoxel(WALL_X, 3, 40), "brick"},
            {houseVoxel(8, 0, 8), "floorboards"}, {houseVoxel(16, 0, 8), "floorboards"}};
        for (size_t slot = 0; slot < scene.components[voxels].materialPalette.size(); slot++) {
            const char* name = "plaster";
            for (const auto& [colour, material] : made)
                if (scene.components[voxels].materialPalette[slot].packedColor == colour) name = material;
            utils::setMaterialPhysics(scene, voxels, uint8_t(slot), name);
        }
        house.walls = runtime::spawnComponent(world, voxels);
        projv::StaticCollider solid;
        solid.splits = solid.anchorBase = true;   // what nothing holds up falls
        world.emplace<projv::StaticCollider>(house.walls, solid);

        const std::tuple<const char*, ivec3, vec3, uint32_t (*)(int, int, int), const char*> outside[] = {
            {"yard", YARD, YARD_AT, yardVoxel, "paving"}, {"cave", CAVE, CAVE_AT, caveVoxel, "rock"}};
        for (const auto& [name, size, at, colourAt, material] : outside) {
            const auto component = shape(scene, name, size, at, colourAt);
            for (size_t slot = 0; slot < scene.components[component].materialPalette.size(); slot++)
                utils::setMaterialPhysics(scene, component, uint8_t(slot), material);
            world.emplace<projv::StaticCollider>(runtime::spawnComponent(world, component));
        }

        house.speaker = runtime::spawnComponent(world, shape(scene, "speaker", BOX, SPEAKER_AT, speakerVoxel));
        projv::AudioSource song;
        song.clip = SONG;
        song.loop = true;
        song.stream = !house.headless;   // the check runs faster than a file is read
        song.referenceDistance = 1.5f;
        song.offset = vec3(BOX) * VOXEL * 0.5f;   // the middle of the box, not its corner
        world.emplace<projv::AudioSource>(house.speaker, song);

        auto& walker = world.ctx().get<Walker>();
        walker.entity = world.create();
        world.emplace<projv::Transform>(walker.entity, projv::Transform{START});
        world.emplace<projv::CharacterController>(walker.entity);
        world.emplace<runtime::Footsteps>(walker.entity);
    }

    // The dev layer's panel: each ray's end about the speaker, and the pinned rays whole; green for what gets through,
    // red for what does not.
    void drawRays(Application& app) {
        World& world = app.world;
        const auto& view = world.ctx().get<projv::CameraView>();
        const auto& house = world.ctx().get<House>();
        const graphics::CameraBasis basis = graphics::cameraBasis(view.forward);
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        const float zoom = 0.5f * size.y / std::tan(glm::radians(view.verticalFovDegrees) * 0.5f);
        auto local = [&](vec3 at) {
            const vec3 off = at - view.position;
            return vec3(glm::dot(off, basis.right), glm::dot(off, basis.up), glm::dot(off, basis.forward));
        };
        auto onScreen = [&](vec3 p) { return ImVec2(size.x * 0.5f + p.x / p.z * zoom, size.y * 0.5f - p.y / p.z * zoom); };
        auto colour = [](const runtime::SoundRay& ray) {
            const float through = (ray.through.x + ray.through.y + ray.through.z) / 3.0f;
            return IM_COL32(int(255 * (1.0f - through)), int(255 * std::sqrt(through)), 60, 220);
        };
        constexpr float CLOSEST = 0.05f;
        ImDrawList* draw = ImGui::GetBackgroundDrawList();
        for (const auto& ray : house.pinned) {
            vec3 a = local(ray.from), b = local(ray.to);
            if (a.z < CLOSEST && b.z < CLOSEST) continue;
            if (a.z < CLOSEST) a = glm::mix(a, b, (CLOSEST - a.z) / (b.z - a.z));
            if (b.z < CLOSEST) b = glm::mix(b, a, (CLOSEST - b.z) / (a.z - b.z));
            draw->AddLine(onScreen(a), onScreen(b), colour(ray), 2.0f);
        }
        vec3 through(0.0f);
        const auto& rays = runtime::soundRays(world);
        for (const auto& ray : rays) {
            through += ray.through / float(rays.size());
            if (const vec3 end = local(ray.to); end.z > CLOSEST) draw->AddCircleFilled(onScreen(end), 4.0f, colour(ray));
        }
        if (rays.empty()) ImGui::TextUnformatted("Occlusion is off (O), or the speaker is.");
        else ImGui::Text("Through the walls: low %.0f%%, middle %.0f%%, high %.0f%%", through.x * 100.0f, through.y * 100.0f, through.z * 100.0f);
        ImGui::TextUnformatted("R: leave these rays here, and walk round them");
    }

    void breakAt(World& world, vec3 at, float radius, vec3 push = vec3(0.0f)) {
        runtime::Strike strike;
        strike.at = at;
        strike.reach = radius;
        strike.push = push;
        runtime::fracture(world, world.ctx().get<House>().walls, strike);
    }

    void throwCrate(World& world, vec3 from, vec3 velocity) {
        auto& scene = world.ctx().get<projv::Scene>();
        constexpr int SIDE = 3;
        const auto voxels = shape(scene, "crate", ivec3(SIDE), from - vec3(0.5f * SIDE * VOXEL), [](int x, int y, int z) {
            const int edges = (x % 2 == 0) + (y % 2 == 0) + (z % 2 == 0);
            return edges >= 2 ? projv::packRGB10(0.45f, 0.28f, 0.12f) : projv::packRGB10(0.78f, 0.56f, 0.30f);
        });
        for (size_t slot = 0; slot < scene.components[voxels].materialPalette.size(); slot++)
            utils::setMaterialPhysics(scene, voxels, uint8_t(slot), "wood");
        const Entity crate = runtime::spawnComponent(world, voxels, projv::LinkMode::Root, projv::OnUnlink::Destroy);
        world.emplace<projv::RigidBody>(crate);
        world.emplace<Crate>(crate);
        runtime::setVelocity(world, crate, velocity);
    }

    void rebuild(World& world) {
        const Entity walls = world.ctx().get<House>().walls;
        const auto& palette = world.ctx().get<projv::Scene>().components[world.get<projv::VoxelComponent>(walls).handle].materialPalette;
        // By palette entry, not by colour: a colour alone would be a new material, of nothing named.
        auto slotOf = [&](uint32_t colour) {
            size_t slot = 0;
            while (slot < palette.size() && palette[slot].packedColor != colour) slot++;
            return uint8_t(slot);
        };
        std::vector<projv::PendingVoxelOp> ops;
        for (int z = 2; z < HOUSE.z - 2; z++)
            for (int y = 2; y < HOUSE.y - 1; y++)
                for (int x = WALL_X; x < WALL_X + 3; x++)
                    if (const uint32_t colour = houseVoxel(x, y, z)) ops.push_back({true, ivec3(x, y, z), colour, slotOf(colour)});
        runtime::editVoxels(world, walls, ops);
        for (const Entity piece : world.view<projv::Piece>()) world.destroy(piece);
        for (const Entity crate : world.view<Crate>()) world.destroy(crate);
    }

    void startup(Application& app) {
        World& world = app.world;
        auto& house = world.ctx().get<House>();
        world.ctx().emplace<projv::Scene>();
        world.ctx().emplace<projv::CameraView>();
        world.ctx().emplace<Walker>();
        runtime::installSceneBridge(app);
        runtime::PhysicsConfig physics;
        physics.dustVoxels = 12;   // the crumbs go, or the bricks stay wedged in their hole
        runtime::installPhysics(app, physics);
        const std::filesystem::path assets = projv::core::executableDirectory() / "assets";
        const std::string materials = (assets / "materials.json").string();
        runtime::loadPhysicsMaterials(world, materials);
        build(world);

        runtime::AudioConfig audio;
        audio.folder = assets.string();
        audio.mixer.device = !house.headless;
        audio.occlusion.on = true;
        audio.occlusion.threaded = !house.headless;   // the check is the same every time
        audio.reflections.on = !house.headless;   // the check turns it on when it comes to it
        audio.reflections.threaded = !house.headless;
        runtime::ImpactSoundConfig impacts;
        impacts.recordedMass = 30.0f;   // a crate
        impacts.quietEnergy = 2.0f;
        impacts.loudEnergy = 1200.0f;
        impacts.perFrame = 3;           // a wall coming down is its break and the biggest bricks, not a rattle of all
        impacts.mergeDistance = 1.5f;
        impacts.interval = 0.12f;
        runtime::loadMaterialSounds(materials, &audio.occlusion, &impacts);
        if (!runtime::installAudio(app, audio)) {
            app.closeRequested = true;
            return;
        }
        runtime::audioMixer(world)->setWidth(2.0f);
        runtime::installImpactSounds(app, impacts);
        runtime::audioClip(world, PHONK);   // read now, so L does not wait for it

        if (house.headless) return;
        auto& window = world.ctx().emplace<graphics::RenderInstance>();
        window.initialize(1280, 720, "ProjectV Audio");
        graphics::installPlatform(app, window);
        projv::ui::installUi(app, window);
        projv::ui::dev::addPanel(app, "Sound rays", drawRays);
        graphics::installSceneGpu(app);
        graphics::installBasicRenderer(app, window);
        graphics::setCursorCaptured(app, window, std::getenv("AUDIO_CAPTURE") == nullptr);
    }

    // Physics makes its character again, where the Transform is.
    void putWalker(World& world, vec3 feet) {
        const Entity walker = world.ctx().get<Walker>().entity;
        world.get<projv::Transform>(walker).position = feet;
        const auto controller = world.get<projv::CharacterController>(walker);
        world.remove<projv::PhysicsCharacter, projv::CharacterController>(walker);
        world.emplace<projv::CharacterController>(walker, controller);
    }

    // The clip is the source's own field: name another, and that plays from its start.
    void switchSong(projv::AudioSource& song) {
        const bool phonk = song.clip != PHONK;
        song.clip = phonk ? PHONK : SONG;
        song.stream = !phonk;   // a short loop is held whole
        song.playing = true;
    }

    void controls(Application& app) {
        World& world = app.world;
        const auto* input = world.ctx().find<projv::Input>();
        if (!input) return;
        using projv::Key;
        auto& window = world.ctx().get<graphics::RenderInstance>();
        auto& walker = world.ctx().get<Walker>();
        auto& house = world.ctx().get<House>();
        audio::Mixer* mixer = runtime::audioMixer(world);
        if (!mixer) return;

        if (input->cursorCaptured && input->pressed(Key::Escape)) graphics::setCursorCaptured(app, window, false);
        else if (!input->cursorCaptured && input->pressed(projv::MouseButton::Left)) graphics::setCursorCaptured(app, window, true);
        else if (input->pressed(projv::MouseButton::Left)) {
            const auto& view = world.ctx().get<projv::CameraView>();
            const auto pick = utils::pickVoxel(world.ctx().get<projv::Scene>(), view.position, view.forward, 12.0f);
            if (pick.hit) breakAt(world, pick.worldPosition, 0.45f, view.forward * 4.0f);
        }
        if (input->cursorCaptured && input->pressed(projv::MouseButton::Right)) {
            const auto& view = world.ctx().get<projv::CameraView>();
            throwCrate(world, view.position + view.forward * 0.7f, view.forward * 9.0f);
        }
        if (input->pressed(Key::B)) rebuild(world);
        if (input->pressed(Key::R)) house.pinned = runtime::soundRays(world);
        if (input->pressed(Key::O)) runtime::audioOcclusion(world)->on = !runtime::audioOcclusion(world)->on;
        if (input->cursorCaptured) {
            walker.yaw += input->cursorDelta.x * 0.0025f;
            walker.pitch = std::clamp(walker.pitch - input->cursorDelta.y * 0.0025f, -1.5f, 1.5f);
        }
        vec3 way(0.0f);
        if (input->down(Key::W)) way += walker.flat();
        if (input->down(Key::S)) way -= walker.flat();
        if (input->down(Key::D)) way += walker.right();
        if (input->down(Key::A)) way -= walker.right();
        walker.velocity = glm::length(way) > 0.0f ? glm::normalize(way) * WALK : vec3(0.0f);
        runtime::setCharacterInput(world, walker.entity, walker.velocity, input->pressed(Key::Space), 4.0f);

        auto& song = world.get<projv::AudioSource>(house.speaker);
        if (input->pressed(Key::P)) song.playing = !song.playing;
        if (input->pressed(Key::L)) switchSong(song);
        if (input->pressed(Key::V)) runtime::audioReflections(world)->on = !runtime::audioReflections(world)->on;
        if (input->pressed(Key::T)) {
            walker.place = (walker.place + 1) % int(std::size(PLACES));
            putWalker(world, PLACES[walker.place]);
        }
        if (input->pressed(Key::H)) mixer->setHrtf(!mixer->hrtf());
        if (input->pressed(Key::LeftBracket)) mixer->setWidth(mixer->width() - 0.5f);
        if (input->pressed(Key::RightBracket)) mixer->setWidth(mixer->width() + 0.5f);
        if (input->pressed(Key::E)) {
            const vec3 at = world.get<projv::Transform>(house.speaker).position;
            const vec3 eyes = world.ctx().get<projv::CameraView>().position;
            if (house.carrying) house.carrying = false;
            else if (glm::distance(at + song.offset, eyes) < 3.0f) house.carrying = true;
        }
    }

    // After physics has placed the walker for this frame, and before audio hears from the camera.
    void follow(Application& app) {
        World& world = app.world;
        const auto& walker = world.ctx().get<Walker>();
        const auto& house = world.ctx().get<House>();
        if (!world.valid(walker.entity)) return;
        const vec3 feet = world.get<projv::Transform>(walker.entity).position;
        auto& view = world.ctx().get<projv::CameraView>();
        view.position = feet + vec3(0.0f, EYES, 0.0f);
        view.forward = walker.forward();
        if (house.carrying) {
            const vec3 middle = vec3(BOX) * VOXEL * 0.5f;
            vec3 at = feet + walker.flat() * 0.9f + vec3(0.0f, 0.7f, 0.0f) - vec3(middle.x, 0.0f, middle.z);
            const vec3 most = vec3(HOUSE - BOX - ivec3(2)) * VOXEL;
            at = glm::clamp(at, vec3(2.0f * VOXEL), most);   // not out through a wall of the house
            world.patch<projv::Transform>(house.speaker, [&](projv::Transform& t) { t.position = at; });
        }
    }

    void titleBar(Application& app) {
        World& world = app.world;
        auto* window = world.ctx().find<graphics::RenderInstance>();
        const audio::Mixer* mixer = runtime::audioMixer(world);
        if (!window || !mixer || app.frameCount % 15) return;
        const auto& house = world.ctx().get<House>();
        const auto& song = world.get<projv::AudioSource>(house.speaker);
        const float distance = glm::distance(world.get<projv::Transform>(house.speaker).position + song.offset,
                                             world.ctx().get<projv::CameraView>().position);
        char title[320], echo[32] = "no echo";
        if (runtime::audioReflections(world)->on) std::snprintf(echo, sizeof echo, "echo %.1f s", runtime::soundRoom(world).decay.y);
        std::snprintf(title, sizeof title, "ProjectV Audio  |  speaker %.1f m%s  |  [O] walls %s  |  [H] %s  |  [ ] width %.1f  |  [V] %s  |  [T] go  |  [E] %s%s", distance,
                      song.playing ? "" : ", off", runtime::audioOcclusion(world)->on ? "muffle" : "let sound through", mixer->hrtf() ? "HRTF" : "panning", mixer->width(), echo,
                      house.carrying ? "set down" : "pick up", mixer->hasDevice() ? "" : "  |  no sound device");
        glfwSetWindowTitle(window->window, title);
    }

    // AUDIO_CAPTURE: the wall half broken where the song comes through, seen from beside the rays.
    void capture(Application& app) {
        const char* file = std::getenv("AUDIO_CAPTURE");
        if (!file) return;
        World& world = app.world;
        auto& walker = world.ctx().get<Walker>();
        if (app.frameCount == 20) breakAt(world, vec3((float(WALL_X) + 1.0f) * VOXEL, 1.75f, 4.15f), 0.4f);
        if (app.frameCount == 90) world.ctx().get<House>().pinned = runtime::soundRays(world);
        if (app.frameCount > 90 && app.frameCount < 200) runtime::setCharacterInput(world, walker.entity, -walker.right() * WALK);
        if (app.frameCount == 200) walker.yaw = 0.45f;
        if (app.frameCount == 230) projv::gpu::requestScreenshot(file);
        if (app.frameCount == 245) app.closeRequested = true;
    }

    // ---- The check -----------------------------------------------------------------------------------

    int headlessCheck() {
        Application app;
        double now = 0.0;
        app.clock = [&now] { return now; };
        app.world.ctx().emplace<House>().headless = true;
        app.addSystem(projv::Stage::Startup, "startup", startup);
        app.addSystem(projv::Stage::PostUpdate, "follow", follow, {.after = "physics: present"});
        app.runStartup();
        World& world = app.world;
        audio::Mixer* mixer = runtime::audioMixer(world);
        if (!mixer) return 1;
        auto& walker = world.ctx().get<Walker>();
        int failures = 0;
        double left = 0.0, right = 0.0;               // each ear's level over the last run,
        double trebleLeft = 0.0, trebleRight = 0.0;   // and of its treble, which a head keeps from the far ear
        auto check = [&](bool ok, const char* what) {
            std::printf("%s  %s (left %.4f, right %.4f)\n", ok ? "ok  " : "FAIL", what, left, right);
            failures += !ok;
        };

        std::vector<float> out(2 * 800);
        std::FILE* saved = std::getenv("AUDIO_MIX") ? std::fopen(std::getenv("AUDIO_MIX"), "wb") : nullptr;
        auto run = [&](int frames) {
            left = right = trebleLeft = trebleRight = 0.0;
            auto treble = [&](size_t s) { const double bend = double(out[s]) - 2.0 * out[s - 2] + out[s - 4]; return bend * bend; };
            for (int i = 0; i < frames; i++) {
                now += 1.0 / 60.0;
                runtime::setCharacterInput(world, walker.entity, walker.velocity);
                app.runFrame();
                mixer->render(out);
                if (saved) std::fwrite(out.data(), sizeof(float), out.size(), saved);
                for (size_t s = 0; s < out.size(); s += 2) {
                    left += double(out[s]) * out[s];
                    right += double(out[s + 1]) * out[s + 1];
                    if (s < 4) continue;
                    trebleLeft += treble(s);
                    trebleRight += treble(s + 1);
                }
            }
            left = std::sqrt(left / (frames * 800.0));
            right = std::sqrt(right / (frames * 800.0));
        };
        auto at = [&] { return world.get<projv::Transform>(walker.entity).position; };
        auto walkTo = [&](float x, float z) {
            for (int i = 0; i < 600; i++) {
                const vec3 way = vec3(x, 0.0f, z) - vec3(at().x, 0.0f, at().z);
                if (glm::length(way) < 0.1f) break;
                walker.velocity = glm::normalize(way) * WALK;
                run(1);
            }
            walker.velocity = vec3(0.0f);
            run(10);
            return glm::length(vec3(x, 0.0f, z) - vec3(at().x, 0.0f, at().z)) < 0.3f;
        };
        // Facing the speaker, then with it on either side: the song is not the same loudness twice, so only what
        // the two ears hear at once is compared.
        auto turnFrom = [&](float angle) {
            const vec3 way = world.get<projv::Transform>(world.ctx().get<House>().speaker).position - at();
            walker.yaw = std::atan2(way.z, way.x) + angle;
            run(10);
            run(120);
        };

        // The same two seconds of the song each time, so two places can be compared.
        auto hearSong = [&] {
            auto& song = world.get<projv::AudioSource>(world.ctx().get<House>().speaker);
            song.playing = false;
            run(10);
            song.playing = true;
            run(120);
            return left + right;
        };

        run(30);
        check(at().y > 0.2f && at().y < 0.35f, "the walker stands on the floor");
        turnFrom(0.0f);
        check(left > 0.0 && right > 0.0, "the song is heard");
        check(std::abs(left - right) < 0.35 * (left + right), "facing it, about the same in both ears");
        const double fromAfar = hearSong();
        turnFrom(1.5708f);   // turned to the right: it is on the left
        check(trebleLeft > 4.0 * trebleRight, "turned right, brighter in the left ear");
        turnFrom(-1.5708f);
        check(trebleRight > 4.0 * trebleLeft, "turned left, brighter in the right ear");

        // Behind each half of the wall, with it there for sound and not.
        auto* occlusion = runtime::audioOcclusion(world);
        auto behind = [&](float z, const char* what) {
            check(walkTo(7.5f, z), what);
            turnFrom(0.0f);
            occlusion->on = false;
            const double clear = hearSong(), clearTreble = trebleLeft + trebleRight;
            occlusion->on = true;
            const double muffled = hearSong(), muffledTreble = trebleLeft + trebleRight;
            std::printf("      through it: %.0f%% of the level, %.1f%% of the treble\n", 100.0 * muffled / clear,
                        100.0 * std::sqrt(muffledTreble / clearTreble));
            return std::pair(muffled / clear, std::sqrt(muffledTreble / clearTreble));
        };
        const auto wood = behind(2.0f, "to the wooden half of the wall"), brick = behind(4.5f, "to the brick half");
        check(wood.first < 0.8 && wood.second < 0.8 * wood.first, "wood muffles: quieter, the treble most");
        check(brick.first < 0.5 * wood.first, "brick muffles more");
        const double walled = hearSong();
        breakAt(world, vec3((float(WALL_X) + 1.5f) * VOXEL, 1.7f, 4.35f), 0.8f, vec3(4.0f, 0.0f, 0.0f));
        run(90);   // the bricks out of it
        check(hearSong() > 3.0 * walled, "a hole in the brick lets it through");
        rebuild(world);
        run(20);
        check(std::abs(hearSong() - walled) < 0.05 * walled, "built again, it does not");

        // Sounds of its own: the song off, so only they are heard.
        auto played = [&] { return runtime::impactSoundStats(world).played; };
        auto& song = world.get<projv::AudioSource>(world.ctx().get<House>().speaker);
        song.playing = false;
        run(30);
        const auto quiet = played();
        run(30);
        check(played() == quiet && left + right == 0.0, "nothing moving, nothing heard");
        walker.velocity = vec3(-WALK, 0.0f, 0.0f);
        run(40);   // two metres
        walker.velocity = vec3(0.0f);
        check(played() > quiet && played() < quiet + 3 && left + right > 0.001, "its own steps are heard");
        walkTo(7.5f, 5.0f);
        run(60);
        const auto walkedBack = played();
        throwCrate(world, at() + vec3(0.0f, EYES, 0.0f) + vec3(-0.7f, 0.0f, 0.0f), vec3(-6.0f, 1.0f, 0.0f));
        run(60);
        check(played() > walkedBack && left + right > 0.0, "a crate thrown lands, and is heard");
        run(240);
        const auto thrown = played();
        breakAt(world, vec3((float(WALL_X) + 1.5f) * VOXEL, 1.5f, 5.5f), 0.45f, vec3(4.0f, 0.0f, 0.0f));
        run(10);
        check(played() > thrown && left + right > 0.0, "bricks broken out are heard");
        run(120);
        check(played() < thrown + 200, "and their fall is not a sound for every brick");
        std::printf("      %d hits, breaks and steps, %d sounds\n", int(runtime::impactSoundStats(world).heard), int(played()));
        rebuild(world);
        run(60);
        song.playing = true;

        check(!walkTo(12.0f, 5.0f), "the wall is solid");
        check(walkTo(7.5f, 8.0f) && walkTo(11.0f, 8.0f) && walkTo(11.5f, 4.0f), "through the doorway to the speaker");
        turnFrom(0.0f);
        check(hearSong() > 2.0 * fromAfar, "beside the speaker, much louder");

        world.get<projv::AudioSource>(world.ctx().get<House>().speaker).playing = false;
        run(10);
        run(10);
        check(left + right == 0.0, "off, silence");
        switchSong(world.get<projv::AudioSource>(world.ctx().get<House>().speaker));
        run(120);
        check(left + right > 0.05, "L: the phonk");

        // The same knock in each place: what is still heard of it a third of a second on.
        world.get<projv::AudioSource>(world.ctx().get<House>().speaker).playing = false;
        auto ring = [&](int place, bool echo, const char* name) {
            runtime::audioReflections(world)->on = echo;
            putWalker(world, PLACES[place]);
            run(90);
            runtime::playSound(world, "wood_hit_01.ogg", {.position = at() + vec3(1.0f, 1.0f, 0.5f)});
            run(25);
            const double knock = left + right;
            run(30);
            const float decay = runtime::soundRoom(world).decay.y;
            check(glm::distance(at(), PLACES[place]) < 0.5f && runtime::characterState(world, walker.entity).onGround, name);
            std::printf("      %s: %.2f s, %.2f %% of a knock still ringing\n", name, decay, 100.0 * (left + right) / knock);
            return std::pair(decay, (left + right) / knock);
        };
        const auto dry = ring(2, false, "the cave, echo off"), room = ring(0, true, "the house"), yard = ring(1, true, "the yard"),
                   cave = ring(2, true, "the cave");
        check(dry.second < 0.01, "V: no echo, nothing rings but the end of the knock");
        check(room.first > 0.2f && room.first < 1.2f, "a room is close");
        check(yard.first < 0.5f * room.first, "the open yard, closer still");
        check(cave.first > 2.5f * room.first && cave.second > 5.0 * room.second, "a cave rings");
        if (saved) std::fclose(saved);
        std::printf("audio: %s\n", failures ? "FAIL" : "all checks passed");
        return failures ? 1 : 0;
    }
}

int main(int argc, char** argv) {
    projv::ui::setCommandLine(argc, argv);
    if (argc >= 2 && std::strcmp(argv[1], "--headless-check") == 0) return headlessCheck();
    Application app;
    app.world.ctx().emplace<House>();
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "controls", controls);
    app.addSystem(projv::Stage::Update, "capture", capture);
    app.addSystem(projv::Stage::PostUpdate, "follow", follow, {.after = "physics: present"});
    app.addSystem(projv::Stage::Update, "title bar", titleBar);
    app.run();
    return 0;
}
