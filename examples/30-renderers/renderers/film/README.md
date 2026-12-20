# film — a soft sun and the sky, with a film's look

`--renderer film` (or pick it in the gallery's panel)

Direct light only: the sun, with wide soft penumbrae, and the sky, its occlusion traced and a ground
bounce in it. No paths and no reflections. What it spends instead goes on how the image looks.
Plan: `docs/plans/film-renderer.md` (F1 the light and F2 the film chain are built; F3, tuning by eye, is next).

Its frame is restir-pt's without the paths: the same half-resolution G-buffer (per-chunk motion vectors),
soft shadow, SSAO, reconstruction, resolve and post, copied (the gallery's rule: each renderer reads alone).
The sky's three passes are its own.

## The passes

| # | Pass | Resolution | What it does |
|---|---|---|---|
| 1 | `gbuffer` | ½ × ½ | Camera ray and one sun shadow ray (restir-pt's); every material at least **base glossiness** (0.25, the panel's) glossy, a little specular everywhere: the hit, its material, the sun's visibility and blocker distance, the face and rotation for the reconstruction, motion vectors |
| 1b | `normal_blur` | ½ × ½ | The shading normal: outside voxel edges bevelled, water's waves (restir-pt's) |
| 1c | `sky_probes` | ⅛ of that | **Far sky occlusion.** A probe per 8×8 render texels, at the surface at the tile's centre: 4 rays a frame over its hemisphere from 64 finest voxels out to 512 (past what the per-texel rays reach), coarse past 16. Their visibility kept as L1 spherical harmonics, 32 frames, on the same surface |
| 2 | `gi_candidate` | **¼ × ¼** (the lighting grid) | **ReSTIR GI's candidate**, one a lighting texel a frame, for its 2×2 block's visible point this frame (each render texel in turn: `filmGiTexel`). One cosine-weighted ray up to 64 finest voxels, coarse past 16. A miss brings the sky's radiance in that direction, times the probes' far visibility that way (a roof past 64 voxels); a hit the **ground bounce** -- its albedo under the sun through a shadow ray from the hit (its emission is the DI's). One bounce, never more |
| 2b | `gi_sample` | ¼ × ¼ | The candidate, and last frame's reservoir on this surface, the nearest of a 3x3 (M at most 32; 4 while the sun moves) |
| 2c | `di_sample` | ¼ × ¼ | **ReSTIR DI on the emissive voxels** (D13): 8 lights drawn in proportion to power from the emitter list (`film_emitters.h`: a light a 4×4×4 brick's emissive voxels of one material, merged; an alias table), resampled by their unshadowed contribution; last frame's final reservoir (its visibility applied) |
| 2d | `gi_spatial` | ¼ × ¼ | Spatial reuse of both: 8 neighbours in a 16-texel disc on this plane -- a GI hit reconnected with its Jacobian, an emitter judged from here directly (it is where it is). One visibility ray to a borrowed GI sample, one shadow ray to the emitter chosen (exact for 16 voxels, 4×4×4 bricks past that, stopping 6 voxels short of the light). The sky's estimate and the emitter's, added |
| 2e | `gi_upsample` | ½ × ½ | That, back to the render resolution: the 3×3 lighting texels whose points lie on this texel's surface, by nearness; their plain average at a sliver no neighbour matches |
| 3 | `sky_accumulate` | ½ × ½ | That, averaged on the surface: reprojected by the motion vectors, kept where the history's point is on this texel's plane, 32 frames (8 while the sun moves; none after it jumps). The history is last frame's **first filter level** (SVGF's feedback), so a texel settles in a few frames |
| 4 | `sky_filter1..4` | ½ × ½ | Four à-trous steps (strides 1, 2, 4, 8) of a 5×5 B3 spline, stopped at normal and plane changes; a young history leans on its neighbours, and the two wide levels apply in full to it, 60% to a settled one |
| 5 | `ssao` | ½ × ½ | **Contact AO**: restir-pt's, its scales at 2 and 8 finest voxels, no far scale (the traced sky is the large-scale occlusion) |
| 5b | `shadow_soft`, `shadow_blur` | ½ × ½ | The sun through the BSDF, its shadow softened PCSS-style; the disc's half-angle 0.04 rad, twice restir-pt's |
| 5d | `reflect` | ½ × ½ | **Screen-space specular** for glossiness 0.3 and up, always along the mirror direction (the lobe's blur is `reflect_spatial`'s): restir-pt's 24-step march into last frame's image. Off the screen, glossiness 0.7 and up gets one ray along the reflection (64 voxels): a hit shows that surface's albedo lit as this texel is, a miss the sky times the far visibility; below 0.7 the sky, dimmed as this texel's sky light is |
| 5e | `reflect_spatial` | ½ × ½ | restir-pt's, without its history: the mirror ray's reflection blurred over the neighbours a glossy lobe would spread it across (12 taps on a fixed Vogel disc, up to 24 texels), same face, plane and glossiness. Nothing kept between frames, so a reflection moves with what it reflects. **Specular blur** (panel, `SPECULAR_BLUR` 1) scales the footprint: 0 none, 1 the lobe's own spread, up to 4. Mirrors and water pass through |
| 6 | `composite` | ½ × ½ | Emission; the sky's light times the diffuse albedo; the specular -- the sky as a rough reflection, giving way to `reflect` on glossy surfaces |
| 7 | `ao_apply` | ½ × ½ | The contact AO on the sky light, the sun added, the fog and the light shafts; the views (G) |
| 8 | `reconstruct` | window | The voxel renderer's reconstruction, its pixel 1.6 wide (`SOFTNESS`): softer edges than restir-pt's 1.4 |
| 9 | `resolve` | window | TAA |
| 10 | `meter`, `exposure` | | Auto-exposure and the autofocus (restir-pt's) |
| 11 | `dof`, `motion_blur` | window | A shallow depth of field round the autofocus (2.5 px at 1080 lines, far from the focus); a subtle motion blur |
| 12 | `bloom_*` | ½ down to 1⁄32 | restir-pt's chain; its first two levels also feed the halation |
| 13 | `display` | window | **The film chain** (below) |

## The film chain

`display.frag`, in a camera's order. Each step a switch and an amount in the panel, and `FILM_<STEP>=0`:

| # | Step | Default | What |
|---|---|---|---|
| 1 | Lens (`LENS`) | distortion 0.03, aberration 2.5 px | Barrel distortion (the image read further out towards the corners, zoomed so they stay inside) and lateral chromatic aberration (red out, blue in, by r²). Read bilinearly once distorted |
| 2 | Halation (`HALATION`) | 0.5 | The bright parts of the half- and quarter-resolution blurs, less the image's own there, so the glow lies round a highlight; red-orange |
| 3 | Bloom (`BLOOM`) | 0.3 | restir-pt's: a share of the light moved into the five-level glow (the slider's top: the user's pick) |
| 4 | Vignette (`VIGNETTE`) | 0.3 | Darker and a little warmer towards the corners |
| 5 | Exposure | auto | |
| 6 | Print stock (`PRINT`) | contrast 1.3, split tone 0.5 | A cinema print: a logistic in log2 exposure about mid-grey (0.18 → 0.17), symmetric in stops -- a soft toe to a deep, slightly cool black (0.010, 0.013, 0.016), a long shoulder. 60% per channel (bright saturated light slides to white), 40% on the luminance (the hue kept: per channel alone turned mid-toned greens neon). Then a split tone: shadows towards teal, highlights towards amber. Off: the engine's neutral curve |
| 7 | Grain (`GRAIN`) | 0.015, 1.6 px clumps | restir-pt's, coarser (0.03 was too strong: the user's pick) |

Edge softness (the reconstruction's pixel) is 1.6 px. All of it is skipped by the views (G) other than the image.

## Cost

**The RT cores** (`FILM_RT_CORES`, `film_trace.sc`; [plan](../../../../docs/plans/probe-lighting.md), F1): every
ray but the camera's, the sun's and the water's -- the G-buffer's -- asks for them, where the device has them.
2560x1440, RTX 3070, `GALLERY_HEADLESS=1 --bench`: the mall 13.66 → 13.00 ms, Quilez 21.05 → 19.50 ms;
sky_probes 0.45 → 0.07 ms at the mall (its rays start 64 voxels out, and the hardware hands back nothing nearer),
gi_spatial 1.59 → 0.88 at Quilez. `PROJV_RAY_QUERY=0` traces them in software, for comparing.

**The budget: 16.6 ms at 2560x1440** (60 fps; the user's). `GALLERY_SIZE=2560x1440 --bench`, RTX 3070:

| | Quilez Security (dusk, the default view) | Cave |
|---|---:|---:|
| `gbuffer` (the camera's sun coarse past 64 voxels) | 3.11 | 3.29 |
| `sky_probes` | 0.66 | 0.40 |
| `gi_candidate` + `gi_sample` | 0.78 + 0.28 | 0.98 + 0.27 |
| `gi_spatial` (8 neighbours, the visibility ray) | 1.43 | 2.10 |
| `reflect` (Quilez: the sea is a mirror) | 1.11 | 0.05 |
| `reconstruct` | 1.81 | 1.79 |
| **frame** | **14.2** (16.3 before the cuts) | **13.8** (15.6) |

Earlier, at 1920x1080:

`GALLERY_SIZE=1920x1080 --bench` on Cave (dense foliage, the slowest scene to trace through), RTX 3070:

| | ms |
|---|---:|
| `gbuffer` | 3.48 |
| `sky_trace` | 1.00 (F1; 2.81 tracing every texel every frame). F4's `gi_sample` + `gi_spatial`: 2.17 + 1.08 |
| `sky_accumulate` + `sky_filter1/2` | 0.41 |
| `reconstruct` | 2.43 |
| everything else | 2.3 |
| **GPU, all passes** | **9.6** (restir-pt: 15.2) |

F1's ground bounce read a hit's sun from the G-buffer; F4 traces it (the leak), and reuses samples (ReSTIR GI):
the frame measured 9.1 ms in all on the same view after F4, against restir-pt's 15.2.

## Settings

The gallery's panel: the view (the image, the sky light, the direct, the contact AO, the sky before the
albedo, the bounce's share, the shafts); soft sun; traced sky occlusion (off: the open sky everywhere, no
rays); the sky's reach and history; the ground bounce's strength; the contact AO's; ReSTIR GI's temporal
reuse, spatial neighbours and radius (`FILM_TEMPORAL=0`, `FILM_NEIGHBOURS=n`); each step of the film
chain and its amount. `FILM_VIEW=n`, `FILM_SKY=0`, `FILM_BOUNCE=0`, `FILM_CONTACT=0`, `FILM_SOFT=0`,
`FILM_POST=0`, `FILM_PROBES=0`, `FILM_SPECULAR=0` and the chain's `FILM_LENS`, `FILM_HALATION`, `FILM_BLOOM`, `FILM_VIGNETTE`, `FILM_PRINT`,
`FILM_GRAIN`, `FILM_DOF` start them.
Constants: `examples/shared/film.h`.

**Foliage light** (plan D14; the panel's "leaf light", `FILM_LEAF=0` off): materials with transmission
0.25 and up are leaves -- they wrap the sun and glow with the light through them, their sun ray leaving from the
voxel's centre; under 0.25 (grass blades) they only let some sun through, softening their shadows.

**Frame generation** (a prototype; `FILM_FRAMEGEN=1` or the panel's checkbox; plan:
[frame-generation.md](../../../../docs/plans/frame-generation.md)): every other frame is the last real one warped to
the camera's newest pose -- `framegen.frag` (a backward search over the G-buffer's depth and motion), then
`display_gen.frag` (the film chain, `display.sc`, on its image). ~1.4 ms a generated frame at 2560x1440; turns
vsync on.

## What it gets wrong, deliberately

- **One bounce.** A sky ray's hit is lit by the sun (its own shadow ray) and its emission, not by the sky:
  a room lit only by skylight bouncing off its walls is darker than it should be.
- **Reflections are the screen's.** What a reflection shows off the screen is a guess: a surface's albedo
  lit as the reflecting texel is, or the sky. Glass and water draw solid.
- **The sky's reach.** Past 512 finest voxels (51 m on a Teardown map) nothing occludes.

## Files

```
render.json       28 passes
resources.json    Shaders, targets (the G-buffer and the sky at half scale), framebuffers
shaders/          film_common.sc, film_trace.sc (restir-pt's, the paths taken out); sky_*.frag new
```
