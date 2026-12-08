# Showcase

What the engine draws today, captured from the examples on 2026-12-06. Every frame is the program
running, at 2560x1440 or 1920x1080, with no paint-over. The animated clips link to an MP4.
[How each was made](images/showcase/README.md) gives the exact command and camera pose, so any of
them can be captured again.

## Destruction

[![A city block blown apart at dusk](images/showcase/01-city-blast.gif)](images/showcase/01-city-blast.mp4)

**A city block, blown apart.** One charge in the street, then every brick on its own path: Jolt rigid
bodies built from the voxels, broken by energy and the struck material's strength, with cheap debris
for the small pieces. `explosion_demo --map city --graphics 3`.
[MP4](images/showcase/01-city-blast.mp4) · [still](images/showcase/01-city-blast.jpg)

[![A brick and timber wall blown out from behind](images/showcase/02-mayhem-wall-blowout.gif)](images/showcase/02-mayhem-wall-blowout.mp4)

**A wall blown out from behind.** Seven blasts through Voxel Mayhem's brick and timber wall: brick,
mortar and beams break by material, and the pieces fall and bounce against the static ground.
`voxel_mayhem_demo`, drawn by the gallery's restir-pt.
[MP4](images/showcase/02-mayhem-wall-blowout.mp4) · [still](images/showcase/02-mayhem-wall-blowout.jpg)

## The island

A generated island to break, gather and build with (`island_demo --renderer film`), with its HUD:
compass, hotbar and the pickaxe in hand.

| | |
|---|---|
| [![A meadow clearing under a boulder](images/showcase/03-island-clearing.jpg)](images/showcase/03-island-clearing.jpg) | [![Toadstools and the pickaxe on a hillside](images/showcase/04-island-pickaxe.jpg)](images/showcase/04-island-pickaxe.jpg) |
| A clearing: grass, a boulder, glowing lichen | Toadstools on the hillside, the pickaxe in hand |

## Santa Fe

The Sangre de Cristo mountains, generated, in voxels from 0.25 m underfoot to a horizon 130 km out:
`56-santa-fe`'s path-traced reference mode, with volumetric clouds, haze and snow. Each view sets
its own sun and sky (`SANTA_FE_SKY`).

| | |
|---|---|
| [![Sunset over the forest](images/showcase/05-santa-fe-sunset.jpg)](images/showcase/05-santa-fe-sunset.jpg) | [![Ponderosa foothills under high cloud](images/showcase/06-santa-fe-foothills.jpg)](images/showcase/06-santa-fe-foothills.jpg) |
| Sunset through the pines, low sun and pink cloud | Ponderosa and aspen foothills under high cloud |
| [![A snowy slope of spruce](images/showcase/07-santa-fe-snow-slope.jpg)](images/showcase/07-santa-fe-snow-slope.jpg) | [![Looking out from the crest](images/showcase/08-santa-fe-overlook.jpg)](images/showcase/08-santa-fe-overlook.jpg) |
| A spruce slope in snow, gold aspen beyond | From the crest: valleys of aspen to the plains |
| [![Snowfields in afternoon light](images/showcase/09-santa-fe-snowfields.jpg)](images/showcase/09-santa-fe-snowfields.jpg) | |
| Snowfields and the far ranges in late light | |

## The logo

[![The ProjectV logo, lit by its own letters](images/logo/projectv-logo-loop.gif)](images/logo/projectv-logo-loop.mp4)

**The logo, rendered by the engine.** Each voxel letter is a glowing back layer that pools its colour on
a plaster wall and a face in front that reads; film's emitters light the wall. `logo_demo`.
[MP4](images/logo/projectv-logo-loop.mp4) · [still, 3840x1600](images/logo/projectv-logo.png)

## The ultra-res diorama

A 1 mm voxel diorama, all of it at full detail (`ultra_res_demo --renderer film`): photogrammetry
boulders, roots and plants voxelized offline, a river, glowing crystals that light their
surroundings. Each is a 3.5 s glide; select one to play it.

| | |
|---|---|
| [![Lichen-red rock at twilight](images/showcase/10-ultra-lichen-twilight.jpg)](images/showcase/10-ultra-lichen-twilight.mp4) | [![The same rock in afternoon sun](images/showcase/11-ultra-lichen-afternoon.jpg)](images/showcase/11-ultra-lichen-afternoon.mp4) |
| Lichen on rock at twilight, glowing crystals | The same view in afternoon sun |
| [![A glowing crystal by a tree](images/showcase/12-ultra-crystal-meadow.jpg)](images/showcase/12-ultra-crystal-meadow.mp4) | [![A crystal reflected in water](images/showcase/13-ultra-crystal-water.gif)](images/showcase/13-ultra-crystal-water.mp4) |
| A crystal lights the meadow at night | Low over the river: the crystal's reflection |
| [![A layered cliff face](images/showcase/14-ultra-cliff.jpg)](images/showcase/14-ultra-cliff.mp4) | [![A sunny meadow behind a tree](images/showcase/15-ultra-meadow.jpg)](images/showcase/15-ultra-meadow.mp4) |
| A cliff of rock, moss and crystal in daylight | A flower meadow under the floating island |
| [![A macro shot past a crystal and a butterfly](images/showcase/16-ultra-butterfly-macro.jpg)](images/showcase/16-ultra-butterfly-macro.mp4) | |
| Macro: a pink crystal, grass stalks, a butterfly | |

## VR

The [VR sculptor](../examples/73-vr/README.md), on a Meta Quest 3 through [WiVRn](https://github.com/WiVRn/WiVRn), an
OpenXR runtime, on Linux. VR is the optional `xr` module ([reference](reference/xr.md)): OpenXR on Vulkan, each eye
drawn by film. Recorded from the window, which mirrors the left eye, on 2026-12-07.

[![Sculpting in VR: writing in the air, finishing a cat, carving a crater](images/showcase/17-vr-sculptor.gif)](images/showcase/17-vr-sculptor.mp4)

Writing "ProjectV" in the air, finishing a cat and its speech bubble, then carving a crater beside the pond with the
eraser. 1 cm voxels, painted and erased live with the controllers.

## How it works, in figures

Six diagrams drawn from the code and these docs ([sources and how to regenerate them](images/showcase/figures/README.md)).

| | |
|---|---|
| [![Engine layering](images/showcase/figures/01-engine-layering.png)](images/showcase/figures/01-engine-layering.svg) | [![A blob's tile table](images/showcase/figures/02-tile-table.png)](images/showcase/figures/02-tile-table.svg) |
| The modules and what each may include ([architecture](concepts/architecture.md)) | A blob's voxels as a tile table: region, block, brick |
| [![World loading levels](images/showcase/figures/03-world-lod.png)](images/showcase/figures/03-world-lod.svg) | [![The break pipeline](images/showcase/figures/04-break-pipeline.png)](images/showcase/figures/04-break-pipeline.svg) |
| What is loaded, at what level, by distance | A strike to its pieces, in the physics step |
| [![Networking](images/showcase/figures/05-networking.png)](images/showcase/figures/05-networking.svg) | [![A renderer folder](images/showcase/figures/06-renderer-folder.png)](images/showcase/figures/06-renderer-folder.svg) |
| Server-authoritative on the deterministic simulation | A renderer as a folder: render.json, resources.json, shaders |

## Earlier path-traced renders

Converted scenes drawn by an earlier path tracer.

| | |
|---|---|
| [![San Miguel hallway](images/Path_Trace_Renders/San_Miguel_Hallway.png)](images/Path_Trace_Renders/San_Miguel_Hallway.png) | [![Amazon Lumberyard Bistro at sunset](images/Path_Trace_Renders/Amazon-Lumberyard-Sunset.png)](images/Path_Trace_Renders/Amazon-Lumberyard-Sunset.png) |
| [![San Miguel hallway in sun](images/Path_Trace_Renders/San_Miguel_Hallway_Sun.png)](images/Path_Trace_Renders/San_Miguel_Hallway_Sun.png) | [![Sponza](images/Path_Trace_Renders/Sponza-Render-2048Volume.png)](images/Path_Trace_Renders/Sponza-Render-2048Volume.png) |
