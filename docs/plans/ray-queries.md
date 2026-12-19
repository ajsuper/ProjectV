# Ray queries

Status: **done** 2026-12-19: **asked for per query** (`pjvQueryRTCores`, [Q5](#q5-asked-for-per-query-and-restir-pt)), on where the
device has ray queries. Bounce rays 1.35x and 1.99x faster at the reference views, camera rays 0.81x and 1.38x;
130-180 MB of structures. restir-pt's bounce passes use it: frames 7% and 25% faster at the reference views. One of the Vulkan plan's V8 items ([vulkan-backend.md](vulkan-backend.md)), as an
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
| R7 | **Asked for per query, with its fallback built in** (Q5, after the verdict; replaces R4): `pjvQueryRTCores(q, true)`, two compiled variants chosen at load, on by default where the device has them, the scene built only while a shader reads it | The user's call: a developer asks for the RT cores where they pay, and nothing else changes for anyone |
| R6 | **Kept if a ray kind is at least 1.3x faster** at the reference views, rebuild cost included (a Voxel Mayhem break: rebuild ms per broken blob). Otherwise the numbers are recorded here and the code is removed | A prototype that loses is still worth its numbers |

## Milestones

| | What | Done when |
|---|---|---|
| **Q1** | **The backend.** `VK_KHR_acceleration_structure` and `VK_KHR_ray_query` enabled where offered; `caps().rayQuery`; `gpu::` bottom levels from boxes, a top level from instances, built on the GPU, bound to a shader as `accelerationStructureEXT`. `projv_glslc` compiles `GL_EXT_ray_query`. A GPU test: a few boxes, rays cast at them, the hits read back (llvmpipe and NVIDIA) | The test passes on both; the iGPU reports no ray queries and skips it |
| **Q2** | **From the pool.** Bottom levels built from each blob's tile table when it is uploaded, rebuilt when its voxels change; the top level each frame from the chunks' transforms. Its memory in `voxelMemoryStats` | The structures follow a scene being edited and streamed (Voxel Mayhem's self-test with it on) |
| **Q3** | **The shader path and the bench.** `pjvRaySceneIntersect` behind `PJV_SCENE_RAY_QUERY`; the R5 harness | Same hits as the software path; ms per ray kind, block and brick boxes |
| **Q4** | **The verdict.** R6, recorded here with the numbers | Kept behind its switch, or removed |
| **Q5** | **Asked for per query** (R7), and restir-pt's bounces using it | restir-pt's frames measured both ways; the images the same by eye |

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

## Q2, Q3 as built (2026-12-19)

* **What the hardware is given: bricks.** A bottom level per blob, a box per occupied 4^3 brick. To leave the shader
  no table to look a box up in, the boxes are grouped a geometry per 16^3 cell of the blob's tile table block grid
  (x fastest): an occupied block's 64 bricks (x fastest, the empty ones inactive: a NaN minimum, which Vulkan skips),
  an empty block's none. A candidate's geometry index is its block, its primitive index its brick. Block boxes
  (R2's other half, the primitive index the block) were measured first and lost everywhere (below); removed.
* **What is in the top level: every chunk** (`syncRayScene`, `gpu_interface.cpp`): the loose ones and every chunk a
  grid cell draws (the cell map's), each its blob's bottom level placed as its header places it (voxel units to the
  world: rotation times scale / resolution, then the position), its custom index the header. Remade when the loose
  list's signature or the cell map changes; a bottom level when its blob's content stamp does. Open question 1's
  answer: grids are in it. Loose chunks alone left the grids' march in software and gained nothing (the mall is
  381 loose chunks and 9,587 in grids).
* **Memory** (`vk_rays.cpp`): a bottom level's boxes are freed once it is built; builds run in batches sharing a
  64 MB scratch; every bottom level is compacted when its compacted size comes back (that frame slot's next
  turn), and the top levels are rebuilt then, as its address moved. Top levels keep their instance list on the
  CPU and resolve the addresses as they are built.
* **The shader** (`pjv_scene.sc`, `PJV_SCENE_RAY_QUERY`): the loose walk and the grid march are replaced by one
  `rayQueryEXT` loop. Each candidate brick is marched by the existing DDA (`pjvMarchRayThroughTree64_DDA`, still
  one call site), clipped to the brick, from the hardware's object-space ray (already in the chunk's voxels; only
  divided back to a unit direction). A hit is handed back (`rayQueryGenerateIntersectionEXT`), which prunes the
  search beyond it; occlusion rays stop at the first (`gl_RayFlagsTerminateOnFirstHitEXT`). The winner alone is
  taken back to the world, after the walk. Transparency and animation keep the software walk.
* **The bench** (R5): the gallery's `ray-bench` and `ray-bench-rq` folders, compute passes casting camera, shadow
  (to the sun) and bounce (cosine-weighted) rays, one kind a pass. Both draw the same image: largest pixel
  difference 67/255 at 0.0002% of the pixels, the rest equal. The gallery's `--bench` line gained the frame's
  upload time (builds included).

## Q4: the verdict (2026-12-19)

RTX 3070, 2560x1440, ms of GPU (two runs each, within 0.1 ms):

| View | Rays | Software | Ray queries, bricks | |
|---|---|---|---|---|
| Evertides Mall (`--look`, GALLERY_SUN=-12) | camera | 2.99 | 3.68 | 0.81x |
| | shadow | 3.32 | 3.43 | 0.97x |
| | bounce | 13.10 | 9.70 | **1.35x** |
| Quilez Security (its framing) | camera | 2.80 | 2.03 | **1.38x** |
| | shadow | 2.85 | 1.96 | **1.45x** |
| | bounce | 17.28 | 8.68 | **1.99x** |

How it got there, at the mall (camera / shadow / bounce):

| Step | ms |
|---|---|
| Loose chunks only, block boxes | 2.95 / 2.70 / 12.96 |
| Every chunk, block boxes | 4.75 / 4.26 / 15.37 |
| ... boxes only, nothing marched (what the hardware's walk costs) | 1.48 / 1.25 / 1.33 |
| ... the march from the object-space ray (no per-candidate transform) | 4.78 / 4.32 / 15.71 |
| ... occlusion rays end at the first hit | 4.77 / 3.52 / 15.71 |
| Bricks | 3.85 / 3.36 / 9.87 |
| Bricks, compacted | 3.68 / 3.43 / 9.70 |

The hardware's walk is cheap; what costs is marching what it hands back. A 16^3 block is mostly empty space the
march crosses for nothing (and candidates come in no order, so some behind the nearest hit are marched too); a
4^3 brick is a few steps. Camera rays at the mall still lose: they end near, where the software walk is already
quick, and the mall's dense interior hands the walk many bricks.

**Rebuild cost** (R6): `PROJV_RAY_REBUILD_ALL=1` rebuilds every bottom level every frame: 45 ms for the mall's 9,696
(4.7 us a blob on the GPU), 30 ms for Quilez's 6,201. Making a blob's boxes on the CPU: Voxel Mayhem's self-test
(3,008 pieces broken off) spent 0.02-0.12 ms a flush in `syncRayScene`, its new bottom levels included; it passes
with ray queries on and the validation layer clean. A break's rebuild is noise.

**Memory**: mall 181 MB of structures (454 MB before compaction) and 64 MB of scratch, against its 0.5 GB voxel pool;
Quilez 129 MB (328 before). Mayhem's maps: 5-10 MB. The boxes are freed once built (276 MB at the mall).

**R6 is met** (bounce rays 1.35x and 1.99x at both reference views, rebuild included), so it stays.

## Q5: asked for per query, and restir-pt

The user's call after Q4: a query asks for the RT cores, and falls back by itself where there are none.

* **The ask**: `pjvQueryRTCores(q, true)` sets `PJV_Q_RT_CORES`, in any shader, with no gate. The walk takes the
  hardware's path when the flag is set and the query is neither peeling transparency nor resolving animation;
  otherwise the software walk, as before. The two are one runtime branch in `pjvRaySceneIntersectFrom`, so a
  constant flag folds the other away.
* **Two variants**: `projv_glslc` preprocesses each shader, and one that calls `pjvQueryRTCores` is compiled twice:
  `name.spv` (the software walk) and `name.rt.spv` (`#version 460`, `GL_EXT_ray_query`, `PJV_RT_CORES_COMPILED`).
  `graphics::loadShader` takes the `.rt.spv` where `caps().rayQuery`. A shader that stops calling it loses its
  `.rt.spv`; a staged copy older than its `.spv` is ignored.
* **On by default** where the device has ray queries; `PROJV_RAY_QUERY=0` turns them off (the fallback, to test it).
* **Built only while read**: the engine builds the ray scene only while a live program reads one
  (`gpu::rayScenesRead`), and frees it when none does. A program that never asks spends no VRAM on it.
* **Grid chunks changed in place** (water, re-voxelized as it moves) are followed: the scene's signature takes each
  cell's blob content stamp.
* **restir-pt**: `restirTrace` asks for every kind but the camera (`RESTIR_RT_CORES`, 0 in `gbuffer.frag`), so
  sample, spatial, shafts and the reflection passes have RT variants. 2560x1440, RTX 3070:

| View | Software | RT cores | sample | spatial | reflect_trace |
|---|---|---|---|---|---|
| Mall | 16.32 ms | 15.13 ms | 4.10 → 3.29 | 2.30 → 1.97 | 0.82 → 0.78 |
| Quilez | 22.48 ms | 16.96 ms | 7.16 → 3.45 | 2.62 → 1.87 | 2.99 → 2.25 |
| Mall, no reflections or waves | 15.44 ms | 14.31 ms | 4.12 → 3.31 | 2.58 → 2.21 | |
| Quilez, no reflections or waves | 15.18 ms | 11.92 ms | 5.03 → 2.40 | 2.61 → 1.90 | |

  The images differ (Quilez 6.5% mean against 0.9% between two software runs, the water most), and the user judged
  them the same by eye. The ray bench's images are the same to 0/255.

## What is next

Not done here; each is the user's call.

1. **More renderers**: film's sky and ground bounce, and its probes, cast bounces too.
2. **Invisible, by the occupancy rule.** It is already built by the engine with nothing for a program to manage.
   What it is not yet: on without being asked, and sized to spare memory. The rule set for an occupancy volume
   would fit it as it fits that: built where the device has ray queries and the VRAM budget has 130-180 MB to
   spare, the software walk otherwise.
3. **Loose ends, if it is kept**: bottom levels of blobs that are freed are kept until their pool slot is reused;
   `voxelMemoryStats` does not count the structures; a grid at world scale (open question 1) is untried, and the
   top level is remade whenever the cell map changes (streaming); LOD (open question 2) is ignored, so a far ray
   marches full-detail bricks; the 64 MB scratch is kept between builds.

## Estimate

Two to four days: Q1 a day (new to this engine: acceleration structures, their scratch memory and
build barriers), Q2 a day (keeping them current under edits and streaming is most of it), Q3 and Q4 a day.

## Open questions

1. Grids: an instance per chunk is millions for a world-scale grid. Proposed: the prototype measures loose-chunk
   scenes (the gallery's maps, Voxel Mayhem), and a grid stays on the software path unless the result is good.
   *Answered for the gallery's maps:* they are mostly grids, and with them left in software nothing was gained, so
   their chunks are instances too (10k at the mall). A world-scale grid is untried.
2. LOD: the software path coarsens far rays (`pjvQueryLinearLOD`). The prototype's boxes are full detail; a far
   ray marching full-detail blocks may lose what the hardware won. Measured, not guessed.
   *Not measured:* the bench asks for no LOD. The march still coarsens inside a brick it is handed.
