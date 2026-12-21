# Shader library

[`shaders/include/`](../../shaders/include/pjv_engine.sc) is the engine's shader include root, on every
shader's path through `projv_compile_shaders` (installed as `<prefix>/include/projv/shaders`).
Mechanisms only: a file takes what it needs as arguments or reads an engine-owned uniform, and holds
no look ([plan](../plans/shader-library.md)). Its centre is the scene query, the engine's GLSL for
marching rays through the voxel scene; its comments are the full reference, this is the map.

| File | Holds |
|---|---|
| [`pjv_scene.sc`](../../shaders/include/pjv_scene.sc) | The scene's textures, `PjvRayQuery`, the march, `pjvRaySceneIntersect` and the `fetchVoxel*` lookups |
| [`pjv_material.sc`](../../shaders/include/pjv_material.sc) | The palette and material bytes, `PjvVoxelMaterial`, `pjvDecodeMaterial` |
| [`pjv_gpu_edit.sc`](../../shaders/include/pjv_gpu_edit.sc) | Editing a chunk's voxels from a job ([`gpu_edit.h`](graphics.md#graphicsgpu_edith)), compute only: `pjvEditCandidate`, `pjvEditBlockClear` / `Solid` / `FillEmpty` / `Cells` (classify), `pjvEditCellAt`, `pjvEditCellGet` / `Set` (cells), `pjvVoxelEdit(voxel, value, key)` |
| [`pjv_gpu_voxels.sc`](../../shaders/include/pjv_gpu_voxels.sc) | Writing a GPU-written chunk's leaves from a job ([`gpu_voxels.h`](graphics.md#graphicsgpu_voxelsh)): `pjvDenseLeafIndex(brick, bricks)`, `pjvLeafSet(mask, voxel)`, `pjvGpuLeaf(mask, materialOffset)`, `pjvChildZOrder` |
| [`pjv_voxel_pool.sc`](../../shaders/include/pjv_voxel_pool.sc) | The voxel pool: its two banks, `pjvGeometryTexel(index)`, `pjvMaterialByte(start, offset)` |
| [`pjv_motion.sc`](../../shaders/include/pjv_motion.sc) | The motion table, its sway and advection fields, `pjvAnimSeconds` |

```glsl
layout(location = 4) in vec2 v_texcoord0;          // the shader's own inputs and outputs, first
layout(location = 0) out vec4 pjv_FragColor;
#include <pjv_compat.glsl>
#include <pjv_scene.sc>            // on projv_glslc's include path via projv_compile_shaders
```

## The dialect

Shaders are GLSL 4.50, compiled to SPIR-V by `projv_glslc` (`tools/glslc/`, on glslang). Every shader
includes [`pjv_compat.glsl`](../../shaders/include/pjv_compat.glsl) **after** declaring its own inputs and
outputs with explicit locations, and the predefined uniforms it reads (`u_modelViewProj`, ...). The
compat header keeps the spellings the shaders were written with: `SAMPLER2D(name, stage)` and the other
sampler macros, `texture2D`, `mul`, `saturate`, `countbits`, `vec4_splat`, `mtxFromRows`.

| Kind | Location |
|---|---|
| Vertex input, by semantic | position 0 (`a_position`), normal 1, tangent 2, bitangent 3, colour *n* 4 + *n* (`a_color0`), blend indices 8, blend weight 9, texcoord *n* 10 + *n* (`a_texcoord0`) |
| Varying (vertex out, fragment in) | `v_color`*n* at *n*, `v_texcoord`*n* at 4 + *n* |
| Fragment output | `out vec4 pjv_FragColor;` (one target or the window) or `out vec4 pjv_FragData[N];` (a framebuffer's *N* textures), at 0 |
| Compute output (`.comp`, compiled with `PJV_STAGE_COMPUTE`) | `PJV_OUTPUT(i, format, name)` (`PJV_UOUTPUT`, `PJV_IOUTPUT` for integer textures): output *i* as a storage image at binding 18 + *i*, 8×8 groups unless `PJV_GROUP_SIZE_X` (`_Y`, `_Z`; 1 when not given) is defined before `pjv_compat.glsl` ([plan](../plans/gpu-compute.md)); `pjvComputePixel(pixel, uv)` ([compute pass](formats/renderer-folder.md#a-compute-pass)); `PJV_BUFFER(i) Name { ... } name;`: storage buffer *i* at binding 26 + *i*, std430 (`readonly` before it: only read) ([buffers](formats/renderer-folder.md#buffers-and-indirect-dispatch)) |
| Ray scene (a prototype, [plan](../plans/ray-queries.md)) | `PJV_RAY_SCENE(name);`: the bound `gpu::RayScene` at binding 34, in a shader whose first line is `#extension GL_EXT_ray_query : require` (compiled as GLSL 4.60) |

```glsl
layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

#include <pjv_compat.glsl>

SAMPLER2D(s_frame, 0);

void main() {
    pjv_FragColor = texture2D(s_frame, v_texcoord0);
}
```

## A complete primary ray

```glsl
PjvRay ray;                                  // the engine camera, from pjv_camera.sc
ray.origin    = pjvViewRayOrigin(v_texcoord0, passTargetRes.xy);
ray.direction = pjvViewRayDirection(v_texcoord0, passTargetRes.xy);

PjvRayQuery q = pjvPrimaryQuery(256u);       // max steps
pjvQueryWantMaterial(q);                     // the march resolves the material (needs PJV_SCENE_MATERIAL)

PjvSceneHit sh = pjvRaySceneIntersect(ray, q);
if (sh.hit.rayT < 0.0 || sh.hit.foundBox.size < 0.0) { /* miss: sky */ }
PjvVoxelMaterial m = sh.materialValid ? sh.material : pjvFetchVoxelMaterialFromHit(sh.hit);
vec3 position   = ray.origin + ray.direction * sh.hit.rayT;   // only valid without refraction
```

## Companion includes

| File | Holds | Plan |
|---|---|---|
| [`shaders/include/pjv_camera.sc`](../../shaders/include/pjv_camera.sc) | The camera model, as `graphics/camera.h` on the CPU. Any camera: `pjvCameraBasis`, `pjvPerspectiveRay`, `pjvOrthographicOrigin`, `pjvPerspectiveUV`, `pjvOrthographicUV`; a perspective projection is given by `tanHalfFov` (`pjvTanHalfFov(degrees)`). The engine's (`graphics::setCamera`): `pjvViewPosition`/`Direction`/`Fov`, `pjvViewTanHalfFov` (computed on the CPU in double precision), `pjvViewIsOrthographic`, `pjvViewRayOrigin`/`pjvViewRayDirection(uv, res)`, `pjvViewUV(P, res, inFront)` (where a point lands in this frame's image), and the frame before: `pjvPrevView*`, `pjvPrevViewUV(P, res, inFront)`. A camera that rolls, with an off-centre frustum (a headset eye, [xr](xr.md)): `pjvCameraBasisUp`, `pjvHasFrustum`, `pjvFrustumRay`/`pjvFrustumUV`, `pjvFoveatedTangent`/`pjvFoveatedCoord`, `pjvBasisUV`, `pjvViewBasis`/`pjvPrevViewBasis`; the engine's view functions take all of it into account. | [shader-library](../plans/shader-library.md) |
| [`shaders/include/pjv_math.sc`](../../shaders/include/pjv_math.sc) | `PJV_PI`, `PJV_TWO_PI`; `pjvBasisAround(n)` (tangent from +z, or +y near the poles); octahedral `pjvOctEncode`/`pjvOctDecode` in [-1, 1]². | [shader-library](../plans/shader-library.md) |
| [`shaders/include/pjv_random.sc`](../../shaders/include/pjv_random.sc) | `pjvPcg(state)` (one PCG step); `pjvRandomUnit` (32 bits, may round to 1) and `pjvRandomUnit24` ([0, 1) exactly); `pjvHashSeed(uvec3)`; `pjvHash13`/`pjvHash23`/`pjvValueNoise` (−1..1); `pjvInterleavedGradientNoise(pixel)`; `pjvBayer4(pixel)`; `pjvHalton(index, base)`. | [shader-library](../plans/shader-library.md) |
| [`shaders/include/pjv_sampling.sc`](../../shaders/include/pjv_sampling.sc) | Local-space (about +z) directions from `u` in [0, 1)²: `pjvSampleCosineHemisphere(u)`, `pjvSampleUniformCone(u, cosMax)`. The caller picks the basis: it is part of its noise pattern. | [shader-library](../plans/shader-library.md) |
| [`shaders/include/pjv_filter.sc`](../../shaders/include/pjv_filter.sc) | `pjvTexelTent(tapCentre, srcPos)`; `pjvCatmullRomTaps(uv, res)`: the five-tap bicubic's tap positions and weights, sampled by the caller. | [shader-library](../plans/shader-library.md) |
| [`shaders/include/pjv_engine.sc`](../../shaders/include/pjv_engine.sc) | Every engine-owned uniform, declared once: `passTargetRes`, `passInputRes[8]`, `pjvAnimTime`, `pjvMotionSets[48]`, and the camera's twelve `pjvCamera*`/`pjvPrevCamera*` (`CAMERA_UNIFORM_COUNT`). Include it rather than declaring them. | [shader-library](../plans/shader-library.md) |
| [`shaders/include/pjv_color.sc`](../../shaders/include/pjv_color.sc) | The colour convention: `pjvSrgbToLinear`/`pjvLinearToSrgb`, `pjvTonemapNeutral`, `pjvDisplay` (exposure → tone curve → sRGB → dither), `pjvGrade`, `pjvVignette`. `pjvDecodeMaterial` uses it, so every renderer gets **linear** albedo from sRGB-stored palettes. | [color-convention](../plans/color-convention.md) |
| [`shaders/include/pjv_microfacet.sc`](../../shaders/include/pjv_microfacet.sc) | Reflection models: `pjvLambert`, `pjvGgxDistribution`, `pjvSmithG1` (separable) and `pjvSmithGCorrelated`, `pjvFresnelSchlick`, `pjvFresnelDielectric(cos, eta)` (exact, 1 under total internal reflection); samplers `pjvSampleCosine(n, u1, u2)`, `pjvSampleGgxHalf(n, alpha, u1, u2)`; `pjvPowerHeuristic`. | [shader-library](../plans/shader-library.md) |
| [`shaders/include/pjv_atmosphere.sc`](../../shaders/include/pjv_atmosphere.sc) | Scattering and extinction, no look: phases `pjvPhaseIsotropic`, `pjvPhaseRayleigh`, `pjvPhaseHenyeyGreenstein`, `pjvPhaseSchlick`, `pjvPhaseCornetteShanks`; `pjvTransmittance`; `pjvExpMean(k)`; height layers `pjvHeightLayerDensity`, `pjvHeightLayerRise`, `pjvHeightLayerOpticalDepth(densityAtOrigin, rise, distance)` (the caller bounds both); `pjvDistanceFog`; `pjvRaySphere`. | [shader-library](../plans/shader-library.md) |
| [`shaders/include/pjv_compat.glsl`](../../shaders/include/pjv_compat.glsl) | The shaders' dialect on GLSL 4.50 ([above](#the-dialect)), with the spellings they kept from bgfx: stage *s*'s sampler at binding 2 + *s*, `texture2D` → `texture`, `mul`, `saturate`, `countbits`, the `*_splat`s. Defines `PJV_COMPAT_GLSL`, and `BGFX_SHADER_LANGUAGE_GLSL` for shaders that still test it | [vulkan-backend](../plans/vulkan-backend.md) (V2, V7) |
| [`shaders/include/pjv_bsdf.sc`](../../shaders/include/pjv_bsdf.sc) | The engine material as a BSDF: a Lambertian diffuse lobe under a GGX specular lobe, built from `pjv_microfacet.sc` (`pjvBsdfEvaluate`, `pjvBsdfSample`, `pjvPowerHeuristic`, ...). A default material (glossiness 0, metallic 0) costs nothing and changes nothing. The editor's path tracer, `pt-reference` and `restir-pt` all shade through it. | [restir-pt](../plans/restir-pt.md) |

## Rules

- **One march call site per shader.** A second inlined `pjvRaySceneIntersect` / `pjvRaySceneIntersectFrom`
  call made every mode of a renderer about 2× slower. Choose the ray first, branch inside one call.
- **LOD is not a performance lever.** `startLOD`/`finishLOD`/`distanceToFinishLOD` tune VRAM and
  anti-aliasing, not frame time. A slow renderer is the wrong GPU/driver, target count or size, or
  CPU work. A ray that runs out of `maxRaySteps` reports a miss, so a fast black screen means
  too few steps.
- **Use the hit's own data.** `rayT`, `normal`, `voxelCoord`, `exitT` come straight from the march.
  Re-intersecting `foundBox` disagrees by ULPs and misclassifies boundary hits; recovering the voxel
  from the world position shades voxels with their neighbour's colour on moved chunks.
- **Write strict GLSL 4.50.** `projv_glslc` compiles it as such ([vulkan-backend](../plans/vulkan-backend.md), V2).
  So: no GLSL reserved word as a name (`active`, `patch`, `smooth`, `half`, `input`, `output`, `filter`,
  `sample`), no implicit `uint` → `int` in a call (`f(int(u))`), an `out` argument of the parameter's own
  type, and HLSL intrinsics only where `pjv_compat.glsl` defines them (`countbits`).
- **Build queries with a constructor.** A hand-made `PjvRayQuery` fails the `magic` check, gets its
  newer fields clamped, and stops with `PJV_STOP_BAD_QUERY`.

## Checks

| Check | What |
|---|---|
| `ctest -R shader_library` | Every file compiles alone and together, to SPIR-V with `projv_glslc`; no `uniform` outside `pjv_engine.sc`; every file-scope symbol `pjv`/`Pjv`/`PJV`. The scene's textures are the one exception to the uniform rule, declared by `pjv_scene.sc`, `pjv_material.sc` and `pjv_voxel_pool.sc`, which read them. `pjv_scene.sc` is also compiled with every gate on |
| `projv_glslc --reflect <shader.spv>` | A compiled shader's interface, one line per uniform read, sampler (with its stage) and vertex input, sorted, so two builds' compare with `diff` |
| `tools/shader_sizes.py [--save f] [--against f]` | Every compiled shader's size (renderer `.spv`s and the embedded engine shaders), or the change since a saved table |

| `projv_imgdiff before after [--diff out]` | Two captures (or two folders of them) within the tolerance: mean ≤ 0.1%, ≤ 0.1% of pixels off by more than 2/255; the largest difference reported |
| `tools/render_refs/capture.sh <build> <dir>` | Every renderer at a fixed look, from one build, into one folder (one image each, named after the renderer): two builds' folders are what `projv_imgdiff` compares. `RENDER_REFS_ONLY=fast,film` runs some |

## Bindings

| Stage | Sampler | Holds |
|---|---|---|
| 9 | `voxelBank1` | The voxel pool's material bank: every blob's material bytes and envelope motion bytes, sixteen to a texel |
| 10 | `materialPalette` | Palettes, one entry per texel |
| 11 | `looseList` | Loose chunks + their BVH |
| 12 | `gridInfo` | Grids |
| 13 | `cellMap` | Grid cell → chunk |
| 14 | `voxelBank0` | The voxel pool's geometry bank: every blob's voxels (its [tile table](formats/tile-table.md)) and envelope, in 256 MB pages |
| 15 | `headerData` | One header row per chunk |

All `USAMPLER2D` read with `texelFetch`, but the banks: `RGBA32U` texture arrays, one page a layer, read through `pjvGeometryTexel` and `pjvMaterialByte`. Stages 0–8 are the pass's own inputs.

| Uniform | Set by | Holds |
|---|---|---|
| `paletteDims` | engine | Palette texture size |
| `pjvMotionSets[48]` | engine (`GPUData::animation`); declared in `pjv_engine.sc` | 16 motion sets × 3 vec4 |
| `pjvAnimTime` | engine; declared in `pjv_engine.sc` | `(seconds, 0, 0, 0)` |

## Entry points

| Function | Returns | Use |
|---|---|---|
| `pjvRaySceneIntersect(ray, query)` | `PjvSceneHit` | **The** scene query: transparency, refraction, animation per the query |
| `pjvRaySceneIntersectFrom(ray, query, tMin)` | `PjvSceneIntersectData` | Nearest solid voxel beyond `tMin`, geometry only (probes) |
| `pjvFetchVoxelMaterialFromHit(hit)` | `PjvVoxelMaterial` | Material of a hit: two fetches, no descent |
| `pjvFetchVoxelColorFromHit(hit)` | `vec3` | Albedo only |
| `pjvFetchVoxelMaterialAtCoord(voxelCoord, headerIndex)`, `pjvFetchVoxelColorAtCoord` | | By coordinate (re-descends) |
| `pjvFetchVoxelColor(foundBox, headerIndex)` | `vec3` | Older form by box; prefer the `FromHit` ones |
| `pjvSmoothVoxelNormal(voxelCoord, headerIndex, faceNormal)` | `vec3` | A loose chunk's voxels' smoothed normal, in the world: the occupancy's gradient two voxels each way (eight brick reads), across chunk faces where the neighbour's voxels line up; `faceNormal` where it gives none |
| `pjvLooseChunkAt(world)` | `int` | The loose chunk whose cube holds a world point (the BVH by containment), or -1 |
| `pjvMotionSet(i)`, `pjvAnimSeconds()` | | The animation table |

## `PjvRayQuery`

Constructors (one of these, always):

| Constructor | For |
|---|---|
| `pjvPrimaryQuery(maxSteps)` | Camera and reflection rays: nearest surface, whole ray |
| `pjvBounceQuery(maxSteps)` | Bounce rays (same today; named apart) |
| `pjvShadowQuery(maxSteps, maxDistance)` | Shadow rays: bounded, `PJV_Q_OCCLUSION_ONLY` |
| `pjvRayQueryRaw(maxSteps)` | All defaults |

Options (each sets its flag **and** its budget). A feature's option exists only in a shader that
compiled the feature in, by defining its gate before including `pjv_scene.sc`:

| Option | Gate | Flag | Effect |
|---|---|---|---|
| `pjvQueryWantMaterial(q)` | `PJV_SCENE_MATERIAL` | `PJV_Q_WANT_MATERIAL` | Fill `PjvSceneHit::material` |
| `pjvQueryTransparency(q, maxLayers, seed)` | `PJV_SCENE_TRANSPARENCY` | `PJV_Q_TRANSPARENCY` | See through `transparency > 0`; accumulate `transmittance`, `emission` |
| `pjvQueryRefraction(q, maxSegments)` | `PJV_SCENE_REFRACTION` (needs transparency) | `PJV_Q_REFRACTION` | Bend at interfaces with `ior != 1` |
| `pjvQueryAnimation(q, resolveDistance)` | `PJV_SCENE_ANIMATION` | `PJV_Q_ANIMATION` | Resolve animated voxels within that distance |
| `pjvQueryAnimationDebugSolid(q)` | `PJV_SCENE_DEBUG` (needs animation) | `PJV_Q_ANIM_DEBUG_SOLID` | Draw envelopes solid (diagnostic) |
| `pjvQueryLinearLOD(q, finishLOD, rampVoxels)` | | | Coarsen linearly with distance |
| `pjvQueryLODFootprint(q, crossoverVoxels, coarsest)` | | | Coarsen by pixel footprint |
| `pjvQueryRTCores(q, use)` | | `PJV_Q_RT_CORES` | The GPU's ray-tracing hardware finds the bricks, where it has it (below) |

```glsl
#define PJV_SCENE_TRANSPARENCY   // this shader sees through glass
#include <pjv_scene.sc>
```

`pjvQueryRTCores(q, true)` ([plan](../plans/ray-queries.md)) has the GPU's ray-tracing hardware find the bricks a
ray crosses, and the march resolve only those. `projv_glslc` compiles a shader that calls it twice, `name.spv` and
`name.rt.spv` (ray queries in); `graphics::loadShader` takes the second on a device with ray queries, the first
elsewhere, and the engine builds the ray scene while a loaded shader reads it. A query peeling transparency or
resolving animation keeps the software walk. Bounce rays are 1.35-2x faster with it, camera rays 0.8-1.4x: ask for
it on bounces and shadows. Pass a constant: a value the compiler cannot see keeps both walks in the shader.

Off, a feature's code is not in the shader at all: a shader's size costs speed, and a feature it
never asks for used to be compiled in anyway (the editor's viewport and path tracer carried the
animated march, 200 kB each). Asking for one that is off is a compile error.

How the peel crosses what it sees through ([plan](../plans/transparency-lab.md)):

| | |
|---|---|
| A layer | A **surface** entered (a body begins), not a voxel: `maxLayers` 16 is sixteen surfaces, however thick each body is. A body's depth is bounded by `maxRaySteps`. |
| A body | Its voxels summed and its absorption and glow applied once, exactly as voxel by voxel; a uniform 16^3 block or 4^3 brick of it is one step. It stops where it has absorbed the ray below `minTransmittance`. |
| Several components | The component a pass reaches first consumes in place up to the next other component's voxels, not just its box: an object standing in water does not restart the query per voxel. |
| `PJV_PEEL_TIE_OPAQUE` | Defined before the include: where two components' voxels are at the same distance (water written on a shore's lattice, where its sand is), the opaque one is the hit. Without it the marching order picks, and a see-through winner is then passed half a voxel an ask. The basic renderer's see-through shader defines it. |
| `PJV_PEEL_CLASSIC` | Defined before the include: the peel before this (each voxel a layer), for comparing against. |

Fields: `flags`, `startLOD`, `finishLOD`, `distanceToFinishLOD`, `maxRaySteps`,
`maxTransparentLayers`, `maxRefractionSegments`, `maxDistance`, `animResolveDistance`, `seed`,
`minTransmittance` (default 0.002).

## Results

`PjvSceneIntersectData` (the geometry of one hit):

| Field | Meaning |
|---|---|
| `rayT` | Distance along the ray; −1 on a miss |
| `normal` | Outward normal of the entered face; zero if the ray started inside |
| `voxelCoord` | The cell, in the chunk's voxel space. Use this for lookups. |
| `exitT` | Where the ray leaves the cell |
| `headerIndex` | The chunk (its header row) |
| `foundBox` | The voxel's world box; `size < 0` on a miss |
| `steps` | March steps taken |

`PjvSceneHit` (what `pjvRaySceneIntersect` returns): `hit`, `material` + `materialValid`, `transmittance`
(multiply what is behind by it), `emission` (add it), `layers`, `segments`, `finalRay` +
`pathLength` (the bent ray and the total distance under refraction), `stopReason` (`PJV_STOP_*`),
and diagnostics `diagBendFlags`, `diagBendIor`, `diagResolveMiss`.

| `stopReason` | |
|---|---|
| `PJV_STOP_OPAQUE` | Reached an opaque surface |
| `PJV_STOP_NO_GEOMETRY` | Nothing more along the ray |
| `PJV_STOP_LAYER_BUDGET`, `PJV_STOP_SEGMENTS`, `PJV_STOP_ITERATIONS`, `PJV_STOP_STEPS` | A budget ran out |
| `PJV_STOP_ABSORBED` | Transmittance under `minTransmittance` |
| `PJV_STOP_TMIN_STALL` | The resume floor did not advance |
| `PJV_STOP_BAD_QUERY` | Not built by a constructor |

## `PjvVoxelMaterial`

The decoded palette entry ([Materials](../concepts/materials.md)): `albedo`, `emission` (already
× strength: radiance), `glossiness` (0 rough, 1 mirror), `metallic`, `transparency` (0 opaque), `ior`
(1 = none), `transmission`, `flags`. `pjvMaterialIsAnimated(m)` and `pjvMaterialIsAdvected(m)` read
the flags.
