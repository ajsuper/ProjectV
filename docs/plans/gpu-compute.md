# GPU compute outside drawing

Status: **in progress** (2026-12-20). Agreed with the user 2026-12-19; C1, C2, E1-E5 (GPU editing) and E6 (example 36) built, and
editing parity with the CPU finished 2026-12-20 (FillEmpty, physics on a written-back chunk, carried blocks, shared
blobs, RT-core queries, the scene's CPU edits handed over; left: held edits past `cellBlocks` are lost, and a
GPU-edited chunk draws at LOD 0); C3 next.

## Why

`gpu::` has compute programs, storage buffers and dispatches ([compute-passes.md](compute-passes.md)), but
only a renderer folder uses them, and it shows:

* a dispatch belongs to a render view (`gpu::dispatch(view, ...)`), so work that is not drawing is dressed as a pass;
* the workgroup is 8x8, fixed by `pjv_compat.glsl`, and a folder dispatches over its output's pixels;
* nothing reads a storage buffer back to the CPU;
* a program cannot touch the scene's voxels on the GPU: every edit goes through the CPU and an upload.

## Decisions

| | Decision | Why |
|---|---|---|
| G1 | **Two paths** (the user's call). The **portable** one is the renderer folder: its compute passes grow to what a renderer's own GPU work needs (probe lighting, animation), declared in JSON, so the work travels with the folder. The **versatile** one is `graphics::ComputeJob` in code: less portable, anything a program wants, readback and headless work included | A renderer's probes or animations should move with the renderer; a program's own GPU work should not have to be dressed as one |
| G2 | **Jobs run before or after the views** (`gpu::COMPUTE_BEFORE`, `gpu::COMPUTE_AFTER`: two view slots past the 256 that run first and last), not in a view the program picks. The frame orders them and places the barriers, as it does a pass's dispatches | No view id to choose or collide with; "before the renderer" is what a simulation feeding the image needs |
| G3 | **The workgroup is the shader's own**: `#define PJV_GROUP_SIZE_X 64` (and `_Y`, `_Z`) before `pjv_compat.glsl`, 8x8 when it says nothing; read back from the SPIR-V (`gpu::groupSize(program)`), so a job is run over a count of invocations and the groups are worked out | A buffer of particles wants 64x1x1; a hand-kept copy of the size in C++ drifts |
| G4 | **`gpu::readback(StorageBuffer, offset, bytes)`** returns a `Pending<std::vector<uint8_t>>`, like a texture's: copied after the frame's views, ready a frame or two later, never waited for | The frame never stalls on the CPU |
| G5 | **A job edits voxels on the GPU through a buffer** (G10 of the draft): a chunk made *GPU-written* gets a blob whose every 4^3 brick in a box is a leaf (the brick budget, reserved up front: the user's call for a first version), and a storage buffer of those leaves, one texel each. A job writes the buffer; the engine copies it into the voxel pool on the GPU (a buffer-to-image copy, no CPU upload) | Writing the pool directly would make its 3 GB of textures storage images, and every shader's view of them change; a copy of the edited leaves is a few hundred kB |
| G6 | **What the CPU holds of a GPU-written chunk is its reserved shape**, so physics collides with it and a save keeps it. The example draws only. Honouring the flag in physics and saving (or reading the voxels back, G4) is later, if a program needs it | Says plainly what is true, rather than a flag half the framework ignores |
| G7 | **No async compute queue** until a job is measured waiting on the frame | One queue keeps barriers simple |

## Milestones

| | What | Check |
|---|---|---|
| **C1** | `COMPUTE_BEFORE`/`COMPUTE_AFTER`, shader-set workgroups, `readback(StorageBuffer)`, `graphics::ComputeJob` | A GPU test: a 64x1x1 job sums a buffer, the sum read back (llvmpipe and NVIDIA) |
| **C2** | GPU-written chunks (G5) and a new feature example, `35-gpu-compute` (`gpu_compute`): a voxel animation written by a job every frame, drawn by the basic renderer | No renderer folder; no voxel upload while it runs; the job's ms in the log |
| **C3** | The folder path: a compute pass's groups from its shader's size (G3), its storage buffers sized in `resources.json` | Film's probe update as a compute pass in its folder |
| C4 | A real user moves onto it, if it fits: the falling-sand automaton ([proposal](falling-sand-gpu.md)) | -- |

## C1 as built (2026-12-19)

* `vk_backend.h`: `VIEW_SLOTS` (258): views 256 and 257 are `gpu::COMPUTE_BEFORE` and `COMPUTE_AFTER`, recorded
  first and last; they take dispatches (and names, and timings) like any view.
* `pjv_compat.glsl`: `PJV_GROUP_SIZE_X/_Y/_Z`, 8x8x1 when unset; `ShaderVk::groupSize` from SPIR-V reflection
  (`gpu::groupSize`). A folder's compute pass now covers its output in groups of its shader's size (C3's first part).
* `gpu::readback(StorageBuffer, offset, bytes)`: copied after the views, in the frame's readback buffer.
* `graphics::ComputeJob` (`graphics/compute.h`): bindings kept between runs, uniforms by name, `scene()`.
* `gpu_compute` passes on NVIDIA and llvmpipe, validation clean. (On llvmpipe `gpu_voxel` and `gpu_pt-reference`
  differ from their references, which are NVIDIA's.)

## C2 as built (2026-12-19)

* `utils::denseTileTable`, `denseTileLeafIndex` (unit test: well-formed, every brick its own leaf).
* `gpu::copyBufferToTexture(view, buffer, offset, texture, layer, x, y, w, h)`, recorded after the view's dispatches.
* `graphics/gpu_voxels.h`: `makeGpuVoxels`, `publishGpuVoxels` (the leaves' run of pool texels, a row piece or a
  band of whole rows a copy), `pjv_gpu_voxels.sc` for the job's side.
* `35-gpu-compute` (`gpu_compute`): a wobbling ball and three orbiting ones, 128³, the basic renderer. The job and
  its copy: **0.037 ms** a frame (RTX 3070, 32,768 bricks). `--headless-check` (NVIDIA and llvmpipe, validation
  clean): the pool holds exactly the job's leaves, the job's voxels are the CPU's shape (0 of 183,568 differ), and
  the job adds no upload. (The scene's flush sends its cell map, 64 kB, every frame whatever changed: the known
  cost noted in `syncSceneTables`.)
* The user, in a window: "very cool, scale the size up greatly". Now 512³ by default (`--size`, up to 896³: a
  chunk's table must fit a pool page with the pool's room to grow), the shape scaled to the box; bricks far from
  the surface settled from their centre (4.0 → 1.0 ms at 512³). 896³: 719 million voxels, 5.1 ms.

## GPU editing: parity with the CPU (built, 2026-12-20)

The user, after C2: "the rendering cost matters. Do not take shortcuts in this example", then "I essentially want
compute to have basic editing parity with cpu". C2's dense table (G5) is a shortcut in both senses: every brick of
the box is marked occupied, so the march cannot skip empty space inside it (and the ray scene gets a box a brick),
and a job can only rewrite bricks inside a box reserved up front, one material a brick. The CPU edits anywhere in
the chunk's cube, a material a voxel, and re-encodes what it touched into a compact table: empty space unmarked,
solid runs as tiles, leaves only for partly filled bricks. Parity is the GPU doing the same.

What the CPU can do, and what the GPU will (`utils/tile_table.h`):

| CPU | GPU |
|---|---|
| `applyTileEdits(table, edits)`: voxels set (a slot) or cleared, in order, anywhere in the cube | A job appends `TileEdit`s to the chunk's edit list (`pjvVoxelEdit(voxel, slot)` / `pjvVoxelClear`), applied in the order of a key it gives (G13) |
| `editTileBlocks` with `TileBlockOp`: a block's cells edited (`Cells`), its empty voxels filled (`FillEmpty`), or cleared (`Clear`) | The same three ops a block, appended by a job; `Cells` hands the job's per-cell function the block's 16^3 voxels |
| Only the touched 16^3 blocks decoded and re-encoded; the rest carried over (copied, the table repacked) | The same: an untouched block's masks, leaves and runs copied as they are, never re-proved voxel by voxel (as built, 2026-12-20) |
| The table compact: masks true at every level, full bricks and blocks as tiles, leaves only for partial bricks, a material a voxel where a brick has several | The same encoding, **byte for byte** (G9) |
| The blob's table is what physics and a save read | Read back into the blob (G12) |

### Decisions

| | Decision | Why |
|---|---|---|
| G8 | **The tile table is the GPU's working form too.** A GPU-edited chunk's table lives in a storage buffer; edits decode the blocks they touch from it, and the encoder writes the next table. No second structure (no dense brick grid as the truth) | One format means the CPU's reader, the pool, physics and a save all read what the GPU wrote, with no conversion; and "occupancy must be invisible": no extra structure for a program to manage |
| G9 | **The GPU encoder gives the CPU's bytes**: the same tiles, ranks, leaf runs and material order as `emitTable`/`applyTileEdits` for the same voxels. Encoding is a block pass (each block's masks, leaf and byte counts), a prefix scan over blocks and regions, and a write pass | The proof of parity is equality: the same edits on both sides, the tables compared. And the march's cost is then exactly a CPU-built chunk's |
| G10 | **The region and block boxes are the chunk's cube** while the GPU edits it (a 1024³ chunk: 4,096 regions, 262,144 block entries, 6 MB), so an edit anywhere lands in a box that exists. Leaves and material bytes are compact, as on the CPU | Growing the boxes on the GPU would move every offset; the cube's index levels are small next to the leaves |
| G11 | **Room grows.** The chunk's pool range and buffers hold a capacity; the encoder writes its sizes to a small buffer read back each frame (G4). Past 3/4 of the capacity, the CPU doubles it (a new pool range, the buffers copied on the GPU); an edit list that would overflow is held, not dropped, and applied the frame the room exists | A fixed budget was "okay for the first version"; parity is editing anywhere, so the budget must follow |
| G12 | **Write-back is a pipeline's, not a chunk's** (the user's call: "off per voxel volume per compute pipeline ... one for editing, one for animation, one for fluid sim, and only the ones that should write back to the CPU actually do"). Each job that edits a chunk says whether its edits write back (on by default). A chunk then keeps **two tables on the GPU**: the *shown* one (every job's edits, in key order: what the pool and the renderers get) and the *kept* one (only the write-back jobs' edits and the CPU's: what is read back into the blob, `setBlobTiles`, for physics and saves, a frame or two behind). A frame with no write-back edit encodes only the shown table and reads nothing back. A CPU edit goes to both, as a write-back job's would | A brush's carving must reach physics and the save; an animation or a fluid's splashes must not, and must not cost a readback every frame. Two tables keep both true with one encoder, and the kept one is exactly what the CPU would hold had it made the write-back edits itself |
| G13 | **Edit order is a key the job gives** (a 32-bit sequence; ties broken by the voxel), not thread order. The CPU applies edits in list order; on the GPU threads append in any order, so a voxel edited twice in a frame takes the highest key. The same list sorted by key on the CPU gives the same table | Determinism: a GPU-edited chunk must render, and read back, the same on every run |
| G15 | **A frame's GPU edits are stages, in the order the program queues them**, as its CPU calls would be: a *block stage* (a job classifies candidate blocks -- `Clear`, `Solid(slot)`, or `Cells` -- then a second job edits the `Cells` blocks' voxels, a cell an invocation) or a *voxel stage* (a job appends voxel edits). A block a stage puts into cells is decoded first from what it is by then (the table, or an earlier stage's `Clear`/`Solid`), so stages compose exactly as `editTileBlocks` and `applyTileEdits` calls do. One encode at the frame's end | Parity is the same sequence giving the same table; one encode a frame keeps the cost of a stage at what it touches |
| G16 | **`Solid(slot)` and `Clear` take no cells**: the encoder reads them straight from the block's touched word. Only blocks a surface crosses cost cells (8 kB each) | C2's animation at 512^3 touches 32,768 blocks; its surface crosses a few thousand. Cells for all of them would be 268 MB |
| G17 | **A voxel stage orders by `(key, value)`** packed in a word: a 23-bit key and the value (0 clear, slot + 1), the largest winning on each voxel (one `atomicMax`), so the CPU gets the same table by sorting the edits that way and applying them in order | Determinism without sorting on the GPU |
| G14 | **A whole-volume rewrite is block ops**: C2's animation becomes `Cells` ops over the blocks it covers, written a block at a time to a 4 kB scratch cell grid each (in batches), so a 512³ shape costs what it changes, and the table it leaves is compact | The animation is the case where the dense box looked necessary; it is not |

### Milestones

| | What | Check |
|---|---|---|
| **E1** (built) | The GPU encoder (G8, G9): a table in a storage buffer re-encoded from its blocks; engine compute shaders (`shaders/engine/*.comp`, embedded like the fragment ones) | GPU test: random tables (tiles, partial bricks, several materials a brick) round-tripped, byte-identical to the CPU's |
| **E2** (built) | Voxel edits and block ops from a job (G13), anywhere in the cube, applied by the encoder; `graphics::GpuEditable` replaces `GpuVoxels` | GPU test: random edit lists, the GPU's table == `applyTileEdits` / `editTileBlocks` on the CPU, every byte |
| **E3** (built) | Room grows (G11) | GPU test: a chunk edited from empty to full, no edit lost, the pool range moved |
| **E4** (built) | Write-back per job (G12): the kept and shown tables, the kept one read back into the blob; CPU edits into both | GPU test: a write-back brush and a non-write-back animation on one chunk: the blob equals the CPU applying only the brush's edits, the pool shows both; physics collides with the brushed shape |
| **E5** (built) | `35-gpu-compute` on it, much bigger (the user: "make the scene much bigger since we will be using the normal rendering pipeline"): a terrain of many chunks, every one GPU-editable, the animation (G14, not written back) among them, and a brush (the mouse carves and fills, written back) **bigger than the CPU can edit in real time**, across chunks | Headless: the basic renderer's frame at a fixed view, C2's dense box against the compact table; the brush's ms on the GPU against `editTileBlocks` on the CPU for the same strokes; no voxel upload |

## E1 as built (2026-12-19)

* `utils::tileTableOverCube`, `tileCubeLayout` (the CPU's side: the same encoding with the cube's boxes);
  `emitTable` takes a `cube` flag.
* Engine compute shaders: `cmake/ProjectVEngineShaders.cmake` embeds `shaders/engine/*.comp` too;
  `ComputeJob(gpu::Shader)` runs one.
* `graphics/gpu_tiles.h`: `GpuTileTable`, `GpuTileEncoder`, six passes (`tile_stats`, `tile_regions`, `tile_scan`,
  `tile_clear`, `tile_write`, `tile_regions_write`; `tile_encode.sc`; a seventh, `tile_triage`, since 2026-12-20). Every block is re-encoded from its voxels,
  so the output is canonical whatever the source held. The clear strides (llvmpipe caught a 1024^3 clear at 89,716
  groups, past Vulkan's 65,535).
* `projv_gpu_tile_encode` (gpu label): a 256^3 table of every kind of block re-encoded, then 39 blocks edited from
  cells, then re-encoded again: **every word and every material byte equals the CPU's**, NVIDIA and llvmpipe,
  validation clean. 1024^3 with 1.9 million leaves (random mixed bricks, a worst case for bytes): 3.1 ms on an
  RTX 3070, equal too. Not yet: encoding only the regions an edit touched (every encode is the whole cube; E5 measures
  whether it matters).

## E2 as built (2026-12-19)

* `pjv_gpu_edit.sc` (the jobs' side, compute only) and the engine's `edit_*.comp`: reset, stage, args (two-dimension
  indirect sizes, under Vulkan's 65,535 groups), decode (a new cells slot from the table or an earlier stage's
  Clear/Solid), mark and voxels (G17's three runs: offer, write, clear the map). The encoder reads a touched block's
  kind straight from its word (G16).
* A block's cells slot is claimed before it is allocated: the first version let every invocation that lost the
  race leak a slot, and 50,000 edits on 64 blocks ran out of 2,048.
* `graphics/gpu_edit.h`: `GpuEditable`. `GeometryBlob::gpuEdited`: the loose BVH's box is the cube, the upload is
  never coarsened (`setBlobRenderLOD`) or sealed.
* `projv_gpu_edit` (gpu label): a 256^3 chunk of every kind of block; frame 1 a sphere (solid blocks, crossed blocks
  in cells, a slot by position) and 50,000 hashed voxel edits on 64^3 (equal and unequal keys on one voxel); frame
  2 a box cleared (whole blocks and half blocks). After each, **the table and its bytes equal the CPU's**, NVIDIA and
  llvmpipe.
* Not yet: the ray scene's boxes come from the CPU's table, so RT-core queries miss GPU edits (a GPU-built bottom
  level, after E5). Built after (2026-12-20): see "RT-core queries" below.

## E3, E4 as built (2026-12-19)

* `GpuEditable` keeps a *shown* and a *kept* target (tables, encoder, edit state each). A block stage written back
  runs on both; a voxel stage's job runs once and its edits are copied (`edit_copy.comp`); `applyEdits` uploads the
  CPU's edits as a voxel stage, each keyed by its place in the list (`edit_append.comp`).
* G11 is exact, not a guess: a frame adds at most 64 leaves and 4,160 bytes a cells block, so a table needs room
  for its last size read back plus that for each encode since; it doubles (both targets re-encoded into new tables
  on the GPU, this frame's stages with it; the old ones freed a frame later, their handles still named by this
  frame's commands) before an encode could run short. The room kept free is set by `cellBlocks`.
* Revised for E5 (a terrain of many chunks): the margin above was `cellBlocks` x 4,160 bytes x four frames, doubled,
  kept by every chunk whether edited or not -- ~90 MB a chunk at 512 cells blocks. Now each stage adds its own
  bound (its candidates, a box's blocks or a voxel stage's edit maps, at most `cellBlocks` a frame; plus a byte a
  block made solid), each encode keeps its bound until its sizes are read, and growth is by half: a chunk no stage
  touches holds its table and nothing more. The pool no longer uploads a GPU-edited blob's voxels (they are a frame
  or more behind the GPU's); the chunk copies its table whenever the pool's build or the range changes, so growth,
  repacks and rebuilds cost no upload. `release` trims the blob to the kept table and hands it back to the CPU.
* Also for E5: the kept target is made only when the tables differ. While every stage is written back, the shown
  table is the kept one (a brush's chunks: half the memory, each stage run once). A stage shown only, before any is
  written back (an animation), leaves the kept table the chunk's own as it was made: a copy of it is kept until a
  stage is written back, and the kept target is made from it then. One shown only after stages written back
  splits them mid-frame: the shown target's state so far (this frame's stages included) is encoded into the kept
  target's table, which encodes again the next frame with its own encoder, for its sizes and its write-back.
* The kept table is read back, at most one read in flight, bounded by the same margin; installed into the blob
  padded to the room (`setBlobTiles`, not dirty: the pool's copy stays the GPU's). An encode while a read is in
  flight is read when it lands (the first version dropped it, leaving the blob an encode behind).
* `projv_gpu_edit`: frames 1-2 as E2, the voxel stage not written back; frame 3, 20,000 CPU edits; shown and kept
  tables every byte the CPU's (the kept one with only the written-back stages), the blob the kept table; and a
  chunk filled from empty, 256 mixed blocks a frame for 24 frames, growing (three times since E5),
  every byte the CPU's; the pool's range read back where the renderers read it, the shown table; released, the blob
  the CPU's table unpadded; the modes: frame 1 splits mid-frame, the grown chunk stays one table, and a chunk
  shown only and then written back gets its kept table from its own. NVIDIA and llvmpipe.

* Revised again in E5: the per-stage bound was still ~50 times what a stage adds (a cells block adds a few leaves,
  not 64), so the animation's chunk held 38 MB for a 290 kB table, and its 3,072 cells blocks were not enough. The
  bound is gone; G11 is now as first drafted. See E5.

## E5 as built (2026-12-19)

* **G11, held not bounded.** `tile_scan` already flagged an encode past its table's capacity; now `tile_clear` then
  copies the source table through (words and bytes) and the writing passes write nothing, so the table is as it
  was. `edit_reset` sees the flag (`PJV_EDIT_HELD`, the encoder's work[2]) and keeps the touched blocks, their cells
  and any overflow flag: the next frame's stages add to them, and its encode applies all of it. The CPU grows the
  room to twice what a table is *expected* to hold -- its last size read back, plus how fast it grew an encode
  (the larger of the last rate and half the one before) times the encodes not yet read, plus two -- past three
  quarters of the room. In `projv_gpu_edit`'s fill from empty one encode holds (the first, with no rate yet) and the
  room grows three times, every byte the CPU's. A write-back waits while a table is short of room, and a split
  hands the shown target's edit state to the kept one (`edit_clone.comp`), so a held encode is never half applied.
  Limit: the frames held add up in `cellBlocks`; past it a stage reports out of cells, and those blocks are lost.
* **The example.** A terrain of `--terrain` chunks a side (8: 64 chunks of 256³ at 1/16 m, ~1 billion voxels in all,
  value-noise heights, five materials), generated by `TileTableBuilder` on threads. A chunk becomes GPU-edited when
  the brush first reaches it (`brushSettings`: 2,048 cells blocks, 8,192 candidates) and is released 120 frames after
  it last did. The animation is a 1024³ chunk whose box is `--size` (512), one block stage a frame over its blocks;
  its classify judges a block by its eight octant centres (a third fewer cells blocks than by its centre: 3,601
  against 5,222 at 512³). `--headless-check` (3×3 chunks): the animation against the CPU's shape at every other
  voxel (0 differ), one table, nothing written back; five strokes of ten points at radii 40 to 128, fills among them,
  against the same strokes by `editTileBlocks`: the blobs equal after write-back and after release, one table each.
* **What it costs** (`--bench`, RTX 3070, 1280×720): the dense C2 box draws in 5.47 ms and its job takes 0.88; the
  table draws in 0.52 and its stages and encode take 3.24. The brush: 0.18 / 0.37 / 0.73 ms a stroke on the GPU at
  radius 32 / 64 / 128 against 1.27 / 2.95 / 5.79 ms (4.0 / 7.1 / 16.4 the most) for `editTileBlocks` alone.
* Fixed after (2026-12-20): a chunk drew wrongly for a frame or two as a stroke first reached it. Three causes, each
  a frame: the pool prepared a padded GPU-edited blob on its worker thread and counted its bytes against the flush's
  budget, so its new range came a flush late (now placed at once, costing nothing); a chunk made GPU-edited had room
  for only what it held, so its first strokes were held while it grew (the brush now asks for room for a few of its
  largest); and a range moved while the new table did not fit it was left as the pool found it, another blob's
  texels (now the table before is copied in). `--frame-check` reads back every frame after a stroke and a drag:
  each is the settled image.
* Parity, finished after (2026-12-20). `FillEmpty` on the GPU: `pjvEditBlockFillEmpty(block, slot)` in a classify
  job; a block cleared earlier in the frame becomes solid, a solid one stays, any other is decoded into cells and
  its empty ones filled by an engine pass (`edit_fill.comp`) before the stage's cells job, which never sees it.
  Fills are listed from the stage list's end. `projv_gpu_edit` frame 2 fills a box after a clear in the same frame
  (cleared, half-cleared, the sphere's surface and solid blocks): both tables the CPU's, every byte.
* E4's physics check, built after (2026-12-20): `projv_gpu_edit_physics` carves a floor from under a sleeping crate
  with a compute job, written back, and the crate falls through; a block filled by `FillEmpty` under a dropped crate
  holds it at its top. The CPU's test of the same carve is `test_physics_edits.cpp`.
* Carried blocks, as built (2026-12-20): an encode copies an untouched block as the CPU's `readBlock` does -- a leaf's
  run is one slot when the leaf says so, a block solid when its region's full mask says so -- instead of re-proving
  each from its voxels. Both sides repack the whole table on an edit (`editTileBlocks` is `readBlocks` +
  `emitTable`), so a small stroke still costs the table's bandwidth: `projv_gpu_edit <dir> --bench` (a radius-12
  sphere a frame, not written back) gives 0.28 ms at 256^3 (96k leaves, 3.8 MB of bytes) and 6.7 ms at 1024^3 (3.4M
  leaves, 110 MB), was 0.29 and 6.95. Splicing touched blocks in place (the CPU's `applyTileEdits` does when they
  fit) is the next step for big chunks; it is speed, not parity.
* Whole blocks triaged, as built (2026-12-20): `tile_triage` (a block an invocation) gives a block known whole without
  its bricks -- an edit's cleared or solid one, a carried one its source holds empty or solid -- its record, entry
  and start at once, and lists the rest; `tile_stats` and `tile_write` run indirect over that list (groups 256 a row,
  under Vulkan's 65,535 in x). `tile_clear` zeroes the bytes the new table holds, not its whole room. A 1024^3 chunk
  that is mostly air and solid (example 36's sea) re-encodes in 1.57 ms with nothing touched, was about 2.2; a
  random-dense 1024^3 table, every block mixed, gains little (6.25 ms).
* Room bounded by the pool, as built (2026-12-20): a blob's geometry and bytes must each fit one pool page with the
  pool's padding, and `grow()` could pass that -- example 36's sea, started empty, read its first frame as growth of
  464k leaves a frame, grew to 3.7M leaves and 221 MB, and the pool left it out ("fits nowhere"): never drawn.
  `GpuEditable` now never takes more room than three quarters of a page each (`mostRoom`); past it an encode that
  does not fit is held (G11), and it says so once.
* Shared blobs, as built (2026-12-20): `GpuEditable` forks a blob other chunks share (`forkBlob`, then
  `releaseBlob` on the old one), as a CPU edit does, instead of refusing it; the others keep it as it was.
* RT-core queries, as built (2026-12-20): while a program reads the ray scene, a `GpuEditable` writes its shown
  table's boxes on the GPU after each encode -- a box a 16^3 block (`edit_ray_boxes.comp`), an empty block's a point at
  the cube's origin (lavapipe misses everything in a level of NaN boxes, the spec's inactive ones) -- into a bottom
  level of its own (`gpu::createRayBoxes(StorageBuffer, count)`), rebuilt after the frame's compute jobs before the
  views, with the top levels naming it (`refreshRayBoxes`). The blob names it (`GeometryBlob::gpuEditRayBoxes`), the
  ray scene uses it in place of one built from the CPU's table, and the custom index's top bit tells the shader
  (`pjvHardwareWalk`) to march a block a hit, not a brick. `projv_gpu_edit` casts 9,216 rays at a shown-only sphere
  with the RT cores and without: the same hits on NVIDIA and llvmpipe (224 missed on NVIDIA before, all the sphere's).
* The scene's CPU edits, as built (2026-12-20): `updateScene`'s edits to a GPU-edited chunk (`queueVoxelAdd` and the
  rest) are no longer applied to the CPU's table, where the next write-back undid them, but left on the blob
  (`GeometryBlob::gpuPendingEdits`) for its `GpuEditable`, whose `finish` applies them after the frame's stages, as
  `applyEdits` does (as many as `candidates` has room for, the rest at the next; `release` waits for them).
  `removeVoxelsNow`/`placeVoxelsNow` hand theirs over the same way, a whole block as its 4096 voxels. Edits
  outside its cube are dropped and logged, never turning it into a grid. `projv_gpu_edit_physics` clears a block
  under a crate with `queueVoxelRemove`; the crate falls and the written-back blob holds the edit.
* Next, if it matters: splicing touched blocks in place for big chunks (the 1024³ encode is bandwidth, above).

## E6: the most voxels changed in real time (built, 2026-12-20)

Asked for by the user: "an example that has the absolute largest number of voxels we can have modified in real time".
Feature example `36-gpu-edit-scale` (`gpu_edit_scale`).

| # | Decision | Why |
|---|---|---|
| S1 | **Counted on the GPU against what the chunk held**: the cells job compares each voxel it decides with the cell it read; the classify job names a block only when its state (empty, cells, one slot) differs from a frame ago, and counts it. Both reduced a subgroup at a time, read back without waiting | A number of voxels *changed*, not decided or rewritten; `--headless-check` proves it, two tables read back and compared voxel by voxel |
| S2 | **Per voxel and whole block reported apart** (the user's choice) | A block word changes 4,096 voxels for one write; adding the two silently would flatter the per-voxel work |
| S3 | **A shown-only mass effect, and a brush that writes back** (the user's choice) | Write-back costs a read a frame; the count is the GPU's, the brush shows parity still holds |
| S4 | **60 fps at 1440p with the basic renderer**, edits and drawing together, on the RTX 3070 (the user's choice) | "Real time" has to name a budget |
| S5 | **The sea's first table built on the CPU**, the same field mirrored | Started empty, its first frame read as growth and the room outgrew a pool page (now bounded, `mostRoom`) |

As built: one 1024^3 sea chunk (`--sea 1..3`), 864 voxels of it reachable by water, with nine 256^3 island chunks. On
the 3070, `--bench` (2560x1440, headless): 7.35 ms of edits, 2.95 ms of drawing, **141.8 M voxels changed a frame**:
3.2 M per voxel (of 46.8 M decided, in 11,434 blocks) and 138.6 M in whole blocks (33,833). In a window, 95 fps
and about 8.7 G voxels changed a second. What a frame costs, measured by ablation on one chunk: 1.6 ms fixed (the
encode of a table that did not change, after `tile_triage`), then the cells blocks -- decoding, the job, encoding
their bytes -- at about 0.4 us a block; a job's arithmetic (the sea's field) was never the cost, the bytes were.
Whole blocks cost almost nothing past the classify job: the depths' convection at 16 times its speed changes 139 M
voxels a frame at the cost of 2 M.

The sea, as built: twelve Gerstner waves (deep-water dispersion) with a wave-equation ripple layer the islands
reflect and the brush splashes, foam where the swell folds, breaks or the ripples steepen. The user found it too
chaotic and the simulation too weak to matter, and asked for a real tall-cell Eulerian sea (plan:
[tall-cell-sea.md](tall-cell-sea.md)).

## Open questions

- Answered: write-back per job, on by default (G12); the example gets a brush bigger than the CPU can keep up with,
  and a much bigger scene (E5).

- Answered: two paths (G1); C2 a new example, a GPU voxel animation (G5); a fixed brick budget is fine at first.
