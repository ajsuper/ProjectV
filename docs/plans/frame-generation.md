# Frame generation (film, prototype)

Status: **prototype built** (2026-11-29); **finishing proposed** (2026-12-06): F1-F6 in "Finishing", with
measurement gates and what the user judges by eye. Asked for: a frame generator that works with film, using nothing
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

## Finishing (proposal, 2026-12-06)

Where it is used today: the gallery (`FILM_FRAMEGEN=1`, off by default), and the island demo, **on by default**
with film (`Drawing::filmSettings`, off for captures and the self-test; its Graphics menu toggles it). The code:
`examples/shared/film.h` (`FrameGenerator`, `beginGenerated` / `endGenerated`), film's `framegen.frag` and
`display_gen.frag`, `RenderInstance::setVsync`, `voxel_renderer::WithCamera`. Restir-pt has none. VR leaves it
out ([xr.md](xr.md): its previous-camera math is not ported).

**Finished means:** a generated frame a player does not notice as one, at a cost and latency that make it worth
having on, and a rule for where it is on.

| Area | What is wrong or unknown today | Measured by | Judged by the user |
|---|---|---|---|
| Disocclusion | Holes are filled from the farthest converged candidate: right for a background, smeared where the revealed thing is a mid-ground surface | Error in the uncovered region against the real render (the wobble harness, below) | Edges of things the camera passes, in motion |
| Silhouettes | Depth is the half-resolution G-buffer's (`gPos` at scale 0.5): a band along edges, placed to two pixels | Width of the error band at silhouettes; p99 error | Shimmer on edges while strafing |
| Thin features | Grass, leaves, twigs, a pickaxe handle: a texel's half-resolution depth stands for several surfaces | Error on the island's grass and canopy views | Grass and leaves while walking |
| Moving objects | Carried on linearly by `gMotion` less the camera's part: a body that turns or stops (a falling block landing, a butterfly turning, wind sway) overshoots | Error on a scene with moving bodies (the island while breaking: pieces, debris, falling leaves) | Breaking things, wind |
| Screen edge | The image stretches past the edge; a fast turn shows it | Error in the outer 5% | Fast mouse turns |
| UI | The UI host (RmlUi, the dev layer) draws after the renderer on every displayed frame, so it is never warped -- **unverified** on the island's HUD and menus | A capture of a generated frame with the HUD; a menu open | Nothing, if verified |
| Latency | Extrapolation adds no frame, but vsync is forced on; the pose a displayed frame shows has never been measured | Input-to-present age of the camera pose per displayed frame, real and generated, vsync on and off | Mouse feel with it on against off |
| Pacing | A real frame over two refreshes shows a generated one for two; nothing adapts | Present intervals (a frame log): their spread, and how often a frame shows twice | Judder |
| Cost | ~1.4 ms a generated frame at 2560x1440 | The same, after each change | -- |

### Milestones

Every measurement run with nothing else on the GPU. "The user judges" is a session where the user plays it with
frame generation on and off (AGENTS.md: how things look and feel is asked for, not guessed).

| # | What | Size | Gate |
|---|---|---|---|
| F1 | **The harness and a baseline.** The gallery's wobble check (`GALLERY_WOBBLE`, a generated frame against the real render of its pose) made a mode that writes the table below for named views: Evertides Mall (emissive), island forest (thin features), island beach while breaking (moving bodies), a fast turn (edge). The island gains the same (`ISLAND_FRAMEGEN_CHECK`), and a frame log of present intervals and pose age | S | The baseline table written here; the HUD capture answers the UI row |
| F2 | **Silhouettes and holes.** framegen reads a full-resolution depth (the reconstruction's, or one written beside it) for its search and depth test, and a hole is filled from the side the motion uncovers, not the farthest candidate | M | Mean error and p99 down against F1 on every view, none worse; silhouette band to <= 1 px; cost <= 1.6 ms. **The user judges** edges and holes in motion |
| F3 | **Moving objects and thin features.** A body's motion extrapolated from its last two real frames (acceleration clamped), or held where it is when the two disagree; thin features that do not converge fall back to the real frame's texel rather than a background | M | Error on the moving-body and forest views down against F2; no new error on still scenery. **The user judges** breaking things and grass while walking |
| F4 | **Screen edge and UI.** The real frame rendered with an overscan margin (film's targets a few percent larger, cropped by display) so a turn warps pixels that exist; the UI checked on every displayed frame (fixed if F1 found otherwise) | S-M | Edge error down against F3; cost of the margin measured on the island at 2560x1440 (film-island-60fps's budget: it must not undo that plan's cuts); HUD sharp and current in generated frames |
| F5 | **Pacing and latency.** Measured (F1's log), then a rule: generate only when the display's refresh is at least ~1.8x the real frame rate, and stop (back to real frames, vsync as the program set it) when real frames fall under it | M | Pose age of generated frames <= real frames'; no frame shown twice in a 60 s island walk at 144 Hz; the rule switches without a visible hitch. **The user judges** mouse feel, on against off |
| F6 | **Defaults and docs.** On by default in the island (as now) if F2-F5 pass and the user agrees; off by default in the gallery (a reference); the film README and the island's docs say when it turns itself off | S | The user's call on the default, written here; status **built** |

F2 and F3 are where the risk is; F1 decides whether F4's overscan is worth its cost.

## Open questions

1. Interpolation as an option for the desktop, where a frame of latency may be worth fewer holes? (F1's numbers
   would say how many holes are left to buy back.)
2. For VR: one real frame per eye pair at 45 Hz, generated frames from the headset's predicted pose -- or leave
   reprojection to the runtime (OpenXR's), and give it depth and motion vectors?
3. Engine or example? It lives in `examples/shared/film.h` and film's shaders. Restir-pt and the `_demo`s'
   voxel renderer could use it too; promoting it (a G-buffer contract every renderer meets) is its own plan.
4. On by default anywhere but the island: Voxel Mayhem under restir-pt, if it gets one?
