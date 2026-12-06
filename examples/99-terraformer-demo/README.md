# 99 — Terraformer (demo)

A god's-eye view of a landscape 512 m across at 5 cm voxels -- a valley with a river and a lake, foothills, a
ridge with its strata showing in every cut -- made on worker threads at startup. Drawn with the renderer
gallery's film. Brushes come next (T2). Plan:
[terraformer](../../docs/plans/terraformer.md).

```bash
cd build/examples/terraformer_demo && ./terraformer_demo
./terraformer_demo --seed 7          # a fresh seed each run (printed); this repeats one
./terraformer_demo --size 128        # a smaller world, metres (a multiple of 6.4; default 512)
./terraformer_demo --sun 120,22      # the sun's azimuth and elevation, degrees
./terraformer_demo --headless-check  # or TERRA_SELFTEST=1: a 64 m world on the river, generated twice, no window
./terraformer_demo --bench           # the whole world generated, and its memory, no window
```

## Controls

| | |
|---|---|
| **middle drag** | turn the orbit round its target (in flight: look) |
| **wheel** | zoom (15-750 m) |
| **W/A/S/D**, **Q/E** | pan the target over the ground, turn |
| **F** | fly (W/A/S/D, R/E up and down, Shift fast, Ctrl slow); F again: back to the orbit round what the flight looks at |
| **arrows** | the sun round the sky, up and down (Shift: faster) |
| **G** | film's frame generation |
| **C** | print the camera as `TERRA_LOOK`, with the sun and the seed |
| **F1** | the dev layer: the GPU pool by level, the camera |

`TERRA_VIEW=overview|working|low` picks where the camera starts; `TERRA_LOOK="x,y,z,tx,ty,tz"` fixes it.
`TERRA_CAPTURE=path` saves `path.tga` once every cell is on the GPU, then exits.

## How it is made

| File | What |
|---|---|
| [`terrain.h`](terrain.h) | The landscape (a 2D height function, the river, the lake, the strata from the seed) and the one rule every voxel is made by: the skin (grass, soil, sand) by depth under its brick column's top and by slope, else the strata, read at `y - uplift`. Materials are uniform per 4^3 brick, so a buried stratum costs a byte a brick. |
| [`world.h`](world.h) | The scene: the ground and the water as two grid components of 128^3 cells (6.4 m), made on worker threads through `utils::TileTableBuilder`. A cell buried under the skin everywhere is a shared all-granite placeholder until an edit comes within a cell of it, then made real. The voxel hash and the memory count. |

The headless check generates the 64 m world twice (all threads, one thread) and checks the hashes match, that
another seed differs, that every table is well formed and that the heightmap agrees with the voxels. ctest runs it
(`terraformer_headless`).
