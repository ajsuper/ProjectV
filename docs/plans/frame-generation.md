# Frame generation (film, prototype)

Status: **prototype built** (2026-11-29). Asked for: a frame generator that works with film, using nothing
vendor-specific; with VR as a possible later goal.

## What it does

Every other displayed frame is **generated** instead of rendered: the last real frame's image (film's
`mbColor`, before the display chain) warped to the camera's newest pose, then put through the film chain
(`display_gen`) with fresh grain. A generated frame runs two passes (~1.4 ms at 2560x1440: framegen 1.0,
display_gen 0.34) where a real one runs forty (~15 ms), so a 60 fps renderer shows ~120 frames a second,
each with the camera where it is now.

```text
display:  real N   gen N+½   real N+1   gen N+1½ ...
passes:   all 40   framegen, display_gen (every other pass off: their targets keep frame N)
camera:   pose N   pose now  pose N+1   pose now
```

## Decisions

1. **Extrapolate, not interpolate.** Interpolating between two real frames holds frame N back until N+1 is
   done: a frame of latency, the thing frame generation in VR must never add. Extrapolating from the last real
   frame with the newest camera pose adds none -- it is what a headset runtime's reprojection does (asynchronous
   time warp, spacewarp). What it costs: what frame N did not see (disocclusions, past the screen's edge) is
   filled from its surroundings.
2. **Ours, in the renderer folder.** Vendor frame generation (DLSS, FSR 3) needs the swapchain and the native
   device, which bgfx owns. The warp is a fragment pass like any other: `framegen.frag`.
3. **The camera exactly, objects by their motion.** Each texel's world position (`gPos`) is projected through the
   new camera, so the camera's motion is exact for everything frame N saw. What moves by itself (a lamp) is
   carried on by its own screen motion: `gMotion` less the camera's part, times the generated frame's share of a
   real frame's interval (`filmFrameGen.x`).
4. **A backward search.** For each generated pixel, the real-frame texel that lands on it is found by fixed-point
   iteration (`x ← x + (y − where(x))`) from six starts (the pixel, its first-order source, four neighbours at the
   motion's reach). Converged sources compete on depth (the nearest is in front); with none, the farthest
   candidate fills the hole -- background, which is what a disocclusion reveals. `where(x)` is x plus its G-buffer
   texel's move, not the texel's point projected: the G-buffer is half resolution, its point up to two pixels
   from x, and the search did not converge on it. A start stops when it has converged, and a neighbour start that
   moves as the surface already found is skipped (3.1 -> 1.0 ms, the same image).
5. **Skipped passes, not a second renderer.** A generated frame switches off every other pass
   (`setPassEnabled`), so every history (ping-pong targets, film's frame count, the previous camera) stays
   frame N's. The gallery keeps the renderer's `drawnCamera` at the real frame's pose across a generated frame,
   counts film's frames in real frames only, and gathers the camera's moves over both.
6. **Vsync.** Two frames presented back to back are useless without it: the generated one would follow the
   real one by its 1.4 ms. `RenderInstance::setVsync` (the engine's reset flags were hard-coded off) puts them
   on successive refreshes.
7. **The glow moves with what casts it.** The display chain's bloom and halation are the real frame's, not
   warped. display_gen reads them from an offset framegen packs into genColor's alpha: the brightness-weighted
   move of the bright pixels round the source, not the pixel's own -- a halo pixel is the background's, which
   moves less than the nearer lamp casting it. (Unwarped, the glow stayed where the lamp was and dominated the
   error on an emissive view; with the pixel's own move it tore off the lamp's edge.)

8. **What is drawn where the camera is stays put.** A tool in hand is a chunk placed in front of the eye each
   real frame; warped as scenery it was left behind by the camera's turn and caught up on the next real frame,
   which read as lag. A program lists such components in `voxel_renderer::WithCamera`; `uploadPoses` sends
   their chunks' poses with w = 2, the G-buffer writes 1 to gMotion.z for them, and framegen leaves them where
   they are on screen (the island's pickaxe, chisel and block).

## As built (2026-11-29)

Checked against real renders: `GALLERY_WOBBLE=2` (the camera strafes 41 pixels a frame at 1280x720, much faster
than a half frame's step) and a capture of each frame with frame generation on and off. A generated frame
against the real render of its pose, on the Evertides Mall interior with its bright emissive panel:

| | mean \|difference\| (of 255) | 99th percentile | pixels off by > 24 |
|---|---|---|---|
| the previous real frame (no generation) | 10.1 | | |
| first build | 6.4 | 163 | 5.6% |
| + the glow read where its image was | 3.9 | 83 | 3.0% |
| + the glow moved with what casts it | 3.0-3.4 | 43-50 | 2.0-2.7% |

A still camera: the generated frame within 1.0 of the real one (the grain). Frames with generation off are the
renderer's as before (0.000 mean, the display pass split into display.sc for the two variants).

What is left is a band along the panel's silhouette (the half-resolution depth) and the uncovered sliver beside
it.

## Using it

`FILM_FRAMEGEN=1 ./renderer_gallery --renderer film`, or the film panel's "frame generation". It turns vsync
on. Best on a refresh rate at least twice the real frame rate (the monitor here is 144 Hz).

## Limits (the prototype's)

- The bloom and halation are frame N's, moved by the bright pixels' move round each pixel (decision 7): right for
  one lamp, an average where two at different depths share a pixel's surroundings.
- Depth is the half-resolution G-buffer's, so a silhouette's edge is placed to two pixels.
- Past the screen's edge the image stretches; VR would render with overscan.
- Pacing is vsync's alone: a real frame over two refreshes shows a generated one for two.

## Open questions

1. Interpolation as an option for the desktop, where a frame of latency may be worth fewer holes?
2. For VR: one real frame per eye pair at 45 Hz, generated frames from the headset's predicted pose -- or leave
   reprojection to the runtime (OpenXR's), and give it depth and motion vectors?
