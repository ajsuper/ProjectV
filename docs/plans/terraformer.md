# Terraformer: huge edits in real time

Status: **approved** (2026-12-06), with the answers to its three questions folded in: **512 m at 5 cm**
(D1), **soil and sand slump** through a settle pass in the demo while rock falls through physics (D19), and
**a fresh seed each run**, scripts the way to repeat a session; saving is out of scope (D20). **T1, T2 and
T2b built** and headless-checked (the world; Raise, Lower and the settle through D10's pipeline); their look, feel and
frame time wait for a GPU run. Asked for: "A god's-eye view of a landscape at
10 cm voxels over ~a km. Huge brushes raise mountains, cut canyons and rivers, flatten plateaus. Each
stroke is millions of voxels in real time, with film's light and shadow updating and physics collapsing
anything undercut. A scripted sequence mode records it as GIFs." It is a showcase (docs, social media)
that is also playable by hand.

Folder `examples/99-terraformer-demo`, target `terraformer_demo` (a `_demo`: many features at once, a
full renderer), drawn with film ([`examples/shared/film.h`](../../examples/shared/film.h)).

```text
 brush (mouse or script)
   │  stroke ticks, 20 Hz, stamped on fixed steps
   ▼
 workers: per 16^3 block, new voxels = f(old voxels, heightmap, brush)    pure, deterministic
   │  new tile tables, one per touched 128^3 chunk; the voxels that went
   ▼
 main thread: install (replaceChunkTiles) ──▶ physics: shapes rebuilt, support from what went ──▶ collapse
   │                                                                                     (BodyBroken)
   ▼
 flushSceneUpdates: touched blobs re-prepped and uploaded ──▶ film: sun per pixel, GI history cut
```

| Needs | From | Engine change? |
|---|---|---|
| a 512 m world at 5 cm, made at startup | its own generator, `utils::TileTableBuilder` on worker threads, as the island | no |
| voxels changed by brushes | `utils::applyTileEdits` on copies built off the main thread, installed with `replaceChunkTiles` | no (E4 if whole-blob uploads limit) |
| soil and sand slumping to rest | a settle pass in the demo, through the brushes' pipeline (D19) | no |
| collapse of what is undercut | `StaticCollider::splits` + `anchorBase`, `localSupport` | **yes (E1)**: support seeds for voxels installed directly |
| falling rock that shatters | `breaksOnImpact`, `installImpactFracture`, cheap debris | no |
| light that follows the edits | film's own GI and DI (per pixel), sun shadows per pixel | no |
| far land drawn coarse, still editable | `setBlobRenderLOD` (GPU-only coarsening; the CPU keeps level 0) | no |
| water | voxels of film's water material in a second grid with no collider ([river](river.md) D3) | no |
| recording | frame-stepped capture, as `EXPLOSION_RECORD` ([explosion demo](../../examples/85-explosion-demo/)) | no |
| HUD | the user layer (`ui/user.h`), a brush ring of voxels | no |

## Decisions

### Scale and budgets

**D1. 512 m x 512 m x 160 m at 5 cm**: 10240 x 3200 x 10240 voxels, in a grid of **128^3 cells**
(6.4 m; 80 x 25 x 80 = 160,000 cells, about 15-25k holding a surface). The ground sits at 20-40 m, the
mountains rise to about 140 m, y = 0 is bedrock. *Why:* the user's answer to Q1: the same voxel count as
"10 cm over a km" (so the same memory and the same budgets, D3), at half the size, so a voxel is half as
wide. The proposal said the overview would then show voxels; it does not by itself: framing the whole world
from 450 m, a pixel at 2560 wide covers ~0.2 m, four voxels, as 1 km framed from 900 m did. What 5 cm buys
is a pixel a voxel at a view about 130 m across -- the working view of a 30 m brush -- and the low flight
showing 5 cm blocks; terrain features are half the metres. 160 m holds a range above a valley with room
to dig. 128^3 rather than the ultra-res demo's 1024^3 because an
edit's cost follows the chunk it lands in, three times over: `applyTileEdits` rebuilds the chunk's texel
array, the upload sends the whole blob again, and the support pass keeps a mark byte per cell of every
chunk its flood decodes (2 MB at 128^3, 16 MB at 256^3, 1 GB at 1024^3). The cost of more cells is the
scene tables `flushSceneUpdates` rebuilds whole (a cell map of 160k entries) and the physics compound
(D14): measured in T1 and T3; 256^3 is the fallback.

**D2. Everything resident at level 0; no streaming, no disk.** The CPU holds every chunk at full detail;
the GPU draws far chunks coarser through `setBlobRenderLOD` by distance from the camera (full detail to
100 m, level 1 (0.2 m) to 300 m, level 2 (0.8 m) past it, with a margin so they do not flicker).
*Why:* a god's-eye camera sees the whole world at once, so there is no "far" to unload; and the loader
drops edits to blocks loaded coarse ([scene-optimization](scene-optimization.md) D5), which a brush 75 m
across would meet constantly. GPU-only coarsening keeps every block editable: an edited coarse-drawn blob
is prepared again at its level. From 200 m up at 2560 wide a pixel covers about 0.15 m, so level 1 is not
seen.

**D3. Budgets, estimated now and measured in T1** (`projv_voxel_report`, F1's pool stats):

| | Estimate | How |
|---|---|---|
| Surface voxels | ~1.3 x 10^8 | 0.26 km^2 x 1.3 for slopes, at 0.0025 m^2 a voxel |
| GPU voxel pool | 0.6-1.0 GB | ~12M partial bricks (16 B a leaf, up to 64 B of colour where strata or skin meet), buried colour sealed (D15 of scene-optimization) |
| CPU tile tables | 1-2 GB | the same plus buried colour (not sealed on the CPU) |
| Heightmap (D9) | 210 MB | top solid voxel per column, `uint16_t`, 10240^2 |
| Uplift map (D8) | 26 MB | `float` per 0.2 m, 2560^2 |
| Undo (D12) | 2 GB cap | the touched chunks' old tables, shared copy-on-write |
| Voxel budget | `--vram-gb 3` (default) | on the 8 GB RTX 3070; film's targets and the desktop take the rest; #32's bound applies |

Film's budget is [16.6 ms at 2560x1440](film-island-60fps.md) (the island, 12.5 cm, 16.1 ms now). A 512 m
view at 5 cm crosses more voxels per metre than the island's: the target is 60 fps at 1920x1080 and 30+ at 2560x1440 while
stroking, film's frame generation as the switch for more. Recording (D17) is frame-stepped, so the GIFs'
quality does not depend on the frame rate.

### The world

**D4. A generator of its own, a heightfield with 3D strata** (`world.h`): the landscape is a 2D height
function (a broad valley with a river and a lake, rolling foothills, one mountain ridge on a side, from the
seed: warped fBm plus ridged noise; heights as D1), so the start already shows what the brushes do. Each column is filled
from y = 0 to its height; the material of a voxel is its **skin** near the top (by depth and slope) or the
**strata** below. Made on worker threads, a 16^3 block at a time through `TileTableBuilder`, solid blocks
added whole (`addSolid`) and only the surface band per voxel: target under 10 s on this machine's 32
threads, behind a loading line (island D15). A fresh seed each run (from the clock, printed), `--seed n` or a script's
`seed` line to repeat one (D20). *Why:* the island's density is 3D and soft (no
strata, by that user request) and the ultra-res generator is millimetre-scale; both are example-local
anyway (an example's code stays in it). A heightfield is fast to fill and is what the 2.5D brushes (D7)
edit; cuts and collapses add the 3D. The canyonlands biome's stepped strata ([biome-canyonlands](biome-canyonlands.md))
are the model for the look.

**D5. Materials: strata that read in a cut.**

| Material | Where | Physics (`physics_materials.json`) |
|---|---|---|
| grass | the top voxel, slopes under ~35 deg | crumbles; weak |
| soil | 0.2-1 m under grass, thinner on slopes | crumbles; weak; slumps (D19) |
| sand | beside water, river and lake beds | crumbles; weakest; slumps (D19) |
| scree | at the foot of steep faces | crumbles; slumps (D19) |
| sandstone (2-3 shades), shale, limestone | the strata: bands 1-6 m thick, gently tilted and warped, by height | sandstone and limestone strong (they cap and overhang), shale weak (it undercuts) |
| granite | the mountain core, below the strata | strongest |
| bedrock | y < 1 m | anchor (`PhysicsMaterial::anchor`), no strength: never breaks |
| water | second grid (D11) | none |

The strata are a function of `y - uplift(x, z)` (D8), so raised ground carries bent strata. *Why:* a cut
through stripes of colour is what makes a 500 m edit read at a glance; strong over weak is what makes
overhangs, and overhangs are what collapse.

### Brushes

**D6. The brushes.** Radius 2.5-75 m (wheel), strength (Shift+wheel), falloff hardness; left button
applies, right button the inverse where there is one.

| Brush | Kind | Does | Shape |
|---|---|---|---|
| **Raise** | 2.5D | lifts the ground, bending the strata up (D8) | disc, smoothstep falloff |
| **Lower** | 2.5D | wears the top away: the strata below are exposed | disc, smoothstep falloff |
| **Smooth** | 2.5D | moves each column toward a blur of its neighbours (Gaussian over the radius), soft ground then left to D19's settle | disc |
| **Flatten / Plateau** | 2.5D | toward the height under the press; Plateau keeps a steep rim with a scree apron | disc; rim width a setting |
| **Mountain** | 2.5D | stamps a ridged-noise peak (seeded per stamp) scaled to the radius, raised as Raise does | stamp, eased in over ~2 s |
| **Canyon** | 3D | cuts along the stroke: a stepped profile, each stratum set back by its hardness, so weak layers undercut strong ones | swept profile, depth and width settings |
| **River** | 3D | a U channel along the stroke, descending, filled with water to a level (D11) | swept profile |
| **Excavate** | 3D | a sphere carved where the cursor rests on a face: the undercutting tool | sphere |

*Why:* the user's list (raise/lower, smooth, flatten, channel, canyon, plateau, mountain), plus Excavate,
because 2.5D brushes never undercut and the collapse is half the show. The scene editor's Smooth is a voxel
majority filter ([60-scene-editor](../../examples/60-scene-editor/), [brush_system](brush_system.md)): right
at a few voxels, wrong at 25 m, where smoothing is a question about heights.

**D7. A 2.5D brush is a height change per column; a 3D brush is a solid it removes.** Every 2.5D brush
works out a new height `h'(x, z)` from the heightmap (D9) and the brush; a column then gains or loses
`|h' - h|` voxels at its top. Added voxels take the skin (the old top's grass becomes soil under it) and
the strata at `y - uplift`; removed voxels go, and what is exposed stays what it is (rock in a cut, no
grass growing back). A 3D brush is a signed distance (sphere, swept profile) whose inside is cleared, with
the profile's setback read from the strata at each voxel. *Why:* the work is then the volume changed, not
the volume under the brush: a column-shifting raise would rewrite every stratum boundary under a 75 m
disc (hundreds of millions of voxels a tick).

**D8. Raise keeps an uplift map.** `uplift(x, z)`, floats at 0.2 m, adds what Raise and Mountain lift a
column by, and the strata of new voxels are read at `y - uplift`. Old ground keeps its flat strata, and the
old surface stays as a buried line of soil (a paleosol). *Why:* a raised range cut by a canyon shows its
strata arched over it -- the picture worth posting -- for the price of a 2D map, not a moved column.

**D9. A heightmap at voxel resolution, kept current.** The top solid voxel of each column (`uint16_t`),
from the generator, updated by every install and by every break (the columns of a piece's voxels, from
`BodyBroken`). Overhangs are below the top and not in it; 3D brushes read the voxels. *Why:* 2.5D brushes,
the brush ring (D16) and the camera's ground clamp need heights for a million columns a tick.

**D10. A stroke is ticks of tile edits, built on workers, installed on the main thread.**

1. The stroke ticks at **20 Hz**, on the fixed step: each tick's brush amount is the time since the last
   applied tick times the rate, so a slow tick makes a bigger step, never a slower stroke.
2. Workers take the touched chunks (one job per chunk, chunks in voxel order): a shared copy of its table
   (`shareBlobTiles`), the brush per 16^3 block it touches, the changed voxels as `TileEdit`s,
   `applyTileEdits` on a copy, and the list of voxels that went.
3. The main thread installs each chunk (`replaceChunkTiles`), updates the heightmap, and tells physics
   what went (E1).
4. **Back-pressure:** a chunk whose last edit has not reached the GPU yet (its blob still dirty) waits for
   the next tick, and so does the tick if any of its chunks do.

The rate the brushes are tuned to: **2-3 million voxels a second** sustained (100-150k a tick), and a stroke
of a few seconds is millions. Raise at radius 30 m and 1 m/s is about 9M/s (the
smoothstep disc averages ~0.4 of its peak); the default strength sits under
the measured limit, which T2 finds and the HUD shows. *Why:* a brush is a pure function of the voxels it
reads, so workers can build it, a recording replays it (D17), and an undo can restore it. `editVoxels`
(main thread, a `PendingVoxelOp` per voxel through `updateScene`) is the route that needs no engine change,
and the T2 baseline; 100k+ voxels a tick on the main thread is not expected to fit, which is why E1 is
planned.

**D11. Water is a second grid with no collider**, on the same lattice: voxels of film's water material
([river](river.md) D3, `filmIsWaterMaterial`), still, its surface moved by film's waves (drift along the
river). The generator fills the river and lake; River fills its channel to a level that falls along the
stroke; Lower or a cut beside water does not make it flow (it stays where it was, or is cleared with the
ground under it). *Why:* the engine has no material that does not collide (#21): water in the terrain's grid
would hold rock up and stop falling pieces. The island's plants did the same (island-demo D12).

**D12. Undo is per stroke: the touched chunks' old tables.** A stroke keeps a reference to each chunk's
table as it was before its first tick (`shareBlobTiles`: copy-on-write, so nothing is copied until the
stroke writes), plus its heightmap and uplift rectangles. Ctrl+Z puts them back with `replaceChunkTiles`;
Ctrl+Shift+Z redoes. At most 32 strokes or 2 GB. What fell in a collapse: pieces still moving are deleted,
rubble already baked in (D13) is in the old tables anyway. *Why:* the old tables are the exact voxels, at
the cost of only what changed chunks hold; this is not world rollback (the physics plan's D9): nothing is
rewound, the voxels are replaced and physics sees an edit.

### Physics

**D13. The terrain is one `StaticCollider` with `splits` and `anchorBase`, Tiles collision.** Removing
voxels runs the support pass from what went (`localSupport`: the world is far over `MAX_ISLAND_CELLS`), and
what is cut off -- an overhang a canyon undercut, a cave roof Excavate thinned -- falls as a body
(`BodyBroken`), with `breaksOnImpact`, shattering where it lands (`installImpactFracture`). Small pieces are
cheap debris (up to 512 voxels, as the island). A piece that has slept for 3 s **bakes back** into the
terrain: its voxels written into the grid at their rounded positions (an install like a brush's), the body
deleted. *Why:* the support pass and fracture exist and are deterministic; baking keeps the body count
bounded and lets the next brush cut through the rubble.

Limits, kept as they are: a flood reaching more than `localSupportVoxels` (2^21 voxels, about 260 m^3 at
5 cm) counts as held, so the largest single fall is a block about 6.4 m across -- the rest stays up, by design. At most 300
live pieces: past it the oldest bake early. Edges and corners join a static collider's voxels (#23): a
slab touching the wall by a corner stays up.

**D14. Re-supporting a huge collider is measured before it is fixed.** Three costs, each a T3 number:

| Cost | Why it may hurt | If it does |
|---|---|---|
| the support flood from 100k+ removed voxels a tick | a seed on a mountain flank floods down to bedrock voxel by voxel, decoding chunks with a mark byte per cell | E2: a flood that crosses full tiles whole, marks per block |
| the voxel body's compound | `StaticCompoundShape` over 15-25k chunk parts, rebuilt when any part changes | E3: rebuild only changed parts (a mutable compound, or the world as several bodies) |
| shape rebuilds | one per touched chunk; Tiles reads the table in place | none expected |

### Rendering

**D15. Film with its own GI and DI, not the probe grid.** At 5 cm film's per-pixel indirect light reaches
metres, which is what it was made for (the island, 12.5 cm); the probe grid was for millimetre voxels, and
a 512 m box at a spacing fine enough for a valley (2 m: 5.2M probes) is past its atlas (2.1M), and its
clipmap (probe-lighting M5) is not built. The sun's shadow is per pixel, so a raised mountain shades the
valley the frame it is installed; GI history is cut where the light changed ([restir-gi-confidence](restir-gi-confidence.md)).
*Why:* the light follows edits with nothing to tell it. The risk is smear at a moving edit front: T2 looks.

**D16. The camera: a god's-eye orbit and a low flight.** Orbit by default: right drag turns, wheel zooms
(15-750 m), middle drag or W/A/S/D pans the target over the ground, the target clamped to the heightmap.
**F** toggles a free flight (as the ultra-res demo's: W/A/S/D, R/F, Shift, Ctrl, the mouse), for the low
pass along a fresh canyon. **The brush ring**: a ring where the brush meets the ground, voxels in a small
component of their own (no collider), their size scaled with the camera's distance so it reads from 750 m;
gold, red for the inverse. The HUD (the user layer): the brush bar (1-8 picks), radius, strength,
voxels a second, and a line while an undo or a collapse is under way. *Why:* the island's preview brackets
are the same idea; a screen overlay would not follow the ground.

### Recording

**D17. A script of strokes and camera moves; recorded frame-stepped.** `TERRA_SCRIPT=scripts/canyon.tfs`
plays a script: a line per event, at a time in seconds.

```text
# time  what      arguments
0.0     seed      7
0.0     sun       azimuth=120 elevation=22
0.0     orbit     target=256,30,256 distance=450 yaw=30 pitch=-35
1.0     stroke    raise radius=40 strength=3 path=210,305;300,320;350,350 seconds=3
4.5     orbit     yaw=75 distance=300 seconds=4 ease=inout
5.0     stroke    canyon width=20 depth=30 path=190,250;260,280;350,260 seconds=5
11.0    fly       path=150,45,240;260,35,280;360,42,260 look=ahead seconds=6
18.0    end
```

`TERRA_RECORD=fps` makes every frame exactly 1/fps of simulated time, however long it takes (as
`EXPLOSION_RECORD`, `MAYHEM_RECORD`, the ultra-res demo's `ULTRA_RECORD`): the stroke ticks on fixed steps,
each frame waits until its tick's chunks are installed and uploaded (uploads unthrottled), and saves
`<TERRA_CAPTURE>_00000.tga` at `TERRA_SIZE` (1920x1080 default). A GIF or video is an `ffmpeg` line in the
README, as the explosion demo's. `TERRA_SCRIPT_OUT=file` writes what you do by hand as a script, so a good
take can be recorded again at quality. Three scripts ship (`scripts/`): a canyon through raised strata, a
mountain range thrown up, a river cut across the valley. Scripts are also how a session is repeated (D20): the `seed` line and the strokes give the same
world. *Why:* GIFs that can be made again; brushes as pure
functions on fixed steps and deterministic physics make the voxels the same each run (the images within
film's noise).

**D18. Self-checks.** `--headless-check` (no window): generates seed 7, plays a built-in script (a raise, a
lower, a cut beside soil, an excavate under a sandstone cap, an undo), and checks the voxel hash after each
stroke against a second run, that the settle moved soil and left no loose column over its angle (D19), that
the excavate made a `BodyBroken` with pieces, and that the undo gave back the exact hash.
`TERRA_SELFTEST=1` plays the same windowed, with film. `--bench` prints generation time, voxels a second per
brush, and the step's stages (workers, settle, install, support, upload). *Why:* `_demo`s check themselves; the hash
is what makes "repeatable" a check, not a hope.

### Settling and sessions

**D19. Soil, sand and scree slump to a resting angle through a settle pass in the demo, not physics.**
After each tick's install, the columns it changed and their neighbours are *active*. A settle tick (on the
same 20 Hz fixed step, after the brush) relaxes them on the heightmap: a column whose top voxel is loose
(grass, soil, sand, scree) and stands more than the resting slope above a neighbour -- about 34 deg, 2
voxels over 3 columns, read along the four axes -- gives its top voxel to that neighbour's top. Flows are
worked out from a snapshot and then applied (Jacobi, not in scan order), each column giving at most one
voxel a tick and only as deep as its loose layer goes (rock is never moved), so the result does not depend
on the order columns are visited. Columns that moved, and their neighbours, are active next tick; a column
that did not is dropped. The moved voxels are tile edits through D10's pipeline (workers, install,
back-pressure); a moved voxel keeps its material, except grass buried under another voxel becomes soil.
The work per tick is capped (default 200k columns, the rest stay active for the next tick), and the HUD's
rate counts it. Rock -- the strata, granite, anything undercut in 3D -- falls through physics (D13), and soil
cut in 3D (an overhang of soil) falls there too: the settle pass is 2.5D and sees only the heightmap. *Why:*
the user's answer to Q2. A cut through soil that stood vertical would read as wrong at a glance, and a
2.5D relaxation is cheap (a few reads per active column), deterministic (fixed steps, snapshot flows), and
reuses the brushes' path; physics bodies for every grain-sized slide would be thousands of bodies a stroke.
*Revised by D28:* Jacobi flows stacked on shared receivers and could walk back and forth; the givers now take
turns by parity and a receiver takes only what keeps it under its giver.

**D20. A fresh seed each run; scripts repeat a session; no saving.** Each run starts from a new seed (the
clock's), printed on the HUD and the log; `--seed n` or a script's `seed` line repeats it, and
`TERRA_SCRIPT_OUT` (D17) writes a session by hand as a script. **Out of scope:** saving and loading a
sculpted world (the compose format, as the island). *Why:* the user's answer to Q3. Brushes and the settle
are pure functions on fixed steps, and physics is deterministic, so seed plus script is the session; a
saved world would be gigabytes of tile tables (D3) for what a few lines repeat.

### Added after the first GPU run

**D21. The top material reaches down to its 16-voxel block's floor.** Far cells are drawn 16 voxels to one
(D2's levels: 4 voxels to one past 100 m, 16 past 300 m), and a coarse voxel takes the material of the first
solid voxel in Z order, its lowest corner (`downsampleTileTable`). With grass one brick (4 voxels) deep, three
in four coarse surface voxels showed what lay a brick or more under the grass -- soil or rock in 80 cm contour
bands across every gentle slope of the first overview. So the top material (grass, or soil on 0.45-0.6 slopes;
sand) fills every brick row from the bottom of the 16-voxel block that holds the brick column's lowest top, and
the soil rows count down from there: 0-3 extra brick rows, 30 cm on average. The 4-to-1 level is exact either
way (a brick is one material). *Why not dither or blend:* a dither changes which rows are grass but not that
the lowest one wins, and a blend needs the engine's downsample to know about surfaces. *Cost:* a pit dug in a
meadow shows grass walls down to at most 60 cm before the soil; Deep cells now start 48 voxels under the
lowest top (was 32).

### Tools (T2b, from the first session by hand)

The user, after a session at seed 7: "Ring is very impressive. But we need better editing tools. Add a bar at
the bottom where I can select different tools. I want to be able to draw a mountain easily. Maybe a sphere
add/remove tool." These come before physics (T3); D6's other brushes stay in T4.

**D22. A tool bar at the bottom: six slots, keys 1-6, a click selects.** Raise, Lower, Flatten, Mountain,
Sphere add, Sphere remove; each slot a drawn glyph (32 px, `ui/icons/`), its name and its key, the current one
raised and gold. It is the HUD's RmlUi document (the user layer), so a click on it is the UI's and never reaches
the land (`Input::maskMouse`). The radius, strength and rate readout stays at the bottom left; Sphere add's
material (M cycles: granite, limestone, sandstone, soil, sand) shows there. *Why:* the island's hotbar is pixel
art in wood; this demo's HUD is frosted panels, so the bar is its own in that style, the same idea.

**D23. Flatten pulls each column toward the height under the press.** The height at the cursor when the button
goes down is the target for the whole press; each tick a column moves toward it by the brush's rate times its
falloff (the 1/256 residual as Raise), never past it. Inverse: none (the right button flattens too). *Why:* the
cheap, useful one of D6's list -- terraces, roads, building pads -- through the 2.5D path as it is.

**D24. Mountain: a peak grows while the button is held, a ridge where it is dragged.** Each tick adds, at every
column of the disc, `rate x seconds x (1 - d)^2 x ridges`, d the distance from the cursor over the radius, and
`ridges = 0.45 + 0.85 x ridged(x, z)`, three octaves of ridged noise at a wavelength of a third of the radius,
in world coordinates, seeded per press. *Why this profile:* `(1 - d)^2` is steepest at the summit (a slope of
2H/R there) and flattens to nothing at the rim, the concave profile of real ranges -- a steep upper cone
easing into broad foothills -- where a smoothstep bump is convex and reads as a blister. Added rather than
stamped, holding still grows one peak, and dragging sums the profile along the path into a ridge line, with no
path bookkeeping. The noise in world coordinates is continuous under a drag, so the ridges run on across it.
The material rule needs nothing new: faces over 0.6 come out as rock (the strata), the foothills as grass. A
50 m radius held 10 s at 3 m/s is a 30 m peak, rock in its upper third. No uplift map yet (D8 is T4).
*Revised by D29:* the summit of `(1 - d)^2` is a cusp, and held it sharpened into a spike; the profile is now
round at the crown.

**D25. Sphere add and remove: true 3D, at the cursor, capped at 6 m.** A ball of the chosen material is added
(empty voxels inside it become that material) or carved (solid voxels inside it go, never under the 1 m of
bedrock), centred where the cursor meets the ground, every tick while held -- so a drag sweeps a tube. On a
cliff the cursor meets the face partway up, so a carve there leaves the rock over it standing: an overhang. The
right button is the other one. Each column's height becomes its top solid voxel again (D9's meaning; a carve
that reaches a column's top reads down through the voxels to the next solid one). Water: a ball added into
water clears it; a carve under the water level, open to the sky, fills with water to the level, as Lower. *Why
the cap:* the work is the ball's volume, read voxel by voxel; a 6 m ball is 7 M voxels read and up to half of
them changed, a few tenths of a second on the workers -- a 75 m one would be 14 billion. The HUD shows the
radius as capped.

**D26. Overhangs and floating pieces stay as they are until T3.** The settle (D19) reads tops: a loose top
slides only if what it leaves rests on something (the voxel under the run it gives is solid), so a soil
overhang, or a soil lip over a carve, stays put rather than turning the heightmap to nonsense. Lower over a
cave reads the new top from the voxels, as D25. Rock and soil hanging in the air are left hanging; at T3 the
terrain collider's support pass finds what is unsupported and drops it (D13, D19's "soil cut in 3D falls
there too"). *Why:* the settle is 2.5D by design (cheap, deterministic); physics is where 3D support belongs,
and it is next. *Revised by D28:* a loose lip that slides off whole (every voxel of it over air going at once)
opens the column, whose top is then read down through the hollow; a thicker lip keeps its last voxels.

**D27. Strong brushes, and a tick that never does more than a budget.** The user, after the tool bar: "I want
the brushes to be much stronger." Defaults and ceilings now:

| | Was | Now |
|---|---|---|
| Raise, Lower, Flatten rate | 1 m/s (Shift+wheel 0.05-10) | **5 m/s** (Shift+wheel 0.25-20) |
| Mountain | the rate at its peak | **2x the rate** (10 m/s by default: a 3 s hold is a 20-40 m peak) |
| Sphere radius cap | 6 m | **20 m** |

So that no tick stalls, each does at most a budget, and the rest of the work waits for later ticks: a 2.5D
brush's step is cut so it moves at most **16 M voxels** (estimated as half the disc's columns times the step at
the centre; the brush then grows slower than its rate at r75, not in bigger, slower ticks), and a sphere reads at
most **16 M voxels** a tick -- its cells nearest the centre first, those done at this stamp remembered, so a held
press finishes the ball over as many ticks as it takes (the HUD says how many cells are left). *Revised after
the session on 363b576* (big balls came out as cubes: each tick's stamp moved -- the cursor climbs onto the ball
it adds -- so the result was the union of many part-done balls, each its nearest whole cells): a stamp is
**finished before another starts**, held or not (the next ticks do its cells with no brush, and the settle waits
for it, so nothing slides into cells it has yet to do), and the demo **stamps where the press went down**,
moving the centre only when the cursor has crossed half the radius over the ground: a drag lays whole balls. Both are functions of the requests, so a session still replays. *Why these
numbers:* `--bench` (512 m, 32 threads) puts such a tick at 66-104 ms of job on the workers, off the main
thread: Raise r75 at 5 or 20 m/s 90-104 ms a tick (~10 M voxels, 95-109 M voxels/s), a 20 m sphere held 18
ticks to finish (66-67 ms a tick, worst 96), dragged 77-85 ms (worst 132); autostroke at the old 1 m/s ran
7 ms frames with nothing held back, so the main thread has the room and the GPU's uploads are the open cost
([known-latent-issues](known-latent-issues.md) #35).
*Revised again after 30ff1f3* (the user: big balls "appear as cubes first, then slowly turn into spheres";
the demo is meant to impress at editing, so no slow paths and no placeholders): **a sphere is one tick's job,
whole.** No per-tick voxel budget, no pending stamp, no cells left over: `sphere()` lists the 16³ blocks the
ball meets in every cell it reaches and edits them as dense grids (`utils::editTileBlocks`), a cell per worker,
the heights and water after. A 20 m ball (138 M voxels in its cells' bounds, 552 cells) is 20-30 ms of job in
`--bench`; on the GPU it is drawn at its final shape ~90 ms after its tick started (D30). The 2.5D brushes keep
their 16 M-voxel step: that bounds a tick's job, it never shows a part-done shape.

### After the session on 363b576

**D28. The settle provably ends: givers by parity, a receiver stays under its giver.** The user: the settle
"falls behind and never converges", the count walking back and forth. Jacobi flows (D19) let several givers
pile onto one receiver past their own heights and a column give and receive in the same tick, which raises the
terrain's energy as easily as it lowers it. The rule now:

- **Givers by parity.** A settle pass's givers are the active columns with `(x + z) % 2` equal to the pass's
  parity, which alternates; the others stay active for the next pass. A move goes 1 column (a cliff, a drop of
  2 or more) or 3 (the 2-in-3 slope) along an axis -- an odd distance, so a receiver always has the other
  parity: no column gives and receives in one pass.
- **A receiver stays two under its giver.** Per receiver, its givers in column order; each giver's voxels are
  taken top first and land only while the receiver, after the voxel lands, is still under the giver after it
  left (`receiver + 2 <= giver` before each voxel). The rest stay with the giver.
- **Why it ends.** A voxel moving from a column of height G to one of height R <= G - 2 changes the sum of
  squared heights by `2(R - G + 1) <= -2`. With no brush, that sum is a non-negative integer falling by 2 per
  moved voxel, so moves run out; a pass with no move drops every column it looked at, and the waiting parity
  goes the pass after, so the active set empties. Only columns that changed wake their neighbours (three
  along each axis); the active set is a bitmap, so it never holds a column twice.
- **The brush goes first.** With a brush held a tick's settle looks at 250k columns at most (1 M without),
  one pass. With no brush, and every active column in the tick's snapshots, a tick runs up to **8 passes**:
  each reaches at most six columns past the last, inside the snapshots' cell of margin.
- **Bigger steps.** A cliff gives up to half its drop at once (was a quarter); the receiver rule trims it.
- **A loose lip sliding off whole opens its column** (D26, revised): the column's top is read down through
  the hollow under it. Otherwise a one-voxel sheet of soil was left hanging over a cave, a top over its angle
  the settle could never move.

*Why:* the user's request (move only past the threshold, re-queue only changed columns' neighbours, dedupe, an
order that cannot ping-pong, the brush first); parity plus the receiver rule is the smallest change to D19 with
a proof, and it keeps the moves deterministic. The count of active columns is not monotonic -- moved columns
wake neighbours -- but the energy is, and the headless check asserts it tick by tick.

**D29. Mountain: a round crown, ridges away from it, growth that slows as the flanks steepen.** The user:
"mountain peaks are too sharp". Each tick adds, at every column of the disc,

    rate x seconds x taper x (1 - d^2)^2 x (1 + (ridges - 1) x smoothstep(0.15, 0.6, d))

- **`(1 - d^2)^2`** has zero slope at the centre: the crown is round, and it stays round however long it is held
  (the growth is the same shape every tick, so the shape only scales: within 0.1r of the summit it drops 2%).
  Its steepest slope is 1.54 H/R, at d = 0.58, easing to zero at the rim.
- **Ridges** (D24's noise, unchanged) fade in from 0.15r to 0.6r: the flanks are ridged, the crown is not.
- **Taper.** The mean slope down and away from the centre over the ring 0.3r-0.8r, from the heights (8-voxel
  central differences, sampled on a 48-column grid), scales the whole step: full below 0.9, none past 1.3
  (52 deg). One factor for the whole disc keeps the shape; a per-column taper would stop the flanks and let the
  summit run on into a spike. Measured outward and averaged round the ring, a hillside's own tilt cancels, so a
  mountain grows on a slope as on flat ground. A mountain held still tops out near 0.9r high (on flat ground):
  11 m at r12, 45 m at r50, 69 m at r75 -- wider is taller.

*Why:* zero slope at the summit is what reads as a massif rather than a needle, and a peak that cannot grow
past its flanks' angle cannot become a spike. Checked headless: the summit's drop within 0.1r is 5% at most.

### After the session on 30ff1f3

**D30. An edit is on the GPU in its final shape a few frames after its tick: uploads stage at most 24 MB a
flush, headers in runs.** The user saw uploads trickle in (a flush every ~17 frames, 2-4.5 MB each, held back
by the demo's caps) and a ball refine over seconds. The caps hid an engine cost: past bgfx's 32 MB per-frame
staging buffer every texture update allocates a Vulkan buffer of its own, and the engine sent one update per
chunk header ([known-latent-issues](known-latent-issues.md) #35, root cause there). Now:

- The engine coalesces a row's consecutive header slots into one update and stages at most 24 MB of blobs a
  flush, so a flush never leaves the scratch buffer.
- The demo's caps that only hid the cost are gone: no 2 MB-a-frame first load (`TERRA_FIRST_UPLOAD_MB`), and
  `TERRA_UPLOAD_MB` defaults to 24 (was 16). Back-pressure stays: the sculptor does not run ahead of the GPU by
  more than its queue (it is what keeps a held brush from piling up work, not a throttle on what is shown).
- A sphere is whole in one tick (D27, revised again); its cells install together, so the frame that shows any of
  it shows all of it.
- The demo measures it: each brush tick is timed from its start to the frame after the flush that leaves none of
  its chunks' blobs dirty ("edits: ... on the GPU X ms after they started" in the per-second line);
  `TERRA_AUTOEDIT=sphere|carve|mountain` applies the largest of each at the view's centre and logs every tick.

*Why:* the user asked for the root cause, then no slow paths and no placeholders; 24 MB leaves the frame's other
updates (headers, the cell map, small tables) room under bgfx's 32 MB.

### After the session on a07b08d

**D31. A tick's latency is measured part by part, and the parts that were waiting or redoing work are gone.** The
user: "much better, but still somewhat slow", unable to tell the tick rate from each edit's time. Each brush tick
now logs (`TERRA_LATENCY=1`, and `TERRA_AUTOEDIT`) the time from *wanted* (the press, or the last tick installed
with the button still down) to the frame that shows it being handed to bgfx, in parts: the tick clock, back-pressure,
a settle tick running, prepare, the job (the edit -- heights, copies, voxels, tops, water -- and the settle), the
wait for the poll, install, the flushes, and the submit. What that found, and what changed:

| Part | Found | Now |
|---|---|---|
| Tick clock | ~28 ms a tick for a small brush (its 20 ms jobs waited for the 50 ms step) | **T** turns it off, and off is the default: the next tick starts once the last is installed (`TERRA_TICK=20` starts with it on) |
| Back-pressure | 15-44 ms a tick: a tick's cells are dirty from their install until that frame's flush, so the next tick always waited a frame | It waits only for blobs the *last flush* could not take (`leftDirty`); the next tick starts the frame after its predecessor's flush, which then has the cores to itself (run together, frames went from 11 to 20 ms for no gain) |
| Poll | up to a frame: a job done mid-frame waited for the next frame's controls | Also polled just before the flush, so it goes up that frame |
| Sphere edit | 25 ms of 29 (bench) in dense 16³ blocks, most wholly inside the ball | Blocks wholly inside are filled or cleared whole (`utils::editTileBlocks` with `TileBlockOp`): 16 ms add, 6 ms carve |
| Mountain heights | three octaves of ridged noise per column per tick | The ridge factor is kept over the disc while the press, centre and radius stay (bit-identical): A 9 -> 3 ms (bench) |
| Mountain voxels | one `TileEdit` a voxel | Ground edits as dense blocks: 20 -> 13 ms (bench) |
| Serial loops | three loops over every column of the disc on one thread (4 M at r50) | On the workers |
| The settle | 3-5 ms of a 60-70 ms job | Kept in the tick: a tick of its own measured no faster |

*Why the settle stays:* the coordinator asked whether it could follow the edit instead of sharing its job; measured, it
is under a tenth of the job, and a settle tick between brush ticks made the held mountain slower (158 ms a tick against 141, and 23 ticks in 3 s against 28).

*Not cut, measured:* the CPU's own clock. The governor here is `powersave` (intel_pstate, `balance_performance`);
cores idle for the 20-60 ms between ticks drop their clock, and the same job then runs about 2.5x slower than the
bench's back-to-back ticks (the bench with 50 ms gaps: 80 ms a mountain tick against 40). Workers that poll between
jobs (as Intel's OpenMP does by default) brought the bench back to 47 ms, but in the demo frames went from 11 to
18-30 ms: they took the cores the main and render threads need. Not done; a program can not set the governor.

### After the session on b2871bd

The user's hand session (`TERRA_LATENCY=1`): Sphere remove 119 ms a tick on average and 547 at worst, mostly the
settle's ticks of 55-60 ms while soil slid into a carved hole; a dragged mountain 141 ms a tick, 40-49 of it the
heights, because the ridges' noise was kept only while the centre stood still.

**D32. What slides runs on down to where it rests, in one move; and the brush goes before a settle tick.** The
settle moved a voxel one column a pass (D28), so the soil round a 20 m carve took 669 ticks (33 s at 20 Hz, 64 s of
jobs) to come down a 20 m wall, moving 133 M voxels a column at a time for 1 M that changed place. Now:

- **An avalanche.** A giver's path runs down the steepest way (D19's steps: a cliff to the next column, or the 2-in-3
  slope to the column three on) while a voxel sitting on the next column would still be over the angle, up to
  `AVALANCHE_REACH` (120) columns and inside the tick's snapshots. C walks it on the heights as the pass found them
  (in parallel); D, in giver order, walks each voxel's last steps again on the heights as the pass leaves them and
  lands it on the last column of the path that gives nothing this pass. It lands two or more under where it left,
  so D28's proof holds (each voxel lowers the sum of squared heights by 2 at least); no column gives and receives in
  one pass. A giver outside the snapshots waits, still active, for the next tick.
- **The brush first.** A settle tick the program starts (not a recording's) ends after the pass it is in when a
  brush is waiting (`Sculptor::yieldSoon`), so a press never waits for eight passes.

| A 20 m carve on a meadow (`--bench-case carve`, 512 m, seed 7) | Before | Now |
|---|---|---|
| Ticks to rest | 669 (33 s at 20 Hz) | 19 (0.9 s) |
| Voxels moved (net change 1.0 M) | 133.5 M | 2.3 M |
| Jobs in all | 64 s | 1.9 s |
| A settle tick, mean / worst | 94 / 916 ms | 96 / 217 ms (8 passes; ~20 ms a pass) |
| Dragged, 60 ticks, then to rest (`--bench-case drag`) | 33.5 ms a tick, worst 97; 598 ticks to rest | 27.8, worst 71; 12 ticks |

The headless check's cases: the deep cut rests in 5 ticks (was 62), the lower into the cave in 36 (775).

**D33. The mountain's ridges are kept per column for the press.** Three octaves of ridged noise depend only on the
column, the press's seed and the wavelength: kept in 64^2 tiles for the press (64 MB at most), made on the workers
only where the disc reaches new ground. Bit-identical to computing them afresh (the headless check drags one both
ways). `--bench-case mountain-drag` (r50, a metre a tick): the heights 8.9 -> 3.8 ms a tick; on the GPU
(`TERRA_AUTOEDIT=mountain-drag`) 7-8 ms (34 on the press's first tick, the whole disc new), against 40-49.

Measured on the GPU (`TERRA_VIEW=working`, seed 7, 1600 x 900), a tick from wanted to the frame submitted:

| Edit | The session on b2871bd (by hand) | Now (`TERRA_AUTOEDIT`) |
|---|---|---|
| Sphere remove r20, dragged 4 m/s for 3 s | 119 ms mean, 547 worst | 58-64 ms mean, 73 worst; the settle after it: 7 ticks, then at rest 1.5 s after the release |
| Mountain r50, dragged 4 m/s for 3 s | 141 ms mean (heights 40-49) | 103-127 ms mean, 157 worst (heights 7-8; the rest the flush of ~260 blobs, 15-37 ms, and the job's voxels) |

### T3: physics

**D34. Physics is a key (P), off by default; off costs nothing.** The physics world and its systems are installed
at startup, empty: no collider, no body, so a step is nothing and a change of the ground looks at no body. P (or
`TERRA_PHYSICS=1`) turns it on without a freeze: the ground blobs' content bounds are worked out on the workers
(6 ms at 512 m), then every blob's tile shape is made through `PhysicsWorld::voxelShape` with the key the body's
build will ask for, 4 ms a frame (65 ms over 17 frames), the readout counting ("building the collider n%"); then
the collider is added and the next step makes the body (41 ms, one frame) -- against 210 ms in one frame cold.
Off again: every piece is baked where it lies, then the collider goes.

**D35. Where support is looked at again: the ceiling of a carve.** The sculptor installs whole cells
(`replaceChunkTiles`), so the island pass hears of nothing removed (E1). Seeding it with what went is out of the
question (a 20 m carve is 130 M voxels; each seed's flood dives to the anchor). A carving ball (Sphere remove,
Excavate, Sphere add's right button) names, every other column, the voxel just over the ball where the ground stood
higher before the carve -- the underside of whatever was over the hole -- to `runtime::recheckSupport` after its
install. A bowl from the open surface names none; a carve into a slope names its uphill lip, which it did undercut.
*Limit:* something held only at its side, with none of it over the cut, is not asked about and stays. *Later:*
the carve's box is named instead (`recheckSupportIn`, support-detection.md S2), and that falls too.

**D36. Excavate is Sphere remove where the cursor meets a voxel face.** A ray marched through the voxels (half-voxel
steps under the heightmap, longer over it) rather than the heightmap, so it reaches a cliff's face under its cap.
Tool 7.

**D13, as built.** Changed from the decision above, each for a measured reason:

- **The lowest row of cells holds it up (`anchorBase`), not bedrock.** The bottom metre's bedrock is in the Deep
  placeholder cells, which are granite: no anchor voxel exists, and every flood spread along the bottom to its 2 M
  budget (600 ms a step).
- **The ground does not break where things land on it; what falls does.** With `breaksOnImpact` on the ground, a
  cap's landing struck the ground into 200k-voxel support passes (400 ms steps). The ground's pieces get
  `breaksOnImpact` in the `BodyBroken` handler.
- **Debris up to 32^3 voxels (1.6 m), not 512.** The island's 512 are 8 m^3 at 25 cm, a fist at 5 cm: a cap's
  landing made 228 bodies whose solver steps took 60 ms each, for seconds. Now 1 body and ~180 debris; debris lives
  600 s (it is baked long before).
- **Baked when still, not asleep.** A pile's pieces keep each other awake at a few cm/s, and every bake changes the
  ground under them, which wakes what it touches: asleep alone, a pile never baked. A body under 5 cm/s and
  0.2 rad/s for 3 s is baked; debris when it rests, or 10 s after it was made (still rolling down a long slope).
- **What physics cut from a cell a tick then installs is cut again.** A tick's job reads the cells as they were
  when it started and installs them whole; a piece cut while it ran would come back. The cut voxels are kept and
  removed again after each install, and the heightmap's tops lowered to the voxels (D9); the settle looks at the
  columns round them.

Measured (`--bench-case physics`, 512 m, seed 7, 32 threads):

| | |
|---|---|
| Turning on | bounds 6 ms (workers), shapes 65 ms over 17 frames, the body's step 41 ms; 56,166 parts |
| An idle step | 0.0 ms |
| The step after a 20 m carve (596 cells, 138 M voxels) | 86 ms: the rebuild ~24 (E3) and the support floods from its uphill lip |
| A 3 m sandstone cap excavated under | the step that cut it loose 313 ms (605k voxels: the cut, the piece's body); 10.8 s to rest and baked, 6.3 ms a frame; ~200 pieces and debris at most; every voxel back (the headless check: exact) |

**D37. While the ground is sculpted, its body is rebuilt once a second.** On the GPU every tick's install rebuilt
the ground's body in the next step (24 ms in `--bench`, 40-60 on the GPU machine's powersave cores): a dragged
carve went from 52-64 ms a tick to 153-247, a dragged mountain from 97-131 to 137-235, and frames from 9 to 18-24 ms.
`runtime::holdVoxelChanges` (engine) holds them while a brush is held or the ground settles, and lets them through
once a second and when sculpting stops; what physics should look at again (D35) waits with them. *Cost:* a piece
near a held brush collides with the ground as it was, for up to a second, and what an excavate undercuts falls up
to a second after it (at once if nothing else is moving).

Measured on the GPU (`TERRA_VIEW=working`, seed 7, 1600 x 900; tick from wanted to submitted, per second of a 3 s
drag at 4 m/s):

| | Physics off | Physics on |
|---|---|---|
| Sphere remove r20 dragged (`TERRA_AUTOEDIT=carve-drag`) | 52-64 ms mean, 79 worst; frames 9.2-9.4 ms | 53-72 ms mean, 126 worst (the rebuild once a second); frames 9.3-12.4 ms; one 274 ms frame at the release (the held changes' rebuild and support floods) |
| Mountain r50 dragged (`mountain-drag`) | 97-131 ms mean, 164 worst; frames 10-13 ms | 93-135 ms mean, 159 worst; frames 10-13 ms |
| Turning on (P) | -- | bounds 6 ms, shapes 66 ms over 17 frames (4 ms each), the body's step 41 ms |
| A 3 m sandstone cap excavated under (`TERRA_PHYSICS=1 TERRA_AUTOEDIT=cap`) | -- | the step that cuts it loose 312 ms (a 379 ms frame); its landing and breaks: one second of 60 ms frames (worst 89), ~190 pieces and debris at most; all 605k voxels baked back 11 s after the excavate |

Open for the user: whether the one-second pace (D37) and the 300 ms frame of a big fall feel right; the fall's
step is the cut of 605k voxels and the piece's body, in the engine (D14's third cost) -- a cap of 3 m, not 6.

**D38. Big things fall, and land whole.** (support-detection.md S4.) The search may reach 67 M voxels
(`TERRA_FALL_MAX`) and 16 M steps: a ball ~13 m in radius. A piece over 1 M voxels (`TERRA_BREAK_MAX`: the
3 m cap's 605k still shatter) does not get `breaksOnImpact` and moves discretely: shattering a 6.5 M-voxel ball
made ~1850 bodies and debris (134 ms frames), and its sweep against the ground, every cell cast, was 40-160 ms a
step. `pieceBlocks` (`blocksInEvents`) carries what fell by block, and settleCuts clears it by block; the bake
gathers each of the piece's chunks on the workers into dense blocks and columns; `lowerTops` finds a column's top
a cell at a time, skipping empty blocks. `--bench-case bigfall` (`TERRA_BIGFALL_R`, 6 m) and `TERRA_AUTOEDIT=cap
TERRA_BIGFALL_R=m` show it: a 10 m ball (30.5 M voxels) cut loose in ~1 s, ~6 ms frames while it rolls, baked back
in ~0.4 s.

## What the engine may need

Flagged honestly; each is decided in its milestone with numbers, gets its own commit with tests, and its
docs row. Everything else is demo code.

| | Change | Why | When |
|---|---|---|---|
| **E1** | `runtime::voxelsRemoved(world, entity, voxels)` (name open): voxels the program removed directly, seeding the support pass at the next step, ordered with `editVoxels` | the support pass's seeds come only from `editVoxels` removes (`physics.removed`); a chunk installed with `replaceChunkTiles` rebuilds its shape but nothing comes away on a collider past `MAX_ISLAND_CELLS` | **built** (T3): `runtime::recheckSupport(world, entity, voxels)` -- a solid voxel named starts a flood, an empty one floods from its neighbours |
| E2 | the support flood crosses full tiles whole; marks per block, not per cell | D14 | only if measured |
| E3 | a voxel body's compound rebuilt for its changed parts only | D14 | **measured, half built** (T3): a 20 m carve's step on the 512 m ground was 63 ms -- the shape cache asked per chunk (its key hashes the palette's materials: 22 ms), the change scan and the support pass's maps of every chunk (6 + 5 ms); now 24 ms: unchanged chunks take the old body's shapes, the lists are walked side by side. The rest is Jolt's compound of 56k parts (6 ms), the parts list (8 ms), the body; a mutable compound is left open |
| E4 | a blob's upload of only its changed blocks' texels; or a prep job that is not restarted by every edit | a dirty blob over 2 MB is prepared on a thread and the job restarts when its content stamp changes, so a chunk edited every tick could starve; D10's back-pressure and 128^3 chunks are the demo-side answer | only if measured |

No new dependency. `ffmpeg` is the user's, named in the README, never linked.

## Milestones

| | What | Proven by |
|---|---|---|
| **T1** | The world: generator, materials, water grid, film, orbit and flight, GPU levels by distance, a fresh seed (D20); memory and frame time measured (D3) | `--headless-check`'s generation (hash, seed determinism); captures from above and low; the numbers in "As built" |
| **T2** | Raise and Lower through D10's pipeline, with back-pressure, the brush ring and HUD; `editVoxels` as the baseline, then the worker install; the settle pass (D19) | a headless stroke's hash; a settle case (a vertical soil cut comes to rest, the same hash twice); `--bench` voxels a second and frame time while stroking; the user's feel of a stroke |
| **T2b** | The tool bar (D22); Flatten (D23), Mountain (D24), Sphere add and remove (D25); overhangs left to T3 (D26) | the headless check per tool: the same hash on two copies, tile tables well formed, the heightmap still matches; a buried carve leaves its roof; a mountain grows its peak and the same one twice; the user's feel |
| **T2c** | The settle ends (D28); spheres finished whole and stamped at the press (D27, revised); a round mountain (D29); a controls panel; a readout that does not reflow | headless: after a deep cut the sum of squared heights falls every tick that slides, the settle reaches rest, 20 idle ticks change nothing; a ball inside at 0.9r on a diagonal and empty in a cube's corners, a carve released after one tick finishing as a bowl; a mountain's crown within 5% |
| **T2d** | Uploads never stall (D30, #35); a sphere whole in one tick (D27, revised again); edit latency measured | GPU: the first load with no slow frame; `TERRA_AUTOEDIT` sphere, carve and mountain on the GPU within ~150 ms of their tick; headless and unit tests (a ball filled and carved a block at a time equals a voxel grid) |
| **T2e** | Latency measured part by part; the tick clock optional (T, off by default); back-pressure only on a backlog; whole-block sphere edits; the mountain's ridges kept and its voxels in blocks; 128 MB bgfx staging (D31) | GPU: `TERRA_AUTOEDIT` and `TERRA_AUTOSTROKE` with `TERRA_LATENCY`; headless hashes unchanged; unit: whole-block fills and clears match a voxel grid |
| **T3** (built) | Physics: the collider, Excavate, collapse, shatter, debris, baking back; E1 (and E2, E3 if measured) | the self-check's excavate breaks a cap; support and compound costs by stage; `ctest --preset dev`, and `soak` and `DEMOS_SELFTEST=1 ./physics` for any engine change |
| **T4** | Smooth, Flatten/Plateau, Mountain, Canyon, River; the uplift map; undo and redo | a headless case per brush; undo's exact hash; captures of strata arched in a cut |
| **T5** | Scripts, `TERRA_RECORD`, `TERRA_SCRIPT_OUT`, the three scripts, the README's video line | a script played twice gives the same hashes; a recorded GIF |
| **T6** | Look and feel: brush feel, the sun, film's settings for a 512 m view; README, `examples/README.md` row, images | the user's check |

## Risks

- **Throughput.** The rate in D10 is a target, not a measurement. If the install, the support pass or the
  upload cannot keep up, the brushes are tuned down to what does and the HUD says the rate: smaller GIF
  strokes, not a broken demo.
- **Film over 512 m at 5 cm.** Longer rays from altitude, through finer voxels, than the island's; the far levels and frame generation are
  the levers. Recording does not depend on it.
- **GPU memory and the driver.** 8 GB with film's targets; never run beside another GPU program (it hard-
  crashed this machine); #25's timer crash and #33's copy-engine fault are the known driver trouble on
  NVIDIA. Check `nvidia-smi` before bisecting a hang.
- **Collapse that does not read.** The 2,100 m^3 flood limit, and corner joins (#23), may hold up what looks
  undercut. The canyon profile's setbacks and Excavate are tuned to make falls of a readable size.

## Open questions

None open. Answered at approval (2026-12-06): Q1, 512 m at 5 cm (D1); Q2, soil and sand slump through a
settle pass, rock falls through physics (D19); Q3, a fresh seed each run, scripts repeat a session, saving
is out of scope (D20).

## As built

### T1: the world (2026-12-06)

`examples/99-terraformer-demo`: `terrain.h` (the landscape and the material rule), `world.h` (the scene, the
workers, the hash), `main.cpp` (the headless check, `--bench`, the window). ctest runs `--headless-check`
(`terraformer_headless`, a 64 m world on the river, ~1 s).

- **Materials are uniform per 4^3 brick** (not in D5): strata step by a brick (20 cm), and the skin is chosen per
  brick column (its lowest top, its slope read 8 voxels either side). A buried stratum boundary then costs a byte a
  brick, not a leaf and 64 bytes; only the surface's bricks are partial. Loose skin (grass, soil, sand) lies only on
  slopes under 0.6, below D19's resting angle, so nothing generated slides when first touched; steeper ground shows
  the strata.
- **Deep cells are a shared placeholder** (refines D2): a cell under the skin everywhere (its top more than 32
  voxels below its lowest column) is one all-granite blob shared by every such cell -- 44,035 of the 56,166 ground
  cells at 512 m -- and is made real (its strata, generated as at startup) the first time an edit comes within a
  cell of it. Nothing sees one (it is buried) and physics will read it as rock. Everything is still resident.
- Water is a second grid component (D11), film's water material; its level is kept per brick column.
- The window: a loading line while the world is made on worker threads (`ui/loading.rml`), the orbit and the flight
  (D16), GPU levels by distance every 0.25 s (D2, `requestChunkLOD`; the placeholder is skipped), film at 5 cm (its
  reach in metres as the island's). **Not yet run**: no GPU program could be started while it was built.

Measured (`--bench`, seed 7, 512 m, 32 threads; `--headless-check` for 64 m):

| | Estimate (D3) | Measured |
|---|---|---|
| Generation | under 10 s | 1.8 s (maps 1.3, cells 0.5); 12,131 surface cells, 756 water |
| CPU tile tables | 1-2 GB | ground 319 MB (9.7 M partial bricks, 70 M full bricks, 2.3 M full blocks), water 13 MB |
| Maps | 210 MB | 300 MB (heightmap 200, per brick column 100) |
| Peak RSS | -- | 1.1 GB (generation's buffers included) |
| GPU pool, frame time | 0.6-1.0 GB; 60 fps at 1080p | not measured yet (needs the GPU) |

### T2: Raise and Lower, and the settle (2026-12-06)

`sculpt.h`: a tick is a job on a thread of its own, its work on the workers: **A** the brush's new heights for its
disc (a per-column residual in 1/256 voxel carries what a tick did not move, so slow strokes and soft edges do not
terrace), committed to the heightmap under a lock the camera reads through; **B** Deep cells within a cell of the
touched ones made real, then the voxels gained (by the material rule, under the new heights) or lost, as tile edits on
copies of the touched cells; **C** the settle's slides from the heights; **D** those committed as edits on the same
copies. The main thread snapshots the cells it may touch (`shareBlobTiles`) before, and installs the copies
(`replaceChunkTiles`, then the cell's GPU level put back) after. Back-pressure as D10: a dirty blob among the
request's cells holds the tick; the time held makes the next step bigger.

- **The settle (D19) as built**: a loose top slides when the next column is 2+ lower (a cliff: a quarter of the drop
  goes at once, so four neighbours giving never pile over the giver) or when the column three on is 3+ lower (one
  voxel lands there): at rest, slopes are at most 2 in 3. Only as deep as the loose layer; grass buried by what
  lands becomes soil. The active columns are a bitmap (a column and the three on each axis), read from a wrapping
  cursor, a million a tick; heights are checked before any voxel is read, so resting ground costs a few reads.
- Water: a raise into water clears it; a lower under water fills the deepened bed to the old level (D11's "stays
  where it was", without an air pocket under it).
- The old top's grass is not turned to soil under a raise (D7): it stays as the buried line D8 calls a paleosol.
- **Controls** (D6 and D16 both gave the right button and the wheel two jobs): the wheel zooms, Ctrl+wheel the
  radius, Shift+wheel the strength, H the hardness; middle drag turns; left applies, right the inverse; F flies with
  R/E up and down. The ring is a loose chunk of 256^3 voxels, rebuilt when the cursor moves, its line scaled with
  the camera's distance, gold or red, glowing.
- `TERRA_AUTOSTROKE=seconds`: a stroke that plays itself and logs the frame time while it lasts.

Measured (`--bench`, 512 m, 32 threads, 1 m/s, 20 ticks; D10's target was 2-3 M voxels/s):

| Brush | Without the settle | With it | Job a tick (with) |
|---|---|---|---|
| Raise r5 / r20 / r50 / r75 | 9 / 12 / 54 / 61 M voxels/s | 3 / 13 / 30 / 39 M/s | 4 / 13 / 32 / 55 ms |
| Lower r5 / r20 / r50 / r75 | 10 / 42 / 64 / 63 M/s | 3 / 11 / 26 / 39 M/s | 5 / 16 / 39 / 60 ms |

A tick at r75 moves about 2 M voxels in 55-60 ms, a little over the 50 ms step, so the biggest brush ticks at ~17 Hz
with bigger steps (D10). The baseline (D10): half a million voxels through the engine's edit queue on the main thread
(`queueVoxelAdd` + `updateScene`, what `editVoxels` applies) took 33 ms, 14 M voxels/s -- far better than this plan
feared; the workers did the same in 4.7 ms off the main thread. A whole session of the bench grew the ground's
tables from 319 to 344 MB. The headless check now plays a raise, a lower and a hard-edged pit on two copies (the same
hashes), checks the settle leaves no loose top over its angle and the heightmap matches the voxels: 2.5 s.

### After the first GPU run (2026-12-06)

The coordinator's captures: the overview drew, autostroke ran at 12.4 ms mean (28.6 worst, 7 M voxels/s, nothing
held back, pool 9 MB), and a session by hand at 5-20 ms with the ring lit (up to 1,690 lights). Fixed from them:

- **Captures are 2560 x 1440** (`TERRA_SIZE=WxH` otherwise), the window held at that size when unattended: a tiling
  window manager had made the first one 547 x 1899.
- **The air is clear at 512 m**: film's default air length (1.6x the scene's radius, ~600 m) veiled the far half of
  the overview in grey; the demo sets it to 6x the world's size (`TERRA_FOG=metres` to tune) and the shafts' near
  haze to 0.04.
- **Far meadows show grass** (D21).
- **The ring keeps its glow** (the user liked it). The working and low views stalled on their first frames after
  the upload (39-40 s) and the demo's 3 s guard stopped them; the session by hand ran with as many lights, so the
  ring's light count alone is not the cause. Seen in the logs: both stalled runs started close, so their first
  upload held 44-51 MB of level-0 cells against 2 MB from the overview, whose first frame also took 2.7 s. Not
  found without a GPU run; a slow frame (over 500 ms) now logs its flush, its render call and every system over
  20 ms, and `TERRA_RING_GLOW=0` and `TERRA_EMITTERS=0` split the ring's light from the rest.
- **The 40 s stall (second run):** a slow frame's report showed the time in the render call's GPU wait, the same
  with the ring dark and film's lights off. Only runs that *start* close stalled (captures were incidental): their
  first flush uploaded 46 MB at once against 2 MB from afar, past bgfx's 32 MB Vulkan scratch staging buffer, after
  which every texture update makes a staging allocation of its own ([known-latent-issues](known-latent-issues.md)
  #35). A flush now uploads at most 16 MB (`TERRA_UPLOAD_MB`), nearest the camera first, as the island.
- **Third run:** 16 MB a flush still stalled (13 s after a 2,413-blob, 16 MB flush; 41 s at 64 MB), so the stall
  scales with the bytes in a flush and the scratch buffer is not the whole story (#35, rewritten). The first load
  now streams at 2 MB a frame (`TERRA_FIRST_UPLOAD_MB`), then 16; a slow frame's report counts the flush's blobs,
  MB and texture updates, `TERRA_GPU_PROFILE=1` adds the GPU views that took the time, and the guard
  (`TERRA_GUARD_MS`, 3 s) exits 3 -- the low view's missing capture was the guard stopping it, with exit 0.
- Film's "Render pass 4 binds 10 input textures" is film's own `gi_sample`, harmless today
  ([known-latent-issues](known-latent-issues.md) #34).
- Shutdown releases the sculptor, the workers and the world in order and logs "terraformer: shut down", then
  "exiting" after the loop, so a crash on close says whether it is the demo's teardown or after it.

### T2b: the tool bar, Flatten, Mountain and the spheres (2026-12-06)

As D22-D26. The bar is six static slots in `ui/hud.rml` (`onclick="tool n"`, a `UiAction` the demo handles), glyphs
drawn by `ui/icons/make_icons.py`. Sphere add's material cycles with M. A press (the button going down) takes
Flatten's target and a new seed for Mountain's ridges. The spheres' work is `sphere()` in `sculpt.h`: the cells the
ball reaches are copied (Deep ones made real), each cell's chord voxels read and changed on the workers, the edits
applied, then the tops read back (an added ball's top from the highest voxel it set, a carve's by reading down from
under the chord), a carve under water open to the sky filled to the level. Lower and Flatten read a lowered
column's top back the same way when it lands in a hollow, and the settle skips a loose top whose run would leave
it over air (D26).

- Sphere add stacks: with the centre where the cursor meets the ground, a held press grows toward the camera, each
  ball on the last one's face -- a sculptor's add brush.
- D21 moved 945 cells from Deep to surface (the skin now reaches 48 voxels down): the ground's tables at 512 m are
  334 MB (319 before).

Measured (`--bench`, 512 m, 32 threads, 20 ticks each; the spheres dragged 0.5 m a tick):

| Tool | Voxels | Job a tick (worst) | Rate |
|---|---|---|---|
| Mountain r50, 3 m/s | 31.6 M | 59 ms (78) | 27 M voxels/s |
| Sphere add r6 | 98.6 M (stacking: each ball on the last) | 54 ms (87) | 92 M voxels/s |
| Sphere remove r6 | 53.9 M | 49 ms (65) | 55 M voxels/s |

The headless check plays all six tools (with a carve under the new peak and a lower through its roof) on two
copies: the same hashes, the heightmap still matching, every tile table well formed, the roof standing: 5 s.
**Not yet seen**: the bar, the glyphs and the tools' feel wait for a GPU run.

### T2c: the settle ends, whole spheres, a round mountain (2026-12-06)

As D28, D29 and D27's revision. `Sculptor::run` wraps the settle (C, D) in up to `SETTLE_PASSES` passes; the
givers' parity is `settleTick_`; D's receiver rule is one pass over the moves sorted by receiver. `spherePending()`
says a stamp has cells left: `cellColumns` and `prepare` then cover its disc, `run` finishes it before any brush,
and the demo keeps ticking (and the HUD says so) after the button is up. The HUD: a controls panel top left
(the current tool's buttons first, then the brush's and the view's keys), folded by **K** or a click on its title,
open at the start; the readout bottom left is a fixed box of fixed rows, each a label and a value of fixed widths,
numbers at fixed decimals.

Measured (`--headless-check`, 64 m; old numbers from 363b576's code on the same world):

| Case | Ticks to rest | Voxels slid |
|---|---|---|
| raise r10 2 m/s 2 s | 46 (89) | 57 k (136 k) |
| cut r3 hard 4 m/s 0.5 s | 101 (416) | 838 k (681 k) |
| a deep cut, Lower r7 hard 8 m/s 0.5 s, then the settle alone | 62 (3 s at 20 Hz) | 577 k |
| lower into the cave under the (now round) peak | 775 | 2.8 M: its loose roof opens and the peak's soil skin pours in |

The deep cut's energy fell on every tick that slid; 20 idle ticks after it changed nothing. `--bench` (512 m):
Raise r75 at 5 and 20 m/s 73-81 ms a tick; a 20 m sphere held, 18 ticks to finish (66-68 ms a tick, worst
89-106); the settle after the bench's strokes, 57 ticks to rest at 40 ms a tick. A dragged 20 m ball now lays a
whole ball every ~18 ticks (the centre waits for it) instead of a slice a tick.

- The cave case is the one slow settle left: a carve under a mountain's soil skin, opened from above, lets the
  skin flow in until it rests, 39 s at 20 Hz. It ends (D28); it is not fast. The skin over a round crown is all
  soil (2 m), where the old cusp showed rock.
- **Not yet seen**: the panel, the readout and the feel of all of it wait for a GPU run.

### T2d: uploads without stalls, a sphere in one tick (2026-12-06)

As D30 and D27's second revision. Engine: `HeaderRun` and `FLUSH_STAGING_BYTES` in `gpu_interface.cpp`;
`utils::editTileBlocks(table, blocks, edit)` in `tile_table.h` (each listed block expanded to a dense 16³ grid,
edited, re-encoded, the table rebuilt once). Measured at 1600 x 900, `TERRA_VIEW=working`, seed 7:

| | Before (30ff1f3) | Now |
|---|---|---|
| First load, starting close (46-74 MB) | frames of 2.8, 16.4, 59.5, 5.8 s (58 k staging allocations) | 4 flushes of up to 24 MB, 50-100 ms CPU each; on the GPU ~0.4 s after take-in; no slow frame |
| Upload rate | ~1.2 MB/s (0.85 s per MB) | ~240 MB/s (24 MB in ~100 ms of flush) |
| Flush while sculpting | 2-4.5 MB every ~17 frames | every frame, mean 4.4-6.0 ms, worst 29-46 ms |
| Sphere add r20, click to final shape | a cube, then refining over 18 ticks (seconds) | 91 ms (7 frames): job 68.8 ms with the settle, 372 chunks |
| Sphere carve r20 | as above | 81 ms (7 frames): job 60.2 ms, 278 chunks |
| Mountain r50 held 3 s, each tick to the GPU | throttled | 101-125 ms mean, 154 ms (13 frames) worst; job 56-102 ms, ~270-300 chunks |

`--bench` (512 m, CPU): sphere r20 add 29.5 ms of job (305 dirty blobs, 24.7 MB of tables), remove 20 ms
(4.6 MB). The rest of a tick's time to the GPU is the job's settle, the install and one flush; a frame stays
~11 ms mean while it happens. The headless check is unchanged (r3 hashes equal; r12 add 13 ms of job).

### T2e: latency by parts (2026-12-06)

As D31. Measured at 1600 x 900, `TERRA_VIEW=working`, seed 7; "wanted" to the frame handed to bgfx, mean / worst:

| Edit | Before (a07b08d) | Now |
|---|---|---|
| Sphere add r20 | 73 ms (job 46: edit 43, settle 3; flush 18) | 55-77 ms over four runs (job 24-39: copies 9-13, voxels 6-15, settle 3-5; flush 12-28) |
| Sphere carve r20 | 81 ms | 41-58 ms |
| Mountain r50 held 3 s, a tick | 140 / 172 ms (back-pressure 28, job 69, flush 26, 9 frames) | 112 / 148 ms (job 40: heights 7, voxels 15; flush 29; 6 frames) |
| Raise r30 stroke (`TERRA_AUTOSTROKE=6`), a tick | 67 / 103 ms at 20 Hz (28 of it the clock), 107 ticks | 49 / 86 ms free running, 179-241 ticks; frames 9.9-12.5 ms mean |

`--bench` (512 m, CPU, back to back): sphere add r20 29 -> 16 ms, remove 20 -> 6; a mountain r50 tick 55 -> 34 ms
(A 13 -> 3, B 25 -> 19). The demo's jobs run 1.5-2.5x the bench's (D31, the CPU's clock). The headless check's
hashes are unchanged throughout.

**bgfx's staging buffer** (`PROJV_BGFX_STAGING_MB`, [known-latent-issues](known-latent-issues.md) #35): 128 MB a frame
in flight, a flush up to 96 MB. Measured against 32 and 256: the process's VRAM 1,328 / 1,616 / 2,000 MiB (three
buffers in VRAM through resizable BAR: +288 and +672 MiB), bgfx's init 226-256 ms at every size; the terraformer's
first load 74 MB in one flush (a 320 ms frame, against four of 50-100 ms at 24 MB), the same ~0.4 s in all; the
ultra-res demo's capture run 17.1-17.4 s at every size, 18.0 s with the 24 MB cap (its loading is bound by
generation, not uploads). 256 buys nothing measured; 128 keeps a big flush in one frame for 288 MiB.

