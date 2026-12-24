# Scene optimization: bigger worlds in the same memory

Status: **built** (S0–S6), 2026-12-04; S7 only if measured. **S0 done** (2026-12-04): the split is wrong everywhere measured, and buried
coloured bricks are most of the island (D15, new). **S1 done** (2026-12-04): a paged pool in two banks by
kind, no fixed split, buried bricks sealed; the island's voxels take 80 MB on the GPU where they took
192 MB, at the same frame time. **S2 done** (2026-12-04): the program's budget, banks that grow by GPU
copy, a first build that streams; the island enters with no GPU time on the main thread (was 1.8 s).
**S3 done** (2026-12-04): the rule picks a level; coarse blocks are drawn only. **S4 done** (2026-12-04): `.data` v5 stores each block's levels. **S5 done** (2026-12-04): a detail budget coarsens far blocks first. **S6 done** (2026-12-04): the ultra-res demo, a 1 mm diorama. **D10 revised** (2026-12-08): a program's budget is reached, not two thirds of it. S7 only if measured.

Asked for: stream blocks with the load rule and let the rule also pick a level of detail; size and
allocate the voxel textures properly, including the split between geometry and materials; make the
voxel parts of the engine handle larger worlds. Then a demo that generates a world at runtime and
uploads it at the highest resolution that fits in about 5 GB of VRAM.

## Goals

| # | Goal | Check |
|---|---|---|
| G1 | **The rule picks detail as well as presence.** `loadNear` keeps working unchanged | A rule that asks for coarse far blocks: far blocks are read, held and drawn coarse |
| G2 | **A coarse block costs coarse memory everywhere**: disk read, CPU and GPU | Headless: bytes read and resident for a far block are about 1/16 of full detail per level |
| G3 | **Voxel memory is one budget the program sets**, not 85% of what happens to be free | Set 5 GB and see the textures sized to it; stats report the fill |
| G4 | **No single-texture ceiling.** Today one texture is capped at 2 GB, and 4 GB wraps bgfx's uint32 size | A scene of more than 4 GB of voxels draws |
| G5 | **No split to tune** between geometry and materials, and no stall when the pool grows | `kGeomByteShare` is gone; growing the pool doesn't stall a frame for seconds |
| G6 | **Image and frame time unchanged** for a scene that fit before | `projv_imgdiff` on gallery captures; bench within 2% |

## Where it stands

| What | Today | Where |
|---|---|---|
| Load rule | Returns `Presence` (Absent / Kept / Active) only | `utils/scene_loading.h` |
| Disk | `.data` v4: one tile table per block, full detail. A block table makes one block readable alone | `docs/reference/formats/data-file.md` |
| LOD | `GeometryBlob::renderLOD` / `requestChunkLOD`: **GPU-only** coarsening. The CPU keeps full detail, and the upload downsamples (`downsampleTileTable`), 4x per axis per level. A far block loaded from disk is read and held at full detail | `scene.h`, `gpu_interface.cpp` `effectiveBlobTiles` |
| Coarse native chunks | Already work: `replaceChunkGeometry` installs a chunk at a lower `header.resolution` (the terrain generator's rings) | `scene.h` |
| Textures | Two data textures: tree (RGBA32U, 16 B) and material IDs (RGBA8U, 4 B) | `gpu_interface.cpp` |
| Budget | 85% of reported free VRAM (`kVramFraction`), 256 MB fallback before the first frame. First build: 4x the scene (`kFirstBuildHeadroom`) | same |
| Split | Fixed 82% geometry / 18% materials in bytes (`kGeomByteShare`), measured once on uniform-leaf content | same |
| Ceiling | 2 GB per texture (`kMaxTextureBytes`); >= 4 GB wraps and draws nothing | same |
| Growth | When an upload no longer fits, the textures are recreated and **every blob repacked from the CPU** | `growDataTextures` |
| First build | 2.7 s of the island's 3.1 s world entry, on the main thread | island-demo.md D16 |

## Decisions

### The rule and loading

**D1. The rule returns a decision, not just a presence.**

```cpp
struct LoadDecision {
    Presence presence = Presence::Absent;
    uint8_t  lod      = 0;               // levels below full detail; each is 4x coarser per axis
    LoadDecision(Presence p = Presence::Absent, uint8_t l = 0);   // implicit: old rules still compile
};
using LoadRule = std::function<LoadDecision(const LoadCandidate&, std::span<const Viewer>)>;
// LoadCandidate gains `currentLod`, for hysteresis, beside `current`.
```

*Why:* the rule already sees the block and the viewers, so it is the place that knows the distance.
`lod` counts levels, as `requestChunkLOD` and `renderLOD` do, and each level is 4x per axis because the
tile table's levels are 4x apart (open question 2). The implicit constructor keeps every existing rule
and `loadNear` source-compatible.

**D2. A distance-band policy.**

```cpp
LoadPolicy loadByDistance(std::span<const DetailBand> bands, float margin = 0.1f);
struct DetailBand { float radius; uint8_t lod; Presence presence = Presence::Kept; };
// { {64, 0, Active}, {256, 0}, {1024, 1}, {4096, 2} }: Active near, coarser with distance, Absent past the last band
```

It sets its own `LoadHint` from the last radius and keeps a margin on each band edge, as `loadNear`
already does, so blocks don't flicker between levels.

**D3. Coarse levels are stored on disk: `.data` v5.** Each block holds a pyramid: level 0 is today's
tile table, and each further level is 4x coarser, down to a 4^3 floor. The block table gains an offset
and size per level, so a coarse load reads only its level. A level costs about 1/16 of the one above,
so the whole pyramid adds roughly 7% to the file. `writeDataFile` builds the levels with
`downsampleTileTable`. **v4 files are still read:** a coarse load of a v4 block reads level 0 and
downsamples on the worker. That is correct, just not cheap. *Why:* without stored levels, G2 fails at
the disk and in CPU memory, which is where a large world runs out first. With 4x bands, each band holds
about 16x the blocks of the one inside it, and a stored level costs about 1/16 of the level above, so
**each band reads about the same bytes**. Deriving levels at load reads every block at full detail, so
**each band reads about 16x the one inside it**: with four bands, the far band reads ~4000x the near
one, and the reads and downsampling land exactly where the world is biggest. Storing the levels costs
~7% of the file and is written once.

**D4. A coarse block is a chunk at a coarse native resolution.** `header.resolution` is divided by
4^lod and `scale` multiplied by 4^lod, which is the path `replaceChunkGeometry` already supports. A
change of level swaps the blob in place: the old level stays drawn until the new one is installed, so
nothing pops out. `renderLOD` stays, for programs that hold full detail and only want to save VRAM.
*Amended 2026-12-04:* "installed" was the scene, not the GPU. A large blob reaches the GPU frames later (prepared
on a thread, the upload rate), so the old level went and left a gap until it did. `LoaderConfig::holdUntilUploaded`
keeps the old level until the new one's blob is uploaded (no longer dirty): a new coarse copy is staged, made but
not listed, and listed then; new full detail loads beside its coarse copy, which the renderer draws instead until
the full detail is up. Off by default: a program that never uploads would hold forever. The ultra-res demo's
window turns it on.

**D5. Physics and edits need level 0.** A block loaded at `lod > 0` is for drawing only:
- **Physics:** it has no body. Support treats it as an unloaded block (W4: a voxel touching it is anchored).
- **Edits:** an edit to it is dropped and logged, as an edit to an unloaded block is today.
- **The rule's job:** the play area must be lod 0. `loadByDistance` makes Active bands lod 0.

*Why:* bodies and edits built from coarse voxels would be wrong in ways nobody would see until
something fell through the ground.

**D6. Edits show at a distance.** An edited block keeps full detail in the overlay. A coarse load of an
edited block downsamples the overlay copy on the worker. Loading never loses an edit (world-loading
G4), at any level.

**D7. Shared blobs are keyed by (source block, level).** Two instances of one block at the same level
share a blob; at different levels they don't.

### Textures and memory

**D8. One voxel pool: materials move into the RGBA32U texture.** Geometry and materials share one
allocator, so there is no split to tune (G5), and `kGeomByteShare` goes. Material offsets stay in
bytes; the shader fetches the 16-byte texel and picks the byte. **Gate:** the bench must stay within 2%.
If the extra fetch width costs more than that, the fallback is two pools whose split follows the
measured demand at each grow. *Why:* a fixed split is wrong for any content unlike what it was measured
on (sparse materials, debris, the island's foliage). Overflowing the material side drops bytes and
draws wrong colours while geometry space sits free.
*Revised in S1:* **two banks by kind, each growing on demand.** One pool needs one texture per 4 GB at
most (RADV's `maxMemoryAllocationSize` is just under 4 GB, and bgfx keeps a texture's size in a
uint32), so past 3 GB it takes a second texture -- and a fetch that chooses between two by page cost
the film bench 7-10% in `gbuffer` and `gi_candidate` (1.91 -> 2.05 ms), even with every page in the
first. So bank 0 holds the tables and envelopes and bank 1 the material bytes, each with its own
`PagedAllocator`, and every fetch knows its bank. There is still no split to tune: each bank gets the
pages its kind fills at each pack, so the split follows the scene. The cost: neither kind can pass 3 GB
(12 pages), 6 GB in all -- past this machine's 5 GB target.

**D9. The pool is a 2D texture array of fixed-size pages.** A page is 2^24 texels (4096 x 4096
RGBA32U, 256 MB; first proposed at 512 MB, see open question 3), and no range crosses a page. A header's 32-bit start index addresses up to 64 GB:
the high bits are the layer, the low bits the place in the page. One shift and one mask in the shader,
with no branch, so the march keeps its single call site. *Why:* this lifts the 2 GB / 4 GB
single-texture wall (G4) without a texture per page and a branch to pick one. Needs
`BGFX_CAPS_TEXTURE_2D_ARRAY` (Vulkan, D3D11/12).

**D10. The budget is the program's.**

```cpp
struct VoxelMemory { uint64_t budgetBytes = 0; };  // 0: today's rule (85% of free, capped)
graphics::setVoxelMemory(gpuData, {5ull << 30});
graphics::voxelMemoryStats(gpuData);                // pages, used, free, fragmentation, bytes per level
```

*As built (S2):* with two banks a budget cannot say up front how to split itself, so both banks grow
by copy, with or without one, the budget capping their sum. Originally: with a budget set, the array is
created at that size once and never grows. Without one, it grows by
pages: a new array is made and the old layers are copied across **on the GPU** (`bgfx::blit`). The CPU
repack goes, and growth is capped so the old and new arrays together stay within the budget. *Why:* the
engine supplies the mechanism and the program sets the number (mechanism, not policy). Growing by copy
removes the multi-second repack.

*Revised (2026-12-08):* with a budget set, each bank's **first grow goes straight to its share** of it
(`graphics::budgetShare`): the split measured from what the two banks hold by then (the nearest blocks,
streamed first), the second bank taking what the first left. *Why:* growing a step at a time holds the old
bank beside its copy, so near the top a grow needs its old and new size free at once; on an 8 GB card the
pool stopped at 3.5 GB of a 4.7 GB budget, about two thirds of free memory, whatever the budget said.
One grow while the bank is small copies only that. Just after a grow, while the GPU's stats may not show
it, a share that looks as if it will not fit waits a few flushes rather than growing a step. The cost: the
pool holds the budget's pages whether or not the scene fills them (the ultra-res demo at 1 mm holds 5.5 GB
for 1.1 GB of voxels). The fix at the root is a pool that maps memory per page in place (sparse
residency), which bgfx cannot do: [vulkan-backend](vulkan-backend.md).

**D11. The loader rebalances under memory pressure.** The loader reads the pool's fill. Past a high
mark (90%), it coarsens the farthest blocks one level at a time until the fill is below a low mark
(80%). It never coarsens a block the rule made Active. Below the low mark, it lets blocks go back to
what the rule asked for. The rule says the most detail wanted; the budget may give less. *Why:* this is
the rebalancing. A world that doesn't fit degrades at the horizon, not by dropping material bytes.

**D12. The first build streams.** `createTexturesForScene` makes the pool and queues the blobs.
Tile tables are packed on workers and uploaded within a byte budget per frame, nearest first. *Why:*
the island's 2.7 s frozen frame (D16 there) and any world bigger than it.

**D15. Buried voxels reach the GPU as one material** (added after S0). A brick that is solid, of more
than one material, and has no voxel facing an empty one inside its chunk is uploaded as a full tile of
its most common material. The CPU keeps every voxel, so physics, saving and edits are unchanged; an
edit re-uploads its blob anyway, so a brick opened by an edit shows its real colours. Bricks on the
chunk's faces count as exposed (no neighbour lookups across chunks), and so does any brick holding a
material that light passes through (transmission, film's leaf light) or that emits. *Why:* S0 measured
the island's ground as 78% solid mixed-colour leaves, and those buried were 103 MB of its 184 MB: a
leaf and 64 bytes of colour each, for voxels no ray can reach. Coloured 3D noise, the demo's content,
is the same case.

**D13. Compaction only if measured.** Freed ranges fragment the pages. If stats show more than 15% of
the pool lost to fragmentation in the streaming tests, compact a page at a time by GPU copy. Otherwise
it's not built.

### The demo

**D14. `examples/98-ultra-res-demo` (`ultra_res_demo`).** Agreed with the user (2026-12-04):
- **A very fine voxel near the viewer, coarser levels (4x each) to the horizon** (reading (b)).
- **The world is dense 3D noise with colours.** It is generated at runtime on worker threads straight
  into blobs, with no disk.
- **Coarse levels are generated directly** at their own resolution, prefiltered (octaves finer than
  the voxel dropped, as the mountains' D5 does), not downsampled from full detail. So a far block
  costs its coarse voxels to make, as well as to hold.
- **For this machine** (Radeon 860M, shared memory). `--vram-gb N` sets `VoxelMemory`, default 5.
  The finest voxel is the finest whose near band fits the budget, with D11 coarsening the far bands.
- **On screen:** the stats (fill, voxels resident, bytes per level).
- Draws with film, as the island does. `ULTRA_SELFTEST=1` checks it headlessly where it can.

What 5 GB buys: S0 measured 1.5-2.2 B per surface voxel on the converted maps and 9.2 B on the
island, whose buried colours D15 removes (about 4 B after it). Coloured noise is all surface and
colour, so ~2.5-4 B per surface voxel: **about 1.3-2 billion surface voxels** in 5 GB, most of them in
the near band.

## S0 results (2026-12-04)

`projv_voxel_report <compose folder>... [--levels N]` (`tools/voxel_report/`, CPU only) reports, per scene,
what the data textures would hold. Scenes on disk; Voxel Mayhem's maps and the mountains are generated at
runtime and were not measured.

| Scene | Geometry | Materials | **Material share** | Uniform leaves | Solid mixed leaves | B / surface voxel | Padding | Level 1 / level 0 |
|---|---|---|---|---|---|---|---|---|
| island-42 (saved world) | 43.1 MB | 140.5 MB | **76.5%** | 6.2% | 78.1% | 9.16 | +20.7% | 2.0% |
| leechemicals | 83.8 MB | 110.5 MB | **56.9%** | 32.7% | 6.7% | 1.81 | +12.4% | 3.6% |
| villagordon | 56.8 MB | 66.1 MB | **53.8%** | 43.6% | 9.3% | 2.24 | +8.7% | 4.4% |
| castle | 15.0 MB | 14.4 MB | **48.9%** | 50.7% | -- | 2.01 | +6.7% | 5.1% |
| muratoribeach | 12.3 MB | 10.0 MB | **44.8%** | 53.6% | -- | 1.53 | +4.6% | 5.4% |

- **The fixed split is wrong everywhere measured.** `kGeomByteShare` gives materials 18% of the bytes;
  they take 45-77%. Its comment's 96% uniform leaves holds for none of these (6-54%). On the island the
  material texture fills at about a quarter of the budget while geometry's sits mostly empty. D8 stands,
  now on measurement rather than argument.
- **Buried colour is most of the island**: 1.37 M buried solid mixed bricks, 103 MB of 184 MB. On the
  converted maps the same costs 6-8 MB (4-5%). New decision D15.
- **A stored level costs 2-5% of the one above**, not the 1/16 assumed: the interior goes, only the
  surface stays, and it shrinks 16x. A pyramid adds ~3-6% to a file, not 7%.
- **Padding costs 5-21%**, most on the island (big blobs, each padded 25% for edits). Revisit with D10's
  allocator: pad the blobs an edit has reached, not every big one.
- The shader cost of D8 (one fetch of 16 bytes rather than 4) is measured in S1 on the GPU: none.

## As built

**S1** (2026-12-04).

| | |
|---|---|
| Pool | `GPUData::voxelBanks[2]`: `RGBA32U` texture arrays 4096 wide, a 256 MB page a layer, at most 12 a bank. `GPU_POOL_GEOMETRY` (stage 14) the tables and envelopes, `GPU_POOL_MATERIALS` (stage 9) material and motion bytes, sixteen to a texel. `bankAlloc[2]`: `graphics::PagedAllocator` |
| Shader | `pjv_voxel_pool.sc`: `pjvGeometryTexel(index)`, `pjvMaterialByte(start, offset)`. The hit keeps a leaf-relative `materialListIndex` beside `materialStart`, so no byte index passes 32 bits |
| Sizing | First build: each bank 4x its padded bytes, the two sharing the 256 MB floor. Full: a pack that doubles a bank running full. Over budget: the bank with the most to spare gives pages back. `kGeomByteShare`, `fitDataDims` and the 2 GB ceiling are gone |
| D15 | `utils::sealBuriedBricks(table, sealable, out)`, per blob at upload; a blob's sealable slots are those sealable in every component drawing it; a palette change that alters them re-uploads its blobs. `GPUData::sealBuried`, `PROJV_SEAL_BURIED=0` |
| Tests | `test_paged_allocator.cpp` (4), `sealed tiles:` in `test_tile_table.cpp` (3); `PROJV_POOL_SKIP_PAGES=n` leaves each bank's first n pages empty, to check layers past 0 |

| Measured | Before | After |
|---|---|---|
| Island voxels on the GPU (used) | 192 MB (two textures' fill) | 80.4 MB (geometry 22, materials 67, padded) |
| Island pool reserved | 1.0 GB | 0.75 GB |
| Island first build | 1102 ms | 855 ms |
| Film, SanMiguel 1280x720, frame / gbuffer / gi_candidate | 12.39 / 1.92 / 0.73 ms | 12.40 / 1.91 / 0.73 ms |
| imgdiff, SanMiguel and island | | fast bit-identical; film within 6/255 on 0.0002% of pixels |

**S2** (2026-12-04).

| | |
|---|---|
| API | `VoxelMemory{budgetBytes, uploadBytesPerFrame}` (`data_structures/gpuData.h`); `graphics::createTexturesForScene(scene, memory)`, `setVoxelMemory`, `setVoxelStreamingFocus`, `voxelMemoryStats` → `VoxelMemoryStats` (pages, allocated, free, largest free run and fragmentation per bank, bytes per level, pending blobs, grows, repacks) |
| Growth | `growBank`: a bank of twice the pages, `bgfx::blit` of the old layers at view 0, the old destroyed (cmdPost, after the blit). Ranges keep their indices. The blit runs after the frame's updates, so the flush that grows uploads nothing more; the rest stay dirty. A blob that needs a new range takes it before freeing its old one, so it never vanishes for a frame. Repack only past the budget or without `BGFX_CAPS_TEXTURE_BLIT` |
| Streaming | `uploadBytesPerFrame`: the dirty blobs nearest the focus (a chunk's unrotated centre) whose stored tables fit, at least one; `startStreamedPool` sizes banks from the stored tables and uploads nothing. The program flushes every frame while `GPUData::pendingBlobs`; a line logs each stream's flushes and time |
| Workers | `prepareBlobs`: coarsening, sealing and packing on every core (`std::thread`, per call), for packs and flushes alike. `PreparedBlob` owns a table it makes |
| Island | `kVoxelMemory{0, 16 MB}`, focus the player's eye |
| Test hooks | `PROJV_VOXEL_UPLOAD_MB`, `PROJV_POOL_TEST_PAGE_TEXELS` (pages offer n texels, so small scenes grow banks); the gallery flushes while blobs are pending |

| Measured | Before | After |
|---|---|---|
| Island entry, GPU on the main thread | 1.78 s | 0.00 s; then 12 flushes, 120 ms in all, 10.9 ms the longest |
| Full pack, island / SanMiguel | 855 / 385 ms | 128 / 114 ms |
| Island streamed with pages of 1 M texels: 4 grows by copy | | frame 1200 within 3/255 of the packed one on 0.0003% of pixels |
| Island in layers 10-11 of both banks (a 5.5 GB pool) | | bit-identical (fast) |
| Mayhem self-test with pages of 20 k texels (grows during breaks) | | PASS |

What is left of the island's entry is the world's load, on the loader thread (9.8 s for the self-test's
new world); the main thread spends 0.22 s of it.

**S2 revised** (2026-12-08): the budget is reached. Measured on the ultra-res demo (RTX 3070, 8 GB),
which before this gave the loader 0.72 of a pool budget of (free - 1.5 GB) / 1.5, and whose loader
counted its tables before the GPU packs them (about 1.5x too much):

| | |
|---|---|
| Loader | `LoaderConfig::poolBytes` (`graphics::blobPoolBytes`): the budget counts what the pool holds for a block, padded; blocks not on the GPU are scaled by the GPU bytes per byte measured at their level |
| Pool | `budgetShare`, `GrowLimit::Share`, `GPUData::bankSized`; a bank-full line once per wait, not per blob (2.5 million lines in one run before) |
| Demo | the pool's budget is the GPU's free memory less 1 GB; the loader's is the pool's |

| `--voxel-mm` | Voxels on the GPU, before / after | Blocks coarsened by the budget, before / after | Coarsest level drawn | Load |
|---|---|---|---|---|
| 1 | 0.9 / 1.1 GB | 16 / 0 | L1 (4 mm) | 17 / 19 s |
| 0.5 | ~1.2 / 2.0 GB | 4979 / 0 | L1 (2 mm) | 33 / 28 s |
| 0.25 | 1.2 / 4.7 GB | 38539 of 38808 / 19876 | L4 (64 mm) / L2 (4 mm) | 128 / 61 s |
| 0.18 | ~1.2 / 5.0 GB | 106549 of 107648 / 86161 | L4 (46 mm) / L2 (2.9 mm) | 358 / 149 s |

Left: at 0.18 mm the frame is 40 ms (fast, 2560x1440), from the detail now drawn; 107648 blocks.

## Milestones

| # | What | Done when |
|---|---|---|
| S0 | **Measure.** Bytes per surface voxel, pool fill, material share and padding on the island, Voxel Mayhem, mountains. A shader bench for the material fetch | Numbers in this plan; D8's gate decided on them |
| S1 | **Pages and one pool** (D8, D9), and buried bricks as tiles (D15) | Image unchanged (imgdiff) on gallery captures; bench within 2%; island and Mayhem self-tests pass |
| S2 | **Budget, stats, growth by copy, streamed first build** (D10, D12) | A scene over 4 GB draws; growth doesn't stall a frame; the island enters a world without the 2.7 s freeze |
| S3 | **The rule picks detail** (D1, D2, D4-D7), v4 files downsampled on the worker | Unit tests: a coarse load equals a downsample of the full block; an edited block shows its edit coarse; no body at lod > 0; edits to coarse blocks dropped; no flicker on band edges |
| S4 | **`.data` v5 pyramid** (D3) | Round trip v5; v4 still read; `world_loading --headless-check` with `loadByDistance` reads about 1/16 the bytes per level for far blocks |
| S5 | **Rebalancing** (D11) | Headless: a world twice the budget settles under the high mark; it coarsens far first, never Active blocks, and refines back when the viewer leaves |
| S6 | **The ultra-res demo** (D14) | Runs within 5 GB on the target GPU; the user judges the detail |
| S7 | Compaction (D13), only if S2-S5 measure the need | Fragmentation under 15% after a long fly |

Docs updated with each milestone: `docs/reference/formats/data-file.md` (v5), `docs/reference/utils.md`
and `graphics.md` (the new API), `world-loading.md` (detail, pointing here).

**S3** (2026-12-04).

| | |
|---|---|
| Rule | `LoadDecision{presence, lod}`, implicit from a `Presence`; `LoadCandidate::currentLod`; `loadByDistance(bands, margin)`, a block keeps its band until `margin` past its edge, either way. The loader reads an Active lod as 0 and clamps a lod to the block's 4^3 floor |
| Coarse block | A chunk at `resolutionAtLOD`, `voxelScale` x4^lod, the same cube; `Chunk::loadLod`. Listed only in `SceneGrid::coarseCells` / `Scene::coarseChunks`, which only `syncSceneTables` reads (a cell with a full-detail chunk draws that). So D5 holds by construction: physics (`collectChunks`), edits, picking, saving and the runtime's entities see the block as not loaded -- an entity whose blocks are all coarse is unloaded |
| Swaps (D4) | The new level is installed, then the old freed: coarse over fine keeps the fine block's edits (downsampled from it, then the fine unloaded and kept); fine over coarse frees the coarse copy after |
| D6, D7 | A coarse copy comes from the kept copy (memory or spill file, left kept), else the loaded block, else a shared blob keyed `(source, level)`, else a read. Reads at lod > 0 read v4's full block and downsample on the worker (`readCoarseBlock`); envelopes are dropped coarse |
| Example | `world_loading` rule 4 (`bands()`): full to 192 m, level 1 to 384 m, level 2 to 768 m. `--headless-check`: 84 full + 722 coarse blocks, peak 3.2 MB resident (29% of the world) with everything within 768 m drawn; `WORLD_LOADING_RULE`, `WORLD_LOADING_CAPTURE` |
| Tests | `coarse blocks:` (3) and two `loader:` cases in `test_scene_loading.cpp`; `physics loading: a block drawn coarse has no body` |

Seen: the downsample keeps a coarse voxel's first voxel in Z-order, often an interior one: far grass
shows as dirt in places. A coarse level built for looks (S4 writes levels; S6 generates them) should
prefer what is seen. A coarse cell in a grid that an edit later grows is not drawn until it reloads
(`coarseCells` is only read while it matches `cellToChunk` in size).

**S4** (2026-12-04).

| | |
|---|---|
| Format | v5: the block entry grows to 136 bytes -- a level count and four `(offset, table words, material bytes)` slots; the levels follow the block's own arrays. Levels are built each from the one before (the same table as downsampling level 0, tested) down to the 4^3 floor, at most 4. `DataFile::writeLevels = false` skips them (the loader's spill files) |
| Read | `readDataBlockLevel(path, entry, lod)`: a stored level's bytes alone, checked (`tileTableWellFormed`); a v2-v4 block is read whole and downsampled, so old files load coarse, just not cheaply (open question 4: no upgrade tool; re-saving writes v5). `SceneBlocks::readCoarseBlock` reads through it. `dataBytesRead()` counts what is read |
| Cost | 72 bytes more an entry; levels add 4-5% to a file (S0's 2-5% a level) |
| Measured | `world_loading` terrain (64^3 blocks): 15.1 KB a block at full detail, 0.67 KB at level 1 (1/23), 0.11 KB at level 2 (1/139). The example rewrites a terrain older than v5 |
| Tests | `.data v5: each block stores its coarser levels...` (levels equal downsamples; a coarse read reads its level's bytes only; no levels falls back), `.data v4 still reads, whole and coarse` (a v4 file written by hand) |

**S5** (2026-12-04).

| | |
|---|---|
| Revised D11 | The loader counts its own bytes rather than reading the pool's fill: `utils/` cannot see the GPU (layering), the pool's fill lags a frame behind the loader's choices (it would overshoot), and a count of its own runs headless. `SceneBlocks::voxelBytesAt(id, lod)`: the blob's bytes when resident at that level, else the block table's (v5 levels; before v5, full / 16 a level). A program sets `LoaderConfig::detailBudgetBytes` from its `VoxelMemory` budget, less what is not streamed |
| Rule | After the rule is asked each update (`SceneLoader::rebalance`): past `budgetHigh` (0.9), Kept blocks farthest first go one level coarser a pass until under `budgetLow` (0.8); under it, coarsened blocks nearest first go back a level a pass while it stays under. Between the marks nothing moves. A coarsened block stays so as the rule's level changes (never finer than the rule asks). Ties by block id, so the order is the viewers' alone |
| Limit | Active blocks never coarsen, and blocks at the 4^3 floor cannot, so a world can sit over the budget: world_loading at half its starting need peaks at 1.01 MB against 0.70, of which all but 0.09 MB is Active blocks |
| Measured | world_loading, budget 0.70 MB (half the bands' 1.40): settles at 0.56 MB, 251 blocks coarser than the rule asks; within 64 m always full detail |
| Shared blobs | Counted once a block: instances sharing a blob (D7) over-count, so the budget errs coarse. Not worth a refcount walk until a scene shows it |
| Tests | `loader: past the detail budget far blocks coarsen first, never Active ones, and refine when the viewer leaves` (twice the budget: settles under the low mark, far first, stable over 40 updates, refines to full when two blocks remain, Kept to the floor and Active kept at a budget of one byte); world_loading's `budget` pass |

**S6** (2026-12-04).

| | |
|---|---|
| D14 as built | Changed with the user after two looks. First 2 cm voxels over 2.6 km with levels to the horizon: "not that many voxels" and LOD rings showed, and the lattice held nothing shorter than 8 voxels. Then 2 mm over 16 m. Then, at the user's ask, **a diorama at 1 mm, every block at full detail**: a warped floating island, ~60 blobs, holes, rings; grass, flowers, mushrooms, pebbles, crystals, vines, bushes and trees as primitives drawn into voxels (`examples/98-ultra-res-demo/diorama.h`). The bands ask full detail everywhere; the budget still coarsens if the world outgrows it |
| Engine | `utils::TileTableBuilder` (a table a 16^3 block at a time); `GeneratedGrid` + `SceneLoader::openGenerated` (blocks made by a callback at the level asked, on `LoaderConfig::workerThreads`); a made block is never downsampled unless edited; `voxelBytesAt` falls back to what a level has measured (a made world has no block table); `nearBlocks` clamps its walk to the index. `tileTableBounds` by tiles and leaf masks, not voxels (a 1024^3 solid block: 540M voxels visited, 16 s) |
| Generator | Lipschitz-culled: a region, block, octant or brick whose centre is farther from the surface than the slope bound allows is whole or empty; surface bricks are the brick-corner lattice (octaves of 16 voxels and longer), trilinear, plus the shorter octaves per voxel down to two voxels. Whole bricks take one colour (a buried colour a voxel cost 2x the bytes) |
| Measured | Default diorama: 6 x 7 x 6 cells of 1.02 m, 252 blocks, **1.44 GB** planned, all at full detail, ~25 s to make and load on 14 threads; settled, 10-30 ms a frame with the fast renderer on the Radeon 860M |
| Found | (1) `addComponent` clamps a chunk to 256^3 (an editing limit), so `openGenerated` sets the grid's cell size itself. (2) The fast renderer's TAA fades a newly drawn block in over 64 frames: the demo restarts the history when what is drawn changes. (3) Loading still stalls 1-2 s a frame while full-detail blocks upload: `sealBuriedBricks` allocates and clears an occupancy array over the whole brick box (134 MB for a 1024^3 block), and the pool pads Locked blobs by 25% for growth they never do -- both for S7 or a fix of their own |
| Tests | `tile table builder: a block at a time gives what buildTileTable gives`, `tile table: its bounds by boxes are its solid voxels' bounds`, `generated world: blocks are made at the level they are drawn at, on worker threads`; `ultra_res_demo --headless-check` |

## Open questions

1. ~~The demo's world~~: answered in D14 (2026-12-04).
2. ~~4x or 2x per level~~: **4x** (the user, 2026-12-04).
3. ~~Page size~~: **256 MB** (S1): 4096 x 4096 keeps a layer under bgfx's 16-bit dimensions with room
   to spare, wastes at most a page a bank, and layers cost nothing measurable.
4. ~~v4 files~~: downsampled on load (S4); a save writes v5. No upgrade tool until one is asked for.
5. **Coarse blocks merged?** A block at level L is a chunk of its own, so a band's chunk count grows
   16x per level (a 4 km band of 32 m blocks: ~65k chunks). Merging 4^L blocks a side into one coarse
   chunk would keep the count flat per band, as a clipmap does, but ties a coarse chunk to blocks that
   load and edit separately. Measure header and loader cost in S3; merge only if it shows.
