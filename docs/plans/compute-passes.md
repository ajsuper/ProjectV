# Compute passes

Status: **done** (2026-12-19): C1 and C2 built; C3 kept (restir-pt reflections 3x); C4 measured and not kept. Proposed 2026-12-19. The first of the Vulkan plan's V8 items ([vulkan-backend.md](vulkan-backend.md)):
what the port was for, measured against the fragment path and kept where it wins.

## Why

Every pass is a fullscreen fragment shader today. A GPU runs pixels in groups (32 on NVIDIA), and a group
lasts as long as its slowest pixel. A pass where only some pixels trace pays for all of them. In film,
1/4 of the pixels tracing cost 2.8 ms, 1/16 cost 1.5 ms, and none 0.14 ms (2560x1440). The fix then was a
quarter-resolution pass of its own (`gi_candidate`); that works only when the tracing pixels fall in a
fixed pattern.

A compute pass can **compact** its rays: one pass appends the pixels that need a ray to a list, the next
traces the list in full groups, and its cost follows the number of rays. Compute also offers groupshared
memory (blurs, denoisers, bloom read their neighbours once per group, not once per pixel) and, later,
async compute (V8).

Expected, and to be measured: 2-4x on passes whose rays depend on the pixel (shadows from some surfaces,
reflections from glossy ones, sky pixels that trace nothing). Little on full-screen primary rays.

## Decisions

| # | Decision | Why |
|---|---|---|
| D1 | **A pass in `render.json` may be compute**: `"kind": "compute"` (default `"fragment"`, so every renderer folder keeps working). Its shader is a `*.comp` beside the others, compiled by `projv_compile_shaders` with `--type c` | Renderers are data; a compute pass is one more kind of pass, not a new system |
| D2 | **It reads as a fragment pass does**: the same sampler slots (inputs 0-8, the scene 9-15), the engine's uniforms, `pjv_compat.glsl`. **It writes its output framebuffer's textures as storage images**, image *i* at binding `PJV_OUTPUT_BINDING + i`, declared with a macro (`PJV_OUTPUT(0, rgba16f, colour)`) and written with `imageStore` | Shader-library code (`pjvRaySceneIntersect`, the camera) runs unchanged in both kinds; only the write differs |
| D3 | **The engine decides the group size and the dispatch**: 8x8 groups covering the output, `gl_GlobalInvocationID.xy` the pixel; the shader checks it is inside `passTargetRes` | One rule, and the output's size already lives in the pass |
| D4 | **A texture a compute pass writes is created with storage use**, found from `render.json` at load. A format with no storage support on the device (`R1`, `RGB8`) is refused when the renderer loads, with the texture named | Known at load; failing at draw time would be silent |
| D5 | **Buffers, for compaction**: `resources.json` may declare `"buffers"` (`bufferID`, `name`, `elements`: a count or `"pixels"` x a scale, `stride` in bytes). A pass lists `"bufferIDs"`; they bind as storage buffers in order. A pass may set `"dispatchIndirect": bufferID`: its group counts are that buffer's first three words, written by an earlier pass. `"clear": true` zeroes a buffer at the frame's start | Mechanism, not policy: a renderer writes its own append (an `atomicAdd` on a counter) and its own trace; the engine only binds, clears, orders and dispatches |
| D6 | **Barriers stay derived** (V3's rule): the backend sees what each dispatch reads (samplers, buffers) and writes (storage images, buffers) and orders it, as it does for draws | Nobody writes a barrier by hand |
| D7 | **Kept where it wins.** A pass moves to compute only with a measured gain at the film budget's reference view, and the same image within the shader library's tolerance (`projv_imgdiff`) | The fragment path is not broken; the point is speed |
| D8 | **`gpu::` gains** `createComputeProgram(Shader)`, `Buffer`, `createBuffer`, `setImage(stage, texture)`, `setBuffer(stage, buffer)`, `dispatch(view, program, groups)`, `dispatchIndirect(view, program, buffer)`. A view's dispatches run before its draws | The seam keeps everything Vulkan behind it, as D2 of the Vulkan plan asks |

## Milestones

| | What | Done when |
|---|---|---|
| **C0** | **Measure first.** Per-pass GPU ms for film, restir-pt and the voxel renderer at 2560x1440 (Evertides Mall `--look -481.5,73.5,458.5,-491.5,68.5,418.5`, Quilez Security, Cave), and which passes trace for some pixels only. Recorded here | A table of candidates, ranked by ms that compaction or groupshared memory could save |
| **C1** | **Compute passes.** `projv_glslc --type c`; `gpu::` dispatches; storage images; barriers; `"kind": "compute"`; the docs (renderer folder, write a renderer, the shader library). A compute version of the basic renderer's pass in `tests/gpu/` | `gpu_basic_compute` matches `basic.tga`; validation clean |
| **C2** | **Buffers and indirect dispatch.** D5, and an example of compaction in `tests/gpu/`: one pass appends the pixels of one half of the screen, the next traces them | The GPU test matches its reference; a buffer cleared, appended, dispatched from |
| **C3** | **The first renderer pass, measured.** The top candidate from C0 (likely a shadow or bounce trace in film or restir-pt), moved to compaction | Kept with its ms, or reverted with the numbers recorded here |
| **C4** | **Groupshared memory** for one filter pass (film's bloom or restir-pt's denoise), if C0 shows them worth it | Same rule as C3 |

Each milestone is its own commit, with `ctest --preset dev` and `gpu` green.

## C0: what was measured (2026-12-19)

RTX 3070, 2560x1440, the gallery's `--bench` (frames 120..360), `build-v7` (Vulkan, after V7). Mall: Evertides Mall
`--look -481.5,73.5,458.5,-491.5,68.5,418.5`, `GALLERY_SUN=-12`. Quilez: Quilez Security's default framing.

| Renderer, view | Frame | The passes over 1 ms |
|---|---|---|
| film, mall | 14.70 | gbuffer 2.56, reconstruct 2.00, gi_spatial 1.52, gi_candidate 1.04, shadow_soft 1.02 |
| film, Quilez | 23.31 | **gbuffer 11.19**, reconstruct 1.86, shadow_soft 1.74, normal_blur 1.15 |
| restir-pt, mall | 18.16 | sample 4.15, **reflect 2.60**, spatial 2.44, gbuffer 2.68, reconstruct 2.00 |
| restir-pt, Quilez | 22.88 | sample 7.15, **reflect 3.56**, spatial 2.92, gbuffer 2.29, reconstruct 1.84 |
| fast, mall | 6.25 | gbuffer_shade 2.74, reconstruct 1.95 |

(The old bgfx build, same Quilez view: film 27.88 ms, its gbuffer 14.93. The Vulkan port did not make it slower.)

What each candidate is:

| Pass | Kind of cost | Fits |
|---|---|---|
| restir-pt `reflect` | One or two rays, only for glossy, mirror and water texels; the rest wait for them | **Compaction: C3's first target.** Film splits the same job into a screen pass and `reflect_trace` (0.14-0.74 ms) |
| film `gbuffer` on Quilez | A loop whose length is per pixel: water pixels trace on through the water (`FILM_WATER_STEPS`), leaves cast `FILM_FOLIAGE_RAYS` sun rays | Compaction: the camera ray for all, the water and foliage rays compacted. Its state is wide; second target |
| `gi_spatial`, restir-pt `spatial` | One visibility ray, only where a neighbour's sample won | Compaction |
| restir-pt `sample` | Paths at a sixteenth of the pixels, every texel of its own pass traces | Little: already a pass of its own at its resolution |
| `reconstruct` (every renderer, ~2 ms), `normal_blur`, `shadow_soft`, sky filters | Bound by texture reads of a neighbourhood | Groupshared memory (C4) |

## C1 as built (2026-12-19)

| Piece | What |
|---|---|
| `projv_glslc --type c` | A `*.comp` compiled as a compute shader with `PJV_STAGE_COMPUTE` defined; its uniforms in a block at binding 1, as a fragment shader's. `--reflect` lists `image name slot` and `buffer name slot` |
| `pjv_compat.glsl` | `PJV_OUTPUT(i, format, name)` (and `PJV_UOUTPUT`, `PJV_IOUTPUT`): a write-only storage image at binding 18 + *i* (`IMAGE_BINDING`, after the 16 sampler stages); `PJV_BUFFER(i)` at 26 + *i*, for C2. The 8x8 `local_size` |
| `pjv_engine.sc` | `pjvComputePixel(out pixel, out uv)`: the invocation's texel and the uv a fragment pass sees there; false past the edge |
| `gpu::` | `createComputeProgram`, `setImage`, `dispatch(view, program, x, y, z)`, `formatStorable`, `TextureFlags::Storage`, `FrameStats::counts.computes` (D8 without the buffers, which are C2's) |
| Backend | A compute pipeline made with the program; dispatches recorded after a view's copies and callbacks and before its draws, each one after a barrier batch of its own (`SAMPLED_COMPUTE`, `STORAGE`: `GENERAL`, written); push descriptors as for draws |
| Loader | `"kind"` read in `loadRenderPasses`; the textures of a compute pass's framebuffer get `Texture::storage`, so `constructTextures` makes them `Storage`; a compute pass with output -1 is an error and draws nothing (open question 1: no) |
| Test | `tests/gpu/renderers/basic-compute`: `basic.frag` as a compute pass, then a fragment pass copying it to the window. `gpu_basic_compute` matches `refs/basic.tga` (largest difference 1/255) on the RTX 3070 and on llvmpipe, validation clean |

## C2 as built (2026-12-19)

| Piece | What |
|---|---|
| `gpu::` | `StorageBuffer` (not `Buffer`, D8: the backend's own `vk::Buffer` would clash with it), `createStorageBuffer(bytes, name)` (zeroed), `updateStorageBuffer` (written at the frame's start, after its texture uploads), `storageBufferSize`, `setStorageBuffer(slot, buffer)`, `dispatchIndirect(view, program, args, offset)`, `destroy` |
| Backend | Buffers at binding 26 + *i*; a block whose members are all `readonly` is read only. Buffer barriers derived as images' are (`BUFFER_READ`, `BUFFER_WRITE`, `BUFFER_INDIRECT`, `BUFFER_COPY_DST`), in the same batch |
| Loader | `"buffers"` in resources.json (`bufferID`, `name`, `elements` a count or `"pixels"`, `stride`, `clear`), a compute pass's `"bufferIDs"` and `"dispatchIndirect"`; a fragment pass naming either, or an undeclared buffer, is refused. D5's `"clear": true` became a list of uints, since an indirect dispatch's count needs `(0, 1, 1)`, not zeros |
| Per frame | `performRenderPasses` sizes each `"pixels"` buffer to the largest output of the passes using it (made again when that grows), then writes each buffer's `clear` |
| Test | `tests/gpu/renderers/compaction`: `classify.comp` draws three pixels in five and lists the rest, adding a group every 64th; `trace.comp`, dispatched indirectly, draws the list. `gpu_compaction` matches `refs/basic.tga` on the RTX 3070 and llvmpipe, synchronisation validation clean. Both test renderers share `renderers/shared/basic_shade.sc` |

## C3: restir-pt's reflections, kept (2026-12-19)

`reflect.frag` became `reflect.sc` (the texel's work: `restirReflects`, `restirReflect`) and two compute passes:
`reflect_classify.comp` writes zeros where a texel reflects nothing and lists the rest (`reflectArgs`, cleared to
`(0, 1, 1, 0)`; `reflectTexels`, a uint a pixel); `reflect_trace.comp`, dispatched from `reflectArgs`, runs the
list. The fragment pass was then removed. RTX 3070, 2560x1440, `--bench`:

| View | Fragment `reflect` | `reflect_classify` + `reflect_trace` | Frame |
|---|---|---|---|
| Evertides Mall (`GALLERY_SUN=-12`) | 2.62 | 0.05 + 0.83 = **0.88 (3.0x)** | 18.18 → 16.26 |
| Quilez Security (water fills the view) | 3.57 | 0.05 + 3.08 = 3.13 (1.14x) | 22.85 → 22.57 |
| Evertides Mall, `--preset performance` (screen-space) | 0.17 | 0.09 + 0.04 = 0.13 | 4.76 → 4.72 |

Every capture matches the fragment pass's (`projv_imgdiff`, largest difference 1/255, as two runs of one build),
and synchronisation validation is clean. The gain follows how scattered the reflective texels are: on the mall's
floors a warp held a few, and waited for them; where water covers the screen nearly every texel traces anyway.
Voxel Mayhem, the terrain generator and the island demo draw with the same folder, and `MAYHEMTEST` passes.

## C4: groupshared memory, measured and not kept (2026-12-19)

Film's `reconstruct` (2.01 ms at the mall view: each output pixel reads a 3x3 window of half-resolution texels
from four textures, and its comment says it is bound by those reads) as a compute pass whose 8x8 groups read their
window once into groupshared memory (12x12 texels at most; the textures where a window is larger). The image matched
(largest difference 5/255, from `texelFetch` against the fragment pass's sampling at texel centres). It was slower:

| Form | ms |
|---|---|
| Fragment (as it is) | **2.01** |
| Compute, the window in groupshared memory (9 KB a group) | 3.38 |
| Compute, the same shader reading the textures (the 9 KB still declared) | 3.45 |
| Compute, reading the textures, no groupshared memory | 3.07 |

So on this GPU the compute form of a whole-screen filter costs half as much again, and sharing its reads did not win
that back. Not pursued for the other filters (`normal_blur`, `shadow_soft`, the sky's). The register counts
(`VK_KHR_pipeline_executable_properties`) would say why; not looked at.

## What C0's other candidates turned out to be

* **Film's `gbuffer` on Quilez Security (11.13 ms)**: its rays through water cost 8.8 ms of it (2.34 without
  them, 1.29 with neither water nor the sun's rays; foliage's extra sun rays nothing there). Each water ray asks
  the scene again from the camera for the nearest hit beyond the water so far (film-water D3: an origin inside a
  voxel reads as a hit at 0). Water covers most of that view, so compaction has little to group; the lead is a
  cheaper march through water, which is film's design, not this plan's.
* **`gi_spatial`, restir-pt's `spatial`**: their rays sit inside the reservoirs' merge loops; compacting them means
  carrying a reservoir between two passes. Not attempted.

`multiPass` (open question 2) works on a compute pass as on a fragment one: nothing in the loop tells them apart
but the last call.

## Estimate

C1 is about one Vulkan milestone of work (half a day to a day); C2 half a day; C3 and C4 half a day
each, most of it measuring.

## Open questions

1. *(Settled in C1: no.)* Does `"kind": "compute"` read the window (`frameBufferOutputID: -1`)? The swapchain image needs storage use,
   which not every surface format offers. Proposed: no; a compute pass writes a framebuffer, and a fragment
   pass copies it out.
2. *(Settled in C1: yes.)* `multiPass` on a compute pass: the same meaning (the pass runs again, its number in a uniform)? Proposed: yes.
