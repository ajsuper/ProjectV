# 99 — Terraformer (demo)

A god's-eye view of a landscape 512 m across at 5 cm voxels -- a valley with a river and a lake, foothills, a
ridge with its strata showing in every cut -- and brushes that raise and lower it by millions of voxels a
stroke. A stroke's ticks are built on worker threads as new tile tables for the cells they touch and installed
whole; soil, sand and scree then slump to a resting angle. Drawn with the renderer gallery's film. Plan:
[terraformer](../../docs/plans/terraformer.md).

```bash
cd build/examples/terraformer_demo && ./terraformer_demo
./terraformer_demo --seed 7          # a fresh seed each run (printed); this repeats one
./terraformer_demo --size 128        # a smaller world, metres (a multiple of 6.4; default 512)
./terraformer_demo --sun 120,22      # the sun's azimuth and elevation, degrees
./terraformer_demo --headless-check  # or TERRA_SELFTEST=1: a 64 m world on the river, generated and sculpted twice, no window
./terraformer_demo --bench           # the whole world generated, its memory, and voxels a second per brush, no window
```

## Controls

| | |
|---|---|
| **middle drag** | turn the orbit round its target (in flight: look) |
| **wheel** | zoom (15-750 m) |
| **W/A/S/D**, **Q/E** | pan the target over the ground, turn |
| **F** | fly (W/A/S/D, R/E up and down, Shift fast, Ctrl slow); F again: back to the orbit round what the flight looks at |
| **1**-**7**, or a click on the tool bar | Raise, Lower, Flatten, Mountain, Sphere add, Sphere remove, Excavate (below) |
| **left button**, **right button** | apply the tool, its inverse (a gold ring where it meets the ground; red for a removing one) |
| **M** | Sphere add's material: granite, limestone, sandstone, soil, sand |
| **Ctrl+wheel**, **Shift+wheel**, **H** | the brush's radius (2.5-75 m; a sphere's up to 20 m), its strength (metres a second at its middle: 5 by default, 0.25-20; Mountain grows twice as fast), its falloff's hardness |
| **arrows** | the sun round the sky, up and down (Shift: faster) |
| **K**, or a click on its title | fold or open the controls panel (top left, open at the start: the current tool's buttons, then the keys) |
| **P** | physics on or off (off by default; `TERRA_PHYSICS=1` starts with it on): on, what an edit undercuts falls, breaks where it lands, and is baked back into the ground once it has lain still 3 s. Turning it on builds the ground's collider over a fraction of a second, the readout counting |
| **T** | the brush's ticks: free running (the default: the next starts as soon as the last is installed) or at most 20 a second; the readout says which |
| **G** | film's frame generation |
| **C** | print the camera as `TERRA_LOOK`, with the sun and the seed |
| **F1** | the dev layer: the GPU pool by level, the camera |

`TERRA_VIEW=overview|working|low` picks where the camera starts; `TERRA_LOOK="x,y,z,tx,ty,tz"` fixes it.
`TERRA_CAPTURE=path` saves `path.tga` once every cell is on the GPU, then exits. `TERRA_AUTOSTROKE=seconds`
plays a stroke by itself (a raise round a circle, then a lower) and logs the frame time while it lasts.
`TERRA_SIZE=WxH` holds the window at a size (a capture is 2560x1440); `TERRA_FOG=metres` sets the air's length
(6x the world's size by default); `TERRA_RING_GLOW=n` the ring's emission (1.5; 0 a plain ring);
`TERRA_EMITTERS=0` turns film's emissive-voxel lights off; `TERRA_UPLOAD_MB=n` caps the voxel bytes a frame uploads
(no cap of the demo's own: the engine's, 96 MB). `TERRA_AUTOEDIT=sphere|carve|mountain` applies the largest ball,
hollow or mountain at the view's centre and logs each tick's latency, part by part, then exits; `TERRA_PHYSICS=1 TERRA_AUTOEDIT=cap`
sets a sandstone ball on the ground there, excavates under it, and logs its fall and bake; `TERRA_LATENCY=1`
logs the same for every brush tick by hand. `TERRA_TICK=20` starts with the 20 Hz tick clock on (T). `TERRA_GPU_PROFILE=1` names the GPU passes in a
slow frame's report; `TERRA_GUARD_MS=n` ends a run whose frame takes longer (3000; exit 3). A frame over 500 ms logs where its time went.

## Tools

| Tool | Does |
|---|---|
| **Raise**, **Lower** | lift or wear away the ground under the disc, most at its middle (the right button: the other one) |
| **Flatten** | pulls the ground under the disc toward the height where the press began: pads, terraces, roads |
| **Mountain** | hold to grow a peak (a round crown, ridged flanks; rock shows on its steep faces; it slows and stops as its flanks reach about 50 deg, near 0.9 of the radius high: a wider brush makes a taller mountain); drag to pull a ridge |
| **Excavate** | Sphere remove stamped where the cursor meets a voxel face -- under an overhang, in a cliff -- rather than the heightmap's top: the undercutting tool. With physics on, what it leaves standing on nothing falls |
| **Sphere add**, **Sphere remove** | a solid ball of the chosen material, or a hollow, where the button went down (a radius up to 20 m; the whole ball at once, drawn a few frames after the click). A drag lays another whole ball each time the cursor has moved half the radius. On a cliff the cursor meets the face partway up, so a carve leaves the rock over it hanging: real voxels, not a heightmap. The right button: the other one |

With physics off, overhangs and floating pieces stay as they are carved: the slump only moves loose tops that
rest on something, except a soil lip sliding off whole, which opens into the hollow under it. With physics on
(**P**), a carve that goes under something (a ball's or an excavate's top, below ground that stood higher) asks
physics whether what is over it still stands; what does not falls as bodies and debris (up to 6.4 m across: a
bigger block counts as held). The slump always comes to rest (each voxel it moves lowers the ground's
energy), and a held brush goes before it in each tick.

## How it is made

| File | What |
|---|---|
| [`terrain.h`](terrain.h) | The landscape (a 2D height function, the river, the lake, the strata from the seed) and the one rule every voxel is made by: the skin (grass, soil, sand) by depth under its brick column's top and by slope, else the strata, read at `y - uplift`. Materials are uniform per 4^3 brick, so a buried stratum costs a byte a brick. |
| [`world.h`](world.h) | The scene: the ground and the water as two grid components of 128^3 cells (6.4 m), made on worker threads through `utils::TileTableBuilder`. A cell buried under the skin everywhere is a shared all-granite placeholder until an edit comes within a cell of it, then made real. The voxel hash and the memory count. |
| [`sculpt.h`](sculpt.h) | A tick of a brush and of the settle: new heights for the brush's disc, the voxels gained or lost as tile edits on copies of the touched cells, then which loose tops slide where (by turns, the columns of one parity giving and the others receiving, each receiver kept under its giver: a cliff gives up to half its drop, a slope steeper than 2 in 3 gives a voxel three columns on), all on worker threads; the copies installed on the main thread (`replaceChunkTiles`). A cell whose last edit the last flush could not take holds the next tick back. The spheres fill or clear the 16³ blocks wholly inside the ball at once and edit the rest voxel by voxel. The spheres then read each column's top back from the voxels. |
| [`ui/`](ui/) | The loading line and the HUD (RmlUi): the controls panel, the readout (fixed rows, so nothing moves), and the tool bar, whose glyphs `ui/icons/make_icons.py` draws. |

The headless check generates the 64 m world twice (all threads, one thread) and checks the hashes match; plays a
raise, a lower, a hard-edged pit, a flatten, a mountain, a carve under it and a lower through its roof, a granite
ball and a carved bowl, a 12 m ball and a 12 m carve (each whole in one tick), on two copies, and checks they
stay alike, that the settle leaves no loose top over its angle, that the heightmap agrees with the voxels, that
the carve's roof still stands, that the balls are balls (inside at 0.9r on a diagonal, nothing in a cube's
corners) and the mountain's crown round (5% at most within 0.1r of the summit); then a deep cut left to the
settle alone, whose energy must fall every tick it moves anything, which must come to rest, and stay at rest. ctest runs it (`terraformer_headless`).
