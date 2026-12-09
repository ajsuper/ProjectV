#include "graphics/scene_gpu.h"

#include <algorithm>

#include "core/application.h"
#include "core/log.h"
#include "data_structures/scene.h"
#include "graphics/gpu_interface.h"

namespace projv::graphics {
    namespace {
        struct SceneGpu {
            SceneGpuOptions options;
            int  framesLeft = 0;      // > 0: a replacement is under way, the stand-in is drawn
            bool released = false;    // Shutdown destroyed the GPUData
        };

        GPUData build(Scene& scene, const SceneGpuOptions& options) {
            return options.memory ? createTexturesForScene(scene, *options.memory) : createTexturesForScene(scene);
        }

        // Each frame, before the renderers: finish a replacement once its frames have passed, otherwise
        // bring the GPUData up to date with the Scene.
        void update(Application& app) {
            auto& context = app.world.ctx();
            SceneGpu* state = context.find<SceneGpu>();
            GPUData* gpu = context.find<GPUData>();
            Scene* scene = context.find<Scene>();
            if (!state || !gpu || !scene || state->released) return;
            if (state->framesLeft > 0) {
                if (--state->framesLeft > 0) return;
                // The stand-in is a few kilobytes: building beside it is what the wait was for.
                destroyGPUData(*gpu);
                *gpu = build(*scene, state->options);
                core::info("scene gpu: replaced (build {})", gpu->generation);
                return;
            }
            flushSceneUpdates(*scene, *gpu);
        }
    }

    void installSceneGpu(Application& app, SceneGpuOptions options) {
        if (app.hasModule("scene gpu")) return;
        auto& context = app.world.ctx();
        Scene& scene = context.contains<Scene>() ? context.get<Scene>() : context.emplace<Scene>();
        options.retireFrames = std::max(options.retireFrames, 1);
        if (GPUData* existing = context.find<GPUData>()) {
            // A program that made its own before installing: replaced, not leaked.
            destroyGPUData(*existing);
            *existing = build(scene, options);
        } else {
            context.emplace<GPUData>(build(scene, options));
        }
        context.insert_or_assign(SceneGpu{options});

        app.addSystem(Stage::Render, "scene gpu", update, {.before = "basic renderer", .after = "", .group = "scene gpu"});
        // Before the program's "shutdown", which is where a program that shuts bgfx down does so.
        app.addSystem(Stage::Shutdown, "scene gpu: release", [](Application& a) {
            SceneGpu* state = a.world.ctx().find<SceneGpu>();
            GPUData* gpu = a.world.ctx().find<GPUData>();
            if (!state || state->released) return;
            if (gpu) destroyGPUData(*gpu);
            state->released = true;
        }, {.before = "shutdown", .after = "", .group = "scene gpu"});

        app.addModule("scene gpu", [](Application& a) {
            a.removeSystems("scene gpu");
            SceneGpu* state = a.world.ctx().find<SceneGpu>();
            GPUData* gpu = a.world.ctx().find<GPUData>();
            // At the end, Shutdown released it while bgfx was up; anything else would be after bgfx.
            if (gpu && state && !state->released && !a.tearingDown()) destroyGPUData(*gpu);
            a.world.ctx().erase<GPUData>();
            a.world.ctx().erase<SceneGpu>();
        });
    }

    void uninstallSceneGpu(Application& app) { app.removeModule("scene gpu"); }

    bool replaceSceneGpu(Application& app) {
        auto& context = app.world.ctx();
        SceneGpu* state = context.find<SceneGpu>();
        GPUData* gpu = context.find<GPUData>();
        if (!app.hasModule("scene gpu") || !state || !gpu || state->released) return false;
        if (state->framesLeft > 0) return true;   // under way: the build reads the Scene when it happens
        destroyGPUData(*gpu);
        Scene empty;
        *gpu = createTexturesForScene(empty);
        state->framesLeft = state->options.retireFrames;
        return true;
    }

    bool sceneGpuReplacing(const World& world) {
        const SceneGpu* state = world.ctx().find<SceneGpu>();
        return state && state->framesLeft > 0;
    }
}
