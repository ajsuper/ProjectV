// Leaving a world and entering another (docs/plans/application-lifecycle.md, M2): closeWorld,
// openWorld closing first, resetPhysics, and refs that do not cross scenes. CPU only: Applications
// stepped by a clock the test owns, no window.

#include "doctest/doctest.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/application.h"
#include "runtime/entities.h"
#include "runtime/loading.h"
#include "runtime/net.h"
#include "runtime/physics.h"
#include "runtime/physics/physics_world.h"
#include "runtime/scene_bridge.h"
#include "utils/compose_io.h"
#include "utils/editing.h"
#include "utils/scene_query.h"

namespace {
    using projv::ComponentHandle;
    using projv::Entity;
    using projv::INVALID_COMPONENT_HANDLE;
    using projv::core::ivec3;
    using projv::core::vec3;
    namespace utils = projv::utils;
    namespace runtime = projv::runtime;

    constexpr double DT = 1.0 / 60.0;

    struct TempDir {
        std::filesystem::path path;
        explicit TempDir(const std::string& name) {
            path = std::filesystem::temp_directory_path() / ("projv_unit_" + name);
            std::filesystem::remove_all(path);
            std::filesystem::create_directories(path);
        }
        ~TempDir() { std::error_code e; std::filesystem::remove_all(path, e); }
    };

    std::vector<projv::PendingVoxelOp> box(ivec3 low, ivec3 high) {
        std::vector<projv::PendingVoxelOp> ops;
        for (int z = low.z; z <= high.z; z++)
            for (int y = low.y; y <= high.y; y++)
                for (int x = low.x; x <= high.x; x++) ops.push_back({true, ivec3(x, y, z), 0x3FFFFFFFu});
        return ops;
    }

    struct Part {
        const char* name;
        ivec3 high;
        vec3 at;
        const char* components;
    };
    // A folder holding `parts`, each a box of half-metre voxels with an entities.json entry.
    void writeWorld(const std::filesystem::path& folder, const std::vector<Part>& parts) {
        projv::Scene scene;
        for (const Part& p : parts) {
            ComponentHandle h = utils::addComponent(scene, projv::ComponentKind::Chunk, p.name, INVALID_COMPONENT_HANDLE, 64, 0.5f);
            utils::queueVoxelAdd(scene, h, box(ivec3(0), p.high));
            utils::updateScene(scene);
            utils::setComponentTransform(scene, h, p.at, projv::core::quat(1, 0, 0, 0), 1.0f);
        }
        REQUIRE(utils::saveComposeToDisk(scene, INVALID_COMPONENT_HANDLE, folder.string()));
        projv::Scene saved = utils::loadComposeFromDisk(folder.string());
        std::ofstream out(folder / "entities.json");
        out << R"({ "version": 1, "entities": [)";
        for (size_t i = 0; i < parts.size(); i++) {
            out << (i ? "," : "") << R"({ "name": ")" << parts[i].name << R"(", "link": )"
                << saved.components[i].localId << R"(, "components": )" << parts[i].components << "}";
        }
        out << "] }";
    }

    // World A: a floor and a crate dropped onto it. World B: a floor and two crates, elsewhere.
    std::vector<Part> worldA() {
        return {{"floor", {39, 1, 39}, vec3(0.0f), R"({ "physics.static": { "v": 1 } })"},
                {"crate", {3, 3, 3}, vec3(8.0f, 4.0f, 8.0f),
                 R"({ "physics.rigidbody": { "v": 1 }, "projv.netid": { "v": 1, "id": 42 } })"}};
    }
    std::vector<Part> worldB() {
        return {{"ground", {59, 1, 59}, vec3(-10.0f, 0.0f, -10.0f), R"({ "physics.static": { "v": 1 } })"},
                {"left", {1, 5, 1}, vec3(2.0f, 3.0f, 2.0f), R"({ "physics.rigidbody": { "v": 1 } })"},
                {"right", {5, 1, 1}, vec3(6.0f, 6.0f, 2.0f), R"({ "physics.rigidbody": { "v": 1 } })"}};
    }

    ComponentHandle named(const projv::Scene& scene, const std::string& name) {
        auto found = utils::findComponentsByName(scene, name);
        return found.empty() ? INVALID_COMPONENT_HANDLE : found.front();
    }

    struct Program {
        projv::Application app;
        double now = 0.0;
        int closed = 0;
        std::vector<std::string> opened;

        Program() {
            app.clock = [this] { return now; };
            runtime::installNetIds(app.world);
            runtime::installPhysics(app);
            app.events().on<runtime::WorldClosed>([this](const runtime::WorldClosed&) { closed++; });
            app.events().on<runtime::WorldOpened>([this](const runtime::WorldOpened& e) { opened.push_back(e.folder); });
            app.runStartup();
        }
        void open(const std::filesystem::path& folder) {
            runtime::WorldLoadingConfig config;
            config.loader.threaded = false;
            REQUIRE(runtime::openWorld(app, folder.string(), config));
            runtime::settleWorld(app.world);
            runtime::spawnEntities(app.world);
        }
        void frames(int n) {
            for (int i = 0; i < n; i++) {
                now += DT;
                app.runFrame();
            }
        }
        Entity named(const std::string& name) {
            for (auto [e, a] : app.world.view<runtime::Authored>().each())
                if (a.name == name) return e;
            return projv::NullEntity;
        }
        size_t entities() const { return app.world.view<Entity>().size(); }
        projv::Scene& scene() { return app.world.ctx().get<projv::Scene>(); }
        uint32_t bodies() { return runtime::physicsWorld(app.world).stats().bodies; }
    };
}

TEST_CASE("lifecycle: a closed world leaves nothing behind, and the systems run on in it") {
    TempDir dir("lifecycle_close");
    writeWorld(dir.path, worldA());
    Program p;
    p.open(dir.path);
    p.frames(30);
    REQUIRE(p.named("crate") != projv::NullEntity);
    CHECK(p.bodies() == 2);
    const std::vector<std::string> systems = p.app.systemNames(projv::Stage::FixedUpdate);

    runtime::closeWorld(p.app);
    CHECK(p.entities() == 0);
    CHECK(p.scene().components.empty());
    CHECK(p.scene().chunks.empty());
    CHECK(p.scene().geometryPool.empty());
    CHECK(p.bodies() == 0);
    CHECK_FALSE(runtime::hasWorldLoading(p.app.world));
    p.frames(10);   // an empty world is a valid one
    CHECK(p.closed == 1);
    CHECK(p.app.systemNames(projv::Stage::FixedUpdate) == systems);
    CHECK(runtime::physicsWorld(p.app.world).stats().bodies == 0);
}

TEST_CASE("lifecycle: a world opened again steps as it did the first time, bit for bit") {
    TempDir dir("lifecycle_reopen");
    writeWorld(dir.path, worldA());
    Program p;
    p.frames(3);
    // Every round starts the same way: close (a world never opened closes too), a few empty frames
    // -- physics steps on in the empty world, from zero after the close -- then open.
    uint64_t first = 0;
    vec3 landed(0.0f);
    for (int round = 0; round < 4; round++) {
        runtime::closeWorld(p.app);
        p.frames(5);
        p.open(dir.path);
        p.frames(90);
        const uint64_t hash = runtime::physicsWorld(p.app.world).stateHash();
        const vec3 at = p.app.world.get<projv::Transform>(p.named("crate")).position;
        CHECK(runtime::physicsWorld(p.app.world).stats().steps == 95);
        CHECK(p.app.world.get<projv::NetId>(p.named("crate")).value == 42);
        if (round == 0) {
            first = hash;
            landed = at;
            CHECK(landed.y < 4.0f);   // it fell
        } else {
            CHECK(hash == first);
            CHECK(at == landed);
        }
    }
    CHECK(p.closed == 4);
    CHECK(p.opened.size() == 4);
}

TEST_CASE("lifecycle: opening a second world closes the first, and refs from it resolve to nothing") {
    TempDir a("lifecycle_a"), b("lifecycle_b");
    writeWorld(a.path, worldA());
    writeWorld(b.path, worldB());
    Program p;
    p.open(a.path);
    p.frames(10);
    const ComponentHandle floor = named(p.scene(), "floor");
    REQUIRE(floor != INVALID_COMPONENT_HANDLE);
    const projv::ComponentRef held = utils::refOf(p.scene(), floor);

    p.open(b.path);   // no closeWorld: openWorld does it
    p.frames(10);
    CHECK(p.closed == 1);
    CHECK(p.named("crate") == projv::NullEntity);
    CHECK(p.named("left") != projv::NullEntity);
    CHECK(p.named("right") != projv::NullEntity);
    CHECK(p.bodies() == 3);
    CHECK(named(p.scene(), "floor") == INVALID_COMPONENT_HANDLE);
    // Row 0 is "ground" now; the floor's ref must not name it.
    CHECK(p.scene().components.size() > held.handle);
    CHECK(utils::resolve(p.scene(), held) == INVALID_COMPONENT_HANDLE);
}

TEST_CASE("lifecycle: a scene built by hand closes the same way, and physics keeps its definitions") {
    Program p;
    projv::Scene& scene = p.app.world.ctx().emplace<projv::Scene>();
    runtime::installSceneBridge(p.app);
    runtime::PhysicsMaterial rubber;
    rubber.density = 1100.0f;
    rubber.restitution = 0.8f;
    const uint16_t index = runtime::definePhysicsMaterial(p.app.world, "rubber", rubber);
    REQUIRE(index != 0);
    const uint32_t group = runtime::definePhysicsGroup(p.app.world, "players");
    REQUIRE(group != 0);

    ComponentHandle ball = utils::addComponent(scene, projv::ComponentKind::Chunk, "ball", INVALID_COMPONENT_HANDLE, 16, 0.25f);
    utils::queueVoxelAdd(scene, ball, box(ivec3(0), ivec3(3)));
    utils::updateScene(scene);
    Entity e = runtime::spawnComponent(p.app.world, ball);
    p.app.world.emplace<projv::RigidBody>(e);
    p.frames(5);
    CHECK(p.bodies() == 1);

    runtime::closeWorld(p.app);
    CHECK(p.entities() == 0);
    CHECK(p.bodies() == 0);
    CHECK(runtime::physicsMaterialIndex(p.app.world, "rubber") == index);
    CHECK(runtime::physicsMaterial(p.app.world, "rubber")->restitution == rubber.restitution);
    CHECK(runtime::physicsWorld(p.app.world).material(index).restitution == rubber.restitution);
    CHECK(runtime::physicsGroup(p.app.world, "players") == group);

    // And the next world's bodies are made as before.
    ball = utils::addComponent(scene, projv::ComponentKind::Chunk, "ball", INVALID_COMPONENT_HANDLE, 16, 0.25f);
    utils::queueVoxelAdd(scene, ball, box(ivec3(0), ivec3(3)));
    utils::updateScene(scene);
    e = runtime::spawnComponent(p.app.world, ball);
    p.app.world.emplace<projv::RigidBody>(e);
    p.frames(5);
    CHECK(p.bodies() == 1);
}

TEST_CASE("lifecycle: resetPhysics on live entities makes their bodies again") {
    Program p;
    projv::Scene& scene = p.app.world.ctx().emplace<projv::Scene>();
    runtime::installSceneBridge(p.app);
    ComponentHandle ball = utils::addComponent(scene, projv::ComponentKind::Chunk, "ball", INVALID_COMPONENT_HANDLE, 16, 0.25f);
    utils::queueVoxelAdd(scene, ball, box(ivec3(0), ivec3(3)));
    utils::updateScene(scene);
    Entity e = runtime::spawnComponent(p.app.world, ball);
    p.app.world.emplace<projv::RigidBody>(e);
    p.frames(5);
    REQUIRE(p.app.world.all_of<projv::PhysicsBody>(e));

    runtime::resetPhysics(p.app.world);
    CHECK_FALSE(p.app.world.all_of<projv::PhysicsBody>(e));
    CHECK(p.bodies() == 0);
    p.frames(2);
    CHECK(p.app.world.all_of<projv::PhysicsBody>(e));
    CHECK(p.bodies() == 1);
}

TEST_CASE("lifecycle: every Scene numbers its rows' generations in its own range") {
    projv::Scene one, two;
    ComponentHandle a = utils::addComponent(one, projv::ComponentKind::Chunk, "a", INVALID_COMPONENT_HANDLE, 16, 1.0f);
    ComponentHandle b = utils::addComponent(two, projv::ComponentKind::Chunk, "b", INVALID_COMPONENT_HANDLE, 16, 1.0f);
    REQUIRE(a == b);
    CHECK(utils::resolve(two, utils::refOf(one, a)) == INVALID_COMPONENT_HANDLE);
    CHECK(utils::resolve(one, utils::refOf(one, a)) == a);
    projv::Scene copy = one;
    CHECK(utils::resolve(copy, utils::refOf(one, a)) == a);   // a copy holds the same components
}
