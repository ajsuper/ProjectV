# Plans

Design notes, delivery logs and living lists. **Plans live here, in the repo, and are kept
current as work lands.** When you build from one, update its status line, and say where the
build differed.

Status: **proposal** / **draft** (not agreed) · **approved** (not started) · **in progress** ·
**built** / **done** / **delivered** · **partly built** / **delivered in part** · **not built**
(agreed, set aside) · **log** (a record) · **living** (kept current). A superseded plan is
removed; git history keeps it (`git log --diff-filter=D --name-only -- docs/plans`).

## Direction

| Plan | Status | What |
|---|---|---|
| [direction.md](direction.md) | proposal | Where the engine goes next: lean into fine-detail destructible voxels, let one flagship game drive the work, then audio, scripting, rigid-part animation, navigation |
| [framework-reframe.md](framework-reframe.md) | in progress (R1 built) | ProjectV as a voxel framework: mechanisms with neutral defaults, and an engine layer above it (renderers, presets, player, editor), first as a second target in this repo |
| [application-lifecycle.md](application-lifecycle.md) | done | Leaving a world and entering another: system groups and removal, installs as one contract (D8), `closeWorld`, two-phase GPUData replacement, teardown order, and the `19-lifecycle` example (#18, #19) |

## Living documents

| Plan | Status | What |
|---|---|---|
| [known-latent-issues.md](known-latent-issues.md) | living | Real defects not currently triggered, and bundled assets that no longer load |
| [test-suite-notes.md](test-suite-notes.md) | living | What a test suite should cover, with the confirmed failure mode for each entry |
| [engine-promotion-candidates.md](engine-promotion-candidates.md) | in progress | Which scene-editor pieces should move into the engine; items 1–4, 6–8 built (P1–P7), 9–20 not discussed |

## Runtime and physics

| Plan | Status | What |
|---|---|---|
| [physics-jolt.md](physics-jolt.md) | in progress | Jolt physics from voxels, deterministic and networkable. M0–M6, R1–R8, joints, materials, fracture (policy in systems), debris and support built; R11 (joints) agreed, planned in physics-joints |
| [support-detection.md](support-detection.md) | approved (M0, S0-S3 built; S1b next) | Fast collapse at the tile table's levels: the ground one grid shape a cell swaps into, support found over regions, blocks and bricks, what falls cut by blocks; collapses no longer capped at a 6 m cube
| [physics-joints.md](physics-joints.md) | proposal | physics-jolt's R11: a lock, gears and rack-and-pinion between joints, a mass-ratio warning, ball joints with friction and cones, joints held by voxels (teardown C1, C2). J1–J6 |
| [cheap-debris.md](cheap-debris.md) | built | A break's small pieces are not bodies: drawn, falling and bouncing against the static world |
| [impact-loads.md](impact-loads.md) | in progress | What decides a break and how big it is: energy, load share, ragged rims. How big a break a big slow body buys is open |
| [voxel-collision-shape.md](voxel-collision-shape.md) | Phases 1–3 built | Bodies collide as their tile tables, read in place. Phase 4 (the default) not started |
| [teardown-physics.md](teardown-physics.md) | draft | Converted Teardown levels as physics scenes: props, holes, joints |
| [world-loading.md](world-loading.md) | built (L0–L3) | One rule decides what is loaded: blocks, entities, physics under loading |
| [scene-optimization.md](scene-optimization.md) | built (S0–S6; S7 if measured) | Bigger worlds in the same memory: the rule picks detail, `.data` v5 pyramids, one paged voxel pool with a program-set budget, an ultra-res demo |
| [world-scale.md](world-scale.md) | proposal; S1, S3, S4 built by scene-optimization; finishing proposed (W0–W5) | What limits world size, restated against the paged pool: S2 dropped for now, merged far chunks if measured, upload stalls, coarse levels for looks |
| [networking.md](networking.md) | built (N0–N7) | Server-authoritative on the deterministic simulation: transport, replication, prediction, interest, a hundred clients |
| [runtime-spine-entt.md](runtime-spine-entt.md) | built (P1–P4) | EnTT registry, stages and scheduler, `Time`, `Events`, the Scene bridge. P5 unscheduled |
| [authored-entities.md](authored-entities.md) | built | Gameplay data saved as ECS components in `entities.json` |
| [component-attachments.md](component-attachments.md) | built (AT0–AT2) | Program data that travels with components in `compose.json`; narrowed by authored-entities |
| [slot-reuse.md](slot-reuse.md) | in progress | Generational components, recycled chunk rows, indexed roots. Steps 1–3 and 5 built; the editor conversion (4) open |
| [animation.md](animation.md) | proposal | Keyframed rigid parts first (clips, an `Animator` in entities.json, tick-driven kinematic bodies, replicated as clip + start tick); then advection behind measurement gates. The envelope (`utils/animation.h`) is deprecated |
| [voxel-storage-tiles.md](voxel-storage-tiles.md) | built (Phases 1–5) | Tile tables replace the tree64 as a blob's voxels: render, edit, simulate, store. Per-block uploads and a brick-map builder measured and deferred |

## Editing

The editing system was delivered in phases. [edit-phases-changelog.md](edit-phases-changelog.md)
(log) records what each delivered.

| Plan | Status | What |
|---|---|---|
| [boulder-brush.md](boulder-brush.md) | built (B1) | The scene editor's Boulders brush: six shapes x eight rocks, groups dropped onto the ground, moss and lichen |
| [edit.md](edit.md) | built | Phase 1: per-component edit queues, copy-on-write blobs, negative grid expansion |
| [edit_p5.md](edit_p5.md) | built | Incremental GPU upload (`flushSceneUpdates`, `RangeAllocator`) |
| [edit_p6.md](edit_p6.md) | built | Hierarchical component tree, identity, transform API |
| [edit_p7.md](edit_p7.md) | not built | `EditingPolicy`, per-component drain, `SceneDiff`. None of these exist in the code |
| [edit_p8.md](edit_p8.md) | partly built; finishing proposed | Writing a Scene back to disk (`saveComposeToDisk`) is built. Per-entry mutability write-back dropped (the asset model's Copy/Link decide it); left: a save round-trip test, grid mutability, edits under a link never lost |
| [edit_p9.md](edit_p9.md) | not built; the tree64 edits superseded by [voxel-storage-tiles.md](voxel-storage-tiles.md) | Direct tree64 edits, transactions, factory functions |
| [edit_p10.md](edit_p10.md) | built | One material byte per voxel and per-component palettes, replacing `voxelTypeData` |

## Scene editor tools

Where a plan and [`examples/60-scene-editor/README.md`](../../examples/60-scene-editor/README.md)
differ, the README is what the code does.

| Plan | Status | What |
|---|---|---|
| [asset_model.md](asset_model.md) | built (stages 1–4) | One container all the way down: the open asset is the stack |
| [assembly_system.md](assembly_system.md) | built; container half superseded by asset_model | Constructive solid modelling: the fold, ops, bake |
| [scene_composition.md](scene_composition.md) | built (stages 1–3); stage 4 finishing proposed | Booleans and snapping between finished `.data`s; left: free placement saved, Group into asset, face snapping |
| [brush_system.md](brush_system.md) | built (stages 1–3) | The Brush Lab: Lua brushes, material roles, the Custom tool |
| [symmetry_system.md](symmetry_system.md) | built (stage 1); finishing proposed | Mirrored editing on a lattice; left: the frame saved, Flip, part-level symmetry in the fold, radial on parts; cross-component routing deferred |

## Rendering

| Plan | Status | What |
|---|---|---|
| [shader-library.md](shader-library.md) | built (S0–S5) | Shared shader mechanisms (camera, sampling, filters, reflection models, atmospherics), the scene query split by subject with compile-time feature gates, and the basic renderer, in the engine |
| [vulkan-backend.md](vulkan-backend.md) | in progress (V0 to V6 done 2026-12-19; V7 built 2026-12-19, its Windows check to come) | Replacing bgfx with Vulkan 1.3: what bgfx costs, what there is to port, a thin layer of our own behind a seam, derived barriers, a staging ring, a sparse voxel pool, a headless GPU test preset; V0-V7 a port matched by imgdiff, V8 what it opens |
| [compute-passes.md](compute-passes.md) | done 2026-12-19: compute passes, buffers, indirect dispatch; restir-pt reflections 3x by compaction; groupshared filters slower, not kept | Compute passes in `render.json`, storage images, buffers and indirect dispatch for ray compaction; measured first (C0), kept where they win |
| [gpu-compute.md](gpu-compute.md) | in progress (C1, C2, E1-E6 and editing parity built; C3, C4 next) | GPU work outside drawing: compute jobs in code before or after the views, shader-set workgroups, buffer readback, voxels written on the GPU, and edited there as on the CPU (E1-E5); a renderer folder's compute passes as the portable path |
| [tall-cell-sea.md](tall-cell-sea.md) | in progress (W1, W2 built; W3 next: the march, surf, spray) | Example 36's sea as a real tall-cell Eulerian simulation: a band of 3D cells at the surface over a tall cell a column, a level set, multigrid pressure, a calm swell made at one edge, the islands flooding where they are carved |
| [ray-queries.md](ray-queries.md) | done 2026-12-19: asked for per query (`pjvQueryRTCores`) | The RT hardware finding the bricks a ray crosses: bounce rays 1.35-2x faster, 130-180 MB at the reference views; restir-pt's bounces use it, frames 7-25% faster |
| [render-target-sizing.md](render-target-sizing.md) | built | Render targets sized by rule (`sizeMode`), per-pass sizes |
| [loose-chunk-bvh.md](loose-chunk-bvh.md) | partly built (H1, H3, H5; H4 dropped) | A BVH over loose chunks for rendering, picking and physics |
| [block-table-traversal.md](block-table-traversal.md) | done | Walking the tree64 without descending it (the dense block table) |
| [voxel-renderer.md](voxel-renderer.md) | in progress (R0–R3, R5 built; R4, R6 open) | The `_demo` examples' renderer: rebuilt for speed, then feel, then looks |
| [restir-pt.md](restir-pt.md) | delivered in part | ReSTIR PT: paths with materials, reused. Replaced `restir` in the gallery and the terrain generator |
| [restir-pt-performance.md](restir-pt-performance.md) | delivered (P3 deferred) | restir-pt's presets: today's as quality, a performance one for integrated GPUs (a render scale, fewer rays, passes off), and optimizations for both |
| [restir-gi-confidence.md](restir-gi-confidence.md) | built | restir-pt's GI history cut per pixel where the light changed, and a history fix for uncovered pixels |
| [foliage-translucency.md](foliage-translucency.md) | proposal | Light through leaves in restir-pt: a far-side sun ray, canopies that dim rather than block, and a transmission lobe in the paths |
| [color-convention.md](color-convention.md) | K0–K2 built | One meaning for a stored colour (sRGB), one transform to the screen |
| [film-renderer.md](film-renderer.md) | built (F1–F6, D14; signed off) | A gallery renderer for a finished look: a soft sun, traced sky occlusion, and a film's tone curve, halation, lens and grain |
| [film-island-60fps.md](film-island-60fps.md) | in progress (16.1 ms from 18.7; P6 next) | Film on the island at 60 fps at 2560x1440 with frame generation off: the per-pass costs and the steps to cut 5 ms |
| [frame-generation.md](frame-generation.md) | prototype built; finishing proposed (F1–F6) | Film every other frame warped to the camera's newest pose: our own extrapolating frame generator, no vendor SDK |
| [probe-lighting.md](probe-lighting.md) | in progress (M1) | Film's indirect light from a world-space probe grid: steady at millimetre voxels, editable |

## Interface

| Plan | Status | What |
|---|---|---|
| [ui.md](ui.md) | in progress (U0–U5 built; U6 not started since 2026-11-02) | Two UI levels on one host: Dear ImGui for developers, RmlUi for players |
| [audio.md](audio.md) | in progress (S0 to S5 built; S5 to be judged by ear) | Sound in space: miniaudio mixes, Steam Audio's HRTF spatializes, and rays through the voxels muffle and echo |
| [gallery-ui.md](gallery-ui.md) | built (G1, G2) | The renderer gallery cut to restir-pt, pt-reference and fast (film added since), switched and tuned from the dev layer |
| [fast-renderer.md](fast-renderer.md) | built (F1) | The gallery's fast renderer at half resolution, rebuilt by face identity, with TAA |
| [xr.md](xr.md) | in progress | ProjectV in a headset through OpenXR (WiVRn, Quest 3): the bgfx hooks, eye cameras, film in VR, the sculptor, its docs and install rules; the Windows job written, waiting for its first CI run |

## Platforms

| Plan | Status | What |
|---|---|---|
| [windows.md](windows.md) | done (W0–W5; drawn on an RTX 4070 SUPER, 2026-12-07) | Building, testing (on CI) and drawing on Windows: MSVC, Vulkan, a hand check on a real GPU |

## Content

| Plan | Status | What |
|---|---|---|
| [biome-canyonlands.md](biome-canyonlands.md) | approved; C1, C2 built; C3 two passes (2026-10-24); C4, C5 not started | The terrain generator's first biome: a Colorado Plateau canyon network |
| [mountains-santa-fe.md](mountains-santa-fe.md) | approved; M1–M3, M4a, M7 built, M5 two passes; continued as santa-fe-reference; closing proposed | Mountains in the style of the Sangre de Cristo at Santa Fe: a clipmap of voxel rings to a ~100 km horizon, a fast renderer with aerial perspective |
| [santa-fe-reference.md](santa-fe-reference.md) | in progress; S0–S28 built, S29 in progress | The Santa Fe mountains as a quality reference (`56-santa-fe`): a progressive path-traced renderer, volumetric clouds and haze, the far field as terrain with trees, brush-grown trees, every feature a switch -- to find what an optimised version needs |
| [island-demo.md](island-demo.md) | delivered (wind deferred) | A generated island to break, gather and build with: tools, rubble into a hotbar, blocks placed back, a compass, saved worlds |
| [terraformer.md](terraformer.md) | approved | A demo of huge edits in real time: a 512 m landscape at 5 cm, brushes that raise mountains and cut canyons by millions of voxels, film's light following, undercuts collapsing, soil slumping, scripted strokes recorded as GIFs (`99-terraformer-demo`) |
| [falling-sand.md](falling-sand.md) | done (F1-F12; the world-scale work left out, listed under Closed) | A 3D falling-sand sandbox: sand, water, oil, lava, steam and fire as cells with velocity, only moving 16^3 blocks decoded from the tile table and run in parallel phases, written back and drawn with film (`92-falling-sand-demo`) |
| [falling-sand-gpu.md](falling-sand-gpu.md) | in progress | The falling-sand automaton as compute shaders: why the sweep alone is not enough, a movement rule made for the GPU, and a prototype that decides it |
| [transparency-lab.md](transparency-lab.md) | done (merged 2026-12-21) | The see-through march measured against a CPU reference (example 39); its peel is the library's: layers are surfaces, uniform tiles one step, a body summed once, the grant across components |
| [film-water.md](film-water.md) | in progress (W1, W2; W3 begun) | Film's water: waves on a switch, and depth-faded transparency by peeling the camera's ray through water |
| [simd-generation.md](simd-generation.md) | built (M1–M3) | The ultra-res demo's density eight points at a time (AVX2), bit for bit the scalar result |
| [scanned-models.md](scanned-models.md) | in progress | Photogrammetry boulders, roots and plants (Poly Haven, CC0) voxelized offline and placed in the ultra-res demo |
| [river.md](river.md) | built (M1–M3) | A river through the ultra-res island: a course from the seed, a bed carved into the density, water as voxels of film's water material |
| [island-plants-merge.md](island-plants-merge.md) | proposal | The island's plants written into its own voxels (one grid, not two), and physics materials that do not collide |

## Infrastructure

| Plan | Status | What |
|---|---|---|
| [logging.md](logging.md) | built | Compile-time log categories (`PROJV_LOG_*`, `[TRC]` `[PRF]` ... tags) |
