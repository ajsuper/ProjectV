# Vulkan backend: drawing without bgfx

Status: **in progress** (V0 to V6 done 2026-12-19; V7 built 2026-12-19, its Windows check to come). Approved 2026-12-18; first proposed 2026-12-08. Its open questions
are decided (see the end).

Asked for: a full plan for a Vulkan rewrite of the engine's drawing. The first version asked how much
bgfx limits the engine, and whether drawing with Vulkan directly would be worth it, given that the work
is done by AI rather than by one person over months.

**Scope.** What is rewritten is everything under the framework that talks to the GPU: the `graphics/`
module, the `ui/` renderers (ImGui, RmlUi), `xr/`, the shader toolchain, and the 25 example files that
call bgfx. Scenes, tile tables, the voxel pool's allocator, physics, networking and the ECS are not
touched. The renderers stay the same renderer folders (`resources.json`, `render.json`, shaders), so
renderers port as data, not as code.

## Why

bgfx draws everything today: Vulkan on Linux and Windows, Metal on macOS. This repo has measured what
it costs the engine:

| Limit | What it did |
|---|---|
| No sparse residency, no buffer device address, and no way to hand it a texture we made (`overrideInternal` and `getInternal` are empty in `renderer_vk.cpp`) | The voxel pool grows by copy, so growing a step at a time it stops at two thirds of free memory. Two banks with a split. 3 GB a texture, because bgfx keeps a texture's size in 32 bits ([world-scale](world-scale.md) S2). [scene-optimization](scene-optimization.md) D10 revised works round it by holding the whole budget |
| Sixteen texture stages | Envelopes packed into the pool to save a stage. A pass takes at most 8 inputs (`constructedRenderer.h`), because the scene's textures take stages 9-15 |
| `readTexture` waits for the GPU to go idle | Lag spikes, so nothing reads back from the GPU |
| Its frame timer segfaults on NVIDIA | `cmake/patches/bgfx-frame-timer-opt-in.patch` ([known-latent-issues](known-latent-issues.md) #25) |
| `TextureVK::create` ignores a failed allocation | #32, #33 |
| Uniforms are vec4, mat3 or mat4 | `graphics/type_mapping.h`; 324 `uniform vec4` declarations |
| shaderc | No unsigned array sampler macro (`pjv_voxel_pool.sc` writes its own) |
| A fixed per-frame staging buffer | Past it, every texture update allocates device memory (`PROJV_BGFX_STAGING_MB`) |
| OpenXR needs the device, queue and images | `cmake/patches/bgfx-vulkan-hooks.patch`; eyes are copied into the swapchain because bgfx cannot draw into an image it did not make ([xr](xr.md) D4) |
| 128 framebuffers, 256 views | `BGFX_CONFIG_MAX_FRAME_BUFFERS=512`; two film renderers in VR came close ([xr](xr.md)) |
| Vendor frame generation and upscalers need the device and swapchain | [frame-generation](frame-generation.md) D2 |
| No ray queries, subgroup operations, async compute or bindless | Never available. Every renderer is fragment passes, with no compute dispatch in the engine or the examples |

The last row matters most for a voxel ray marcher on RTX hardware. It rules out ray queries over block
and brick AABBs to skip empty space, compute with ray compaction (a pass that traces for a sixteenth of
its pixels costs about as much as one that traces for a quarter today), and bindless resources.

What a rewrite does **not** buy by itself:
- Speed. A straight port draws at the same speed; the gains come from using what it opens (V8).
- An end to the NVIDIA crashes. Several of them are in the driver.

## What there is to port (measured 2026-12-18)

| Part | Size | Notes |
|---|---|---|
| Framework sources | ~600 `bgfx::` refs in 15 `.cpp`, 4.2k lines in `src/graphics/` (`gpu_interface.cpp` 2.3k) | One thread calls bgfx; bgfx runs its own render thread. No encoders |
| Public headers naming bgfx types | 13: `data_structures/{texture,framebuffer,gpuData,constructedRenderer}.h`, `graphics/{render_instance,gpu_interface,manage_resources,perform_renderer,type_mapping,engine_shaders,disk_io}.h`, `ui/{ui,dev}.h` (+ `dev_layer.h`, `user_layer.h` overrides) | So every program is exposed to bgfx. bgfx, bx and bimg are linked `PUBLIC` |
| Examples | ~190 refs in 25 files | Heavy: scene editor 67 (own programs, `reset`, an ImGui view, blit and readback), santa_fe 38 (streams textures, dumps targets), explosion's `nightRenderer` 29, `shared/` 18, mountains 12. Elsewhere: `getStats`, the profiler, `requestScreenShot` (18 examples) |
| Renderers | 12 renderer folders + the engine's basic renderer | All fullscreen fragment passes. Largest: film (42 passes, 71 textures, 40 framebuffers), restir-pt (36), santa_fe (33, MRT 8) |
| Shaders | 263 files, 34.6k lines (193 `.frag`, 70 `.sc`) | bgfx shaderc dialect: `SAMPLER2D` ×617, `gl_FragData[n]` ×369 (MRT up to 8), `texelFetch` ×575, `uniform vec4` ×324. 3 vertex shaders (quad, ImGui, RmlUi). No compute |
| UI | `imgui_bgfx.cpp` 323 lines, `render_bgfx.cpp` (RmlUi) 801 lines | RmlUi: layer stack with D24S8 stencil, MSAA ×4, 4 post-process targets, filters, gradients |
| XR | `xr.cpp` 1.2k lines | Already does raw Vulkan copies and captures. Relies on the bgfx patch |
| CMake | `ProjectVShaders.cmake`, `ProjectVEngineShaders.cmake`, two bgfx patches, `ProjectVConfig.cmake.in` | Consumers inherit bgfx's shaderc through the config package |
| Scene data on the GPU | 2 banks (geometry, materials), each an RGBA32U 2D array of 4096² layers, up to 12 layers (3 GB); header, palette, gridInfo, cellMap and looseList as RGBA32U 2D | Grows by a blit into a bigger array. Uploads are `updateTexture2D(bgfx::copy(...))`, ¾ of the staging size a frame |

Not used anywhere, so nothing to port: compute, instancing, indirect draws, 3D and cube textures, and
dynamic buffers. The one `readTexture` call (`verifyTextureWithReadback`) has no callers.

## Decisions

**D1. Vulkan 1.3, through a thin layer of our own** (`graphics/gpu/`) that covers what the engine uses.
*Why:* every platform the engine runs on runs Vulkan except macOS. A general RHI is the work bgfx
already is; what we want is exactly what bgfx does not give.

- Required: dynamic rendering, synchronization2, timeline semaphores, descriptor indexing (partially
  bound, update after bind), buffer device address, scalar block layout, push descriptors.
- Optional, checked at start, each with a fallback: sparse binding and residency (D10),
  `VK_EXT_memory_budget`, ray query and acceleration structures (V8), a transfer-only queue.
- The RTX 3070 and Intel RPL-S here and the Windows RTX 4070 SUPER all have every required feature.
  The Intel iGPU is a second vendor to check on from V1.

**D2. No Vulkan type in a public header.** Programs see small generational handles: `gpu::Texture`,
`gpu::Target`, `gpu::Program`, `gpu::Buffer`. They are values, like `ComponentRef`, and checked the
same way. One opt-in header, `graphics/gpu/vulkan_interop.h`, hands out `VkDevice`, `VkImage` and the
queue, for XR and vendor SDKs. *Why:* today a consumer needs bgfx's headers to include a renderer
struct. After the rewrite, a consumer needs only GLFW and glm, and the layering ctest can enforce that
only `src/graphics/gpu/` includes Vulkan.

**D3. volk for the loader, VMA for memory, Vulkan-Headers.** Each is a pinned submodule built by CMake, as
every dependency is, with a `find_package` path for the
`vcpkg` preset. *Why:* volk loads device functions directly, so nothing goes through the loader's
dispatch. VMA is the standard allocator, MIT licensed, and gives each allocation's exact place, which
the pool budget wants. The budget is read from `VK_EXT_memory_budget` and replaces
`bgfx::Stats::gpuMemoryMax`.

**D4. Shaders stay GLSL, compiled by glslang to SPIR-V at build time, ported by a header and a
script.** *Why:* bgfx's shaderc already compiles these same files to SPIR-V through glslang, so they
already hold to Vulkan's conventions (top-left origin, `originBottomLeft` false). The dialect is GLSL
with macros. The port has three parts:
- `pjv_compat.glsl` replaces `bgfx_shader.sh`. It turns `SAMPLER2D(name, stage)` and `USAMPLER2D`
  into descriptor declarations, and `texture2D`/`texture2DLod` into `texture`/`textureLod`.
- glslang's relaxed Vulkan rules (`-R`, `--global-uniform-*`) gather the loose `uniform vec4`s into one
  block, so the 324 declarations stay as they are.
- A script rewrites `gl_FragData[n]` and `gl_FragColor` into `layout(location = n) out` variables, and
  `$input`/`$output` into locations.

Where a macro hides a quirk (`#if BGFX_SHADER_LANGUAGE_GLSL` in `pjv_scene.sc` and `mountains_far.sc`),
it is ported by hand. The script runs once and its output is committed: the dialect changes for good
at V7, and nobody edits shaders through a script. Reflection comes from SPIRV-Reflect at load time and
replaces `getUniformInfo`, `getShaderUniforms` and `checkSceneStages`. `projv_compile_shaders()` keeps
its signature and writes `.spv` instead of `.bin`.

**D5. The pass graph derives barriers; renderers never write one.** `render.json` already says what
each pass reads and writes. The layer derives image layouts and barriers from that: one pipeline
barrier batch before each pass, plus the ping-pong pairs. MRT goes through dynamic rendering, so there
are no framebuffer objects and no framebuffer limit. *Why:* hand-written barriers are where Vulkan
ports hang GPUs, and this machine has hard-crashed on GPU hangs. A pass kind `"compute"` with the same
declarations comes in V8.

**D6. Bindings.**
- Set 0 is the engine's: the engine uniforms as one UBO written once a frame, and the scene's textures
  as bindless arrays.
- Set 1 is the pass's, pushed with push descriptors: its inputs, and its uniform block from a per-frame
  ring.

*Why:* the scene's textures stop taking stages from the passes, and `PROJV_MAX_PASS_INPUTS` (8) and
the 16-stage ceiling go. The uniform values a program sets stay set across passes, as bgfx's did:
`updateUniforms` writes the ring, and every later pass reads it.

**D7. One thread records, two frames in flight, no render thread.** *Why:* bgfx's render thread gives
CPU/GPU overlap, and frames in flight give the same overlap. Recording 42 fullscreen passes costs
microseconds. Parallel recording is not wanted until a renderer records thousands of draws.

**D8. Uploads through a staging ring, on a transfer queue where there is one.**
- Each frame gets a slice of a persistently mapped staging ring. A copy too big for the ring gets a
  temporary staging buffer, logged.
- A timeline semaphore orders the transfer queue's copies before the passes that read them.
- The scene's CPU workers (blob preparation, a streaming worker, the sway layer) write straight into
  staging memory they reserve, so the `bgfx::copy` of each upload goes away.

*Why:* uploading is the engine's busiest GPU path (the pool, streaming, edits, animated chunks), and
today it is capped by `PROJV_BGFX_STAGING_MB`.

**D9. Readback never waits.** `gpu::readback(texture) -> gpu::Pending<Image>` resolves two or three
frames later. Screenshots (`requestScreenShot` in 18 examples) and the scene editor's renders and
target dumps go through it. *Why:* it removes the stall that made the engine give up readback,
and it opens readbacks such as picking, auto-exposure on the CPU and GPU-made data.

**D10. The voxel pool on sparse memory, one flat range.**
- The banks stay 2D image arrays, so the shaders read them unchanged.
- An array is reserved at its largest size. Its pages are bound with `vkQueueBindSparse` as the pool
  fills, and unbound as it empties.
- No banks to split and no copy, and the pool gives memory back.
- Where sparse binding is missing, the pool works as today (budget shares, scene-optimization D10
  revised), with growth as a `vkCmdCopyImage` the layer orders.

*Why:* this is the cap that started the question. Making the pool a buffer read through buffer device
address (no 4 GB texture cap, any layout) is V8, because it changes every shader that reads the pool.

**D11. Both backends side by side, behind the D2 seam, until every renderer matches.**
`PROJV_RENDER_BACKEND=bgfx|vulkan` picks the backend at configure time. The bgfx backend implements
only what the framework uses today. Each renderer counts as ported once `projv_imgdiff` says it matches
the bgfx backend at the same `--look`. bgfx goes in V7. *Why:* the renderers are data, so one new
backend serves all of them, and the old one is the reference while it lasts. The seam is also what
programs use afterwards, so it is not throwaway work.

**D12. Validation is on in every dev run during the port, synchronization validation on request.**
`PROJV_VK_VALIDATION=0|1|sync|gpu` sets it: on by default in `dev`, off in `release`. *Why:* Vulkan
mistakes are GPU hangs, and the Windows CI has no GPU. Runs on a real GPU are the test.

**D13. A GPU test preset, headless.** The layer can make a device with no surface. `ctest --preset gpu`
draws each renderer one frame at 256×144 on a fixed scene and look, and imgdiffs against the bgfx
backend while both exist. After V7 it compares against committed small reference images. It runs on
any device, Mesa's lavapipe included, so it does not need the NVIDIA driver. *Why:* there is no
automated GPU test today. Every renderer check is a person looking.

**D14. The device ends in one place.** `RenderInstance::shutdown()` waits for the device to go idle,
then destroys in reverse order of creation, then the device, then GLFW. *Why:* #43 was bgfx's render
thread outliving the program. With no render thread, that class of exit crash has nothing to happen in.

**D15. Windows is Vulkan only, and macOS is MoltenVK on a best-effort basis.** There is no D3D12 and no
Metal backend. macOS is "not verified recently" (README), and MoltenVK covers the fragment and compute
paths. Sparse residency and ray queries fall back as D1 says. *Why:* a second API doubles the backend
for platforms nobody tests.

**D16. bx and bimg go with bgfx.** Image decode moves to `stb_image` (bimg already vendors it), and
`bx` users move to the standard library. *Why:* they are kept only for bgfx.

## The layer

```text
include/graphics/gpu/          what programs see: handles, formats, descriptions (no Vulkan)
  gpu.h                        Texture, Target, Buffer, Program; create/update/destroy; readback
  pass.h                       PassDesc (inputs, outputs, uniforms, kind) -- what render.json builds
  vulkan_interop.h             opt-in: VkDevice, VkImage, queue (XR, vendor SDKs)
src/graphics/gpu/              the only place that includes Vulkan (layering ctest)
  device.cpp                   instance, device pick, features, queues, VMA, volk; headless or with a surface
  swapchain.cpp                GLFW surface, present modes (FIFO, MAILBOX, never-wait for XR), resize
  frame.cpp                    frames in flight, command buffers, timeline semaphores, timestamps
  resources.cpp                images, buffers, samplers; generational handle tables; deferred destroy
  upload.cpp                   staging ring, transfer queue, worker reservations (D8)
  pool.cpp                     sparse banks (D10) and the copy fallback
  pass_graph.cpp               layouts, barriers, dynamic rendering, descriptors (D5, D6)
  pipelines.cpp                SPIR-V modules, reflection, pipeline cache on disk
  readback.cpp                 Pending<>, screenshots (D9)
src/graphics/bgfx/             the D11 reference backend, removed at V7
```

`render_instance`, `manage_resources`, `perform_renderer` and `gpu_interface` keep their roles and call
`gpu::`. `gpu_interface.cpp` loses most of its 2.3k lines of bank bookkeeping to `pool.cpp` and
`upload.cpp`.

## Milestones

Each milestone is one commit or a short series on `main`, with its tests, as CONTRIBUTING says.
"Matches" means within `projv_imgdiff`'s tolerance of the bgfx backend at the same look.

| | What | Done when |
|---|---|---|
| **V0** | **The seam.** The D2 handles and descriptions, with bgfx under them (`src/graphics/bgfx/`). No public header names bgfx, so the examples' ~190 refs move to `gpu::` and the UI views to the layer's overlay order. Reference captures of all 12 renderers at fixed looks, kept by a script (`tools/render_refs`) | `ctest --preset dev` green; every example builds; every renderer imgdiffs equal to its capture from before; `grep bgfx include/` is empty |
| **V1** | **Device and frame.** The D1 device, the swapchain on GLFW (X11, Wayland, Win32), frames in flight, validation (D12), timestamps per pass for the dev layer's stats, ImGui through `imgui_impl_vulkan` (dynamic rendering, ImGui 1.92 textures), and a headless device | `hello_voxel` draws with the basic renderer, validation clean, on Linux (NVIDIA and Intel) and Windows; the dev layer shows per-pass GPU times |
| **V2** | **Shaders.** `pjv_compat.glsl`, the port script, glslang and SPIRV-Reflect in the build, engine shaders embedded as SPIR-V. bgfx's predefined uniforms go: `u_viewRect` (read by `restir-pt/display.frag` and `film/display.sc`) becomes the engine's `passTargetRes` | All 263 compile for Vulkan; reflection lists the same uniforms and samplers as bgfx's; `test_shaders` checks SPIR-V |
| **V3** | **The pass graph** (D5, D6): images, MRT, ping-pong, relative sizes and resize, uniform rings, bindless scene textures | `fast`, `pt-reference`, `voxelRenderer` and the basic renderer match; `ctest --preset gpu` exists and passes on them |
| **V4** | **Scene data and uploads** (D8, D10): staging ring, transfer queue, sparse banks, the budget from `VK_EXT_memory_budget`, `flushSceneUpdates` on it | The ultra-res demo reaches its budget with no copy, and the pool shrinks when the camera leaves; the sway layer's upload rate is at least the bgfx backend's; `LIFECYCLE_SELFTEST`, `--headless-check`s and `world_loading` pass |
| **V5** | **Every renderer and example**: film (with frame generation), restir-pt, santa_fe, mountains, advanced, night, the scene editor's two (its own programs, viewport textures in ImGui), and screenshots and dumps through D9 | Every renderer matches; every `*_SELFTEST` passes on Vulkan; frame times no worse than bgfx on film's Evertides Mall bench and the island |
| **V6** | **RmlUi and XR.** `render_bgfx.cpp` ported (stencil clipping, MSAA layers, filters). XR with no patch: the instance and device made through `xrCreateVulkanInstanceKHR`/`xrCreateVulkanDeviceKHR`, and eyes drawn straight into the swapchain images (no copy) | `user_interface` and the island demo's UI match; `PROJV_XR_SIMULATE=1 VR_SELFTEST=1` passes; VR on WiVRn by hand |
| **V7** | **bgfx removed.** Vulkan is the only backend. bgfx, bx, bimg, bgfx.cmake, shaderc and both patches go; `ProjectVConfig` finds Vulkan and glslang; docs (build, architecture, the shader library, renderer folders, the `graphics` reference) and CI follow; `PROJV_BGFX_STAGING_MB` goes; the four programs that write PNGs with bimg (the scene editor, the logo demo, the mountains' and Santa Fe's labs) use stb_image_write; the `gpu` preset compares against committed references | The tree builds without them; Windows CI green; `ctest --preset dev`, `gpu`, `net` and `soak` green; known-latent #25, #32 and #33 closed as gone |
| **V8** | **What it was for**, each its own plan and measured against the fragment path: compute passes in `render.json` with ray compaction; ray queries over block and brick AABBs; the pool as a buffer through device address (lifting world-scale S2); async compute; vendor upscaling and frame generation | Each one measured; kept where it wins. So far: compute passes and compaction ([compute-passes.md](compute-passes.md), done: restir-pt's reflections 3x); ray queries over bricks ([ray-queries.md](ray-queries.md), kept behind a switch: bounce rays 1.35-2x) |

V0 to V7 is a port: the same images, from the same renderer folders. Nothing in V8 starts until V7 is
done, so the engine never has two half-finished things in it at once.

**Order and size.** V0 is the riskiest refactor for programs, because it touches every example, but it
needs no GPU knowledge. V3 and V5 are the most code. V4 is the most delicate: sparse binding, and the
transfer queue's ordering. V2 is mechanical but wide. V1 to V4 make one usable backend for the basic
and fast renderers; from then on, programs that use those can switch.

### V1 in detail (decided 2026-12-18, as V1 starts)

V1 makes the second backend behind `gpu.h`, so that the framework can run on it before any shader or
renderer is ported. What it does, where the decisions above leave room:

| | Decided | Why |
|---|---|---|
| V1.1 | `PROJV_RENDER_BACKEND=bgfx\|vulkan` at configure time (D11), and a `vulkan` preset in `build-vk/`. bgfx stays in both: its shaderc compiles the shaders until V2 | Both builds side by side, the bgfx one the reference |
| V1.2 | **V1 draws shaderc's SPIR-V.** The `.bin` files shaderc writes hold SPIR-V and a table of uniforms; the Vulkan backend reads them and keeps bgfx's binding model: one set, the uniform blocks at bindings 0 (vertex) and 1 (fragment), stage *s*'s texture at 2+*s* and its sampler at 18+*s*, the predefined uniforms (`u_viewRect`, `u_modelViewProj`, ...) filled per draw. V2 then changes the shaders and the binding model together | Every renderer can be tried on Vulkan from V1, and V2 is checked against a working backend rather than built blind |
| V1.3 | **Descriptor sets from a pool per frame in flight, reset each frame**, not push descriptors (D6 revised for V1-V2) | A pass with 16 stages needs 34 descriptors in bgfx's model, and NVIDIA allows 32 push descriptors. D6's set 1 is revisited at V3 with the binding model |
| V1.4 | **bgfx's frame model**: draws, copies and clears are recorded per view and run in view order at `frame()`; uniform values are snapshotted at each draw | `gpu.h` promises it, and every renderer and example relies on it |
| V1.5 | **Layouts tracked per image**, a barrier before each use that needs another; conservative stages | Correct first; V3 derives them from `render.json` (D5) |
| V1.6 | Uploads through a staging buffer per frame in flight that grows as needed; `readTexture` copies at `frame()` and fills the destination when that frame's fence has passed, never waiting | D8's ring and transfer queue are V4; D9's `Pending<>` comes with the screenshots in V5 |
| V1.7 | ImGui through `imgui_impl_vulkan` (dynamic rendering, volk), recorded inside the dev view; `opaqueImage` binds a view of the texture whose alpha reads as one | The ImGui renderer keeps `ui/dev.h` unchanged |
| V1.8 | On Vulkan until V6, the user layer uses its headless recording interface (documents run, nothing draws), and `PROJV_XR` is refused at configure time | RmlUi and XR are V6 |
| V1.9 | Validation by `PROJV_VK_VALIDATION=0\|1\|sync` (D12): on by default unless `PROJV_VK_VALIDATION_DEFAULT` is off (the `release` preset). A validation error is logged as an error | Vulkan mistakes are GPU hangs |

### V2 in detail (decided 2026-12-18, as V2 starts)

| | Decided | Why |
|---|---|---|
| V2.1 | **The sources keep bgfx's dialect until V7.** `projv_glslc` (`tools/glslc/`) ports a shader in memory -- D4's script: `$input`/`$output` become `in`/`out` at locations taken from their semantic (`COLORn` at *n*, `TEXCOORDn` at 4+*n*, so a stage's locations do not depend on which `varying.def.sc` declared them), `gl_FragData`/`gl_FragColor` become outputs, `bgfx_shader.sh` becomes `pjv_compat.glsl`, and the bgfx uniforms a shader uses (`u_viewProj`, ...) are declared -- and compiles it with glslang's GLSL front end and relaxed Vulkan rules. `--port` writes the ported text: what V7 runs once and commits | The bgfx build stays the reference (D11) through V6, and nobody edits two copies of a shader |
| V2.2 | glslang and spirv-opt come from bgfx.cmake's build until V7, then from submodules of their own; SPIRV-Reflect is a submodule now, read by the backend | bgfx.cmake already builds them, under the target names glslang's own CMake would use |
| V2.3 | On Vulkan, `projv_compile_shaders()` writes `<name>.spv` beside `<name>.bin`, and the backend's `caps().shaderExtension` (`.spv`) makes `loadShader` read it for a renderer folder that names the `.bin`. V7 renames the `.bin`s in `resources.json` | Both build trees compile into the source tree; one file each keeps them from overwriting each other |
| V2.4 | **V1's binding model stays**: one set, the uniform blocks at bindings 0 and 1, stage *s* at 2+*s* -- now one combined image sampler. D6 comes with V3's pass graph | One change at a time: V2 is checked against V1 by imgdiff |
| V2.5 | The backend reflects each shader with SPIRV-Reflect when it is loaded, in place of shaderc's table | D4 |
| V2.6 | `u_viewRect` gives way to `passTargetRes` in both display shaders, for both backends | The plan's V2 row |
| V2.7 | No spirv-opt performance passes unless measured to help (film, restir-pt) | shaderc ran only the HLSL legalization passes, which GLSL does not need; drivers optimize. Measured: none needed (as built) |

### V3 in detail (decided 2026-12-18, as V3 starts)

V1 already draws every renderer, MRT, ping-pong pairs, relative sizes and resizes included, with V1.5's
conservative barriers (each an all-commands barrier, only where a layout changes) and V1.3's descriptor pools.
Synchronization validation over all twelve renderers reported nothing. What V3 adds:

| | Decision | Why |
|---|---|---|
| V3.1 | **Barriers derived per pass from what the frame records** (D5): each image's layout, its last write's stages and accesses, and the stages that have read it since; before each pass one `vkCmdPipelineBarrier2` with every barrier it needs, at the exact stages. Same-layout hazards count: a target drawn by two passes in a row (write after write), and a write after reads. Uploads to one texture are ordered only where their rectangles overlap | The graph is render.json, as constructed into passes and recorded as views: a renderer never writes a barrier. The scene's many small uploads to one bank run together |
| V3.2 | **Each draw's bindings are push descriptors** (`VK_KHR_push_descriptor`, required: 18 at least): the uniform blocks and every stage's sampler, in one set. V1.3's per-frame descriptor pools go | Nothing to allocate or reset per frame; NVIDIA, Intel and lavapipe all allow 32 |
| V3.3 | **D6's own set for the scene, and bindless, wait.** While bgfx compiles the same shaders it binds them at its 16 stages, so a scene set would lift no limit; with the pool a sparse image array (Q3) the scene is still seven textures. The limits (16 stages, `PROJV_MAX_PASS_SAMPLERS`) go at V7, the engine's uniform block with V7's dialect. A new render target starts at zero | D6's gains need the shaders to change, which is V7's step. Zeroed targets: a renderer's first frame reads its histories, and only some drivers zero new memory |
| V3.4 | **`ctest --preset gpu`** (D13): `projv_gpu_check` draws basic, fast, pt-reference and the voxel renderer headless (`RenderInstance::initializeHeadless`) on a scene it builds, at 320x180 then resized to 256x144, and compares with committed references the bgfx backend made (`tests/gpu/refs/`). `gpu-bgfx` runs the same on bgfx | Committed references are what D13 needs after V7 anyway, and bgfx can draw headless too, so neither backend needs a display |

### V4 in detail (decided 2026-12-18, as V4 starts)

Measured first, on the ultra-res demo (the sway layer and the streamed 1 mm diorama, the engine's heaviest
uploads): V1's staging -- a host buffer per frame in flight, kept at the most a frame has needed -- uploads at
about 22 GB/s, 0.32 ms of GPU a frame in steady state (7.2 MB) and 2 ms at the peak of streaming (44 MB); the
sway layer's rate is the bgfx backend's (494 and 486 MB/s). The budget has come from `VK_EXT_memory_budget`
since V1. So what V4 does is the pool:

| | Decision | Why |
|---|---|---|
| V4.1 | **Sparse textures** (`gpu::Sparse`, `gpu::commitLayers`, `caps().sparseTextures`): a 2D array made with no memory, given it a layer at a time. A commit is bound by `vkQueueBindSparse` before the frame's commands, which wait on it; a release is unbound a frame later, when no frame in flight can read the layer, and its memory freed when that frame is done. Each layer its own allocation, within the driver's budget, so a commit the GPU has no room for fails rather than spilling to system memory | D10. Binding is a queue operation with no copy: the pool can grow by a page in the flush that needs it |
| V4.2 | **The pool on sparse banks**: each bank made once at the most pages the device lets it span (a texel index's 256 pages, `maxImageArrayLayers`, half the sparse address space, the GPU's memory), given memory a page at a time as it fills, within the budget (both banks' pages together), and a page that has held nothing for 60 flushes gives its memory back. Either bank can take the whole budget: no split, no budget shares, no copy | The cap that started this plan ([world-scale](world-scale.md) S2, scene-optimization D10 revised): growth by copy stopped at two thirds of free memory, and a set budget was held whether the scene filled it or not |
| V4.3 | **Growth by copy stays** where there is no sparse residency, or where the sparse address space holds fewer pages a bank than a copied bank grows to (lavapipe: 2 GB, four pages a bank); `PROJV_VK_SPARSE=0` forces it, `PROJV_POOL_SPARSE=0` for the pool alone | MoltenVK (D15) and software devices |
| V4.4 | **A destroyed texture lasts until its frame is submitted**, as on bgfx: what the frame has recorded with it (uploads, a copy out of it, draws) still happens | The copy path grows a bank by copying the old one and destroying it in the same frame; V1 dropped that copy, and every upload to the old bank that frame (the pool check found it) |
| V4.5 | **No transfer queue, and workers do not write into staging, for now** | The uploads cost 0.3 ms a frame (2 ms at most): a transfer queue would hide that much, for queue ownership transfers on every bank. Writing in place saves the one copy into staging that is left (bgfx had two). Both stay D8's, for when a measurement asks for them |
| V4.6 | **`ctest --preset gpu` checks the pool**: `projv_gpu_check --pool` adds six chunks after the first build, each a page of its own (pages squeezed by `PROJV_POOL_TEST_PAGE_TEXELS`), deletes them, flushes past the release, and compares the frame; on sparse banks the pages must have been given memory and given back, elsewhere grown by copy (`gpu_pool`, `gpu_pool_copied`) | "The pool shrinks when the camera leaves", made exact and fast; the camera path is the ultra-res demo's |

### V5 in detail (decided 2026-12-18, as V5 starts)

V1 to V4 already draw every renderer on Vulkan, and readbacks and screenshots there never wait (V1.6). What V5
adds, and what it checks:

| | Decision | Why |
|---|---|---|
| V5.1 | **`gpu::readback(texture) -> Pending<Image>`** (D9) replaces `readTexture`: the texels, size and format of layer 0, handed back inside a later `frame()`; `ready()`, `failed()`, `get()`. A texture gone before its frame is recorded fails it, and so does a device shut down first. bgfx implements it too, over `bgfx::readTexture`'s frame number | Nothing holds a buffer and a frame number across frames any more, and no caller can spin on `frame()` (the one that did, `verifyTextureWithReadback`, had no callers and is gone) |
| V5.2 | **Screenshots are written off the main thread** on Vulkan, up to four files at a time; `shutdownDevice` waits for them | A 2560x1440 TGA is 14 MB: the frame that handed it back stalled on the disk, and a recording (Mayhem's) did every frame |
| V5.3 | **The default backend stays bgfx until V6**: on Vulkan the user layer draws nothing and XR is refused until then | Every program must look the same on the default |
| V5.4 | Matched by the same capture script, the film at frame 1500 (its exposure adapts in real seconds, so a faster build differs at 300), and frame generation at a real and a generated frame | The renderers are data: V5 is the check that all of them, and every program, run |

### V6 in detail (decided 2026-12-18, as V6 starts)

| | Decision | Why |
|---|---|---|
| V6.1 | **The RmlUi renderer's backend-free half is shared** (`src/ui/user/render_common.*`: filters, shaders, gradients, blur weights, image decoding), and each backend has its own interface (`render_bgfx.cpp`, `render_vulkan.cpp`, `GpuRenderInterface` naming the one built) | The two must agree on everything RmlUi decides; only how a layer, a stencil and a draw reach the GPU differs |
| V6.2 | **The Vulkan interface records its commands into the last view** as one callback outside the rendering (`Callback::beforeRendering`), with its own layers (RGBA8, MSAA x4 where it can, resolved lazily), one shared stencil and pipelines cached by write, stencil and target; backend textures it samples go through `gpu::vk::useTexture` | RmlUi's layers and filters change targets inside one view; a callback that opens its own renderings keeps them off the pass graph, as ImGui's draws are |
| V6.3 | **XR draws through hooks the backend offers `src/xr/` only** (`vk_backend.h`: `setDeviceHooks`, `wrapImage`, `forgetImage`, `leaveInLayout`, `setWindowNeverWaits`), not a public interop header | One user; a public header would be a promise to programs before V8 says what one needs |
| V6.4 | **The swapchain is viewed UNORM** (made `MUTABLE_FORMAT` when sRGB) and drawn into by the output pass; acquired and waited for before the eye's frame, released after it is submitted; captures through `gpu::readback` | The renderers write display-ready bytes, as the copy kept them; no copy, no command pool of xr's own |
| V6.5 | **`PROJV_XR` needs the Vulkan backend**; the `xr` and `windows-xr` presets select it, and the bgfx patch and the 512-framebuffer setting are gone | XR on bgfx needed the patch; V7 removes bgfx anyway |
| V6.6 | **The default backend switches with V7**, not V6 | bgfx stays the reference the captures compare against until it is removed, and V6's last check (VR on WiVRn) needs the headset |

### V7 in detail (decided 2026-12-19, as V7 starts)

| | Decision | Why |
|---|---|---|
| V7.1 | **Three commits.** (1) The dependencies of our own, with bgfx still there: glslang, SPIRV-Tools and SPIRV-Headers as submodules at `vulkan-sdk-1.4.370.0` (Vulkan-Headers' version), built from commit 2 on (bgfx.cmake defines targets of the same names until it goes), stb pinned; stb_image decodes what bimg decoded (the UI's images), stb_image_write writes the four programs' PNGs. (2) bgfx removed and the shaders ported, together, since bgfx cannot compile the ported text. (3) Docs and CI where (2) did not already carry them | Each commit builds and passes; (1) is checked on both backends while both exist |
| V7.2 | **The shaders keep their file names** (`vs_*.sc`, `*.frag`, the library's `pjv_*.sc`): only their text changes, once, through `projv_glslc --port`, and `varying.def.sc` and `bgfx_shader.sh` go. `projv_glslc` then compiles GLSL 4.50 with no port step | Renderer folders, `#include` lines and programs outside the repo keep working; a rename of 270 files buys nothing a reader needs |
| V7.3 | **`resources.json` names `.spv`**, and `loadShader` reads what it is given | V2.3's swap was for two backends at once |
| V7.4 | **`dev` is the Vulkan build**; `PROJV_RENDER_BACKEND`, the `vulkan`, `windows-vulkan` and `gpu-bgfx` presets go (`build-vk/` is left to be deleted by hand), `xr` is `dev` with `PROJV_XR` | One backend, one set of presets |
| V7.5 | **The `vcpkg` preset finds `glslang` and `stb` as packages**, as it finds the others. *As built:* `projv_glslc` is installed and exported (`ProjectV::projv_glslc`) for `projv_compile_shaders`, so `ProjectVConfig` needs no glslang | D3: every dependency through `find_package` there; a consumer runs the compiler, it does not link it |

## Testing

| What | How |
|---|---|
| Unit (CPU) | Unchanged: `ctest --preset dev`. The pool allocator, sizing and handle tables get unit tests without a device |
| Renderers | `ctest --preset gpu` (D13). By hand: `projv_imgdiff` of a `--capture` against the bgfx backend at the gallery's `--look` |
| Sync | `PROJV_VK_VALIDATION=sync` over every selftest, once per milestone |
| Hangs | `VK_EXT_device_fault` where present, and the last pass's name logged on `VK_ERROR_DEVICE_LOST` |
| Two vendors | NVIDIA (RTX 3070) and the Intel iGPU here; the RTX 4070 SUPER on Windows at V1, V5 and V7 |
| Speed | Per-pass timestamps against bgfx's view stats, film on the Evertides Mall bench, the island, ultra-res |

## Risks

| Risk | Mitigation |
|---|---|
| GPU hangs take the desktop down (it has happened here) | D5 derives barriers; D12 validation; work on small windows first; check `nvidia-smi` before each run |
| NVIDIA driver crashes get blamed on the port | Compare against the Intel iGPU and lavapipe before bisecting |
| Sparse binding is slow or buggy on a driver | The copy fallback is always built, and `PROJV_SPARSE_POOL=0` forces it |
| Shader semantics differ subtly after the port (a sampler chosen by a ternary misreads; GLSL default initializers on a `RayQuery` do not survive) | The script changes declarations only, never expressions; imgdiff per renderer |
| Frame pacing gets worse without bgfx's render thread | Measure in V1; with two frames in flight the GPU is never starved |
| V0 breaks programs outside the repo | Programs outside the repo move at V0 too; the change is to types, not behaviour |
| A long port while features land | Each milestone is on `main` and the bgfx backend stays the default until V6 is done (until then the user layer draws nothing on Vulkan, and XR is refused), so feature work keeps going on bgfx and is checked on both |

## Work in flight and this plan

- **Voxel animation, the sway** (the `demo/voxel-animation` worktree, 2026-12-10): the ultra-res demo's
  plants bent by wind and drawn again into voxels on CPU workers, several times a second. It calls no
  bgfx. Its chunks reach the GPU through `replaceChunkTiles` and `flushSceneUpdates`, which keep their
  meaning under D8. **It does not wait for this plan.** It becomes V4's upload benchmark. Later, the
  re-voxelization is a V8 candidate for compute.
- **world-scale S2** (a texture over 4 GB) is replaced by D10, then by V8's buffer pool.
- **xr**: the patch, the copies and the 512-framebuffer setting went in V6.
- **frame-generation** D2: vendor frame generation becomes possible after V7 (V8).

## Decided (2026-12-18)

The user answered the five open questions:

| | Question | Decided |
|---|---|---|
| Q1 | macOS | MoltenVK on a best-effort basis: it builds and should run, but gates no milestone (D15) |
| Q2 | D3D12 on Windows | No. Vulkan only (D15) |
| Q3 | The pool | A sparse image array in V4, so the shaders read it unchanged; a buffer through device address in V8, measured as its own step (D10) |
| Q4 | Ray queries need hardware RT | The fragment path stays until the user names a minimum GPU with hardware RT |
| Q5 | V0's API change | All at once in V0, with no deprecation period; programs outside the repo change their types in the same step |

## As built

**V0 (2026-12-18).** `include/graphics/gpu/gpu.h` is the seam: handles (`gpu::Texture`, `Target`,
`Shader`, `Program`, `Uniform`), `Format` and `TextureDesc`, uploads and copies, views and a fullscreen
draw, `caps()`, `frameStats()` (CPU and GPU times, per-pass times, memory, counts) and the device.
`src/graphics/bgfx/gpu_bgfx.cpp` implements it on bgfx; `bgfx_backend.h` converts handles for the four
other backend files (the ImGui and RmlUi renderers, the RmlUi interface, xr). `BGFXResources` is
`RendererResources`, `BGFXDependencyGraph` is `ConstructedPass`; `RenderInstance::resetFlags` is `vsync`;
the engine shader table is keyed by profile (`spirv`, `metal`).

- bgfx, bx and bimg link `PRIVATE`; `core/math.h` no longer includes bx. The `layering` test keeps bgfx
  in the backend files, and bx and bimg out of the rest of `include/` and `src/`.
- Every example calls `gpu::`. Four programs still write PNGs with bimg and link it themselves (V7).
- `include/` names bgfx only where it is the subject: `gpu.h` (which backends implement it) and
  `xr.h` (the Vulkan hooks it still uses, until V6).
- The UI views keep their numbers (`ui::USER_VIEW`, `DEV_VIEW`); the overlay order waits for V3's pass
  graph, which is where it matters.
- `tools/render_refs/capture.sh` captures the 12 renderers. Against the pre-V0 build: basic, fast, film,
  restir-pt, pt-reference, advanced, mountains, the scene editor's viewport and the UI pass `projv_imgdiff`
  (largest difference 5/255). Night, voxel and Santa Fe run on the clock and differ as much between two runs
  of the same build (3-12% of pixels) as against V0; side by side they are the same image.
  `PROJV_XR_SIMULATE=1 VR_SELFTEST=1` passes.

**V1 (2026-12-18).** `PROJV_RENDER_BACKEND=vulkan` (the `vulkan` preset, `build-vk/`) builds the
framework on `src/graphics/gpu/` instead of bgfx: `vk_device.cpp` (instance, validation, device choice,
swapchain, stats), `vk_resources.cpp` (textures, targets, shaders read from shaderc's `.bin`, programs,
uniforms), `vk_frame.cpp` (views recorded in order at `frame()`, pipelines, descriptor pools, timestamps,
readbacks, screenshots), `vk_memory.cpp` (volk and VMA), and `formats.cpp`, shared with bgfx. Vulkan-Headers
(v1.4.370), volk and VMA (v3.5.0) are pinned submodules; the loader is found at run time. ImGui draws through
`imgui_impl_vulkan` (`src/ui/dev/imgui_vulkan.cpp`). bgfx is still built in both, for shaderc.

- Every renderer runs on it unchanged, from the same `.bin` files. `tools/render_refs/capture.sh build-vk`
  against V0's bgfx captures: basic, fast, film, restir-pt, pt-reference, advanced, mountains and the scene
  editor pass `projv_imgdiff` (largest difference 8/255, most 0-1). Night, voxel and Santa Fe differ as
  they do between two bgfx runs and match side by side; the UI fails only because the user layer is not
  drawn (V1.8). The validation layer reports nothing in any of them.
- `LIFECYCLE_SELFTEST`, `DEMOS_SELFTEST` (physics), `SANDBOX_SELFTEST`, `MAYHEM_SELFTEST` and
  `ISLAND_SELFTEST` pass on Vulkan with validation on and clean; `ctest` passes in `build-vk` (15 tests,
  net and soak included).
- The dev layer's GPU panel shows per-pass times from timestamp queries (only the queries written are read:
  one reset and never written fails the whole read as not ready).
- A shader attribute the fullscreen quad has not got (`vs_quad`'s `a_color0`) reads zeros from a binding
  that does not advance; bgfx leaves it unbound.
- `PROJV_XR` with Vulkan stops configure; on Vulkan the user layer records (documents run, nothing draws).
  The `layering` test keeps Vulkan, volk and VMA to `src/graphics/gpu/`, the ImGui renderer and `src/xr/`.

Not met from V1's "done when":

- **Intel** (RPL-S iGPU, Mesa) cannot present on this machine, whatever the program: KWin runs on the NVIDIA
  GPU and refuses its buffers ("importing the supplied dmabufs failed", which ends the Wayland connection, and
  GLFW then closes the window), and under XWayland its swapchain is refused (`VK_ERROR_INITIALIZATION_FAILED`).
  It is a second vendor to try on a desktop driven by an Intel GPU. lavapipe (`PROJV_VK_DEVICE=llvmpipe`)
  draws basic, fast and film and passes imgdiff on basic and fast.
- **Windows** is untried: the backend asks GLFW for the surface (`glfwCreateWindowSurface`), so nothing in it
  is Linux-only, but the Windows CI builds the bgfx backend only. Adding a `windows-vulkan` build to CI is
  V2's first step.

**V2 (2026-12-18).** The Vulkan build compiles every shader with `projv_glslc` (`tools/glslc/`, linked
against bgfx.cmake's glslang and spirv-opt), from the same bgfx-dialect sources the bgfx build compiles with
shaderc: 182 renderer shaders as `<name>.spv` beside the `.bin`s, and the engine's own embedded. The backend
reads a shader's uniforms, samplers and vertex inputs from its SPIR-V with SPIRV-Reflect (a submodule,
vulkan-sdk-1.4.370.0); shaderc's table is gone from it. A sampler is one combined image sampler at 2 + stage.

- **What the shaders needed** (each a change both compilers take, so the bgfx build reads the same sources):
  three GLSL reserved words as names (`active` in `pjv_scene.sc`'s peel state, `patch` and `smooth`/`half` in
  Santa Fe), a `uint` passed where a function takes `int` (`pjvHeader`), a `bool` given to an `out float`
  (Santa Fe's far field: now a `float`, converted as HLSL did), `countbits` (HLSL's, now in
  `pjv_compat.glsl`), and the voxel pool's banks, which declared a sampler by hand. `u_viewRect` gave way to
  `passTargetRes` in film's and restir-pt's display (V2.6). shaderc took the shaders as HLSL all along
  (`EShSourceHlsl`); glslang keeps HLSL matrices transposed, so `d * R` and `R[i]` meant what GLSL means, and
  nothing else changed meaning.
- **Interfaces** (`projv_glslc --reflect`, every `.spv` against its `.bin`): 148 of 182 the same. The rest
  differ only in an array's size (shaderc trims `passInputRes[8]` to the highest index read), in a sampler
  shaderc named by its macro (`FILM_DISPLAY_IMAGE`), in `u_viewRect` → `passTargetRes`, or in a sampler
  glslang counts as read where shaderc's legalization removed the dead code that read it (`voxelBank1`,
  `materialPalette`, `farCanopy`, `farColour`): the backend binds a placeholder there, and validation is clean.
- **Images**: against V1 (shaderc's SPIR-V, same backend) every renderer passes `projv_imgdiff` except
  night, voxel and Santa Fe, which run on the clock: Santa Fe's difference is within two V2 runs' own, and
  voxel's and night's are the Ferris wheel's turn and TAA's jitter on edges (seen side by side). Against V0's
  bgfx captures the same, mountains narrowly over (0.39% of pixels, largest 7/255; 0.02% against V1).
- **Speed** (`renderer_gallery --bench`, 1280x720, bgfx's shaderc SPIR-V on bgfx against glslang's on
  Vulkan): film 3.83 → 3.34 ms, restir-pt 3.98 → 3.64 ms, fast 1.28 → 1.26 ms. No optimizer passes (V2.7).
- `discard` compiles to `OpDemoteToHelperInvocation` in SPIR-V 1.6: the device enables
  `shaderDemoteToHelperInvocation` (core in 1.3).
- The five self-tests pass on Vulkan with validation clean, and thirteen more programs run clean for 15 s
  each. `terraformer_demo` crashed twice at start-up, on both backends, inside NVIDIA's SPIR-V compiler
  (`libnvidia-glvkspirv`), the driver crash known from bgfx.
- `ctest -R shader_library` compiles the library with `projv_glslc` too; the bgfx build's captures still
  match V0's after the shader edits.
- Windows CI gains a `vulkan` job (preset `windows-vulkan`): the library, every example and its shaders
  built with MSVC on the Vulkan backend, and the unit tests run. Its first run comes with the next push.

**V3 (2026-12-18).** The frame derives its barriers (V3.1), pushes each draw's bindings (V3.2), and zeroes new
render targets (V3.3). `RenderInstance::initializeHeadless` starts either backend with no window (bgfx takes a
0x0 back buffer then), and `ctest --preset gpu` checks four renderers headless against references (V3.4,
`tests/gpu/`).

- **The check**: on the RTX 3070 the Vulkan backend matches bgfx's references exactly (0 of 36,864 pixels
  differ) on all four, with validation and with synchronization validation. On the Intel iGPU (which can draw
  headless, though it cannot present on this desktop: V1) basic, fast and voxel pass; on lavapipe basic and
  fast. pt-reference differs on both in its clouds, a float hash that rounds differently on Mesa
  ([known-latent-issues](known-latent-issues.md) #48); voxel on lavapipe is at the tolerance's edge (0.16%).
- **A defect it found**: the voxel renderer's GI turned its probes' rays by a `sin()` hash, so the GI differed
  by vendor (31% of pixels between NVIDIA and Intel in the GI view). Fixed before V3, in its own commit
  (an integer hash): 0.06%.
- **Every renderer** (`tools/render_refs/capture.sh`) under `PROJV_VK_VALIDATION=sync`: no message in any of
  the twelve. Against V2's captures: the same, and mountains within its own run-to-run noise (the run that
  was not -- 0.96% at a fixed frame -- was one of mountains' occasional outliers: three more runs gave
  0.01-0.04% against V2).
- **Speed** (`renderer_gallery --bench`, 1280x720): film 3.34 → 2.95 ms, restir-pt 3.64 → 3.28 ms, fast
  1.26 → 1.21 ms against V2 (bgfx: 3.83, 3.98, 1.28): the all-commands barriers had been serializing passes.
- The five self-tests pass on Vulkan with validation clean; `ctest` passes in both trees.
- A pass that samples a texture it draws into (undefined in Vulkan) is warned about; none does.
- Not done here, as decided: the scene's own descriptor set and bindless arrays (V3.3).

**V4 (2026-12-18).** The voxel pool on sparse banks (V4.1-V4.3), a destroyed texture kept to the end of its frame
(V4.4), the pool check in `ctest --preset gpu` (V4.6), and the frame's upload time and bytes in
`gpu::frameStats()` (`uploadGpuMs`, `counts.uploadBytes`).

- **The ultra-res demo** at its default view holds 1.5 GB of pool, six pages given memory as it streamed in, where
  the bgfx backend held 5.5 GB (its banks grown by copy to the budget's shares). With `--vram-gb 1` the pool takes
  four pages, the budget, with no copy, and the loader draws coarser where the budget says.
- **The pool check**: sparse banks on the RTX 3070 and the Intel iGPU (84 pages a bank: its memory is the
  system's) grow to nine pages and give seven back, and the frame matches exactly; under synchronization
  validation too. lavapipe grows by copy, and matches. The copy path on Vulkan failed it first (V4.4).
- **Cost**: none measurable. Film and restir-pt bench the same on sparse and copied banks (2.98-3.00 and
  3.30-3.32 ms), the ultra-res demo's frame too (15.5-16.8 ms against 15.0-17.1), and the sway layer's rate is
  unchanged (494 MB/s).
- Every renderer under synchronization validation: nothing reported; the same as V3 but for the three whose
  captures run on a clock (night, santa_fe, voxel), which differ from V4 run to run as much (1.6-5.9%). The
  lifecycle, world loading, ultra-res, logo and falling-sand checks, and the physics, sandbox, Mayhem and island
  self-tests pass on Vulkan with validation clean.

**V5 (2026-12-18).** `gpu::readback` and `Pending<Image>` (V5.1) in both backends, used by the scene editor's Save
Image and bench capture, Santa Fe's g-buffer dump and the GPU check; screenshots written off the main thread
(V5.2).

- **Every renderer** (`tools/render_refs/capture.sh`, Vulkan against bgfx in the same session): basic, fast,
  restir-pt, pt-reference, advanced and the scene editor's viewport pass `projv_imgdiff` (largest 1/255), film at
  frame 1500 too (mean 0.004%), and film with frame generation at a real and at a generated frame (largest 2/255).
  Mountains is at its run-to-run noise (0.29%); night, voxel and Santa Fe run on the clock, as at every milestone;
  the UI pass waits for V6. Validation reported nothing in any of them.
- **Every self-test** passes on Vulkan with validation on and clean: lifecycle and world loading (windowed and
  `--headless-check`), physics' eleven demos, sandbox, Mayhem, island, falling sand, logo, terraformer, ultra-res,
  and the scene editor's suites (74 pass; `place with nothing open` fails on both backends, as
  [component-attachments](component-attachments.md) records), its new-scene suite and Save Image. `VR_SELFTEST`
  is V6's. `ctest -L net` in `build-vk` (the multiplayer, party and playground processes) passes.
- **Speed**, 2560x1440, validation off, two rounds each: film on the Evertides Mall bench 16.65 ms on bgfx,
  14.46 ms on Vulkan (the G-buffer 4.35 -> 2.70); the island (`ISLAND_BENCH=1 --seed 42`, the same world and pose
  on both) 20.1-22.0 ms on bgfx, 16.7-16.9 ms on Vulkan (the G-buffer 7.2-8.9 -> 4.8). The island bench reads a
  build folder's own `settings.json` and saved world, so two folders compare only with the same ones.
- The GPU check reads through `readback` on the RTX 3070, the Intel iGPU and lavapipe; the Mesa results are V3's
  (pt-reference's clouds, #48).
- Not checked here: the RTX 4070 SUPER on Windows (the plan's Testing row), which needs that machine.

**V6 (2026-12-18).** The RmlUi renderer on Vulkan (V6.1, V6.2) and XR on the Vulkan backend with no patch (V6.3-V6.5).

- **The UI**: `user_interface` on Vulkan against bgfx at frame 400 (`UI_CAPTURE_AT`; the menu opens in real seconds,
  so frame 90 differs): pass, mean 0.0021%, the largest difference (84/255) in the fps counter only; validation and
  synchronization validation clean. The island demo's HUD at `--seed 42` matches (the compass mean 1.86/255, the
  hotbar 0.54/255; the scene around it runs on the clock) and `ISLAND_SELFTEST` passes. The falling-sand demo's
  UI draws, validation clean (its tool glyphs are missing from its font on both backends: known-latent #49).
- **VR without a headset** (`PROJV_XR_SIMULATE=1 VR_SELFTEST=1`, the RTX 3070, validation on): 20 of 20 with
  film-fast, basic and film, under synchronization validation, with `PROJV_XR_SIMULATE_SWAY=1` and with
  `--foveation 0`; nothing reported. The captured eyes (read back from the eyes' images) show the arena, the
  strokes, the menu and the pointer. `VR_BENCH`: film-fast 4.2 ms GPU an eye, 11.3 ms a frame for both eyes and the
  window (the xr plan measured 5.5 and 11.5 on bgfx with film, at another scene).
- **Through WiVRn and the Quest 3** (wired, the runtime's manifest named by `XR_RUNTIME_JSON`): the runtime made the
  device on the RTX 3070, the swapchains wrapped (3 images an eye), and `VR_SELFTEST` passes 20 of 20 with validation
  clean; the capture, read back from the runtime's own image, is right. It ran at 19 ms a frame against 72 Hz's 13.9,
  for two reasons. Each eye is a GPU frame, so with two frames in flight each eye's frame waited for the other's:
  a headset asks for four now (`gpu::vk::setFramesInFlight`, D7's two displayed frames). And the VR example drew a
  third frame every headset frame with the basic renderer, falling through to its flat set-up when film drew the eyes
  (in the bgfx build too). With both fixed: 13.89 ms through WiVRn, held at 72 Hz, 4.4 ms GPU an eye; simulated,
  8.5 ms a frame (11.3 before). In the headset the user found it looks right (2026-12-19); their session held
  13.89 ms a frame (worst 15.8), 3.2 ms GPU an eye.
- `ctest --preset dev`, `vulkan`, `gpu`, `gpu-bgfx`, the docs test, and `ctest -L net` in `build-xr` pass.

**V7 (in progress).** *Commit 1 (2026-12-19):* stb (`external/stb`, pinned) in place of bimg outside the bgfx
backend: the UI decodes its images with stb_image (static, beside the programs' own copies), the scene editor's Save
Image and bench capture, the logo demo and the two labs write PNGs with stb_image_write, and `projv_imgdiff`, the GPU
check and the examples read `${PROJV_STB_DIR}`. bx and bimg are included by nothing outside the bgfx backend now (the
`layering` test). glslang, SPIRV-Tools and SPIRV-Headers are submodules at `vulkan-sdk-1.4.370.0`, used from commit 2:
bgfx.cmake's targets of the same names are in the tree until then. Checked: both trees build and pass `ctest`; the user
interface matches across backends, the island's hotbar icons decode as before, the logo demo and the mountains lab
write their PNGs.

*Commit 2 (2026-12-19): bgfx removed, the shaders ported, and the docs and CI with them* (V7.1's commits 2 and 3 in
one: the docs test checks links into files that went):
- The shaders' text was ported once (V7.2): each entry shader declares its inputs and outputs at the semantic's
  location, its fragment outputs (`pjv_FragColor`, `pjv_FragData[N]`) and the predefined uniforms it reads, and
  includes `pjv_compat.glsl`; the 15 `varying.def.sc` went. A variant that includes another entry shader declares
  nothing of its own; the scene editor's `albedo.frag`, included by `albedo_low.frag` and `reconstruct.frag` with
  outputs of their own, declares its five only when it is the entry. `projv_glslc` lost its port (and
  `--varyingdef`, `--port`, the bgfx `.bin` reader in `--reflect`).
- Checked against the last build before the port: 181 of the 182 renderer shaders and all 14 embedded engine shaders
  compile to the same bytes, with glslang 16.7 in place of bgfx.cmake's; the one that differs (the editor's
  `albedo_low.frag`, which includes `albedo.frag` and declares its own outputs) has the same interface (`--reflect`).
- Gone: `src/graphics/bgfx/`, `imgui_bgfx.cpp`, `render_bgfx.cpp`, the bgfx half of `interfaces.h`, the
  bgfx, bx, bimg and bgfx.cmake submodules (their folders are left on disk, untracked), the frame-timer patch,
  shaderc in `ProjectVShaders.cmake` (no `PROFILE`), `PROJV_RENDER_BACKEND`, `PROJV_BGFX_STAGING_MB`,
  `caps().shaderExtension`, the `vulkan`, `windows-vulkan` and `gpu-bgfx` presets, and CI's separate Vulkan job.
  HLSL-only branches in three shader files went with it.
- `PROJV_BGFX_STAGING_MB` had sized the pool's flush budget: gone, the budget read as zero and a flush uploaded one
  blob, which `gpu_pool_copied` caught. It is a constant now, the same 96 MB.
- glslang, SPIRV-Tools and SPIRV-Headers build from `external/` without their tools and tests (or come from
  `find_package(glslang)`); `projv_glslc` is installed as `ProjectV::projv_glslc`.
- Checked: a fresh `dev` tree builds; `ctest --preset dev` (`layering`, `shader_library` on projv_glslc alone,
  `install_consumer`, the docs test), `gpu` (all six), Voxel Mayhem's and the island's self-tests, the `xr` tree and
  the simulated VR self-test (20 of 20).
