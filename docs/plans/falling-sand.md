# Falling sand: a 3D cellular sandbox

Status: **done** (approved 2026-12-09; F1-F10 built 2026-12-09..10, D17-D22; F11 and F12 built as far as the lakes map at 24 ms a tick, 2026-12-11; closed 2026-12-13 on the user's look: "it all looks good" -- see Closed, at the end, for what was left out). In short: a falling-sand sandbox in the spirit of The Powder Toy, in
3D, with its own materials, look and tools. Asked for: "3D noita style game with automata water and sand in a small test
scene", with these answers: **a sandbox first** (a camera and tools; a player later), **seven materials with
their basic properties and no reactions yet** (stone, sand, water, oil, lava, steam, fire), **~13 m at 5 cm**,
**the automaton in the demo first**, a framework candidate once proven -- then, on review: **the tile table is
the record, dense cells only where something moves** (D1), and **cells carry a velocity** (D4).

Folder `examples/92-falling-sand-demo`, target `falling_sand_demo` (a `_demo`: a full renderer, many features
at once), drawn with film ([`examples/shared/film.h`](../../examples/shared/film.h)). The number is free and
sits among the game-like demos (Q3).

```text
 tools (pour, dig, place)  ──▶  blocks they touch woken (decoded from the tiles)
                                    │
 fixed tick, 60 Hz                  ▼
 workers: awake 16^3 blocks, 8 phases ──▶ cells moved by their velocity         pure, deterministic
                                    │  awake blocks that changed this tick
                                    ▼
 workers: those blocks encoded back to tile-table blocks; still ones encoded and freed (asleep)
                                    │
 main thread: installed (replaceChunkTiles) ──▶ flushSceneUpdates ──▶ film (water, emitters)
```

| Needs | From | Framework change? |
|---|---|---|
| a block's voxels as a dense 16^3 array, and back | `editTileBlocks` / `TileBlockCells` ([voxel-storage-tiles](voxel-storage-tiles.md)) | write: no; read: perhaps (Q4) |
| a stroke's blocks built on workers and installed whole | the Terraformer's pipeline ([terraformer](terraformer.md) D10) | no |
| water drawn as water, lava and fire as light | film's water material and emitters (`filmIsWaterMaterial`, film D13) | no |
| the automaton | this demo (D1-D10) | no: a candidate later (D11) |
| the scene's GPU data | the scene gpu module ([application-lifecycle](application-lifecycle.md) M4) | no |

## Decisions

**D1. The tile table is the record; dense cells exist only for awake blocks.** The world is a scene's tile
tables, as everywhere else. A 16^3 block that is awake (D5) is decoded to a dense working block: 4,096 cells
of 8 bytes (D6), 32 KB. The automaton reads and writes only working blocks. A block that goes still is encoded
back and its working block freed. *Why not run on the tiles:* a tile-table read is a walk (region mask, block
mask, a rank, a tile or a leaf) and a write re-encodes the block, since materials and leaves are stored in
rank order -- a falling grain is two of each, a moving pile thousands a block a tick; and the table has no
room for a cell's state (D6). *Why not a dense grid of the whole scene:* memory would follow the volume
(17 MB here, ~30 GB for the Terraformer's 512 m); this way it follows what moves, still parts cost what the
tiles cost, and the automaton can later run in any tile-table world. A still cell loses nothing by being
encoded: a sleeping block has no velocity by definition, gases never sleep while alive, and the parity bit
means nothing between ticks.

**D2. A material is a palette entry; its behaviour is a kind.** Each palette material names a kind and its
properties in a table the demo owns:

| Kind | Materials | Moves | Density | Properties |
|---|---|---|---|---|
| static | stone | never | -- | -- |
| powder | sand (four shades) | falls; on impact, sideways a little; piles at its angle of repose | 16 | friction 0.6 |
| liquid | water | falls; on impact, sideways (splash); else spreads | 10 | spread 6 cells, damping 0.1 |
| liquid | oil | as water | 8 | spread 4, damping 0.2 (floats on water) |
| liquid | lava | as water, every third tick | 25 | spread 1, damping 0.6; emissive |
| gas | steam | rises; else spreads | 0 | spread 4; lifetime 4-8 s |
| gas | fire | rises, flickering (a random sideways push) | 0 | lifetime 0.5-1.5 s; emissive |
| empty | air | -- | 1 | -- |

A cell moves into a neighbour that is air, or that is a powder/liquid/gas **lighter** than it is (they swap):
sand sinks through water and oil, water through oil, gases rise through air, and lava (25) lies under all of
them -- sand floats on it. *Why:* density alone gives layering, sinking and floating without a rule between
two named materials -- which is what reactions will be (D12). Shades are separate palette entries of one
kind, picked by hash when a grain is made, so a moving grain keeps its colour and piles look grainy.
The numbers are first guesses, tuned in F3-F4 by eye.

**D3. Deterministic: integers, and "random" is a hash of (cell, tick).** Which diagonal, which way to spread,
a flicker, a lifetime, a velocity's fractional step (D4): all from a hash of the cell's position and the tick,
never `rand()` or a thread's order; velocities are fixed point, no floats. *Why:* the same pour gives the
same pile on any thread count and either compiler, so a headless check compares hashes (as the Terraformer
and physics do), a script repeats a session, and networking stays possible.

**D4. Cells carry a velocity.** Three 16-bit components in 1/256 of a cell per tick. Each tick: gravity adds
to it (9.8 m/s^2 at 5 cm and 60 Hz is 14 units a tick^2; gases get a buoyancy upward instead), then the cell
moves along it cell by cell (the whole part, plus one more with the fraction as the hash's chance) until it
is blocked. On a block, the kind turns what it had into something else: a **powder** keeps a fraction of it
sideways (friction) and stops; a **liquid** turns the downward part sideways, less its damping (a splash, and
a level that sloshes before it settles); a **gas** spreads along the ceiling. Speed is capped at **8 cells a
tick** (24 m/s). *Why:* falls accelerate, pours arc, impacts splash and avalanches run out -- the "much more
interesting results" asked for -- where without it everything falls at one speed and every pour lands the
same. The cap keeps D7's phases safe. Not in it: **pressure** (water rising up the far side of a U-tube), a
separate rule if it is wanted (Q5); and **flung free particles** for explosions (Q6).

**D5. Only awake blocks run.** A block is awake while a cell in it moved in the last tick, or something moved
into it, or a tool touched it. A block whose cells all stayed put for a tick (velocities zero) is encoded and
put to sleep. *Why:* a settled pile or a still pool is most of a scene most of the time; this is what keeps
falling-sand games fast, and with D1 what keeps memory small. Waking a sleeping neighbour before a phase that
might write into it is the bookkeeping D1 costs: before each phase, the awake blocks' neighbours within reach
are decoded (on the main thread, or the workers between phases).

**D6. A cell is 8 bytes:** the material (a palette slot), a state byte, and the velocity (D4). State bit 7: the
parity of the tick the cell last moved, so a cell moved into a not-yet-swept cell is not moved again in the
same tick; bits 0-6: a lifetime (gases) or a slow kind's countdown (lava). *Why:* without the parity bit a
grain falls through a whole column in one downward sweep.

**D7. Parallel by phases, the same result on any thread count.** Awake blocks run in 8 phases, by the parity
of their block coordinates. Two blocks of one phase are a block apart, and a move reaches at most 8 cells --
half a block -- so they never write the same cell: they run on any thread in any order. Within a block, cells
are swept bottom up (gases top down), the x/z order flipped each tick. *Why:* free parallelism on 32 threads
without locks, and D3's hash the same on 1 thread as on 32 (a check).

**D8. Write-back by block, through the Terraformer's path.** Each tick, the awake blocks that changed are
encoded on the workers and installed by the main thread (`replaceChunkTiles`, `markBlobContentChanged`); the
scene gpu module flushes them. This is also how a block goes to sleep (D1), so sleep costs nothing more. At
most N blocks are installed a frame (Q2), the rest the next: what is drawn may trail the cells by a frame in
a big pour, never the reverse. *Why:* [known-latent-issues](known-latent-issues.md) #45: one huge upload in a
frame stalled for seconds; the budget keeps a frame a frame.

**D9. The test scene.** 256 x 128 x 256 voxels at 5 cm (12.8 x 6.4 x 12.8 m), 2 x 1 x 2 chunks of 128^3: a
stone basin about 10 m across with a ledge, a dune of sand on the ledge, a pool of water below, a pocket of oil,
a lava pit to one side, and a **spout** that pours water from above on a key (for judging D4 before the tools).
Generated in code from a fixed layout, no assets. Orbit camera and lighting as the Terraformer's (its camera
code copied, or moved to `shared/` if it fits as is).

**D10. Ticks run beside the frame.** The tick runs on the workers while the main thread draws the last one's
blocks; a tick that takes longer than 16.6 ms slows the sand, never the frame. *Why:* film needs most of a
frame at 1440p; a slow tick should read as slow motion, not a stutter.

**D11. The automaton stays in the demo.** `examples/92-falling-sand-demo/automaton.h/.cpp`: working blocks,
the kinds, the tick, the write-back. No framework change beyond Q4's block read. *Why:* asked for; and the kinds table is policy (a
game's materials) while working blocks, phases, velocity and write-back are mechanism -- that split is the
promotion question once it works ([framework-reframe](framework-reframe.md)), asked then.

**D12. Reactions later, by rule table.** (Now D14, asked for 2026-12-09.) At first not in this plan's milestones: fire burning oil, lava and water to
stone and steam, steam condensing. When they come they are a table of (material, neighbour) → (material,
material, chance), run in the same sweep; the kinds are built so that table drops in.

**D13. Tools at the cursor** (F4, the user: "tools to play with"). The left button uses the current tool where the
cursor points: a ray from the camera through the cursor, stepped cell by cell to the first cell that is not air.
Three tools -- **Pour** (while held, a share of the brush's air cells become the material each tick, falling),
**Place** (a ball of the material at once, into air), **Erase** (a ball of anything back to air) -- and nine
materials (1-9: sand, water, oil, lava, steam, fire, stone, wood, glass). [ and ] the brush's radius (1-16 cells).
The spout stays (Space), its speed in the dev panel. *Why:* the user's three asks in one bar; a cell ray needs
nothing of the GPU (no readback: the bgfx stall).

**D14. Reactions, by rule table** (F5, the user: "reaction with materials"; D12's "later" is now). A rule: a
material, a neighbour (one of the six), a chance a tick in 256 (by D3's hash, so deterministic), what each becomes.
The cell being swept checks its neighbours for its rules and changes both -- a neighbour within D7's reach. The
demo's table:

| | Meets | Chance | Becomes |
|---|---|---|---|
| fire, burning wood, lava | oxygen | 1/2 | the same, fire 40 hotter (a flare: more flame, which lights wood) |
| fire, burning wood, lava | fuel gas | 3/4 | the same, fire 60 hotter |
| fire | oil | 3/64 cold, 3/16 hot | fire, fire (oil burns) |
| oil | fire | 3/32 cold, 1/4 hot | fire, fire (oil catches: a flame rises away within a tick or two) |
| fire | wood | 1/32 cold, 1/2 hot | fire, burning wood 70 cooler than the flame |
| burning wood | water | 3/8 cold, 1/22 hot | wood and steam (put out; a hot fire hardly) |
| burning wood | wood | 1/16000 cold, 1/73 hot | burning wood 50 cooler (crawls, then races) |
| burning wood | oil, air | 1/16 to 3/16; 1/330 to 1/16 | fire; fire (flames, more as it heats) |
| fire | water | 1/4 | air, steam (put out) |
| lava | water | 1/6 | stone, steam |
| lava | oil | 1/8 | lava, fire |
| lava | wood | 1/20 | lava, burning wood |
| lava | sand | 1/256 | lava, glass |

(Chances are kept in 65536ths, so a slow spread can be slower than 1/256.)

and steam, as its life runs out, condenses to water one time in four (rain). New materials: **wood** and **glass**,
static (placed, or glass made). A switch turns the table off (the dev panel; checks that are about motion run
without it). *Why:* the classic powder-game chemistry, as a table a game can change -- the automaton knows only
rules, not fire.

**D15. A HUD and a dev panel** (the user: "a basic devUI or a real UI"). The HUD (RmlUi, `ui/hud.rml`, the shared
style, as the Terraformer's): the bar at the bottom -- three tools and nine material swatches, each a click or its
key, the current raised -- a controls list top left (K folds it) and a status line (fps, tick ms, blocks awake,
the brush). The dev panel (F1, ImGui): the automaton's figures, pause and one tick at a time, the spout's material
and speed, reactions on or off, film's water settings. The example now needs `PROJV_BUILD_UI`, as the Terraformer.

**D16. Three maps** (the user, 2026-12-10: "this one, a cool one with varied structures and routes for things to
flow that does not have a water base, and a completely empty sandbox one"). `maps.h`, made in code like the test
scene: **basin** (the test scene), **cascade** (no pool: a tower whose reservoir spills down a switchback of chutes
and walled landings to four terraces, a funnel over a bin under the spout, a wooden house, an oil cistern, trees),
**empty** (a stone floor). M, the HUD's map buttons or the dev panel switch, from the map's start; `--map` or
`SAND_MAP` start on one. *Why:* one scene had everything in it; a map built for flow, and an empty one, are
different toys.

**D17. F2: the record is the tile table the scene draws** (proposed 2026-12-10, the user: "F2, pressure, and
explosions"). Today every block is a working block, asleep or not (17 MB of cells for the basin, all of it for
the Terraformer's size). In F2 the automaton reads and writes its blocks through a `Record`: decode a 16^3 block
to cells, encode changed blocks back. The window's record is the scene's grid chunks themselves (palette slots;
`editTileBlocks` to write, Q4's `readTileBlock` to read); the headless one is plain tile tables. A slot decodes
to its material (shades and white water map back: the drawn form of a still cell is a function of its material
and place, so nothing is lost), so there is one copy of the world, not two. A block that sleeps is encoded and
its working block freed; a block a neighbour or a tool wakes is decoded. A cell whose state matters asleep -- a compressed gas's amount (D21), a body's cells (D20) -- is kept in
the block's **extras**, a short list beside the record (cell, state). **A block going to sleep normalises
its cells** (velocity 0, fraction centred, a liquid's restlessness spent) in every mode, sleep on or off, so a
block decoded later is the block that slept and the sleep-on/off hash check still holds. *Why one copy:* the
record is what D1 asked for, and memory then follows what moves.

**D18. Pressure: connected liquid finds one level** (Q5, proposed). A pass between ticks, every 4 ticks, on the
main thread (serial: deterministic by construction). It labels the bodies of each liquid that have an awake
cell -- a flood fill over that liquid, through sleeping blocks too (decoding, and so waking, the blocks it
enters), at most 256 k cells a body. For each body: its **highest free cells** (liquid with air above) and its
**lowest openings** (air beside or above a body cell, with something under it). While the highest is more than
one cell above the lowest, the highest cell moves to the lowest opening, at most `pressureRate` cells a body a
pass (proposed: one per open cell at that level, so a narrow pipe fills slowly and a wide one fast). Ties by
cell index. *Why a body pass, not a local rule:* a local rule reaches 8 cells (D7) and a U-tube wider than that
would never level; a body pass is what levels exactly and makes a fountain of a pipe below the reservoir.
**Liquids only:** gases find their way by D21's pressure and their buoyancy, not by this pass. *Why moved, not flowed:* the cell disappears from the top and appears at the opening -- the classic
communicating-vessels trick; between the two the body is full, so nothing visible is skipped.

**D19. Explosions: a blast, and cells flung as particles** (Q6, proposed). A blast at a point with a strength:
- Cells within its radius are hit by strength falling with distance. A static cell whose **toughness** (a new
  `MaterialProps` field: glass 1, wood 2, stone 4, spawner never) is under the hit breaks: stone to **rubble** (a
  coarse powder), wood to splinters (ash), or burning wood in the core; glass to sand. Liquids and powders are not
  broken, only thrown.
- Every loose cell hit, and every broken one, is **flung**: it leaves the grid as a particle with a velocity away
  from the centre (and up), fixed point, falling under gravity, moving through air until it meets a cell, then set
  down in the last air it passed -- back in the grid with its velocity, so it splashes, rolls and piles as cells
  do. A particle carries its cell (material, life, heat), so a burning ember lands burning. *Why particles:* in
  the grid a cell moves at most 8 cells a tick and only into air or a lighter cell; a blast's cells are packed and
  all move at once, so most would be blocked and the blast would ooze. Out of the grid they fly as a shower and
  land as one -- the Noita approach.
- The core (a third of the radius) becomes hot fire; the shell's air is pushed out as a short burst of velocity
  to the gases nearby (smoke and flames blown away).
- Particles run serially after the tick in id order (deterministic), at most 64 k (the oldest land at once past
  that), and are drawn by being stamped into their blocks' drawn cells each frame (no new renderer path).
- Set off by: the **Blast** tool (a click; the brush radius is its radius), and two materials: **gunpowder** (a
  powder; fire, burning wood or lava touching it sets off a blast of radius 3 a cell, merged with its neighbours'
  -- a pile goes up as one) and **fuel gas** going up hot in a closed space stays a flash (D14) -- not a blast,
  for now.

**D20. Structure stands or falls through the engine's physics** (proposed 2026-12-10, the user: "burning the
base of a tree causes it to topple and burn adjacent trees"; the end goal). Static cells (stone, wood, glass,
burning wood) are the **structure**: one grid component, a `StaticCollider` with `splits` and an anchored base,
Tiles collision -- the Terraformer's terrain (its D13). Powders, liquids and gases are the **loose** cells: a
second grid component, drawn only (physics has no per-slot "does not collide", so the split is by component).
F2's record is the two together; a cell that changes kind (burning wood to ash) is written to both.
- When cells of the structure go (burnt to ash, broken by a blast, erased), the block they were in is named to
  `recheckSupportIn`; what stands on nothing -- a trunk burnt through -- falls as a body (`BodyBroken`), and its
  cells leave the automaton.
- **A body keeps its cells.** The cells' state (heat, life) is kept beside the body, keyed by voxel, so burning
  wood on a falling tree is still burning wood when it lands; while it flies the fire is drawn, not run.
- **Bake back on landing.** A body that has come to rest (or hit something and slowed) is written back into the
  grid at its rounded position (the Terraformer's bake), its cells with their state, and the automaton runs them
  again: a burning crown laid against the next tree lights it. Loose cells where it lands are pushed to the
  nearest air above.
- **No shattering** (the user): a body lands whole and bakes back whole; no `breaksOnImpact`.
- Not in it at first: bodies moving through loose cells (a log falling through water passes through it, then
  displaces it when baked); loads (a thin trunk under a heavy crown is held while it touches the base at all --
  the engine's impact loads are the next step if wanted).
- *Why the engine's path:* support over tile-table levels, splitting, fracture and baking exist, are
  deterministic and are fast at this size (Terraformer: a piece of millions of voxels cut by 16^3 block).
  The user approved the limits (2026-12-10). The
  automaton supplies only what went, and takes back what lands.

**D21. Gases compress, and some sink** (proposed 2026-12-10, the user: "I would really like compression, but only
if it fits well without costing too much" -- for "turbine generators that rely on combustion to produce
pressure"; and "not all gases have to always go up").
- **An amount per gas cell**: `Cell::amount`, 16 bits, in 1/16 of a cell of gas at ambient pressure (16 is one
  atmosphere). The cell grows from 12 bytes to 14. Air is ambient (16) and holds nothing.
- **Gas spreads by amount, mass kept exactly**: a gas cell over 16 beside air gives half its excess to a new cell
  of its gas there; two cells of one gas share their amounts towards equal. Integers, a neighbour within D7's
  reach, by D3's hash -- deterministic and no new pass: it runs in the sweep, where cohesion runs now.
- **Pressure pushes**: the difference in amount to each side (air counts 16) adds velocity away from the higher
  side -- to the gas cell, and to a liquid or powder beside it (a chamber pushes a water column: a pump). This is
  what makes a jet out of a nozzle.
- **Combustion makes pressure**: what fire makes from fuel gas or oil starts with an amount of 4 atmospheres
  (hot gas expanding); a flame going out leaves its amount as **exhaust** (below) rather than nothing, so a closed
  chamber burning fuel holds its pressure until it is let out.
- **Buoyancy per gas** (`MaterialProps::buoyancy`, signed): steam, fire and oxygen rise; **exhaust** (new: what
  burning leaves, not breathable, so it smothers fire) is heavier than air and pools in low places; fuel gas
  proposed heavier too (as propane: it pools, and a spark finds it).
- **Asleep**: a still block with a compressed gas in it keeps its amounts beside its tile-table block (D17's
  per-block extras), so a sealed tank sleeps and wakes still full.
- **The cost**, to be measured in F2's bench: a gas cell's sweep looks at its six sides once more (cohesion
  already does); liquids, powders and static cells pay only the 2 bytes. *Fits:* everything is local and in the
  sweep; the expensive kinds of pressure (a solve over a whole volume) are not in it, so a chamber's pressure
  crosses it a cell a tick -- 3 m/s, far below sound, which is the price. If the bench shows more than a fifth
  more per tick in the gassiest scene, it is reported before it goes further.
- A turbine (something that turns gas flowing through it into power) is a game's part, not this plan's; what it
  needs from here is the flow through a face, which the sweep can count.

**D22. Walking in the world** (F10, 2026-12-10, the user: "a first person in the world camera"). F drops a person
where the orbit looks, facing its way; F or Esc goes back. The mouse looks (cursor captured), W/A/S/D walk (Shift
runs), Space jumps, the wheel sizes the brush, the tools point at a crosshair. The person is a box of cells, 40 cm
across and 1.7 m tall (eye at 1.6 m), against the cells themselves: static and powder cells are solid, liquids are
waded and swum (over 45% of the body in one: gravity mostly borne, drag, Space swims up), gases pass. Steps of up to
8 cells (40 cm) are taken in stride, up and down -- a heap of sand is a slope of one-cell steps -- the eye easing
out of each. Buried (sand poured over it), it rises out at up to 3 m/s. It does not push cells or bodies, and
falling structure (D20) passes through it. The cells round it are read with `Automaton::peekMaterials`, which
decodes record blocks for the call only: walking wakes nothing and does not change the simulation.

**D23. A big world, as a stress test** (F11-F12, approved 2026-12-10: 1024 x 256 x 1024, the lakes map, the physics base as a framework option; the user: "work on the speed of it ... a very
big simulation domain as a stress test for one of the maps"). The sweep already costs what is awake, not the world;
what does not is everything round it, surveyed at 1024 x 256 x 1024 (51 x 13 x 51 m, 268 M cells, 65,536 blocks,
32x today's):

| What | Today | At 65,536 blocks |
|---|---|---|
| Whole-block scans a tick (`tick`, `putAway`, `workingBlocks`, `awakeBlocks`, `takeStructureChanged`), each through a `unique_ptr` | ~15, cheap | ~1 M pointer reads a tick, serial |
| `liquid_` (3.1 KB a block, made on the first pressure pass) | 6 MB | 203 MB |
| Start and map switch: builders `set()` cells (block made working and woken); `Structure::fill` reads every cell with `cell()` | 117 MB dense, briefly | 3.8 GB dense |
| `counts()`, `hash()` (the dev panel each frame) | decode the world | decode 268 M cells |
| Physics' anchored base past 2^24 cells (`physics.cpp:2457`) | y = 0 | the lowest row of chunks (6.4 m): nothing under it falls |
| Probe atlas (2048 x 1024) | fits | does not (off) |
| Film's `radius` 12 m, the camera, the maps | the basin | built in absolute cells, in a corner |

Proposed:
- **The size is a run's choice**: `--world 1024x256x1024` (`SAND_WORLD`; each axis a multiple of 128, the sand
  scene's chunk), the constants out of the code that is not the test scene. Film's radius, the probe spacing (coarser
  until it fits), the camera's start and range and the walker's spawn follow it.
- **A big map, `lakes`**, the stress test: the whole floor in rolling sand dunes with a lake over 30 m long in a
  hollow (one pressure body of tens of millions of cells), the cascade's tower and the grove's trees placed across
  it, and spouts of water, sand and lava in a dozen places (`--bench --map lakes` turns them on). The existing maps
  stay as they are, centred in a bigger world.
- **Measure first** (F11): `--bench --map lakes --world ...` reports start time, memory at rest and pouring, ms a
  tick by part (sweep by phase, pressure, the scans, put away, write-back), and the same under `perf` for the hot
  spots. Nothing is optimised before the numbers say where.
- **Then what is known to scale with the world** (F11): an active list for running, working and changed blocks
  instead of whole-world scans; `WorkingBlock`s in one array (no pointer per block); `liquid_` only for blocks that
  hold a liquid; maps built straight into the record (a block's tile table, never woken unless it holds something
  that moves); `Structure::fill` through the peek; `counts()` kept up as cells change instead of decoded.
- **Then the tick itself** (F12), from F11's profile: the likely ones are `settle` (36% of a tick in F2's bench),
  pressure's serial flood, the eight phase barriers and the workers' one lock per block (chunks of blocks a claim).
- Targets: the lakes map at rest under 1 ms a tick and 1 GB; a start under 10 s; 60 Hz with ~4,000 blocks awake
  (four times today's busy scene) on 12 threads; the same hash on 1 thread and 32 throughout.
- **The physics base** past 2^24 cells is the framework's rule (the lowest chunk row is ground). The user chose a
  framework option: a field saying where the anchored base is (y = 0 for a sandbox), off by default, its own
  commit with the physics tests.

## Milestones

| | What | Check |
|---|---|---|
| F1 | Working blocks and the kinds (D2), the tick with velocity (D4, D6), D3's hash; every block awake, one thread | headless: a column of sand piles into a cone; water levels out; oil floats on water; sand sinks through both; steam and fire rise and expire; a dropped ball of water spreads wider than one set down; the material count is unchanged but for expiring gases; two runs, the same hash |
| F2 | Sleep and waking, decode and encode against the tile table (D1, D5), phases on the workers (D7) | headless: the same hash on 1 thread and 32, and with sleep on and off; a settled scene has no awake block and no working memory; `--bench`: ms a tick with 100 k and 1 M cells moving, and working memory |
| F3 | Write-back (D8), the window: film, the test scene and its spout (D9), ticks beside the frame (D10) | windowed: the scene settles as drawn; frame time while the dune slumps into the pool; how falls, splashes and sloshing look (the user judges) |
| F4 | Tools and the UI (D13, D15): pour, place and erase at the cursor, nine materials, the brush; the HUD and the dev panel | windowed, by hand: how pouring and digging feel (asked of the user) |
| F5 | Reactions (D14): the rule table, wood and glass, steam's rain | headless: oil touching fire burns away; lava poured into water leaves stone and makes steam; the same hash on 1 thread and 32 with reactions on; windowed: the user's look |
| F6 | Pressure (D18): the body pass, after F2 | headless: a U-tube 40 cells wide poured on one side levels to a cell on both; a reservoir with a pipe out below its level fountains; a sealed tank under a column stays full and still; the same hash on 1 thread and 32 and with sleep off; `--bench` with a pool of 1 M cells awake |
| F7 | Explosions (D19): the blast, toughness and rubble, particles, gunpowder, the Blast tool | headless: a blast in a stone wall leaves a crater and the rubble lands outside it; no cell is lost (count before = after, less what burns); a pile of gunpowder lit at one grain goes up as one; the same hash on 1 thread and 32; windowed: the user's look |
| F8 | Structure falls (D20): two components, the collider, supports rechecked, bodies keep their cells and bake back | headless: a tree whose trunk burns through falls, lands, bakes back and lights the tree it lands on; a stone bridge cut in the middle falls in two; no cell lost but what burns; the same hash on 1 thread and 32; windowed: the user's look |
| F9 | Compression and heavy gases (D21): amounts, pressure pushing, exhaust, buoyancy by gas | headless: a sealed tank of 4 atm let out through a hole empties as a jet and mass is kept to the unit; a chamber burning fuel gas holds pressure until opened; exhaust pools in a pit and puts out a fire in it; a pressurised chamber under a water column lifts it; the same hash on 1 thread and 32 and with sleep off; `--bench`: cost per tick against without |
| F10 | Walking (D22): the walker, its collision with the cells, the peek | headless: a peek reads every cell as `cell()` does and makes no block working; windowed: how walking, climbing sand and swimming feel (the user) |
| F11 | The big world (D23): the size a run's choice, the lakes map, the bench by part; then the scans, `liquid_`, building into the record, the peeked fill | headless: `--bench --map lakes --world 1024x256x1024`: start, memory, ms a tick by part, before and after; the same hash on 1 thread and 32; every existing check unchanged at 256 x 128 x 256 |
| F12 | The tick at size (D23): what F11's profile points at | headless: the bench against F11's numbers, the same hash; windowed: the lakes map poured on, walked in (the user) |

F1-F2 are CPU only. F3-F4 need the GPU. Order from here: F2, F6, F9, F7, F8 -- pressure's fill walks sleeping blocks, which is F2's decode; F9 before
F7 because a blast's push is better as a burst of pressure than a rule of its own; F8's two components are F2's
record split, and blasts (F7) are what most often cut a structure loose.

## Open questions

- **Q1. Impact rules.** D4's friction and damping are first guesses; tuned in F3 by eye. *Settled*: as tuned, accepted at close.
- **Q2. Write-back budget.** Proposed: 512 blocks a frame (about 2 M voxels), measured in F3 and set from that. *Settled*: 512 (F3).
- **Q3. Number.** `92-falling-sand-demo` proposed. *Settled*: `92`.
- **Q4. Decoding a block.** *Settled*, built in F2: `utils::readTileBlock`, with a unit test. As first asked: Writing back exists: `editTileBlocks` hands each listed 16^3 block to a callback as
  `TileBlockCells` and rebuilds the table once -- D8's write-back is one call a chunk a tick, the working cells
  copied in. Reading one out without a rebuild (waking a block) does not: `tileTableVoxel` is a walk a voxel.
  Proposed: a small framework addition, `readTileBlock(table, block, cells)` -- the decode `editTileBlocks`
  already does, without the rebuild -- in F2, with a test; a mechanism any block-wise program can use.
- **Q5. Pressure.** Now D18. *Settled* by eye at close; was open: the rate (D18's `pressureRate`), judged by eye; and whether oil and lava take part
  (proposed: every liquid, each with its own bodies).
- **Q6. Flung particles.** Now D19. *Left as proposed* at close (no fuel-gas blast; chunks not knocked loose); was open: whether fuel gas in a closed space should blast (proposed: not yet);
  whether a blast should knock physics-free chunks loose (whole pieces of wall falling as one) -- out of scope.

## Out of scope

A player character, loose cells riding a moving body (sand on
a moving crate), saving, and multiplayer. GPU compute for the automaton: only if the CPU version cannot hold
60 Hz in F2's bench, and then with the cells kept on the CPU for gameplay -- reading GPU data back each frame
stalls bgfx on Vulkan.

## As built

- **F1** (2026-12-09). `examples/92-falling-sand-demo`: `automaton.h/.cpp` and the headless scenarios in
  `main.cpp` (`--headless-check`, the ctest `falling_sand_check`; 16 checks, ~10 s; clean under ASan). Every
  block is a working block and runs every tick, on one thread, in D7's phase order. A cell's tick: life (gases),
  then gravity or buoyancy unless it rests on something (where a fall becomes sideways speed and drag wears the
  sideways speed down), then a move along its velocity, and only for a cell at rest, the classic rules.
  Where it differs from the decisions:
  - **Sideways flow is a cell a tick** (3 m/s). The first cut moved a liquid up to `spread` cells a tick (18 m/s
    at 5 cm): a ball of water set down gently crossed the whole 3 m test world in a third of a second, faster
    than a dropped one splashed. `spread` is now how far a resting liquid *looks* for a drop (at most 8, D7's
    reach); fast sideways motion is the velocity's alone.
  - **Levelling, without pressure.** A local rule sees a drop of two cells within its reach; a gentle slope
    (one cell in more than 8) looks flat to every cell and stayed as terraces. Surface cells with an open side
    therefore wander, paying from a **restlessness budget** in the state byte's spare bits (liquids have no
    life): refilled when the cell falls or finds a drop, one wander in four charged, ~500 in all. A pool then
    levels to a voxel (2 of 1,024 columns off in the check) and **comes to rest** (~40 s here), which F2's
    sleeping needs. Pressure (Q5) would level exactly, and faster.
  - **A cell stalled behind an unswept cell falling the same way does not land on it** (`restsOn`): without it,
    falling columns would stop and lose their speed at every block seam swept in the wrong order.
  - Measured: ~1 ms a tick on one thread for worlds of 32^3-64^3 cells, every cell swept; F2's bench measures it
    properly.
- **F3, first cut** (2026-12-09). `window.cpp`: the test scene (`test_scene.h`, D9, with its spout), drawn with
  film; `sand_scene.h` builds one grid component of 2 x 1 x 2 chunks of 128^3 from the cells and writes back the
  changed blocks each frame (`editBlobTiles` + `editTileBlocks`, 512 blocks a frame). Two pieces of F2 came first,
  because the whole scene swept on one thread was 40 ms a tick (11 fps, a third of real time):
  - **Sleep (D5)**, on the dense working blocks (the tile table as the record is still F2): a block runs while it or
    a neighbour changed (material, velocity or life) in the last 6 ticks. A check runs a mixed scene with sleep on
    and off: the same hash -- a sleeping block is one that would not have changed.
  - **Phases on a pool (D7)**: the same hash on 32 threads as on one (a check). The flags a neighbour's thread may
    set are atomics; what changed is listed after the tick, in block order. `--bench` (the test scene, no window):
    17 ms a tick on one thread, 3.0 on 8, 2.5 on 16, **6.7 on 32** -- past the 14900K's performance cores every
    block runs slower -- so the pool is at most 12 threads (`automatonThreads`).
  - Measured in the window, 1600 x 900: 70-80 fps and 60 ticks a second with the spout on (~1,250 blocks awake,
    6 ms a tick, write-back 2 ms a frame); ~115 fps with it off.
  - **The user's look** (2026-12-09): "pretty good", but too messy and noisy: a falling stream has no cohesion,
    gases are very noisy, "as if the sim is too fast". The user's reading: two issues, no surface cohesion, and
    the noisy random walk of a cell that cannot go down.
- **Coherent motion** (2026-12-09), D4 and D6 revised. Every random choice had been fresh per cell per tick; now:
  - **A cell's place in its cell** (`Cell::fraction`, so a cell is 12 bytes): a velocity under a cell a tick
    moves it every so many ticks, on the same ticks for cells moving alike, not by a coin flip each tick.
  - **Cohesion** (`MaterialProps::cohesion`): a cell's velocity goes part of the way to its like neighbours'
    mean each tick (lava 192/256, oil 128, water and steam 96, fire 64, sand 48) -- streams fall as one body.
  - **Splashes** go along the cell's own sideways motion, else a smooth field (`drift`: value noise over 8-cell
    lattices changing over 16 ticks, interpolated), so neighbours splash the same way.
  - **A liquid wanders the way it last went** (`Cell::spare`) a cell a tick until that shuts, and only to stay
    touching its own liquid unless liquid above pushes it on (a film one cell thick beads up). A *glide* with
    velocity is kept for a step toward a drop; one on a flat surface only moved holes about for ever and kept
    the pool awake. A liquid out of restlessness takes no sideways speed (not even through cohesion), and a creep
    under 10/256 stops. The levelling check now ends flat to the cell (0 of 1,024 columns off) and at rest 30
    ticks later; before, it allowed 2% off.
  - **Gases** drift on the smooth field, with no kick each tick; flames sway together and tongues lick off them.
  - Cost: 4-8 ms a tick on 12 threads in the test scene (was 3); the window 130 fps.
  - **The user's look**: "motion is great"; flames sway together, with little parts licking off the main flame.
- **Lighting**: the probe grid (L) was tried here and the user found film's own indirect light much better in
  this scene; it is the default.
- **Settled surfaces** (2026-12-09). The user: a settled pool was "a noisy unsmooth surface with many holes" --
  fine for sand, not for water -- and "okay with some of the voxels going away/some appearing". As built, for every
  liquid (water, oil, lava), each against its own material:
  - **Grouping**: a resting cell with five or more of its eight sides its own liquid stays; one with two to four
    steps where it would have the most; a lone cell wanders straight on (`Cell::spare`) until a drop is in reach
    (drawn back to a patch, it left the pool a cell higher where it was poured).
  - **Lone cells evaporate** once settled (at most one side its liquid, its liquid under it).
  - **Nothing makes liquid.** Filling holes beside a settled cell (five of eight sides) grew a half-covered layer
    over the whole scene, layer on layer, set off by sand sinking ("the entire scene gets filled instantly"); even
    pinholes (seven of eight) made more than evaporation took.
  - Checks: a pool poured from above settles with every column one depth (was 100 of 1,600 off), 1.2% evaporated;
    sand poured into it, the water comes to rest again flat and never with more (2.4% less).
  - The user's look: "looks great".
- **Tools, the UI and reactions** (F4, F5; 2026-12-09). The user: "Tools to play with, reaction with materials, and
  a basic devUI or a real UI." As built:
  - **The cursor's ray** (`aim`): from the camera through the cursor (film's 60° vertical field of view), into the
    world's box, then cell by cell to the first that is not air. Every frame; no GPU readback.
  - **The tools** (`useTool`, left button held): pour fills about one air cell in six of a ball centred the brush's
    radius above the air before the hit, each frame, falling at half a cell a tick; place fills a ball at the air
    before the hit; erase empties a ball at the hit. Static materials (stone, wood, glass) are placed even with pour.
  - **Reactions**: `Reaction{material, meets, chance, becomes, leaves}`, the table indexed by material. In the
    sweep, before its life and its move, a cell with rules looks at its six sides; the first rule whose neighbour is
    there and whose hash comes up changes the neighbour (`become`: at rest, swept, its block marked) and the cell.
    Fire's side alone barely spread through oil -- a flame rises off it within a tick or two -- so oil catches from
    fire too (3/16). `MaterialProps::expiresAs`/`expiresChance`: steam leaves water one time in four (rain).
  - **The HUD** (`ui/hud.rml`): the bar (three tools, nine swatches, clicks as `UiAction`s "tool n" and "material
    n"), the status (fps, tick, blocks awake, brush, spout), the controls (K). **The dev panel** ("Falling sand",
    F1): tick figures, pause and one tick, reactions, spout and brush, the cell at the cursor, cells by material,
    film's water. The example is now under `PROJV_BUILD_UI`.
  - Glass is drawn opaque, pale and polished (glossiness 0.8, under film's water test) until film-water W4.
  - Checks: oil lit from its surface burns away (512 cells to 8 in 900 ticks); lava poured into water leaves 267
    stone and makes up to 262 steam; 864 steam cells leave 216 water; a reacting mix of everything ends the same on
    one thread, on 32 and with sleep off. 25 checks pass.
- **Burning wood** (2026-12-10). The user: "it felt great", but "the wood cannot burn because the flames go away
  before more wood ignites" -- fire is a gas, gone up off the wood in a tick or two. Now wood that catches becomes
  **burning wood**: static, glowing, alive 4-8 s, lighting the wood beside it (3/256 a tick a side), sending up
  flames into the air beside it, lighting oil, put out by water (back to wood, the water steam); at the end of its
  life mostly **ash** (a light powder: it floats on water). A static cell with a life or reactions is now swept
  (its life, its reactions; it never moves); one with neither still costs nothing. Fire lights wood half the times
  it touches it (was 1/40). On the bar as 0. Check: a 12 x 6 x 12 wooden block lit by a match at one corner burns
  through (808 cells burning at once at most), leaving 556 ash.
- **Slower fires, textured flames, rarer white water** (2026-12-10). The user: "the wood fires spread too
  quickly", "the fire needs more texture (varying colors of orange)", and "the threshold for water becoming white
  is too low". Burning wood lights a wooden side 1 tick in 256 (was 3): at most 436 cells burn at once in the check
  (was 808). `MaterialProps::shades`: fire is drawn in five colours and burning wood in four, by age
  (`Automaton::shade`: fire new from the fuel yellow-white, then orange, its tips deep red; burning wood bright
  orange dulling to embers), a step either way by position so neighbours differ; a change of shade is a visible
  change. White water from 2.25 cells a tick -- which was the wrong way: the user meant easier. Now 0.5 cells a tick (1.5 m/s).
- **Maps** (D16, 2026-12-10): basin, cascade, empty, in `maps.h`. The cascade's chutes and landings are walled eight
  high (four was splashed over) and each terrace has a back wall (water ran out under the last chute). Checks: each
  map builds; water poured on the cascade's first chute runs the switchback to the terraces (1,260 cells, there by
  tick 2,100), never more than was poured.
- **Slower fires, oxygen, spawners** (2026-12-10). The user: "make fires burn slower, and add an oxygen gas that
  greatly accelerates it", and "a spawner that spawns constantly whatever type you had selected". As built:
  - Reaction chances are in 65536ths. Burning wood lasts 10-20 s (`MaterialProps::lifeTicks`: its life counts down
    every 12 ticks, not 4) and spreads a side 1 tick in 770; oil burns at about half its old rate (a quarter went
    out halfway). A block with a living cell stays awake: a life counted down every 12 ticks outlasted sleep (6),
    and burning wood burnt forever.
  - **Oxygen**: a gas lasting 20-25 s. Fire, burning wood and lava touching it flare into it half the time a tick
    -- a flash through a cloud, and flame against more wood. Check: a closed wooden room half burnt by tick 140
    filled with oxygen, by tick 1,100 with air.
  - **The spawner** (the fourth tool): a click puts a 3^3 block (glowing, `mat::Spawner`) one cell off the surface;
    every tick it pours the material chosen then into a cell in six of the shell round it (a gas not downward, a
    powder or liquid not upward). Erasing its centre stops it; at most 32, the oldest goes; the dev panel removes
    them all. The window's, not the automaton's: a program's tool.
- **Fire's heat, fuel gas** (2026-12-10). The user: fire "still too fast. I want it to start slower, and then grow
  uncontrollable later on wood so that I have a chance to put it out with water", "a flammable gas", and
  "temperature on the fire (with brighter for hotter flames) so a cool temperature fire spreads very slowly, whereas
  a hot temperature spreads faster". As built:
  - **Heat**: fire and burning wood carry it in `Cell::spare` (`MaterialProps::carriesHeat`, 1-255); lava has a
    fixed 230. Burning wood starts at 40 (lit by a flame, 70 under it), rises a step every 12 ticks by one plus its
    burning neighbours, and falls as embers in its last fifth; a flame loses one a tick and is gone at 0.
  - **Reactions scale with it**: `Reaction::hot` is the chance at 255, reached by the square of the hotter cell's
    heat -- a cool fire crawls, a hot one races; water puts a cool fire out easily, a hot one hardly.
    `Reaction::heat` sets what a fire makes (and fans: oxygen and fuel gas make it hotter).
  - **Fire needs air**: burning wood with nothing breathable beside it (air, a gas, ash) or touching water cools
    fast and goes back to wood. Without it a young fire under poured water kept burning inside the slab, out of the
    water's reach, and grew under it.
  - **Colour by heat** (`Automaton::shade`): hotter is brighter -- deep red, orange, yellow-white; burning wood
    from dull embers to bright orange.
  - **Fuel gas**: rises, lasts 20-25 s, goes up in hot flame at a touch of fire, burning wood or lava. On the bar
    as `=`.
  - Checks: a 40 x 4 x 40 slab lit at one cell has 5 burning after 10 s, 300 by tick 2,520, ~1,950 at once at most;
    lit at 250 instead of 40, 105 caught in 10 s against 5; water poured after 5 s puts it out, no wood lost; a
    closed room of fuel gas burns away in 4 s. 35 checks pass.
- **Fire feeds on fire** (2026-12-10). The user: fire on its own "still far too strong. Wood catches too easily and
  stays burnt too easily." Burning wood now heats by one a step for each burning side and **loses one** (`heatLoss`):
  alone it cools, and under 20 goes back to wood -- a spark goes out, and a small fire can die by itself. Flames
  light wood an eighth as often when cool (256 in 65536, was 2,048; 16,384 hot, was 32,768), flames sent up by
  burning wood are 40 cooler than it, and wood lit by burning wood starts 30 cooler (was 50). Checks: a spark on
  the slab goes out with no wood lost; a 3 x 3 fire has 22 burning after 10 s, 300 by tick 3,540 (59 s), against 212
  caught lit hot; fire poured on a block's corner for 2 s burns it through (a match of 3 x 3 flames went out). 36 pass.
- **F2: the record** (2026-12-10). The user approved D17-D21 ("limits sound good", no shattering, compression if it
  fits). As built:
  - **`utils::readTileBlock(table, block, cells)`** (Q4): one 16^3 block out of a tile table without a rebuild,
    read-only, safe from many threads; a unit test against a voxel grid.
  - **Working blocks hold their cells by pointer**; a block in the record has none. Before a tick, every block a
    running block can reach (its 26 neighbours) is decoded on the workers; after it, a block asleep with no awake
    neighbour is put away. `cellsOf_` (a flat array of the blocks' cell pointers) keeps `at()` one load: through the
    block it was two, and the sweep 50% slower (18 ms a tick against 12 with the spout on).
  - **The record**: the program's tables (`setRecord`: a reader and the material of each palette slot) once a block
    has been drawn there; until then, and with no program record (headless), the automaton's own copy, a 16^3 tile
    table a block. A fresh world's blocks are its own air until drawn, so a new map never reads the last one's
    tables. The window's record is the scene's chunks (`attachRecord`, `SandScene::materialOfSlot`).
  - **Normal form**: a block whose awake count reaches 0 has its cells set to rest (velocity 0, centred, liquids'
    restlessness spent), with sleep on or off alike; a block with a living or hot cell stays a working block (D17's
    extras are not needed yet: such a block never sleeps). A block that did not run last tick has its parity bits
    refreshed before it runs (they were stale: a woken block's cells could all be skipped its first tick).
  - **A liquid pushed aside is restless again** (as a falling one): a settled pool's spent cells, lifted by sinking
    sand, regrouped no more and evaporated as lone cells (6.4% of the pool against 2.3%); now 2.5%.
  - Checks (38): a settled cone leaves no working block; a pool and a dune settle, are put away, are woken by a
    ball of sand and settle again -- the same end with the automaton's record, a program's (its own palette slots,
    shades and white water) and sleep off.
  - Measured (`--bench`, 12 threads; `SAND_SPOUT=1` pours water all the while): the basin, 573 blocks awake while
    the pool levels after the dune's slump, **39 MB working against 98 MB** before; with the spout ~1,000 awake,
    ~70 MB, 12 ms a tick, the same as before F2. Decoding and putting away cost under 0.3 ms a tick. The tick
    itself is slower than F3's 4-8 ms: the reactions and heat since, and `settle` (a liquid at rest) is 36% of it --
    a cost for later, not F2's.
- **F6: pressure** (2026-12-10). D18 as built:
  - **Bodies by block.** The first cut flooded each body cell by cell every pass: the basin's pool (400 k cells) cost
    22 ms a pass and was dropped as too big after flooding 262 k of them. Now each 16^3 block keeps a summary of
    its resting liquid (`LiquidSummary`): its pieces (6-connected, one liquid), each piece's highest free cells and
    lowest openings (at most `kPressureMoves` of each), and which piece each face cell is. Summaries are made again
    for awake blocks only, on the workers (they and their neighbours are working blocks), and kept for sleeping
    ones; a pass joins pieces across faces (union-find) from the awake blocks outward, reading blocks in the record
    without waking them. No body is too big.
  - **Level is "the top over the opening"**, not "more than a cell over": an opening is the air over a level, so
    the first rule stopped a U-tube two cells apart.
  - **A jet**: a filled opening leaves at v^2 = 2gh away from the body. Cohesion with the still water under the
    outlet takes most of it on the first tick: a 25-cell head jets about 5 cells. To judge by eye.
  - **Moving cells join nothing** (`kResting`: under 64/256 of a cell a tick): a waterfall is not a pipe.
  - Checks (42): a U-tube 40 cells wide (wider than D7's reach) levels to the cell; a reservoir whose pipe turns up
    below its level jets and fills the closed basin round it to its own level; a sealed tank under a column stays
    full and sleeps; the same hash with sleep off and on 32 threads.
  - Measured (`--bench`, `SAND_SPOUT=1`, 12 threads, one interleaved batch): 18.6 ms a tick without pressure, 20.5
    with -- a pass of ~7.5 ms every fourth tick (about 1,000 summaries: the pool under the spout is awake). The
    spike may show as a hitch; spreading the summaries over the four ticks is the fix if it does. The scene with
    the spout already misses 60 Hz without pressure (the same code measured 12 ms in an earlier batch: compare
    within a batch only). `SAND_PRESSURE=0` turns it off in the bench; the dev panel has the switch.
- **F9: compression and heavy gases** (2026-12-10). D21 as built:
  - `Cell::amount` (the cell is 14 bytes), 16 an atmosphere. In the sweep (`compress`): a cell of two atmospheres or
    more gives half its excess to each air side, as a new cell of its gas moving away; half the difference flows to a
    lower neighbour of its gas (four was a quarter: too slow to drain anything); the differences push it, and push a
    powder beside it. A compressed gas moves faster (`gasLimit`: its speed limit grows with its amount, to 8 cells a
    tick). The amount is kept to the unit (a check), but a gas's life still ends it.
  - **Compressed gas and liquid do not pass through each other** (`canEnter`): water sank through the gas, which
    bubbled up past it. **A gas presses on liquid through D18**: a liquid cell beside gas over one atmosphere is a
    top raised by the gas's head (`kHeadPerAmount`: an atmosphere is 10 m of water), so the pressure pass moves the
    water to the body's lowest opening and the gas expands into the room it leaves. A first cut pushed the liquid
    cell's velocity: moving water joins no body, and its rest cleared the push each tick -- the column never moved.
  - **Combustion** (`Reaction::expandSelf`/`expandMeets`): fuel gas and oil burn to fire of four times their amount;
    a compressed flame going out leaves **exhaust** with its amount (`MaterialProps::exhaustAs`), so a burnt chamber
    holds its pressure. A flame at one atmosphere (burning wood's) still leaves air: smoke from every flame filled
    the scene.
  - **Buoyancy per gas** (`MaterialProps::buoyancy`): fuel gas (density 2) and exhaust (3, `smothers`: not
    breathable, 10-20 s) sink and are swept bottom up with what falls; steam, fire and oxygen rise.
  - D21's per-block extras are not needed: every gas has a life, so a block with gas in it never sleeps.
  - Checks (47): a tank at 4 atm let out through a 4 x 4 hole jets (2.2 cells a tick) and is half empty in 10 s, gas
    kept to the unit; fuel gas burnt in a sealed chamber holds 3.9 times its gas until opened; exhaust poured over a
    pit puts out the fire at its bottom (320 cells burn on under air); gas at 8 atm under a column of water pushes it
    out of its pipe; the same hash with sleep off and on 32 threads.
  - Measured (one interleaved batch, F6's build against this, 12 threads): 4% more a tick, with the spout pouring
    water (19.5 to 20.3 ms) and steam (12.7 to 13.2).
- **F7: blasts** (2026-12-10). D19 as built:
  - `Automaton::blast(centre, radius, strength)`, applied in the tick's serial part (`applyBlasts`), in cell order.
    The hit falls off linearly to the edge. `MaterialProps::toughness`/`breaksTo`: stone (4) to **rubble** (a coarse
    powder, new), wood and burning wood (2) to ash, glass (1) to sand; the spawner never. Powders and liquids hit, and
    what broke, are **flung** as `Particle`s (fixed point, serial, in the order flung; at most 64 k), away from the
    centre and up, faster nearer it. The core (a third of the radius) becomes hot fire at four atmospheres, so
    compression (F9) blows the gases out; gases in the blast are pushed.
  - **Landing**: a particle flies through air and gas and is set down in the last cell it passed, or the nearest
    free one within four cells (nearest, then higher). Landing only straight up lost cells: a blast inside rock
    flings rubble a cell, onto a neighbour's spot, already taken.
  - **Gunpowder** (new powder, `blastRadius` 3, strength 6): fire, burning wood or lava touching it set it off
    (`kDetonate`, a reaction's `becomes`, from either side: a match flame rises away within a tick). Every explosive
    within a blast goes off in the same pass: a pile goes up in one tick.
  - Drawn: particles are stamped into their blocks' drawn cells (`blockMaterials`), and the blocks they were in are
    drawn again.
  - The **Blast** tool (the fifth; a click, the brush's radius, strength 8) and gunpowder on the bar (G).
  - The fuel-gas blast (Q6's open question) is not in it: a fuel-gas fire in a closed space makes pressure (F9),
    which is what a gas explosion is here.
  - Checks (50): a blast at a stone wall breaks 209 stone into 209 rubble, throws 99 of them out of the wall, and
    no cell is made or lost; a pile of 1,024 gunpowder lit at one grain is gone in the same tick; the same hash with
    sleep off and on 32 threads, a blast, water, gunpowder and wood in it.
  - Not yet judged: how a blast looks. In rock most rubble lands where it broke (boxed in); in the open it flies.
- **F8: structure falls** (2026-12-10). D20 as built (`structure.h`), the user's look: "falls are good":
  - **The drawn record stays one component; the collider is a hidden copy** (D20 said two components: the copy keeps
    F2's record and its reads as they were). A grid of the same chunks holding only static cells, the drawn palette
    (so a piece draws as the scene does), `setComponentRendered(false)`, a `StaticCollider` that splits on its
    `anchorBase` (y = 0), Tiles collision, no debris, no breaking on impact (the user).
  - The automaton marks a block where a static cell came, went or changed material (`noteStructure`, in `set`,
    `become` and landing; `takeStructureChanged`). After the ticks the copy's changed blocks are rewritten, and
    where a cell of it went the block is named to `recheckSupportIn`. Burning wood is copied as wood: fire spreading
    rewrote the collider every tick.
  - `BodyBroken` of the copy: each piece's cells are taken out of the automaton (`takeCell`) and kept beside the body
    by voxel, heat and life and all; where its chunks' voxels were is noted. An island of 8 voxels or fewer
    (`dustVoxels`) crumbles where it was, to its material's `breaksTo` (wood to ash). A body still for 0.5 s (or
    after 20 s, or the piece budget's oldest) is **baked back**: each voxel's kept cell put where its centre lies
    now (`putCell`: a loose cell there is pushed to the nearest free one; taken, the nearest free cell).
  - **The engine's island pass was the cost**: the copy's box (8.4M cells) is under the engine's 2^24, so every
    change flooded the whole collider (140 ms, four times a second with fire). New framework setting,
    `FractureLimits::wholeIslandCells` (default 2^24, no change elsewhere): the demo sets 0, searched from the change
    outward, with the whole pass's base kept (the local path's "lowest row of chunks" is a level's). Physics went
    from 6 ms a frame (140 ms hitches) to 0.04 ms, the same falls. Unit test: both settings drop the same piece.
  - The **grove** map: 49 leaning trees 1.5 m apart. `SAND_IGNITE=x,y,z` lights a patch (127,4,127: the middle tree).
  - Checks (55): a stone bridge cut at both piers and the middle falls in two, lands and is baked back, no cell
    lost; a leaning tree whose neck burns through falls against the next, is baked back and lights it (none
    burning in it before); the same hash on 1 thread and 32; in the grove, a lit tree falls into its neighbours
    and the fire spreads on.
  - Limits (D20's): a body passes through loose cells and pushes them aside when baked; while it flies it is drawn
    as the copy (burning wood as wood); what rests only on loose cells is rechecked only when structure beside it
    changes.
  - Follow-up (the user): the Terraformer's smaller worlds (a ground box under 2^24 cells) take the whole pass after
    every edit; `wholeIslandCells` would let them search from the change too.
- **F10: walking** (2026-12-10). D22 as built: `walkFrame` and `setWalking` in `window.cpp`, the crosshair and the
  walking controls in `ui/hud.rml`, `Automaton::peekMaterials` with its headless check (in the cone scenario). The
  numbers (speeds, grip, step, jump 3.6 m/s, about 66 cm) are first guesses, for the user to judge.
- **F11, first step: the size and the measure** (2026-12-10). `--world WxHxD` (`SAND_WORLD`) sets the world's size;
  the plot's maps build through a `Canvas` at the plot's place (the middle) on a floor across the world, so at
  256 x 128 x 256 nothing changes (the same hashes). Spouts are the map's (`mapSpouts`). Film's radius, the probe
  spacing (coarser until it fits), the camera and the aim's reach follow the size. The `lakes` map (`maps.h`):
  dunes, a 35 x 20 m lake (~2 M water cells), a reservoir on a plateau spilling down to it, trees, a lava pit, an oil
  cup, twelve spouts (four water, four sand, two lava, oil, steam). The bench takes `--map` and `--world`, and
  `SAND_SECONDS`, `SAND_ONLY=<material>` (one material's spouts) and `SAND_AWAKE_MAP=1` (where blocks are awake,
  from above). Measured at 1024 x 256 x 1024 on 12 threads:

  | | ms a tick | blocks awake | moves a tick |
  |---|---|---|---|
  | built | 1.9 s, 600 MB, 10,840 working blocks | | |
  | no spouts, after 15 s (the reservoir spilling) | 15 | 730 | 3,000 |
  | all twelve spouts | 140-150 | 20,000 | 73,000 |
  | water's four alone (the same with pressure off: 112) | 123 | 15,000 | 41,000 |
  | sand's four / oil / lava's two / steam | 28 / 73 / 71 / 63 | 3,200 / 5,800 / 4,900 / 3,900 | |

  Peak resident memory 3.8 GB (the first ticks: every block a builder set is working and awake). The sweep is
  nearly all of a busy tick: ~78 us a running block (1.5 s of block time a tick on 12 threads), whatever it
  holds -- 70,000 moves across 20,000 blocks is three or four a block. The awake map shows why: water falling 12 m
  from a spout sprays over areas 12 m across, and sheets of it run over the dunes, and each wet cell keeps its block
  and 26 neighbours running, blocks full of resting sand, stone and lake whose cells each look at 8 diagonals and
  up to 8 sides through `cell()` to find they cannot move. Next: a CPU profile of the sweep, then the sweep made to
  cost what moves rather than what a block holds.
- **F12, first steps: where a busy tick goes** (2026-12-10). The user: "this HAS to be real time,
  capable of doing pipes moving liquids, combustions in closed chambers pushing gas out of a hole ... a 3D
  sandbox open world game where this automata fluid system is the basis for players' mechanical creations". perf
  on the lakes bench, every spout pouring: `canEnter` 24%, `at` 17%, `settle` 14%, `share` 14%, the sweep loop 8%,
  pressure's `summarise` 8%, `update` 5%. Resting cells cost the tick: per tick 42 M cells swept (35 M of them air),
  7 M handed to `update()` (2.7 M static, 1.9 M powder, 2.3 M liquid) for 74,000 moves; each sand or water cell
  looks at 8 diagonals and up to 8 sides, and most of a look is a load of a 14-byte cell (for its material) and
  of its material's properties -- memory stalls, `at()` not inlined.
  - **Brick sleep** (built): a block's eight 8^3 bricks sleep and wake as blocks did (a change wakes its brick and
    the 26 round it; the sweep passes sleeping bricks by, in the same order). 20,000 blocks awake to 13,500,
    143 ms to 107. The same hash on 1 thread and 32 and with either record. **Not the same as sleep off in one
    check** (the settled pool woken from the record): a chain of wanders along a row in one tick (each cell
    moving into the one just left) runs on past 8 cells into a brick asleep -- sleep off follows it, brick sleep
    stops it at the brick; block sleep did too, at 16-31 cells, which that scenario did not reach. Sleep off was
    never an exact reference for chains longer than the wake margin.
  - **One scan** (built, exact: the same hashes): the rising gases are noted in the first scan and visited from
    the list, so the block is read once; inert static cells are passed by without `update()`. 107 to 104 ms.
  - The rest of a busy tick (104 ms): the phases 73 (843 ms of block time on 12 threads, ~200 ns an update),
    pressure 13, normalise 9.5, decode and put away 3.

  Proposed next, in order (each measured, each keeping determinism and the machines' rules):
  1. **Cells by field**: each working block's materials in their own 4 KB array (in L1), the rest beside it;
     neighbour reads within the block straight from it, `at()` only across blocks. Expected 1.5-2.5x on updates.
  2. **Activity by cell, not brick**: a bit a cell, set when something within its reach changed (1 cell for
     powders, 8 sideways for liquids and gases) in the last ticks or earlier in this one, replacing the parity bit
     with a per-block swept mask. Cuts the 7 M updates toward the few hundred thousand near what moves, and -- as
     a chain wakes cells ahead of it in the same tick -- makes sleep off an exact reference again.
  3. Pressure and normalise at size (summaries reused, normalise only bricks that ran).
  The user (2026-12-10): both, the layout first; brick sleep stays, and the sleep-off check is made exact again by
  activity per cell (nothing committed until it passes).
  Beyond that, if the CPU cannot hold 60 Hz with a player's machines running across an open world: the sweep on
  the GPU (a plan of its own).
- **F12, per-cell activity** (2026-12-11). A cell runs only when something it reads changed (D23: the 26 round
  it; for a liquid that last had an open side, a material change within 8 sideways and 1 up or down), or when it
  moves by itself (a velocity, a gas) or rolled dice. Due bits by row, two ticks' worth; a change marks this tick's
  too in a block whose phase is still to come, so in-tick chains follow as with every cell run. Swept is a mask by
  place (the parity bit is gone). Blocks within two of one with cells due are decoded. Exact: the mixed scene
  ends on d79b4ac61fe05e22, as the committed sweep did, and the settled pool agrees with sleep off again (57
  checks). Pressure: a summary is made again only when a cell in it or its one-cell shell changed, never for a
  block holding no liquid, and only the first kPressureMoves tops and openings are sorted. Normalise runs on
  the workers. Lakes at 1024x256x1024, every spout, 12 threads: 77 ms a tick -> **24 ms** (sweep 13 ms of 8
  phases, 0.26 M cells updated a tick instead of 7 M). Left: pressure passes still peak at ~25 ms every fourth
  tick; the wake/put-away bookkeeping over every block (~5 ms); sweep marking cost.
- **Closed** (2026-12-13). The user, after a windowed run: "it all looks good, except transparency needs work in
  general, but that's a separate thing from this one demo" -- so the windowed checks left to the user's look (F3's
  falls and splashes, F4's tools, F5, F7 and F8's look, F10's walking, F12's lakes map) are taken as passed, and
  transparency (water and glass in film) is film's, not this plan's. `--headless-check`: PASS, 57 checks.
  Not built, and not needed for the demo as it stands; the starting points if the automaton grows into the
  open-world game ([D23](#decisions), the user's goal in F12):
  - D23's scaling with the world: an active list instead of whole-world scans, `WorkingBlock`s in one array
    (still a `unique_ptr` each), `liquid_` only for blocks holding a liquid (still one a working block), maps built
    straight into the record, `Structure::fill` through the peek, `counts()` kept up instead of decoded.
  - D23's physics base past 2^24 cells (a framework option, its own commit with the physics tests): on the lakes
    map nothing under the lowest chunk row falls.
  - D23's targets not met: 60 Hz with every lakes spout pouring (24 ms a tick); pressure passes peaking at ~25 ms
    every fourth tick; ~5 ms of wake/put-away bookkeeping over every block; peak memory 3.8 GB on the first ticks.
  - F12's further steps: cells by field (each block's materials in their own array), and the sweep on the GPU
    (a plan of its own).
