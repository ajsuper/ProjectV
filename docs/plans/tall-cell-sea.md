# A tall-cell sea for example 36

Status: **in progress** (2026-12-21). Agreed with the user 2026-12-21; W1 built, W2 next. Asked for by the user after E6 (`gpu-compute.md`): the Gerstner sea was "way too
chaotic, and the simulation barely matters"; wanted: "a more physically based and accurate simulation", a real
tall-cell grid, a calm swell rolling in, no wind, and the sea flooding the islands where they are carved.

## Why

Example 36's sea was a formula (twelve Gerstner waves) with a wave-equation ripple layer on top. Nothing moved water,
so the islands and the brush hardly changed it. A tall-cell grid (Irving et al. 2006; Chentanez and Müller 2011,
"Real-time Eulerian water simulation using a restricted tall cell grid") is how large water is simulated in real
time: a full 3D Eulerian solve in a band of regular cells at the surface, and one tall cell a column below, where deep
water barely moves. It fits the voxels: the band is decided voxel by voxel, the bulk is whole 16^3 blocks.

## Decisions

| # | Decision | Why |
|---|---|---|
| T1 | **The grid: cells of 4 voxels (1/4 m), a 1024^3 sea chunk 256 x 256 columns. Each column a band of 40 regular cells, from 8 m below the sea level to 2 m above, over one tall cell to the sea floor (48 m down)** | 1/4 m resolves a 16 m swell with 64 cells and keeps the band at 2.6M cells. The islands start 8 m below the sea level, so anything carved in them is in the band |
| T2 | **The band is fixed, not moving with the surface** (Chentanez and Müller move it a column at a time) | A calm swell rises half a metre and flooding stays above -8 m: nothing leaves the band, and a fixed band needs no re-gridding. A moving band stays possible if the sea gets rougher |
| T3 | **MAC velocities in the band; a tall cell has one pressure, one horizontal velocity a face over its height, and the band's lowest face on top** | Deep-water motion decays with depth (e^-ky: 4% at 8 m for a 16 m swell): the tall cell carries the bulk's pressure and slow flow, not detail |
| T4 | **The surface is a level set in the band**: advected semi-Lagrangian, redistanced every few steps, its volume held by a small global correction; **ghost-fluid pressure at the surface** | A level set floods pits and pours over edges, which a height a column cannot. Without the ghost fluid the pressure steps cell by cell and a calm swell turns to noise; level sets lose volume, and a sea must keep its level |
| T5 | **Pressure by geometric multigrid**: red-black Gauss-Seidel V-cycles, coarsened 2x in x and z and in the band's height, tall cells merged column by column, warm-started from the last step | The solve is the cost of an Eulerian sim; multigrid makes it a few passes over the grid. Its residual is logged by `--bench` |
| T6 | **The islands are solid from their voxels**: a land bit a voxel over the band (1024 x 160 x 1024 bits, 21 MB), uploaded from the CPU's tables at the start and, for the region it changed, after each brush write-back; a cell face's open fraction from its voxels | The sim sees the islands as drawn, carved ones included. That is what makes the sea flood them (T9) |
| T7 | **The swell comes in at one edge and leaves at the others**: a relaxation zone at the windward edge pulls the water toward a linear deep-water wave (its height and velocities), a sponge at the other three toward still water. Calm: 16 m long, 0.3 m high, a 3.2 s period, one direction. No wind | The standard way to make waves in a basin and not have them come back. A calm swell is the user's choice |
| T8 | **Drawing**: a water voxel is where the level set, read trilinearly, is inside and no land voxel is; a 16^3 block is whole water, whole air or decided voxel by voxel, by its cells' level set; the depths' blocks stay as E6 has them | The surface is as fine as the voxels (1/16 m), not the cells (1/4 m); water never shows inside land |
| T9 | **Flooding**: a cell the brush opens starts as air with no velocity; the solve fills it. Land the brush adds pushes the water out | The user's ask: carving into the sea floods the island |
| T10 | **Foam where the water breaks or rushes**: made where the surface falls fast or the flow converges (run-up, a flood pouring in), carried along the surface, fading | Real foam marks real motion, not a formula's fold |
| T11 | **A fixed 60 Hz step, at most 4 ms on the RTX 3070**; the edits and drawing as in E6 | The example's budget is 16.6 ms at 1440p (E6, S4) |
| T12 | **The sim lives in the example**, not the framework | A sea is policy (`architecture.md`); promoting a water sim is the user's call later |
| T13 | **A toggle draws the water with real transparency** (asked for by the user, 2026-12-21): the sea through a renderer that refracts and sees through water, the basic renderer's opaque voxels the default | The basic renderer draws albedo only; transparency is a renderer's, so the toggle switches the sea's look, not the sim |

## Milestones

| | What | Check |
|---|---|---|
| **W1** | The sim alone: the grid, advection, the multigrid solve with tall cells, the level set, its volume | Headless: still water stays still (under 1 mm/s after 60 s), the volume within 0.1% after 60 s, a standing wave in a closed basin at the deep-water period within 5%; its ms |
| **W2** | The sea drawn from it: the swell's maker and sponge, the islands as solids (T6), the classify and cells jobs reading the level set | A swell rolls in and bends and reflects around the islands; the counts still equal the tables' difference; the user judges the look |
| **W3** | Flooding: the land bits follow the brush (T9) | Headless: a channel carved from the sea into an island fills within a few seconds, and the volume holds |
| **W4** | Foam (T10), the budget tuned, the docs | `--bench` within 16.6 ms; the user judges it |

## W1 as built (2026-12-21)

* `sea_sim.h`/`.cpp` (`SeaSim`) and `shaders/sim_*.comp` (fourteen passes): velocities carried semi-Lagrangian (RK2)
  with gravity, extrapolated up into the air a column at a time, the divergence, warm-started multigrid V-cycles
  (red-black Gauss-Seidel, 2 + 2 sweeps, coarse types restricted each cycle, the coarsest level solved in one group),
  the gradient with the ghost-fluid surface, the level set carried, redistanced twice (cells beside the surface
  frozen), and its volume held on the GPU (a fixed-point sum and a shift, no readback). Every array holds the tall
  cell as row 0, so one index serves both kinds of cell.
* **T1 changed: cells of 8 voxels (1/2 m), 128 x 128 columns and a band of 20 for a 1024^3 chunk** -- the risk named
  below. At 1/4 m a V-cycle cost 1.9 ms on the RTX 3070 (2.7M cells) and the rest of a step 2.2 ms: 6.1 ms with two
  cycles, still water at 0.7 mm/s. At 1/2 m a step is **1.28 ms**. The surface is still drawn at the voxels (T8).
* `gpu_edit_scale --sim-check`, on the 3070 at 1/2 m: still water moves 0.05 mm/s after 60 s (one cycle: 1.3 mm/s
  at 1/4 m, so two); the volume is within 0.019% after 60 s; a standing wave 16 m long in a closed basin has a
  period of 3.30 s against deep water's 3.20 (3%, the grid's: four cycles give the same) and keeps its height over
  10 s.

## Risks

* The solve's cost: 2.6M band cells is more than Chentanez and Müller's grids. If two V-cycles do not fit in T11,
  cells of 8 voxels (1/2 m) halve the band in each axis.
* A level set's volume and its noise at a calm surface (T4): if the correction shows, a height a column for open
  water and the level set only near the islands is the fallback.

## Open questions

* None blocking. A moving band (T2) and a rougher sea are for later, if wanted.
