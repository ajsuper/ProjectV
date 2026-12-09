# Fast collapse: support, collider and cut at the tile table's levels

Status: **approved** (2026-12-07). **M0, S0-S3 and S4 built** (below; S4's D37 part open); S1b next. Asked for after a session on the Terraformer
([terraformer.md](terraformer.md), T3): "support worked, but the scale was very limited ... edits slower under
the support system. Perhaps we need to look into a better support detection algorithm." The user's idea for
the search: start at the voxel, search its neighbours, then go to the highest level and look at whether the
adjacent nodes are filled; descend into the filled ones, and an empty one separates (unless a node holds an
anchor material). Then, on where a carve's step goes: "what about our custom Jolt voxel collider?"

Engine work in `src/runtime/physics.cpp` and `src/runtime/physics/`, on the `demo/terraformer` branch, measured
in the Terraformer. What is held and what falls does not change: only how fast it is found, how fast the ground
takes a change, and how big a piece can be.

## The problem

A change to a big static collider (a level's ground) costs three things in the step after it, each
proportional to the wrong thing:

```text
 carve installed (replaceChunkTiles)
   │
   ├─▶ the body's shape rebuilt     StaticCompoundShape over every cell: ~24 ms whatever changed      (S0)
   ├─▶ support: localSupport        a flood per seed, voxel by voxel: ~ the volume it reaches        (S1, S2)
   └─▶ what fell: cutIslands        voxel by voxel: ~0.5 us a voxel (605k: ~300 ms with its body)   (S3)
```

| Limit | Why | Cost |
|---|---|---|
| Edit latency | the ground is one body whose shape is a `StaticCompoundShape` of 56k cell `VoxelShape`s; a static compound cannot change, so any change rebuilds it: parts list ~8 ms, Jolt's tree ~6 ms, the body and the change scan the rest | ~24 ms a step with a change; to hide it the Terraformer holds collider changes and lets them through once a second (D37), so falls come up to 1 s late |
| Scale | the flood's budget: 2^21 voxels at 5 cm is 262 m^3, a 6.4 m cube. Anything bigger counts as held and never falls | T3 tested a 3 m cap, "not 6" |
| Speed | a held flood under an overhang fills the overhang before it finds the way round to the ground: up to 2 M voxels, each a heap push and 26 lookups | a 20 m carve's step 86 ms (~24 of it the rebuild) |
| Cut | an island is cut and made a body voxel by voxel | a 3 m cap cut loose 313 ms; a 20 m cap (~64 M voxels) would be ~30 s |
| Coverage | seeds are only the voxel over a carved ball (terraformer.md D35): something held at its side only is never asked about | stays hanging |

The per-cell `VoxelShape`s already read the tile table in place and cost nothing to make
([voxel-collision-shape.md](voxel-collision-shape.md)); the cost is the compound above them, the flood and the
cut, all of which treat a solid interior as millions of voxels where the tile table stores it as one bit a
brick, block or region.

## Decisions

### Measure first

**D1. The split is measured before anything is built (M0).** Timers on the step after a change of the ground,
by stage: the shape's rebuild (parts list, compound, body), `localSupport` (and its voxels visited, its floods,
held and island), `cutIslands`, the island's body. Run on the plan's two cases (`--bench-case physics`: the
20 m carve, the 3 m cap) and on the GPU (`TERRA_PHYSICS=1 TERRA_AUTOEDIT=carve-drag`, `cap`). *Why:* the
estimates below rest on the T3 numbers' attribution ("86 ms: the rebuild ~24 and the support floods"); the
order of S0-S3 follows whichever is largest.

### The ground's shape: one shape for the grid (S0)

**D2. A grid component's static body is one `VoxelGridShape`, not a compound of its cells.** A custom Jolt
shape (subtype `User3`, beside `VoxelShape`'s `User1` and `MassCachedShape`'s `User2`) over the grid's cells:
a dense array over the grid's cell box of the cells' `VoxelShape`s (null for an empty cell). A query takes the
cells under its bounds by index and hands each to the cell's `VoxelShape` (contacts, casts) or marches cells
as a level above regions (rays). *Why:* the cells are a lattice, so the compound's tree is not needed to find
them; addressing by coordinate is what the tile table already does one level down.

**D3. A changed cell swaps one pointer, between steps.** Replacing a cell sets its slot to the new
`VoxelShape` (shared, as `voxelShape` makes it); the body, its id and the broadphase entry stay. The bounds
change only when the grid's cell box grows, and then the broadphase is told (`NotifyShapeChanged`). Swaps are
applied where the rebuild is applied today, in the step's fixed order, never during Jolt's update (its
queries run on worker threads). Bodies touching a changed cell are woken, as today. *Why:* an edit's
collision cost becomes microseconds a changed cell; contacts the simulation holds survive, since the body is
the same.

**D4. Sub-shape ids: cell index, then the cell's own.** The grid takes `ceil(log2(cells))` bits (56k: 16) and
gives each cell's `VoxelShape` the rest (16: brick indices of a 128^3 cell, 15 bits), as a compound does today
(`utils::tileCellShift`). Cells are one shape for seams: a cell's internal-edge removal may read its
neighbours'. *Why:* the existing scheme, one level up; one body keeps V2's reason ("a body per chunk catches
at every chunk seam") satisfied.

**D5. Saved, restored and recorded like the compound.** `savePhysics` and the recording write the grid's cells
as they write a compound's parts today (`physics_world.cpp`'s shape serialisation); a restore rebuilds the
same grid. *Why:* determinism and the golden recordings: a grid must replay bit for bit, its contacts in the
same order as the compound's or the golden file regenerated deliberately (AGENTS.md).

### Support: the flood over levels (S1, S2)

**D6. The flood runs over nodes at four levels, not voxels.** A node is a 64^3 region, a 16^3 block, a 4^3
brick or a voxel of a cell's tile table (`utils/tile_table.h`). Its two masks give three states, and the
flood treats each by what it proves:

| State | Masks | Proves | The flood |
|---|---|---|---|
| empty | not occupied | nothing passes through it | skips it (the user's pruning) |
| full | `full` bit | solid throughout, so connected within itself | takes it as **one node**, never descends |
| partial | occupied, not full | nothing: it may be one piece or several | descends into its children |

A cell that is one full tile is itself one node. *Why:* empty alone prunes air, which the voxel flood never
entered anyway; **full** is what removes the volume. The ground under a carve is full regions and blocks, so a
held flood reaches the base in tens of nodes instead of millions of voxels. Only partial bricks (the surface,
the cut) are walked voxel by voxel.

**D7. An empty neighbour closes one direction; only an exhausted flood proves an island.** The piece is an
island when the flood has nowhere left to go and reached no anchor. *Why:* "if they are not filled we know it
is separated" holds per direction; an island is the conjunction over its whole boundary. The hierarchy makes
the flood cheap, it does not replace it.

**D8. 26 neighbours at every level.** Voxels join through faces, edges and corners (`aroundVoxel`), so two
nodes that meet only at an edge or a corner can join. Two **full** neighbours are joined. A full node and a
partial one are joined when the partial one has a solid voxel in the one-voxel shell against the full one (its
face, edge or corner, by direction). Two partial neighbours are joined through their children, along the
shared boundary first. Across cells, a node's neighbours are in the next cell's table (the sorted `partAt`
lookup today); a cell not loaded is held (`hasUnloadedBlocks`). *Why:* any other rule disagrees with today's
pass, and the tests (`support: voxels that meet at an edge or a corner hold each other up`) and the golden
recordings catch it.

**D9. Anchors per node.** `anchorBase` is a coordinate test (`y < baseTop`): free at any level. Anchor
*material*: a full node's material is one byte, so its anchor bit is a lookup in `anchorSlot`; a partial
node's is "any anchor slot among its leaves", computed once per blob and cached by `contentStamp` (a bit a
block and a region). *Why:* the user's "unless that node has any anchor material types", without opening a
partial node to find out.

**D10. The order: local, then up, lowest first; marks shared across seeds.** From a seed: a voxel flood in
the seed's brick and block, then every neighbour entered at the coarsest level that is full or empty there,
partial ones opened. The open set is ordered by the node's lowest y, then (z, x), then level. A node reached
is marked held, island or reached at the level it was taken; a later seed that touches a held node stops.
*Why:* a held flood ends at its first anchor, and going down first finds it soonest; held marks are what keep
many seeds on one carve cheap. Deterministic: the order depends only on coordinates.

**D11. The budget counts nodes.** `FractureLimits::localSupportVoxels` becomes `localSupportNodes` (its
default measured in S1). Past it a flood counts as held. *Why:* the volume no longer drives the cost, so a
voxel count is the wrong measure; a cap stays as the guard against a sponge of partial bricks.

**D12. Seeds from every carved surface (S2).** The sculptor names one voxel per carved 16^3 block's surface
(the solid voxels left beside what went), not just the ceiling over the ball (terraformer.md D35). *Why:*
closes D35's side-held gap; with the flood cheap and held marks shared, extra seeds cost little.

### The cut: by blocks (S3)

**D13. What falls is moved by node, not by voxel.** An island is its full nodes and its partial voxels. The
cut clears a full node from the ground's table at its level (a region or block's full bit, `applyTileEdits`'
whole-block fills and clears) and writes it into the piece's table the same way; only partial voxels are
copied one by one. The piece's body is its tile table's `VoxelShape` (Tiles collision), so nothing is built per
voxel. *Why:* at ~0.5 us a voxel a 20 m cap is ~30 s; by node it is the surface's voxels plus a few thousand
nodes. Without it the bigger budget (D11) only finds pieces it cannot afford to drop.

## Estimates (to be replaced by M0's numbers)

The flood's work goes from the volume reached to its surface (partial bricks) plus a few nodes: roughly `n/12`
times less for a solid piece `n` voxels across, less a per-node overhead.

| 20 m carve step | Today | After S0 | After S0 + S1 |
|---|---|---|---|
| The ground's shape | ~24 ms | ~0 | ~0 |
| Support floods | ~60 ms | ~60 ms | ~3-10 ms |
| Step | 86 ms | ~60 ms | **~5-10 ms** |

| Piece | Voxel flood | Level flood |
|---|---|---|
| 3 m (n 60) | ~200k voxels | ~40k + hundreds of nodes |
| 6.4 m (n 128, today's cap) | 2 M, the cap | ~200k |
| 20 m (n 400) | past the cap: held | ~2 M |
| 100 m mesa, held | the cap | tens of nodes to the base |

## M0, as measured

`--bench-case physics`, seed 7, 512 m, this machine (16 threads; T3's numbers were taken on a faster one: its
86 / 313 ms are 233 / 859 here, so compare within a table). Timers in `step` (`StageTimes`, `physics.cpp`),
logged as one `PRF` line for any step of 5 ms or more.

| Step | Total | Change scan | Floods | Cut | Rest of the island pass | The ground's body: rebuild + describe + made | Jolt |
|---|---|---|---|---|---|---|---|
| After the 20 m carve | 233 | 1 | **153** (800 floods, all held; 1.15 M voxels) | 0 | 18 | 5 + 22 + 29 = **56** | 0 |
| The 3 m cap cut loose | 859 | 3 | **571** (45 floods, 44 held; 752k voxels) | **204** (605k voxels) | 15 | 5 + 28 + 27 = 60 | 0.3 |
| The cap's piece breaking on landing (two steps) | 255, 227 | 1 | 0 | 13, 17 | **237, 205** | 0 | 1 |
| Each step a landing or bake changes the ground (~15 of them) | 53-80 | 1-2 | 0 | 0 | 1 | 4-11 + 15-21 + 24-29 = **~48** | 2-24 |
| Steps with only pieces moving | 13-43 | 0 | 0 | 0 | 0 | 0 | 13-43 |

What it says:

1. **The ground's rebuild is the cost that repeats** (~48 ms here, not 24): it is paid by every step that
   changes the ground, and while a collapse lands and bakes back that is most steps. S0 first.
2. **The floods are the biggest one-off**, 153 and 571 ms. The cap's floods cost ~760 ns a voxel against the
   carve's ~130: they dive through the deep cells, decoding a new 16^3 block from the `std::map` at nearly
   every step down. The level flood (S1) reaches the base through full nodes and decodes nothing there.
3. **The cut is the third** (204 ms for 605k voxels, ~0.34 us a voxel): S3.
4. **New: a falling piece's own island pass** -- the whole pass of a moving body when it breaks on landing
   (`splitIslands`, Rest::Largest) -- is ~200-240 ms a break for a 605k-voxel piece. It was out of scope; it is
   the same flood over the same tile table, so S1's flood is built to serve it too (S1b).
5. Jolt's own step with ~200 pieces and debris is 13-43 ms: not this plan's.

Order unchanged: S0, S1 (with S1b), S2, S3, S4.

## S0, as built

`VoxelGridShape` (`src/runtime/physics/voxel_grid_shape.h`, subtype `User3`): a translation-only compound of
the cells' own shapes (each the `ScaledShape` of its unit `VoxelShape`, as in the compound), a dense lattice of
part indices, rays walked cell by cell (a 3D DDA), contacts and sweeps against the parts under their bounds.
`makeCompound` makes one for any compound whose parts are static tile shapes of one voxel size and resolution,
unturned, on one lattice (D2); a part's id is its index in a compound's bits, so `pathTo`, hits and materials
are unchanged (D4). `PhysicsWorld::replaceVoxelParts` swaps parts between steps, wakes the given boxes,
invalidates the body's contact cache and tells the broad phase when the bounds grew (D3); it is a recorded op
(log version 16) and replays (D5). The runtime swaps instead of rebuilding when a grid's chunks are the ones it
was built from, in order, its pose and materials unchanged; a chunk with no part that gets voxels makes it
again.

Found on the way:
- `PhysicsBody::built`: the stamps the shape was built from. `sources` is moved on without the shape by a
  replicated edit or an applied split, so a swap read from it found nothing changed on the client and the
  server's and client's pieces parted (`a split a server made, applied on a client`, under Tiles).
- A rebuild after a swap reused the emptied parts (no shape) and the whole ground was refused; the runtime test
  `tiles: a static collider of several chunks is a grid` covers it.
- A chunk appearing put both chunk lists through `changedSources`' map path (~29 ms each on 56k): the swap is
  tried only when the lists line up.
- `PhysicsSettings::voxelGrids` (recorded; `PROJV_VOXEL_GRIDS=0`) makes compounds again, for comparing. The
  golden recordings were regenerated: one byte each, the setting (neither session swaps).

Measured, `--bench-case physics`, two runs each, interleaved (grid | compound):

| | Grid | Compound |
|---|---|---|
| A step that changes the ground: its shape kept current | ~3 ms (the swap, the change scan) | ~48 ms (rebuild, describe, the body made) |
| Over the cap's collapse (10.8 s), in all | ~443 ms | 6.1-6.5 s |
| The step after the 20 m carve | 169-170 ms (the floods: S1) | 226 ms |
| The step that adds the cap (new cells: made again) | ~100 ms | 109-114 ms |

The collapse's pieces and Jolt's own step vary run to run (126-198 pieces, either way): the bench steps physics
by the wall clock, so a faster step moves every later one. Not attributable to the grid.

Left open: a cell that had no voxels getting some (a mountain raised into air) still makes the ground again
(~100 ms). Room for parts the grid was not made with -- spare indices, the lattice's empty cells -- is a
follow-up when sculpting upward needs it. Clang's golden check was not run (no Clang on this machine); Windows
CI replays them on MSVC.

## S1, as built

`LevelFlood` (`src/runtime/physics.cpp`), used by `localSupport` when `FractureLimits::supportByLevels` (on;
`PROJV_SUPPORT_LEVELS=0` turns it off). A body's solid voxels are taken as **atoms**: a 64^3 region all of whose
64 blocks are full tiles, a full 16^3 block, a 4^3 brick all solid, or a voxel. Two atoms join when any of
their voxels do (26 neighbours, D8): an atom's neighbours are the atoms touching its one-voxel shell, found
coarsest first (region, block, brick, voxel). Seeds, marks (reached, held, island), `maxIslands` and the order
of the islands are the voxel flood's; an island is laid out voxel by voxel and sorted, so `cutIslands` gets
the same list. Used when every part is on the 16^3 grid; regions only when every part is on the 64^3 grid.

Against the plan:
- **D9's per-blob anchor bits were not needed.** A full region or block's anchor is its slot(s); a partial
  block is read voxel by voxel when the flood first reaches it, and its bricks' anchor bits are worked out
  then. Nothing is cached across steps.
- **D10's "local first" is plain lowest-first** over atoms, by (y, z, x, level) of the low corner. It reaches
  the base as fast here, and is the voxel flood's order at voxel level.
- A voxel that went (an edit's removals, a strike's shards) makes its block and region partial for that pass.
- **D11:** the budget is `localSupportNodes` (atoms, default 2^20, 1024 .. 64M), **and** `localSupportVoxels`
  still (the voxels the atoms hold); a struck collider's search is still unbounded. With the atom limit alone,
  the first run on the GPU let an 11.3M-voxel island fall (871k atoms): a 1.7 s flood, a 4 s cut, a 9 s frame,
  and hand edits of ~900 ms (a flood a tick to the 1M-atom limit). The voxel limit stays until the cut is by
  nodes (S3) and S4 raises it.
- An island's voxels are sorted as packed 64-bit keys, by radix (18 bits an axis; a tuple sort past that):
  97 -> 54 ms for the cap's 605k voxels, for either flood.

Checked: `support by levels finds what the voxel flood does` (chunks of 16 and 64: ground, a pillar carrying
whole regions, random boxes of two materials, one an anchor; 40 random cuts) gives the same pieces, voxel
counts and centres both ways; breaking the shell (no -y side) fails it. `ctest --preset dev` by levels, with
`PROJV_SUPPORT_LEVELS=0`, and with `PROJV_COLLISION=tiles`; `soak`; `DEMOS_SELFTEST=1 ./physics`. The golden
recordings are unchanged.

Measured, `--bench-case physics` (voxels | levels):

| | Voxel flood | Level flood |
|---|---|---|
| 20 m carve: the floods (798, all held) | 133 ms, 1.15M voxels | 45 ms, 44k atoms (26 ms of it reading 1,336 partial blocks) |
| 3 m cap: the floods (44, one island of 605k voxels) | 564 ms, 752k voxels | ~120 ms: ~70 the search over 104k atoms, 54 laying out the island |
| 3 m cap: the step | 795 ms | ~380 ms (the cut: 207 ms, S3) |

Both cut the same 605,008 voxels. The surface is what is left: the cap is mostly partial bricks and voxels
(open question 2), and reading a partial block (~20 us) is the carve's largest part. The cut is now the
largest stage (S3).

Left open, from a session by hand on the GPU (both limits): a big brush tick's island pass was 0.3-2.9 s, its
floods only 0.1-0.9 s of it (up to 357k floods, all held). The rest is the seeds: 26 a removed voxel, put in a
hash set and sorted -- tens of millions on a tick that removes a million voxels. Seeding by block (one seed a
solid atom beside a carved block, D12's sculptor-named seeds) is S2's first job.

## S2, as built

Changed from D12: the program names **a box**, not voxels on the carved surface. `runtime::recheckSupportIn(world,
entity, low, high)`: `LevelFlood::seedsIn` seeds one voxel of each piece of solid voxels (joined as the flood
joins) of each partly filled 16^3 block touching the box, a solid block only when a block beside it is empty, a
solid region once. *Why complete:* whatever a change inside the box (grown by a voxel) cut loose has a voxel beside
a removed one, in the box, so in a partly filled block or a solid one beside an emptied block. The Terraformer names
each carve's box (`carveBox`) instead of D35's ceiling voxels, so a piece held only at its side falls too.

Built on the way, each for a measured reason (the 20 m carve's step, one ball of 137.7M voxels, 125k blocks in its
box):
- A block's pieces by **runs**: each row of 16 cells a bitmask, runs joined to the runs they touch in the four rows
  before (union-find over runs, not cells): 2.1 s -> 0.1 s of grouping over 12k partly filled blocks.
- Seeding reads a block's **bits straight from its masks and leaves** (`rowsOf`), and empty or solid blocks from the
  region masks (`peek`), with no map entry.
- The flood's **decode of a partly filled block** goes brick by brick from the masks and leaves, the brick masks
  made as it goes (it was voxel by voxel through `forEachTileVoxelIn`, then every cell again): floods 360 -> 148 ms.
- `tableAt` keeps the last chunk it found.
- `recheckSupport`'s voxels are tested by the levels when they are on (they were decoded a second time voxel by
  voxel: most of the 2.9 s brush ticks seen on the GPU).

Checked: `support: a box asked about finds what fell, held from above or only at its side`; the randomised test
also cuts through utils and names each cut's box, and gets what `editVoxels`' removals get, both floods, chunks of
16 and 64 (a seeding that joins a block's pieces through empty cells fails both). `ctest --preset dev` both ways,
`soak`, `DEMOS_SELFTEST=1 ./physics --headless`.

Measured, the same engine, the Terraformer's seeds (ceiling voxels | box):

| | Ceiling (misses what is held at its side) | Box |
|---|---|---|
| 20 m carve: the step after it | 45 ms | 321 ms (2.7 s before the items above) |
| `carve-drag` with physics: the worst support step | 209 ms | 478 ms (before the last two items) |

Left open: the cost is per partly filled block in the box, ~12k for the 20 m carve, a third of them the untouched
surface the ball's box takes in. The sculptor knows the 16^3 blocks it rewrote; naming those (the engine seeding
them and the blocks beside them) would leave out that third. Stopped there on the user's word (2026-12-08).

## S3, as built

Narrower than D13: the voxel list stays (the islands, `BodyBroken::pieceVoxels` and the wire carry it), and what
was per voxel *after* it is by block. Measured first, the 3 m cap's cut (605k voxels, 163-193 ms): the ground's
removal through the edit queue 130 ms, the piece 11 ms queued plus its adds applied in the same `updateScene`.

- `utils::removeVoxelsNow(scene, component, voxels)`: the voxels keyed by chunk, 16^3 block and cell (a radix
  sort), each chunk forked as an edit forks it and edited once (`editTileBlocks`), a block named whole cleared
  without being decoded. The cut uses it.
- `utils::placeVoxelsNow(scene, component, voxels, slots)`: the cells made through the queue, one voxel each (so a
  piece's grid is laid out as queued adds lay it out), then every voxel written a block at a time, a block named
  whole and one slot as a tile. `pieceOf` uses it.
- Both leave what the queue leaves, voxel for voxel and table for table (a unit test, chunks of 16 and 64; a
  whole-block rule at 2048 voxels fails it); the golden recordings are unchanged.

The cap's step, `--bench-case physics`: 795 ms before S1, ~380 after S1, **253 ms** now (the cut 104 ms: building
the piece 69, the removal 40). Left open: a big piece is a grid of 16^3 cells (343 chunks for the cap), made one by
one; bigger cells for big pieces would make it cheaper, but change how they collide and bake back. The landing's
breaks (~220 ms a step, the falling piece's whole island pass) are S1b's.

## S4, as built

Asked for after S3: "We really need to raise that cap ... My goal is for the large objects to be able to fall in
this demo. I am not as interested in the fracture when they fall." Measured with `--bench-case bigfall` (a ball
of `TERRA_BIGFALL_R` m, 6 by default, a sphere of it carved away under it; 512 m, seed 7, 16 threads):

| | 6 m ball (6.6 M voxels), before | 6 m now | 10 m (30.5 M voxels) now |
|---|---|---|---|
| The step that cut it loose | 2273 ms (cut 1347, floods 797) | ~440 ms | ~1000 ms (the search 560-700, describe 114, the cut 90) |
| Frames while it falls and rolls | 134 ms (it shattered: ~1850 pieces and debris) | ~3 ms | ~6 ms |
| Its bake back (the demo's) | 1366 ms | ~215 ms | ~400 ms |
| The 3 m cap (`--bench-case physics`) | 253 ms (S3) | 170 ms | -- |

Engine:

- **By block, not by voxel, past the search.** The level flood's island is its whole 16^3 blocks and the cells it
  holds of the rest (`utils::VoxelBlock`, a 4096-cell array each); the cut (`removeVoxelsNow(..., blocks)`) and
  the piece (`placeVoxelsNow(..., blocks)`) take them, a whole block never decoded. The voxel flood's islands are
  listed as before.
- **`BodyBroken::pieceBlocks`**, with `FractureLimits::blocksInEvents` (off: every voxel in `pieceVoxels`, as
  before, so no program changes). `voxelSplitOf` lists the blocks' voxels: the wire is unchanged.
- **A piece 128 voxels or more across is a grid of 64^3 cells**, its corner on the 16-voxel lattice (smaller ones
  as before: 16^3 cells, the corner the lowest voxel). The 10 m ball was 8864 chunks to make, describe and collide;
  pieceOf 380 -> 57 ms. Bounds and centre are summed in integers, so the piece is the same to the bit whether its
  voxels came listed or by block (the voxel flood, the level flood, a client's `applyVoxelSplit`).
- **Voxel against voxel, many boxes against many** (`VoxelVoxelQueries::collide`): over 4096 pairs, the other's
  boxes are bucketed by 16 voxels and each box looks only at those near it, in index order, so the contacts are
  the same and in the same order. The 64^3 cells on the ground: 21.8 -> 6.3 ms a frame.
- **The flood's queue keys** are the atom's corner packed (y, z, x) in one number (a corner is one atom's, so the
  order is (y, z, x, level)'s); `LevelFlood` refuses parts past +-2^20 voxels (the voxel flood takes them). Its
  last region and block are cached, and `div` by a power of two is a shift.
- `localSupportVoxels` may be up to 256M (was 64M).

The Terraformer (terraformer.md D38): its search may reach 67M voxels and 16M steps; a piece over 1M voxels does
not break where it lands and moves discretely (its sweep against the ground, every cell cast, was 40-160 ms a
step); the cut and the bake back go by block (settleCuts, and the bake on the workers into dense blocks and
columns), and the ground's tops are found a cell at a time, empty blocks skipped (450 -> 58 ms).

Checks: `removeVoxelsNow`/`placeVoxelsNow` with blocks, whole, partly named and beside listed voxels, leave what
listing their voxels leaves, table for table; a slab 151 voxels across cut loose by the voxel flood, the level flood
and the level flood with `pieceBlocks`: one piece, the same voxels, the same centre of mass to the bit, 64^3 cells,
the same voxels in the event and in `voxelSplitOf`. The golden recordings are unchanged. `ctest --preset dev`,
`soak`, `DEMOS_SELFTEST=1 ./physics`. On the GPU (`TERRA_PHYSICS=1 TERRA_AUTOEDIT=cap TERRA_BIGFALL_R=10`): the
10 m ball fell, landed whole, rolled to rest and baked back 15 s after the dig; the user: "It looked great!"

Left open: the search over a big piece's surface (1.2M voxel steps for the 10 m ball: its partly filled bricks,
voxel by voxel) is most of the step now -- each brick's joined voxels as one step (open question 2) would roughly
halve it. D37's hold-back is not yet looked at again (on the GPU, with the user).

## Out of scope

- **Strength.** Connected to an anchor is held: a 2 m neck holds a 100 m overhang. A load rule belongs with the
  engineering direction ([direction.md](direction.md)); this plan's node graph is what it would run on.
- **The whole pass for static colliders** small enough to look over whole. Moving bodies' whole pass is S1b
  (M0, finding 4).
- **Running support on a worker.** Only if S0-S3 leave the step too slow.

## Milestones

| | What | Checks |
|---|---|---|
| **M0** (built) | Timers by stage on a ground change's step (D1), logged through `core::perf` | the two bench cases and the two GPU cases, by stage, recorded here; the order of S0-S3 confirmed |
| **S0** (built) | `VoxelGridShape` for a grid's static body (D2-D5); the compound kept for non-grid bodies | unit: contacts, casts, rays and points against a grid equal the compound's on the same cells; a cell swapped mid-session; save, restore and replay; the golden recordings (regenerated only if the contact order is meant to change, with why). `ctest --preset dev`, `soak`, `DEMOS_SELFTEST=1 ./physics`. Bench: the rebuild's ms |
| **S1** (built) | The flood over levels (D6-D11) in `localSupport`, the voxel flood kept behind a switch; per-blob anchor bits | unit: every `support:` test unchanged; **a randomised comparison**: seeded grids of solid, partial and empty blocks across cell faces, holes cut, both floods' islands equal voxel for voxel; the golden recordings. Bench: the floods' ms and nodes |
| **S1b** | A moving body's whole island pass (`splitIslands`, Rest::Largest) over the same levels | unit: the `islands:` and `support:` tests; the randomised comparison on a moving body; bench: the cap's landing breaks against 237 / 205 ms |
| **S2** (built) | Seeds from every carved surface (D12) in the Terraformer | headless: a piece held only at its side falls after a carve beside it; the same hashes twice |
| **S3** (built) | The cut by nodes (D13) | unit: a cut by nodes equals the cut by voxels (both tables, voxel for voxel); bench: the 3 m cap's step against 313 ms |
| **S4** (built; D37 open) | The budget raised to what S1-S3 afford; D37's hold-back retired or shortened | headless: a 20 m cap undercut falls whole, its step measured. GPU: the D37 tables, physics on against off; the user's feel of a big collapse |

## Open questions

1. **The budget's default.** Measured in S1, or none for a static ground (a held flood always reaches the base
   in a few nodes)?
2. **Each partial block's own pieces cached by `contentStamp`**, so a partial block is one or a few nodes too.
   Only if S1 shows the surface's partial bricks dominate.
3. ~~**Does a collapse of S4's size feel right**~~ A 20 m ball landing whole, rolling and baked back: "It looked
   great!" (2026-12-09). Breaking where it lands is not wanted in the Terraformer.
