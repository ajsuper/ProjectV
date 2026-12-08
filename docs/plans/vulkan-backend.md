# Vulkan backend: drawing without bgfx

Status: **proposal**, 2026-12-08. Not agreed; nothing built.

Asked for: how much bgfx limits the engine, and whether drawing with Vulkan directly would be worth it,
given that the work is done by AI rather than by one person over months.

## Why

bgfx draws everything today: Vulkan on Linux and Windows, Metal on macOS. It has cost the engine in ways
measured in this repo:

| Limit | What it did |
|---|---|
| No sparse residency, no buffer device address, and no way to hand it a texture we made (`overrideInternal` and `getInternal` are empty in `renderer_vk.cpp`) | The voxel pool grows by copy, so a step at a time it stops at two thirds of free memory; two banks with a split; 3 GB a texture (bgfx keeps a texture's size in 32 bits). [scene-optimization](scene-optimization.md) D10 revised works round it by holding the whole budget |
| Sixteen texture stages | Envelopes packed into the pool to save a stage; a cap on a pass's inputs (`constructedRenderer.h`) |
| `readTexture` waits for the GPU to go idle | Lag spikes: nothing reads back from the GPU |
| Its frame timer segfaults on NVIDIA | `cmake/patches/bgfx-frame-timer-opt-in.patch` ([known-latent-issues](known-latent-issues.md) #25) |
| `TextureVK::create` ignores a failed allocation | #32, #33 |
| Uniforms are vec4, mat3 or mat4 | `graphics/type_mapping.h` |
| shaderc | No unsigned array sampler macro (`pjv_voxel_pool.sc`) |
| A fixed per-frame staging buffer | Past it, every texture update allocates device memory (`PROJV_BGFX_STAGING_MB`) |
| OpenXR needs the device, queue and images | `cmake/patches/bgfx-vulkan-hooks.patch` |
| No ray queries, subgroup operations, async compute, bindless | Never available. The renderers are all fragment passes (no compute dispatch in the engine or examples) |

The last row is the one that matters most for a voxel ray marcher on RTX hardware: ray queries over block
and brick AABBs to skip empty space, compute with ray compaction (a pass that traces a sixteenth of its
pixels costs about as much as one that traces a quarter today), and bindless resources.

What it does **not** buy by itself: speed (a straight port draws at the same speed; the gains come from
using what it opens), or an end to the NVIDIA crashes, several of which are in the driver.

## Decisions

**D1. Vulkan 1.3 only, through a thin layer of our own** (`graphics/gpu/`), covering what the engine uses:
buffers, images, samplers, fullscreen and compute passes, render targets, uploads, readback, the
swapchain, timers. Dynamic rendering, synchronization2, timeline semaphores, descriptor indexing, buffer
device address. *Why:* every platform that runs the engine today runs Vulkan except macOS; a general RHI
is the work bgfx already is, and what we want is what bgfx does not give.

**D2. macOS through MoltenVK.** *Why:* macOS is "not verified recently" (README); MoltenVK runs Vulkan 1.3
subsets well enough for the fragment and compute paths. Sparse residency and ray queries are optional
features, checked at start, with fallbacks (D4).

**D3. VMA for memory**, and the budget read from `VK_EXT_memory_budget` directly. *Why:* exact control
of every allocation is the point; VMA is the standard, MIT-licensed, one header (a submodule, per the
repo's rule).

**D4. The voxel pool on sparse memory, one flat range.** A buffer (or image array) reserved at the
largest size, its pages bound with `vkQueueBindSparse` as the pool fills and unbound as it empties. No
banks, no split, no copy, and the pool gives memory back. Fallback where sparse binding is missing: the
pool as today (budget shares, D10 revised). *Why:* this is the cap that started the question.

**D5. Shaders stay GLSL, compiled by glslang to SPIR-V at build time**, `.sc` ported mechanically
(`SAMPLER2D` and friends to plain declarations, `$input`/`$output` to `layout(location)`), and uniforms
as uniform buffers and push constants. *Why:* the dialect is GLSL with macros; 263 shaders port by
script, then by hand where a macro hides a quirk.

**D6. Both backends side by side until each renderer matches.** `PROJV_RENDER_BACKEND=bgfx|vulkan`, the
renderer folders (`resources.json`) unchanged, and each renderer checked with `projv_imgdiff` against
bgfx before it counts as ported. bgfx goes when the last one matches. *Why:* the renderers are
data-driven, so one new backend serves all of them, and the old one is the reference.

**D7. Validation and synchronization validation on in every dev run during the port.** *Why:* Vulkan
mistakes are GPU hangs, and this machine has hard-crashed on them; the Windows CI has no GPU, so runs on
a real GPU are the test.

## Milestones

| | What | Done when |
|---|---|---|
| V0 | Device, swapchain, frame loop, ImGui; `hello_voxel` with the basic renderer | It draws, validation clean, on Linux and Windows |
| V1 | The pass graph from `resources.json`: render targets, fullscreen passes, uniforms, the scene's textures | The gallery's `fast` matches bgfx within imgdiff's tolerance |
| V2 | The voxel pool on sparse memory (D4), uploads through VMA staging, streaming | The ultra-res demo reaches its budget with no copy; the pool shrinks when the camera leaves |
| V3 | Every renderer: film, restir-pt, pt-reference, the demos' renderers, mountains, santa_fe | Each matches bgfx; frame times no worse |
| V4 | RmlUi, OpenXR without a patch, screenshots, readback without a stall | Every example and demo runs; VR on WiVRn |
| V5 | bgfx removed; the docs and CI follow | The tree builds without it; Windows CI green |
| V6 | What it was for: compute tracing with ray compaction, ray queries over block AABBs, bindless | Measured, each against the fragment path |

## Open questions

1. Metal: is MoltenVK enough, or does macOS go?
2. D3D12 on Windows: not needed while Vulkan works there; agreed?
3. The pool as a sparse buffer (buffer device address, no 4 GB texture cap, any layout) or a sparse image
   array (as the shaders read it now)?
4. Ray queries need hardware RT; the fragment path stays for GPUs without it. How long?
