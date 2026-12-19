# VR through OpenXR (xr/)

Status: **in progress** (on `main` since the 2026-12-06 merge; begun on branch `xr`, 2026-11-30). Asked for: ProjectV in a Meta Quest 3, wired, through
WiVRn on Linux; film as the renderer; "playability is very important" -- clarity and frame time first,
the lighting's extras (GI, the bounce) second.

## What is built

| Piece | Where |
|---|---|
| The Vulkan backend's hooks (since [vulkan-backend](vulkan-backend.md) V6; before, a bgfx patch): the runtime creates its `VkInstance`/`VkDevice` and names the GPU; a swapchain image wrapped as a texture and handed back as a colour attachment; (`setWindowNeverWaits`, the XR module only) a window image never waited for | `gpu::vk::setDeviceHooks`, `wrapImage`, `leaveInLayout`, `setWindowNeverWaits` (`src/graphics/gpu/vk_backend.h`) |
| A camera that rolls (`CameraView::up`) and an off-centre frustum (`CameraView::frustum`), on the CPU and in `pjv_camera.sc` (`pjvViewUV`, `pjvViewBasis`); zero keeps the old camera exactly | `camera_view.h`, `camera.cpp`, `pjv_camera.sc` |
| The XR module: `prepareXr` before `RenderInstance::initialize`, `installXr` after; `Headset` (eyes, hands, rig) in `world.ctx()` | `include/xr/xr.h`, `src/xr/xr.cpp` |
| An external frame output (a pass that writes the window writes an eye) | `RenderInstance::setFrameOutput` |
| `graphics::scaleReducedTargets`: a renderer's below-output targets shrunk, its output kept | `manage_resources.h` |
| Film in VR: eye cameras (`film::Frame::view`), per-renderer history, one exposure for both eyes (`film::shareExposure`), its G-buffer at a fraction of the eye (`film::Frame::renderScale`); film's world-space probe grid (`Settings::probeGrid`, from main) runs per eye, each eye's renderer its own atlas, and film-fast (`makeLean`) drops it | `examples/shared/film.h` |
| The example: the diorama or a compose folder, film or basic, fly/turn/teleport | `examples/73-vr` |

## Decisions

1. **WiVRn's OpenXR runtime, wired (adb reverse).** Monado-based, OpenXR 1.0 with `XR_KHR_vulkan_enable2`;
   SteamVR not needed. The program is an ordinary OpenXR app.
2. **The engine keeps its renderer; the runtime creates its device** (`XR_KHR_vulkan_enable2` through the
   Vulkan backend's hooks). The GPU is the runtime's (`xrGetVulkanGraphicsDevice2KHR`). The backend renders on
   the calling thread, so it and the runtime never use the queue at once. (On bgfx, until vulkan-backend V6:
   two hooks in a patch, and the GPU asked of bgfx by vendor and device id.)
3. **Each eye its own GPU frame and its own renderer.** A renderer's passes are views (0..62) and a
   view has one target a frame, so two eyes cannot share a frame; two renderers keep two histories (TAA,
   ReSTIR, the sky's accumulation) instead of one reprojected between eyes every frame.
4. **The output pass draws into the swapchain image** (since vulkan-backend V6). The image is wrapped as a
   backend texture through a UNORM view of the sRGB swapchain (made `MUTABLE_FORMAT`, so the display-ready bytes
   are stored as they are), acquired and waited for before the eye's frame, released after it, and left a colour
   attachment. (On bgfx, which cannot render into an image it did not create, each eye was copied with
   `vkCmdCopyImage`.)
5. **The window mirrors the left eye and never paces the headset**: drawn in the last eye's frame only, and
   without vsync the window never waits for one of its images; a frame with none free skips the window.
6. **Film's look, minus a camera's.** Barrel distortion, aberration, vignette, depth of field, motion blur and
   grain are off in a headset (its lens is real, and grain differs between the eyes); one exposure for both
   eyes, metered by the left.
7. **Sharp eyes over cheap light.** The eye image 60% of the runtime's (1858x1946), film's G-buffer a
   quarter of that (`--film-internal 0.25`, film's own 0.5), the light shafts off and half ReSTIR's neighbours;
   72 Hz asked for (`XR_FB_display_refresh_rate`).

## Measured (RTX 3070, Quilez Security, `PROJV_XR_SIMULATE=1`)

| | |
|---|---:|
| GPU, one eye (film, 1858x1946 over a quarter-size G-buffer) | 5.5 ms |
| Frame, both eyes and the window | 11.5 ms (budget at 72 Hz: 13.9); 12.0 with stereo reprojection |
| Before the window fix (FIFO, presented twice a frame) | 17.8 ms |

## Found on the way

- **bgfx's 128 framebuffers.** Two film renderers hold ~100, and a resize holds a renderer's old and new ones
  until the frame ends: the first eye's last few targets (the bloom chain) failed to be created, so those
  passes drew into the window -- one eye without bloom, the window flickering. `BGFX_CONFIG_MAX_FRAME_BUFFERS`
  was 512 under `PROJV_XR` until the Vulkan backend (no such limit) took XR over; a failed target is logged
  (`manage_resources.cpp`).
- **The rig in film mode.** The example applied its start (spawn and 10 units a metre) only for the basic renderer;
  film's eyes stood at the origin at 1 unit a metre, so a head's movement barely moved the camera (seen in the
  headset). Applied for both now.
- **Flat windows skipping frames.** The patch's never-wait acquire applied to every window without vsync, so the
  gallery built with `PROJV_XR` dropped frames whenever the compositor held its images: a high frame rate, a
  choppy image. It is opt-in now (`gpu::vk::setWindowNeverWaits`; on bgfx, the patch's), and only the XR module opts in.
- **`pickVoxel` and axis-aligned rays**: a ray with a zero component returns a bogus hit (NaN distance). Not
  fixed; the example tilts its spawn ray. Belongs in `known-latent-issues.md`.
- `renderer_gallery --bench` crashes on exit (segfault, floating-point exception) after its results.
  Not looked at.

## Debugging without a headset

`PROJV_XR_SIMULATE=1` draws two Quest 3 eyes every frame exactly as for a headset, with no OpenXR (the
backend's device made as for any program); `PROJV_XR_SIMULATE_SWAY=1` turns the head. `PROJV_XR_CAPTURE=<dir>` and SIGUSR1
write both eyes (and `PROJV_XR_CAPTURE_TEXTURES=<id,...>`, renderer textures) as PPMs. `VR_BENCH=1` (the
example) prints each pass's GPU time.

## Stereo reprojection (S1) -- built, to be judged in the headset

The eyes see nearly the same surfaces at the same moment, and film's lighting is mostly view-independent.
Each eye's TAA takes in the other eye's resolved image, reprojected through the surface, as a second
sample: twice the samples behind every pixel, for a sharper, cleaner image at the same cost.

- **A pass between reconstruct and resolve, added for VR only** (`film::addStereoPass` edits the
  specification before it is constructed; the gallery's film is unchanged). Its output replaces
  `reconstructed` as resolve's input, so resolve's own history carries both eyes.
- **Per pixel:** the surface's point (this eye's ray at the G-buffer's distance), projected into the other
  eye's camera; the other eye's resolved colour there, kept where its G-buffer saw the same surface (distance
  within a tolerance) and blended at up to half; less on glossy surfaces (their reflection differs between
  the eyes), none on water and mirrors.
- **The second eye uses the first's frame; the first uses the second's from last frame**, through the camera it
  was drawn with.
- **The eyes' samples complement each other:** the right eye's jitter and noise run 8 frames out of phase.
- Borrowed textures: the other renderer's latest `resolved` and `gPos`, aliased into this renderer's
  placeholders each frame (as the exposure is).

As built (`stereo.frag`, `film::addStereoPass`, `film::linkStereo`; `--no-stereo` turns it off; its surface check widened
with the sculptor, below): 0.19 ms an eye;
a frame 12.0 ms with it (11.5 without). At full weight (`VR_STEREO_WEIGHT=1`) each eye shows the other's image
with no doubled edge, so the reprojection is right; the mean brightness with and without differs by 0.3%. The
other eye is read with Catmull-Rom, not bilinear: the eyes take from each other every frame, and bilinear's
softening compounded visibly. What it buys is a cleaner image in motion -- a still view converges either way --
and that is for the headset to judge.

## P1, L1, F1 -- built (2026-11-30), to be judged in the headset

Seen in the headset: a quarter-size G-buffer under a 60% eye (465x487 under 1858x1946) is far too soft and
unstable -- film's reconstruction and TAA are built for 2x, not 4x, and in a headset the history is always
"moving". At film's own ratio (0.5 of the eye) it "looks very very good" but costs twice the frame. So:

- **P1, the eye's output pass (sharpening).** One pass per eye in the XR module, between the renderer's image and
  the swapchain copy: contrast-adaptive sharpening (CAS, Lottes), on for every renderer. Foveation's unwarp
  (F1) is the same pass.
- **L1, film's lean light for VR.** The sky from the probes (their SH visibility at the surface), the sun
  through the soft shadow, the contact AO; no ReSTIR GI chain, no screen-space reflection and its trace, no sky
  filters. The time it saves buys back film's own 0.5 G-buffer ratio.
- **F1, foveation in the camera.** `CameraView::foveation` (k): the image's coordinate along each axis is
  `atan(k * tangent)`, normalised across the frustum, instead of the tangent itself -- dense round the eye's
  forward axis (not the image centre: the frustum is off-centre), sparse at the edges. In `pjvFrustumRay` /
  `pjvFrustumUV` and their CPU twins, so every pass, the motion vectors and the stereo pass stay consistent with
  no pass changed. The eye renders a smaller warped image; P1 unwarps it.

As built, measured (simulated headset, Quilez Security, 60% eyes, film's G-buffer at its own 0.5 of the eye):

| | One eye (GPU) | Frame |
|---|---:|---:|
| Film's full light | 9.9 ms | 22.4 ms (misses 72 Hz) |
| Lean light (L1) | 6.9 ms | 14.0 ms |
| Lean and foveated (k = 1: drawn at 1389x1470, the centre as dense as 1858x1946) | 4.7 ms | 10.3 ms |
| The same at 70% eyes | 5.9 ms | 12.1 ms |

- **P1** `xr_output.frag` (an engine shader), drawn in view 62 after the renderer's passes, from the eye's
  source texture into its swapchain-sized one; `Options::sharpen`, 0.5 by default. Visibly crisper edges, no
  halos.
- **L1** `film::makeLean` takes thirteen passes out of the graph and puts `composite_lean.frag` in composite's
  place; `film::leanSettings` starts the probes' rays at the surface. The lean image shows more surface detail
  than the full one, with some speckle from the probes. Emitters glow but light nothing.
- **F1** `CameraView::foveation` (a twelfth camera uniform, `pjvCameraFoveation`), `pjvFoveatedTangent` /
  `pjvFoveatedCoord`; the stereo pass projects into the other eye with its foveation. A foveated eye unwarped
  matches the plain one edge for edge. Unit tests: round trips at k = 0, 1, 2; the edges kept; denser in, sparser
  out.

- **L1, the noise (seen in the headset: "way way too noisy").** The sky probes were it -- the contact AO was clean,
  the sun deterministic: 4 rays a probe a frame, a 32-frame history a moving head keeps resetting, so each 8x8 tile
  took its own patch of light. Lean mode now traces 12 rays a probe a frame (`Settings::probeRays`), keeps 8 frames
  (`Settings::probeHistory`), and `probe_filter.frag` averages each probe with its 5x5 neighbours on the same
  surface before `composite_lean` reads them: smooth, lower-fidelity sky light, little history. +0.5 ms an eye
  (5.2 ms; a frame 10.7 ms simulated).

The example's film defaults: 60% eyes, `--film-internal 0.5`, lean, foveation 1, sharpening 0.5, stereo.

## L2, the emitters' light; film-fast -- built (2026-11-30)

Seen in the headset: the lean light looks "very good", but lamps lit nothing, and the first fix (an unshadowed
grid) lit through walls. Asked for: a flood fill that respects walls, and the lean light as a renderer of its own.

- **film-fast** is film with `film::makeLean` and `film::leanSettings`: a gallery renderer (`--renderer film-fast`,
  built from film's folder) and the VR example's default (`--renderer film` is film's own light; `--full-light`
  is gone).
- **The flood light** (`examples/shared/film_flood.h`), built once at load on the CPU, read by `composite_lean`:
  - a 384x64x384 grid over the lights and their reach (160 of the lights' voxels: 16 m in Teardown's maps);
  - each cell's walls a 4x4x4 mask of which sub-cells hold any voxel, from the tile tables' boxes;
    between two cells, the light passes through the share of the 4x4 columns, centre to centre, that meet no
    solid sub-cell;
  - per light (merged a cell each), out along straight lines -- each cell takes its light from its neighbours
    toward the light -- so walls cast coarse shadows; then two forward-and-back flood-fill sweeps losing 45% a
    cell, so light bends round corners and through doors as a bounce would;
  - a light shines from its exposed faces (the emitter scan's counts a side): radiance x the faces' area projected
    toward the cell / (pi d^2), faded at the reach, times the flood; stored RGBA16F, the layers tiled in a
    3072x3072 atlas. A lamp on a wall sends nothing into it.
  - close lamps per pixel: the grid cannot hold a lamp's falloff within a 1.3 m cell (it read dim beside film), so
    the light within 0.5-1.5 cells of a lamp (the lights merged a sub-cell each, the 4,095 brightest) leaves the
    grid smoothly, and each cell lists its four brightest such lamps (RGBA16: index, the flood's openness);
    composite_lean adds them at the pixel's distance through its normal -- so the far side of a thin wall, facing
    away, gets none. Quilez Security: 2,954 lamps listed; no change in frame time measured.
- Quilez Security: 3,414 lights (1,122 cells), cells of 13.2 units; the walls 0.5 s, the flood 0.1 s. Pools of
  lamp light stop at walls; lit rooms show through their windows. No cost a frame beyond the lookup.
- Limits: the lights are fixed at load (a moved or broken lamp keeps its light until the next load); a cell is
  ~1.3 m in that map, so the grid's (far) light still leaks about a cell past a thin wall; no ground bounce (film
  has one).
- Editing (not built): the walls are per cell and each lamp's flood is separate, so an edit can be redone
  locally -- the masks of the cells the edit's box touches, then only the lamps whose reach covers it (their old
  light taken off the sum, their new added; ~0.1 ms a lamp), and the changed tiles re-uploaded -- on a worker,
  swapped in a frame or two later. Lamps that move (doors, debris) need the same, every time they move.
- Debug: `FILM_VIEW`/`VR_FILM_VIEW` 4 (the sky view) shows, in lean mode, all the light but the sun.

Later: porting the remaining renderers' cameras.

## Sculpt (S2..S7) -- S2..S7 built (2026-12-04); S7's Windows job waits for its first CI run; then `xr` merges into `main`

Asked for: "a sculpt program, where there is a voxel brush in one hand, a voxel eraser in the other, and some
basic menus for changing brush colour and size"; in the sandbox's arena; the controllers drawn as voxels; and,
before the merge, docs, Windows CI, a self-test and install rules.

### Decisions

1. **73-vr becomes the sculpt program.** The diorama goes; the arena (`16-sandbox/scene`, staged beside the binary)
   is where it starts. A compose folder on the command line still loads instead (a Teardown map to sculpt in).
   Flat, without a headset, it still opens from a fixed camera, as now.
2. **The sculpture is its own component**, an empty loose chunk at 2.5 cm voxels (40 to the metre; the arena's are
   1 m) placed in the arena's middle; an edit past its cube turns it into a grid (`updateScene` already does). The
   arena is `locked` and is neither painted on nor erased: the eraser cannot dig the floor out from under you.
3. **Edits through the edit queue**: `queueVoxelAdd` / `queueVoxelRemove`, `updateScene`, `flushSceneUpdates` --
   the engine's path, so palette interning, grid growth and the tile tables are its. A stroke is a sphere stamped
   at the tool's tip each frame, and along the segment from last frame's tip (spaced at a third of the radius) so a
   fast hand leaves a line, not dots. Only voxels whose state changes are queued.
4. **Right hand brush, left hand eraser, both on the trigger.** Each tool's tip is a fixed distance out along the
   controller's aim (8 cm): you see what you touch. Each has its own radius, 1 to 32 voxels (2.5 to 80 cm).
5. **Voxel hands**: each controller is a small loose chunk -- a handle, and at the tip a sphere of the tool's
   radius, the brush's in its colour, the eraser's as a hollow lattice -- moved every frame with
   `updateChunkHeader` (no blob traffic). A size or colour change rebuilds that chunk only. Hands are skipped by
   picking and are not part of the sculpture.
6. **The menu is voxels too**, a panel over the left hand, opened with Y: a 4x4 grid of colour swatches, a row of
   sizes, Undo, and Clear. The right hand's aim ray (a thin line of voxels to what it points at) picks with the
   trigger, which does not paint while the menu is open. Voxels, not RmlUi: every renderer and both eyes already
   draw them, with no texture in the world to add to the renderers.
7. **Undo**: each stroke keeps the voxels it changed and what they were (B undoes, the menu's Undo too), 32
   strokes deep.
8. **Locomotion keeps the sticks and loses the trigger**: left stick flies (as now), right stick x turns; right
   stick y is the brush's size, and the left stick, pushed while the left grip is held, rises and sinks. Teleport
   goes (the trigger is the brush). A / X back to the start, as now.
9. **A self-test with no headset** (`VR_SELFTEST=1` with `PROJV_XR_SIMULATE=1`): scripted hands (`xr::Headset`'s
   hands written by the test before Update) draw a stroke, erase half of it, open the menu, pick a colour and a
   size, undo; each step checked against the sculpture's voxel count and colours; the exit status says. The stroke
   rasterisation (sphere, segment, changed-only) is a header the unit suite tests on its own.
10. **Windows**: `PROJV_XR` off must change nothing there (CI's existing jobs); with it on, the module builds with
    MSVC (Vulkan SDK in CI, a second job), nothing run. **Install rules**: `projv_xr` exported with the library,
    the config package finding OpenXR and Vulkan when the module was built in.

### Milestones

| | What | Checked by |
|---|---|---|
| S2 | Arena, the sculpture component, brush and eraser strokes (no hands drawn yet) | unit tests (stroke rasterisation); simulated run |
| S3 | Voxel hands and the aim ray | simulated capture; headset |
| S4 | The menu: colours, sizes, undo, clear; stick shortcuts | self-test |
| S5 | `VR_SELFTEST` | `PROJV_XR_SIMULATE=1 VR_SELFTEST=1 ./vr` |
| S6 | Docs: `reference/xr.md`, `examples/README.md`, the build page's `xr` preset, `pickVoxel` in known-latent-issues | `ctest -R docs` |
| S7 | Install rules; Windows (MSVC job with `PROJV_XR`) | `cmake --install`, CI |

Then `xr` merges into `main` (it is on `main`'s tip now).

### As built (S2..S5)

- `examples/73-vr/sculpt.h`: the sculpture (`Sculpture`: stamp, segment, strokes, undo, clear), the menu's layout,
  hit test and voxels, the tools' and handles' voxels, and `diff` -- pure CPU, `tests/unit/test_vr_sculpt.cpp` (eleven
  cases, one through the edit queue on a sculpture that outgrows its chunk toward negative coordinates).
- The example: `Sculptor` in `world.ctx()`, "sculpt" in Update. Every model (each hand's handle and tool, the menu,
  the pointer) is a component of its own, its voxels changed by `diff` and placed by `setComponentTransform` every
  frame; hidden is empty, not moved away.
- Changed from the decisions: a tool is **three rings** (64 voxels across, scaled), not a dotted shell -- at 30 cm a
  shell's dots were 4 cm cubes in front of the eyes; the eraser's size is the menu's only (no stick of its own); flying
  is 3 m/s, not 30 (a sculptor's scale, not a map's).
- `VR_SELFTEST=1` (with `PROJV_XR_SIMULATE=1`): 20 checks, exit status 0 when all pass, with basic and film-fast.
  `PROJV_XR_CAPTURE=<dir>` saves both eyes with the menu open (`VR_SELFTEST_CAPTURE_LATE=1`: after the second stroke).
- Measured (RTX 3070, simulated headset, film-fast, 60% eyes): a frame 8.3 ms average, 8.8 worst, while a 30 cm
  brush strokes -- the edits and their upload fit; the open question below is answered.
- Then, from the headset: **1 cm voxels**, not 2.5 cm (finer to sculpt; the sculpture's chunk 64 across). The menu's
  four sizes keep their world sizes (3.75, 7.5, 15, 30 cm: 3.75 to 30 voxels); the stick's brush stops at 40 voxels
  (40 cm) -- an 80 cm brush would be 2 million voxels a stamp. A moving stroke stamps only its leading edge: each
  sphere visits the voxels outside the one before it (a unit case checks it fills what whole spheres would). The
  self-test's 30 cm stroke: 9.4 ms average. No stutter in the headset.
- **Ghosts beside the hand tools**, seen in the headset, gone with `--no-stereo`: the stereo pass checked the other
  eye's surface at one half-resolution G-buffer texel while reading its colour over a 4x4 window-resolution kernel,
  so an edge's other side came through, a few centimetres to the side of a near object, and the eyes kept it
  alive by taking it from each other. It now checks every G-buffer texel under the kernel, and this eye's own 2x2
  round the pixel; a capture matches `--no-stereo` at the edges, the frame's cost unchanged.
- **A starting island** (asked for after: "a small map ... in the editing voxels ... full voxel volume"): `terrain.h`
  generates a floating island 2.4 m across in the sculpture's own voxels, solid through -- grass hills with a sand
  coast, rock on the steep, a pond, nine trees; dirt, then stone to a rough underside 70 cm deep. 1.73 million voxels,
  made and queued in 1.2 s at start; ahead of the spawn, its rim at 85 cm. `Sculpture::load` sets it outside any
  stroke: undo cannot take it, Clear can (and undoing Clear brings it back). `--empty` starts without it; so does the
  self-test, whose checks count from nothing. 72 Hz in the headset with it.

### As built (S6)

`docs/reference/xr.md` (the module, its environment variables; the link checker's `MODULE_PAGES` has `xr`); the
rows for what the engine gained -- `graphics.md` (`setFrameOutput`, the GPU ids, `scaleReducedTargets`,
`setBasicRendererUniforms`, twelve camera uniforms), `data-structures.md` (`CameraView`'s `up`, `frustum`,
`foveation`), `shader-library.md` (`pjv_camera.sc`'s frustum and foveation functions); `examples/73-vr/README.md` and
its row in `examples/README.md`; the `xr` preset and `PROJV_XR` in `getting-started/build.md` and `AGENTS.md`;
`pickVoxel`'s NaN in `known-latent-issues.md` (39).

### As built (S7, install)

`PROJV_XR` installs: the guard that refused `PROJV_INSTALL` is gone (and the `xr` preset no longer turns install
off). A fetched OpenXR loader installs itself (`lib/cmake/openxr/OpenXRConfig.cmake`, the library), as the vendored
dependencies do, and `ProjectVConfig.cmake` finds `Vulkan` and `OpenXR` when the module was built in. Checked
with a consumer project against an install in a scratch prefix: it configures, `PROJV_XR` reaches it, it links the
installed loader and runs. Getting there showed that no submodule install can be consumed today, xr or not (ENet
and RmlUi missing from it): known-latent-issues 40.

### As built (S7, Windows) -- written, not yet run

A `windows-xr` preset (`windows` with `PROJV_XR` and the examples) and a third job in
`.github/workflows/windows.yml`, `xr`: Vulkan's headers and loader from vcpkg beside GLFW, OpenXR's loader fetched,
the `vr` target built with MSVC, nothing run. For it, `xr.cpp` keeps `SIGUSR1` (capture) to platforms that have it
-- Windows has none; `PROJV_XR_CAPTURE` says so there -- and `projv_xr` gets `NOMINMAX` and `WIN32_LEAN_AND_MEAN`
as `projectV`'s sources do. CI runs on a push or pull request to `main`: the job's first run is the check.

### Open (sculpt)

- Save and load a sculpture (compose.json beside the binary)? Not asked for; small to add after S4.
- ~~Does each frame's `flushSceneUpdates` during a stroke fit 72 Hz with film-fast?~~ Yes (as built, above).
- To be judged in the headset: the panel's place over the left grip, the tip's 8 cm, the sizes, how strokes feel.

## Open questions

- Is the window worth a present at all in the headset, or should it be a key away?
- Frame generation (`frame-generation.md`) as a fallback below 72 Hz: its previous-camera math is not ported.
