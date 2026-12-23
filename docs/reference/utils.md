# utils

The voxel layer: compose I/O, the component tree, editing, materials, picking, animation, tile tables,
loading part of a scene, collision geometry. Namespace `projv::utils`.

**No EnTT and nothing from the runtime** (the `layering` ctest), so tools without a game loop can use it.

| Belongs in utils? | |
|---|---|
| ✅ `utils::buildTileTable()`, `utils::createZOrderIndex()` | Voxel data and maths |
| ❌ `utils::executableDirectory()` | `core/` |

Explained in: [The scene](../concepts/scene.md), [Voxel data](../concepts/voxel-data.md),
[Materials](../concepts/materials.md), [Editing](../concepts/editing.md).

## `utils/compose_io.h`

[`include/utils/compose_io.h`](../../include/utils/compose_io.h): reading and writing compose
folders and `.data` files.

| Name | What |
|---|---|
| `loadComposeFromDisk(folder)` | A compose folder → `Scene` |
| `instantiateComposeInto(scene, folder, parent, pos, rot, scale)` | Graft a folder under a new Asset node |
| `instantiateSceneInto(scene, loaded, name, parent, ..., sharedBlobs)` | Graft an already loaded `Scene`, optionally sharing blobs |
| `saveComposeToDisk(scene, root, folder)` | A subtree (or `INVALID_COMPONENT_HANDLE` for all) → `compose.json` + `.data`. Check the result. |
| `parseComposeJson`, `writeComposeJson` | `compose.json` ↔ `ComposeDoc` |
| `readDataFile`, `writeDataFile` | `.data` ↔ `DataFile` |
| `readDataFileHeader`, `readDataBlock` | Block table only, then one block: for streaming. A v4 block is checked (`tileTableWellFormed`) as it is read. |
| `readDataBlockLevel(path, entry, lod)` | One block `lod` levels coarse: a v5 file's stored level alone, an older file's block downsampled |
| `dataBytesRead()` | Bytes of voxel arrays read from `.data` files so far |
| `dataFileFromComponent(scene, handle)` | A Chunk/Grid component's live voxels as a `DataFile` |

## `utils/scene_query.h`

[`include/utils/scene_query.h`](../../include/utils/scene_query.h): the component tree.

| Name | What |
|---|---|
| `findComponentByPath`, `findComponentsByName`, `findComponentByLocalId`, `getComponentPath` | Lookup |
| `listComponents`, `rootComponents`, `getComponentVoxelCount` | Enumeration |
| `getComponentWorldMatrix` / `Position` / `Rotation` | World transform |
| `setComponentPosition` / `Rotation` / `Scale` / `Transform` | Local transform; rebakes the subtree |
| `addComponent(scene, kind, name, parent, resolution, voxelScale)`, `isValidChunkResolution` | Create (resolution: power of four) |
| `duplicateComponent`, `setComponentParent`, `deleteComponent` | Copy, reparent, delete a subtree |
| `refOf`, `resolve`, `isComponentAlive` | Holding components across frames |
| `setComponentRendered`, `isComponentRendered` | Stop drawing a subtree, or draw it again; its voxels stay readable (`ComponentRecord::rendered`) |
| `reserveComponentSlot`, `placeComponent`, `allocateChunkSlot`, `freeChunkSlot` | Rows for code that builds records by hand, and freeing a chunk row it made |
| `nextLocalId`, `ensureUniqueLocalId` | Persistent ids |
| `chunkHasGeometry` | Alive, pooled, non-empty |

## `utils/editing.h`

[`include/utils/editing.h`](../../include/utils/editing.h): per-component edit queues.

| Name | What |
|---|---|
| `queueVoxelAdd(scene, comp, ops)`, `queueVoxelRemove(scene, comp, ops)` | Queue edits in component voxel space |
| `removeVoxelsNow(scene, comp, voxels)`, `placeVoxelsNow(scene, comp, voxels, slots)` | The same at once, a 16^3 block at a time (a block named whole cleared or made a tile without decoding): for hundreds of thousands of voxels, what a break cuts and makes |
| `VoxelBlock`, `forEachBlockVoxel`; `removeVoxelsNow(..., voxels, blocks)`, `placeVoxelsNow(..., voxels, slots, blocks)` | Voxels by 16^3 block, by low corner (a multiple of 16): all 4096 of one slot, or the cells a `cells` array names (slot + 1). Moved without being listed: millions of voxels, what a big piece is (`BodyBroken::pieceBlocks`) |
| `updateScene(scene)` | Apply every queue on the CPU; then `graphics::flushSceneUpdates`. A chunk edited on the GPU (`graphics::GpuEditable`) is not changed here: its edits (and `removeVoxelsNow`/`placeVoxelsNow`'s, a whole block as its 4096 voxels) are left on its blob, `GeometryBlob::gpuPendingEdits`, for the GPU to apply and write back; edits outside its cube are dropped |
| `convertChunkToGrid(scene, comp)` | A chunk component → a one-cell grid (done for you on overflow) |
| `expandGridToInclude(grid, cell, scene, gridIndex)` | Grow a grid, either direction |

## `utils/material.h`

[`include/utils/material.h`](../../include/utils/material.h): palettes.

| Name | What |
|---|---|
| `internMaterial(scene, comp, name, color, physics)` | The slot for a colour, adding it if new (thread-safe) |
| `findMaterialByName`, `findMaterialByColor` | Lookup |
| `addMaterial`, `setMaterialColor`, `setMaterialProperties`, `setMaterialName`, `setMaterialPhysics` | Edit a palette |
| `removeMaterial(scene, comp, slot, replacement)` | Remove a slot and renumber voxels |
| `countMaterialUsage`, `findMaterialChunks` | Where a slot is used |
| `bakeMaterialsFromBrickMap`, `brickMapSetMaterial`, `brickMapGetMaterial` | Material bytes ↔ brick map |

## `utils/attachments.h`

[`include/utils/attachments.h`](../../include/utils/attachments.h): tool data saved with
components, never interpreted by the engine.

| Name | What |
|---|---|
| `AttachmentTraits<T>` | Specialise: `key`, `version`, `onDuplicate`, `save`, `load` |
| `getAttachment<T>`, `setAttachment<T>`, `removeAttachment<T>` | Typed access (`AttachmentScope::Component` or `Document`) |
| `hasAttachment`, `removeAttachment(key)`, `attachRaw`, `attachmentsForSave` | By key / as JSON text |
| `clearAttachments`, `duplicateAttachments`, `appendAttachments` | Lifecycle |

## `utils/component_space.h`

[`include/utils/component_space.h`](../../include/utils/component_space.h): a data component's voxels as
one lattice, loose Chunk or Grid, defined where no block exists yet. The space the edit queue speaks.

| Name | What |
|---|---|
| `componentSpace(scene, component)` → `ComponentSpace` | Resolve the lattice. Resolve again after `updateScene`: an edit can turn a Chunk into a Grid or grow it downward |
| `latticeSpace(origin, rotation, voxelSize)` | A mapping-only space at a world frame (resolution 0), to resample into |
| `componentVoxelToWorld`, `worldToComponentVoxel` | Voxel centre ↔ world point |
| `worldDirectionToComponentAxis` | A world direction as the signed component axis nearest it |
| `chunkVoxelToComponentVoxel`, `pickToComponentVoxel` | A chunk-local voxel, or a `VoxelPick`, → component voxel (what `queueVoxelAdd` takes) |
| `componentVoxelToChunk`, `componentVoxel` | Component voxel → the chunk holding it; is it solid, and its slot |
| `componentBlocks(scene, component)` → `ComponentBlock`s | The blocks in memory, each with its origin in the component's space |
| `chunkContentBounds`, `componentContentBounds` | The box the voxels occupy (from each blob's cached bound) |
| `componentAddressableBox(scene, space, min, max)` | What a component can address without growing: the cube, or the grid's extent |

## `utils/picking.h`

[`include/utils/picking.h`](../../include/utils/picking.h): CPU ray casts against the voxels.

| Name | What |
|---|---|
| `pickVoxel(scene, origin, dir, maxDistance, override)` | Nearest drawn voxel → `VoxelPick` (chunk, component, voxel, face normal, slot) |
| `rayDirectionThroughImage(uv, resolution, cameraDir, fov)` | The ray the shader shot through that pixel |
| `queryVoxelMaterial(blob, resolution, coord, slotOut)` | One voxel's slot, or false if empty |
| `VoxelSolidityOverride` | Make a drag keep hitting the surface it started on |

## `utils/tile_table.h`

[`include/utils/tile_table.h`](../../include/utils/tile_table.h) (its templates are in
[`tile_table_inl.h`](../../include/utils/tile_table_inl.h)): a blob's voxels as regions, blocks and bricks. Format:
[tile table](formats/tile-table.md). Plan: [voxel-storage-tiles](../plans/voxel-storage-tiles.md).

| Name | What |
|---|---|
| `TileTable` | `resolution`, `texels`, `leafStart`, `materials`, counts |
| `TileLayout`, `tileTableLayout(table)` | Where the arrays are, from the header texel; `regionIndex`, `blockIndex` |
| `buildTileTable(tree64, materials, res)` | From a tree (old files, the brick-map path) |
| `TileTableBuilder(res)`, `add(block, cells)`, `addSolid(block, slot)`, `absorb(other)`, `finish()`; `TileBlockCells` | A table a 16³ block at a time, from cells of slot + 1 (0 empty): what a generator builds without a whole grid in memory. `absorb` merges a builder filled on another thread (its blocks win) |
| `tileTableVoxel(table, v, &slot)` | One voxel, looked up as the shader does |
| `tileTableBlockOccupied(table, layout, block)`, `tileTableBrickOccupied(table, layout, brick)` | Whether a 16³ block / 4³ brick has a voxel |
| `tileTableOverCube(table, resolution)`, `tileCubeLayout(resolution)` | The same voxels with region and block boxes the whole cube, so an edit anywhere lands in a box that exists: what a GPU-edited chunk holds ([gpu_tiles.h](graphics.md#graphicsgpu_tilesh)); its layout |
| `denseTileTable(resolution, bricks, materials, filled)`, `denseTileLeafIndex(brick, bricks)` | A table with every brick of a box a leaf, empty or not, so a GPU job can rewrite its voxels in place ([gpu_voxels.h](graphics.md#graphicsgpu_voxelsh)); brick b's leaf |
| `applyTileEdits(table, edits)` (`TileEdit`) | Edit in place; only the touched 16³ blocks are re-encoded |
| `editTileBlocks(table, blocks, edit)` | Edit whole 16³ blocks as dense grids (`TileBlockCells`, slot + 1, 0 empty), the table rebuilt once: for volume brushes that touch most voxels of many blocks |
| `editTileBlocks(table, ops, edit)` (`TileBlockOp`: `Cells`, `FillEmpty`, `Clear`) | The same, a block op at a time: a block wholly inside a brush is filled (its empty voxels; an empty block becomes one solid tile) or cleared without being decoded; returns the voxels those whole-block ops changed |
| `readTileBlock(table, block, cells)` | One 16³ block as a dense grid (`TileBlockCells`), no rebuild: waking a block kept encoded. Read-only, safe from many threads |
| `downsampleTileTable(table, steps)` | Storage LOD, 4× per axis a step |
| `sealBuriedBricks(table, sealable, out)` | The table the GPU is given: solid bricks of mixed slots that no ray reaches become one-slot tiles ([scene-optimization](../plans/scene-optimization.md) D15) |
| `tileTableWellFormed`, `tileTableRecount` | Check an untrusted table; recompute its counts |
| `tileTableVoxelCount`, `tileTableBounds` | Size and box (the box by tiles and leaf masks, not by voxel) |
| `forEachTileVoxel`, `forEachTileVoxelIn` | Visit voxels |

## `utils/blob_voxels.h`

[`include/utils/blob_voxels.h`](../../include/utils/blob_voxels.h): **how to read and write a
`GeometryBlob`'s voxels.** A blob holds whichever form (tile table or tree64) was written last and
derives the other on demand, keyed by `contentStamp`; the blob's fields are the storage behind these,
not an API.

| Name | What |
|---|---|
| `blobTiles`, `shareBlobTiles` | The table; shared (stays as it is whatever is done to the blob after: what a physics shape reads) |
| `setBlobTiles`, `editBlobTiles(blob, res)` | Replace it; edit it in place. Both take a fresh content stamp. |
| `blobTree`, `blobTreeMaterials`, `setBlobTree`, `setBlobTreeMaterials`, `treeFromTileTable` | The tree form, for what still takes a tree |
| `blobMaterials`, `editBlobMaterials` | The material bytes of either form (a palette remap) |
| `blobEmpty`, `blobVoxelBytes` | Size |
| `replaceChunkTiles(scene, chunk, tiles, res)` | A chunk's voxels replaced (a streaming worker builds the table off-thread and installs it here) |

## `utils/block_table.h`

[`include/utils/block_table.h`](../../include/utils/block_table.h): the dense top of a **tree64**,
once marched by the GPU. That march is gone (the GPU marches tile tables); the engine uses only
`tree64Resolution` (a tree's resolution, for building its tile table). `blockTableTexels`,
`buildBlockTable` and `blockTableVoxel` remain for the tests, which check the tile table against them.
Plan: [block-table-traversal](../plans/block-table-traversal.md). A tile table has these levels in
its own layout.

## `utils/tile_collision.h`

[`include/utils/tile_collision.h`](../../include/utils/tile_collision.h): what collision asks of a
tile table, read from its levels with nothing built beforehand.

| Name | What |
|---|---|
| `tileBoxesIn(table, layout, low, high, out)` | The solid boxes reaching a range: a full block is one box; the rest merge greedily |
| `tileBlockBoxes` | One block's boxes |
| `tileTableRaycast` | A ray's first solid voxel |
| `tileRaySpans` | Every solid stretch along a ray, by palette slot: what it has to get through |
| `tileBrickSlot`, `tileCellShift` | A voxel's slot; how many sub-shape id bits a voxel index needs |

## `utils/scene_loading.h`

[`include/utils/scene_loading.h`](../../include/utils/scene_loading.h): loading part of a scene.
Blocks (one chunk, or one grid cell) come into memory and go, as a rule the program writes decides.
Plan: [world-loading](../plans/world-loading.md). The entity side: [`runtime/loading.h`](runtime.md#runtimeloadingh).

| Name | What |
|---|---|
| `SceneBlocks` | The blocks of a scene opened lazily (`open`, `load`, `unload`, `edited`, `bounds`, `adopt`, `setKeptLimit`); coarse copies: `loadAt(id, lod)`, `installCoarse` (`staged`: made but not drawn until `promoteStaged`; `stagedChunk`, `dropStaged`), `unloadCoarse`, `loadedLod`, `needsCoarseRead`, `readCoarseBlock`; `voxelBytesAt(id, lod)` (resident, or from the block table, else what that level of the block or its level's blocks have measured) |
| `SceneLoader` | Drives it: `open` (or `openGenerated`), `setRule`, `setViewers`, `update(scene)`, `settle`, `stats`; `lod(id)` the level given, `ruleLod(id)` the rule's. Loads blocks with nothing drawn first, then nearest first; coarse reads before full-detail ones, which hold at most half the workers, so a moving viewer leaves no holes |
| `LoaderConfig::detailBudgetBytes`, `budgetHigh`, `budgetLow`; `SceneLoader::setDetailBudget` | The detail budget: past 90% of it the farthest Kept blocks go a level coarser at a time to under 80%, and come back nearest first when there is room. Active blocks never coarsen. `LoaderStats::plannedBytes`, `budgetCoarsened`. `LoaderConfig::poolBytes` (`graphics::blobPoolBytes`): the budget is then in the voxel pool's bytes, measured for resident blocks and scaled per level for the rest, so a program can give it the pool's budget as it is |
| `LoadPolicy`, `loadEverything()`, `loadNear(active, kept, margin)`, `loadInside(box, presence)` | Ready-made rules; or write a `LoadRule` |
| `loadByDistance(bands, margin)`, `DetailBand{radius, lod, presence}` | Detail by distance: full near, 4x coarser per axis per level farther out, a margin on each band edge |
| `Presence`, `LoadDecision{presence, lod}` | `Absent`, `Kept`, `Active`; a rule returns a `LoadDecision` (implicit from a `Presence`). `lod > 0` is drawn only: no body, edits dropped, not saved; Active is always lod 0 |
| `GeneratedGrid`, `BlockGenerator`; `SceneLoader::openGenerated`, `SceneBlocks::openGenerated` | A world made, not read: one grid whose listed cells are blocks made by `generate(source, lod)` at the level asked, on the loader's workers. Made blocks are not downsampled from full detail; an edited one is |
| `Viewer`, `LoadCandidate`, `LoadHint`, `LoaderConfig`, `LoaderStats`, `WorldBox` | Rule inputs and settings; `LoaderConfig::workerThreads` (1) reads or makes blocks on that many threads; `maxDetailReads` (0: half of them) caps the full-detail reads at once; `holdUntilUploaded` (off) keeps what a block draws until its new level's voxels are on the GPU, for a program that flushes the scene every frame |
| `residentVoxelBytes(scene)` | What is in memory |

A block out reads `CELL_NOT_LOADED` (empty to everything that draws or collides); edits to it are
dropped, and a block changed since it was read is kept when unloaded and comes back as left.

## `utils/voxel_management.h`

[`include/utils/voxel_management.h`](../../include/utils/voxel_management.h): brick maps and tree64 -- the
authoring path and the older form; a blob's voxels are a [tile table](formats/tile-table.md).

| Name | What |
|---|---|
| `createVoxelBrickMap(dims)`, `brickMapSetVoxel`, `brickMapClearVoxel`, `brickMapHasVoxel`, `cloneBrickMap` | The editable form |
| `updateChunkFromBrickMap(chunk, map)`, `buildTree64FromBrickMap(map, res)` | Brick map → tree64 |
| `brickMapFromTree64(geometry, materialIDs, res)` | tree64 → brick map |
| `downsampleTree64(...)` | Drop levels of a tree. The engine's storage LOD is `downsampleTileTable`. |
| `createChunk(header)`, `createChunkScaleFromVoxelScaleAndResolution` | Older helpers |

## `utils/voxel_math.h`

[`include/utils/voxel_math.h`](../../include/utils/voxel_math.h)

| Name | What |
|---|---|
| `createZOrderIndex`, `reverseZOrderIndex` | Morton order ↔ coordinates |
| `floorDiv`, `floorMod` | Rounding toward −∞ (cell of a negative voxel) |
| `computeBrickDims(res)`, `computeBrickCoord`, `computeBrickLocalPos`, `computeBrickZOrder`, `computeLocalZOrder` | Brick addressing |

## `utils/animation.h`

[`include/utils/animation.h`](../../include/utils/animation.h): animated voxels by envelope.

| Name | What |
|---|---|
| `MotionKind` | `None`, `Sway` (displacement: grass, leaves), `Advect` (fire, smoke) |
| `MotionSet` | One row of the 16-row table: amplitude, frequency, speed, direction, turbulence, ... |
| `AnimationState` | `time` + `sets[16]`; lives on `GPUData::animation` |
| `bakeAnimationEnvelope(scene, anim)` | Build every animated blob's envelope → `EnvelopeBakeReport` |
| `envelopeResolutionFor(res)` | Envelope resolution (a quarter) |

## `utils/collision_geometry.h`

[`include/utils/collision_geometry.h`](../../include/utils/collision_geometry.h): what voxels
collide as; nothing else decides it.

| Name | What |
|---|---|
| `buildCollisionPieces(blob, res, params, materials)` | Voxels → boxes (`CollisionPieces`), never bigger than the voxels |
| `CollisionParams`, `CollisionRepresentation` | `Boxes` (default) or `Tiles` (voxel bodies collide as their tile table, read in place); piece budget, decode limit. `defaultCollisionRepresentation()` honours `PROJV_COLLISION=tiles` |
| `SlotMaterials` | Palette slot → physics material index |
| `decodeOccupancy`, `decodeVoxelSlots` | A blob as a dense box of cells |

## `utils/loose_bvh.h`

[`include/utils/loose_bvh.h`](../../include/utils/loose_bvh.h): BVH over loose chunks, built on
every flush. `PROJV_LOOSE_BVH=0` turns it off.

| Name | What |
|---|---|
| `buildLooseBVH(scene, chunks, maxLeaf)` | Build |
| `traverseLooseBVH`, `overlapLooseBVH` | Ray and box queries |
| `blobContentBounds`, `looseChunkWorldBounds` | Tight bounds (cached per blob) |
| `rayBoxInterval`, `looseBVHEnabled` | Helpers |

## `utils/voxel_set.h`

[`include/utils/voxel_set.h`](../../include/utils/voxel_set.h): voxels lifted out of components onto one
lattice, each with its whole palette entry, combined and written back.

| Name | What |
|---|---|
| `VoxelSet` | Cells, and a material per cell from the set's own palette (`internMaterial`, `set`, `erase`, `find`, `bounds`, `forEach`, `eraseIf`, `cells`): one flat open-addressed table, 16 bytes a slot |
| `resampleIntoLattice(scene, root, lattice, set, maxWalk)` → `ResampleReport` | A subtree's voxels onto a lattice by pulling each cell, so turned surfaces stay closed; the walk is budgeted and an overrun names the component |
| `combineVoxelSets(into, other, SetOp)` | `Union` (the added material wins), `Subtract`, `Intersect` |
| `writeVoxelSet(scene, set, lattice, target, op, settings)` → `WriteReport` | Into a component: palette merged (`sameMaterial`), a union that would overflow it refused by name and count; `recordPrevious` for undo |
| `createComponentFromVoxelSet(scene, set, lattice, parent, name)` | A set as a new component where the lattice put it |
| `mergeComponentInto(scene, source, target, op)` | Resample one component onto another and write it |

## `utils/voxel_window.h`

[`include/utils/voxel_window.h`](../../include/utils/voxel_window.h): a box of a component's voxels in
flat arrays, for passes that read neighbourhoods, written back as the difference.

| Name | What |
|---|---|
| `readVoxelWindow(scene, component, low, high, margin, window)` | Read `[low - margin, high + margin]`, block by block → `WindowStatus` (`Ok`, `Invalid`, `TooLarge`) |
| `VoxelWindow` | `solid`, `slot`; `solidAt(coord, outside)` (the caller says what outside reads as), `set`, `contains`, `inCore` |
| `writeVoxelWindow(scene, window, coreOnly)` | Queue what changed since the read (adds name the slot); then `updateScene` |
| `forEachWindowVoxel(window, visit)` | Every solid cell |
| `applyKernelPass(window, low, high, within, decide)` | One neighbourhood pass, every cell decided against the window as the pass began; a new operator is a lambda |
| `smoothVoxels(window, low, high, SmoothSettings, within)` | Majority smoothing (kernel radius, threshold, minimum disagreement); a filled cell takes its neighbours' commonest slot |
| `dilateVoxels`, `erodeVoxels` | Grow or peel one layer through face neighbours |

## `utils/voxel_islands.h`

[`include/utils/voxel_islands.h`](../../include/utils/voxel_islands.h)

| Name | What |
|---|---|
| `splitVoxelIslands(scene, comp, piecesAsRoots)` | Split a loose chunk into face-connected pieces → `IslandSplit` |
