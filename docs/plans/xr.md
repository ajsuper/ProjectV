# VR through OpenXR (xr/)

Status: **in progress** (branch `xr`, 2026-11-30). Asked for: ProjectV in a Meta Quest 3, wired, through
WiVRn on Linux; film as the renderer; "playability is very important" -- clarity and frame time first,
the lighting's extras (GI, the bounce) second.

## What is built

| Piece | Where |
|---|---|
| bgfx patch: the runtime creates bgfx's `VkInstance`/`VkDevice`; a texture's `VkImage` and its tracked layout; without vsync, `MAILBOX` before `FIFO`, and (`setWindowNeverWaits`, the XR module only) a window image never waited for | `cmake/patches/bgfx-vulkan-hooks.patch`, applied when `PROJV_XR` |
| A camera that rolls (`CameraView::up`) and an off-centre frustum (`CameraView::frustum`), on the CPU and in `pjv_camera.sc` (`pjvViewUV`, `pjvViewBasis`); zero keeps the old camera exactly | `camera_view.h`, `camera.cpp`, `pjv_camera.sc` |
| The XR module: `prepareXr` before `RenderInstance::initialize`, `installXr` after; `Headset` (eyes, hands, rig) in `world.ctx()` | `include/xr/xr.h`, `src/xr/xr.cpp` |
| An external frame output (a pass that writes the window writes an eye) and the GPU bgfx asks for | `RenderInstance::setFrameOutput`, `gpuVendorId` |
| `graphics::scaleReducedTargets`: a renderer's below-output targets shrunk, its output kept | `manage_resources.h` |
| Film in VR: eye cameras (`film::Frame::view`), per-renderer history, one exposure for both eyes (`film::shareExposure`), its G-buffer at a fraction of the eye (`film::Frame::renderScale`) | `examples/shared/film.h` |
| The example: the diorama or a compose folder, film or basic, fly/turn/teleport | `examples/73-vr` |

## Decisions

1. **WiVRn's OpenXR runtime, wired (adb reverse).** Monado-based, OpenXR 1.0 with `XR_KHR_vulkan_enable2`;
   SteamVR not needed. The program is an ordinary OpenXR app.
2. **bgfx keeps its renderer; the runtime creates its device** (`XR_KHR_vulkan_enable2` through two hooks).
   The GPU is the runtime's: found first through a throwaway instance, then asked of bgfx by vendor and
   device id. bgfx runs single-threaded (`renderFrame` before `init`), so it and the runtime never use the
   queue at once.
3. **Each eye its own bgfx frame and its own renderer.** A renderer's passes are bgfx views (0..62) and a
   view has one target a frame, so two eyes cannot share a frame; two renderers keep two histories (TAA,
   ReSTIR, the sky's accumulation) instead of one reprojected between eyes every frame.
4. **Copy, not render, into the swapchain.** bgfx cannot render into an image it did not create
   (`overrideInternal` is a stub under Vulkan); each eye renders into a bgfx texture that is copied
   (`vkCmdCopyImage`, sRGB swapchain, the same bytes) into the swapchain image on bgfx's queue.
5. **The window mirrors the left eye and never paces the headset**: drawn in the last eye's frame only, and
   without vsync bgfx never waits for one of its images (the patch); a frame with none free skips the window.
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
  is 512 under `PROJV_XR`, and a failed target is now logged (`manage_resources.cpp`).
- **The rig in film mode.** The example applied its start (spawn and 10 units a metre) only for the basic renderer;
  film's eyes stood at the origin at 1 unit a metre, so a head's movement barely moved the camera (seen in the
  headset). Applied for both now.
- **Flat windows skipping frames.** The patch's never-wait acquire applied to every window without vsync, so the
  gallery built with `PROJV_XR` dropped frames whenever the compositor held its images: a high frame rate, a
  choppy image. It is opt-in now (`bgfx::setWindowNeverWaits`), and only the XR module opts in.
- **`pickVoxel` and axis-aligned rays**: a ray with a zero component returns a bogus hit (NaN distance). Not
  fixed; the example tilts its spawn ray. Belongs in `known-latent-issues.md`.
- `renderer_gallery --bench` crashes on exit (segfault, floating-point exception) after its results.
  Not looked at.

## Debugging without a headset

`PROJV_XR_SIMULATE=1` draws two Quest 3 eyes every frame exactly as for a headset, with no OpenXR (bgfx's
Vulkan created directly); `PROJV_XR_SIMULATE_SWAY=1` turns the head. `PROJV_XR_CAPTURE=<dir>` and SIGUSR1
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

As built (`stereo.frag`, `film::addStereoPass`, `film::linkStereo`; `--no-stereo` turns it off): 0.19 ms an eye;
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

## Open questions

- Is the window worth a present at all in the headset, or should it be a key away?
- Frame generation (`frame-generation.md`) as a fallback below 72 Hz: its previous-camera math is not ported.
