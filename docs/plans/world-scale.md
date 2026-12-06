# World scale: what limits how much world fits, and the fixes

Status: **proposal**, 2026-12-04. S1, S3 and S4 were built by [scene-optimization.md](scene-optimization.md) (its S1, S3–S5: a paged pool with no split, LOD under loading, `.data` v5); S2, S5 and S6 open. Five engine fixes (S1–S5) and one content fix (S6),
each small; together they move the limit on world size from VRAM and RAM to disk.

> Measured on Teardown levels (Tuxedo Labs) converted from a local install with `mesh_voxelizer
> --td-*`. They are not in the repo and may not be redistributed, so their numbers are a record,
> not something a checkout can rerun. Credit: `SOURCES.md`.

## Why: what a voxel costs (2026-12-04)

A throwaway counter (`loadComposeFromDisk`, then `blobTiles` over the geometry pool) on four scenes:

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

## The limits as built

As measured before [scene-optimization.md](scene-optimization.md) landed: `kGeomByteShare` and the fixed split are
gone (a paged pool), the loader picks a level of detail, and files are `.data` v5.

| Limit | Where | Effect on 8 GB |
|---|---|---|
| Structure/material split 82:18 | `kGeomByteShare`, `src/graphics/gpu_interface.cpp` | Material texture gets ~0.9 GB and fills first; structure texture ~85% empty. **~0.73B** solid voxels resident (island-like), ~1.0B (Teardown-like) |
| 2 GB per data texture | `kMaxTextureBytes`, same file | Caps each texture even with the split fixed: ~1.7–2.4B |
| CPU copy always full resolution | `downsampleTileTable` runs at upload only (`gpu_interface.cpp`, blob upload); `SceneLoader` has no LOD | Loaded far blocks cost full-resolution RAM. On 31 GB: a saved world of ~1.1 km radius at 12.5 cm |
| Files store full resolution only | `.data` v4 | A far ring reads every full-resolution byte to throw most away |
| One chunk per block at every LOD | 64³ grid cells | Chunk count grows 16× per ring |

## Fixes

| | Fix | Why | Expected |
|---|---|---|---|
| **S1** | Size the two data textures from the **scene's measured ratio** (or grow each on its own), not the 82:18 constant | The constant assumes ~96% uniform leaves; measured content is 23–46% structure by bytes | ~2× resident voxels. One-line stopgap: `kGeomByteShare` ≈ 0.3 |
| **S2** | Raise `kMaxTextureBytes` (bgfx's `storageSize` is `uint32`, so just under 4 GB), or a second texture per kind | After S1 each texture hits 2 GB before the 5 GB budget does | To the budget: ~3.1B (island-like), ~3.5B (Teardown-like). The material index is a `uint32` byte offset (2^30 texels of 4 B): check it at the same time |
| **S3** | **LOD on the CPU under loading.** The loading rule gives a level per block; after a read, coarsen (`downsampleTileTable`), install with `replaceChunkGeometry`, free the full-resolution table. Refining re-reads the block | Storage LOD saves VRAM only; RAM holds every loaded block at full resolution | RAM ≈ VRAM. Edited blocks stay full-resolution in the kept store (`keptBlocks`) |
| **S4** | **Coarse versions of each block in the file** (`.data` v5, or a sidecar) | With S3 alone a far ring still reads full-resolution bytes | Far rings read only coarse bytes; ~7% more disk |
| **S5** | **Merged far chunks**: at each LOD step one chunk stands for 4³ blocks | Keeps the chunk count per ring flat (~33 chunks of radius when full detail ends at the pixel-matched distance, below) | Chunk counts like the Evertides Mall's (~10k) at any voxel size |
| **S6** | *(Content, the island demo's generator)* One material below ~1 m of ground | A tile must be one material; per-voxel noise stores the island's ~9 m of ground as 2.7M partial bricks | Cost follows the surface, not the volume: ~5–8× more area for the same memory. **Inferred, not measured** |

## What it buys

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
| A 1,200 sq ft house, all resident at full detail, no LOD | 2 mm today; 1.25 mm with S1–S2 | ~1,000 m² of surface (estimated) | everywhere | 1.2 / 3 GB |

At the island's current density (no S6) divide the areas by ~5. These are arithmetic on the measured
bytes, not runs on the GPU.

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
origin to move through at a walk.

## Open questions

1. S3's rule: does the program give a level per block (as `requestChunkLOD` takes a resolution), or does
   the loader derive it from distance and the pixel-matched radius?
2. S4: one `.data` with all levels, or a sidecar per level? A file written by `saveComposeToDisk` must
   regenerate its coarse levels on save.
3. S5 and editing: an edit to a merged far chunk -- refuse (it is far), or refine first?
4. The counter used here: worth keeping as a tool (`tools/`) for re-measuring after S1/S6?
