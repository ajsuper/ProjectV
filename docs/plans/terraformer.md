# Terraformer: huge edits in real time

Status: **proposal** (2026-12-06). Not agreed; no code. Asked for: "A god's-eye view of a landscape at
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
| a 1 km world, made at startup | its own generator, `utils::TileTableBuilder` on worker threads, as the island | no |
| voxels changed by brushes | `utils::applyTileEdits` on copies built off the main thread, installed with `replaceChunkTiles` | no (E4 if whole-blob uploads limit) |
| collapse of what is undercut | `StaticCollider::splits` + `anchorBase`, `localSupport` | **yes (E1)**: support seeds for voxels installed directly |
| falling rock that shatters | `breaksOnImpact`, `installImpactFracture`, cheap debris | no |
| light that follows the edits | film's own GI and DI (per pixel), sun shadows per pixel | no |
| far land drawn coarse, still editable | `setBlobRenderLOD` (GPU-only coarsening; the CPU keeps level 0) | no |
| water | voxels of film's water material in a second grid with no collider ([river](river.md) D3) | no |
| recording | frame-stepped capture, as `EXPLOSION_RECORD` ([explosion demo](../../examples/85-explosion-demo/)) | no |
| HUD | the user layer (`ui/user.h`), a brush ring of voxels | no |

## Decisions

### Scale and budgets

**D1. 1024 m x 1024 m x 320 m at 10 cm**: 10240 x 3200 x 10240 voxels, in a grid of **128^3 cells**
(12.8 m; 80 x 25 x 80 = 160,000 cells, about 15-25k holding a surface). The ground sits at 40-80 m, the
mountains rise to about 280 m, y = 0 is bedrock. *Why:* the user's "10 cm over ~a km"; 320 m holds a
mountain range above a valley with room to dig. 128^3 rather than the ultra-res demo's 1024^3 because an
edit's cost follows the chunk it lands in, three times over: `applyTileEdits` rebuilds the chunk's texel
array, the upload sends the whole blob again, and the support pass keeps a mark byte per cell of every
chunk its flood decodes (2 MB at 128^3, 16 MB at 256^3, 1 GB at 1024^3). The cost of more cells is the
scene tables `flushSceneUpdates` rebuilds whole (a cell map of 160k entries) and the physics compound
(D14): measured in T1 and T3; 256^3 is the fallback.

**D2. Everything resident at level 0; no streaming, no disk.** The CPU holds every chunk at full detail;
the GPU draws far chunks coarser through `setBlobRenderLOD` by distance from the camera (full detail to
200 m, level 1 (0.4 m) to 600 m, level 2 (1.6 m) past it, with a margin so they do not flicker).
*Why:* a god's-eye camera sees the whole world at once, so there is no "far" to unload; and the loader
drops edits to blocks loaded coarse ([scene-optimization](scene-optimization.md) D5), which a brush 150 m
across would meet constantly. GPU-only coarsening keeps every block editable: an edited coarse-drawn blob
is prepared again at its level. From 400 m up at 2560 wide a pixel covers about 0.3 m, so level 1 is not
seen.

**D3. Budgets, estimated now and measured in T1** (`projv_voxel_report`, F1's pool stats):

| | Estimate | How |
|---|---|---|
| Surface voxels | ~1.3 x 10^8 | 1 km^2 x 1.3 for slopes, at 0.01 m^2 a voxel |
| GPU voxel pool | 0.6-1.0 GB | ~12M partial bricks (16 B a leaf, up to 64 B of colour where strata or skin meet), buried colour sealed (D15 of scene-optimization) |
| CPU tile tables | 1-2 GB | the same plus buried colour (not sealed on the CPU) |
| Heightmap (D9) | 210 MB | top solid voxel per column, `uint16_t`, 10240^2 |
| Undo (D12) | 2 GB cap | the touched chunks' old tables, shared copy-on-write |
| Voxel budget | `--vram-gb 3` (default) | on the 8 GB RTX 3070; film's targets and the desktop take the rest; #32's bound applies |

Film's budget is [16.6 ms at 2560x1440](film-island-60fps.md) (the island, 12.5 cm, 16.1 ms now). A 1 km
view is longer rays than the island's: the target is 60 fps at 1920x1080 and 30+ at 2560x1440 while
stroking, film's frame generation as the switch for more. Recording (D17) is frame-stepped, so the GIFs'
quality does not depend on the frame rate.

### The world

**D4. A generator of its own, a heightfield with 3D strata** (`world.h`): the landscape is a 2D height
function (a broad valley with a river and a lake, rolling foothills, one mountain ridge on a side, from the
seed: warped fBm plus ridged noise), so the start already shows what the brushes do. Each column is filled
from y = 0 to its height; the material of a voxel is its **skin** near the top (by depth and slope) or the
**strata** below. Made on worker threads, a 16^3 block at a time through `TileTableBuilder`, solid blocks
added whole (`addSolid`) and only the surface band per voxel: target under 10 s on this machine's 32
threads, behind a loading line (island D15). `--seed n`. *Why:* the island's density is 3D and soft (no
strata, by that user request) and the ultra-res generator is millimetre-scale; both are example-local
anyway (an example's code stays in it). A heightfield is fast to fill and is what the 2.5D brushes (D7)
edit; cuts and collapses add the 3D. The canyonlands biome's stepped strata ([biome-canyonlands](biome-canyonlands.md))
are the model for the look.

**D5. Materials: strata that read in a cut.**

| Material | Where | Physics (`physics_materials.json`) |
|---|---|---|
| grass | the top voxel, slopes under ~35 deg | crumbles; weak |
| soil | 0.3-2 m under grass, thinner on slopes | crumbles; weak |
| sand | beside water, river and lake beds | crumbles; weakest |
| scree | at the foot of steep faces | crumbles |
| sandstone (2-3 shades), shale, limestone | the strata: bands 2-12 m thick, gently tilted and warped, by height | sandstone and limestone strong (they cap and overhang), shale weak (it undercuts) |
| granite | the mountain core, below the strata | strongest |
| bedrock | y < 2 m | anchor (`PhysicsMaterial::anchor`), no strength: never breaks |
| water | second grid (D11) | none |

The strata are a function of `y - uplift(x, z)` (D8), so raised ground carries bent strata. *Why:* a cut
through stripes of colour is what makes a 1 km edit read at a glance; strong over weak is what makes
overhangs, and overhangs are what collapse.

### Brushes

**D6. The brushes.** Radius 5-150 m (wheel), strength (Shift+wheel), falloff hardness; left button
applies, right button the inverse where there is one.

| Brush | Kind | Does | Shape |
|---|---|---|---|
| **Raise** | 2.5D | lifts the ground, bending the strata up (D8) | disc, smoothstep falloff |
| **Lower** | 2.5D | wears the top away: the strata below are exposed | disc, smoothstep falloff |
| **Smooth** | 2.5D | moves each column toward a blur of its neighbours (Gaussian over the radius), soft ground slumping to ~35 deg | disc |
| **Flatten / Plateau** | 2.5D | toward the height under the press; Plateau keeps a steep rim with a scree apron | disc; rim width a setting |
| **Mountain** | 2.5D | stamps a ridged-noise peak (seeded per stamp) scaled to the radius, raised as Raise does | stamp, eased in over ~2 s |
| **Canyon** | 3D | cuts along the stroke: a stepped profile, each stratum set back by its hardness, so weak layers undercut strong ones | swept profile, depth and width settings |
| **River** | 3D | a U channel along the stroke, descending, filled with water to a level (D11) | swept profile |
| **Excavate** | 3D | a sphere carved where the cursor rests on a face: the undercutting tool | sphere |

*Why:* the user's list (raise/lower, smooth, flatten, channel, canyon, plateau, mountain), plus Excavate,
because 2.5D brushes never undercut and the collapse is half the show. The scene editor's Smooth is a voxel
majority filter ([60-scene-editor](../../examples/60-scene-editor/), [brush_system](brush_system.md)): right
at a few voxels, wrong at 50 m, where smoothing is a question about heights.

**D7. A 2.5D brush is a height change per column; a 3D brush is a solid it removes.** Every 2.5D brush
works out a new height `h'(x, z)` from the heightmap (D9) and the brush; a column then gains or loses
`|h' - h|` voxels at its top. Added voxels take the skin (the old top's grass becomes soil under it) and
the strata at `y - uplift`; removed voxels go, and what is exposed stays what it is (rock in a cut, no
grass growing back). A 3D brush is a signed distance (sphere, swept profile) whose inside is cleared, with
the profile's setback read from the strata at each voxel. *Why:* the work is then the volume changed, not
the volume under the brush: a column-shifting raise would rewrite every stratum boundary under a 150 m
disc (hundreds of millions of voxels a tick).

**D8. Raise keeps an uplift map.** `uplift(x, z)`, floats at 0.4 m, adds what Raise and Mountain lift a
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
of a few seconds is millions. Raise at radius 60 m and 2 m/s is about 9M/s; the default strength sits under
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

Limits, kept as they are: a flood reaching more than `localSupportVoxels` (2^21, about 2,100 m^3) counts as
held, so the largest single fall is a block about 13 m across -- the rest stays up, by design. At most 300
live pieces: past it the oldest bake early. Edges and corners join a static collider's voxels (#23): a
slab touching the wall by a corner stays up.

**D14. Re-supporting a huge collider is measured before it is fixed.** Three costs, each a T3 number:

| Cost | Why it may hurt | If it does |
|---|---|---|
| the support flood from 100k+ removed voxels a tick | a seed on a mountain flank floods down to bedrock voxel by voxel, decoding chunks with a mark byte per cell | E2: a flood that crosses full tiles whole, marks per block |
| the voxel body's compound | `StaticCompoundShape` over 15-25k chunk parts, rebuilt when any part changes | E3: rebuild only changed parts (a mutable compound, or the world as several bodies) |
| shape rebuilds | one per touched chunk; Tiles reads the table in place | none expected |

### Rendering

**D15. Film with its own GI and DI, not the probe grid.** At 10 cm film's per-pixel indirect light reaches
metres, which is what it was made for (the island, 12.5 cm); the probe grid was for millimetre voxels, and
a 1 km box at a spacing fine enough for a valley (4 m: 5.2M probes) is past its atlas (2.1M), and its
clipmap (probe-lighting M5) is not built. The sun's shadow is per pixel, so a raised mountain shades the
valley the frame it is installed; GI history is cut where the light changed ([restir-gi-confidence](restir-gi-confidence.md)).
*Why:* the light follows edits with nothing to tell it. The risk is smear at a moving edit front: T2 looks.

**D16. The camera: a god's-eye orbit and a low flight.** Orbit by default: right drag turns, wheel zooms
(30-1500 m), middle drag or W/A/S/D pans the target over the ground, the target clamped to the heightmap.
**F** toggles a free flight (as the ultra-res demo's: W/A/S/D, R/F, Shift, Ctrl, the mouse), for the low
pass along a fresh canyon. **The brush ring**: a ring where the brush meets the ground, voxels in a small
component of their own (no collider), their size scaled with the camera's distance so it reads from 1 km;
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
0.0     orbit     target=512,60,512 distance=900 yaw=30 pitch=-35
1.0     stroke    raise radius=80 strength=6 path=420,610;600,640;700,700 seconds=3
4.5     orbit     yaw=75 distance=600 seconds=4 ease=inout
5.0     stroke    canyon width=40 depth=60 path=380,500;520,560;700,520 seconds=5
11.0    fly       path=300,90,480;520,70,560;720,85,520 look=ahead seconds=6
18.0    end
```

`TERRA_RECORD=fps` makes every frame exactly 1/fps of simulated time, however long it takes (as
`EXPLOSION_RECORD`, `MAYHEM_RECORD`, the ultra-res demo's `ULTRA_RECORD`): the stroke ticks on fixed steps,
each frame waits until its tick's chunks are installed and uploaded (uploads unthrottled), and saves
`<TERRA_CAPTURE>_00000.tga` at `TERRA_SIZE` (1920x1080 default). A GIF or video is an `ffmpeg` line in the
README, as the explosion demo's. `TERRA_SCRIPT_OUT=file` writes what you do by hand as a script, so a good
take can be recorded again at quality. Three scripts ship (`scripts/`): a canyon through raised strata, a
mountain range thrown up, a river cut across the valley. *Why:* GIFs that can be made again; brushes as pure
functions on fixed steps and deterministic physics make the voxels the same each run (the images within
film's noise).

**D18. Self-checks.** `--headless-check` (no window): generates seed 7, plays a built-in script (a raise, a
lower, an excavate under a sandstone cap, an undo), and checks the voxel hash after each stroke against a
second run, that the excavate made a `BodyBroken` with pieces, and that the undo gave back the exact hash.
`TERRA_SELFTEST=1` plays the same windowed, with film. `--bench` prints generation time, voxels a second per
brush, and the step's stages (workers, install, support, upload). *Why:* `_demo`s check themselves; the hash
is what makes "repeatable" a check, not a hope.

## What the engine may need

Flagged honestly; each is decided in its milestone with numbers, gets its own commit with tests, and its
docs row. Everything else is demo code.

| | Change | Why | When |
|---|---|---|---|
| **E1** | `runtime::voxelsRemoved(world, entity, voxels)` (name open): voxels the program removed directly, seeding the support pass at the next step, ordered with `editVoxels` | the support pass's seeds come only from `editVoxels` removes (`physics.removed`); a chunk installed with `replaceChunkTiles` rebuilds its shape but nothing comes away on a collider past `MAX_ISLAND_CELLS` | expected, T3 |
| E2 | the support flood crosses full tiles whole; marks per block, not per cell | D14 | only if measured |
| E3 | a voxel body's compound rebuilt for its changed parts only | D14 | only if measured |
| E4 | a blob's upload of only its changed blocks' texels; or a prep job that is not restarted by every edit | a dirty blob over 2 MB is prepared on a thread and the job restarts when its content stamp changes, so a chunk edited every tick could starve; D10's back-pressure and 128^3 chunks are the demo-side answer | only if measured |

No new dependency. `ffmpeg` is the user's, named in the README, never linked.

## Milestones

| | What | Proven by |
|---|---|---|
| **T1** | The world: generator, materials, water grid, film, orbit and flight, GPU levels by distance; memory and frame time measured (D3) | `--headless-check`'s generation (hash, seed determinism); captures from above and low; the numbers in "As built" |
| **T2** | Raise and Lower through D10's pipeline, with back-pressure, the brush ring and HUD; `editVoxels` as the baseline, then the worker install | a headless stroke's hash; `--bench` voxels a second and frame time while stroking; the user's feel of a stroke |
| **T3** | Physics: the collider, Excavate, collapse, shatter, debris, baking back; E1 (and E2, E3 if measured) | the self-check's excavate breaks a cap; support and compound costs by stage; `ctest --preset dev`, and `soak` and `DEMOS_SELFTEST=1 ./physics` for any engine change |
| **T4** | Smooth, Flatten/Plateau, Mountain, Canyon, River; the uplift map; undo and redo | a headless case per brush; undo's exact hash; captures of strata arched in a cut |
| **T5** | Scripts, `TERRA_RECORD`, `TERRA_SCRIPT_OUT`, the three scripts, the README's video line | a script played twice gives the same hashes; a recorded GIF |
| **T6** | Look and feel: brush feel, the sun, film's settings for a 1 km view; README, `examples/README.md` row, images | the user's check |

## Risks

- **Throughput.** The rate in D10 is a target, not a measurement. If the install, the support pass or the
  upload cannot keep up, the brushes are tuned down to what does and the HUD says the rate: smaller GIF
  strokes, not a broken demo.
- **Film over 1 km.** Longer rays from altitude than the island's; the far levels and frame generation are
  the levers. Recording does not depend on it.
- **GPU memory and the driver.** 8 GB with film's targets; never run beside another GPU program (it hard-
  crashed this machine); #25's timer crash and #33's copy-engine fault are the known driver trouble on
  NVIDIA. Check `nvidia-smi` before bisecting a hang.
- **Collapse that does not read.** The 2,100 m^3 flood limit, and corner joins (#23), may hold up what looks
  undercut. The canyon profile's setbacks and Excavate are tuned to make falls of a readable size.

## Open questions

- **Q1.** 1 km at 10 cm means the god's-eye view shows about 0.3 m a pixel: the voxels show only from low
  down (the flight). Keep it, or make the world 512 m at 5 cm, where the overview shows them at the same
  memory?
- **Q2.** After a cut, should soil and sand also slump to a resting angle by themselves (a cheap settle pass
  in the demo, not physics), or only rock fall, through physics?
- **Q3.** Should a sculpted world be saved and loaded (the engine's compose format, as the island), or is
  each run a fresh seed, with scripts the way to repeat one?

## As built

Nothing yet.
