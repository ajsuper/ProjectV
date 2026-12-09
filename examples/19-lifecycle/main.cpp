// 19-lifecycle: one program that leaves worlds and enters others without restarting.
//
// A title screen (an empty world), two worlds written beside the binary at startup, a multiplayer
// session hosted over an in-process loopback network with a guest that joins and leaves, and the UI
// put in and taken out -- each a transition the framework makes undoable:
//
//   runtime::closeWorld / openWorld     leave a world, enter another; physics and NetIds start again
//   graphics::installSceneGpu           the GPU data replaced under the renderer, in two phases
//   installServer / uninstallServer     a session begun and ended (installClient on the guest)
//   ui::installUi / uninstallUi         a module in and out
//   ~Application                        modules out last-installed first, after Shutdown
//
// Keys: T title, 1 world A, 2 world B, H host or end a session (in world B), U the UI out or in, Esc quit.
// The UI (ui/lifecycle.rml) shows a title card at the title, and where you are and the modules elsewhere.
//
// LIFECYCLE_SELFTEST=1 plays the whole loop itself (LIFECYCLE_ROUNDS times, default 10) on a fixed
// clock and checks every transition: the modules and systems installed are exactly what that place
// installs, the world holds what it should, a crate dropped in world A lands bit for bit where it
// landed the first time, the session's guest joins and leaves, and the GPU holds no more at the
// title screen after twenty worlds than after one. --headless-check: the same without a window or GPU.
//
// Plan: docs/plans/application-lifecycle.md.

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <GLFW/glfw3.h>
#include <bgfx/bgfx.h>

#include "core/application.h"
#include "core/log.h"
#include "core/paths.h"
#include "data_structures/camera_view.h"
#include "graphics/basic_renderer.h"
#include "graphics/input.h"
#include "graphics/render_instance.h"
#include "graphics/scene_gpu.h"
#include "net/transport.h"
#include "runtime/entities.h"
#include "runtime/loading.h"
#include "runtime/physics.h"
#include "runtime/physics/physics_world.h"
#include "runtime/replication.h"
#include "runtime/scene_bridge.h"
#include "ui/ui.h"
#include "ui/user.h"
#include "utils/compose_io.h"
#include "utils/editing.h"
#include "utils/scene_query.h"

namespace {
    namespace fs = std::filesystem;
    namespace runtime = projv::runtime;
    namespace graphics = projv::graphics;
    namespace utils = projv::utils;
    using projv::Application;
    using projv::core::ivec3;
    using projv::core::vec3;

    constexpr double DT = 1.0 / 60.0;
    bool g_headless = false;
    bool g_failed = false;

    // ---- The two worlds, written at startup ------------------------------------------------------

    struct Part {
        const char* name;
        ivec3 size;            // voxels, half a metre each
        vec3 at;
        projv::Color color;
        const char* components;   // entities.json
    };

    bool writeWorld(const fs::path& folder, const std::vector<Part>& parts) {
        fs::remove_all(folder);
        fs::create_directories(folder);
        projv::Scene scene;
        for (const Part& p : parts) {
            const projv::ComponentHandle h = utils::addComponent(scene, projv::ComponentKind::Chunk, p.name,
                                                                 projv::INVALID_COMPONENT_HANDLE, 64, 0.5f);
            std::vector<projv::PendingVoxelOp> ops;
            for (int z = 0; z < p.size.z; z++)
                for (int y = 0; y < p.size.y; y++)
                    for (int x = 0; x < p.size.x; x++) ops.push_back({true, ivec3(x, y, z), projv::packColor(p.color)});
            utils::queueVoxelAdd(scene, h, ops);
            utils::updateScene(scene);
            utils::setComponentTransform(scene, h, p.at, projv::core::quat(1, 0, 0, 0), 1.0f);
        }
        if (!utils::saveComposeToDisk(scene, projv::INVALID_COMPONENT_HANDLE, folder.string())) return false;
        const projv::Scene saved = utils::loadComposeFromDisk(folder.string());
        std::ofstream out(folder / "entities.json");
        out << R"({ "version": 1, "entities": [)";
        for (size_t i = 0; i < parts.size(); i++)
            out << (i ? "," : "") << R"({ "name": ")" << parts[i].name << R"(", "link": )" << saved.components[i].localId
                << R"(, "components": )" << parts[i].components << "}";
        out << "] }";
        return bool(out);
    }

    constexpr const char* STATIC = R"({ "physics.static": { "v": 1 } })";
    constexpr const char* BODY = R"({ "physics.rigidbody": { "v": 1 } })";

    // World A: a stone floor and a leaning stack of crates that topples.
    //
    // The crates carry NetIds. Physics makes new bodies in NetId order, and the rest by entity -- and
    // entity ids are reused, so without NetIds the stack would fall the same way only after the same
    // history. With them it falls the same way however the program got here.
    std::vector<Part> worldA() {
        return {{"floor", {40, 2, 40}, vec3(0.0f), {120, 120, 125}, STATIC},
                {"crate", {4, 4, 4}, vec3(9.0f, 1.2f, 9.0f), {190, 120, 60},
                 R"({ "physics.rigidbody": { "v": 1 }, "projv.netid": { "v": 1, "id": 1 } })"},
                {"crate 2", {4, 4, 4}, vec3(9.6f, 3.4f, 9.3f), {200, 140, 70},
                 R"({ "physics.rigidbody": { "v": 1 }, "projv.netid": { "v": 1, "id": 2 } })"},
                {"crate 3", {4, 4, 4}, vec3(10.4f, 5.6f, 9.7f), {180, 110, 55},
                 R"({ "physics.rigidbody": { "v": 1 }, "projv.netid": { "v": 1, "id": 3 } })"}};
    }
    // World B: a field, a red tower, and a blue block dropped beside it.
    std::vector<Part> worldB() {
        return {{"field", {60, 2, 60}, vec3(-10.0f, 0.0f, -10.0f), {80, 140, 70}, STATIC},
                {"tower", {4, 24, 4}, vec3(5.0f, 1.0f, 5.0f), {190, 50, 45}, STATIC},
                {"block", {6, 3, 3}, vec3(9.0f, 9.0f, 5.0f), {60, 90, 200}, BODY}};
    }

    // ---- Where the program is ---------------------------------------------------------------------

    enum class Place { Title, WorldA, WorldB, Hosting };
    const char* placeName(Place p) {
        switch (p) {
            case Place::Title: return "title";
            case Place::WorldA: return "world A";
            case Place::WorldB: return "world B";
            case Place::Hosting: return "world B, hosting";
        }
        return "?";
    }

    // A second player, in this process: an Application of its own with no window, joined over the
    // loopback network and stepped from the host's Update.
    struct Guest {
        std::unique_ptr<Application> app;
        double now = 0.0;
        int joined = 0, left = 0;
    };

    struct Lifecycle {
        fs::path a, b;
        Place place = Place::Title;
        std::unique_ptr<projv::net::LoopbackNetwork> network;
        Guest guest;
        int hostJoined = 0, hostLeft = 0;
        projv::graphics::RenderInstance* window = nullptr;
        // What the UI shows (the model "life", ui/lifecycle.rml).
        std::string placeText, modulesText;
        bool atTitle = true;
    };

    Lifecycle& lifecycle(Application& app) { return app.world.ctx().get<Lifecycle>(); }

    void say(Application& app) {
        Lifecycle& life = lifecycle(app);
        std::string modules;
        for (const std::string& m : app.modules()) modules += (modules.empty() ? "" : ", ") + m;
        projv::core::info("Lifecycle: {} - modules: {}", placeName(life.place), modules);
        life.placeText = placeName(life.place);
        life.placeText[0] = char(std::toupper(life.placeText[0]));
        life.modulesText = "modules: " + modules;
        life.atTitle = life.place == Place::Title;
        if (life.window) {
            const std::string title = std::string("ProjectV Lifecycle - ") + placeName(life.place) +
                                      "   (T title, 1 A, 2 B, H host, U UI)";
            glfwSetWindowTitle(life.window->window, title.c_str());
        }
    }

    void frameCamera(Application& app) {
        if (g_headless) return;
        auto& view = app.world.ctx().get<projv::CameraView>();
        switch (lifecycle(app).place) {
            case Place::Title: view.position = vec3(0, 5, 0); view.forward = vec3(0, 0.2f, 1); break;
            case Place::WorldA: view.position = vec3(22, 10, -6); view.forward = vec3(-11, -6, 16); break;
            default: view.position = vec3(28, 14, -12); view.forward = vec3(-20, -7, 22); break;
        }
    }

    // ---- Transitions ------------------------------------------------------------------------------

    void endSession(Application& app);

    void goTitle(Application& app) {
        if (lifecycle(app).place == Place::Hosting) endSession(app);
        runtime::closeWorld(app);
        lifecycle(app).place = Place::Title;
        frameCamera(app);
        say(app);
    }

    void goWorld(Application& app, Place place) {
        Lifecycle& life = lifecycle(app);
        if (life.place == Place::Hosting) endSession(app);
        // Closed first even from the title: physics then starts at step 0 in every world, so a world
        // entered twice plays the same.
        runtime::closeWorld(app);
        runtime::WorldLoadingConfig config;
        config.loader.threaded = false;
        if (!runtime::openWorld(app, (place == Place::WorldA ? life.a : life.b).string(), config)) {
            g_failed = true;
            return;
        }
        runtime::settleWorld(app.world);
        runtime::spawnEntities(app.world);
        life.place = place;
        frameCamera(app);
        say(app);
    }

    void hostSession(Application& app) {
        Lifecycle& life = lifecycle(app);
        if (life.place != Place::WorldB) return;
        life.network = std::make_unique<projv::net::LoopbackNetwork>();
        runtime::ServerConfig server;
        server.sceneFolder = life.b.string();
        if (!runtime::installServer(app, life.network->endpoint(), server)) {
            g_failed = true;
            return;
        }

        Guest& guest = life.guest;
        guest.app = std::make_unique<Application>();
        Application& g = *guest.app;
        guest.now = 0.0;
        guest.joined = guest.left = 0;   // a new guest each session
        g.clock = [&guest] { return guest.now; };
        runtime::installPhysics(g);
        runtime::WorldLoadingConfig config;
        config.loader.threaded = false;
        runtime::openWorld(g, life.b.string(), config);
        runtime::settleWorld(g.world);
        runtime::spawnEntities(g.world);
        g.events().on<runtime::JoinedServer>([&guest](const runtime::JoinedServer&) { guest.joined++; });
        g.events().on<runtime::LeftServer>([&guest](const runtime::LeftServer&) { guest.left++; });
        runtime::ClientConfig client;
        client.sceneFolder = life.b.string();
        client.name = "guest";
        if (!runtime::installClient(g, life.network->endpoint(), client)) g_failed = true;
        g.runStartup();
        life.place = Place::Hosting;
        say(app);
    }

    // The guest leaves (its Application goes, modules and all), then the host ends the session.
    void guestLeaves(Application& app) {
        Lifecycle& life = lifecycle(app);
        if (!life.guest.app) return;
        runtime::uninstallClient(*life.guest.app);
    }
    void endSession(Application& app) {
        Lifecycle& life = lifecycle(app);
        guestLeaves(app);
        life.guest.app.reset();   // before the network its transport lives on
        runtime::uninstallServer(app);
        life.network.reset();
        if (life.place == Place::Hosting) life.place = Place::WorldB;
        say(app);
    }

    // The UI module, and what it shows: a title card at the title, where you are and the modules in a
    // corner elsewhere. Everything here goes with uninstallUi and is made again by the next install.
    void showUi(Application& app) {
        Lifecycle& life = lifecycle(app);
        projv::ui::installUi(app, *life.window);
        const std::string dir = projv::core::executableDirectory().string();
        projv::ui::user::loadFont(app, dir + "/shared_ui/fonts/LatoLatin-Regular.ttf");
        projv::ui::user::loadFont(app, dir + "/shared_ui/fonts/LatoLatin-Bold.ttf");
        projv::ui::user::model(app, "life")
            .bind("place", &life.placeText)
            .bind("modules", &life.modulesText)
            .bind("atTitle", &life.atTitle);
        projv::ui::user::open(app, "lifecycle", dir + "/ui/lifecycle.rml");
    }

    void toggleUi(Application& app) {
        if (g_headless) return;
        if (app.hasModule("ui")) projv::ui::uninstallUi(app);
        else showUi(app);
        say(app);
    }

    // ---- The self-test ------------------------------------------------------------------------------

    struct Snapshot {
        std::vector<std::string> modules;
        std::vector<std::vector<std::string>> systems;
        size_t entities = 0, components = 0;
        uint32_t bodies = 0;
    };

    Snapshot snapshot(Application& app) {
        Snapshot s;
        // As sets: the order follows install order, which a UI taken out and put back changes.
        s.modules = app.modules();
        std::sort(s.modules.begin(), s.modules.end());
        for (projv::Stage stage : {projv::Stage::Startup, projv::Stage::PreUpdate, projv::Stage::FixedUpdate, projv::Stage::Update,
                                   projv::Stage::PostUpdate, projv::Stage::Render, projv::Stage::Shutdown}) {
            s.systems.push_back(app.systemNames(stage));
            std::sort(s.systems.back().begin(), s.systems.back().end());
        }
        s.entities = app.world.view<projv::Entity>().size();
        const projv::Scene& scene = app.world.ctx().get<projv::Scene>();
        for (projv::ComponentHandle h = 0; h < scene.components.size(); h++) s.components += utils::isComponentAlive(scene, h);
        s.bodies = runtime::physicsWorld(app.world).stats().bodies;
        return s;
    }
    bool operator==(const Snapshot& x, const Snapshot& y) {
        return x.modules == y.modules && x.systems == y.systems && x.entities == y.entities && x.components == y.components &&
               x.bodies == y.bodies;
    }

    struct SelfTest {
        bool on = false;
        int rounds = 10, round = 0, step = 0, wait = 0;
        std::map<std::string, Snapshot> first;   // each checkpoint, as round 0 saw it
        vec3 landed[3];                           // the crates in world A, round 0
        uint64_t lastGeneration = 0;
        uint32_t titleTextures = 0;
        int64_t titleTextureBytes = 0;
        int checks = 0;
    };

    void check(bool ok, const std::string& what, SelfTest& test) {
        test.checks++;
        if (ok) return;
        g_failed = true;
        std::printf("LIFECYCLE: FAIL round %d: %s\n", test.round, what.c_str());
    }

    // The same checkpoint every round must look as it did in round 0.
    void same(Application& app, SelfTest& test, const std::string& name) {
        const Snapshot now = snapshot(app);
        auto [it, firstTime] = test.first.emplace(name, now);
        if (!firstTime) check(it->second == now, name + ": modules, systems, entities, components or bodies differ from round 0", test);
    }

    vec3 cratePose(Application& app, const char* name) {
        for (auto [e, a] : app.world.view<runtime::Authored>().each())
            if (a.name == name) return runtime::bodyPose(app.world, e).position;
        return vec3(-1e9f);
    }

    void checkGpu(Application& app, SelfTest& test) {
        if (g_headless) return;
        const projv::GPUData& gpu = app.world.ctx().get<projv::GPUData>();
        check(!graphics::sceneGpuReplacing(app.world), "the GPU data is still being replaced", test);
        check(gpu.generation != test.lastGeneration, "the GPU data was not rebuilt for the new world", test);
        test.lastGeneration = gpu.generation;
    }

    // One step: do something, wait some frames, check.
    void selfTest(Application& app) {
        SelfTest& test = app.world.ctx().get<SelfTest>();
        Lifecycle& life = lifecycle(app);
        if (!test.on || g_failed) {
            if (g_failed) app.closeRequested = true;
            return;
        }
        if (test.wait > 0) {
            test.wait--;
            return;
        }
        const char* crates[3] = {"crate", "crate 2", "crate 3"};
        switch (test.step) {
            case 0:   // the title
                goTitle(app);
                test.wait = 12;
                break;
            case 1:
                // From round 1: before the first world, nothing has installed world loading yet.
                if (test.round > 0) same(app, test, "title");
                check(app.world.view<projv::Entity>().empty(), "entities left at the title", test);
                check(runtime::physicsWorld(app.world).stats().bodies == 0, "bodies left at the title", test);
                checkGpu(app, test);
                if (!g_headless) {
                    const bgfx::Stats* stats = bgfx::getStats();
                    std::printf("LIFECYCLE: round %d title: %u textures, %lld bytes\n", test.round, stats->numTextures, (long long)stats->textureMemoryUsed);
                    // From round 1: in round 0 the UI's font textures are still growing with the glyphs
                    // first drawn in each place.
                    if (test.round <= 1) {
                        test.titleTextures = stats->numTextures;
                        test.titleTextureBytes = stats->textureMemoryUsed;
                    } else {
                        check(stats->numTextures <= test.titleTextures, "more textures at the title than in round 1: " +
                              std::to_string(stats->numTextures) + " against " + std::to_string(test.titleTextures), test);
                        check(stats->textureMemoryUsed <= test.titleTextureBytes, "more texture memory at the title than in round 1: " +
                              std::to_string(stats->textureMemoryUsed) + " against " + std::to_string(test.titleTextureBytes), test);
                    }
                }
                goWorld(app, Place::WorldA);
                test.wait = 120;   // the stack falls and settles
                break;
            case 2:
                same(app, test, "world A");
                checkGpu(app, test);
                for (int i = 0; i < 3; i++) {
                    const vec3 p = cratePose(app, crates[i]);
                    if (test.round == 0) test.landed[i] = p;
                    else check(p == test.landed[i], std::string(crates[i]) + " landed elsewhere than in round 0", test);
                }
                check(test.landed[2].y < 5.0f, "the top crate did not fall", test);
                toggleUi(app);
                test.wait = 5;
                break;
            case 3:
                check(!app.hasModule("ui"), "the UI did not go out", test);
                same(app, test, "world A, the UI out");
                toggleUi(app);
                test.wait = 5;
                break;
            case 4:
                check(g_headless || app.hasModule("ui"), "the UI did not go back in", test);
                same(app, test, "world A, the UI in again");
                goWorld(app, Place::WorldB);
                test.wait = 30;
                break;
            case 5:
                same(app, test, "world B");
                checkGpu(app, test);
                hostSession(app);
                test.wait = 90;
                break;
            case 6:
                check(life.hostJoined == test.round + 1, "the host did not see the guest join", test);
                check(life.guest.joined == 1, "the guest was not told it joined", test);
                check(app.hasModule("net: server"), "no server", test);
                guestLeaves(app);
                test.wait = 60;
                break;
            case 7:
                check(life.hostLeft == test.round + 1, "the host did not see the guest leave", test);
                endSession(app);
                check(!app.hasModule("net: server"), "the server is still installed", test);
                same(app, test, "world B after the session");
                test.step = -1;
                if (++test.round >= test.rounds) {
                    goTitle(app);
                    std::printf("LIFECYCLE: %s (%d rounds, %d checks)\n", g_failed ? "FAIL" : "PASS", test.rounds, test.checks);
                    app.closeRequested = true;
                }
                test.wait = 1;
                break;
        }
        test.step++;
    }

    // ---- Systems ----------------------------------------------------------------------------------

    void startup(Application& app) {
        Lifecycle& life = app.world.ctx().emplace<Lifecycle>();
        const fs::path here = projv::core::executableDirectory();
        life.a = here / "world_a";
        life.b = here / "world_b";
        if (!writeWorld(life.a, worldA()) || !writeWorld(life.b, worldB())) {
            projv::core::error("Lifecycle: could not write the worlds");
            g_failed = true;
            app.closeRequested = true;
            return;
        }
        auto& test = app.world.ctx().emplace<SelfTest>();
        test.on = g_headless || std::getenv("LIFECYCLE_SELFTEST") != nullptr;
        if (const char* rounds = std::getenv("LIFECYCLE_ROUNDS")) test.rounds = std::max(1, std::atoi(rounds));
        if (test.on) {
            // A fixed clock: one physics step a frame, so a world plays the same every time.
            app.clock = [t = 0.0]() mutable { return t += DT; };
        }

        app.world.ctx().emplace<projv::Scene>();
        runtime::installSceneBridge(app);
        runtime::installPhysics(app);
        if (!g_headless) {
            auto& window = app.world.ctx().emplace<graphics::RenderInstance>();
            window.initialize(1280, 720, "ProjectV Lifecycle");
            life.window = &window;
            graphics::installPlatform(app, window);
            graphics::installSceneGpu(app);
            graphics::installBasicRenderer(app, window);
            showUi(app);
        }
        app.events().on<runtime::ClientJoined>([&life](const runtime::ClientJoined&) { life.hostJoined++; });
        app.events().on<runtime::ClientLeft>([&life](const runtime::ClientLeft&) { life.hostLeft++; });
        frameCamera(app);
        say(app);
    }

    void keys(Application& app) {
        const projv::Input* input = app.world.ctx().find<projv::Input>();
        if (!input || app.world.ctx().get<SelfTest>().on) return;
        using projv::Key;
        if (input->pressed(Key::T)) goTitle(app);
        if (input->pressed(Key::Num1)) goWorld(app, Place::WorldA);
        if (input->pressed(Key::Num2)) goWorld(app, Place::WorldB);
        if (input->pressed(Key::H)) {
            if (lifecycle(app).place == Place::Hosting) endSession(app);
            else hostSession(app);
        }
        if (input->pressed(Key::U)) toggleUi(app);
        if (input->pressed(Key::Escape)) app.closeRequested = true;
    }

    // bgfx and GLFW stopped here rather than left to process exit: the driver's libraries unloaded under
    // bgfx's render thread still at work crash in the driver (every time, here, with the UI in). The
    // modules' own Shutdown systems -- "scene gpu: release", "ui: shutdown" -- run before this one, and
    // their uninstalls after it (in ~Application) touch nothing on the GPU.
    void shutdown(Application& app) {
        if (!lifecycle(app).window) return;
        bgfx::shutdown();
        glfwTerminate();
    }

    // The guest's frame, and the network's.
    void stepGuest(Application& app) {
        Lifecycle& life = lifecycle(app);
        if (!life.guest.app || !life.network) return;
        const double dt = app.world.ctx().get<SelfTest>().on ? DT : double(app.time().unscaledDelta);
        life.network->advance(dt);
        life.guest.now += dt;
        life.guest.app->runFrame();
    }
}

int main(int argc, char** argv) {
    projv::ui::setCommandLine(argc, argv);
    g_headless = argc >= 2 && std::strcmp(argv[1], "--headless-check") == 0;
    {
        Application app;
        app.addSystem(projv::Stage::Startup, "startup", startup);
        app.addSystem(projv::Stage::Update, "keys", keys);
        app.addSystem(projv::Stage::Update, "self-test", selfTest);
        app.addSystem(projv::Stage::Update, "guest", stepGuest);
        app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
        app.run();
        // The Application goes here: its modules out, last-installed first, then the world.
    }
    if (g_failed) std::printf("LIFECYCLE: FAIL\n");
    return g_failed ? 1 : 0;
}
