# 98 — Ultra-res (demo)

A diorama at a millimetre a voxel, every block at full detail: a floating chunk of ground eight metres
across, walled in by a ring of cliffs, warped and full of blobs, holes and overhangs, with rings of rock; grass blade by blade on
everything facing up, flowers, mushrooms, pebbles, bushes and trees leaf by leaf; vines and crystals
hanging from everything facing down. About 1000 blocks of 1024^3 voxels, most drawn coarser past the budget, made at startup on
worker threads with nothing on disk. Plan: [scene-optimization](../../docs/plans/scene-optimization.md) (D14, S6).

```bash
cd build/examples/ultra_res_demo && ./ultra_res_demo
./ultra_res_demo --voxel-mm 2        # the finest voxel (default 1)
./ultra_res_demo --vram-gb 3         # the voxels' budget (default: the GPU's free memory less 1 GB); past it the farthest blocks go coarser
./ultra_res_demo --seed 11           # another diorama
./ultra_res_demo --renderer film     # the gallery's film (default: its fast)
./ultra_res_demo --headless-check    # or ULTRA_SELFTEST=1: the generator and the loader at 4 mm, no window
./ultra_res_demo --bench-gen         # the generator alone: 18 full-detail blocks, timed (ULTRA_GEN_THREADS=8)
ULTRA_LOD_CHECK=1 ./ultra_res_demo --bench-gen   # levels 1 and 2 against full detail downsampled (ULTRA_LOD_SLICE=path: a cross-section; ULTRA_LOD_MODELS=1: the scanned boulders' blocks)
ULTRA_MODEL_SLICE=/tmp/m ./ultra_res_demo --bench-gen   # each scanned model's distance field across its middle, as PPMs
./ultra_res_demo --renderer film --boulders              # the scanned boulders alone on a flat floor
ULTRA_STRAY=all ./ultra_res_demo --bench-gen --boulders  # solid voxels well outside every model (ULTRA_TRACE=x,y,z: one voxel's decision)
```

## Controls

| | |
|---|---|
| **W/A/S/D**, **R/F** | move, up/down |
| **Shift**, **Ctrl** | fast, slow (slow enough to look at single voxels); 0.35 m/s without, 2.5 with Shift, 0.04 with Ctrl |
| **mouse** | look (Esc releases it, a click takes it back) |
| **C** | print the camera as `ULTRA_LOOK` |
| **,** / **.** | the river's current slower, faster (0 to 0.3 m/s; starts at 0.06) |
| **F1** | the stats: the pool's fill, blocks and bytes per level |
| **Left/Right**, **Up/Down** | the sun round the sky, up and down (Shift: faster); **T** plays a day |
| **[**, **]** | film's contrast |
| **H** | film's light shafts on/off |
| **P** | film's indirect light from the probe grid (the default) or its own ReSTIR GI and DI |
| **left click** (cursor caught) | blow: a cone of air along the look that lays the plants over |
| **G** | the wind: still, a breeze, a wind, a gale (0, 0.5, 1, 2) |
| **Z** / **X** | the gusts' coherence down, up (0: every plant on its own, 1: gusts lean patches together) |
| **V** | the most times a second a group is drawn again: as often as the workers can, 60, 30, 15, 8, 4 |
| **N** | the groups' size: 25.6 cm, 6.4 cm, 1.6 cm (about a plant each) |

`ULTRA_LOOK="x,y,z,tx,ty,tz"` puts the camera there; `ULTRA_CAPTURE=path` saves `path.tga` once every
block is in and uploaded, then exits (the panels hidden). `ULTRA_MAX_FRAME_MS` (3000) closes it on a
frame longer than that.

`ULTRA_RECORD=fps` with `ULTRA_CAPTURE=prefix` records instead: a fixed window (`ULTRA_RECORD_SIZE=WxH`,
2560x1440), every frame 1/fps s of film's time, and once every block is in and `ULTRA_RECORD_SETTLE` s (2) more
have passed, `ULTRA_RECORD_SECONDS` s (5) of frames saved as `prefix_00000.tga`, ..., then it exits.
`ULTRA_GLIDE=m/s` moves the camera forward along its look while it records:

```bash
mkdir -p rec
ULTRA_RECORD=30 ULTRA_GLIDE=0.06 ULTRA_LOOK=1.9,0.75,2.1,0,0.2,0 ULTRA_CAPTURE=rec/f ./ultra_res_demo --renderer film
ffmpeg -framerate 30 -i rec/f_%05d.tga -c:v libx264 -crf 18 -pix_fmt yuv420p glide.mp4
```

With film the indirect light comes from a grid of probes over the island, 20 cm apart
([probe-lighting](../../docs/plans/probe-lighting.md)). `ULTRA_PROBES=0` turns it off; `ULTRA_PROBE_SPACING`,
`ULTRA_PROBE_RAYS` and `ULTRA_PROBE_REACH` change it; `ULTRA_PASS_MS=1` logs the GPU time of each pass;
`ULTRA_LEVELS=1` logs the blocks, bytes and voxels at each level and the pool's pages beside the frame line.

The generator works out its noise eight points at a time with AVX2 where the CPU has it, and one at a time
elsewhere; both make the same voxels, bit for bit (`ULTRA_SIMD=0` forces the second; `--bench-gen` compares them).
A full-detail block takes about half a second on eight threads. Plan: `docs/plans/simd-generation.md`.

## How it is made

[`diorama.h`](diorama.h). Rock and ground are one density function: the island, blobs, holes and rings,
all through a domain warp, plus the rock's noise. A block is made at its level from that function,
prefiltered rather than downsampled: regions, blocks and bricks far from the surface (by the
function's slope bound) are whole or empty without a look; the rest are a trilinear lattice at the
brick corners plus, per voxel, the octaves down to two voxels. Everything that grows is a primitive
(tapered capsule, leaf, cap, crystal prism), placed once from vertical scans of where the surfaces are,
binned by the 16^3 blocks it crosses and drawn into their voxels. A block goes to the engine through
`utils::TileTableBuilder` and `SceneLoader::openGenerated`.

## The plants move

The herbs, vines and trees within 1.5 m of the camera move in the wind (`sway.h`). They are not warped
when drawn. Each plant's prims are bent by a wind field and drawn again into voxels on worker threads,
several times a second, in chunks of their own beside the full-detail blocks (`sway_layer.h`). Prims
that share a point move alike, so a blade's pieces, a tree's limbs and its leaves stay joined however
far they bend: centimetres, not the voxel or two that a per-voxel displacement can manage. The plants
are drawn in groups, either a square of ground each or a tree each. The groups nearest the camera that
have waited longest go first, each at the moment of the wind it was started at, so no group waits for
another. Groups past the radius are drawn once and stay still.

| | |
|---|---|
| `ULTRA_SWAY=0` | off: the plants stay in the blocks, still |
| `ULTRA_SWAY_RADIUS` (1.5), `ULTRA_SWAY_THREADS` (cores less 6), `ULTRA_SWAY_HZ` (0: unlimited) | how much moves, on how many threads, how often |
| `ULTRA_WIND` (1, at most 3), `ULTRA_COHERENCE`, `ULTRA_GROUP_CELL` (metres) | the wind and the groups, as G, Z/X and N |
| `ULTRA_SWAY_COARSE` (0.75 m), `ULTRA_LEAF_SAMPLES` | past this distance a group is drawn a level coarser; samples per leaf |
| `--sway-lab` | a small square of meadow and a bush on a flat floor, to try the motion |
| `--sway-bench` | the moving plants round the start, timed on 1 to N threads, no window |
