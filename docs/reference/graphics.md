# graphics

The window and input (GLFW), the GPU, renderer descriptions, uploading the scene, and drawing.
Namespace `projv::graphics`; `Input`, `Key` and `MouseButton` are in `projv`.

| Belongs in graphics? | |
|---|---|
| ✅ `graphics::renderConstructedRenderer()`, `graphics::createTexturesForScene()` | Rendering, GPU upload |
| ❌ `graphics::loadComposeFromDisk()` | `utils/` |

Explained in: [Rendering](../concepts/rendering.md), [Editing → Getting it to the GPU](../concepts/editing.md#getting-it-to-the-gpu).
Formats: [renderer folder](formats/renderer-folder.md).

## `graphics/gpu/gpu.h`

[`include/graphics/gpu/gpu.h`](../../include/graphics/gpu/gpu.h): the GPU as the framework and
programs see it. One backend implements it: ProjectV's own, on Vulkan (`src/graphics/gpu/`;
[vulkan-backend](../plans/vulkan-backend.md)). Only the backend names Vulkan.

Shaders are GLSL 4.50 with the engine's [`pjv_compat.glsl`](shader-library.md), compiled by `projv_glslc`
(`tools/glslc/`, on glslang) to `<name>.spv` beside the source; `graphics::loadShader` reads the path it
is given, and the backend reads each shader's interface from its SPIR-V (SPIRV-Reflect). Validation is on unless
`PROJV_VK_VALIDATION=0` (`1`, or `sync` for synchronization checks too; the default is
`PROJV_VK_VALIDATION_DEFAULT`, off in `release`); `PROJV_VK_DEVICE` picks the GPU by index or part of
its name (`Intel`, `llvmpipe`), else the first discrete one; `PROJV_VK_SPARSE=0` turns sparse textures off.

| Name | What |
|---|---|
| `gpu::Texture`, `Target`, `Shader`, `Program`, `Uniform`, `StorageBuffer`, `RayBoxes`, `RayScene` | Handles: values, invalid when default-made (`{}`); `.valid()`, `gpu::isValid(h)` |
| `gpu::Format`, `bytesPerTexel`, `formatName` | Texture formats |
| `createTexture(TextureDesc, initial)`, `updateTexture`, `copyTexture`, `setName` | Textures; `TextureFlags` say what one is for (`RenderTarget`, `ReadBack`, `CopyDst`, `Sparse`, `Storage`) and how it samples (`SamplePoint`, `SampleClamp`). A destroyed texture lasts until the frame is submitted: what the frame recorded with it still happens |
| `readback(texture)` → `Pending<Image>` | Layer 0 of a `ReadBack` texture as it is after this frame's views, handed back a frame or two later; nothing waits for it. `ready()`, `failed()`, `get()` (the `Image`: size, format, texels row 0 first), on the thread that calls `frame()` |
| `commitLayers(texture, first, count, resident)` | Give a `Sparse` array's layers memory, or take it back (a frame later); false when the GPU has none. Where `caps().sparseTextures` |
| `createTarget(textures)`, `targetTexture` | Colour attachments drawn into together; an invalid target is the window |
| `createShader(bytes)`, `createProgram`, `createComputeProgram`, `shaderUniforms` | Compiled shaders (`projv_compile_shaders`); a compute program from one compute shader |
| `createUniform(name, type, count)`, `setUniform`, `uniformInfo` | Uniforms and samplers by name; a set value holds for every later draw |
| `setView(view, target, size)`, `setViewName`, `setViewClear`, `touch` | A pass: a `ViewId` (0..255, run in order) |
| `setTexture(stage, sampler, texture)`, `drawFullscreen(view, program, blend)` | Bind, then draw the quad over the view |
| `setImage(slot, texture)`, `dispatch(view, program, x, y, z)`, `formatStorable(format)` | A compute program's storage images (`Storage` textures), then its workgroups, run in the view before its draws, ordered after what came before |
| `COMPUTE_BEFORE`, `COMPUTE_AFTER`, `groupSize(program)`, `readback(buffer, offset, bytes)` → `Pending<std::vector<uint8_t>>` | Compute outside drawing ([plan](../plans/gpu-compute.md)): two views past the 256 that take only dispatches, run before every view and after every view; a compute program's workgroup, read from its SPIR-V; a storage buffer's bytes as they are after the views, a frame or two later |
| `StorageBuffer`, `createStorageBuffer(bytes)`, `updateStorageBuffer(buffer, offset, data)`, `storageBufferSize`, `setStorageBuffer(slot, buffer)`, `dispatchIndirect(view, program, args, offset)` | Memory compute programs read and write (zeroed when made; written at the frame's start), and a dispatch whose group counts a buffer holds |
| `createRayBoxes(boxes, groups)`, `createRayBoxes(source, count)`, `refreshRayBoxes(boxes)`, `createRayScene()`, `updateRayScene(scene, instances)`, `setRayScene(scene)`, `RayBox`, `RayInstance` | Acceleration structures for `GL_EXT_ray_query` ([plan](../plans/ray-queries.md)), only where `caps().rayQuery` (a device with ray queries; `PROJV_RAY_QUERY=0` turns them off). Bottom levels of boxes (in geometries of `groups` boxes, when given), a top level of their instances, built on the GPU at the start of the frame that made or changed them, the bottom levels compacted a frame or two later (one of boxes a compute job writes in a storage buffer, `createRayBoxes(source, count)`, is built instead after the frame's compute jobs before the views, the frame it is made and each frame `refreshRayBoxes` asks, never compacted); a draw or dispatch reading one with none set is not run. With `caps().rayQuery`, `flushSceneUpdates` builds the scene's (`GPUData::rayScene`) while a program reads one (`rayScenesRead()`), and every pass is given it |
| `caps()` | Renderer name, shader profile (`spirv`), limits, what works |
| `frameStats()`, `setProfiling(bool)` | CPU and GPU times (per pass while profiling; `uploadGpuMs`, the texture uploads before them), memory, counts (`draws`, `computes`, `barriers`, `uploadBytes`) |
| `requestScreenshot(path)` | The window's next frame as `path.tga` (Vulkan: written off the main thread; `shutdownDevice` waits for it) |
| `initDevice`, `shutdownDevice`, `resetBackBuffer`, `frame()` | The device: `RenderInstance` calls these |

## `graphics/render_instance.h`

[`include/graphics/render_instance.h`](../../include/graphics/render_instance.h): the window,
the GPU device, and the active renderer.

| Name | What |
|---|---|
| `RenderInstance::initialize(w, h, name)` | Open the window, start the GPU device |
| `RenderInstance::initializeHeadless(w, h)` | Start the GPU device with no window: draw into targets of your own (`setFrameOutput`) and read them back (`tests/gpu/`) |
| `shutdown()`, `isRunning()` | Stop the device and GLFW, once (nothing before `initialize` or the second time). The platform module calls it at the application's end; a program without it calls it in its `"shutdown"` |
| `getWindowResolution()` | |
| `addRendererSpecification(id, spec)`, `getRendererSpecification(id)`, `removeRendererSpecification(id)` | Keep renderer descriptions by id |
| `setActiveRenderer(constructed)`, `getActiveRenderer()` | The one `ConstructedRenderer` in use |
| `window`, `shouldClose`, `pollEventsInRender` | The GLFW window; close flag; whether rendering polls events |
| `resizable` | Set before `initialize`; false asks for exactly the size given (a tiling window manager floats it), for captures and benchmarks |
| `vsync`, `setVsync(bool)` | Whether the back buffer waits for vsync, used at `initialize` and every resize (default off); `setVsync` changes it and resets now. Frame generation needs vsync |
| `addOverlay(order, fn)` → id, `removeOverlay(id)`, `drawOverlays(size)` | Drawn over the frame after the renderer's passes (the UI's layers); ascending `order` |
| `wantFrameTexture(bool)`, `frameRedirected()`, `frameTexture()`, `markFrameConsumed()` | The frame as a texture (ui.md D18): while wanted, passes that write the window write an engine RGBA8 texture instead; a reader writes the window from it and says so, else `endFrame` copies it (`FRAME_COPY_VIEW`, 63). The user layer asks while a document is shown |
| `setFrameOutput(target, mirror)`, `clearFrameOutput()` | An external output ([xr](xr.md)): while set, the passes that write the window write `target` (a headset eye's image) and `endFrame` copies `mirror` to the window. Takes precedence over the frame texture; whoever sets it clears it after `endFrame` |
| `gpuVendorId`, `gpuDeviceId` | The GPU `initialize` asks for (default 0: the backend chooses); `xr::prepareXr` sets the headset's |
| `windowTarget(size)`, `finishFrame(size)`, `releaseFrameTexture()` | Its plumbing: the framebuffer a window pass writes (`performRenderPasses`), the copy (`endFrame`), freeing it before the device goes (the UI's shutdown) |

## `graphics/input.h`

[`include/graphics/input.h`](../../include/graphics/input.h): keyboard and mouse as a resource.

| Name | What |
|---|---|
| `Input` | `down` / `pressed` / `released` for `Key` and `MouseButton`; `cursor`, `cursorDelta`, `scroll`, `cursorCaptured`; `text` (this frame's typed code points); `wantCaptureKeyboard`/`Mouse` (a UI layer took it: [ui](ui.md)) |
| `Key`, `MouseButton` | Engine key names, mapped from GLFW once |
| `installPlatform(app, renderInstance)` | PreUpdate system: poll, fill `Input`, send `CloseRequested` / `WindowResized`. Headless (no window): an `Input` that never changes |
| `uninstallPlatform(app)` | Its system, `Input` and callbacks out (the chained ones put back); events polled in the render again. At the application's end (`tearingDown()`), after the modules installed later have released their GPU objects, it stops the GPU device and GLFW (`RenderInstance::shutdown`) |
| `setCursorCaptured(app, renderInstance, bool)` | Mouse-look on/off |

## `graphics/disk_io.h`

[`include/graphics/disk_io.h`](../../include/graphics/disk_io.h): reading renderer folders and shaders.

| Name | What |
|---|---|
| `loadRendererSpecification(folder)` | `render.json` + `resources.json` → `RendererSpecification` |
| `loadShader(path)` | A compiled `.spv`, the path as given → `gpu::Shader` |
| `loadUniformTypes`, `loadShaders`, `loadTextures`, `loadFrameBuffers`, `loadRenderPasses` | The parts, from parsed JSON |
| `validateFrameBufferAttachmentSizes` | Throws if one framebuffer's attachments disagree on size |
| `readFile(path)` | |

## `graphics/camera.h`

[`include/graphics/camera.h`](../../include/graphics/camera.h): the engine's camera model on the CPU,
the same arithmetic as [`pjv_camera.sc`](shader-library.md) on the GPU.

| Name | What |
|---|---|
| `setCamera(renderer, CameraView)` | What the renderer draws from next. The driver uploads it, and what that renderer last drew from as the previous frame, before every pass |
| `cameraBasis(forward)` | `{forward, right, up}`: no roll; world up +y, or +z within 0.999 of vertical |
| `cameraRayOrigin`, `cameraRayDirection(camera, uv, resolution)` | The ray through a pixel (uv top-left origin); orthographic rays start on the plane `orthographicBackoff` behind the camera |
| `cameraWorldToUV(camera, point, resolution, &inFront)` | Where a point lands: the ray's inverse |
| `cameraUniformValues(camera, previous)` | The `CAMERA_UNIFORM_COUNT` (12) `pjvCamera*`/`pjvPrevCamera*` uniforms' values, in order; `pjvCameraLens.w` is `tan(fov / 2)`, in double precision. With `CameraView::up`, `frustum` and `foveation` (a headset eye) also the roll, the off-centre frustum and the foveation, this frame's and the last |

```cpp
projv::CameraView view;
view.position = eye;
view.forward = direction;           // need not be unit length
graphics::setCamera(*renderer, view);
```

## `graphics/scene_gpu.h`

[`include/graphics/scene_gpu.h`](../../include/graphics/scene_gpu.h): the Scene's GPU data as a
module. Built from `world.ctx()`'s `Scene`, flushed each frame, replaced when the Scene is, destroyed
before the GPU device goes -- what programs wrote by hand. Plan: [application lifecycle](../plans/application-lifecycle.md) (D5).

| Name | What |
|---|---|
| `installSceneGpu(app, options)` | The module `"scene gpu"`: builds the `GPUData` into `world.ctx()` (a `Scene` too, if there is none), adds the Render system `"scene gpu"` (before `"basic renderer"`: the flush, and a replacement's end) and the Shutdown system `"scene gpu: release"` (before `"shutdown"`). Call once the device is up |
| `uninstallSceneGpu(app)` | Destroys the `GPUData` (unless Shutdown did) and takes the module out |
| `replaceSceneGpu(app)` | Two phases: the old data destroyed now and an empty scene's put in its place, the new built `retireFrames` frames later, when the GPU has freed the old. `closeWorld` and `openWorld` call it. False when not installed |
| `sceneGpuReplacing(world)` | Whether the stand-in is being drawn |
| `SceneGpuOptions` | `memory` (`createTexturesForScene`'s `VoxelMemory`), `retireFrames` (3) |
| `GPUData::generation` | Which build: new for every `createTexturesForScene`. A renderer with a history starts it again when it changes |

```cpp
graphics::installSceneGpu(app);              // in Startup, after the window
graphics::installBasicRenderer(app, window); // draws it; the module flushes it
runtime::openWorld(app, "worlds/b");         // the GPU data follows, a few frames later
```

## `graphics/compute.h`

[`include/graphics/compute.h`](../../include/graphics/compute.h): GPU work in code, outside a renderer folder
([plan](../plans/gpu-compute.md)). A renderer's own GPU work, which should travel with it, is a compute pass in its
folder instead.

| Name | What |
|---|---|
| `ComputeJob(spvPath)` | A compute shader, loaded through `loadShader` (its RT variant where the device has ray queries); move-only, freed with it |
| `ComputeJob(shader)` | From a compute shader already loaded (`loadEngineShader`: the engine's own); takes it |
| `buffer(slot, b)`, `image(slot, t)`, `texture(stage, t)`, `uniform(name, value)`, `scene(gpuData)` | What it reads and writes, kept from run to run until changed; `scene` binds the scene's data (stages 9-15, the ray scene) for a shader that includes `pjv_scene.sc` |
| `run(invocations, when)`, `runGroups(groups, when)`, `runIndirect(args, offset, when)` | Queues it this frame, `ComputeWhen::BeforeViews` (default) or `AfterViews`; `run` rounds up to the shader's workgroup (`groupSize()`) |

```cpp
graphics::ComputeJob step("shaders/step.spv");   // #define PJV_GROUP_SIZE_X 64 in the shader
step.buffer(0, particles).uniform("stepParams", {dt, float(count), 0, 0});
step.run({count, 1, 1});                          // each frame
auto read = gpu::readback(particles, 0, 16);      // read.ready() a frame or two later
```

## `graphics/gpu_voxels.h`

[`include/graphics/gpu_voxels.h`](../../include/graphics/gpu_voxels.h): a chunk whose voxels a compute job writes on
the GPU, with no CPU edit and no upload ([plan](../plans/gpu-compute.md), G5; example:
[35-gpu-compute](../../examples/35-gpu-compute/)).

| Name | What |
|---|---|
| `makeGpuVoxels(scene, chunk, bricks, materials, filled)` → `GpuVoxels` | Gives the chunk (a blob of its own) a dense table of `bricks` (whole blocks: every brick a leaf, the budget reserved up front) and `leaves`, a storage buffer of them, one `uvec4` a brick (`pjv_gpu_voxels.sc`). Before the scene's upload |
| `publishGpuVoxels(gpuData, voxels, when)` | Copies `leaves` into the voxel pool on the GPU, after the jobs run `when`; false until the table is in the pool at full detail |
| `destroy(voxels)` | Frees the buffer |

What the CPU holds of the chunk is its first shape: physics and saves see that.

## `graphics/gpu_tiles.h`

[`include/graphics/gpu_tiles.h`](../../include/graphics/gpu_tiles.h): a chunk's tile table on the GPU, re-encoded
there into the bytes the CPU gives for the same voxels ([plan](../plans/gpu-compute.md), E1, G8-G10). Tables use the
cube's layout (`utils::tileCubeLayout`). The encoder is six compute passes, the engine's own shaders
(`shaders/engine/tile_*.comp`, `tile_encode.sc`): a block's masks and counts, a region's, a scan placing each
region's run, the bytes cleared, then a block's and a region's entries, leaves and bytes written.

| Name | What |
|---|---|
| `createGpuTileTable(table, resolution, leafCapacity, byteCapacity)` → `GpuTileTable` | `table` over the cube of `resolution` (64 to 1024), uploaded into storage buffers (`table`, `bytes`) with room for that many leaves and material bytes |
| `GpuTileEncoder(resolution, maxEditedBlocks)` | The passes, their working buffer, and room for that many edited blocks' cells (4 kB each) |
| `setEditedBlocks(blocks)` | The blocks (16^3, with their cells: 0 empty, slot + 1) the next encodes take from these cells rather than the source |
| `encode(from, to, when)` | Queues `to` = `from` re-encoded, every block from its voxels (canonical, as the CPU's encoder makes it) |
| `readSizes()`, `sizes(bytes)` → `GpuTileSizes` | The leaves and bytes the last encode wrote, and whether either passed `to`'s capacity, read back |

`projv_gpu_tile_encode` (`ctest --preset gpu`) checks it against `tileTableOverCube` and `editTileBlocks`, every
byte. A 1024^3 cube with 1.9 million leaves, a third of them of mixed materials, encodes in 3.1 ms (RTX 3070).

## `graphics/gpu_edit.h`

[`include/graphics/gpu_edit.h`](../../include/graphics/gpu_edit.h): a chunk whose voxels compute jobs edit on the
GPU as the CPU edits them -- anywhere in its cube, a material a voxel, re-encoded compactly
([plan](../plans/gpu-compute.md), E2-E4, G11-G17). A frame's edits are stages, applied in the order queued; the jobs
include `pjv_gpu_edit.sc`. **Write-back is a stage's**: the chunk keeps a *shown* table (every stage: the pool's) and
a *kept* one (the written-back stages and the CPU's edits), read back into the blob a frame or more behind, so
physics and saves see exactly those edits. The two are one until stages of both kinds have run: a chunk only
written back (a brush) or only shown (an animation) keeps one table and runs each stage once. **Room grows**: an encode that would not fit
its table leaves the table as it was and holds its edits (staged, encoded again with the next frame's); the tables
grow to twice what they are expected to hold (the sizes read back, and how fast they have grown since), re-encoded
on the GPU, past three quarters of their room, never past what one voxel-pool page can place (three quarters of a page
for the geometry and for the bytes: past that an encode that does not fit stays held, and a warning says so). An edit is a few frames late at worst, never lost -- unless the frames
held fill `cellBlocks`, which `status()` reports -- and a chunk no stage touches keeps no spare room. The pool never sends a GPU-edited blob's voxels
from the CPU: the chunk copies its table into whatever range the pool gives it, after any move. **`release`** ends
it, so a program editing a large world makes chunks GPU-edited as its edits reach them and releases them after.

| Name | What |
|---|---|
| `GpuEditable(scene, chunk, settings)` | Makes the chunk (64^3 to 1024^3; a blob it shares forked first, as a CPU edit forks it) GPU-edited: its tables over the cube in storage buffers, the blob padded to their room so its pool range holds them; the blob's `gpuEdited` set (its loose-BVH box the cube, never coarsened or sealed, its pool range filled by this object only; while a program reads the ray scene, its bottom level written by this object too, a box a 16^3 block of the shown table, so RT-core queries see what is shown). `GpuEditSettings`: room past the chunk's own to start with, cells blocks a frame, voxel edits, edit maps, candidates |
| `release(scene)` | Once `settled()`: the blob trimmed to the kept table and uploaded again (what was shown and not written back is gone), `gpuEdited` cleared, the GPU's state freed. False, and nothing done, before |
| `leafCapacity()`, `byteCapacity()` | The room each of the four tables holds now |
| `editBlocks(classify, candidates, cells, writeBack)`, `editBlocks(classify, boxOrigin, boxSize, cells, writeBack)` | A block stage: `classify` an invocation a candidate block (a list, or a box) names each `Clear`, `Solid(slot)`, `FillEmpty(slot)` (its empty voxels filled, as `TileBlockOp::FillEmpty`) or `Cells`; `cells` (a workgroup tiling 16^3) then edits the Cells blocks' voxels. Written back, its jobs run on both tables, so they must do nothing but edit |
| `editVoxels(job, invocations, writeBack)` | A voxel stage: `job` (run once) appends voxel edits; on a voxel the largest (key, value) wins |
| `applyEdits(edits)` | The CPU's edits (`TileEdit`s, in order), a voxel stage written back. The scene's own edits (`queueVoxelAdd`, `updateScene`) reach it too: `updateScene` leaves them on the blob (`gpuPendingEdits`) and `finish` applies them after the frame's stages; edits outside the cube are dropped |
| `finish(scene, gpuData)` | The frame's end, after the scene's flush: the touched tables re-encoded, the shown one copied into the pool (before the views), the kept one read back into the blob when the last read has landed, room grown. False until the chunk's range is in the pool |
| `table()`, `keptTable()`, `status()`, `keptStatus()`, `split()`, `settled()`, `writeBacks()`, `grown()` | The tables now; their last encodes' sizes and whether a stage ran out of room, read back; whether every encode has been read |

`projv_gpu_edit` (`ctest --preset gpu`): three frames of block, voxel and CPU stages, written back and not; both
tables, and then the blob, every byte equal to `editTileBlocks` / `applyTileEdits` on the CPU; and a chunk grown
from empty. Not yet: the ray scene's boxes come from the blob, a frame or more behind, so RT-core queries see
written-back edits late and the rest never.

## `graphics/basic_renderer.h`

[`include/graphics/basic_renderer.h`](../../include/graphics/basic_renderer.h): the engine's basic
renderer, a way to see a scene without writing one. One ray a pixel, the voxel's colour under a sun and
sky; its shader is embedded (`basic`, below). Guide: [Draw a scene](../guides/draw-a-scene.md).

| Name | What |
|---|---|
| `installBasicRenderer(app, renderInstance, options)` | Creates it, makes it active, emplaces `BasicRenderer` and a `CameraView`, and adds the Render system `"basic renderer"`: flush the `Scene` into the `GPUData` (unless [`scene gpu`](#graphicsscene_gpuh) is installed: it flushes), draw from the `CameraView` (all `world.ctx()`) |
| `uninstallBasicRenderer(app)` | Its system and `BasicRenderer` out, and the active renderer cleared when it is still this one; the `CameraView` stays |
| `BasicRendererOptions` | The look: `sunDirection`, `sunColour`, `ambientAbove`/`Below`, `skyAbove`/`Below` (sRGB), `smoothNormals` (off: each face's own normal; on: the voxels' smoothed, `pjvSmoothVoxelNormal`), `normalFalloff` (how sharp the smoothed normal keeps edges and peaks: a voxel at distance d weighs exp(-falloff d^2); 0.35), `specular` (off; on: a material's glossiness reflects the sun as a GGX highlight and the sky by Fresnel at its IOR, metallic tinted by its albedo), `transparency` (off; on: the ray goes on through a see-through body to the first solid voxel, dimmed and coloured by the body's albedo and `transmission`, its surface reflecting the sky by Fresnel; a second shader, `basic_transparent`, built when first asked for), `refraction` (with it: one bend at the surface, by the IOR), `transparentDistance` (the farthest through a body, 24), `renderScale` (1; below it a G-buffer at that scale and the window rebuilt from it voxel by voxel; read when the renderer is built, and not with `transparency`). No crosshair: that is UI ([ui](ui.md#uiuserh)) |
| `BasicRenderer` | The `world.ctx()` resource: `renderer`, `options` (change any time), `transparent` (the see-through one, once asked for) |
| `createBasicRenderer(transparency = false, renderScale = 1)` | → `std::shared_ptr<ConstructedRenderer>`, or nullptr (logged); the device must be up |
| `drawBasicRenderer(renderInstance, renderer, gpu, view, options)` | One frame, submitted; uploads nothing |
| `setBasicRendererUniforms(renderer, options)` | Just the look's uniforms, for a program that drives the renderer itself (a headset's eyes: [xr](xr.md)) |

```cpp
graphics::installBasicRenderer(app, window);
app.world.ctx().get<CameraView>() = view;   // each frame
```

## `graphics/engine_shaders.h`

[`include/graphics/engine_shaders.h`](../../include/graphics/engine_shaders.h): the engine's own
shaders ([`shaders/engine/`](../../shaders/engine/basic.frag)), compiled into the library as SPIR-V.
Nothing is staged or read from disk.

| Name | What |
|---|---|
| `loadEngineShader(name)` | → `gpu::Shader` for the running device; invalid (logged) if absent |
| `engineShader(name)`, `engineShader(name, profile)` | The bytes; empty if absent |

| Shader | What |
|---|---|
| `vs_quad` | The fullscreen quad every pass draws: the vertex shader for `constructRendererSpecification` |
| `basic` | The basic renderer's fragment shader ([`basic_renderer.h`](#graphicsbasic_rendererh)) |

```cpp
auto renderer = graphics::constructRendererSpecification(spec, graphics::loadEngineShader("vs_quad"));
```

One profile, `spirv`: `projv_glslc --header` compiles each into the library.

## `graphics/manage_resources.h`

[`include/graphics/manage_resources.h`](../../include/graphics/manage_resources.h): turning a
description into GPU objects, and keeping render targets sized.

| Name | What |
|---|---|
| `constructRendererSpecification(spec, vertexShader)` | → `std::shared_ptr<ConstructedRenderer>` |
| `resizeRenderTargets(textures, framebuffers, w, h)` | Bring relative targets to `scale × (w, h)`; true if any changed (drop history) |
| `resolveTargetSize(textures, framebuffers, fboID, backBufferSize)` | The size a pass writing `fboID` draws at |
| `scaleReducedTargets(textures, factor)` | Every relative target below the output's size (declared scale under 1) scaled by `factor`, the output-sized ones left: a headset eye's image sharp, the light under it cheap. At the next resize; passes must size what they read from `passTargetRes`/`passInputRes` |
| `constructTextures`, `constructFramebuffers`, `constructUniforms`, `constructShaders`, `constructRenderPasses`, `createShaderProgram`, `getTextureAttachments` | The steps |

## `graphics/perform_renderer.h`

[`include/graphics/perform_renderer.h`](../../include/graphics/perform_renderer.h): running a
renderer for one frame.

| Name | What |
|---|---|
| `renderConstructedRenderer(renderInstance, renderer, &gpuData)` | Poll, upload uniforms, size targets to the window (times the renderer's `renderScale`), run the passes, `endFrame` |
| `renderTargetSize(window, renderScale)` | What window-relative targets are made at: `window * renderScale`, rounded, at least 1x1 |
| `setPassEnabled(renderer, name, enabled)` | Skip passes by name (the shader file's stem, `"dof"`) or run them again; returns how many it named |
| `endFrame(renderInstance, backBufferSize)` | Draw the overlays, copy an unconsumed frame texture to the window, then `gpu::frame()`: what a program that submits its own passes ends with |
| `performRenderPasses(renderToPrimary, renderer, renderInstance, w, h, view, proj, &gpuData)` | The passes alone: for drawing into a panel |
| `updateUniforms(handles, values)` | Upload uniform values |

## `graphics/gpu_interface.h`

[`include/graphics/gpu_interface.h`](../../include/graphics/gpu_interface.h): the scene's GPU
mirror, and setting uniforms and textures.

| Name | What |
|---|---|
| `createTexturesForScene(scene)`, `createTexturesForScene(scene, VoxelMemory)` | First upload → `GPUData`. With `VoxelMemory::uploadBytesPerFrame` set it streams: nothing uploaded yet, the flushes bring it in |
| `flushSceneUpdates(scene, gpu)` | Incremental: dirty blobs (at most `uploadBytesPerFrame` of them and never over 96 MB, so a big scene arrives over a few frames rather than in one that stalls), nearest first; a blob whose table is 2 MB or more is sealed and packed on a thread of its own, four at once, and uploaded by a later flush once ready), dirty headers (a row's consecutive slots in one update), small tables. A streaming program flushes every frame while `gpu.pendingBlobs`. A grid cell or single-block component holding both a full-detail and a coarse chunk (`LoaderConfig::holdUntilUploaded`) draws the coarse one until the full detail's voxels are uploaded |
| `setVoxelMemory(gpu, VoxelMemory)` | The pool's budget and upload rate |
| `setVoxelStreamingFocus(gpu, position)` | Where streamed uploads start |
| `voxelMemoryStats(gpu)` → `VoxelMemoryStats` | Pages, allocated/free bytes and fragmentation per bank, bytes per level, pending blobs, grows, repacks; on sparse banks (`sparse`), the pages given memory and given back |
| `blobPoolBytes(gpu, poolIndex)` | What the pool holds for one blob, padding included; 0 while it is not uploaded. A `SceneLoader`'s budget counts it through `LoaderConfig::poolBytes` |
| `rebuildSceneTextures(scene, gpu)` | Full repack, samplers kept |
| `updateChunkHeader(scene, gpu, chunk)` | One header row |
| `updatePaletteEntry(scene, gpu, component, slot)` | One palette texel |
| `destroyGPUData(gpu)` | |
| `setUniformToValue(renderer, name, value)` | `float`/`vec2`/`vec3` (widened), `vec4`, `mat3`, `mat4`; pass a non-const value |
| `setTextureToData(renderer, texID, data, w, h)` | Fill a `CPUBuffer` texture |
| `createArbitraryTexture`, `createHeaderTexture` | RGBA32U textures from CPU arrays |

## `graphics/range_allocator.h`

[`include/graphics/range_allocator.h`](../../include/graphics/range_allocator.h): first-fit
free-list over a 1-D range, and one per page of the voxel pool: the persistent layout of the GPU's voxels.

| Name | What |
|---|---|
| `RangeAllocator::reset(capacity)`, `reserve(offset, len)`, `alloc(len)`, `free(offset, len)`, `largestFreeRun()` | `alloc` returns `INVALID` when full; the caller grows the texture |
| `PagedAllocator::reset(pages, shift)`, `addPages(n)`, `alloc(len)`, `free(at, len)`, `reserve(at, len)`, `freeTexels()`, `largestFreeRun()` | A voxel pool bank's: texel indices over pages of 2^shift, no range crossing a page |

## `graphics/voxel_pool_sizing.h`

[`include/graphics/voxel_pool_sizing.h`](../../include/graphics/voxel_pool_sizing.h): how big the voxel
pool may be and how far a bank grows. Pure arithmetic; `gpu_interface.cpp` sizes the pool with it.

| Name | What |
|---|---|
| `gpuFreeBytes(gpuMemoryMax, gpuMemoryUsed)` | What the GPU can still give, from `gpu::frameStats()` (the max is a budget that includes what is used); -1 unreported |
| `defaultPoolBudget(free, poolBytes, fraction, fallback, floor)` | The budget with none set: a share of free plus what the pool holds |
| `bankGrowth(old, other, budget, maxBank, free, pageBytes, reserve)` → `BankGrowth{pages, limit}` | A full bank's new size, and what bounded it (`GrowLimit`): doubled, a bank's most, the budget, the copy near the budget, the GPU's free memory |
| `budgetShare(bankBytes, otherBytes, otherPages, otherSized, budgetPages, maxBank)` | With a program budget, the pages a bank's first grow goes to at once (`GrowLimit::Share`): its share by the measured split, or what the other bank left. Growing a step at a time by copy stops at about two thirds of free memory |

## `graphics/type_mapping.h`

[`include/graphics/type_mapping.h`](../../include/graphics/type_mapping.h): JSON strings to `gpu::` enums.


| Name | What |
|---|---|
| `getFormat("RGBA16_FLOAT")` | Texture format |
| `getUniformType("vec4")`, `mapUniformType` | Uniform types (`vec4`, `mat3x3`, `mat4x4`) |
| `getOrigin("CPUBuffer")` | `CPUBuffer` or `CreateNew` |
| `getDependenciesList(framebuffers, samplers, pass)` | A pass's inputs in binding order |
