# Rendering

A renderer is **data**: a folder of JSON and fragment shaders. The engine turns it into GPU
objects (`gpu::`) and runs its passes each frame. Every pass is a full-screen quad, and the scene reaches the
shaders as textures they ray-march. Headers: [`graphics/`](../reference/graphics.md). Format:
[renderer folder](../reference/formats/renderer-folder.md).

## From folder to pixels

```text
renderer/                        loadRendererSpecification          constructRendererSpecification
├── render.json   (passes)  ──▶  RendererSpecification       ──▶  ConstructedRenderer
├── resources.json (uniforms,       { Resources,                    { GPU textures, targets,
│    shaders, textures, fbos)         DependencyGraph }               programs, uniforms, passes }
└── shaders/*.frag → *.spv                                                     │
                                                                                │ renderConstructedRenderer
Scene ──createTexturesForScene──▶ GPUData (scene textures) ─────────────────────┤  each frame
                                                                                ▼
                                                                    pass 1 → pass 2 → ... → window
```

```cpp
auto spec = graphics::loadRendererSpecification("renderer/");
renderInstance.addRendererSpecification(1, spec);
auto vs = graphics::loadEngineShader("vs_quad");   // the fullscreen quad: an engine shader
renderInstance.setActiveRenderer(
    graphics::constructRendererSpecification(renderInstance.getRendererSpecification(1), vs));

// each frame
CameraView view;
view.position = eye;
view.forward = direction;
graphics::setCamera(*renderer, view);          // graphics/camera.h; last frame's view is kept for you
graphics::renderConstructedRenderer(renderInstance, renderer, &gpuData);
```

## What one frame does

`renderConstructedRenderer`:

1. Polls GLFW, unless `installPlatform` took that over.
2. Uploads every uniform value set with `setUniformToValue`.
3. Resets the back buffer if the window changed size, and `resizeRenderTargets` to the window.
4. `performRenderPasses`: for each pass in `render.json` order, binds the scene and the pass's
   inputs, sets the per-pass uniforms, and draws the quad into the pass's framebuffer.
5. `endFrame`: the overlays, then `gpu::frame()`.

A program rendering into an ImGui panel rather than the window calls `resizeRenderTargets` and
`performRenderPasses` itself with the panel's size. [`examples/60-scene-editor`](../../examples/60-scene-editor/) does.

## Passes

```json
{ "shaderID": 2, "frameBufferInputIDs": [1], "resourceTexturesIDs": [], "frameBufferOutputID": -1, "multiPass": 0 }
```

| Idea | How it works |
|---|---|
| **Output** | A framebuffer id, or `-1` for the window |
| **Inputs** | Framebuffers' textures first (in each framebuffer's order), then resource textures, bound to sampler slots 0, 1, 2, ... |
| **Size** | The output's size. Targets are `"relative"` (fraction of render resolution) or `"fixed"`. |
| **Feedback** | A pass reading its own output framebuffer gets a **ping-pong** pair automatically |
| **Repeats** | `"multiPass": N` runs the pass N more times. Each copy gets its own `multiPassPassNumber<i>` uniform (`i` = its index in the pass list) holding its repeat number. |
| **Skipping** | `ConstructedPass::enabled = false`: nothing submitted, the target keeps its contents |
| **Profiling** | A pass is a view (`gpu::ViewId`), named after its shader file (`ConstructedPass::name`), with the size it last drew at (`drawnSize`): the dev layer's Frame panel times each one |

## Texture stages

The scene occupies stages 9–15:

```text
stage:  0 1 2 3 4 5 6 7 8 │ 9          10              11         12        13       14         15
        pass inputs (≤ 9) │ voxelBank1 materialPalette looseList  gridInfo  cellMap  voxelBank0 headerData
```

A tenth input lands on stage 9 and replaces the scene texture there; the pass keeps its own input. That is fine
for a shader that does not read the scene. When the renderer is built, each pass over nine inputs has its shader's
samplers checked: a scene sampler it reads on a displaced stage is logged as an error.

## Engine-owned uniforms

Declare them in the shader; not listed in `resources.json`:

| Uniform | Value |
|---|---|
| `passTargetRes` | `(w, h, 1/w, 1/h)` of this pass's target. Use it, not a renderer-wide `windowRes`, for per-pixel maths. |
| `passInputRes[8]` | The same for each bound input, by sampler slot |
| `paletteDims` | The palette's size (used by `pjv_scene.sc`) |
| `pjvMotionSets[48]`, `pjvAnimTime` | The animation table and time (`GPUData::animation`) |

Your own uniforms are `vec4`/`mat3`/`mat4` in `resources.json`, set with `setUniformToValue`
(`float`/`vec2`/`vec3` are widened to `vec4`). The camera is not one of them: it is the engine's
(`graphics::setCamera`), uploaded before every pass with the view this renderer last drew from as the
previous frame, and read in a shader through `pjv_camera.sc`.

## Inside a shader

```glsl
layout(location = 4) in vec2 v_texcoord0;      // from the fullscreen quad
layout(location = 0) out vec4 pjv_FragColor;   // the pass's output

#include <pjv_compat.glsl>
#include <pjv_scene.sc>
#include <pjv_camera.sc>            // the engine camera

void main() {
    PjvRay ray;
    ray.origin    = pjvViewRayOrigin(v_texcoord0, passTargetRes.xy);
    ray.direction = pjvViewRayDirection(v_texcoord0, passTargetRes.xy);

    PjvSceneIntersectData hit = pjvRaySceneIntersect(ray, pjvPrimaryQuery(100u)).hit;
    pjv_FragColor = vec4(pjvFetchVoxelColorFromHit(hit), 1.0);
}
```

Shaders are GLSL 4.50 compiled to SPIR-V by `projv_glslc`; what a shader declares and how:
[Shader library → The dialect](../reference/shader-library.md#the-dialect).


Entry points, query options and materials: [Shader library](../reference/shader-library.md).

!!! warning "One march call site per shader"
    A second inlined `pjvRaySceneIntersect` (or `pjvRaySceneIntersectFrom`) call site roughly halved the
    speed of every mode of a renderer that had one. Branch inside one call instead.

## The scene on the GPU

`GPUData` ([`data_structures/gpuData.h`](../../include/data_structures/gpuData.h)):

| Texture | Holds |
|---|---|
| `voxelBank0`, `voxelBank1` | The voxel pool: bank 0 every blob's voxels (its [tile table](../reference/formats/tile-table.md)) and envelope, bank 1 their material bytes, sixteen to a texel. `RGBA32U` texture arrays of 256 MB pages, one `PagedAllocator` each. Two because one texture stops short of 4 GB; by kind so no fetch chooses a bank. Its size: the next section. |
| `materialPalette` | Every component's palette, one entry per texel; a chunk's header names its offset |
| `headerData` | One `GPUChunkHeader` row per chunk: placement, ranges, LOD, content box |
| `gridInfo`, `cellMap` | Grids and their cell → chunk maps |
| `looseList` | The loose chunks and the BVH over them |

Keeping it current: [Editing → Getting it to the GPU](editing.md#getting-it-to-the-gpu).

### The voxel pool's size

| | |
|---|---|
| Budget | `VoxelMemory::budgetBytes` (`setVoxelMemory`); unset, 85% of what the pool holds plus the GPU memory the backend reports free (`gpuMemoryMax - gpuMemoryUsed`; 512 MB until a frame has been drawn); at most 6 GB on copied banks |
| First build | Each bank 4× what its kind holds (the two at least 256 MB, shared by what they hold), within the budget. Blobs are prepared (coarsened, sealed) on every core |
| Streamed first build | With `VoxelMemory::uploadBytesPerFrame`: banks sized from the stored tables, nothing uploaded; each flush uploads that many bytes, nearest `setVoxelStreamingFocus` first. A chunk draws once its blob is in |
| Sparse banks | Where the GPU has sparse residency (Vulkan, `gpu::caps().sparseTextures`): each bank is made once at its largest and given memory a 256 MB page at a time, as it fills, within the budget for both together; a page empty for 60 flushes gives its memory back. Nothing is copied, either bank can hold the whole budget, and the rows below on growth do not apply. `PROJV_POOL_SPARSE=0` (or `PROJV_VK_SPARSE=0`) turns it off ([vulkan-backend](../plans/vulkan-backend.md) V4) |
| Full | The full bank grows by GPU copy: ranges keep their indices, nothing is repacked, and that flush uploads nothing more. At most 3 GB a bank and the budget in all; past that, or without a copy, every blob is packed again |
| Growing near the limit | The copy holds the old bank and the new one for a frame. A bank doubles while that fits in the budget, grows by less where only less does, and by a quarter past half of it; never past what the GPU reports free, less 512 MB (`graphics/voxel_pool_sizing.h`, `bankGrowth`). With no room on the GPU the bank stays as it is (logged once) and the blobs that do not fit wait, drawing what they had |
| Testing | `PROJV_VOXEL_UPLOAD_MB=n` streams any program's first build; `PROJV_POOL_TEST_PAGE_TEXELS=n` offers n texels a page, so small scenes grow banks; `PROJV_POOL_SKIP_PAGES=n` leaves each bank's first n pages empty |
| What it holds | No fixed split: each bank has the pages its kind needs. A solid brick of mixed slots that no ray reaches is uploaded as one slot (`GPUData::sealBuried`; `PROJV_SEAL_BURIED=0` turns it off) |

Plan: [scene-optimization](../plans/scene-optimization.md).

## The renderers in the repository

| Where | What |
|---|---|
| [`graphics/basic_renderer.h`](../../include/graphics/basic_renderer.h) | The engine's: one pass, the voxel's colour under a sun and sky; no folder ([Draw a scene](../guides/draw-a-scene.md)) |
| [`examples/00-hello-voxel/renderer`](../../examples/00-hello-voxel/renderer/) | The same, as a folder to start your own from |
| [`examples/10-scene-previewer`](../../examples/10-scene-previewer/) | Albedo only: shows what is in a scene |
| [`examples/30-renderers`](../../examples/30-renderers/) | Renderers over one scene: a path-traced reference, fast direct light, half-resolution reconstruction, ReSTIR PT, and the demos' voxel renderer |
| [`examples/40-advanced-renderer`](../../examples/40-advanced-renderer/) | Fourteen passes: probe GI, animation, transparency, refraction |

Writing one: [Write a renderer](../guides/write-a-renderer.md).
