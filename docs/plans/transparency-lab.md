# Transparency lab (temporary)

Status: **lab** -- branch `lab/transparency`, worktree `../ProjectV-translab`. Nothing here is on `main`.

The transparency path (`shaders/include/pjv_scene.sc`, the peel) is slow and has visual bugs in every
renderer that uses it. The lab is a program to measure approaches against each other and against a CPU
reference, and to measure what transparency costs a scene that has none.

## The program

`examples/39-transparency-lab` (`transparency_lab`). Scenes built in code, one 256^3 chunk at 1/8 unit
voxels, plus a 64^3 showcase component for the multi-component path:

| Map | What |
|---|---|
| `none` | Floor, back wall, pillars, blocks, stairs, a sphere. Opaque. |
| `panes` | 6 transparencies x 5 colours of 1-voxel panes; stacks of 1/2/4/8/16 panes; a 4-voxel pane; a glowing pane |
| `volumes` | Cubes 16^3 and 64^3 (an opaque sphere inside), a 116x40x100 pool with extinction and pillars, two touching glasses, amber inside clear, smoke (no surface), a glowing volume. Off the 16-voxel lattice on purpose. |
| `mixed` | `none` + `volumes` + a 16-pane stack + the showcase (a glass box with a statue, its own component) |

`--opaque` builds any map with every material opaque: same geometry, nothing to see through.

One pass (primary ray + sun shadow ray), compiled per variant:

| # | Variant | Defines |
|---|---|---|
| 1 | `off` | no `PJV_SCENE_TRANSPARENCY` |
| 2 | `base` | the library as on `main` |
| 3 | `skip` | `PJV_PEEL_INTERFACE_BUDGET`, `PJV_PEEL_TILE_SKIP` |
| 4 | `lean` | `skip` + `PJV_PEEL_SOLO_FROM_TMIN`, `PJV_PEEL_LEAN` (4 peel passes was tried: lost layers) |
| 5 | `gate` | gate compiled in, the query does not ask |
| 6 | `budget` | `base` + `PJV_PEEL_INTERFACE_BUDGET` only (what the tile skip itself buys) |

`--check` renders orthographic test rays (axis-aligned, tilted, diagonal, grazing, down) and compares the
transmittance and hit/miss with a CPU voxel-by-voxel reference of the intended model. `--bench` times
every variant on three views. `run_lab.sh` runs all of it.

## Decisions

1. **The intended model** (what the reference computes): a see-through voxel that begins a body (from air
   or another material) is an interface, charged `transparency`; every voxel's exact chord is absorbed
   (`pjvMediumAbsorption`) and glows by emission integrated along the chord. No budget in the reference.
2. **A layer is a surface, not a voxel** (`PJV_PEEL_INTERFACE_BUDGET`). On `main` a 16-layer budget is a
   16-voxel depth limit and running out returns a miss: sky through deep water, no shadow under it.
3. **A uniform tile is one segment** (`PJV_PEEL_TILE_SKIP`): a consumed voxel in a full 16^3 block or 4^3
   brick of one material takes the rest of the tile in one step. Needs glow integrated by length (D1).
4. **The solo interval starts at tMin** (`PJV_PEEL_SOLO_FROM_TMIN`): a box already left cannot interleave.
   On `main` a ray that passed through (or started inside) a second component's box restarts the whole
   scene query per see-through voxel for the rest of its length, capped at 16.
5. **Less state through the march** (`PJV_PEEL_LEAN`): the previous medium as `vec4(albedo, transparency)`,
   not a whole material; no material carried out of the march (fetched once from the hit).

## Results (2026-12-17, RTX 3070, 2550x1402 -- the desktop's 160% scale on a 1600x900 window)

**Correctness** (`--check`, budget 16 as the advanced renderer; % of see-through rays wrong vs the reference):

| Map | base | budget | skip | lean |
|---|---|---|---|---|
| panes | 0.3-4.4 | -- | 0.0 | 0.0 |
| volumes | 35-63 | -- | 0.00 | 0.00 |
| mixed | 31-53 | 0.2-4.4 | 0.2-4.4 | 0.2-3.2 |

base's errors are the layer budget: thick media and deep shadows return a miss. What is left in mixed is
PJV_STOP_ITERATIONS where the showcase's box overlaps the main chunk (whole-scene restarts per voxel).

**Speed at equal, correct work** (budget 512/512, ms):

| Map / view | off | base | budget | skip | lean |
|---|---|---|---|---|---|
| volumes front | 2.02 | 15.57 | 16.48 | 7.84 | 7.94 |
| volumes low (in the pool) | 2.11 | 32.46 | 35.02 | 13.42 | 13.37 |
| mixed front | 2.34 | 19.76 | 20.10 | 12.21 | 12.45 |
| mixed low | 2.35 | 32.43 | 35.47 | 13.70 | 13.85 |

At the renderers' budgets (16/4) base is *faster* than skip (volumes low 6.05 vs 13.25) -- because it gives
up: rays and shadows past 16 (4) voxels of glass are dropped as misses.

**Fixed cost** (map with nothing see-through, ms):

| Map / view | off | gate | base | skip | lean |
|---|---|---|---|---|---|
| none front | 1.89 | 1.90 | 3.11 | 3.41 | 3.36 |
| mixed --opaque front | 2.34 | 2.32 | 3.82 | 3.74 | 4.08 |

Shader sizes: off 189 KB, gate 190 KB, base 285 KB, budget 288 KB, skip 298 KB, lean 292 KB.

**Stochastic camera interfaces** (as the renderers do) cost far more than analytic: mixed front base 6.9 ->
10.5 ms, skip 12.3 -> 21.0 ms (budget 16).

### Conclusions

1. **The tile skip is the win**: 2-2.4x faster than base at the same (correct) answer; surface counting alone is
   not faster. Counting surfaces is what makes the answer correct.
2. **Asking for transparency costs ~60% on a scene with none** (1.9 -> 3.1 ms), in every variant; the gate
   compiled in but unasked costs nothing. Likely the bigger shader (occupancy) rather than work -- not yet
   measured (an opaque ray does one material decode more, at its hit). Fix by policy: a
   renderer picks the binary by whether the scene has see-through materials (the editor's albedo_lean pattern).
3. Solo-from-tMin helps correctness a little (mixed down: 4.4% -> 2.5%), not speed. Lean state: nothing measurable.
   Cutting the peel passes to 4 is wrong.
4. Analytic interfaces for camera rays are cheaper and noise-free; the stochastic form exists to shade the
   front surface (a water surface's reflection) -- a renderer choice, worth exposing (PJV_Q_ANALYTIC).

## Open questions

- Tint is applied per *voxel* (`tint ^ voxels`), so a volume's colour depends on its resolution, not its
  thickness in world units. A per-world-unit tint would need a material scale.
- Which variant to promote, and whether `PJV_Q_ANALYTIC` (expected attenuation for camera rays) belongs
  on `main`.
