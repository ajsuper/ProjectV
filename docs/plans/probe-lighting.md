# Probe lighting: film's indirect light from a world-space probe grid

Status: **in progress** (2026-12-04). M1 built; M2 next; F1-F3 (the RT cores) agreed 2026-12-19. Asked for by the user for the ultra-res demo
(`examples/98-ultra-res-demo`), whose millimetre voxels film's per-pixel indirect light was not made for.

## Why

Film's indirect light -- the sky's light and its one bounce (ReSTIR GI, D10 of
[film-renderer](film-renderer.md)) and the emitters' (ReSTIR DI, D13) -- is resampled per pixel from rays a few
dozen voxels long. At 1 mm voxels that is a few centimetres: the estimate is noisy and unstable (a crystal's
light boils), and it restarts whenever its history does. The emitter list is a light per 4x4x4 brick (in the
demo 32^3 after [the brick setting](../../examples/shared/film_emitters.h)) and is renumbered whenever blocks
stream in, so DI's reused samples point at other lights.

What the scene needs from its indirect light is the low frequencies -- how open the sky is over a hollow, the
sunlit floor's bounce under an overhang, a crystal cluster's glow on the rock round it -- and those do not depend
on the voxel size. A grid of probes in world space holds them at a spacing chosen in metres.

## Decisions

**D1. A grid of probes over a box the program gives.** `film::ProbeVolume` (origin, spacing, dims); each probe
holds the light arriving at its point as L1 spherical harmonics (four coefficients a colour channel), in a 2D
atlas of 2048 x 1024 texels (at most 2,097,152 probes; the grid's z layers side by side). The ultra-res demo:
the diorama's box at 20 cm, 54 x 31 x 54 probes (10 cm, 106 x 61 x 106, fits too, at a slower refresh). *Why:* L1 is enough for irradiance (the directional part
gives the light's side); a fixed atlas keeps it one texture per channel; a box, not a clipmap, because the
demo's world is a few metres and fixed (M5 if a world outgrows it).

**D2. Probes read the scene as the GPU has it.** Probe rays go through `filmTrace` like every other ray: the
voxels at whatever level the loader drew them, coarse past 64 voxels. Nothing is baked from a generator. *Why:*
editing (the user's requirement: "I may want to add editing later"). An edit changes the voxels; the probes
round it see the change at their next update. M3 adds a call that marks a box's probes to be redone at once.

**D3. A budget of probe updates a frame, nearest the camera first.** A probe updates every 4 frames within
1.5 m of the camera, every 16 to 4 m, every 64 past that; all three slowed by the least power of two that keeps
the expected updates within `budget` (1536; counted on the CPU from a 512th of the grid), and one found inside
rock 16 times as rarely. Probes update by 8 x 4 tiles of the atlas, so a GPU wave traces for all its probes or
none. Each update traces `rays` directions (24: a spherical Fibonacci set, turned at random each update) and
blends into the probe's history by max(1 / updates, 0.08) -- fast while new, then steady. *Why:* steady light
while flying (the user's complaint), at a fixed cost a frame. A probe ray costs about 120 ns (incoherent), so
the cost is the update count: 10 cm without a budget was 24,000 updates and 38-45 ms.

**D4. A probe ray brings back the light it finds.** Its own ray kind, `FILM_KIND_PROBE` (film_trace.sc): the
reach held (BOUNCE ignores maxDistance) and the tree's level 2 (16 finest voxels) from the start. A miss: the sky's radiance that way (`pathSky`). A hit: its
emission, plus its albedo times the sun through a shadow ray from the hit, plus its albedo times **last
frame's probes at the hit** -- so the light bounces as often as the history is old (DDGI's infinite bounce),
and a crystal-lit wall lights the floor. Emitters are found by the rays (no light list). *Why:* one source of
indirect light, no list to renumber; a cluster of crystals is a few degrees across from the probes near it.

**D5. A probe inside rock is not used.** An update that finds a quarter of its rays starting inside or hitting
a back face marks the probe inside. The gather skips such probes and weights the rest trilinearly and by
which side of the surface they are on (the probe toward the normal counts most). *Why:* the floor's probes below
the ground would otherwise darken everything on it.

**D6. A switch in film.** `film::Settings::probes` on: `probe_update` and `probe_gather` run, and film's
sky_probes, gi_*, di_*, sky_accumulate and sky_filter* passes do not. The gather writes the indirect light
where composite reads it (`skyFinal`, and nothing into `diDenoised`). The sun stays per pixel (its soft shadow),
and so does the contact AO, the occlusion finer than the grid -- its scale raised to a quarter of the spacing
under the grid. Off (every other program): film as it was. (`Settings::probeGrid`: `probes` was taken.)

**D7. Near a light, later.** A crystal's light within a probe spacing of it is smoothed out by the grid. M4
lights the closest few per pixel, if it is missed.

## Milestones

| | What | Check |
|---|---|---|
| **M1** | ProbeVolume, the atlas, `probe_update`, `probe_gather`, the switch; the ultra-res demo on it | Builds; the demo's light steady while flying; P toggles probes against film's own |
| M2 | Measure and tune: the update pass's cost, the spacing, leaks through thin rock | GPU ms by pass at 2560x1440 |
| M3 | Edits: `film::touchProbes(box)` redoes a box's probes now | An edit's light right within a second |
| M4 | Near-field: a crystal's light per pixel within a spacing of it; occlusion finer than the grid | Look |
| M5 | A clipmap round the camera, if a world outgrows one box | -- |

## The RT cores (2026-12-19)

Probe rays are incoherent bounces, the kind the RT cores trace 1.35-2x faster ([ray-queries.md](ray-queries.md)).
Agreed with the user:

**D8. Film's bounce passes ask for the RT cores** (`pjvQueryRTCores`): `probe_update`, `gi_candidate`,
`gi_spatial`, `sky_probes`, so film's own GI gains too. **D9. The time saved goes to the probes**: a bigger update
budget, more rays an update, a longer reach. **D10. Leaks** (Q1) get DDGI's per-probe depth (mean and mean-squared
hit distance, Chebyshev weighting). **D11. Probes stay a choice** (`Settings::probeGrid`), never the default where
RT cores exist (the user's call); with [gpu-compute.md](gpu-compute.md)'s C3 their passes become compute in film's
folder, and travel with it.

| | What | Check |
|---|---|---|
| F1 | D8 | Film's frames both ways at the mall and Quilez |
| F2 | D9, D10 in the ultra-res demo | The light by eye; probe_update's ms |
| F3 | M5, the clipmap | The island or mountains with probes, at film's budget |

Risk: probe rays start coarse (level 2), and the hardware walk resolves LOD only inside a brick: F1 measures it.

**F1 as built** (2026-12-19). `film_trace.sc` asks for the RT cores on every kind but the G-buffer's
(`FILM_RT_CORES`, 0 in `gbuffer.frag`): gi_candidate, gi_spatial, sky_probes, probe_update, reflect_trace and
shafts have RT variants. The hardware walk now starts at the ray's `tMin` (`pjv_scene.sc`), which film's far sky
rays use. 2560x1440, RTX 3070, headless bench (`GALLERY_HEADLESS=1`):

| View | Software | RT cores | sky_probes | gi_candidate | gi_spatial | reflect_trace |
|---|---|---|---|---|---|---|
| Mall | 13.66 ms | 13.00 ms | 0.45 → 0.07 | 1.05 → 0.87 | 1.44 → 1.18 | 0.14 → 0.14 |
| Quilez | 21.05 ms | 19.50 ms | 0.56 → 0.08 | 0.57 → 0.44 | 1.59 → 0.88 | 0.76 → 0.49 |

Film's GI rays are short (64 voxels), so they gain less than restir-pt's paths. Quilez's frame is still the
G-buffer's water rays (10.7 ms), which peel and so keep the software walk. **Not yet looked at**: measured with no
window (the screen was in use), so the images are unchecked by eye. The probe grid itself (probe_update) was not
measured here: only the ultra-res demo turns it on.

## Open questions

- Q1. Leaks through rock thinner than a spacing: DDGI's per-probe depth (Chebyshev visibility) if seen.
- Q2. The contact AO reaches 8 voxels (8 mm); between that and the grid's 10 cm a hollow is lit as open.
  A wider AO scale for probe lighting, or per-pixel short sky rays.

## As built

**M1** (2026-12-04, uncommitted). `probe_volume.sc` (layout, SH, the gather), `probe_update.frag`, `probe_gather.frag`;
four 2048 x 1024 RGBA16F textures (64 MB, ping-ponged: 128 MB); `film::ProbeVolume`, `probeSlowdown`. The
ultra-res demo turns it on; P switches back to film's own. Measured in the demo's start view, one window size,
the profiler on: probe_update 5.9 ms, the frame 22.5 ms, against 24.2 ms for film's GI and DI (gi_candidate
3.2, gi_spatial 1.8, di_sample 0.7, ...). Knobs for measuring: `ULTRA_PROBES=0`, `ULTRA_PROBE_SPACING`,
`ULTRA_PROBE_RAYS`, `ULTRA_PROBE_REACH`, `ULTRA_PASS_MS=1` (GPU ms by pass in the log).

Tried in the falling-sand demo (2026-12-09; 20 cm over a 13 x 6 x 13 m basin, L there): the user found film's own
indirect light "much better" -- the probes stay off by default there, and M2 should find out why before probes
are tried as film's default anywhere else.

Not yet seen by the user: the light while flying, and the crystals' light on the rock round them (a cluster
smaller than a spacing lights the probes near it, softly).
