#ifndef PROJECTV_GRAPHICS_SCENE_GPU_H
#define PROJECTV_GRAPHICS_SCENE_GPU_H

#include <optional>

#include "core/world.h"
#include "data_structures/gpuData.h"

// The Scene's GPU data as a module: built from world.ctx()'s Scene, kept current each frame, replaced
// when the Scene is replaced, and released before the GPU device goes. What every program used to write by hand
// (createTexturesForScene in Startup, flushSceneUpdates before drawing, destroyGPUData in Shutdown),
// with the part a hand-written version got wrong -- replacing it under a running renderer
// (known-latent-issues #18) -- done the way the scene editor measured to be safe.
//
//     graphics::installSceneGpu(app);            // in Startup, after the Scene and the GPU device are up
//     ... runtime::closeWorld / openWorld replace it themselves ...
//     graphics::replaceSceneGpu(app);            // after replacing the Scene some other way
//
// **Replacing is two-phase.** The old data is destroyed at once and a stand-in -- the data of an empty
// scene, a few kilobytes -- takes its place, so renderers keep drawing (an empty world) and frames keep
// being submitted. The GPU frees a destroyed texture only once the frames that may still use it have
// rendered, so the new data is built only after `retireFrames` frames: building it in the same frame
// kept both resident at once (a 3.2 GB scene asked an 8 GB card for 6.4 GB) and crashed the driver.
// GPUData::generation changes with every build, so a renderer that keeps something of the scene
// across frames (a history, reservoirs) knows to start again.
//
// Plan: docs/plans/application-lifecycle.md (D5, M4).
namespace projv {
    class Application;
}

namespace projv::graphics {
    struct SceneGpuOptions {
        std::optional<VoxelMemory> memory;   // createTexturesForScene's; unset: the default
        int retireFrames = 3;                // frames between releasing the old data and building the new
    };

    // The module "scene gpu": builds the GPUData from world.ctx()'s Scene (an empty one is made if there
    // is none) into world.ctx(), adds "scene gpu" to Render, before "basic renderer" -- it flushes the
    // Scene into the GPUData each frame, and finishes a replacement -- and "scene gpu: release" to
    // Shutdown, before the program's "shutdown", which may shut the GPU device down. Renderers read the GPUData
    // with world.ctx().find each frame; they need not flush it. Call once the GPU device is up. Idempotent.
    void installSceneGpu(Application& app, SceneGpuOptions options = {});
    // Destroys the GPUData (if Shutdown has not already) and takes the module out.
    void uninstallSceneGpu(Application& app);

    // Replaces the GPUData for the Scene as it is now, in two phases (above). Call after replacing the
    // Scene's content wholesale; closeWorld and openWorld call it. A second call while a replacement
    // is under way does nothing: the build reads the Scene when it happens. False when not installed.
    bool replaceSceneGpu(Application& app);
    // Whether a replacement is under way (the stand-in is drawn).
    bool sceneGpuReplacing(const World& world);
}

#endif
