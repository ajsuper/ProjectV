# Transparency lab

Status: **lab** (ocean and many components 2026-12-17; speed round and the water's look 2026-12-18) ; **merged to `main` 2026-12-21**, after the Vulkan backend (the lab's pass ported to GLSL 4.50, its captures and
timings to `gpu::requestScreenshot` and `gpu::frameStats`; the peel's flag is `enabled` again, `active` being
reserved in GLSL 4.50). On the Vulkan backend `--check` matches the results below: mixed at most 0.01% wrong for
grant, notie and fast, the ocean with objects at most 0.06%.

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
| 7 | `run` | `lean` + `PJV_PEEL_RUN`: a body's voxels summed and applied once per body not pow/exp/log per voxel; the same palette entry recognised without decoding |
| 8 | `grant` | `run` + `PJV_PEEL_GRANT` + `PJV_PEEL_TIE_OPAQUE` |
| 9 | `notie` | `run` + `PJV_PEEL_GRANT` (4 peel passes was tried in this slot: the same binary byte for byte -- the pass loop is not unrolled) |
| 10 (key 0) | `fast` | `notie` + `PJV_PEEL_REGION_SKIP` (a 64^3 region all of one medium in one step) |

Options added in the speed round: `--variants 1,4,10` (bench or check only those), `--cutoff p,s` (the
transmittance primary / shadow rays stop at; the reference stops at `p` too), `--auto` / key O (a map with
no see-through voxel draws with `off`), `--shot dir` (the shaded views as TGA), `--opaque-shadows`,
`--no-region-marks`.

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

## Results: the speed round (2026-12-18, same machine)

The ocean's water was made clearer and given a glow (below), so its numbers are not comparable with the
section above: rays go further. Correctness after every change: `notie` / `fast` <= 0.07% wrong on the ocean
(grid, 16 chunks, objects), mixed, volumes, panes (0.47% on the panes' axis view, as every variant).

| Map / view (ms) | off | base | lean | run | notie | fast | fast, cut 0.02/0.05 |
|---|---|---|---|---|---|---|---|
| ocean surface / kelp / reef | 3.6 / 1.2 / 1.2 | 8.7 / 6.4 / 6.3 | 40.9 / 33.0 / 40.0 | 45.2 / 28.5 / 33.0 | 45.1 / 28.9 / 33.1 | 45.1 / 29.2 / 33.7 | 41.8 / 28.3 / 30.7 |
| ocean + objects | 3.5 / 1.7 / 1.7 | 9.0 / 7.1 / 6.9 | 57 / 107 / 44 | 93 / 109 / 34 | 46.9 / 36.4 / 34.1 | 47.1 / 36.5 / 34.1 | |
| ocean dry | 7.7 / 8.2 / 7.3 | 11.4 / 11.1 / 12.3 | 17.0 / 18.8 / 17.1 | **12.5 / 11.8 / 13.4** (was 17.7 / 19.3 / 17.0) | 12.6 / 11.9 / 13.4 | 12.7 / 11.9 / 13.4 | |
| mixed front / low | 2.3 / 2.4 | 6.9 / 6.5 | 12.5 / 13.9 | 11.8 / 10.9 | 8.3 / 11.1 | 8.3 / 11.1 | |
| none front (fixed cost) | 1.89 | 3.16 | 3.40 | 3.88 | 4.13 | 4.14; **1.88 with `--auto`** | |

`fast` without shadows: 38.2 / 19.3 / 26.0. Shader sizes: off 190 KB, base 289, lean 296, run 334, notie 341,
fast 341.

1. **The fixed cost on a scene with little to see through was the tile skip's code in the shadow ray's copy**
   of the scene query. On the dry ocean `lean` cost 17-19 ms against `base`'s 11-12; with the shadow ray not
   asking for transparency at all, still 17-19; with the skip compiled out of shadow rays only, 11.3-12.8.
   Under `run` the skip now only chooses the step's size, and the body is lengthened where the step's exit is
   worked out anyway; the periodic flush (absorption every 32 voxels, to notice a ray absorbed) became a
   length worked out when the body begins (`runStop`), so extending a body is an add and a compare and
   nothing inlines pjvPeelSegment in the step loop. Dry ocean: 17.7-19.3 -> 11.8-13.4 ms. Underwater `run`
   also got faster (surface 51 -> 41 ms on the old water). One call site for both rays (a loop the compiler
   cannot unroll) was tried first and made everything slower, `off` too (none map 1.9 -> 3.9 ms).
2. **Per-scene binary choice**: a map with nothing see-through drawn with `off` costs exactly `off`
   (none 4.14 -> 1.88 ms). A renderer would count see-through palette slots in use and switch shaders.
3. **The absorption cut-off** at 0.02 for primary rays and 0.05 for shadows: 3-10% (surface 45 -> 42, reef
   34 -> 31). With the water's glow the error is the glow's last 2%, not visible.
4. **The region skip buys nothing** on this ocean (159 uniform 64^3 regions of 1024; fast = notie within
   noise): open water is not where the time goes. The time is primary rays crossing kelp bricks voxel by voxel
   and long paths through water. Not worth promoting as it stands.
5. **Shadows are 15-35% of an ocean frame** (fast: 45 / 29 / 34 with, 38 / 19 / 26 without); a shadow layer
   budget of 1 instead of 4 changes nothing. What made them expensive on opaque content was item 1.
6. `run` is still ~10% slower than `lean` on the ocean surface view (45 vs 41) and 15-20% faster underwater.

**The water's look.** It was dark because it only absorbed: nothing scattered light back toward the eye, so
deep water went black. It now glows per voxel of path (the weakest emission the byte holds, in a blue-green
chosen so that deep water converges to about (0.015, 0.07, 0.13) linear), which is constant in-scatter, and it
absorbs less (1/e in 4.6 / 8 / 16 units for red / green / blue). Content only, no shader change.

## In the renderers (2026-12-18)

`pjv_scene.sc` turns the `notie` path on for every shader that compiles `PJV_SCENE_TRANSPARENCY` (the six
`PJV_PEEL_*` above; the region skip and the tie rule stay off). `PJV_PEEL_CLASSIC` keeps the old peel; the lab
defines it and picks its variants' parts itself. Every user of the peel builds with it: the advanced renderer's
G-buffer, film (its G-buffer's water, through film_trace.sc), the scene editor's albedo, shade, GI and path
tracer (compiled by hand here: the editor's submodules are not in this worktree). Their shaders grow 8-18%.

Checked against the old peel, the same capture each: the advanced renderer on SmallerVox, 0.002% of pixels
different; the island under film from above, the same image (its waves and clouds move between runs);
film-fast over the lab's ocean, the same image (both draw film's black step lines on a wavy surface:
known-latent-issues 48).

`transparency_lab --renderer film-fast` (or `film`) draws any map with the gallery's film; on the ocean the water
is film's water (sea blue, glossy, no glow; seen through up to 30 units).

## Film's water, and the moving ocean (2026-12-18)

- **From inside water.** The camera's position is looked up in the scene (`filmPointInWater`: the grids' cells,
  then the loose chunks); in water its ray (`FILM_KIND_UNDER`) crosses water to the first thing that is not water,
  faded into the water's colour by the water crossed (the peel's `mediumLength`), its sun ray across water.
- **Per voxel, a shape's normal.** A water voxel's normal is the gradient of the empty cells within two of it
  (`filmWaterNormal`, across chunk edges); its sun ray leaves from its centre. Film's normal waves are off in
  the lab: the voxels are the waves.
- **Water rays cross water only** (`PjvPeelAccum::crossGlossiness`): jellyfish and glass are surfaces. The
  underwater ray stops where it comes back into water after air (`stopAtReentry`): a bubble's far wall, drawn.
- **Overlapping components.** Film asks the scene again after each handback; the peel (and its grant) is now
  carried along the chain (`filmTraceCarried`), and a peeling ray marches a loose chunk past a see-through
  nearest hit to find where its content begins (`pjv_scene.sc`, the loose loop). Without both, water over a
  submarine's chunk was crossed a voxel an ask, and the chunk's box showed as a solid cube. The lab's check is
  unchanged (notie and fast at most 0.01% wrong on the objects ocean and mixed).
- **The waves.** Three travelling waves; the columns that change are written into their 16^3 blocks and the
  chunks' tables rebuilt (`editTileBlocks`), on threads, and flushed: about 4000 blocks a frame, 7.5 ms of CPU
  editing and 3.7 ms uploading. 64^3 cells when moving; `--still` (and every check, bench and shot of the
  lab's own renderer) keeps it still. Film's shots move. The ocean has film-only views of a jellyfish, the
  submarine, a bubble column and the dome.

## On main (2026-12-21)

* The basic renderer's see-through shader (`basic_transparent.frag`) compiles the tie rule in
  (`PJV_PEEL_TIE_OPAQUE`). Example 36's sea writes whole water blocks under its islands, on the islands' lattice, so
  water and sand voxels tie along every slope; left to marching order, the water won, and each ask then passed the
  sand by half a voxel: 8-15 asks a pixel over the slopes, stripes along the terraces, about 96 ms to draw. With the
  rule: at most 5 asks almost everywhere, the slopes clean, about 42 ms (the GPU shared). Film does not define it.

## Open questions

- Tint is applied per *voxel* (`tint ^ voxels`), so a volume's colour depends on its resolution, not its
  thickness in world units. A per-world-unit tint would need a material scale.
- Which variant to promote (now: `lean` + `grant` without the tie, maybe `run`), and whether `PJV_Q_ANALYTIC`
  (expected attenuation for camera rays) belongs on `main`.
- Why `run` is still ~10% slower than `lean` on the ocean surface view.
- What is left on the ocean is the medium itself: a ray steps voxel by voxel through every brick that holds
  kelp and water. Storing a block's *background medium* (what its empty cells are filled with) instead of
  water voxels would let the march see only the kelp, at the dry cost (~12 ms), and integrate the water
  analytically between surfaces. A format change.
- Constant in-scatter is a look; real in-scatter dims with the light that reaches it.
