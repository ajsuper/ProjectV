# 30 — Renderers

Four renderers, one scene, one camera. The comparison is the point: each answers "how should this
scene be lit" differently, and the only way to judge that is to put them side by side under
identical conditions.

The bundled scene is the **Sponza atrium** (`SponzaScene/`), voxelized with
[MeshVoxelizer](../20-mesh-voxelizer/).

Two scenes are built in code instead: `--scene material-room` (a room to compare materials in: glossy floor,
metal, mirror, a skylight) and `--scene lighting-test` (`light-room` is the same): six rooms on a yard, each one lighting
condition -- a skylight over a red, green, blue and yellow floor (colour bleeding), a room lit through one
window (bounce, leaks), a dark room with 24 coloured lamps moving through it (moving emitters: each lamp a
chunk the gallery moves every frame), a corridor of static ceiling lamps over a glossy floor, an open
courtyard (soft shadows, sky occlusion) and a hall with a mirror, a metal wall and a cyan emissive panel.
The camera starts in the street between the rows; each room's door opens onto it.

## A renderer here is data

A renderer is a folder under `renderers/` holding three things:

```
renderers/<name>/
    render.json      the pass order
    resources.json   the shaders, render targets and framebuffers
    shaders/         the fragment shaders, plus a fullscreen-quad vertex shader
    README.md        what it does and when to reach for it
```

`main.cpp` supplies the window, the camera, the scene, the per-frame uniforms and the **Gallery**
panel. Everything that makes one renderer differ from another lives in its folder. Adding another is
dropping in a directory and adding one entry to `buildRendererRegistry()`.

The panel (the dev layer: [The UI](../../docs/concepts/ui.md), F1 hides it) switches renderers and sets
the sun. A renderer is built the first time it is picked and kept, so switching back is instant and
keeps its history ([plan](../../docs/plans/gallery-ui.md)).

## The renderers

| Renderer | Lighting | Noise strategy | Notes |
|---|---|---|---|
| [restir-pt](renderers/restir-pt/) | two bounces through the materials, ReSTIR PT at 1/16 of the pixels | path reuse (reconnect / replay) + diffuse and specular denoised apart; ½-res G-buffer reconstructed, then accumulated | The default. Panel: the view, the final render or the raw output, post, fog, shafts, SSAO, bounces, reuse and its parts, denoise, reconstruction. `--restir-gi 2`: a quarter of the pixels. |
| [pt-reference](renderers/pt-reference/) | two-bounce path trace through the materials | accumulate; hard reset on camera or sun move | The ground truth: exact, slow, converges while parked. What the others are measured against. Panel: bounces (1-6), restart, frames accumulated. |
| [fast](renderers/fast/) | none — direct + screen-space AO | deterministic; TAA for AA only | Cheapest: half-resolution trace rebuilt to the window by face identity, then TAA. Panel: AO radius, intensity and power, its blur, TAA, the reconstruction. |
| [film](renderers/film/) | a soft sun; the sky, its occlusion traced, one ground bounce | one sky ray every other frame, accumulated on the surface and filtered; TAA | A finished look over correctness: restir-pt's frame without the paths, then a film's look (F2). Panel: the view, the sun's softness, the sky's tracing, reach and bounce, the contact AO, the post. |
| film-fast (film's folder, `film::makeLean`) | a soft sun; the sky from filtered SH probes; lamps flood-filled through the walls once at load | 12 probe rays a frame, a short history, a 5x5 same-surface filter; the lamps noise-free by construction; TAA | film's look at a fraction of its cost: what the headset draws (examples/73-vr, docs/plans/xr.md L1-L2). The lamps are fixed at load. |
| [ray-bench](renderers/ray-bench/), ray-bench-rq | none: camera, shadow and bounce rays, a pass each | none | Not a renderer to look at: the ray-query prototype's measure ([plan](../../docs/plans/ray-queries.md)). `ray-bench-rq` is the same rays asking for the RT cores (`pjvQueryRTCores`), on a device with ray queries; `--bench` times each kind. |

The gallery used to carry more: `reconstruction` (half-resolution tracing rebuilt from voxel face
identity; restir-pt's reconstruction is its descendant) and the demos' `voxel` renderer, removed from
the gallery on 2026-11-01. The voxel renderer lives on in `examples/shared/voxelRenderer`
(`MAYHEM_RENDERER=voxel ./voxel_mayhem_demo` draws with it).

`pt-reference` replaced the gallery's two older path tracers, `tree64` and `taa`, and `restir-pt` replaced
`restir` (ReSTIR GI), all on 2026-10-22: neither old path tracer knew about materials, and a reference
must shade what it checks the way the renderer it checks does. The material model all of them share is
the engine's `shaders/include/pjv_bsdf.sc`.

`--scene material-room` opens a room built in main.cpp for comparing materials: a checkered glossy floor,
a metal wall, a mirror panel, a red wall, a skylight and a window, a semi-glossy block, a white cube and a
lamp. See pt-reference's README for comparing restir-pt against the reference on it.


`GALLERY_HEADLESS=1` with `--bench` measures with no window: the passes as in a window, less the display pass
and the swapchain's present (about 1 ms at 2560x1440). For measuring while the screen is in use.
## How to build

```bash
cmake --preset dev
cmake --build --preset dev --target renderer_gallery
```

That builds every renderer's shaders too. All of them share the engine's voxel DDA
(`pjv_scene.sc`, on the shader include path automatically) and this example's own
`sharedShaders/` — the sun/sky model (with `pjv_path_light.sc`, the path tracers' version of it) — so they stay in step with each other and with the engine.

## How to run

```bash
cd build/examples/renderer_gallery
./renderer_gallery --renderer fast
```

```
--renderer <name>    which renderer to start on (default: restir-pt)
--scene <directory>  any folder holding a compose.json (default: SanMiguel), or material-room
--list               print the available renderers and exit
--look x,y,z,tx,ty,tz  start the camera at x,y,z looking at tx,ty,tz
--capture <prefix>   save frames 300-302 as <prefix>-<frame>.tga, then exit
```

For measuring: `GALLERY_CAPTURE_AT=4,8,16,300` captures those frames instead,
`GALLERY_SUN_STEP_AT=n` lowers the sun ~14° at frame n (how fast an image follows a change of light),
`GALLERY_OVERCAST=o` starts the sky that cloudy (0-1, the panel's slider), `GALLERY_SUN_SPEED=d` starts the
sun orbiting d degrees a second (negative the other way; the panel's slider, an orbit counts as a camera
move rather than a change of light, so the histories follow it instead of starting over each frame),
`GALLERY_WOBBLE=s` strafes the camera at s times walking speed, 8 frames right and 8 back, so it moves every
frame but stands at the `--look` pose on every 16th one (with the same jitter phase): those frames against
each other are flicker under motion, and against a still run's what motion costs, and
`GALLERY_SWITCH_AT=120:pt-reference,240:fast` switches renderer at those frames, as the panel does. An
unattended run hides the panel (`PROJV_DEV_UI_SHOWN=1` shows it, to capture it).

Selection is a flag rather than a prompt so the gallery can be scripted. A screenshot matrix or a
benchmark across all of them is a shell loop:

```bash
for r in $(./renderer_gallery --list | grep -oE '^  [a-z-]+'); do
    ./renderer_gallery --renderer "$r"
done
```

| Input | Action |
|-------|--------|
| `W` / `S` | Move forward / backward |
| `A` / `D` | Strafe left / right |
| `R` / `F` | Move up / down |
| `Shift` | Move four times as fast (the base speed crosses the scene in about ten seconds, at most 80 voxels a second) |
| Mouse | Look around while the cursor is captured: a click on the scene captures it, `Esc` frees it for the panel |
| Scroll wheel | Raise / lower the sun (also the panel's slider) |
| `H` | Re-frame on the scene |
| `C` | Print the camera's pose as the `--look`, `GALLERY_SUN` and `GALLERY_OVERCAST` that put it back |
| `F1` | Hide / show the panel: the renderer, its settings, the sun (height, orbit speed) and the overcast |

When the camera is stationary the accumulating renderers refine each frame. Movement, or a sun
change, resets accumulation in `pt-reference` and shortens the history in the reprojecting ones.

## A note on the bundled scene

`SponzaScene/` is a `.data` container **version 1**, which the current loader rejects — so it
parses, reports two components, and contains no geometry. The renderer will start and show an empty
frame, and says so at startup:

```
[WRN] Scene contains no chunks; the image will be empty.
```

Until it is re-voxelized, point `--scene` at something that loads:

```bash
./renderer_gallery --renderer fast --scene ../scene_previewer/scenes/SmallVox
```

See [docs/plans/known-latent-issues.md](../../docs/plans/known-latent-issues.md) for the full list
of affected assets.

## ProjectV features used

| Feature | Usage |
|---------|-------|
| **Core ECS** | `Application`, global resources, all four system stages |
| **Core paths** | `executableDirectory` — the binary enters its own directory so it runs from anywhere |
| **Core math** | `vec2`/`vec3`/`vec4`, `cos`/`sin` — camera direction and uniform packing |
| **Logging** | `info`/`warn`/`perf` via the spdlog wrapper |
| **Compose I/O** | `loadComposeFromDisk` |
| **GPU interface** | `createTexturesForScene`, `setTextureToData`, `destroyGPUData`, `GPUData` |
| **Manage resources** | `RendererSpecification`, `ConstructedRenderer`, `constructRendererSpecification` |
| **Disk I/O** | `loadRendererSpecification`, `loadShader` |
| **Render instance** | Window creation, active renderer, `shouldClose` |
| **Perform renderer** | `renderConstructedRenderer`, `setUniformToValue` |

## Third-party dependencies

- [stb_image](https://github.com/nothings/stb) — the blue-noise LUT (`LDR_RGBA_7.png`)
- [GLFW](https://www.glfw.org/) — window and input (via ProjectV)
