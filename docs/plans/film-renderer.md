# The film renderer: direct light, sky occlusion, and a soft filmic look

Status: **built** (2026-11-29). F1-F6 and D14 (foliage light) built; F3 closed, the look and the interiors signed off by the user. Performance continues in [film-island-60fps.md](film-island-60fps.md), indirect light in [probe-lighting.md](probe-lighting.md). Approved with a ground bounce (D6b) and a cinema print stock (D7).

A fourth renderer in the gallery (`--renderer film`), built for a finished look rather than for
correctness or speed: the light is the sun and the sky only -- no bounces -- and everything else is the
image's character: soft edges, a film stock's tone curve, halation, grain, a lens. The goal the user set:
"fully complete aesthetic/vibe -- the soft filmic vibe maximized, with direct illumination and sky AO."

## Where it starts

| Renderer | Light | Look |
|---|---|---|
| `fast` | hard sun, sky through screen-space AO | the engine's neutral display |
| `restir-pt` | sun, sky, paths (GI), reflections | vignette, grade, bloom, DOF, motion blur, softness, grain, aberration (`0aa8f01`) |
| **`film`** | soft sun, sky through **traced** occlusion and screen-space contact AO | the whole film chain below |

`fast` is the closest in light and cost; `restir-pt` has the soft shadow, the post and the film pieces.
`film` takes its structure from `fast` and its pieces from `restir-pt`.

## Decisions

**D1. fast's frame, restir-pt's motion.** A G-buffer at ½ × ½ jittered over 16 Halton phases, rebuilt to
the window by the voxel reconstruction, accumulated by a temporal resolve. Motion vectors follow each
chunk's own pose (restir-pt's `prevPoses`), not the camera alone as `fast`'s do. *Why:* the half-res frame
is the proven cheap base; demos that adopt it (D9) have moving bodies, which `fast` ghosts.

**D2. Copied, not shared.** The reconstruction, the resolve, the soft shadow and the bloom come from
restir-pt's folder as copies. *Why:* the gallery's rule (fast-renderer.md D3): each renderer reads alone.

**D3. The sun is soft.** One shadow ray at the sun's centre handing on its blocker distance, then
restir-pt's screen-space PCSS (`shadow_soft` + `shadow_blur`), with a disc twice restir-pt's (half-angle
0.04 rad): wide penumbrae that grow with the blocker's height. The sun is warm and the sky cool, so lit
and shaded sides split in colour as well as in brightness. *Why:* the user's choice ("soft sun light");
the penumbra is the largest single source of softness a direct-only image has.

**D4. Sky occlusion is traced.** At ¼ × ¼ (one texel per 4 × 4 window pixels), two cosine-weighted rays a
texel a frame, each up to 64 finest voxels and coarse past 16 (restir-pt's secondary rays). What escapes
returns the sky's radiance along that direction (`pjv_sun_sky.sc`), so the sky light keeps its colour
and its direction -- bluer from the zenith, warmer near the sun. Accumulated on the surface over 32 frames
(reprojected, 8 while moving), denoised by two à-trous steps edge-stopped by normal and plane, and
upsampled edge-aware. *Why:* the user's choice ("both"); screen-space AO cannot see under an overhang or off
screen, and interiors read far too bright without real occlusion.

**D5. Contact AO in screen space, on top.** fast's SSAO at a short radius (about two finest voxels),
blurred, multiplying the sky term only. *Why:* the user's choice ("both"); the traced term at ¼ res is
soft by construction, and creases and voxel corners need a crisp darkening it cannot give.

**D6. No indirect light.** No bounces, no reflections: glossy surfaces keep the sun's highlight
(`shadow_soft`'s BSDF) and are otherwise diffuse; water and glass draw solid. *Why:* the user's brief
("direct illumination, and sky AO").

**D6b. A ground bounce, within budget.** The one indirect term: the sunlit ground's light from below. The
sky rays that point down (D4) and hit something return that surface's albedo under the sun -- its sun
visibility from the G-buffer where on screen, else the hit's own shadow ray -- once, never further. It warms
the undersides near a sunlit floor that sky light alone leaves blue-grey. *Why:* the user's choice, "as
long as it does not push us too high over frame budget": it is measured in F1 against the cost target
below, and if it costs more than 0.5 ms at 1080p it is cut to the cheaper form (the hit's albedo times
the average sunlit share of the screen, no shadow ray).

**D7. The film chain, in order.** Each step a switch in the panel and an env var, each the identity
when off:

| # | Step | Where | What |
|---|---|---|---|
| 1 | Depth of field | `dof` (restir-pt's) | shallow: a focus distance from the centre of the screen, eased |
| 2 | Lens | `display` | barrel distortion (slight), lateral chromatic aberration (restir-pt's, stronger: 2.5 px) |
| 3 | Halation | `halation` + `display` | the brightest parts' glow, red-orange, tight (a few pixels): light scattering back through the film base |
| 4 | Bloom | restir-pt's 5-level chain | wide and soft, a larger share than restir-pt's 0.04 |
| 5 | Vignette | `display` | darker and slightly warmer towards the corners |
| 6 | Exposure | `meter`, `exposure` | auto, eased, as restir-pt |
| 7 | Film tone curve | `display` | in place of `pjvDisplay`'s neutral curve, a **cinema print** stock: a firm toe to deep, slightly cool blacks (barely lifted); contrast and saturation through the mids; a long soft shoulder; highlights that lose saturation as they burn out; a split tone -- shadows towards teal, highlights towards amber |
| 8 | Grain | `display`, last | restir-pt's, a little stronger, its clump size a little larger |

The softness is in the reconstruction (restir-pt's footprint, 1.6 px: more than restir-pt's 1.4), plus
the DOF and the halation. *Why:* the user's choices ("film tone curve", "halation + bloom", "lens
character", "soft sun light"); the order is the camera's: what the lens does to the light, then the
film's scatter, then the film's response, then its grain.

**D8. Its own settings header.** `examples/shared/film.h`, like `restir_pt.h`: the uniforms, a
`Settings` struct, `install` and `upload`. *Why:* the gallery and any demo draw it the same way.

**D9. The gallery first; demos later.** F1-F2 put it in the gallery only. Which demo, if any, adopts it is
a later decision (Q3).

**D10. F4: the sky's light resampled (ReSTIR GI).** Asked for after F2 (2026-11-29): the bounce light
leaks and emissive voxels light their surroundings with heavy noise. *Why ReSTIR GI, not DI:* DI resamples
lights, and the engine keeps no list of emissive voxels to draw them from (one would have to be built, and
kept as the world breaks); GI resamples the hemisphere rays film already traces, so an emitter one ray
finds is shared with the texels round it and the frames after.

- **The sample is exact at its hit.** A hit's light is its emission plus its albedo under the sun through
  a **shadow ray from the hit** -- not the G-buffer's guess (the leak: a hit the camera did not see counted
  as half lit, and a seen point within two voxels, the far side of a thin wall, lent its sun). A miss is
  the sky in that direction.
- **Reservoirs** (Ouyang et al. 2021): each texel keeps one sample -- the hit or the sky direction, its
  light, M and W -- with the target its luminance times the cosine. A new candidate where the checkerboard
  traces; temporal reuse through the motion vectors on the same surface, the nearest of the 3x3 lighting texels
  round where they land (M capped at 32; 4 while the sun
  moves; dropped when it jumps); spatial reuse from neighbours on the same plane, the Jacobian of the
  reconnection applied, and **one visibility ray** to the sample chosen, so a neighbour's light cannot pass
  through a wall.
- **The rest stays**: the resolved estimate goes into sky_accumulate and the two filters as F1's raw
  sample did.
- **Cost**: up to three rays a texel (candidate, its hit's shadow, the spatial visibility), the first two on
  the checkerboard. Target: the frame stays under restir-pt's 15.2 ms on Cave.
- **Proven by**: captures of an interior lit through a window and of emissive voxels, against F2 (leak
  gone, emitters' noise down at equal frames) and against pt-reference's one bounce; `--bench`.

**D11. F5: the sky's occlusion at two scales.** Asked for after F4 (2026-11-29): "screen space based probes to
detect the broader 'is this area indoor', then the ray AO for the higher frequency on top." The leak F4 left:
a per-texel sky ray looks 64 finest voxels out (6.4 m on a Teardown map), and one that gets that far counts
as open sky, so a hall's floor under a roof 10 m up is lit by the whole sky.

- **Probes placed from the screen, tracing the world.** One probe per 8 x 8 render texels (16 x 16 window
  pixels), at the G-buffer's surface at the tile's centre. *Why not screen-space occlusion:* a roof is
  usually off the top of the screen or behind the camera, and the screen cannot see it; placed from the
  screen, the probes cost what the view needs, but their rays are the scene's.
- **They see only far.** Each probe traces 8 rays a frame over the hemisphere (uniform), from 64 finest
  voxels out (the ray query's tMin) to 512, coarse past 16: what the per-texel rays cannot reach. Their
  visibility is kept as L1 spherical harmonics (four numbers: how open, and towards where), accumulated
  on the probe over 16 frames as the sky is (reprojected; the same surface).
- **The near rays use them.** A per-texel ray that escapes its 64 voxels brings the sky in its direction
  times the far visibility there, interpolated from the four probes round the texel (bilinear, each
  weighted by being on this texel's plane). Near detail from the texel's rays, the "is this indoors" from
  the probes.

**D12. F5: specular from the screen.** Asked for at the same time ("probably just screen space is fine").
restir-pt's screen-space march (its performance preset's: 24 steps growing 1.2x, last frame's image where the
ray meets what the screen shows), for surfaces of glossiness 0.3 and up, the ray drawn from the surface's GGX
lobe and turned each frame so the resolve averages it into the lobe's blur. Where it finds nothing: the sky
in the reflected direction times the far visibility (D11) times the texel's own sky occlusion -- so an
interior's floor does not mirror an open sky. Rougher surfaces keep the sky term (F1), occluded the same way.

**D13. F6: emitters sampled directly (ReSTIR DI).** Asked for after F5 (2026-11-29): emissive voxels light
their surroundings noisily and only a short way. *Why:* an emitter's light reaches a texel only when one of
its hemisphere rays happens to hit it, within 64 voxels: a lamp 10 m off, or a small one near, is hit by a
tiny share of rays, so it is noisy near and missing far. ReSTIR GI spreads a lucky hit; it cannot make the
hits happen. Sampling the emitters themselves does (Bitterli et al. 2020, ReSTIR DI).

- **An emitter list, built on the CPU** (`film.h`), since the engine keeps none: for each chunk whose
  component's palette has an emissive entry, its tile table's voxels of those entries (`forEachTileVoxel`).
  Each light is chunk-relative -- the chunk's header slot, the voxel's local position and its palette
  entry -- so the GPU places it through the chunk's pose and a lamp on a moving body moves with it. Rebuilt
  per chunk when its `contentStamp` changes (a break), uploaded as a texture. How many lights a Teardown map
  has is measured first; if it is too many, neighbouring emissive voxels of one entry merge into one light
  per 4x4x4 brick.
- **Sampling** (`di_sample`, ¼ × ¼ like the GI candidates, for the same reason): per texel, a few lights drawn
  from the list (in proportion to power), each a point on the voxel's face towards the texel, resampled by
  target = radiance x cosines / distance squared; temporal reuse through the motion vectors; spatial reuse
  among neighbours; **one shadow ray** to the light chosen. No range limit: the inverse square fades it.
- **Joined with the sky light**: its estimate is added to `gi_spatial`'s before the accumulation and filters,
  so it is denoised with the sky's. The GI rays stop counting a hit's emission (the DI now carries it), so
  nothing is counted twice; a hit's sun bounce stays.
- **Not in F6**: emitters lighting what then bounces (an emitter-lit wall lighting the floor), and emitters
  in reflections beyond what the screen shows.
- **Proven by**: emitter captures on Evertides Mall and Quilez Security against F5 (noise, reach); the light
  count and the list's build time per map; `--bench` at 2560x1440 within the 16.6 ms budget.

**D14. Foliage light, Santa Fe's leaf light in this look.** Asked for on the island (2026-11-29): Santa Fe's
foliage SSS (santa-fe-reference.md S16-S18), adapted. Foliage is a material with **transmission**: from
`FILM_LEAF_FROM` (0.25) a leaf, under it something thin (a grass blade). The G-buffer packs it in the material's
spare bits (`filmPackTransmission`); `filmLook.w` is the glow's strength (0: all of it off).
- **A leaf's sun ray leaves from its voxel's centre**, 0.95 of an edge along the sun, whichever way the face
  points: a leaf seen from its shaded side knows whether the sun strikes its far side.
- **Foliage lets some sun through** (`filmFoliageThrough`): a blade within 25 finest voxels, 55% (soft grass
  shadows); the first leaf a leaf's ray meets, its own crown, 0.3 x exp(-depth / 18 voxels); the first a non-leaf's
  meets, a crown overhead, 0.18 x exp(-depth / 54); every further leaf, half. The sun's ray **carries on from past
  each foliage voxel it meets, from the same call site**, until open sky (the light stands), anything solid (none),
  under 5% left, or 3 rays (none: still in foliage); the rays past the first foliage marched as bricks
  (`FILM_KIND_SHADOW_THROUGH`; film-island-60fps.md P1). A ray that starts inside a voxel -- another model's laid over
  the surface (a plant on the ground), or the next leaf -- has met it. (First built with one ray past the first
  foliage, which stopped at the second and kept half: a column of vines under a cave's roof kept 15% of the sun and
  never saw the rock, so caves' vines glowed. `ISLAND_VIEW=cave FILM_VIEW=2`, the direct light alone, in a chamber
  under 18 m of rock: the vines lit before, black after. The gallery's San Miguel the same image, 0.12 of 65535.)
- **Shading** (`shadow_soft`): leaves wrap the sun round their terminator (0.5); and glow -- albedo / pi x a warm
  tint (1.3, 1.08, 0.55) x the sun x cos^4 of the view toward the sun (half strength 33 degrees from it; none with
  the sun behind the camera) x how square the face is turned from the sun (0.35 edge-on to 1) x 1.5 x strength
  (0.6): at its peak about what a face square to the sun takes. Under the leaf's own visibility (from its voxel's
  centre). First built with a floor of 0.22 from any direction, a rim term brightening each voxel face's edge, no
  / pi, and the visibility of lit leaves within 15 finest voxels spread to the leaves round them on screen: leaves
  glowed with the sun nowhere near, the rim drew every voxel as a cube-shaped gradient, lit vines read as flat
  albedo, and the spread drew a soft disc round each lit leaf on the canopy behind it. All gone.
- **Not ported**: Santa Fe's far-field crowns (film has no far field) and its smoothed leaf normals.

## Milestones

| | What | Proven by |
|---|---|---|
| **F1** | The light: G-buffer with per-chunk motion, soft sun (D3), traced sky occlusion (D4), contact AO (D5), reconstruction, resolve, the engine's neutral display. Panel: each of the four lighting terms on/off, views of the sky term and the AO | `--capture` A/Bs of each term; the sky term against pt-reference's 1-bounce sky light under an overhang (the same shape, darker where it should be); `--bench` at 1920x1080 |
| **F2** | The look: D7's chain, each step a switch; the reconstruction's softness | captures with each step on and off; the user's eye (AGENTS: ask how it looks) |
| **F3** | Tuning with the user: the curve's toe and shoulder, the split tone, halation and bloom shares, grain. Defaults written down here | the user's sign-off |
| **F4** | The sky's light resampled: ReSTIR GI, the hit's own shadow ray, a visibility ray on spatial reuse (D10) | leak and emitter captures against F2 and pt-reference; `--bench` |
| **F5** | Far sky occlusion from screen-placed probes (D11); screen-space specular (D12) | an interior larger than 6.4 m against F4 (the floor no longer sky-lit); a glossy floor; `--bench` |
| **F6** | Emitters sampled directly: a CPU emitter list, ReSTIR DI at ¼ × ¼, joined with the sky light (D13) | emitter captures against F5; light counts and build times; `--bench` at 2560x1440 |

## Cost

Target: under restir-pt at 1920x1080. fast is 2.79 ms; the traced sky rays (two a texel at ¼ res: an
eighth of a ray per window pixel) and the PCSS (restir-pt: about 0.3 ms) should keep the light under
4 ms, and the post adds what restir-pt's does (~1 ms). Measured in F1.

## Open questions

- ~~Q1. A ground bounce?~~ Yes, within budget: D6b.
- ~~Q2. Which stock?~~ Cinema print: D7 step 7.
- ~~Q3. Which demo, if any, draws with it?~~ The island demo (`81022cc`) and the ultra-res demo (`af489e7`).

## As built

**F1 (2026-11-29): the light.** `examples/30-renderers/renderers/film/`, `examples/shared/film.h`, the
gallery's registry and panel. Where it differs from the decisions:

- **Its frame is restir-pt's, not fast's** (D1, D2). restir-pt's G-buffer already had per-chunk motion,
  and its soft shadow, SSAO, reconstruction, resolve and post were wanted anyway, so the folder is
  restir-pt's with the paths and reflections taken out (`restir` names renamed `film`).
- **The sky is traced at ½ × ½, one ray a texel every other frame** (D4 said ¼ × ¼, two rays a frame). The
  same rays per window pixel (an eighth), and no upsample: the sky sits on the G-buffer's own grid, as
  the SSAO and the shadow do. Tracing every texel every frame cost 2.81 ms on Cave; the checkerboard
  costs 1.00 and looks the same once accumulated. White-noise directions (a per-texel hash a frame): a
  shifted shared sequence left stripes in what the history had not yet averaged.
- **The ground bounce reads the hit's sun from the G-buffer** (D6b): where the camera saw that point;
  half lit where it did not. No shadow ray, so it costs nothing measurable -- within the 0.5 ms the plan
  allowed it.
- **The post is restir-pt's for now**, grain and aberration included, softness at 1.6 px; F2 replaces it.

Measured (`--bench`, 1920x1080, Cave, RTX 3070): 9.6 ms of GPU passes against restir-pt's 15.2 --
`gbuffer` 3.48, `sky_trace` 1.00, the sky's accumulation and filters 0.41, `reconstruct` 2.43. Captures:
the traced occlusion darkens the plants' interiors and the undersides of leaves that the open sky
lights flat; the flowers' red bounces onto their neighbours.

The bundled `SponzaScene` is a version 1 `.data` and does not load (known); Cave and SanMiguel were used.

**F2 (2026-11-29): the film chain.** `display.frag` rewritten as D7's steps 2-8 (the depth of field and
motion blur stay their own passes), each a switch and an amount in the panel and a `FILM_<STEP>` variable;
`filmPrint` carries the print's contrast and split tone, the halation and the distortion. Where it differs:

- **Halation reads the bloom chain's first two levels** (half and quarter resolution) rather than a pass of
  its own: their bright parts, less the image's own there, so the glow lies round a highlight. Those two
  levels run when either the bloom or the halation is on.
- **The print is 60% per channel, 40% on the luminance.** Per channel alone, at the slope first tried
  (1.5), the mid-toned greens on Cave went neon and the shadows lost their detail; the blend and a slope
  of 1.3 keep the deep blacks and the soft shoulder with the hue held.
- **The depth of field is 2.5 px**, not shallower: at 4 px the autofocus, landing on the distance in the
  frame's middle, blurred SanMiguel's wall in front of it into mush.

Defaults: distortion 0.03, aberration 2.5 px, halation 0.5, bloom 0.08, vignette 0.3, contrast 1.3, split
tone 0.5, grain 0.03 in 1.6 px clumps, depth of field 2.5 px, edge softness 1.6 px (`film.h`). F3 tunes
them by eye. **F3 closed** (2026-11-29): the user signed the look off as it is.

**F4 (2026-11-29): ReSTIR GI** (D10). `gi_sample` (the candidate, with its hit's shadow ray, and temporal
reuse) and `gi_spatial` (four neighbours, the Jacobian, a visibility ray to a borrowed sample) replace
`sky_trace`; reservoirs in `gi_reservoir.sc`, four RGBA32F targets. The resolved estimate feeds
sky_accumulate and the filters as before. The user judged the emitters on Quilez Security "incredible".
Cave: the image unchanged on average (mean 79.6 against F2's 79.1), the deepest interiors a little darker
(the guessed half-lit hits gone); 1920x1080, `gi_sample` 2.17 + `gi_spatial` 1.08 ms, the frame 9.1 ms.
**Not fixed:** the sky still leaks into large interiors -- a ray that escapes its 64 voxels (6.4 m on a
Teardown map) counts as open sky, however close a roof is beyond it. F5.

**F5 (2026-11-29): far sky probes and screen-space specular** (D11, D12). `sky_probes` (8 rays a probe a
frame, 64 to 512 finest voxels through the query's tMin, L1 SH over 16 frames; `sky_probe.sc` interpolates
them) and `reflect`. Where it differs:

- **A reflection off the screen traces one ray** (D12 said the sky, occluded). In the gallery's material room
  the mirror reflects the wall behind the camera; the screen cannot show it, and the sky -- even occluded by
  the texel's own sky light -- put clouds in a closed room. Now one ray along the reflection, 64 voxels:
  a hit is that surface's albedo lit as the texel is; a miss the sky times the far visibility.
- Cave is unchanged (mean 80.2 against F4's 79.6): open air is not darkened by the probes.
- 1920x1080: `sky_probes` 0.37 ms on Cave; `reflect` 0.71 ms on the material room (glossy floor, mirror,
  metal), 0.03 on Cave; frames 9.6 and 8.4 ms.
- **Proven** (2026-11-29): the user judged Evertides Mall's large interiors "great" -- the leak D11 is for. The material room is 16 m
  but its sky is within the near rays' reach; the user's eye on Quilez Security is next.

**Denoising (2026-11-29)**, asked for after F5: "it does not happen nearly quickly enough, and we can use a
little more blurring."

- The sky light's history is last frame's first filter level (SVGF's feedback; Schied et al. 2017), not
  the raw mean, and the à-trous runs four levels (strides 1, 2, 4, 8) instead of two; the wide two apply 60%
  of the way on a settled history, fully on a young one.
- The glossy reflections were F5's real noise: one lobe sample a texel a frame, averaged only by the image's
  resolve. restir-pt's `reflect_spatial` and `reflect_temporal`, copied; `reflect` hands on its ray's length.
- Measured 10 frames after a sidestep in the material room: F5's floor speckled round the sunlit patch,
  now nearly clean. 1920x1080: the two new sky levels 0.3 ms, the reflection filters 0.37 ms on the
  room (0.08 on Cave).

**Defaults by the user (2026-11-29):** grain 0.015 (0.03 was too strong), bloom 0.3 (the slider's top). A
**specular blur** slider scales reflect_spatial's footprint (0 none, 1 the lobe's own spread, up to 4);
mirrors and water stay sharp.

**The frame budget (2026-11-29):** 16.6 ms at 2560x1440 (the user's), which the defaults then filled
(Quilez Security's default view 16.3 ms, Cave 15.6) and a heavier view overran. ReSTIR GI's reuse raised at
the same time to the user's pick, 8 neighbours over 32 texels (texture reads, no rays: nearly free).

- **The candidates traced in a pass of their own at ¼ × ¼** (`gi_candidate`), one render texel of each 2x2
  block a frame. Inside `gi_sample` the tracing code held the whole pass to few pixels in flight: a quarter
  of the texels tracing cost 2.8 ms, a sixteenth 1.5, none 0.14 -- the count hardly mattered. Now 0.8-1.0 ms
  plus 0.28 for `gi_sample`.
- The probes trace 4 rays a frame over 32 frames (8 over 16): 0.3 ms.
- The camera's sun ray is coarse past 64 voxels (`CAMERA_SHADOW_LOD_VOXELS`): about 0.3 ms.
- Tried and dropped: tracing candidates in whole 8x8 tiles (no gain: the same cause), a 512-voxel cap on the
  bounce's sun ray (no gain), checking a borrowed sky sample half as far (0.1 ms; not worth a leak).
- Now 14.2 ms (Quilez Security) and 13.8 (Cave) at 2560x1440; the images unchanged.

**F6 (2026-11-29): ReSTIR DI, and the lighting at a quarter of the render resolution** (D13).

- **The emitter list** (`examples/shared/film_emitters.h`): 179 emissive voxels on Lee Chemicals, 3187 on
  Quilez Security, 6409 on Evertides Mall -- far under the texture's 262144, so no merging. The first scan
  walks every voxel of every chunk whose palette has an emitter: 0.7 to 2.3 s on load. Each blob's emitters
  are cached by its contentStamp and palette version, so a break rescans that blob only.
- **ReSTIR DI**: `di_sample` (8 lights by power, temporal reuse of the visibility-applied reservoir) and, in
  `gi_spatial`, spatial reuse and one shadow ray. A light is a voxel: the reservoir is its index, judged
  anywhere without a Jacobian. Its estimate joins the sky's before the accumulation and filters; the GI
  candidates stop counting a hit's emission.
- **At half resolution it did not fit**: on an Evertides Mall interior at 2560x1440 the frame was 26.7 ms with
  DI, 19.2 without -- over the 16.6 budget either way. So, with the user's agreement, **the lighting moved to
  a quarter of the render resolution** (restir-pt's GI pixels): `gi_candidate`, `gi_sample`, `di_sample` and
  `gi_spatial` on a lighting grid whose texel shades one render texel of its 2x2 block a frame, in turn
  (`filmGiTexel`); `gi_upsample` brings it back edge-aware. The mall: 16.25 ms without DI, 19.7 with.
- **The emitter's shadow ray is coarse past 16 voxels** (4x4x4 bricks), stopping 6 voxels short of the light so
  its own brick is not in the way: -1.9 ms. Exact and coarse gave the same image at the lamp tested.
- **Off-screen reflections trace a ray only from glossiness 0.7** (D12 traced every miss): below that the sky,
  dimmed as the texel's sky light is. -1.2 ms on the mall's glossy floor.
- **Now, 2560x1440, DI on**: the mall interior 16.4 ms, Quilez Security 14.6, Cave 12.3.
- Captures: the mall's large screen throws a broad pool of light across the floor that the sky rays gave
  as a faint patch; a lamp column lights the pillars beside it. Next to that lamp the pillars came out dimmer
  at a quarter resolution than at half (the frame's mean the same; the auto-exposure follows the light) -- not
  yet checked against pt-reference.
- Not done (D13): emitter light bouncing on, and emitters in off-screen reflections.

**Specular, after F6 (2026-11-29).** The user: "a way to add a little bit of specular to all materials", and
"the specular seems temporally laggy ... I can clearly see it being reprojected."

- **Base glossiness** (`BASE_GLOSS` 0.25; the panel's slider): the G-buffer raises every non-water material to
  at least this glossy, so the sun's highlight, the sky's sheen and (from 0.3) the screen's reflections all
  see it. Under 0.3 by default: no screen-space reflections, so it costs nothing.
- **No reflection history.** Glossy surfaces drew a GGX lobe sample turned each frame, which reflect_temporal
  averaged over up to 32 frames on the surface -- and the surface is not what a reflection moves with, so it
  trailed. Now every surface reflects the mirror direction, and reflect_spatial (a fixed pattern) blurs it
  as far as the lobe spreads it; reflect_temporal is gone. The material room's glossy floor 10 frames after a
  sidestep is as clean as at rest; the mall interior 15.5 ms (16.4).

**Blurs on the surface (2026-11-29).** The user: the reflection blur "very blocky", and it, and the sun's,
should be "blurred perpendicular to the normal of the surface". reflect_spatial, shadow_soft and shadow_blur
took their taps as discs in screen texels; now `filmSurfaceTap` (film_common.sc) places each tap on the
surface's own plane -- along two tangents, a radius in world units -- and projects it, so a floor seen at a
grazing angle blurs in a flat ellipse on screen, as a lobe or a penumbra does. The reflection's taps turn per
pixel and per frame again (16, Gaussian-weighted; the image's resolve smooths the turning -- no reflection
history): the fixed pattern stamped blocky copies. The mall interior at 2560x1440: 16.3 ms (15.5),
shadow_soft 0.83 and reflect_spatial 0.45 ms.

**Emitters merged by brick, and what the list costs (2026-11-29).** The shaped Islam temple overflowed the list
(over 262144 exposed emissive voxels: a resource pack's emission maps at 16 voxels a block), losing whatever
was scanned after. Now a light is a 4x4x4 brick's exposed emissive voxels of one palette entry: their centroid,
and their exposed faces counted per axis direction, so its projected area towards any point is theirs (three
texels a light; the texture 1536 x 512, still 262144 lights). Measured, 2560x1440:

| | Islam temple | Evertides Mall | Quilez Security | Lee Chemicals |
|---|---:|---:|---:|---:|
| emissive voxels -> lights | 418862 -> 89433 | 6409 -> 1178 | 3187 -> 629 | 179 -> 104 |
| scan on load, on 32 cores (one core; before the byte check) | 29 ms (470; 1653) | 3.8 ms (29; 764) | 3.5 ms (46; 645) | 4.1 ms (27; 2201) |
| assembly, every rebuild (was) | 1.8 ms (2.3) | 0.9 ms (3.2) | 0.6 ms (2.1) | 0.7 ms (2.7) |
| list / upload | 4.2 MB, 1.3 ms | 56 KB | 30 KB | 5 KB |
| DI on the GPU, default view | +1.0 ms | +1.6 ms | | |

- **The scan** walked every voxel of every blob whose component's palette had an emitter -- most of which hold
  none (Lee Chemicals: 6790 blobs, 179 emissive voxels). It now reads the table's material bytes first and skips
  a blob with no emissive slot: 3 to 80 times faster. It runs once on load; a break rescans only its blob.
  Then **on every core**: the stale (blob, component) pairs are found on the caller's thread (each once,
  however many chunks instance it; their tables derived and cache entries made there), scanned in parallel,
  and placed on the caller's thread again -- the temple 470 ms to 29. The cache is keyed by blob and
  component, so a blob two components instance is lit by each one's palette.
- **The assembly** (placing every light, the alias table) runs on every rebuild -- every break; slot powers are
  now worked out once a component instead of once a chunk. Forced every frame (`FILM_EMITTER_REBUILD=1`) it
  did not move the frame time (temple 12.73 ms against 12.65; the mall 9.94 against 10.09): it overlaps the GPU.
- **The GPU's cost does not grow with the count**: a light is drawn through the alias table in two reads, so the
  temple's 89433 cost +1.0 ms and the mall's 1178 +1.6 -- the candidates' evaluation and the shadow ray.
- **Memory**: the texture is a fixed 12 MB (1536 x 512 RGBA32F); only the filled rows are uploaded.
- The merged lights gave the mall's lamp view the same image (mean 81.2 against 81.7 per voxel).

**Moving emitters, and reflections that agree with the scene (2026-11-29).** In the gallery's light room
(24 lamps moving in a dark room) the user saw ghosting, then -- on the glossy floor -- "a strange hollow box
above where the colored reflection is, and some blur artifacts".

- **Ghosting.** The emitters' light was added to the sky's and shared its 32-frame history; the image's resolve
  kept 64 frames for any pixel whose surface stood still. The emitters' estimate now goes its own way
  (gi_spatial's diRawGi, gi_upsample's diRaw) into `di_accumulate` -- 16 frames, 8 while emitters move,
  clamped to this frame's 3x3 -- and three sky_filter levels (strides 1, 2, 4), and joins the sky's light in
  the composite. `film.h` hashes the poses of the chunks that carry lights each frame; while they move
  (frameCount.w, for 8 frames after) the resolve clamps every pixel to its 3x3 and keeps 16 frames.
- **Hollow boxes.** The screen march read last frame's image through the camera's motion alone, so a moving
  lamp's reflection was read where the lamp no longer was. It now reprojects through the hit's own motion
  vector; to bind it, the march and the off-screen ray are two passes (`reflect`, `reflect_trace`: the ray's
  registers out of the march, as the GI candidates' were). The march's hit test was a thick slab (half a metre
  behind what the screen shows): rays passing behind a floating lamp read as reaching it. It now halves the
  step that crossed a surface five times, accepts a crossing within two voxels, and rejects a back face. And a
  near-mirror (glossiness 0.7 and up) now always traces its ray, as far as the probes look, keeping the
  screen's colour only where the march reached the surface that ray hit first: a lamp below the camera shows
  its top on screen, but its reflection shows its bottom, which only the ray can find.
- 2560x1440: the light room 15.0 ms (reflect_trace 0.87). **Over budget: the mall interior 17.5 ms** (16.3) --
  the emitters' own denoising (di_accumulate and three filter levels, ~0.9 ms). Next: run it on the lighting
  grid, before the upsample, at a quarter of the cost.
- A faint red shape remains above one lamp's reflection where the floor mirrors a lamp-lit patch of wall: the
  screen's lighting of that wall, which the ray's estimate (no emitter light) lacks; not resolved.

**The lighting test map (2026-11-29).** The light room grew, at the user's request, into `--scene
lighting-test` (gallery, `light-room` the same): six rooms on a yard, each a condition -- skylight over a
coloured floor, a window room, the moving lamps, a lamp-lit corridor, a courtyard, a mirror hall. 66 lights
from 1268 emissive voxels.

**Walls, and heavier denoising (2026-11-29).** Each lighting-test room has a concrete wall (greys in metre-wide
blotches and a speckle) and a wooden one (planks, seams, grain). The user found the noise "too noticeable": the
sky's history is now 64 frames (32), the emitters' 32 (16; 12 while they move), the image's 24 while emitters
move (16); the sky_filter levels count a history under 16 frames (8) as young, weigh its own value a tenth
(a quarter), and the widest level reaches up to twice its stride for it.

**Performance without quality changes (2026-11-29).** The user asked for speed at no cost to the image. Each
change was checked by a capture diffed against the one before (the mall interior, static): kept only where the
difference was under two runs' own (0.02-0.06 of 255).

- **Kept: the emitters' denoising shares the sky's passes.** di_accumulate is folded into sky_accumulate (the
  same reprojection and surface test; each light its own history, clamp and restarts), and sky_filter levels 1-3
  filter both lights (the same taps and edge tests; each its own young-history weights): four passes fewer. The
  mall interior 17.34 -> 16.74 ms, the lamp room 18.47 -> 17.92, at 2560x1440; the image 0.01 of 255 from before.
- **Tried, no gain, reverted:** projecting the surface-plane taps' frame once a pixel instead of once a tap
  (shadow_soft, shadow_blur, reflect_spatial: their cost is the reads, not the projections); reading the
  visibility first in shadow_soft's blocker search.
- **Where the rest goes**: rays. Without the camera hit's sun ray the G-buffer is 2.61 ms (3.92); without its two
  rays gi_spatial is 0.28 (1.76); gi_candidate, sky_probes and reflect_trace are rays. None is waste. What would
  cut them without touching the image is a faster traversal -- the ray lab's occupancy volume traced the same
  image 3.3-3.6x faster than the engine's query (memory: the ray lab, ~/Development/ProjectV-raylab) -- engine work,
  not this renderer's.
- ~~Still over the 16.6 budget on these two heavy views.~~ Under it since the traversal's own changes
  (2026-11-29, `voxel-storage-tiles.md`, "the march's half steps"): the mall interior 16.82 -> 15.2 ms, the lamp
  room 17.95 -> 15.55, the same image once exposure settles (0.002 of 255 at frame 1500; at frame 300 a faster
  frame has adapted less, which reads as 0.1).

**D14 (2026-11-29): foliage light.** As decided. The island's leaves, needles and vines carry transmission 0.5,
its flowers 0.35, its blades and reeds 0.15 (`island::transmissionOf`; patched into saved worlds on load). Cost
at 2560x1440 (`FILM_LEAF=0|1`): the island's forest view 15.30 -> 16.53 ms (G-buffer +0.8, the leaves' own sun
rays and the third; shadow_soft +0.4, the spread, since removed); a scene with no foliage (Evertides Mall) 15.70 / 15.68, the
same. Gallery: the panel's "leaf light" slider; island: the Graphics menu's Leaf light; `ISLAND_VIEW=backlit` a
crown against the sun for judging it.

**Stability over detail (2026-11-29).** Asked for on the island: the light boiled under a moving camera and the
emitters' never settled. The emitters' history (sky_accumulate) was clamped every frame to the range of this
frame's raw estimate, a still camera too, so it kept the estimate's noise: it is clamped only while emitters move,
and kept 64 frames (32). The reservoirs' temporal reuse (gi_sample, di_sample) read the one lighting texel the
motion lands on, which through foliage was often another voxel, so the history was dropped: it takes the nearest of
that texel's 3x3 on the same surface. M's cap 20 -> 32; the resolve keeps 24 frames under a moving camera (16).
`ISLAND_WOBBLE=degrees` swings the island's view for comparing a moving frame with a still one.

**Foliage's sun rays through to the end (2026-11-29).** The leak in caves (D14's "Foliage lets some sun
through"). Cost, the island world as the user's play left it (`--bench`, 2560x1440, `GALLERY_SUN=-12`): 17.09 /
17.13 ms leaf light off / on before, 17.04 / 17.12 after -- the same; the world, re-saved, now costs 17 ms
whichever (it was 15.3 / 16.5 before it was played in). Evertides Mall 15.83 (15.68 at D14): the 3x3 reuse search.
