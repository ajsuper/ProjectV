# Ray queries (a prototype)

Status: **in progress** (Q1 built 2026-12-19). One of the Vulkan plan's V8 items ([vulkan-backend.md](vulkan-backend.md)), as an
experiment: does the GPU's ray-tracing hardware make our rays cheaper? Kept only if it does.

## Why

The scene is traced in software: a ray walks the scene's chunks (a BVH for loose chunks, cells for a grid),
then each chunk's tile table, region to block to brick to voxel (`pjv_scene.sc`). RT cores walk a
bounding-volume hierarchy in fixed-function hardware. They are built for triangles; our scene is boxes, which
the hardware hands back to the shader one candidate at a time (`VK_KHR_ray_query`, procedural AABBs). Whether
that beats our own walk is the question.

Where it could win: long rays through mostly empty space (shadows, sky, bounces), where most of our cost is
skipping chunks and empty blocks. Where it likely does not: primary rays that hit something near, and dense
scenes where every block is a candidate. It costs VRAM (the hierarchy) and rebuild time on every edit, which
matters in an engine built around breaking things.

Here: the RTX 3070 and llvmpipe offer ray queries; the Intel iGPU does not, so it keeps the software path and
tests the fallback.

## Decisions

| # | Decision | Why |
|---|---|---|
| R1 | **Invisible to programs.** The engine builds the acceleration structures from the voxel pool, as it builds the chunk headers: a bottom level per blob, a top level over the chunks. Nothing in a program or a renderer folder changes; a shader asks for the scene's hit as before | The same rule the user set for an occupancy volume: no second structure for a developer to manage |
| R2 | **Bottom level per blob, its boxes the occupied blocks** (16³ voxels), and a switch for bricks (4³) to compare. A chunk is an instance of its blob's bottom level, with the chunk's transform; blobs shared by chunks are shared here too | Instancing is what the hardware does well, and it is our copy-on-write blob model already |
| R3 | **Inside a box the shader marches as now**: the candidate block's tile table, from the hardware's entry point, with the existing block-level march. Confirmed hits commit; the nearest wins | Only the walk to the block moves to the hardware; materials, LOD and hits stay one code path |
| R4 | **Opt-in while a prototype**: `caps().rayQuery`, built only when asked (`PROJV_RAY_QUERY=1`, or `GPUData` asking for it), and a shader define (`PJV_SCENE_RAY_QUERY`). Anything it does not handle yet takes the software path: transparency, refraction, animation, envelopes | A prototype must not change any image or cost by default |
| R5 | **Measured by a bench of its own**: one harness tracing primary, shadow and bounce rays over a fixed scene, both ways, in ms and in hits (the same voxel, within float tolerance), at 2560x1440 | Renderers mix ray kinds; the harness separates them |
| R6 | **Kept if a ray kind is at least 1.3x faster** at the reference views, rebuild cost included (a Voxel Mayhem break: rebuild ms per broken blob). Otherwise the numbers are recorded here and the code is removed | A prototype that loses is still worth its numbers |

## Milestones

| | What | Done when |
|---|---|---|
| **Q1** | **The backend.** `VK_KHR_acceleration_structure` and `VK_KHR_ray_query` enabled where offered; `caps().rayQuery`; `gpu::` bottom levels from boxes, a top level from instances, built on the GPU, bound to a shader as `accelerationStructureEXT`. `projv_glslc` compiles `GL_EXT_ray_query`. A GPU test: a few boxes, rays cast at them, the hits read back (llvmpipe and NVIDIA) | The test passes on both; the iGPU reports no ray queries and skips it |
| **Q2** | **From the pool.** Bottom levels built from each blob's tile table when it is uploaded, rebuilt when its voxels change; the top level each frame from the chunks' transforms. Its memory in `voxelMemoryStats` | The structures follow a scene being edited and streamed (Voxel Mayhem's self-test with it on) |
| **Q3** | **The shader path and the bench.** `pjvRaySceneIntersect` behind `PJV_SCENE_RAY_QUERY`; the R5 harness | Same hits as the software path; ms per ray kind, block and brick boxes |
| **Q4** | **The verdict.** R6, recorded here with the numbers | Kept behind its switch, or removed |

## Q1 as built (2026-12-19)

* **Device** (`vk_device.cpp`): with `PROJV_RAY_QUERY=1`, where the device has `VK_KHR_acceleration_structure`,
  `VK_KHR_ray_query` and `VK_KHR_deferred_host_operations`, they are enabled with buffer device addresses (and
  VMA's flag for them), and `caps().rayQuery` is true. Otherwise none of it is: the device is made as before. Asked
  for where it is not offered: a warning, and the software path.
* **Backend** (`vk_rays.cpp`, all of it in one file so Q4 can remove it whole): `createRayBoxes(boxes)` (a bottom
  level of opaque procedural AABBs), `createRayScene()`, `updateRayScene(scene, instances)` (3x4 transform, a
  24-bit custom index, the bottom level), `setRayScene(scene)` for the next draw or dispatch. The structures
  are built at the start of the frame that made or changed them, after the uploads, in one batch: bottom levels,
  a barrier, top levels, a barrier to the shader stages, with one scratch buffer sliced per build. A top level
  is made for half as many instances again as it was given, and its instance array is per frame in flight.
* **Shaders**: `PJV_RAY_SCENE(name)` (binding 34). `projv_glslc` compiles a shader naming `GL_EXT_ray_query` as
  GLSL 4.60 (ray queries need it), the rest as 4.50. Reflection takes an acceleration structure at 34 only
  where ray queries are on, so a shader using one fails to load elsewhere, by name.
* **Test**: `gpu_rays` (`tests/gpu/gpu_rays.cpp`, `rays/rays.comp`): two bottom levels (two boxes, one), three
  instances (one scaled 2x), 64x64 rays straight down, every texel's instance, box and distance equal to the
  CPU's; then an instance taken out. Passes on the RTX 3070 and llvmpipe, validation clean; the Intel iGPU
  skips (77). An instance's id (`rayQueryGetIntersectionInstanceIdEXT`) is its place in the list given, so
  anything a shader must look up per instance goes in the custom index.

## Estimate

Two to four days: Q1 a day (new to this engine: acceleration structures, their scratch memory and
build barriers), Q2 a day (keeping them current under edits and streaming is most of it), Q3 and Q4 a day.

## Open questions

1. Grids: an instance per chunk is millions for a world-scale grid. Proposed: the prototype measures loose-chunk
   scenes (the gallery's maps, Voxel Mayhem), and a grid stays on the software path unless the result is good.
2. LOD: the software path coarsens far rays (`pjvQueryLinearLOD`). The prototype's boxes are full detail; a far
   ray marching full-detail blocks may lose what the hardware won. Measured, not guessed.
