# ProjectV Examples

Twenty-two programs of two kinds. Each one is a complete application, not a snippet, and each has its own
README explaining how to run it, why it exists and what it does differently from its neighbours.

- **Feature examples** (`00`–`73`) each teach one part of the engine, and reading them in order teaches
  the engine. They draw with the engine's **basic renderer** ([Draw a scene](../docs/guides/draw-a-scene.md);
  Hello Voxel writes it out as a folder): one ray a pixel, the voxel's colour
  under a fixed sun, and nothing else. The image is plain, so what you see is the feature. The exceptions
  are the examples whose subject is rendering: [30-renderers](30-renderers/),
  [40-advanced-renderer](40-advanced-renderer/), and the scene editor's viewport; and
  [50-terrain-generator](50-terrain-generator/), whose look is the point, draws with the gallery's restir-pt, and
  [55-mountains](55-mountains/) draws with a renderer of its own (the gallery's fast, with an atmosphere),
  as does [56-santa-fe](56-santa-fe/) (a reference renderer).
- **Demos** (`80` and up, named `_demo`) put many features together to show what the engine can do. They
  draw with the full renderers: [`shared/voxelRenderer`](shared/voxelRenderer/) (probe-grid GI, AO,
  voxel reconstruction, TAA), and the explosion's own night-capable fork of it. Voxel Mayhem draws with
  the gallery's restir-pt (`MAYHEM_RENDERER=voxel` for the voxel renderer); the island demo with the
  gallery's film, frame generation on (restir-pt from its Graphics menu, or `--renderer restir-pt`); the logo demo
  with film, whose emitters light its wall.

Everything builds from the repository root:

```bash
cmake --preset dev
cmake --build --preset dev
```

Binaries land in `build/examples/<name>/` with their renderer folders and scenes staged beside
them. **Run each from its own directory** — the engine resolves relative paths against the working
directory, and a renderer folder names its shaders relative to it in `resources.json`.

```bash
cd build/examples/hello_voxel && ./hello_voxel
```

## Feature examples

| | Example | What it teaches | Needs |
|---|---|---|---|
| **00** | [hello-voxel](00-hello-voxel/) | The startup sequence, at the smallest size that draws anything. Builds its voxels in memory, so there is nothing to download. | — |
| **10** | [scene-previewer](10-scene-previewer/) | Loading a scene from disk, framing it automatically, flying around it. Albedo under a fixed sun and nothing else, so it shows what is *in* a scene rather than how it looks. | — |
| **15** | [entities](15-entities/) | The runtime: entities linked to voxel components, systems driven by `Time`, `Input` and events, and entities saved beside the voxels in `entities.json` -- ECS components as themselves, linked by component id. | — |
| **16** | [sandbox](16-sandbox/) | Everything at once, as a toy: prefabs (voxels plus their entity) spawned at runtime, physics in FixedUpdate with interpolated rendering, popping as an event with chain reactions, and an arena whose spawners are entities in its `entities.json`. Interactive. | — |
| **17** | [physics](17-physics/) | Eleven physics set pieces built from voxels in code: a crate pyramid and a wrecking ball, a brick wall blown into fragments, a barrage of balls of five sizes, a spinning kinematic beam sweeping a field, two giants colliding, and joints (a plank bridge, a windmill, a door, a breakable chain), a car made of joints that you drive, gears turning a winch, a trebuchet shattering stone walls, and crates sliding down ramps of ice, wood and slate into walls of rubber, oak and clay (physics materials). Interactive; `DEMOS_SELFTEST=1` checks them. | — |
| **18** | [world-loading](18-world-loading/) | Loading part of a world: a 768 m terrain opened with no voxels, blocks read around the camera on a worker thread as you fly, decided by one rule (`loadNear`, `loadInside`, `loadEverything`, or your own). | — |
| **19** | [lifecycle](19-lifecycle/) | Leaving a world and entering another without restarting: a title screen, two worlds, a session hosted and left, the UI in and out -- every install a module that comes out again. `LIFECYCLE_SELFTEST=1` plays the loop and checks nothing is left behind (`--headless-check`: in ctest). | — |
| **20** | [mesh-voxelizer](20-mesh-voxelizer/) | Getting your own data in: meshes, Minecraft worlds and Teardown levels to Compose scenes. Headless command-line tool. | Assimp submodule |
| **30** | [renderers](30-renderers/) | Four renderers over one scene and one camera — the comparison is the point: restir-pt, pt-reference, fast and film. | — |
| **35** | [gpu-compute](35-gpu-compute/) | Voxels edited on the GPU as the CPU edits them: a terrain of 64 chunks carved and filled by a brush bigger than the CPU can edit in real time, written back to the CPU, and a shape animated in a 512³ box every frame, shown only. `--headless-check` checks both against the CPU; `--bench` measures them. | — |
| **36** | [gpu-edit-scale](36-gpu-edit-scale/) | As many voxels changed every frame as the GPU can at 60 fps: a 1024³ sea, its surface decided voxel by voxel and its depths recoloured a 16³ block at a time, shown only, and islands a brush carves and fills, written back. Counts the voxels changed, per voxel and in whole blocks, on the GPU. `--headless-check` checks the counts against the tables; `--bench` measures. | — |
| **39** | [transparency-lab](39-transparency-lab/) | The shader library's see-through march measured: maps built in code (panes, volumes, an ocean with objects in it), ten versions of the peel, and a CPU reference. `--check` compares each version with the reference; `--bench` times them. | — |
| **40** | [advanced-renderer](40-advanced-renderer/) | The good renderer, brought up to the engine as it is today: fourteen passes, world-space probe GI, animation, transparency and refraction. | — |
| **50** | [terrain-generator](50-terrain-generator/) | Procedural generation and streaming: chunks built on worker threads and uploaded while you fly. | — |
| **55** | [mountains](55-mountains/) | Mountains in the style of the Sangre de Cristo at Santa Fe, in voxels from 0.25 m to a horizon 130 km out: a clipmap of eleven voxel rings streamed around the camera, erosion every ring agrees on, trees, and a renderer with the air of 2 km up. `mountains_lab` draws the landform in 2D. | — |
| **56** | [santa-fe](56-santa-fe/) | The Santa Fe mountains as a quality reference: a renderer of its own (traced sun shadows, AO and leaf light, volumetric clouds and their shadow map, haze, voxel reconstruction from a half-resolution trace), brush-grown trees and boulders, meadows, flowers, snow, every feature a switch -- to find what an optimised version needs. `santa_fe_lab` draws the landform in 2D. | — |
| **60** | [scene-editor](60-scene-editor/) | A complete tool. ImGui docking, the scene living inside a panel, tools, undo, and Lua-scripted brushes. | ImGui + Lua submodules |
| **70** | [multiplayer](70-multiplayer/) | A dedicated server and clients as separate programs over UDP: a headless server simulating every player, clients that join, see each other and walk. `selftest.sh` runs all three headless. | — |
| **72** | [user-interface](72-user-interface/) | The player's UI: RmlUi documents beside the program -- a HUD with bound values, a menu whose buttons send actions and whose slider, checkbox and text field write the program's variables. Edit them while it runs. | — |
| **73** | [vr](73-vr/) | VR through OpenXR: a voxel sculptor -- a brush in the right hand, an eraser in the left, a menu of colours and sizes over the left hand -- with a floating island to carve, each eye drawn with film. `VR_SELFTEST=1` with `PROJV_XR_SIMULATE=1` checks it with no headset. | `xr` preset (`PROJV_XR`), an OpenXR runtime (WiVRn, Monado, SteamVR) |
| **74** | [audio](74-audio/) | Sound in space: a house, a wall across it, and a speaker playing a song to walk around. The speaker is an entity with an `AudioSource`, heard by the camera through an HRTF. Walls muffle it by what they are and how thick, traced with rays; break a hole and it comes through. Crates thrown, bricks broken and your own steps sound of what they are, and a room, a yard and a cave each echo as they are. `--headless-check` walks it and checks each ear (in ctest). | Headphones |

## Demos

| | Demo | What it shows | Needs |
|---|---|---|---|
| **80** | [voxel-mayhem-demo](80-voxel-mayhem-demo/) | Every physics feature in one world, all at once: a 220 m park -- a castle that breaks, a Ferris wheel, a domino spiral, balloons, jump pads, a car, a wrecking ball, a quarry to dig -- and eight tools (cannon, blast, pickaxe, dig, spawn, TNT, orb, push). Drawn with the gallery's restir-pt (`MAYHEM_RENDERER=voxel`: the demos' voxel renderer, probe-grid GI, AO and TAA). Interactive; `MAYHEM_SELFTEST=1` checks it. | — |
| **85** | [explosion-demo](85-explosion-demo/) | A big explosion, three ways -- a city, a house on a suburban street, a pine forest flattened like Tunguska -- by day or on a dark night. Fracture at scale (one strike takes a whole building apart, by a fracture pattern of its own), collapse, thousands of trees knocked flat and bent over by voxel edits, and a mushroom cloud of glowing voxel embers traced in the G-buffer. `--graphics 1\|2\|3` trades lighting for frame rate; `EXPLOSION_RECORD` renders a real-time video in slow motion. | — |
| **90** | [party-demo](90-party-demo/) | A whole little game on the engine, for three or four friends: five party games in turn over a sea of lava -- bomb tag, a race with bridges to build, a tower-building climb, tiles that drop, and copying a shape in cubes -- scored over a match, bots in the empty seats, first or third person. Host it, join it, or run a dedicated server; `selftest.sh` plays it headless. | — |
| **92** | [falling-sand-demo](92-falling-sand-demo/) | A 3D falling-sand sandbox: sand, water, oil, lava, steam and fire as 5 cm cells with a velocity each -- falling, splashing, levelling, sorting by density, rising and fading -- and reacting: fire burns oil and wood, lava and water make stone and steam. Pour, place and erase at the cursor from a bar of nine materials; a dev panel on F1; four maps (basin, cascade, empty, grove); blasts, pressure, compression, and structure that falls through the engine's physics. `--headless-check` checks the automaton. | — |
| **95** | [playground-demo](95-playground-demo/) | A physics sandbox for up to four friends over the network: a castle, chimneys, a house, a greenhouse and a bridge to break with a cannon, blasts, TNT, digging and pushing; crates and balls to throw, stone to build with, the Moon's gravity, and a reset. `selftest.sh` checks it headless. | — |
| **96** | [logo-demo](96-logo-demo/) | The project's logo, rendered by the engine: "ProjectV" in voxel letters off a grey plaster wall, each letter its own pastel and its own light -- a glowing back layer that pools its colour on the wall, a face in front that reads -- drawn with film, its emitters lighting the wall. A slow drift; `LOGO_CAPTURE` saves a still and a seamless loop. `--headless-check` checks the scene (ctest). | — |
| **97** | [island-demo](97-island-demo/) | A generated island to break, gather and build with, alone: hills, rock, trees and caves from a seed, grass and life; a pickaxe and a chisel, rubble collected into a hotbar, blocks placed back by dragging a box (Scrap Mechanic's); worlds saved and loaded from a start screen, behind a loading screen. Pixel-art menus and HUD on wooden boards; drawn with film and frame generation, or restir-pt with a quality and a clean performance preset, every setting in its Graphics menu. `ISLAND_SELFTEST=1` checks it. | — |
| **98** | [ultra-res-demo](98-ultra-res-demo/) | A diorama at a millimetre a voxel, every block at full detail: a warped floating island of blobs, holes and overhangs, grass blade by blade, flowers, mushrooms, crystals, vines, bushes and trees leaf by leaf -- about 250 blocks of 1024^3 voxels, made at startup with nothing on disk, within a VRAM budget (`--vram-gb`). `--headless-check` checks it. | — |
| **99** | [terraformer-demo](99-terraformer-demo/) | A landscape 512 m across at 5 cm voxels -- a valley, a river and a lake, a ridge with strata in every cut -- seen from a god's-eye orbit, and brushes that raise and lower it by millions of voxels a stroke, built on worker threads and installed whole; soil and sand slump to rest after them. Drawn with film. `--headless-check` checks it. | — |

The numbering is reading order, not priority. Two examples carry third-party submodules of their
own; without them the configure step skips that example with a message naming what to check out,
rather than failing the build. `git submodule update --init --recursive` gets everything.

## Where to start

**Never used the engine before** — read [00-hello-voxel](00-hello-voxel/) end to end. It is one
file, it builds its own geometry, and it is the only place the whole startup sequence appears
without anything else competing for attention.

**Writing a game, not a renderer** — [15-entities](15-entities/) is hello-voxel with things that
move: the Application's stages, `Time`, `Input`, events, and the Scene bridge that links entities to
voxel components. Then [16-sandbox](16-sandbox/), which is the same machinery as something to play
with.

**Want to see your own model** — [20-mesh-voxelizer](20-mesh-voxelizer/) converts it, then
[10-scene-previewer](10-scene-previewer/) shows you what came out. That pairing is deliberate: the
previewer adds nothing but N·L, so anything that looks wrong there is wrong in the data.

**Here about rendering** — [30-renderers](30-renderers/) is the survey and
[40-advanced-renderer](40-advanced-renderer/) is the destination.

**Building a tool** — [60-scene-editor](60-scene-editor/) is the one that renders the scene into a
panel rather than the window, which is the thing every editor-shaped application needs first.

**Want to see what it can do** — the demos. [80-voxel-mayhem-demo](80-voxel-mayhem-demo/) is every
physics feature at once, [85-explosion-demo](85-explosion-demo/) is fracture at the scale of a city,
and [90-party-demo](90-party-demo/) and [95-playground-demo](95-playground-demo/) are networked games
for friends.

## A caveat about the bundled scenes

Several bundled `.data` files are container version 1, which the current loader rejects. A scene
made only of those **parses but contains no geometry** — the example starts, renders an empty
frame, and exits cleanly. The renderer gallery says so at startup; the affected assets are listed
in [docs/plans/known-latent-issues.md](../docs/plans/known-latent-issues.md). If an example looks
empty, check the `Loaded N chunk(s)` line before assuming it is broken.

## Not examples

`tests/manual/` holds two programs that used to live here: `editing_p1`, a CPU-only driver with 86
self-checks over the editing API, and `edit_demo`, an interactive editing harness. They exercise
the engine rather than demonstrate it, and they are built only with
`-DPROJV_BUILD_MANUAL_TESTS=ON`.
