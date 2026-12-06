# Animation

Status: **proposal** (2026-12-06). Nothing agreed. Replaces the plan approved before `f57229a` (one warp for
everything, then the envelope); git history keeps it.

Two tracks, in this order:

| Track | What | Shape |
|---|---|---|
| **A. Keyframes** | Rigid parts moved by clips: doors, windmills, pistons, a creature's limbs | Needed now. Engine code, milestones K1–K6 |
| **B. Advection** | Fire and smoke (later sway) resolved at render time from a stored coarse field | Research. Lab code behind measurement gates V0–V4; engine code only after a go |

## What was built and why it is being replaced

`f57229a` (2026-08-23) built per-voxel motion by **envelope**: [`utils/animation.h`](../../include/utils/animation.h),
[`src/utils/animation.cpp`](../../src/utils/animation.cpp), the resolve in
[`pjv_scene.sc`](../../shaders/include/pjv_scene.sc) (`PJV_SCENE_ANIMATION`, `pjvAnimatedMarch`) and the fields in
[`pjv_motion.sc`](../../shaders/include/pjv_motion.sc). Its only user is
[`40-advanced-renderer`](../../examples/40-advanced-renderer/); no unit test covers it.

```text
material flags byte ──▶ motion set (16, MotionKind Sway | Advect)
bakeAnimationEnvelope (CPU): every animated surface voxel ──▶ cells it could be drawn in
    ──▶ a quarter-resolution tree64 + a motion byte per cell (GeometryBlob::envelope, .data v3)
render: geometry march skips animated voxels ──▶ a second march over the envelope
    ──▶ per marked 4x4x4 cell: walk its sub-cells, resolve each (Sway: candidates; Advect: backward trace)
```

**Why it is slow**, read from the code (not measured anew here):

| Cost | Where | Why it hurts |
|---|---|---|
| A second march per chunk, restarted per empty cell | `pjvAnimatedMarch` | Every marked cell that resolves to nothing restarts the envelope march past it (a root descent each), up to `3·envRes/4` times. The envelope is a dilation of everything that moves, so a ray into a canopy crosses dozens of marked cells |
| The content-box early-out is off | `pjvCastRayThroughTree64` | A chunk with an envelope is marched by every ray that crosses its cube, not just those that reach its voxels |
| Rest-pose voxels don't stop rays | geometry march, `PJV_PEEL_CONTINUE` on animated voxels | Inside foliage nothing terminates a ray early, so rays go further and cross more marked cells; in-place peeling is also switched off while animating |
| Per sub-cell, a window of candidates | `pjvResolveCell` | Up to 12 sub-cells per cell (typically 5–6), a 3x3x3 window each (3x1x3 for a horizontal field), deduped by about half. Each candidate: a mask test or a descent (4 allowed per sub-cell), a material byte, a palette flag (cached), and for animated ones a value noise of 8 hashes (16 with turbulence) and a ray-box test |
| Advect: a backward trace per sub-cell | `pjvResolveAdvect` | Up to 32 one-voxel steps per sub-cell crossed, a 2-channel trilinear noise every other step. The bake's cone marks hundreds of cells per source |
| Code size | the inlined second march | Comments record the physics demos' G-buffer at 3.4 ms without `PJV_SCENE_ANIMATION` and 9.3 ms with it, for the same frame, and `gbuffer.frag` near the SPIR-V id ceiling (a second call site does not fit) |
| Every ray type pays again | shadow rays (`H` key) | Each ray kind that resolves animation repeats all of the above |
| The bake | `bakeAnimationEnvelope` | 14 s for the advanced renderer's scene (73 blobs, 474,029 cells), through brick maps and a tree64 the GPU then reads as a tile table. Motion parameters (amplitude, travel, direction) are baked in, so changing the wind means rebaking, as does any edit to animated geometry |

Figures recorded in the code's comments, after the fixes they describe: a canopy interior, resolve 14.2 ms of a
21.0 ms frame against a 3.6 ms static floor; fire uncached 69 ms against 16 ms. The root cause is the shape:
**the work is per ray × per marked cell × per sub-cell × per candidate or step**, so it grows with screen
coverage, ray kinds and foliage density at once, and nothing amortises it across rays or frames. It is also
missing from the film and restir-pt renderers, and per-voxel motion has no motion vectors (both temporal filters
gate on the source voxel).

## Decisions

### Both tracks

**D1. Keyframes first, advection second and gated.** *Why:* keyframes are what the flagship game needs next
([direction](direction.md) G3: doors, windmills, characters' limbs), the engine already owns the hierarchy,
transforms, kinematic bodies and per-chunk motion vectors, and the cost is known. Advection is promising and
unproven at its cost; it earns engine code with numbers.

**D2. `utils/animation.h` is frozen and deprecated.** No new users. It stays building and running in
`40-advanced-renderer` as the baseline V0–V2 measure against, and is removed at V5 (replaced) or at a no-go
(V4), whichever comes first: `utils/animation.h`, `GeometryBlob::envelope`/`envelopeMotion`, the header's envelope
fields, `PJV_SCENE_ANIMATION`, and the `.data` envelope fields (readers skip them; nothing migrates). The envelope
is not converted to tile tables (answers [voxel-storage-tiles](voxel-storage-tiles.md) open question 2: no).
*Why:* removing it now leaves nothing to measure against; keeping it open-ended keeps its shader cost and its
SPIR-V pressure in the advanced renderer for good. New code does not reuse the name: track A is
`keyframes`/`animator`, track B `advection`.

### A. Keyframes

**D3. What is animated: component transforms, material slots, events.** A track drives one of:

| Channel | Target | Applied through |
|---|---|---|
| `position`, `rotation`, `scale` | a component's local transform (Root or Part) | the batched setter (D8); physics for bodies (D7) |
| `material` | one palette slot of a component (a lamp lit, an eye shut) | `utils::setMaterialColor`'s single-texel route ([`material.h`](../../include/utils/material.h)) |
| `event` | none: a name at a time | `Events`, once per crossing (K4) |

Visibility is not a channel: there is no per-component hidden flag to drive (open question 3). Skinned or bent
voxels are not in scope ([direction](direction.md): "Not planned"). *Why:* rigid parts in the hierarchy give
doors, machines and articulated creatures with no new renderer work: a moved component is a chunk header write,
and restir-pt/film already derive motion vectors from each chunk's pose (`prevPoses`).

**D4. Clips are files; playback is an ECS component.**

| Data | Where | Why |
|---|---|---|
| `KeyframeClip`: duration, loop mode, tracks (target path, channel, curve, keys) | `animations/<name>.json` in the scene or prefab folder, loaded into a clip library in `world.ctx()` (as physics materials are) | One clip serves every door of a kind; reused data is not copied per entity |
| `Animator`: clip name, `startTick`, speed, loop override, playing/paused | ECS component, registered (`"projv.animator"`), saved in `entities.json` | What a running program *does* is ECS components on authored entities (AGENTS.md "Where data goes") |

Not an attachment: attachments are data about the voxel structure written by tools. Format page
`docs/reference/formats/keyframe-clip.md` lands with K1.

**D5. Targets are `localId` paths.** A track names a component by its path of `localId`s from the animator's
linked component (`"arm/forearm"`; empty is the component itself), resolved to `ComponentRef`s when the animator
binds and checked with `utils::resolve` before each apply. A missing target is logged once and skipped. *Why:*
handles are frame-local (slot reuse) and never persisted.

**D6. Time is the tick.** A clip is sampled at `(tick − startTick) · fixedDelta · speed`; `startTick` is an
integer. Nothing that feeds a step reads the frame clock. The drawn pose is sampled at
`fixedStep − 1 + fixedAlpha`, the same instant physics interpolates moving bodies to. *Why:* a pose that is a
function of the tick is deterministic, replayable and the same on every peer (D11); curves can be sampled at any
instant, so drawing needs no interpolation of stored poses.

**D7. Playback runs in FixedUpdate, before physics, and feeds kinematic bodies directly.** For an animated entity
with a kinematic `RigidBody`, the physics system's kinematic pass (step 5 in `physics.cpp`) takes the animator's
pose for this tick instead of the Scene's. In PostUpdate, before the bridge, the drawn pose goes into the Scene
through D8. *Why:* today a kinematic **Part** heads for the Scene pose the bridge wrote in the previous PostUpdate:
a frame late, and the same target for however many fixed steps the next frame runs, so where it is at a given tick
depends on frame timing. Keyframed doors and limbs are mostly Parts.

**D8. Transforms are applied in one batch.** `utils::setComponentTransforms(scene, span)` writes the local
transforms, then rebakes each changed subtree once, outermost first. *Why:* `setComponentTransform` rebakes the
whole subtree per call, so a rig of depth *d* with every limb animated rebakes a hand *d* times a frame.

**D9. Curve maths is libm-free.** Curves: step, linear, cubic Hermite (tangents in the file). Rotations
interpolate by normalised lerp; keys more than 90° apart are split when the clip loads, so nlerp's speed error
stays small. *Why:* AGENTS.md: no libm in anything that feeds a step; `glm::slerp` calls `acos` and `sin`. The
curve code uses `+ − × ÷` and `sqrt` only, which a test enforces (K1).

**D10. Animated kinematic bodies are unblocked.** `blockedByStatic` must be `None` for a body an animator drives;
anything else is refused with a log. *Why:* blocked, the pose depends on the simulation, and D11 relies on it being
a function of clip and tick.

**D11. Networking replicates the animator, never poses.** The `Animator` is a registered component, so it is sent
with its entity at spawn. A change after spawn (play, stop, a new clip) is sent reliably, stamped with the server
tick it takes effect at; a client applies it at that tick, or at once if it arrives late (the pose is a function
of the tick, so it lands where the server is). Animator-driven bodies are left out of snapshots; clients sample
them locally at their estimate of the server tick. Events with gameplay effects fire on the server; clients fire
cosmetic ones locally. *Why:* a clip and a tick are a few bytes once, poses are bytes every snapshot, and a body
proxied from snapshots lags `interpolationDelay` behind one the client can compute exactly.

**D12. Authoring is code and JSON first.** A builder API for programs and tests, the JSON clip files by hand, then
recording keys from the scene editor's gizmo in a plan of its own (not here). *Why:* the flagship's first clips
are few and simple; an editor timeline is weeks on its own.

### B. Advection

**D13. Media first, solids later.** Fire, smoke and steam first; sway (displacement of solid voxels) only after
the gate. *Why:* a backward trace through a field that folds finds two sources or none. In a medium that is a
brighter wisp or a gap; in a solid it is a tear.

**D14. Resolve per region, not per ray: the hypothesis V1–V2 test.** Each frame, for each *active* region (a field
volume near the camera), a small pass resolves every cell of the region once (N backward steps through the stored
field to a source, the step count as age) into a transient volume in the tile table's leaf encoding. Every ray,
of every kind and renderer, then marches that volume like any other content. *Why:* the cost model below.
The envelope's per-ray resolve is kept only as the comparison.

**D15. The field is stored and coarse; the swept volume is a box.** A region carries a vector field at 16³ or 32³
(RGBA16F, 32–256 KB), scrolled by time and sampled with filtering, instead of hashed noise per step. N is bounded
(≤ 16, the age range); the region's drawn bounds are its sources' bounds grown by `N · maxSpeed`, one box per
region instead of a cone of cells per source. Materials walk the chain through `Material::packedExtra`'s reserved
byte by age, as `pjvChainWalk` does. *Why:* one texture fetch per step instead of 8–16 hashes; no bake per source;
no CPU rebake per frame.

**D16. Lab code until the go.** V1 is a CPU model in `tests/unit/` or `tools/`; V2–V3 live in a worktree and the
renderer gallery as renderer-folder passes. Engine headers and the shader library change only at V5. *Why:* the
envelope went into `pjv_scene.sc` before its cost was known and has taxed static frames since.

#### Cost model

| | Per-ray resolve (envelope) | Per-region resolve (D14) |
|---|---|---|
| Work per frame | pixels reaching the region × cells crossed × sub-cells (~5) × steps (≤ N) | region cells × N |
| One fire, 32³ cells, N = 16, 10% of a 2560x1440 frame | ~370k × ~2 × 5 × 16 ≈ 60 M step evaluations, per ray kind | 32,768 × 16 ≈ 0.5 M, once for all ray kinds |
| Grows with | resolution, ray kinds, coverage, density | region volume, number of active regions |
| Static frames pay | the inlined march (code size, registers) | nothing, if the transient volume is read through the normal march |

Per-region loses when a region is large and mostly unseen (a field of grass to the horizon), which is what
per-region activity (V3) is for.

#### Optimisation ideas, each measured on its own in V3

| Idea | Expected effect |
|---|---|
| Stored coarse field (D15) | A filtered fetch replaces 8–16 hashes per step |
| Bounded N, larger steps in media | A gap in a medium is acceptable, so steps of 2–4 voxels against a dilated source mask, refined at the end |
| Per-region activity | Resolve only regions in view or in the shadow frustum, within a resolve distance; the rest draw a cached frame or the rest pose |
| Temporal reuse | Far regions resolved every 2nd–4th frame; a field with speed 0 is not re-resolved |
| Half-resolution resolve far away | A region past a distance resolved at 2x voxels, like storage LOD |
| A separate small pass | Tracing in a pass sets the pass's cost, even for a few of its pixels: rays that need the transient volume get their own small pass rather than a branch in the G-buffer's |

## Milestones

### A. Keyframes

| | What | Tests and demo |
|---|---|---|
| **K0** | This plan agreed; `docs/reference/utils.md` marks `utils/animation.h` deprecated (D2) | — |
| **K1** | `utils/keyframes.h`: curves, `KeyframeClip`, sampling, loop modes (once, loop, ping-pong, hold), the JSON format, the builder API. No EnTT (layering) | Curve values at and between keys, loop boundaries, rotation split > 90°, JSON round trip, malformed files refused not asserted, a source check that `keyframes.cpp` calls no libm. Format page |
| **K2** | `runtime/animator.h`: `Animator`, clip library, binding by `localId` path, FixedUpdate sampling, PostUpdate drawn pose, `utils::setComponentTransforms` | `entities.json` round trip; batched result equals per-call; each subtree rebaked once; **a pose at tick T is identical at 1 and at 8 fixed steps per frame**; missing target logged. Feature example `19-animation` (target `animation`, basic renderer): a windmill and a three-part arm, `ANIMATION_SELFTEST=1` |
| **K3** | Physics: kinematic Roots and Parts take the animator's pose (D7); blocked bodies refused (D10) | A door pushing a crate; `PhysicsSettings::record` + `replay` bit-exact; the Clang preset; `ctest --preset soak`, `DEMOS_SELFTEST=1 ./physics`. Example: the door opens on a key and shoves crates |
| **K4** | Event and material tracks | An event fires once per crossing, across loop wraps and dropped fixed steps; a material track changes one palette texel. Example: the lamp on the arm lights, an event logs |
| **K5** | Networking (D11) | Loopback: client pose equals server pose at every tick; a change stamped for tick T applies at T; a late joiner lands mid-clip; animator bodies absent from snapshots. Example: none (`70-multiplayer` gets a door if cheap) |
| **K6** | The flagship uses it: a door or windmill in the island demo | `ISLAND_SELFTEST=1` |

### B. Advection

Every gate is measured on the NVIDIA machine at 2560x1440 against the film renderer's 16.6 ms budget, at equal
window size, discarding the first five stat windows and checking the shader build ran. Threshold numbers are
proposals (open question 2).

| | What | Gate |
|---|---|---|
| **V0** | Baseline of the envelope as built: per-ray counters (envelope cells crossed, restarts, sub-cells, candidates, descents, noise evaluations, advect steps) through the shader stat storage, and GPU time with `G` (animation off) vs on, shadows on/off, on a canopy view and a fire view | None: the numbers are recorded here, and say which term of the cost model dominates |
| **V1** | CPU model of the per-region resolve: tile table + coarse field + N backward steps + chain walk; a forward-splat reference to count holes and doubles; work counted per region | Holes in a medium ≤ 1% of drawn cells against the reference; work per reference fire ≤ 1 M step evaluations |
| **V2** | GPU lab: the resolve pass into a transient volume (fragment pass into a 2D slice atlas: the engine uses neither compute nor 3D textures today), marched by the film renderer; a campfire and a smoke column | Reference fire ≤ 1.0 ms added; a static frame unchanged (≤ 0.05 ms, no shader growth in the static path); the user judges the look |
| **V3** | The optimisations above, one at a time, each kept only if it pays | Eight active regions ≤ 2.0 ms added |
| **V4** | Go/no-go with the user, from V0–V3's table | Go: V5. No-go: the lab stays a lab, and D2's removal happens anyway |
| **V5** | (Go) Engine code: `utils/advection.h`, a shader library module, film and restir-pt; the envelope removed (D2); `40-advanced-renderer` moved to it or its animation dropped | Unit tests from V1's model; the V2 gate re-run in the engine |
| **V6** | (Go, later) Sway as displacement, resolved per region by enumerating candidates at `cell − d(cell)` (never by inverting the field), with its own gate | Same form as V2 |

## Open questions

1. **The envelope at a no-go.** D2 removes it at V4 even if nothing replaces sway, leaving the advanced renderer's
   grass still. Acceptable?
2. **Gate numbers.** 1.0 ms for one fire and 2.0 ms for eight regions at 2560x1440 on film: the right budget?
3. **Visibility tracks.** Does the flagship need parts to appear and vanish (a weapon drawn)? It needs a per-component
   hidden flag in the chunk header first.
4. **Clip files only, or inline clips** in `entities.json` for one-offs?
5. **Blocked animated bodies.** A door that stops on a crate needs D10 lifted, and then snapshots for that body.
   Wanted?
6. **Replicating changes.** An animator-specific message (D11), or a general "a registered component changed"
   replication that other components would use too?
7. **The golden recording.** Add an animated kinematic body to it (a deliberate regeneration), or keep K3's own
   replay test?
8. **Fire as voxels or as a medium.** Opaque voxels with an age-coloured chain (as now), or density for a
   participating medium, which needs a per-voxel scalar the formats do not have?
9. **Compute and 3D textures.** Add them to the renderer-folder model for V2, or stay with fragment passes into 2D
   atlases?
