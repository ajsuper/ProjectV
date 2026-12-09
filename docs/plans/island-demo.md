# Island demo: break it, gather it, build with it

Status: **delivered** (2026-11-03): I0-I7 built and checked by the user (walking and building "much better"); merged to `main`. Deferred: wind (below). Asked for: "the most advanced example yet" -- a procedurally generated
sandbox with hills, rock and trees; tools to break the world; E to collect the rubble you look at into
a hotbar beside the tools; a click to place it; a compass at the top.

Decided with the user (2026-11-02): **single player**; **a generated island**, all of it loaded;
**restir-pt**; rubble placed as **blocks of its material**; two tools, a **pickaxe** (the big one) and a
**chisel** (one voxel, dropped as rubble); **worlds saved and loaded** -- a start screen to make a new
one or pick a saved one, autosaved as you play and when you quit -- in the build folder (it shows how
such a system works; nobody's progress is at stake); **192 m at 0.125 m** (0.25 m at first: too coarse, "a giant on a mountain"); **a pixel-art look** for its
menus and HUD, not the other demos' frosted glass; the name **island demo**.

Folder `examples/97-island-demo`, target `island_demo` (a `_demo`: many features at once, a full
renderer). Everything it needs is in the engine already; what it adds is the game around them.

| Needs | From |
|---|---|
| a world made at startup | its own generator (the terrain generator's is example-local, and streams; this one does not) |
| breaking | `runtime::fracture` on the island's grid, which has a `StaticCollider` with `splits` |
| rubble | `BodyBroken`'s pieces (`Piece` bodies) and cheap debris (`projv::Debris`) |
| aiming | `runtime::castRay` (hit point, normal, material slot) |
| placing | `runtime::editVoxels` with add ops, in the island's own palette |
| looks | restir-pt (`examples/shared/restir_pt.h`), as Voxel Mayhem |
| HUD | the user layer (`ui/user.h`): hotbar, compass, crosshair, prompt; the shared menu |
| saving | the engine's compose save and `.data` files for the island; a small JSON for the rest |

## Decisions

**D1. One program, one island, generated at startup.** A seed (`--seed n`, shown in the menu) makes a
deterministic island from a **3D density field** -- rolling hills and rounded mountains under a radial
falloff into the sea, plus a strong, warped, vertically squashed 3D noise (shelves, overhangs) and
carved tunnels and chambers (arches where they cut a slope, caves where they do not). The user asked for
it whimsical and "somewhat over the top", round and soft: no ruled lines, no strata, no cell noise.
Generated on worker threads into **one Grid component** (one lattice-aligned world is one grid), cell
by cell, before the first frame; a loading line in the window while it runs. *Why:* the user chose a
fixed island; everything loaded means breaking, rubble and placing never meet an unloaded cell.

**D2. Size: 192 m across at 0.125 m voxels**: 1536 x 1536 voxels, 56 m tall, in grid cells of 64^3
(24 x 7 x 24). *Why:* at 0.25 m the player was seven voxels tall and the world read as giant-sized; the
user asked for twice as fine. It still generates in about 2.5 s (the density sampled on a 0.5 m lattice
and interpolated, a cheap fine noise added per voxel near the surface) and saves as about 190 MB.

**D3. Trees are part of the island**, generated in place, each different from the seed: broadleaf trees
(6-9 lumpy leaf clusters in a wide dome, each on a branch; some blossom, some autumn, some with fruit),
pines (tiered drooping skirts), bushes (some with berries). Forests close overhead in their hearts; a
crown's underside keeps 2.7 m clear, since leaves are ground. Wood and leaves break as wood and leaves; cut a
trunk and the crown, unsupported, falls (`splits`; the ground is the anchor). *Why:* the same grid,
the same break and support rules as the ground -- no second kind of thing.

**D4. Materials: seven, each with a physics material** (`physics_materials.json` beside the program):
grass, dirt, sand, stone, wood, leaves, mushroom -- strength, density, fracture pattern each (stone shatters,
wood splinters, dirt and sand crumble, leaves crumble easily). The island's palette has a few shades
of each, every shade naming its material's physics. *Why:* breaking needs a strength; counting
rubble needs a material per voxel.

**D5. You walk it in first person**: a physics character (the engine's `CharacterController`), W/A/S/D,
Space to jump, the mouse to look; Esc for the shared menu.

**D6. Two tools, in the hotbar's first slots:**

| Slot | Tool | Does |
|---|---|---|
| 1 | **Pickaxe** | the general, large destroyer: a big `fracture` strike where you aim (about a 0.75 m bite, more in soft ground, less in stone), its shards thrown out of the face |
| 2 | **Chisel** | the small one: knocks out exactly the voxel you aim at, which drops as a one-voxel piece of rubble (the user's choice) |

1-9 and the wheel pick a slot; the left mouse uses it (held: again, at the tool's rate). *Why:* the
user's two -- one to clear ground fast, one to shape exactly. The chisel's voxel is removed by
`editVoxels` and dropped as a piece of rubble of its material, so it is gathered like any other.

**D7. Rubble is whatever a break throws off, and E toggles collecting it.** (Was: E takes what you look
at -- swing, E, swing was a chore, the user found.) With collecting on, rubble that has landed (a third of
a second old) within 2.5 m of you or 1.5 m of where you look comes in by itself; off, looking at rubble
within 5 m says what is there ("E: collect 4.0 grass, 3.2 dirt"). A pickaxe strike keeps only 30% of
its shards as rubble (the rest go as dust: far too much rubble, the user found), each kept one counting
for the ones that went, so what you gather is what you broke on average; the chisel's one voxel counts
once. Rubble is found as body pieces from `overlapSphere`, cheap debris from a pass over `Debris` (it is
in no query). Each piece's voxels are counted by their palette entry's **material** and added to the
inventory; the pieces are destroyed (with a short pull toward you first, so it reads). Pieces too
big to carry (over 512 voxels) are not rubble. *Why:* "piles of rubble" are the pieces; counting
voxels keeps it honest -- what you gather is what you broke.

**D8. The inventory is voxels of a material, and a block costs 64** (eight at 0.25 m; a 0.5 m block is
4 x 4 x 4 voxels at 0.125 m). Gathered material appears in
the hotbar after the tools, a slot per material, with its count in blocks. Selecting one and clicking
places a **0.5 m block** (4 x 4 x 4 voxels) of it against the face you aim at, snapped to the island's
lattice, into the island grid itself (`editVoxels`, the material's own palette entry), so a placed
block is ground like any other: walk on it, break it, gather it again. Not inside yourself, not
floating free (it must touch something). *Why:* the user chose blocks of the material; editing the
island keeps one world.

**D12. Grass and flowers are a second component with no collider** (`plants`, `plants.data` beside
`island.data`): blades, flowers, reeds, small mushrooms, pebbles and shells, hanging vines, glowing
mushrooms in caves. Drawn, never collided with. *Why:* the engine has no non-colliding physics material,
and blades in the island's grid would trip the walker and the tools. *Cost:* breaking the ground leaves
its plants floating; I1 clears the plants over what a strike removes. The ground's props -- boulders,
fallen logs, stumps, driftwood, giant mushrooms (climbable) -- are in the island grid.

**D13. Life is looks only** (`critters.h`): butterflies and bees over the flower fields, leaves falling
from trees near the player, rabbits hopping in the meadows, gulls circling, clouds and dandelion fluff on
the wind. Each is a few voxels in a component of its own, moved through its entity's Transform (the
engine has no particles). Not physics, not saved. *Why:* the user found the island "empty and unalive".

**D14. The tools are seen and felt** (`fx.h`): the tool in hand is drawn at the right of the view, pixel
art in voxels (a 16 x 16 picture two voxels thick, chunky like a game's tool), and swung when used -- a
strike lands partway through the swing, on what is aimed at then. Each strike throws off little voxels
(4 cm) in the colours of what was hit, which fly, fall and shrink away in 0.3-0.4 s. Looks only. *Why:*
the user asked for a pickaxe that swings and for "more whimsy".

**Wind (deferred, 2026-11-02).** Leaves swaying in the wind was considered and put off by the user. The
design, for when it comes back: each tree's leaves as swaying components with no collision until the tree
is first struck, then baked into the island at rest (stationary, breakable, falling with a felled crown);
per cluster, with branch gaps between them, only near the player (restir-pt is at about 30 fps).

**D9. The HUD is documents, in a pixel-art style of its own** (`ui/` beside it; not the shared
frosted look -- the user asked for pixel art): a pixel font (an OFL one, added at I5), hard edges, no
rounded corners or blur, two-tone bevelled borders, a small palette, tool and material icons as
pixel-art images drawn crisp at whole multiples. The documents: the hotbar along the
bottom (tools, then materials with counts; the selected one marked), the compass along the top, the
crosshair, the gather prompt, the shared Esc menu. The compass is a strip of ticks and N/E/S/W that
slides with the yaw -- the program binds the visible marks and their offsets. *Why:* the UI work
just landed for this.

**D10. A self-test: `ISLAND_SELFTEST=1`** generates the island (fixed seed), walks to a rock, breaks it
with the pickaxe, chisels a voxel, gathers, places three blocks, saves, loads the save again, and
checks: the island generated, the breaks made rubble, the gather counted it by material, the blocks
are in the grid, the inventory went down by 24 voxels, and the loaded world has the same voxels,
inventory and position. Windowed, like Voxel Mayhem's. *Why:* `_demo`s check themselves.

**D11. Worlds are saved, and loaded from a start screen.** Each run opens on a start screen (a
document over the sea and sky): **New world** (a name, and a seed -- random unless typed) or a list
of the saved worlds, each with its name, seed and when it was last played; click one to load it.
A world is a folder in `worlds/` beside the program, in the build folder (`build/examples/island_demo/
worlds/`, never staged over, gone with the build folder: the user's choice):

```text
worlds/<name>/
  compose.json, *.data     the island grid: the engine's own scene format, so the scene previewer and
                           editor open it too
  world.json               the seed, the player's position and look, the inventory, the time played
```

**Autosave** every minute (was two: bgfx's Vulkan timer query crashes now and then on the user's driver,
and a crash saves nothing), and on **Save and quit** (the Esc menu) and on closing the window. The voxels
are written only when they changed since the last save, and then whole -- a `.data` is one file, so "only
the edited cells" (as first planned) is not to be had -- copied out of the scene on the main thread and
written on a worker thread, to a temporary file renamed over the old; quitting waits for it. Rubble lying about is not saved: it is what you have
not gathered yet, and cheap debris expires anyway. **A program plays one world.** Choosing a world on the start screen ~~restarts the program straight into
it~~ (`--world <folder>`; the window closes and opens again): swapping a world into the running program --
the GPU's copy of the scene destroyed and made again under a renderer that held the old one -- crashed
the driver a few seconds in, twice; and the engine's systems (physics, the bridge) cannot be uninstalled,
so a second world could not be entered cleanly anyway. *Revised 2026-12-09:* the world is entered in
place. The scene gpu module (`graphics/scene_gpu.h`) replaces the GPU data in two phases, so the old and
the new are never resident together, and the renderers start their histories over
([application-lifecycle.md](application-lifecycle.md), M4). The Esc menu's **Save and exit to main menu**
goes back to the start screen: the world saved, `runtime::closeWorld` (entities, voxels, bodies, the GPU data),
the gameplay's resources and handler taken away; physics, the bridge and fracture stay installed for the next
world. `ISLAND_ROUNDTRIP=a,b,...` plays that loop by itself. *Why:* the user asked for it; the engine's format
means a saved island is an ordinary scene.



## Loading and building, reviewed (2026-11-03)

Asked for: look at the gameplay and at loading into a game, and add a **Scrap Mechanic-style drag** to place
a line, plane or volume of blocks -- very simple. What was found, on the laptop (16 cores, Radeon 860M):

| | Now | |
|---|---|---|
| A new world | generated in **16.9 s** before the first frame: the window is blank and frozen, no word of what is happening | D1 planned "a loading line in the window"; it was never built. The 2.5 s in D2 was the desktop |
| Choosing a world | the window closes and opens again (D11's relaunch), then freezes for the load | the relaunch stays (it is what keeps the driver up) |
| A saved world | about **3 s** frozen; most of it `createTexturesForScene`, whose textures are made at their largest (about 3.2 GB) whatever the scene -- and twice under `--world`: an empty set at startup, then the world's | |
| Placing | one 0.5 m block a click (four a second, held), **no preview** of where it goes; 64 voxels a block even where most of its cell was already ground | I3 left the preview for later |

**D15. A loading screen.** From the first frame, a board like the menus' (D9) says what is happening --
"Making the island" with how much of it is done (the generator's column jobs, of 576), then "Loading" --
while the generation and the disk read run on a worker thread and the window keeps drawing. The relaunch's
new program opens straight onto it. *Why:* 17 s of a frozen window reads as a crash.

**D16. The GPU's copy stays as it is, for now** (revised on measuring: the empty copy made at startup takes
12 ms, not half the load). Entering a saved world is 3.1 s, **2.7 s of it `createTexturesForScene`** packing
and uploading the island on the main thread. Making that faster is the engine's work (`graphics/`), not
this demo's; the loading screen says "Preparing the world" before it holds the frame.

**D20. The eye eases over the voxels' steps** (the user: walking "a little rough", "I can tell I am walking
on voxel terrain"). The character controller climbs and drops the 12.5 cm voxels whole; the camera followed
the feet exactly, so each step jolted the view. On the ground the eye's height now eases towards the feet's
(14/s, never more than 0.35 m behind); in the air it follows exactly. The same steps will shake **wheels on
sloped voxel ground** (a car): that needs smoother collision -- the physics' to decide, a question for its
own plan, not this demo.

**D17. Drag to place** (Scrap Mechanic's): with a material in hand, **press** on a face: that cell is one
corner of a box. **While held**, the other corner is the cell you aim at now -- against a face, or, aiming
at nothing within reach, at the anchor's distance along your view, so a box can rise into the air. **Release**
places the whole box; a click without a drag is one block, as now. **Right click** while dragging cancels.
A box is at most 16 blocks (8 m) a side.

**D18. The box is shown before it is placed**: brackets of small voxels at its eight corners, gold when you
can afford it, red when you cannot; the HUD reads `4 x 3 x 1  12 blocks  (stone 31)`. *Why:* a volume
placed blind is a volume placed wrong.

**D19. A box costs the voxels it fills** (64 for a block in open air, fewer where its cell was partly
ground), checked before anything is placed: not enough, and it is refused (red). Cells you stand in are left
out of it; plants in it are cleared; it is one edit. *Why:* a 64-voxel price for a cell that was mostly
ground already overcharged, and with boxes against slopes that is most of them.

## Milestones

| | What | Proven by |
|---|---|---|
| **I0** | The island: generator, materials, grid, restir-pt; walking it; plants and life | the user's walk (done, 2026-11-02); seeds give different islands |
| **I1** | Tools and breaking: the pickaxe, the chisel; trees fall | breaking by hand (done, 2026-11-02); the self-test's break |
| **I2** | Rubble and gathering; the inventory; the tools seen and swung | gathering by hand (done, 2026-11-02); the self-test's counts |
| **I3** | Placing blocks | building by hand (done, 2026-11-02); the self-test's placing |
| **I4** | Saving and loading: the start screen, autosave, save and quit | a world built in, quit, loaded back as it was (done, 2026-11-02); the self-test's reload |
| **I5** | The HUD: hotbar, compass, prompt, menu; the look | the user's check (done, 2026-11-03) |
| **I6** | The loading screen (D15, D16); the eye eased over steps (D20) | a new world shows its progress and the window keeps drawing (built 2026-11-03); walking (the user's: done, 2026-11-03) |
| **I7** | Drag to place, its preview and its price (D17-D19) | the self-test places a 3 x 1 x 1 box through the drag's path and checks its cells and that it cost what it filled (built 2026-11-03); building by hand (the user's: done, 2026-11-03) |

## Open questions

None. Answered 2026-11-02: 192 m (at 0.25 m, then 0.125 m: D2); the name; saves in the build folder; the chisel's voxel is
rubble; the menus and HUD pixel art.

## As built

**I0** (2026-11-02, branch `island-demo`). `examples/97-island-demo/`:

| File | What |
|---|---|
| `island.h` | The generator (D1-D4, D12): seed in, world folder out (`worlds/island-<seed>/`: `compose.json`, `island.data`, `plants.data`). Column-major jobs (24 x 24, all seven cells high), the density on a 0.5 m lattice; materials from depth under the surface and its normal, every threshold wavering with noise; rock bumped a voxel or two; regions (rocky, forest, meadow); trees, boulders and props stamped from global lists. Seed 42: about 1130 ground cells, 200 trees, 80 boulders, 130 props, in about 2.5 s |
| `critters.h` | The life (D13) |
| `main.cpp` | Generates the folder if missing, then loads it; physics with tile collision, cheap debris (512 voxels: the same size of piece as 64 at 0.25 m), impact fracture; the island a `StaticCollider` with `splits` and `anchorBase` (the plants are not spawned: no collider); a first-person walker spawned clear of crowns, facing its most open view; restir-pt. `--seed n`, `ISLAND_CAPTURE`, `ISLAND_VIEW=overview`, `ISLAND_LOOK="x,y,z,tx,ty,tz"` |
| `physics_materials.json` | grass, dirt, sand, stone, mushroom, wood, leaves, water |

**I1** (2026-11-02). `tools.h`: the pickaxe is `runtime::fracture` by energy (35 kJ: a 0.75 m bite in
dirt, 0.62 m in wood, 0.52 m in stone; 0.25 m shards pushed out of the face, every 0.4 s held); the chisel
a strike by reach of 0.55 voxels at the struck voxel's centre (a reach under half a voxel breaks nothing;
under one, only that voxel), to a shard of one voxel. 1/2 and the wheel pick, the left button uses.
Plants over a break are cleared (D12): round each strike, every plant voxel whose column neither stands
on the island nor hangs from it, and over every voxel a break took as a piece, its columns -- a break's
cheap debris lists no voxels (`BodyBroken::debris`), so the strike point is where to look. A placeholder
HUD (crosshair, tool) until I5. `ISLAND_SELFTEST=1` checks the pickaxe (shards, plants cleared), the
chisel (exactly one voxel) and a felled tree; `ISLAND_DEBUG_BREAKS=1` logs every break.

For a cut tree to fall alone, trees are kept apart in the generator: the physics joins voxels through
faces, edges and corners, so touching crowns held each other up, and a crown brushing a slope was held by
the ground. Where crowns overlap a voxel is the first tree's (in list order), a tree leaves a voxel's gap
wherever it would touch another (all 26 neighbours), and leaves never touch the ground. About 0.7 s more
generation.

restir-pt runs at about 30 fps on the island (the user's machine): playable; optimising it is the
renderer's work, not this demo's.

**I2** (2026-11-02). `gather.h`: collecting (D7) and the inventory (D8; by physics material, in blocks
of 64 voxels); rubble is debris and body pieces of up to 4096 voxels, counted once per piece by palette
physics material, pulled to you for 0.3 s and then gone (a body piece's component deleted: pieces keep
the island's link policy). `tools.h`: the 30% rubble share, swings (the strike lands 0.16 s in), bursts.
`fx.h`: D14. The HUD placeholder shows the inventory, the collect state and the prompt. The self-test
gathers a pickaxe strike's rubble and checks it comes to about what was broken (seed 42: 406 of 422
voxels). `ISLAND_PITCH`, `ISLAND_SWING_FRAME` are for captures.

**I3** (2026-11-02). `build.h`: the hotbar is nine slots (1 pickaxe, 2 chisel, 3-9 the materials in
`gather::MATERIALS` order; the wheel cycles). A material in hand places a 0.5 m block on a 0.5 m grid in
the cell just outside the aimed face (`runtime::editVoxels` into the island, each voxel one of the
material's palette shades), only into empty voxels, never inside the walker, never on anything but the
island; it costs 64 voxels and clears the plants in its cell. The block in hand is drawn (`fx.h`). The
self-test places three blocks and checks the cells are full and 192 voxels were spent. No placement
preview yet.

**I4** (2026-11-02). `saving.h`: `world.json` (name, seed, the player's feet and look, the inventory,
collecting, time played, last played), the world list, folder names from world names, and the voxel
writer (one save in flight, a worker thread, temporary files renamed). `main.cpp`: the start screen
(`ui/start.rml`) and the Esc menu (`ui/pause.rml`), placeholders until I5; a `Session` (which world,
saving on or off -- off for captures); the restart into a chosen world; autosave, Save and quit, a save on
closing. The self-test plays a fresh world (`worlds/selftest-<seed>/`, hidden from the start screen), saves
it, and reads the save back: `world.json` has the inventory and the player's place, and the island loaded
from disk has the same voxels, cell for cell. `ISLAND_START_CAPTURE` and `ISLAND_START_PICK` are for
captures and for testing the restart.

**I5** (2026-11-03). The HUD and both menus are pixel art (D9), sharing `ui/pixel.rcss` (not the shared
frosted sheet: `SHARED_UI` is no longer staged). The engine gained two small mechanisms for it
(`ui/user.h`): `setDpRatio` -- the program keeps it a whole number, about one per 450 back-buffer pixels
of height, so 1dp is one art pixel and every border, icon and glyph lands on whole screen pixels -- and
images named `*.pixel.<ext>` sampled nearest.

| File | What |
|---|---|
| `ui/fonts/PixelifySans.ttf` | Pixelify Sans (SIL OFL, `LICENSE-PixelifySans.txt`), a variable font: RmlUi loads its weights. Text at 10dp, titles 20dp and 30dp |
| `ui/pixel.rcss` | The look: a frame is an outline round a two-tone bevel; buttons light on hover and sink when pressed; sunk text fields. A palette of nine colours, listed at its top |
| `ui/hud.rml` | Model `island`: the compass (a strip, a dp a degree, 60 either side; N red; the heading under a caret), the crosshair (gold on something in reach), the prompt under it, the hotbar (nine slots, icon and count in blocks, the one in hand gold and raised, empty materials dim), what is in hand over it for 1.6 s after it is picked, and collecting at its right |
| `ui/start.rml`, `ui/pause.rml` | The start screen -- a wooden board in a beam frame, iron corners, vines hanging down it (the user's ask: no blue, plain wording: Saved worlds, New world, Create world) -- and the Esc menu; their models and actions as I4 |
| `icons.h` | The icons, made at startup into `icons/` beside the program as 16 x 16 `.pixel.tga`: the tools from the held tools' own pictures (`fx::PICKAXE_ART`, `CHISEL_ART`, their inks now a table), the materials as small blocks in the island's shades (grass over dirt, planks, cracked stone, spotted mushroom...); the start screen's board, 208 x 264 |

Compass north is -z. The self-test is unchanged and passes.

Later (2026-11-03): restir-pt's preset (`docs/plans/restir-pt-performance.md`, D6): `settings.json` beside the
program, timed on the first play when it has none, the Esc menu's **Graphics** button, `--graphics`.

Later still (2026-11-03): the Esc menu and the graphics panel are wooden boards with vines, as the start
screen (the user's ask). `icons.h` draws a board at any size (`BOARDS`: one per menu, the side vines keeping
to their edges); the wood look is `.board` in `ui/pixel.rcss`, shared by the three. The HUD followed: the compass is a plank (`hud-compass`, 125 x 16), the hotbar a
board (`hud-hotbar`, 246 x 32: a thin frame, its vine along the top only) with nine slots sunk into the wood,
the one in hand framed in gold; the prompt and collecting are oak chips, collecting moss green when on.

Notes for I5 on:

- A world folder is made only when missing: after a generator change, delete `worlds/` (or the old
  island loads).
- Runs that capture often die on exit (a segfault or FPE in bgfx's Vulkan present, in the NVIDIA
  driver), after the capture is written: pre-existing, not this program's.
- An `island-42` world made before a generator change loads the old island (and spawned the walker inside it,
  a black capture, on 2026-11-03): delete it.
- Working agreements: plans first; one commit per milestone; stage explicit paths; ask the user to look
  at anything visual; the HUD is pixel art (D9).

**I6** (2026-11-03). `ui/loading.rml` (model `loading`: title, world, the bar's fill, detail), on the
menu's board. `beginWorld` starts a `Loader` thread -- `island::generate` with its cell counter, then
`loadComposeFromDisk` -- and `loadingSystem` shows its stage each frame, then, once "Preparing the world"
has been drawn, `finishWorld` takes the scene in (`takeIsland`) and does the rest on the main thread. Quitting
mid-load waits for the thread. Captures, `ISLAND_MENU` and `ISLAND_SWING_FRAME` count frames from when play
began (`Session::playFrame`), as a load now takes frames. The log says where the time went (`island: entered
in ...`). On the laptop: a new world 19.0 s (17.1 making it, 4 CPU-minutes over 15 threads), a saved one 3.1 s
(2.7 the GPU's copy). The eye: `camera` (D20).

**I7** (2026-11-03). `build.h`: `Box` (two cell corners) and `boxOf` (16 cells a side at most); `fillFor`
works out a box's voxels and plants, leaving out cells you stand in; `fillOf` caches it by box, material and
what you have, so a drag works it out only when the box changes; `placeBox` checks the price and makes one
edit, charging the voxels filled (`place` is a one-cell box). `update` is the drag: press on a face (only
the island's) anchors, held grows the box to the aimed cell or the anchor's distance along the view, release
places it, the right button -- or the cursor leaving the game, so opening the menu never places -- drops
it; without a drag it shows the cell a click would fill. The preview: 2 x 24 arms of five 3 cm voxels in a
glowing palette, gold and red sets, laid along the box's edges at its corners (`showPreview`, moved only when
the box changes). The HUD's `building` chip says the size and price while dragging, red when it cannot be
placed. The self-test's box against the slope at the start filled 82 voxels of 192 and cost 82.
`ISLAND_SLOT=n` puts slot n in hand for captures.

**Film, and the island on an 8 GB card** (2026-11-29). The island draws with the gallery's film by default,
frame generation on (`docs/plans/frame-generation.md`); restir-pt is the Graphics menu's other renderer
(`Drawing`, which keeps each renderer once built; `--renderer film|restir-pt` for one run). The menu shows
the chosen renderer's settings: film's frame generation, shadows, bloom, shafts, depth of field, motion blur
and grain. `settings.json` keeps the renderer and film's settings beside restir-pt's preset, which is timed
only while restir-pt draws. Captures and the self-test never generate frames.

The island had never run on the RTX 3070 (8 GB; it was built on a laptop whose iGPU has ~16 GB): entering a
world stalled a frame for five seconds and lost the device, with any renderer. The data textures were sized
from free VRAM -- 3.2 GB for the start screen's empty scene, 3.2 GB again for the world -- and bgfx frees a
texture frames after its destroy, so entering a world held both. A first build (`createTexturesForScene`)
now takes four times what the scene holds (at least 256 MB) and grows into the whole budget only when an
upload no longer fits (`kFirstBuildHeadroom`, gpu_interface.cpp): the island's world 1.0 GB, the start screen
0.3 GB, peak use 3.1 GB of 8 with the desktop. The growth path, forced (no headroom), passes Voxel Mayhem's
self-test; the island's self-test passes on the 3070.

**Leaf light** (2026-11-29). Film's foliage light (film-renderer.md D14) on the island: leaves, needles and vines
have transmission 0.5, flowers 0.35, grass blades and reeds 0.15 (`island::transmissionOf`, written in a new
world's palette and patched into a saved one on load). The Graphics menu's Leaf light turns it off and on
(`settings.json`: `film.leafLight`). `ISLAND_VIEW=backlit` stands on a crown's far side from the sun.

