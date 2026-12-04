# 98 — Ultra-res (demo)

A diorama at a millimetre a voxel, every block at full detail: a floating chunk of ground a few metres
across, warped and full of blobs, holes and overhangs, with rings of rock; grass blade by blade on
everything facing up, flowers, mushrooms, pebbles, bushes and trees leaf by leaf; vines and crystals
hanging from everything facing down. About 250 blocks of 1024^3 voxels, ~1.4 GB, made at startup on
worker threads with nothing on disk. Plan: [scene-optimization](../../docs/plans/scene-optimization.md) (D14, S6).

```bash
cd build/examples/ultra_res_demo && ./ultra_res_demo
./ultra_res_demo --voxel-mm 2        # the finest voxel (default 1)
./ultra_res_demo --vram-gb 3         # the voxels' budget (default 5); past it the farthest blocks go coarser
./ultra_res_demo --seed 11           # another diorama
./ultra_res_demo --renderer film     # the gallery's film (default: its fast)
./ultra_res_demo --headless-check    # or ULTRA_SELFTEST=1: the generator and the loader at 4 mm, no window
```

## Controls

| | |
|---|---|
| **W/A/S/D**, **R/F** | move, up/down |
| **Shift**, **Ctrl** | fast, slow (slow enough to look at single voxels) |
| **mouse** | look (Esc releases it, a click takes it back) |
| **C** | print the camera as `ULTRA_LOOK` |
| **F1** | the stats: the pool's fill, blocks and bytes per level |

`ULTRA_LOOK="x,y,z,tx,ty,tz"` puts the camera there; `ULTRA_CAPTURE=path` saves `path.tga` once every
block is in and uploaded, then exits (the panels hidden). `ULTRA_MAX_FRAME_MS` (3000) closes it on a
frame longer than that.

## How it is made

[`diorama.h`](diorama.h). Rock and ground are one density function: the island, blobs, holes and rings,
all through a domain warp, plus the rock's noise. A block is made at its level from that function,
prefiltered rather than downsampled: regions, blocks and bricks far from the surface (by the
function's slope bound) are whole or empty without a look; the rest are a trilinear lattice at the
brick corners plus, per voxel, the octaves down to two voxels. Everything that grows is a primitive
(tapered capsule, leaf, cap, crystal prism), placed once from vertical scans of where the surfaces are,
binned by the 16^3 blocks it crosses and drawn into their voxels. A block goes to the engine through
`utils::TileTableBuilder` and `SceneLoader::openGenerated`.
