# 56 — Santa Fe

The Sangre de Cristo at Santa Fe as a quality reference: [55-mountains](../55-mountains/)' world, drawn by a slow,
progressive renderer of its own (`renderer/`: soft sun shadows, traced sky light and a bounce, volumetric clouds and
haze, smooth rock, the far field as terrain with trees), with brush-grown trees and boulders, meadows, flowers and
snow, and every feature a switch in the panel (`F1`) -- to find out what an optimised version needs. Plans:
[`docs/plans/santa-fe-reference.md`](../../docs/plans/santa-fe-reference.md) (this fork),
[`docs/plans/mountains-santa-fe.md`](../../docs/plans/mountains-santa-fe.md) (the world).

You start on the Plaza, 2,130 m up, looking east: a piedmont of juniper and pinyon, foothills of
ponderosa, and 15 to 20 km off a crest at 3,800 m with snow on its north faces and cirques under its
summits. West across the Rio Grande the Jemez is a blue band 60 km away; the Sandias stand 70 km to
the south-west. The world generates around you for the first seconds (longer on a first run, while the trees
are grown and cached).

## Build and run

```bash
cmake --build --preset dev --target santa_fe santa_fe_lab -j$(nproc)
cd build/examples/santa_fe && ./santa_fe
```

| Input | Action |
|---|---|
| `W` `A` `S` `D` | Walk (the character); fly when flying |
| `Space`, `Shift`, `Ctrl` | Jump, run, creep (walking); x20, x0.1 (flying) |
| `R` / `F` | Up / down (flying) |
| `F1` | The Santa Fe panel: modes, feature switches, knobs, weather, "print camera" |
| Mouse | Look (`Esc` releases the cursor, a click captures it) |
| `G` | Walk / fly |
| `[` `]`, `,` `.` | Lower / raise the sun; turn it |

| Environment | |
|---|---|
| `SANTA_FE_MODE` | `optimized` (default), `reference` (everything at full quality) or `realtime` (60 fps at 1080p on an RTX 3070) |
| `MOUNTAINS_CAMERA` | `plaza` (default), `atalaya`, `baldy`, `aerial`, `forest`, or `x,z,above,yaw,pitch` (m and radians; yaw 0 is east). `SANTA_FE_CAMERA_ABS=1`: the third number is the height, not the height above the ground |
| `MOUNTAINS_SUN`, `SANTA_FE_MOON` | `azimuth,elevation`, degrees, azimuth clockwise from north |
| `SANTA_FE_WEATHER` | `clear`, `scattered`, `overcast` or `storm` (the panel's presets) |
| `SANTA_FE_SKY` | The sky as the panel left it: clouds, rain, haze, fog and exposure, 17 numbers, as "print camera" prints them beside `MOUNTAINS_CAMERA`, `MOUNTAINS_SUN` and `SANTA_FE_MOON` |
| `MOUNTAINS_SEASON` | `october` (default: gold aspens, rust oak) or `november` (bare, more snow) |
| `MOUNTAINS_SEED` | The world |
| `MOUNTAINS_RINGS`, `MOUNTAINS_VOXEL_RINGS`, `MOUNTAINS_N` | How many rings (12), how many of them are voxels (6, from 0.125 m; the rest are heightfields), and how many voxels from a ring's centre to its edge (512) |
| `SANTA_FE_WINDOW` | The window's size, `WxH` (1600x900); captures and the bench run at it |
| `MOUNTAINS_CAPTURE` | Save a screenshot once everything has generated, then exit (`MOUNTAINS_CAPTURE_FRAMES=n`: the n frames after it too; `SANTA_FE_SAMPLES`: frames accumulated, 256) |
| `MOUNTAINS_FLY`, `MOUNTAINS_FLY_SECONDS` | Fly straight ahead at this many m/s, for this long (whether streaming keeps up) |
| `SANTA_FE_BENCH` | GPU ms with each feature off in turn, then exit: `1` every case, `optimized` the optimized preset's, `preset` that one case with its passes (an A/B of a shader change) |
| `SANTA_FE_FRAMES=1` | Every frame's wall and GPU time from 5 s in: percentiles and hitches at exit |
| `SANTA_FE_RAW=1` | The scene's linear light times the exposure, sRGB-encoded, nothing else: a meter (with `MOUNTAINS_EXPOSURE` low) |
| `MOUNTAINS_AIR`, `MOUNTAINS_EXPOSURE` | The air (`density,haze,g,multiple`) and the exposure, for tuning |
| `SANTA_FE_OFF`, `SANTA_FE_OFF2`, `SANTA_FE_FLAGS`, `SANTA_FE_FLAGS2` | Feature bits off (or set outright), for measuring; `SANTA_FE_SCALE` the render scale |
| `SANTA_FE_NO_LEAN`, `SANTA_FE_NO_SSAO`, `SANTA_FE_NO_RECON`, `SANTA_FE_SHADOW_VOXELS`, `SANTA_FE_SHADOW_LOD`, `SANTA_FE_SHADOW_PROPS`, `SANTA_FE_SHADOW_DEBUG` | Parts of the trace, the AO and the shadow rays, for measuring (`main.cpp`'s header) |
| `MOUNTAINS_BRUSH_TREES=0`, `MOUNTAINS_PROPS=0` | The procedural trees instead of the brush-grown ones; no boulders or plants |
| `MOUNTAINS_RENDERER=basic` | The engine's basic renderer instead of `renderer/` |

`./santa_fe --bench` generates every ring around the camera with no window and reports the time and memory per
ring. `./santa_fe --selftest` generates, flies 5 km and back, and checks for holes, stray cells and leaks (exit code
0 when it passes). `./santa_fe_lab` draws the landform in 2D in seconds -- relief maps, profiles and panoramas from
the Plaza -- and prints elevations at reference points against their real values; `--check` measures how well each
ring agrees with the next.

## How it works

**The ground** (`include/mountains/landform.hpp`) is a function of position: a base falling toward the
Rio Grande; ranges, a volcanic dome, hill masses and a basalt mesa field laid out like Santa Fe's
surroundings; erosion as gullies octave by octave, each following the slope the octaves before it left;
detail; cirques; the river's gorge. Erosion is chaotic, so the slope each octave follows is read from a
lattice every caller shares: a 0.125 m ring and a 256 m ring agree on where every valley is.

**The rings** (`main.cpp`, `include/mountains/columns.hpp`). Twelve, the first six a `SceneGrid` each of 64^3
chunks, voxels doubling ring to ring (0.125 m to 4 m, to about 2 km); past them six heightfield rings, the
ground as a smooth surface the renderer marches, to 131 km. Voxels double ring to ring, so a voxel is about the same few pixels wide at every distance and the cost
grows with the log of the distance. A ring moves a cell at a time with the camera; it generates the hole
under the finer ring too, and hides it only once the finer ring has the ground there, so nothing is ever
missing while it streams. Columns are generated on a pool of threads: the ground sampled a voxel column
at a time, filled to just below its lowest neighbour, trees stamped in, tile tables built.

**Trees** (`include/mountains/trees.hpp`) stand on a world grid by the canopy cover and the elevation
band: junipers and pinyons low, ponderosa, fir and spruce up the slopes, aspen. Drawn as voxels where
voxels are 2 m or less; beyond, a canopy voxel stands up off the ground.

**The renderer** (`renderer/`) started as 55's -- the gallery's [fast](../30-renderers/renderers/fast/) with an
analytic atmosphere -- and is built for the look, not the frame time: a half-resolution trace reconstructed per
voxel, soft sun shadows and AO traced and filtered, the sky's light and a bounce traced, volumetric clouds with a
shadow map, glints and sheen reflected, light shafts, bloom, and the far field marched as terrain with its trees
(`include/mountains_far.sc`). The presets (`SANTA_FE_MODE`) and the panel switch each part; `SANTA_FE_BENCH`
prices them. Its passes are listed, with what each reads, in `renderer/render.json`.

## Files

```
main.cpp                      the rings, streaming, the camera, the renderer's uniforms
include/mountains/landform.hpp   the ground
include/mountains/surface.hpp    materials: what the ground is made of, by elevation, slope and aspect
include/mountains/columns.hpp    one column of a ring as chunks
include/mountains/trees.hpp      procedural trees
include/mountains/brush_trees.hpp   trees grown by the scene editor's tree brush (Lua), cached beside the binary
include/mountains/props.hpp, placement.hpp   boulders, plants and where they stand
renderer/                     render.json, resources.json, shaders/, include/ (sky, atmosphere, clouds, far field)
tools/lab.cpp                 santa_fe_lab
```
