# Draw a scene

See a scene without writing a renderer: the engine's basic renderer. Header:
[`graphics/basic_renderer.h`](../../include/graphics/basic_renderer.h). Concepts:
[Rendering](../concepts/rendering.md).

One primary ray a pixel, the voxel's colour under a sun and a sky, straight to the window. No shadows,
AO or anti-aliasing. Its shader is compiled into the library
([`shaders/engine/basic.frag`](../../shaders/engine/basic.frag)), so there is no folder to stage and no
shader to compile. The feature examples draw with it.

```text
 Startup                                  every frame, Render
 ─────────                                ──────────────────────────────────────────────
 installSceneGpu      ──▶ "scene gpu" system:       flushSceneUpdates(Scene, GPUData)
 installBasicRenderer ──▶ "basic renderer" system:  draw from CameraView        (all world.ctx())
```

## Install

```cpp
#include "graphics/basic_renderer.h"

void startup(Application& app) {
    auto& window = app.world.ctx().emplace<graphics::RenderInstance>();
    window.initialize(1280, 720, "My App");
    graphics::installPlatform(app, window);

    auto& scene = app.world.ctx().emplace<Scene>(utils::loadComposeFromDisk("scene"));
    graphics::installSceneGpu(app);      // the Scene's GPU data: built, kept current, released at the end
    graphics::installBasicRenderer(app, window);
}
```

- **After `initialize`**: it creates GPU objects, so the device must be up.
- **It emplaces a `CameraView`** (if there is none) and a `graphics::BasicRenderer`, and makes the
  renderer the active one.
- **The Scene's changes are uploaded for you** each frame, by the scene gpu module
  ([`graphics/scene_gpu.h`](../reference/graphics.md#graphicsscene_gpuh)), which also replaces the GPU data
  when a world closes or opens. Do not also call `flushSceneUpdates`. Without the module, the basic
  renderer flushes a `GPUData` you made yourself.

## Point the camera

```cpp
void camera(Application& app) {
    auto& view = app.world.ctx().get<CameraView>();
    view.position = eye;
    view.forward = direction;            // need not be unit length
}

app.addSystem(Stage::Update, "camera", camera);
```

Set it in Update, or in Render ordered `{.before = "basic renderer"}`. A Render system that has to run
after the frame is drawn (timings, a screenshot) orders itself `{.after = "basic renderer"}`.

## The look

| `BasicRendererOptions` | Default | |
|---|---|---|
| `sunDirection` | `(0.35, 0.85, 0.4)` | Toward the sun; normalised when drawn |
| `sunColour` | `0.75` grey | Linear |
| `ambientAbove`, `ambientBelow` | `0.4`, `0.2` grey | Linear light on a face turned up, down; mixed by the normal |
| `skyAbove`, `skyBelow` | `(0.42, 0.55, 0.72)`, `(0.10, 0.11, 0.14)` | sRGB, as picked; mixed by the ray's height, squared |
| `smoothNormals` | off | Shade by the voxels' smoothed normal rather than each face's |
| `transparency` | off | See through transparent voxels: a body dims and colours what is behind it by its albedo and `transmission`, its surface reflects the sky (Fresnel). A second shader, built when first asked for |
| `renderScale` | `1` | Below 1 (`0.5`: a quarter of the rays), trace at that scale and rebuild the window voxel by voxel. Read when the renderer is built; not with `transparency` |
| `refraction`, `transparentDistance` | on, `24` | With `transparency`: one bend at the surface; the farthest a ray goes through a body |

```cpp
graphics::installBasicRenderer(app, window, {.sunDirection = {-0.3f, 0.6f, 0.2f}});
// A crosshair is UI: a document over the frame (examples/shared/ui/crosshair.rml).
ui::user::open(app, "crosshair", "shared_ui/crosshair.rml");
app.world.ctx().get<graphics::BasicRenderer>().options.sunColour = {1.0f, 0.8f, 0.6f};   // any time
```

## By hand

Without the system, for a program that owns its frame:

```cpp
auto renderer = graphics::createBasicRenderer();                     // once; nullptr if unavailable
graphics::flushSceneUpdates(scene, gpu);                              // each frame
graphics::drawBasicRenderer(window, renderer, gpu, view, options);   // submits the frame
```

## Outgrowing it

The same renderer as a folder you can change is
[`examples/00-hello-voxel/renderer`](../../examples/00-hello-voxel/renderer/), loaded step by step in
[Your first app](../getting-started/first-app.md). From there: [Write a renderer](write-a-renderer.md).
