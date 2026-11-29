# film — a soft sun and the sky, with a film's look

`--renderer film` (or pick it in the gallery's panel)

Direct light only: the sun, with wide soft penumbrae, and the sky, its occlusion traced and a ground
bounce in it. No paths and no reflections. What it spends instead goes on how the image looks.
Plan: `docs/plans/film-renderer.md` (F1, the light, is built; F2, the film chain, is next).

Its frame is restir-pt's without the paths: the same half-resolution G-buffer (per-chunk motion vectors),
soft shadow, SSAO, reconstruction, resolve and post, copied (the gallery's rule: each renderer reads alone).
The sky's three passes are its own.

## The passes

| # | Pass | Resolution | What it does |
|---|---|---|---|
| 1 | `gbuffer` | ½ × ½ | Camera ray and one sun shadow ray (restir-pt's): the hit, its material, the sun's visibility and blocker distance, the face and rotation for the reconstruction, motion vectors |
| 1b | `normal_blur` | ½ × ½ | The shading normal: outside voxel edges bevelled, water's waves (restir-pt's) |
| 2 | `sky_trace` | ½ × ½ | One cosine-weighted ray, every other frame (a checkerboard), up to 64 finest voxels, coarse past 16. A miss returns the sky's radiance in that direction; a hit returns its emission and the **ground bounce**: its albedo under the sun, where the G-buffer saw that point lit (half lit where it did not see it). One bounce, never more |
| 3 | `sky_accumulate` | ½ × ½ | That, averaged on the surface: reprojected by the motion vectors, kept where the history's point is on this texel's plane, 32 frames (8 while the sun moves; none after it jumps). An off frame carries the history |
| 4 | `sky_filter1/2` | ½ × ½ | Two à-trous steps (strides 1 and 2) of a 5×5 B3 spline, stopped at normal and plane changes; a young history leans on its neighbours |
| 5 | `ssao` | ½ × ½ | **Contact AO**: restir-pt's, its scales at 2 and 8 finest voxels, no far scale (the traced sky is the large-scale occlusion) |
| 5b | `shadow_soft`, `shadow_blur` | ½ × ½ | The sun through the BSDF, its shadow softened PCSS-style; the disc's half-angle 0.04 rad, twice restir-pt's |
| 6 | `composite` | ½ × ½ | Emission; the sky's light times the diffuse albedo, plus times the specular lobe's albedo (the sky as a rough reflection) |
| 7 | `ao_apply` | ½ × ½ | The contact AO on the sky light, the sun added, the fog and the light shafts; the views (G) |
| 8 | `reconstruct` | window | The voxel renderer's reconstruction, its pixel 1.6 wide (`SOFTNESS`): softer edges than restir-pt's 1.4 |
| 9 | `resolve` | window | TAA |
| 10– | `meter`, `exposure`, `dof`, `motion_blur`, `bloom_*`, `display` | | restir-pt's post, with its grain and chromatic aberration (F2 replaces it with the film chain) |

## Cost

`GALLERY_SIZE=1920x1080 --bench` on Cave (dense foliage, the slowest scene to trace through), RTX 3070:

| | ms |
|---|---:|
| `gbuffer` | 3.48 |
| `sky_trace` | 1.00 (2.81 tracing every texel every frame) |
| `sky_accumulate` + `sky_filter1/2` | 0.41 |
| `reconstruct` | 2.43 |
| everything else | 2.3 |
| **GPU, all passes** | **9.6** (restir-pt: 15.2) |

The ground bounce costs no ray of its own: a hit's sun is read from the G-buffer.

## Settings

The gallery's panel: the view (the image, the sky light, the direct, the contact AO, the sky before the
albedo, the bounce's share, the shafts); soft sun; traced sky occlusion (off: the open sky everywhere, no
rays); the sky's reach and history; the ground bounce's strength; the contact AO's; the post's parts.
`FILM_VIEW=n`, `FILM_SKY=0`, `FILM_BOUNCE=0`, `FILM_CONTACT=0`, `FILM_SOFT=0`, `FILM_POST=0` start them.
Constants: `examples/shared/film.h`.

## What it gets wrong, deliberately

- **One bounce, guessed where unseen.** A sky ray's hit is lit by the sun as the G-buffer saw it; a hit
  the camera does not see counts as half lit, so a dark recess behind a bright one is lit as if half
  in sun.
- **No reflections.** Mirrors, water and polish show the sky as a rough reflection and the sun's
  highlight, nothing else. Glass and water draw solid.
- **The sky's reach.** Past 64 finest voxels nothing occludes: a deep canyon's floor sees a sky its walls
  should hide.

## Files

```
render.json       28 passes
resources.json    Shaders, targets (the G-buffer and the sky at half scale), framebuffers
shaders/          film_common.sc, film_trace.sc (restir-pt's, the paths taken out); sky_*.frag new
```
