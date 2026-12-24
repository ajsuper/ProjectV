# World scale: what limits how much world fits, and the fixes

Status: **proposal**, 2026-12-04; S1, S3 and S4 built by [scene-optimization.md](scene-optimization.md) (its
S1-S5: a paged pool with no split, LOD under loading, `.data` v5). **Finishing proposed** 2026-12-06: the
remaining fixes restated against today's code (kept, redesigned or dropped, below) and six milestones,
W0-W5, in "Finishing".

> Measured on Teardown levels (Tuxedo Labs) converted from a local install with `mesh_voxelizer
> --td-*`. They are not in the repo and may not be redistributed, so their numbers are a record,
> not something a checkout can rerun. Credit: `SOURCES.md`.

## Why: what a voxel costs (2026-12-04)

A throwaway counter (`loadComposeFromDisk`, then `blobTiles` over the geometry pool) on four scenes. It is
kept since as `projv_voxel_report` ([`tools/voxel_report/`](../../tools/voxel_report/main.cpp)).

| Scene | Solid voxels | Structure (texels) | Material bytes | B / solid voxel | B / partial brick | Tiles (full bricks) |
|---|---|---|---|---|---|---|
| Island demo (`island-42`) | 148.9M | 45.2 MB | 147.4 MB | 1.29 | 71.4 | 1,974 of 2.70M bricks |
| Evertides Mall | 137.7M | 73.8 MB | 97.0 MB | 1.24 | 40.5 | 103,082 |
| West Point Marina | 59.2M | 39.0 MB | 46.2 MB | 1.44 | 38.2 | 14,373 |
| Hollowrock Island | 29.0M | 17.2 MB | 22.2 MB | 1.36 | 40.5 | 7,770 |

- About **1.3 B a solid voxel** everywhere; the GPU adds 25% (`paddedAlloc`).
- **Material bytes are most of it**: structure is 23% of the bytes on the island, 43–46% on the
  Teardown levels.
- On the RTX 3070 (8 GB) the island peaked at 3.1 GB with 1.0 GB of data textures, so the desktop, the
  film/restir-pt targets and bgfx take ~2.1 GB. The data textures get 85% of the rest: **~5.0 GB**.

These numbers are from before scene-optimization's S1. Its buried-brick sealing (D15 there) took the island's
voxels on the GPU from 192 MB to 80 MB, so the island row is now the CPU's and the disk's cost, not the GPU's.

## The limits, then and now

| Limit (2026-12-04) | Today (2026-12-06) | Where |
|---|---|---|
| Structure/material split 82:18 (`kGeomByteShare`) | **Gone.** Two banks by kind, each growing by pages as its kind needs them | `data_structures/gpuData.h` (`GPU_POOL_*`), `src/graphics/gpu_interface.cpp` |
| 2 GB per data texture (`kMaxTextureBytes`) | **Moved.** A bank is a texture array of 256 MB pages, at most 12 (`GPU_POOL_MAX_BANK_PAGES`): 3 GB a bank, **6 GB in all**. One Vulkan allocation stops short of 4 GB (RADV), and a fetch choosing between two arrays cost the march 7-10% | `gpuData.h` |
| (found 2026-12-04) A grow could pass the GPU's memory | **Fixed** (known issue #32): `bankGrowth` bounds a grow by the budget, the copy and the GPU's free bytes. A **repack** (when the budget is spent or blits are missing) is still bounded by the budget only | `graphics/voxel_pool_sizing.h` |
| CPU copy always full resolution | **Fixed** (S3): the rule picks a level per block; a coarse block is a chunk at its own resolution, drawn only (no body, no edits) | `utils/scene_loading.h` (`LoadDecision`, `loadByDistance`) |
| Files store full resolution only | **Fixed** (S4): `.data` v5 stores each block's levels (4-5% more file); a coarse read reads its level alone | `docs/reference/formats/data-file.md` |
| One chunk per block at every level | **Open.** A coarse block is still one chunk, so a ring 4x farther holds ~16x the chunks | `SceneGrid::coarseCells` |
| (new) Full-detail uploads stall | **Open.** 1-2 s frames while full-detail blocks upload: `sealBuriedBricks` clears an occupancy array over the whole brick box (134 MB for a 1024^3 block), and every blob over 4096 texels is padded 25% for edits a generated or locked blob never gets | scene-optimization, S6 "Found" (3) |
| (new) Coarse levels pick the wrong voxel | **Open.** The downsample keeps a coarse voxel's first child in Z-order, often an interior one: far grass shows as dirt | `utils::downsampleTileTable`; scene-optimization, S3 "Seen" |

## The fixes, restated

| | Fix (2026-12-04) | Now | Why |
|---|---|---|---|
| S1 | Size the textures from the scene's ratio | **Built** (scene-optimization S1) | -- |
| S2 | Raise the 2 GB texture cap, or a second texture per kind | **Dropped for now; kept as a condition.** The cap became 6 GB (two banks of 12 pages), past the 5 GB this 8 GB card gives the voxels. Only a larger card hits it; then the cheap step is 15 pages a bank (3.75 GB, still under RADV's 4 GB allocation) where the driver allows it, and a second array per kind only with the 7-10% fetch cost measured again | Nothing in view runs out of 6 GB; a second array costs every frame on every scene |
| S3 | LOD on the CPU under loading | **Built** (scene-optimization S3) | -- |
| S4 | Coarse levels in the file | **Built** (scene-optimization S4) | -- |
| S5 | Merged far chunks: one chunk for 4^3 blocks per level | **Kept, redesigned, gated on a measurement (W4).** Merged at load, not in the file: a far chunk is assembled on the loader's worker from 4^3 blocks' stored level (64 tables of 16^3 at level 1 make one 64^3 table) with `utils::TileTableBuilder`, which already builds a table a 16^3 block at a time. Drawn only, as every coarse block is (D5 there), so an edit to a merged chunk is dropped, as one to any coarse block is today | v5 files stay as they are; the merge is a loader detail. Built only if W0 shows chunk counts costing frame or load time on a world in view |
| S6 | *(Content)* The island's ground one material below ~1 m | **Kept, smaller, the user's call (W5).** D15 already seals buried bricks on the GPU (192 -> 80 MB), so what is left is the CPU's and the disk's bytes for buried colours, and a dug hole would show plain ground where it now shows colour noise | The GPU part is done; the rest is RAM, disk and a look |

Added from today's code:

| | Fix | Why |
|---|---|---|
| S7' | **Uploads without stalls**: `sealBuriedBricks` walks only occupied regions (the table's block masks), not the whole brick box; no 25% padding for a blob that will not be edited in place (a generated block, a block loaded coarse, a Locked component) | The ultra-res demo's 1-2 s frames; padding is a fifth of every large blob's pages |
| S8' | **A repack bounded like a grow**: the repack sized by `bankGrowth`'s rules (the budget, the old banks while they copy, the GPU's free bytes) | The case known issue #32's fix left out; a repack holds two sets of banks the same way |
| S9' | **Coarse levels built for looks**: a coarse voxel takes the most common material among its children that face empty space, its first child only when none do | Far grass drawn as dirt; the same rule serves the stored v5 levels (written by `writeDataFile`) and the downsample of v4 blocks |
| -- | Floating origin | **Not here.** Float precision binds past ~5x10^5 voxels from the origin (~5 km at 1 cm); no world in view goes there. Its own plan when one does |

(Primed so as not to collide with scene-optimization's S7, compaction, which stays "only if measured".)

## What it buys

*Arithmetic from 2026-12-04, before S1-S4 were built; W0 replaces it with measurements.*

**Pixel-matched clipmap.** At 1440p and a 70° horizontal field of view, a voxel of size `s` stays a
pixel or wider out to ~**2,100 s**. Full detail to there, then rings 4× farther and 4× coarser each:
area grows 16× a ring and surface voxels per m² fall 16×, so **every ring costs about the core**, and
the core costs the same at any voxel size (~14M surface columns, ~280 MB; ~1.1 GB with three rings,
assuming tiled ground at ~16 B a surface column; S6).

With S1–S5, on 8 GB and 100 GB of world on disk (area scales linearly with the disk):

| | Voxel | World | Full detail to | VRAM |
|---|---|---|---|---|
| Small, ultra-high resolution | 2.5 cm | ~4 km² (~2 × 2 km) | 52 m | ~1.1 GB |
| Large, medium resolution | 25 cm | ~390 km² (~20 × 20 km) | 520 m | ~1.1 GB |
| A 1,200 sq ft house, all resident at full detail, no LOD | 2 mm before S1; ~1.25 mm on the 6 GB pool | ~1,000 m² of surface (estimated) | everywhere | 1.2 / 3 GB |

At the island's current density (no S6) divide the areas by ~5. The ultra-res demo (scene-optimization S6)
is the one measured point so far: a 1 mm diorama, 252 blocks, 1.44 GB, all at full detail.

## Generated, never stored

A world generated on the fly and sent to the GPU drops disk and RAM out entirely; VRAM is the clipmap's
~1.1 GB at any voxel size. What limits resolution instead:

| Limit | Rule | At 1 cm | At 1 mm |
|---|---|---|---|
| **Generation keeps up with motion** | New voxel columns a second ≈ 5,600 v / s (all rings). Mountains generates ~0.5–1M columns/s on 16 threads (7.4 s for its whole clipmap; rough) | ~1.8 m/s (a walk) | ~0.2 m/s |
| **Float precision** (no floating origin; `mountains-santa-fe.md`) | Keep the float step under s/16: distance from the origin < ~5×10^5 s | ~5 km | ~500 m |
| **What a pixel resolves** | Ground 2 m from a standing camera is ~1 mm a pixel | Visible | Only close up |
| **Physics and editing** | Read a blob's CPU tile table; a never-stored world has none | A CPU bubble around the player | Same, coarser than drawn |

So **~1 cm** is a walkable generated world on CPU generation; **~1 mm** is the floor of what a standing
camera can see at all, and needs generation ~10–100× faster (compute-shader generation) and a floating
origin to move through at a walk. Generated worlds now have an engine path (`GeneratedGrid`,
`SceneLoader::openGenerated`, scene-optimization S6); faster generation is
[simd-generation.md](simd-generation.md)'s line, not this plan's.

## Finishing

One commit a milestone, with its tests; image-affecting ones checked with `projv_imgdiff` on gallery
captures, as scene-optimization did. GPU runs only with nothing else on the GPU (one program at a time).

| # | What | Size | Done when |
|---|---|---|---|
| W0 | **Measure today.** `projv_voxel_report --levels 3` on the island, the ultra-res diorama and the Teardown levels on hand; chunk counts and scene-table sync and upload time per ring under `loadByDistance` (world_loading, the ultra-res demo at 4x its bands); the upload stall (frame times while the diorama streams) | S | The numbers in this plan, replacing "What it buys"; W4's gate decided on them |
| W1 | **Uploads without stalls** (S7') | S-M | No frame over 50 ms while the diorama streams (`ultra_res_demo`, frame log); pages saved by the padding rule reported by `voxelMemoryStats`; fast renderer bit-identical, film within imgdiff's tolerance; an edit to a once-unpadded blob still lands (unit test: it reallocates) |
| W2 | **A repack bounded like a grow** (S8') | S | Unit tests beside `bankGrowth`'s: a repack never sizes past the budget less what it copies, nor past the GPU's free bytes; known issue #32's "Not covered" closed |
| W3 | **Coarse levels built for looks** (S9') | S-M | Unit test: a grass-topped dirt block's level 1 and 2 tops are grass; the v5 format unchanged. **The user judges** far grass and foliage in world_loading's bands and the island seen from its hill, against today |
| W4 | **Merged far chunks** (S5, redesigned), only if W0 shows chunk counts costing > 1 ms a frame or > 10% of load time on a world in view | M | Unit test: a merged chunk equals the 4^3 blocks' level drawn side by side; chunk count per ring flat in world_loading at 4x radius; no seam between merged and unmerged rings (**the user looks** at a flight). Otherwise written here as measured and not needed |
| W5 | **The island's ground as one material below ~1 m** (S6), if the user wants it after seeing a dug hole with and without | S | `projv_voxel_report` on `island-42` before and after (RAM and file bytes); island self-test passes |

When W0-W3 are done and W4 and W5 are built or ruled out, this plan is **built**.

## Open questions

Settled since 2026-12-04: (1) the rule gives a level per block (`LoadDecision::lod`); (2) one `.data` with all
levels (v5), and `saveComposeToDisk` writes them; (3) an edit to a far block is dropped, as for any coarse
block (scene-optimization D5); (4) the counter is `projv_voxel_report`.

1. W3: should a coarse level prefer what is seen from above (the sky's view), or from anywhere (any exposed
   face)? Grass on a cliff's face says the second; the island's canopy may want the first.
2. W5: one material below the ground is a look change in every dug hole. Wanted, or is the RAM fine as is?
3. S2's condition: is a card over 8 GB a target, or is this machine (and the Radeon 860M's shared memory) the
   bar?
