# Film on the island at 60 fps, no frame generation

Status: **in progress** (2026-11-29): agreed; the forest view at 16.1 ms (from 18.7): P1, P3's emitter floor, grids first and P4's depth of field built. Next: the plants grid (P6, the user's call). Asked for: the island drawn with film at 60 fps with frame generation off.

## Where it is

`ISLAND_BENCH=1 ./island_demo --seed 42` (new: each pass's GPU time over 240 frames of play, 2560x1440, frame
generation off), every effect on (leaf light, bloom, soft shadows, depth of field, motion blur, grain), the
world as played in:

| view (`ISLAND_VIEW`) | GPU ms | gbuffer | gi_spatial | gi_candidate | reconstruct | shadow_soft | sky_probes |
|---|---|---|---|---|---|---|---|
| start (the forest) | **20.31** | 6.55 | 2.52 | 1.89 | 1.79 | 0.94 | 0.82 |
| butterflies (a meadow) | **19.55** | 5.37 | 2.68 | 1.87 | 1.79 | 1.01 | 0.95 |
| backlit (a crown) | 13.98 | 3.81 | 1.50 | 1.27 | 1.58 | 0.32 | 0.60 |
| cave | 13.93 | 3.00 | 1.20 | 1.71 | 1.69 | 0.49 | 0.51 |

The rest, together, about 4.5 ms and nearly the same on every view: the sky filters 1.2, dof 0.5, di_sample 0.55,
resolve 0.4, normal_blur 0.3, display 0.28, motion blur 0.2-0.4, ssao 0.2, the HUD 0.05-0.2. Wall time is the GPU's
plus 0.6 ms: GPU-bound.

**The bench's noise.** The first run after a rebuild is up to 2 ms slow (the G-buffer 8 ms where it is 6: the
driver's pipelines warming); later runs agree within 0.2 ms. The table above was taken over several sessions and
reads 1-2 ms high: three runs of the start view after one discarded read 18.7 ms (G-buffer 6.56). Every number
below: the first run after a build discarded, three runs, their middle. The start view's pose is the same each
run (the bench prints it as an `ISLAND_LOOK`).

On the start view (a single early run, so high): leaf light off 17.27 ms (on: 20.31; G-buffer 5.12 -> 6.55, shadow_soft 0.62 -> 0.94, the
rest noise or the lighting's own rays seeing more lit texels); soft shadows off saves only shadow_soft (0.9).
Moving the plants model away (a test: is the overlap of two models what the rays pay for?) changed nothing.

## Target

The two heavy views at **15.5 ms or less** (16.6 less a millisecond for what the bench does not do: breaking,
debris, a full HUD, the critters at their busiest). About 5 ms off the forest view.

## Decisions

1. **Measured on the island, per view, every effect on.** `ISLAND_BENCH` on the four views before and after each
   step; the gallery's mall and San Miguel benches too, so the island is not paid for elsewhere.
2. **The image is kept, checked by captures.** Each step: captures of the four views against before (the
   `FILM_VIEW=2` direct light where a step touches shadows), and the user's eye on what changes. Stability over
   detail stays (the reuse just raised is not cut back for time).
3. **Coarser before fewer.** Rays that only ask "is anything in the way?" or "how open is the sky?" get coarser
   voxels sooner (the engine's LOD ramp) before any are dropped: a level coarser costs little in the image and a
   lot less in the march.
4. **Resolution last.** A lower render scale would do it at once and soften everything; only if the steps below
   fall short, and then asked first.

## Milestones (in order of what each is expected to save)

| | What | Expected | Proven by |
|---|---|---|---|
| **P1** | Leaf light: the sun's rays through foliage past the leaf's own crown marched coarse (a crown as bricks), stop at 5% left (1%), at most 3 rays (5) | 1.6 -> ~0.8 ms (built) | bench; `ISLAND_VIEW=cave FILM_VIEW=2` still black; backlit captures |
| **P2** | The G-buffer's sun ray: coarse past 32 finest voxels (64); the camera ray's own cost looked at (the island's march: steps per ray, by kind of cell) | ~1 ms | bench; penumbra captures (start, meadow) |
| **P3** | gi_spatial's visibility ray and gi_candidate's sky rays: coarse sooner (`FILM_SHADOW_INDIRECT_LOD`, `FILM_SKY_LOD` 16 -> 8); sky_probes the same | ~1-1.5 ms | bench; the sky light (`FILM_VIEW=1`) under trees and in the cave |
| **P4** | The post at window resolution: reconstruct (1.8: fetch-bound -- fewer, packed reads), the sky filters (1.2: a level fewer?), dof | ~1 ms | bench; captures |
| **P5** | Only if still over: ask -- a render scale step, or leaf light off by default on the heavy views | | |
| **P6** | The plants in the island's grid: one tile table a cell, not two over each other (the plants kept apart by their materials -- no collider, cleared by a strike -- rather than by a model of their own) | ~1-2 ms on every ray pass | bench; the self-test (gathering, plants cleared over a strike) |

Each milestone one commit, with its numbers here.

## As built

**P1 (2026-11-29): leaf light.** At most 3 rays through foliage (5), dark under 5% left (1%): the G-buffer 6.56 ->
6.12 ms on the start view. The rays past the first foliage marched as bricks from the start (`FILM_KIND_SHADOW_THROUGH`:
a coarse hit reads the nearest voxel's material in its brick; the plants are their own model, so a brick of leaves
never holds rock): 6.12 -> 5.88. Leaf light off: 5.05. The whole frame 18.7 -> 17.95 ms; leaf light's cost 1.6 ->
0.8 ms (not the 3 ms first read: noise). `ISLAND_VIEW=cave FILM_VIEW=2` still black (its brightest pixel 0).

**P2 (2026-11-29): the G-buffer's rays -- tried, nothing kept.** The sun ray coarse past 32 voxels (64): the
same (5.86 / 5.88 ms). Camera rays coarse by footprint (`FILM_CAMERA_FOOTPRINT`, off since F1): slower, 5.88 ->
6.12. The G-buffer's camera rays alone (no sun rays: a test) cost 3.8 ms of its 5.9 -- about 240 M rays a second,
the march's own speed; what is left there is the traversal.

**P3 (2026-11-29): the lighting's rays.** `FILM_SKY_LOD` and `FILM_SHADOW_INDIRECT_LOD` 16 -> 8: gi_candidate
-0.15 ms, the rest the same -- not kept (bricks close openings: the indirect light through them darkens). gi_spatial
without its rays costs 0.20 ms of its 2.2: the rays are the cost, not their pass. Of them, the emitters' shadow
rays were 1.25 ms: the island's 6399 lights are glowing mushrooms in its caves, and every sunlit texel drew one and
traced to it through the ground. **Built:** an emitter whose unshadowed light at a point is under 1e-4 of what
the sun gives a white surface is not drawn there (`filmLightTargetAt`, film.h's `DI_FLOOR` in `filmLights.w`; none
at night). gi_spatial 2.22 -> 1.18 ms, di_sample 0.54 -> 0.43; the start view 17.95 -> 16.9 ms. A cave by day
(the mushrooms' light): no light visibly lost (1e-5 and 1e-4 against none). (Skipping the ray where the light was
under 2% of the texel's sky light instead: 0.15 ms -- a pass costs what its slowest rays cost.)

**Where the rays' time goes (2026-11-29).** The camera rays' march counters (`PJV_MARCH_STATS`, read back once
from the G-buffer: a test, not kept), on the forest start view, per ray that hit: 7.1 chunk marches, 22.7
loose-BVH nodes, 37 march steps in all -- five steps a chunk; finding and entering chunks costs more than marching
them. The island and its plants are two **grids** of 8 m cells (64 voxels of 12.5 cm), laid over each other; the
536 loose chunks are the critters, particles, debris and tools.
- **Bigger chunks** (a test world at 256-voxel cells; 128 is not a size the generator's tree path takes):
  no clear gain (17.6 ms on its own pose) -- not the lever.
- **Grids first** (`PJV_SCENE_GRIDS_FIRST` in film_trace.sc, as Santa Fe and Mountains): the ground cuts every
  ray's walk of the loose BVH short. **Built.** The G-buffer 5.88 -> 5.5 ms, the start view 16.75 -> 16.1; the
  gallery's mall interior 15.83 -> 14.70 (G-buffer 3.16 -> 2.88). The nearest hit is the same either way.
- **The plants grid, not drawn** (a test): 16.6 -> 13.9 ms, marches a ray 7.5 -> 4.2. Some of that is the plants'
  own content (grass, flowers, crowns); most is that every cell is marched twice, once in each grid. See P6.

**P4, part (2026-11-29): depth of field 16 taps -> 8.** Its blur is at most a couple of pixels: dof 0.52 -> 0.32 ms.

| view | before (18.7 baseline) | now |
|---|---|---|
| start (forest) | 18.7 | **16.1** |
| backlit | | 12.4 |
| cave | | 12.8 |

**History that keeps up (2026-11-29).** The user saw laggy cloud shadows and ghosting on the rabbits. The resolve
kept a still pixel's history unheld for up to 64 frames (a cloud's shadow over still ground crept in), and held
a moving pixel's to its 3x3's range only (at a rabbit's edge the range holds the grass behind it: the rabbit read
half see-through; there before the reuse was raised, a little stronger after). Now **variance clipping**: history
held to this frame's 3x3 mean +- k spreads, inside its range -- 1.25 where it moved, 2.5 where it did not. The
rabbits and bees solid (`ISLAND_VIEW=rabbit`, the new still view of a rabbit's meadow); a still view's
frame-to-frame change 315 -> 329 (of 65535; mostly the grain). The resolve 0.40 -> 0.50 ms; the start view 16.2.

## Open questions

1. Is 2560x1440 the size to hold 60 at (the monitor here), or larger?
2. Leaf light is the largest single cost. If P1 falls short, is it acceptable as an option the "quality" preset
   turns on, rather than always on?
