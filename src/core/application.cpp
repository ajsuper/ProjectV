#include "core/application.h"

#include <algorithm>
#include <chrono>

#include "core/log.h"

namespace projv {
    const char* stageName(Stage stage) {
        switch (stage) {
            case Stage::Startup:     return "Startup";
            case Stage::PreUpdate:   return "PreUpdate";
            case Stage::FixedUpdate: return "FixedUpdate";
            case Stage::Update:      return "Update";
            case Stage::PostUpdate:  return "PostUpdate";
            case Stage::Render:      return "Render";
            case Stage::Shutdown:    return "Shutdown";
        }
        return "?";
    }

    Application::Application() {
        timeResource = &world.ctx().emplace<Time>();
        eventsResource = &world.ctx().emplace<Events>();

        // steady_clock, not system_clock: a wall-clock adjustment must not become a frame of minus
        // an hour.
        clock = [] {
            using namespace std::chrono;
            return duration<double>(steady_clock::now().time_since_epoch()).count();
        };

        eventsResource->on<CloseRequested>([this](const CloseRequested&) {
            if (closeOnRequest) closeRequested = true;
        });
    }

    // `world` is the first member, so it is destroyed last: systems -- which may hold references
    // into its resources -- are gone before the resources are. The modules go first of all, in
    // reverse install order, while everything they reach into is still there.
    Application::~Application() { removeAllModules(); }

    void Application::removeAllModules() {
        teardown = true;
        while (!moduleNames.empty()) removeModule(moduleNames.back());
    }

    void Application::addSystem(Stage stage, std::string name, System system, SystemOrder order) {
        size_t index = static_cast<size_t>(stage);
        if (!system) {
            core::warn("addSystem: '{}' on {} is empty - ignored", name, stageName(stage));
            return;
        }
        std::vector<NamedSystem>& systems = stages[index];

        // The new system must come after every system it names in `after` or that names it in
        // `before`, and before every system it names in `before` or that names it in `after`.
        size_t earliest = 0, latest = systems.size();
        for (size_t i = 0; i < systems.size(); i++) {
            const NamedSystem& existing = systems[i];
            if (existing.removed) continue;
            bool mustFollow = (!order.after.empty() && existing.name == order.after) ||
                              existing.order.before == name;
            bool mustPrecede = (!order.before.empty() && existing.name == order.before) ||
                               existing.order.after == name;
            if (mustFollow) earliest = std::max(earliest, i + 1);
            if (mustPrecede) latest = std::min(latest, i);
        }
        size_t at = latest;   // as late as allowed: unconstrained systems keep their added order
        if (earliest > latest) {
            core::warn("addSystem: '{}' on {} cannot be both before and after the systems its order "
                       "names - appended", name, stageName(stage));
            at = systems.size();
        }
        systems.insert(systems.begin() + static_cast<std::ptrdiff_t>(at), {name, std::move(system), std::move(order)});
        names[index].insert(names[index].begin() + static_cast<std::ptrdiff_t>(at), std::move(name));
    }

    const std::vector<std::string>& Application::systemNames(Stage stage) const {
        return names[static_cast<size_t>(stage)];
    }

    std::vector<double> Application::systemSeconds(Stage stage) const {
        std::vector<double> seconds;
        for (const NamedSystem& system : stages[static_cast<size_t>(stage)]) seconds.push_back(system.lastSeconds);
        return seconds;
    }

    size_t Application::removeSystems(const std::string& group) {
        if (group.empty()) return 0;
        size_t count = 0;
        for (auto& systems : stages)
            for (NamedSystem& system : systems)
                if (!system.removed && system.order.group == group) {
                    system.removed = true;
                    count++;
                }
        anyRemoved = anyRemoved || count > 0;
        if (runningStages == 0) compact();
        return count;
    }

    bool Application::removeSystem(Stage stage, const std::string& name) {
        for (NamedSystem& system : stages[static_cast<size_t>(stage)])
            if (!system.removed && system.name == name) {
                system.removed = true;
                anyRemoved = true;
                if (runningStages == 0) compact();
                return true;
            }
        return false;
    }

    void Application::compact() {
        if (!anyRemoved) return;
        anyRemoved = false;
        for (size_t s = 0; s < STAGE_COUNT; s++) {
            std::vector<NamedSystem>& systems = stages[s];
            std::vector<std::string>& list = names[s];
            size_t kept = 0;
            for (size_t i = 0; i < systems.size(); i++) {
                if (systems[i].removed) continue;
                if (kept != i) {
                    systems[kept] = std::move(systems[i]);
                    list[kept] = std::move(list[i]);
                }
                kept++;
            }
            systems.resize(kept);
            list.resize(kept);
        }
    }

    bool Application::addModule(std::string name, std::function<void(Application&)> uninstall) {
        if (hasModule(name)) return false;
        moduleNames.push_back(std::move(name));
        moduleUninstalls.push_back(std::move(uninstall));
        return true;
    }

    bool Application::hasModule(const std::string& name) const {
        return std::find(moduleNames.begin(), moduleNames.end(), name) != moduleNames.end();
    }

    bool Application::removeModule(const std::string& name) {
        auto it = std::find(moduleNames.begin(), moduleNames.end(), name);
        if (it == moduleNames.end()) return false;
        const size_t at = size_t(it - moduleNames.begin());
        // Forgotten before the uninstall runs, so an uninstall that removes a module it depends on,
        // or reinstalls something, sees the record as it will be.
        std::function<void(Application&)> uninstall = std::move(moduleUninstalls[at]);
        moduleNames.erase(moduleNames.begin() + static_cast<std::ptrdiff_t>(at));
        moduleUninstalls.erase(moduleUninstalls.begin() + static_cast<std::ptrdiff_t>(at));
        if (uninstall) uninstall(*this);
        return true;
    }

    void Application::runStage(Stage stage) {
        // By index, and re-reading the size each step: a system may add another system to the stage
        // it is running in, which then runs this frame, after it.
        std::vector<NamedSystem>& systems = stages[static_cast<size_t>(stage)];
        runningStages++;
        for (size_t i = 0; i < systems.size(); i++) {
            if (systems[i].removed) continue;
            System run = systems[i].run;   // a copy: addSystem may reallocate the vector under the call
            const size_t before = systems.size();
            auto start = std::chrono::steady_clock::now();
            run(*this);
            std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
            // A system that added systems may now sit at another index; its one sample is dropped
            // rather than charged to a neighbour. That happens once, at startup-like moments.
            if (systems.size() == before) systems[i].seconds += took.count();
        }
        runningStages--;
        if (runningStages == 0) compact();
    }

    void Application::runStartup() {
        if (startupRan) return;
        startupRan = true;
        runStage(Stage::Startup);
    }

    void Application::runFrame() {
        int fixedSteps = timeResource->advance(clock());
        for (auto& systems : stages)
            for (NamedSystem& system : systems) {
                system.lastSeconds = system.seconds;
                system.seconds = 0.0;
            }

        runStage(Stage::PreUpdate);
        for (int step = 0; step < fixedSteps; step++) {
            runStage(Stage::FixedUpdate);
            timeResource->fixedStep++;
        }
        runStage(Stage::Update);
        runStage(Stage::PostUpdate);
        // After PostUpdate and before Render, so a frame's events are handled before it is drawn.
        eventsResource->pump();
        runStage(Stage::Render);
        frameCount++;
    }

    void Application::runShutdown() {
        if (shutdownRan) return;
        shutdownRan = true;
        runStage(Stage::Shutdown);
    }

    void Application::run() {
        runStartup();
        while (!closeRequested) {
            runFrame();
        }
        runShutdown();
    }
}
