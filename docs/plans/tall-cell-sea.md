# A tall-cell sea for example 36

Status: **in progress** (2026-12-22). Agreed with the user 2026-12-21; W1 built; W2 built and judged (below: the
second round, T14-T20, agreed 2026-12-21). The band's water became particles (FLIP, section F, 2026-12-22, judged
"super good" by the user); falling water and the worlds (section G, agreed 2026-12-22): the worlds, sources and
drains, confinement, the water drawn in 3D, whitewater and a taller band built (the user: "I am happy with where this
simulation is", 2026-12-22); the gorge (G6), a reset of the land and a first-person walker built after. Asked for by the user after E6 (`gpu-compute.md`): the Gerstner sea was "way too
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

### The second round (2026-12-21)

The user on W2: "the water behavior is accurate now, but far too smooth"; transparency "barely working, and only in
some chunks"; the foam poor, no spray or finer detail; "the waves are just bumps, not large crashing waves like I had
envisioned"; and the brush does nothing in squares with no island. Asked: 1-2 m surf, 60 fps at 1440p kept, the
march fixed in the framework.

| | Decision | Why |
|---|---|---|
| T14 | **Surf: a swell of 1-2 m breaking on gentle beaches.** The islands get shelves (about 1:15 from -6 m to the shore) and the swell grows (about 20 m long, 0.5-1 m amplitude), so it steepens over the shelf and plunges | Deep water never breaks a calm swell; a shoaling beach is what makes a breaker. A 0.3 m swell on 10 m islands read as bumps |
| T15 | **The water drawn from the 3D level set (T8 as first planned)**, not a height a column: a voxel is water where the level set, read trilinearly, is inside; the blocks the surface crosses decided voxel by voxel | A height a column cannot hold an overhang: a breaker's lip, a curl, a sheet over a rock. W2 drew heights for speed and so flattened every overhang the sim made |
| T16 | **The lip's resolution by measurement**: W4 draws 1/2 m cells' level set first; if a 1-2 m lip is too coarse (it is 2-4 cells), either finer cells in the surf zone (a nested 1/4 m grid round the shores) or a particle level set (marker particles at the surface, keeping thin sheets the grid smears) | Both cost; which buys a lip is a measurement, not a guess. The whole grid at 1/4 m was 6.1 ms (W1), over T11 |
| T17 | **Vorticity confinement**: each step a force along the vorticity's gradient (Fedkiw et al. 2001), scaled by a cell | The semi-Lagrangian grid damps swirl at 1/2 m; confinement gives it back, cheaply, where the flow already turns (a breaking crest, behind an island) |
| T18 | **Spray, foam and bubbles as GPU particles** (Ihmsen et al. 2012's diffuse particles): made where crests break, air is trapped and the water is fast; spray flies (gravity, drag), foam rides the surface with its flow and fades (streaks, not a dither), bubbles rise. Drawn as voxels: the particles mark a bit a voxel over the band, the classify job sends the blocks they mark to the cells job | The detail a 1/2 m grid cannot carry, at the voxels' 1/16 m; foam that moves with the water is what reads as real |
| T19 | **The march sees through a body where components overlap** (framework, `pjv_scene.sc`): where the ray's start lies in more than one component's bounds, the others are marched first and the see-through body is then passed in place up to the nearest of their hits, rather than handed back a voxel at a time | W2's clear water went black or flat wherever an island chunk's bounds overlap the sea: the peel restarted a voxel at a time and spent its budget in a few voxels. A see-through body in an overlap is any scene's case, not this example's |
| T20 | **The brush builds anywhere**: filling where no island chunk is makes one (empty) | The islands' chunks exist only where land was generated, so open sea could not be built on |

T11 stands: the sim, the edits and drawing within 16.6 ms at 1440p on the RTX 3070, the detail (T16-T18) scaled to
fit. The clear water (T13) is a toggle, measured apart.

## Milestones

| | What | Check |
|---|---|---|
| **W1** | The sim alone: the grid, advection, the multigrid solve with tall cells, the level set, its volume | Headless: still water stays still (under 1 mm/s after 60 s), the volume within 0.1% after 60 s, a standing wave in a closed basin at the deep-water period within 5%; its ms |
| **W2** | The sea drawn from it: the swell's maker and sponge, the islands as solids (T6), the classify and cells jobs reading the level set | A swell rolls in and bends and reflects around the islands; the counts still equal the tables' difference; the user judges the look |
| **W3** | The march through overlapping components (T19); the clear water's look; the brush anywhere (T20); flooding (T9: built in W2, its check kept) | The GPU renderer tests against their references; clear water reaches the bottom everywhere (a stop-reason capture); a beach carved away fills (headless); the user judges the clear water |
| **W4** | Surf: shelves and the larger swell (T14), the 3D level set drawn (T15), the lip measured (T16) | Headless: the counts still equal the tables' difference; waves break on the shelves (the level set overhangs: a column with water above air); the user judges the breakers |
| **W5** | Vorticity confinement (T17); spray, foam and bubbles (T18) | Headless: particles made only where the water breaks, conserved by their lifetimes; `--bench` within 16.6 ms; the user judges it |
| **W6** | The budget tuned, the docs | `--bench` within 16.6 ms at 1440p |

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

## W2 as built (2026-12-21)

* The sea drawn from the sim's heights (`sim_heights.comp`, then `surface.comp` between columns by Catmull-Rom), the
  swell made at -x with sponges at the other edges, the sea starting full of the swell; the islands solid from their
  tables' voxels, read again after each brush stroke, a cell the brush opens starting dry (`sim_open.comp`); splashes;
  `[` and `]` the swell's height. Judged by the user as accurate but smooth, bumps rather than breakers: T14-T18.
* T13 built as the basic renderer's `transparency` option (`basic_transparent.frag`, from `basic.sc`): Fresnel at the
  surface, one bend, film's in-march peel (analytic, unbounded layers), the body dimming by its colour. It works only
  where one component's bounds hold the ray (T19), and drew at about 29 ms against 6 ms opaque with the GPU shared.
* Found on the way: an engine shader's `.frag` include is not a build dependency (only `.sc` ones are), so the
  transparent variant kept a stale copy until the body moved to `basic.sc`.

## F: the band as FLIP particles (as built, 2026-12-22)

The 1/2 m level set could not say where water is inside a cell: the shore rode up, ghost water climbed the cut-outs,
half-filled cells showed their walls, and each rule added to hide it was another guess. The user asked for FLIP.

| # | Decision | Why |
|---|---|---|
| F1 | **APIC particles in the band, 8 a cell** (pos, velocity, the affine C: four vec4), room for 3 M, a free list; P2G in fixed-point atomics, G2P with C kept at 0.98 and each row clamped | Particles carry where the water is and its volume; APIC moves it without FLIP's noise or PIC's smoothing |
| F2 | **The land as voxel bits over the band** (5 words a voxel column, 160 voxels from -8 m; 7 and 224 since G3), the particles colliding with them -- stepping up 1/16 m, sliding, pushed out | Overhangs, cut-outs and half-cell steps as drawn; the 1/2 m solids only for the solve |
| F3 | **Pressure by MGPCG**: conjugate gradients, each iteration preconditioned by one V-cycle (`sim_apply`, `sim_dot`, `sim_dot_finish`, `sim_axpy`) | Bare V-cycles diverged with floating or thin solids and pits (the flood exploded) |
| F4 | **The water level from the particles** (`flip_phi.comp`): a cell's share of water from its count and their mean height, smoothed 3x3, water under water | No level-set advection, no volume correction |
| F5 | **Particles seeded and thinned toward what a cell wants** (the zones at the edges, the deep row), a shortfall of 4 before seeding, over 24 thinned | Without it particles pumped into piles and spikes |
| F6 | **Spray**: a particle with next to no water in its cell (and under it) flies on its own velocity under gravity, and stays spray until it lands in water; drawn as a ball of voxels apart from the sea (a bit a voxel, `flip_splat.comp`), not as the surface | Read from the grid it hung where it was thrown (persistent spikes); the user asked for "lone splashes" |
| F7 | (superseded by G5) **The surface drawn from the particles at the voxel** (their tops a voxel column, 3x3), with a chop of five short peaked waves under the 1/2 m cells | Sharp, as the user asked; the smoothed normals' falloff is the renderer's `normalFalloff` (0.8 here, M cycles it) |
| F8 | (superseded by G11) **Foam made by fast and falling water**, kept, spread and fading a column; drawn through a drifting lace in three thicknesses (white heaped, aerated, a streak) | Foam in flat sheets and in the particles' rows looked wrong |
| F9 | **The look's clock runs at most a 60th a frame** | On the sea's clock a slow frame recoloured more depth blocks, slowing the next: 60 fps fell to 20 |
| F10 | **A boat** (a 64^3 loose chunk, a rigid body on the CPU over 180 columns of hull, reading the sim's heights and flow back) | Something to float; the water does not feel it |

Checks (`--headless-check`): the voxels against the CPU, the swell, the brush written back, a carved beach and a
channel flooding the valley, the edge picking a state, the boat afloat and upright. 57-63 fps at 1440p on the 3070.

## G: falling water and three worlds (agreed 2026-12-22)

The user: "Build 3 different worlds that use this simulation ... are we able to do stuff like water falling out of a
pipe or over a dam/waterfall?" Chosen: the 3D upgrade, and a sea-stack coast, a river gorge with a dam, an atoll
lagoon (2026-12-22). Today the particles are 3D but the band ends 2 m over the sea (water above is deleted), the sea is
drawn as one height a column (a jet would draw as a wall to the ground), and water comes only from the swell.

| # | Decision | Why |
|---|---|---|
| G1 | **A world is a set of choices in the example** (`--world bay\|coast\|gorge\|atoll`): its land, its band's height, its swell, its sources and drains, the boat's start. The bay is today's | One example, one sim; a world is content |
| G2 | **Land from a 3D function** (solid at a voxel), not a height a column, for worlds that want it: arches, caves, stacks; the land bits, the solids and the CPU's land top read from the voxels as now | Overhangs are what the particles can already do (F2); a height field cannot make them |
| G3 | **The band's top per world**: +2 m for the bay, the coast and the atoll; about +10 m for the gorge (36 rows). The lid rises with it | A dam and a waterfall need water above the sea. The solve's cost grows with the rows: measured, not assumed |
| G4 | **Sources and drains**: a source a disc with a velocity and a flow (m^3/s), seeding particles a step; a drain a box releasing them | A river into the reservoir, a pipe out of the dam; the water must also leave |
| G5 | **The water drawn in 3D where it is in 3D**: a density from the particles at 1/4 m (a count a cell, atomics); a voxel is water where it is under its column's top and the density, read trilinearly, says water. A column's range reaches down to its lowest air under water, so those blocks are decided voxel by voxel | The column's top is the upper bound, cheap for open sea; the density carves the air under a jet, a sheet or a lip |
| G6 | **The gorge**: a reservoir behind a dam at about +7 m fed by a river (a source), a spillway falling as a waterfall into a gorge that runs to the sea, and a pipe out of the dam's face | The user's "water falling out of a pipe or over a dam" |
| G7 | **The coast**: cliffs with arches and caves and sea stacks the swell runs through and under. **The atoll**: a ring reef round a shallow lagoon, the swell breaking on the reef, calm inside | The user's picks |
| G8 | **60 fps at 1440p for the coast and the atoll; the gorge measured** (its band is about twice the rows) | The example's budget (T11) |
| G9 | **A whirlpool**: a basin 20 m across draining through a hole 2 m across in its floor, a jet along its wall keeping it turning (asked for by the user, 2026-12-22) | Whether the sim makes a vortex is a test of it: it did, at a 5 m/s jet once the hole was four cells across |
| G11 | **Whitewater as its own particles** (Ihmsen, Akinci, Akinci and Teschner 2012, "Unified spray, foam and air bubbles for particle-based fluids"; `white_*.comp`): a water particle near the surface makes them at its kinetic energy times its trapped air (the grid's velocity coming at it, six points) and its crest (the level set's curvature, convex, the water moving outward); spray, foam or a bubble by where it is (over, at or under the surface by 0.6 of a cell); spray ballistic, a bubble buoyant and dragged, foam carried on the surface; 2-8 s; 1 M room. Each whitens its voxel and counts into its column's foam | The user asked for "more developed foam generation algorithms" (2026-12-22); foam carried by the water shows its flow, and a voxel each draws lace and thickness |
| G12 | **Specular in the basic renderer** (`BasicRendererOptions::specular`, off by default; the framework's): a material's glossiness reflects the sun (GGX) and the sky (Fresnel at its IOR); the sea's water glossy (0.92, IOR 1.33), its foam matte | The user: "we need the normals to have a specular reflection of the sun and sky"; a mechanism any program asks for, the look in the example |
| G13 | **A gap under water is seeded only where it is shut in** (water, two particles or more, or land on its four sides and below) | Seeding under any full cell filled the air under a breaking wave's lip: a wall of water to the trough (seen by the user at a 2-4 m swell) |
| G10 | **Vorticity confinement** (T17, built for G9): a cell's curl, then a force h e (N x w) at the water's cells, before the solve; its strength a setting: 1.0 in every world, the user's pick (2026-12-22: 0.3 too weak, 2 too strong); 0-2 in steps of 0.1, `,` and `.` in the window | The user: "it is spinning, but it loses a lot of its angular momentum" -- the 1/2 m cells smooth spin away |

| | What | Check |
|---|---|---|
| **G-1** | Worlds (G1, G2) and the coast and the atoll | Headless as now, for each world; the user judges them |
| **G-2** | The band's top per world, sources and drains (G3, G4) | Headless: a source's flow arrives (the particles added match its rate), a drain removes it, nothing leaves through the lid below it |
| **G-3** | The water drawn in 3D (G5) | Headless: a jet over air draws with air under it; the voxels against the CPU still |
| **G-4** | The gorge (G6); the budget (G8) | The user judges the waterfall and the pipe; `--bench` a world each |

### G as built so far (2026-12-22)

* Worlds (`--world bay|coast|atoll|whirlpool`): the land a height a column less a carve (the coast's arches and cave),
  the land bits and the tables from the same; the boat's start a world's. The check runs the generic parts and 20 s
  of "the sea stays a sea" for the worlds other than the bay; the whirlpool's prints how fast the water turns at
  1.5-9 m from the hole.
* Sources and drains (G4) in `SeaSim::Settings` (`flip_emit.comp`; the drain in `flip_g2p.comp`, and no seeding in
  it). The whirlpool's jet: 1.6 m across, 0-18 m/s (`[` and `]`; the particles are held under 20 m/s).
* Confinement (G10): `sim_vorticity.comp`, three passes.
* The band's top (G3): +6 m in every world (28 rows; the land bits 7 words a column), not per world; `]` takes the
  swell to 4 m. About 4 ms a frame more.
* The water drawn in 3D (G5), not as planned: a density at 1/4 m carving air under the column's top kept the
  columns (the user: "I really don't like the water being drawn from the top particles"). As built
  (`flip_splat.comp`, `flip_occupancy.comp`): every particle near the surface marks a ball of 0.17 m in a bit a voxel;
  one-voxel gaps filled along each axis, the deep (level set under -3/8 cell) filled whole; then two passes of a 3D
  majority (14 of 27, the land counted as water) for the balls' lumps. A voxel in the band is water only where its bit
  is; the column's top only shades it and sets its foam, and its lowest air lowers its range. The chop (F7) is gone.
* Whitewater (G11), specular (G12), the seeding fix (G13).
* The gorge (G6, `--world gorge`), within the band's +6 m rather than a taller band: a river (a 2 m source, 2.5 m/s,
  about 8 m^3/s; `[` and `]`) fills a reservoir behind a dam; it leaves by a pipe 1 m across through the dam's foot
  (on a cell's centre, so the grid sees it open) and over a spillway notch at +4 m, a 7 m fall into a plunge pool; the
  gorge winds to the sea. All inside the edges' 8 m zones, which hold water to the sea level. Checked: the reservoir
  held at 3.7-3.9 m by the river, the sea a sea; the gorge's water running seaward failed in the 20 s checked (-0.08
  m/s: the swell up the gorge, or the pipe's water not yet there).
* Delete resets everything, the land as generated: the brush lets go of its chunks, the islands are generated again
  in place (`replaceChunkTiles`), the water's land tables rebuilt and uploaded, the water and the boat restarted.
  Checked headless: a stroke's clay gone after it.
* A first-person walker (C): a capsule 1.75 m on the CPU, standing on the voxels (a 0.4 m step), sliding along walls,
  buoyed by its share under the water and dragged toward the surface's flow (the boat's readbacks). Checked headless:
  it stands on the bay's shore, and walked into the sea the water takes it. The user: "That's great!"
* Not yet: the budget (G8) measured alone -- other programs shared the GPU in most of today's runs
  (alone, the bay: 34-46 fps).

## Risks

* The solve's cost: 2.6M band cells is more than Chentanez and Müller's grids. If two V-cycles do not fit in T11,
  cells of 8 voxels (1/2 m) halve the band in each axis.
* A level set's volume and its noise at a calm surface (T4): if the correction shows, a height a column for open
  water and the level set only near the islands is the fallback.

## Open questions

* T16: a nested surf grid or a particle level set, decided by W4's measurement.
* T18's particle count within the budget: decided by W5's bench.
