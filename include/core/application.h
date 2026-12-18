#ifndef PROJECTV_APPLICATION_H
#define PROJECTV_APPLICATION_H

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/events.h"
#include "core/time.h"
#include "core/world.h"

namespace projv {
    // When a system runs. Every frame runs the loop stages in this order; Startup and Shutdown run
    // once each, either side of the loop.
    enum class Stage {
        Startup,      // once, before the first frame
        PreUpdate,    // poll the platform and fill Input (Time has already advanced)
        FixedUpdate,  // zero or more times per frame, every Time::fixedDelta -- physics lives here
        Update,       // gameplay, once per frame, Time::delta
        PostUpdate,   // transform propagation and Scene sync; events are pumped after it
        Render,       // draw
        Shutdown      // once, after the loop ends
    };
    inline constexpr size_t STAGE_COUNT = 7;

    const char* stageName(Stage stage);

    class Application;
    // A system is handed the application rather than capturing it: a lambda that captured `app` and
    // was stored inside `app` is what made the old Application unmovable (known-latent-issues #1).
    using System = std::function<void(Application&)>;

    // Where a system goes within its stage, relative to others by name. Empty is no constraint.
    // A constraint naming a system not added yet still holds when that system is added later: the
    // engine's installers use this so the order they need does not depend on the order a program
    // happens to install them in (physics writes poses before the Scene bridge reads them).
    //
    // `group` is what removeSystems takes the system out by: an install puts every system it adds in
    // one group named after it ("physics", "net"), so taking a module out does not depend on knowing
    // its systems' names. Empty is no group.
    struct SystemOrder {
        std::string before;
        std::string after;
        std::string group;
    };

    // Owns the world, the stages and the frame loop.
    //
    //     projv::Application app;
    //     app.addSystem(projv::Stage::Startup, "load scene", loadScene);
    //     app.addSystem(projv::Stage::Update,  "move camera", moveCamera);
    //     app.run();
    //
    // **Not copyable or movable, by construction.** It keeps pointers to its own Time and Events and
    // connects a CloseRequested handler to itself, so a moved copy would go on answering for the
    // original. Create it where it will live. Systems are handed the Application rather than
    // capturing it, so nothing else needs it to stay put.
    class Application {
    public:
        Application();
        ~Application();
        Application(const Application&) = delete;
        Application& operator=(const Application&) = delete;
        Application(Application&&) = delete;
        Application& operator=(Application&&) = delete;

        World world;

        // Ends the loop at the end of the current frame; Shutdown then runs. Set it directly, or let
        // a CloseRequested event set it (see closeOnRequest).
        bool closeRequested = false;

        // Frames completed. The first frame sees 0 -- the count the old loop kept, which the
        // examples' accumulation shaders are written against. Time::frame counts frames *begun*.
        int frameCount = 0;

        // When true (the default), a CloseRequested event ends the application. An application that
        // wants to ask first -- unsaved changes -- sets this false and handles CloseRequested itself.
        bool closeOnRequest = true;

        // Adds a system to a stage. Within a stage, systems run in the order they were added,
        // except where a SystemOrder -- this system's, or one an earlier system gave relative to
        // this one's name -- says otherwise: then it goes as late as the constraints allow.
        // Constraints that cannot all hold are logged, and the system is appended. The name is what
        // logs and profilers report.
        void addSystem(Stage stage, std::string name, System system, SystemOrder order = {});

        // Removes every system in `group`, on every stage; returns how many. Removes one system by
        // stage and name (the first, if two share it); false when there is none.
        //
        // A removed system never runs again, from the moment of the call -- a system may remove
        // itself, or a later one in the stage that is running. It leaves systemNames when no stage is
        // running: at the end of the running one, or at once when called between frames. Order
        // constraints *other* systems gave relative to its name stay, and hold again if a system of
        // that name is added later.
        size_t removeSystems(const std::string& group);
        bool   removeSystem(Stage stage, const std::string& name);

        // ---- Modules -------------------------------------------------------------------------
        //
        // What is installed, in install order. An install records itself with its uninstall; nothing
        // here installs anything (docs/plans/application-lifecycle.md, D8).
        //
        // addModule: false (and nothing recorded) when `name` is already installed -- an install
        // checks hasModule first and returns, which is what makes installing twice harmless.
        // removeModule: runs the module's uninstall and forgets it; false when not installed.
        // The uninstall may be empty (a module that has nothing to undo).
        bool addModule(std::string name, std::function<void(Application&)> uninstall);
        bool hasModule(const std::string& name) const;
        bool removeModule(const std::string& name);
        const std::vector<std::string>& modules() const { return moduleNames; }

        // True while the destructor takes the modules out. The program's Shutdown systems have usually
        // run by then (run() ends with them) and may have
        // shut the GPU device and GLFW down, so an uninstall skips what would touch them (the window's callbacks)
        // and keeps to its own state.
        bool tearingDown() const { return teardown; }

        // Startup, the loop until closeRequested, then Shutdown. Returns once Shutdown has run.
        //
        // The end, in this order (docs/plans/application-lifecycle.md, D6): the Shutdown stage (the
        // program's systems, and any a module added there, by their SystemOrder); then, when the
        // Application is destroyed, every module still installed, uninstalled in reverse install
        // order; then the systems, and last `world` with what is left in world.ctx(). Between run()
        // returning and the destructor everything is still there to be read (a test's results).
        void run();

        // Runs exactly one frame of the loop: advance Time, PreUpdate, FixedUpdate as many times as
        // Time owes, Update, PostUpdate, pump events, Render. run() is this in a loop; tests call it
        // directly. Startup must already have run (runStartup) for a frame to mean anything.
        void runFrame();
        void runStartup();
        void runShutdown();

        // The seconds clock the frame loop reads. steady_clock by default; tests replace it so that
        // Time sees exact deltas.
        std::function<double()> clock;

        // The engine's own resources, which also live in world.ctx().
        Time&   time()   { return *timeResource; }
        Events& events() { return *eventsResource; }

        // Systems registered on a stage, for diagnostics.
        const std::vector<std::string>& systemNames(Stage stage) const;

        // How long each system ran in the last COMPLETED frame, in seconds, in systemNames' order: summed
        // over the frame, so a FixedUpdate system that ran three steps reports all three. The last
        // completed one, so a reader in Render (the dev layer's panel) sees Render's own systems too. Measured with a
        // wall clock and read only by diagnostics (the dev layer's systems panel); nothing that feeds
        // the simulation may read it.
        std::vector<double> systemSeconds(Stage stage) const;

    private:
        struct NamedSystem {
            std::string name;
            System      run;
            SystemOrder order;
            double      seconds = 0.0;       // run time so far this frame
            double      lastSeconds = 0.0;   // ...and in the last completed frame
            bool        removed = false;     // skipped from now on; gone at the next compact()
        };
        void runStage(Stage stage);
        void compact();   // drops removed systems, when no stage is running

        std::array<std::vector<NamedSystem>, STAGE_COUNT> stages;
        std::array<std::vector<std::string>, STAGE_COUNT> names;
        Time*   timeResource = nullptr;
        Events* eventsResource = nullptr;
        bool    startupRan = false;
        bool    shutdownRan = false;
        bool    teardown = false;
        void    removeAllModules();
        int     runningStages = 0;   // nesting depth of runStage: removal is deferred while above 0
        bool    anyRemoved = false;

        std::vector<std::string> moduleNames;
        std::vector<std::function<void(Application&)>> moduleUninstalls;
    };

    // Sent by the platform when the window asks to close. With Application::closeOnRequest set,
    // the engine answers it by ending the application.
    struct CloseRequested {};

    // Sent by the platform when the window's framebuffer size changes.
    struct WindowResized {
        int width = 0;
        int height = 0;
    };
}

#endif
