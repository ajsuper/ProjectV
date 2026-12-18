# Transparency lab (temporary)

Status: **lab** (ocean and many components added 2026-12-17) -- branch `lab/transparency`, worktree `../ProjectV-translab`. Nothing here is on `main`.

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
| `ocean` | 1024x256x1024 voxels (128x32x128 units): sand and rock floor, trench, reef plateau, water to a wavy surface; in the water 3200 kelp stalks with blades, sea-grass meadows, 700 corals, boulders, an arch, 60 glowing translucent jellyfish (a second medium inside the water), bubble columns (air inside it), a glass habitat dome with air inside. One **grid** component (a chunk is at most 256^3): `--cell 256` (default) or `64`. `--split 256/64`: the same voxels as 16 / 1024 loose chunks. `--objects`: a submarine (on the ocean's lattice), a fish school (off it) and a tilted wreck (rotated), separate components standing in the water. `--dry`: the water taken out. |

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
| 7 | `run` | `lean` + `PJV_PEEL_RUN`: a body's voxels summed and applied once per body (or per 32 voxels), not pow/exp/log per voxel; the same palette entry recognised without decoding |
| 8 | `grant` | `run` + `PJV_PEEL_GRANT` + `PJV_PEEL_TIE_OPAQUE` |
| 9 | `notie` | `run` + `PJV_PEEL_GRANT` (4 peel passes was tried in this slot: the same binary byte for byte -- the pass loop is not unrolled) |

The CPU reference walks each component in its own frame and merges the runs: opaque beats see-through at the
same place, a component's air carves nothing, and air shorter than half a voxel along the ray does not end a
body (the GPU's contiguity rule; without it, seams between components read as surfaces in the reference).
`LAB_COMPARE=1` re-compares captures without a window; `LAB_ERRMAP=dir` writes where they disagree.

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
6. **A body is applied once** (`PJV_PEEL_RUN`): interior voxels only add length; absorption and glow of the
   summed length are applied when the body ends, at the end of a pass, or every 32 voxels (so a deep body
   still stops when it has absorbed the ray). Exact: one material's segments compose.
7. **The winner of a pass may consume up to the next OTHER component's content** (`PJV_PEEL_GRANT`), not just
   to the next component's box. Each pass records the nearest hit (or a bound: a chunk or BVH node passed over,
   a march out of steps) of every component but the winner; next pass, the winner consumes in place up to
   there. A ray through the box of an object standing in water no longer restarts the scene per voxel.
   Works for grid components too (the grid is the component). The tie rule (`PJV_PEEL_TIE_OPAQUE`: two
   components' voxels at one distance, the opaque one wins) made no measurable difference and costs 120 KB of
   shader; dropped (`notie`).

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

## Results: the ocean and many components (2026-12-17, same machine)

**Correctness** (% of see-through rays wrong, budget 16, worst of the five directions):

| Setup | base | skip | lean | run | grant / notie |
|---|---|---|---|---|---|
| ocean, one grid | 71-98 | 0.03-0.5 | 0.03-0.5 | same | same |
| ocean, 16 loose chunks | 71-98 | 1.8-62 | <= 0.06 | <= 0.06 | <= 0.06 |
| ocean + objects in the water | 71-98 | 0.4-1.9 | 0.4-1.9 (PJV_STOP_ITERATIONS by the objects) | same | **<= 0.06, no iteration stops** |
| mixed | 31-53 | | 0-3.2 | 0-3.2 | **0.00** |
| volumes / panes | 35-63 / 0.3-4.4 | | 0.00 / <= 0.03 | same | same |

(The grid rows were 0.3-0.5 before the reference took the GPU's half-voxel rule; after it, <= 0.06 everywhere
the new variants run.)

**Speed** (ms, budget 16/4 analytic, 2550x1402; base is fast only because it drops most rays -- `budget` is what
base costs when it is right):

| Map / view | off | base | budget | lean | run | grant | notie |
|---|---|---|---|---|---|---|---|
| ocean grid, surface | 3.4 | 8.7 | 123 | 36.4 | 50.7 | 51.8 | 51.3 |
| ocean grid, kelp (underwater) | 1.2 | 6.4 | 104 | 32.1 | 31.0 | 31.5 | 31.1 |
| ocean grid, reef (underwater) | 1.2 | 6.2 | 147 | 37.3 | 35.5 | 36.2 | 35.8 |
| ocean + objects, kelp | 1.7 | 7.1 | 176 | 110 | 107 | 38.8 | 38.4 |
| ocean 16 chunks, kelp | 1.8 | 7.7 | 94 | 33.5 | 27.0 | 27.7 | -- |
| ocean dry (no water), kelp | 8.3 | 11.2 | 11.1 | 19.3 | 19.3 | 19.4 | 19.9 |
| mixed front / low | 2.3 | 6.9 / 6.5 | 20.7 / 35.1 | 12.4 / 13.9 | 11.8 / 11.4 | 9.0 / 11.7 | -- |
| none front (fixed cost) | 1.88 | 3.12 | 3.20 | 3.39 | 3.84 | 5.08 | 4.01 |

Without sun shadows the ocean grid is 22.8 (kelp) / 29.9 (reef) for lean: primary rays are ~75% of it.
Shader sizes: lean 292 KB, run 343 KB, grant 474 KB, notie 350 KB. 1024 loose 64^3 chunks (`--split 64`)
did not finish a bench in 15 minutes: pass 0 walks every loose chunk linearly per pass, and the palette was
34816 entries -- many components must be a grid.

### Conclusions (ocean)

1. **Grant is the multi-component fix**: objects in water go from 1-2% wrong and 107-110 ms to <= 0.06% and
   38 ms (2.8x); mixed from 3% wrong to 0. The tie rule is not needed: `notie` is as correct, 120 KB smaller.
2. **Run buys 5-20% underwater and in split scenes, and costs 40% on the surface view** (36 -> 51 ms,
   reproducible, not understood) and 0.5 ms of fixed cost.
3. **A correct ocean costs 31-51 ms here; a dry one 19 ms with transparency asked, 8 ms without.** Of a
   correct underwater frame, roughly 8 is the geometry, 10 the cost of asking (D-fixed-cost), 13-17 the water.
4. Against base made correct (`budget`), the new path is 3-4x faster on the ocean.
5. A big volume should be a grid: as one grid or as 16 loose chunks the cost is the same, 1024 loose chunks
   is unusable.

## Open questions

- Tint is applied per *voxel* (`tint ^ voxels`), so a volume's colour depends on its resolution, not its
  thickness in world units. A per-world-unit tint would need a material scale.
- Which variant to promote (now: `lean` + `grant` without the tie, maybe `run`), and whether `PJV_Q_ANALYTIC`
  (expected attenuation for camera rays) belongs on `main`.
- Why `run` is 40% slower on the ocean surface view.
- Further speed: per-scene binary choice (the fixed cost); sun shadows through water (25% of an ocean frame);
  skipping whole 64^3 regions of one medium; a higher absorption cut-off than 0.002; a static sea as an
  analytic medium (a plane and an extinction) rather than voxels, for scenes that do not need voxel water.
