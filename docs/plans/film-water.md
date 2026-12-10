# Film water: waves on a switch, and water you see into

Status: **in progress** (approved 2026-12-09; Q1-Q3 answered). W1, W2 built; W3 in progress (white water, the clarity, per-voxel waves). Asked for by the user from the falling-sand demo
([falling-sand](falling-sand.md)): "the water shader needs serious work. I really want this for the film water:
toggleable waves, with transparency ... Just a simple depth based transparency, no refraction or complex internal
reflections."

## Today

Film ([film-renderer](film-renderer.md)) knows water by its material (`filmIsWaterMaterial`: transparency over 0.3,
glossiness 0.85 or more) and marks it in the G-buffer (`FILM_WATER_BIT`). Then:

| Where | What water gets |
|---|---|
| `normal_blur.frag` | Upward faces take a moving sea's normal (flow noise), always; `Settings::waterFlowX/Z` drifts it |
| `reflect_trace.frag`, `reflect.frag` | One exact reflection ray a pixel, never blurred |
| `shadow_soft.frag` | Waves too short for a texel roughen the sun's highlight |
| `resolve.frag` | History held to 8 frames |
| Everything else | Water is an **opaque** surface: its own albedo under the sun and sky, plus the reflection |

So a pool is a tinted mirror over nothing: the bottom, a sand bank under the surface, a stream's far side never
show. Programs that draw water with film: the falling-sand demo (water cells), the island's river (`river.md`),
Voxel Mayhem's maps (the Teardown importer's water).

## Decisions

**D1. Waves are a setting.** `film::Settings::waterWaves` (on by default: every program's water stays as it is). Off,
`normal_blur` gives water its face's flat normal, and `shadow_soft` takes no wave roughness. *Why:* the user's ask;
a falling-sand pool whose surface is cells has its own ripples, and flow noise over them is noise on noise.

**D1b. The waves per voxel** (asked for by the user after W2: "so that it stays nice and voxely").
`waterWavesPerVoxel` (on by default): each voxel's top face takes the waves' slope at its centre, seen from straight
above and averaged over a voxel (or a texel, where a voxel is smaller) -- one flat facet a voxel, the same from every
view. Off: the smooth waves, per pixel. A uniform of its own, `filmWaterWaves` (x).

**D2. Transparency is seeing through water to what is behind it, faded by the distance in water.** No refraction
(the ray goes straight on), no light scattered inside, no caustics. The colour behind the surface is

```
behind   = bottomAlbedo * light * T      T = exp(-absorb * d)   d: the camera ray's length in water
seen     = reflection * F + (1 - F) * (behind + waterColour * light * (1 - T))
```

`F` the Fresnel term film already gives the reflection; `absorb` per colour channel per metre (red lost first);
`waterColour` the water's own albedo, as the material gives it. Shallow water shows the bottom nearly as it is; deep
water fades to the water's colour. *Why:* the user's "simple depth based transparency".

**D3. The camera's ray goes on through the water in the G-buffer pass, by peeling.** Film's trace cannot skip a
material: a ray inside water hits the next water voxel. When the camera's ray hits water it carries on from past
that hit, as foliage's sun ray already does (D14 of film-renderer), from the same one call site in `gbuffer.frag`'s
loop (shader-unroll memory: call sites, not iterations, cost SPIR-V ids). Each step skips the box the trace returns:
a settled body of water is mostly whole tiles of one material, so a step crosses up to a tile, not a voxel. It stops
at the first thing that is not water (the bottom: its albedo), at `waterReach` metres of water (deep enough that
`T` is about zero: the bottom is not needed), or after `FILM_WATER_STEPS` (8) traces, treated as deep. *Why:* no
change to the scene's traversal (a material mask in `pjvRaySceneIntersectFrom` would cost every ray of every
renderer a material read); only water pixels pay.

**D4. The bottom is lit by the light the water's surface gets.** No second shadow ray: `light` in D2 is the surface
pixel's own sun visibility and sky light, which film has computed already, and the sun's way down through the
water is faded by `exp(-absorb * depth / sunY)` (the depth below the surface along the sun). *Why:* simple and
cheap; a shadow under water (a rock's, on the bottom) is the surface's shadow, which is wrong only under an
overhang that shades the bottom but not the surface -- acceptable for "simple".

**D5. One new G-buffer target.** `gBehind` (RGBA16F): the bottom's albedo (rgb) and the length in water (a; < 0:
not water, or the peel gave up: deep). Written in `gbuffer.frag`, read where the surface's light is put together
(`composite.frag` and `ao_apply.frag`, where the sun joins). *Why:* the G-buffer's existing targets are full.

**D6. Settings.** `waterWaves` (D1), `waterClear` (D2-D5 on or off; off is today's opaque water and no
`gBehind` work), `waterAbsorb` (vec3, per metre; (1.4, 0.45, 0.35) by default: at first (0.45, 0.09, 0.06), which the user found "a little too clear"), `waterReach`
(metres, 3). The gallery's panel gets them; the falling-sand demo a key for each.

**D7. White water is the material's: its transparency sets its clarity.** `absorb` in D2 is scaled by
`(0.3 / (transparency - 0.3))^2` -- water at transparency 0.6 (the Teardown importer's, the island's) fades as
`waterAbsorb` says, clearer water less (0.2 at 0.95), cloudier much more (36 at 0.35: a stream 15 cm through goes
nearly white; the first cut's linear `(1 - transparency) / 0.4` left it 90% clear) -- and the water's own colour is its albedo, so a whiter,
cloudier shade reads as white water. Which water is white is the program's (Q2): the falling-sand demo gives water
cells that fall fast or have just splashed a "white water" shade (white albedo, transparency 0.35), chosen as it
writes them back, the way sand has its shades. *Why:* the user's "make water whiter depending on certain
conditions"; film cannot see a cell's velocity, and the conditions are a program's look.

## Milestones

| | What | Check |
|---|---|---|
| **W1** | D1: the waves' switch; the falling-sand demo's key | Captures, on and off; the island's river unchanged with it on |
| **W2** | D2-D6: the peel, `gBehind`, the blend; in the falling-sand demo | The pool's bottom and the sand under water show; GPU ms by pass at 2560x1440 with a screen of water, and with none (no cost) |
| **W3** | White water (D7) in the falling-sand demo; the other water: the island's sea, the Terraformer's, the ultra-res river (Mayhem draws with restir-pt, not film); tuning `waterAbsorb`; `waterClear` on by default (Q1) | The user's look in each |
| **W4** | Steam and glass through the same peel (Q3): any see-through material that is not water, with its own fade | The user's look |
| **W5** | Speed: the peel crosses a solid tile of one see-through material whole, not voxel by voxel | GPU ms at 2560x1440 on the island's shore |

## Open questions

Answered (2026-12-09):
- **Q1.** `waterClear` on by default for every film program? **Yes**, once W3's look is agreed.
- **Q2.** Streams seen from the side become nearly clear: should falling water read white? **Yes**, "make water
  whiter depending on certain conditions" (D7).
- **Q3.** Steam and glass? **Served by the same technique** (W4).

## As built

**W1** (2026-12-09). `film::Settings::waterWaves` (on by default). Off, `filmNormals.y` (the waves' clock) goes as
-1 and `normal_blur` keeps water's flat face normal, with no lost slope, so `shadow_soft` takes no wave roughness
either: no new uniform. The falling-sand demo's V switches it.

**W2** (2026-12-09). See-through water, in the G-buffer pass alone:
- **The peel** never moves the ray's origin (a ray started inside a voxel reads it as a hit at 0 with no normal:
  only the edges of voxels showed through, the user's first look). `FILM_KIND_WATER` asks for the nearest hit
  beyond a distance (`maxDistance` carries it for that kind), and the march itself passes every see-through voxel
  with `pjv_scene.sc`'s in-march peel (`PJV_SCENE_TRANSPARENCY` in `gbuffer.frag`; analytic, never given up as too
  faint), stopping at the first solid one within `waterReach`. Stepping box by box was a voxel a step (the user:
  "the limit is way too low"); now `FILM_WATER_STEPS` (4) is only for where another component's bounds overlap.
- **A library fix**: `pjvGridEntryT` returned a negative entry for a ray starting inside the grid, which the solo
  pass read as a miss, so the grid round the camera never peeled in place (the user: "transparency goes away when I
  get closer"). It returns 0 there now, as `pjvLooseEntryT` does.
- **No `gBehind` (D5 dropped)**: the bottom takes the surface's light (D4), so the see-through colour is written as
  the water's albedo in `gAlbedo`.
- **Cost**, the falling-sand demo's start view at 1600 x 900 (`SAND_PASS_MS=1`): G-buffer 0.94 ms without the
  transparency flag, 1.15 with it and the water opaque, 2.45 see-through (the GPU frame 7.2, 7.4, 8.7 ms). The flag
  costs every film program 0.2 ms here: before `waterClear` goes on by default (W3), a G-buffer without it for
  programs that keep water opaque, or measured acceptable.
- The user's look: "pretty good".

**W3, first part** (2026-12-09):
- **White water (D7)**: the falling-sand demo draws a liquid moving 0.5 cells a tick or more (1.5 m/s; first 0.75 -- the user: it should turn white more easily; `Automaton::rushing`,
  `kRush`) with a "white water" shade (transparency 0.35, a pale albedo), chosen as blocks are written back
  (`blockMaterials`' `rushOf`); starting or stopping rushing counts as a visible change, so a block is redrawn
  when its water calms. D7's clarity became `(0.3 / (transparency - 0.3))^2`: the linear first cut left a
  15 cm stream 90% clear. The user: "it looks good".
- **`waterAbsorb`** (1.4, 0.45, 0.35): the first (0.45, 0.09, 0.06) was "a little too clear".
- **Per-voxel waves (D1b)**, on by default.
- **On by default** (Q1): `waterClear = true`.
- **The island's sea is film's water**: it was only glossy (no waves, opaque). Its palette's water is now
  transparency 0.6, glossiness 0.95, ior 1.33, and `island::applyWater` gives worlds saved before it the same as
  they load (as `applyTransmission` does for leaves). The user: "that water looks great, but the transparency
  rendering is just too slow at full res" -- accepted for now.
- **Why it is slow**: the in-march peel consumes water a voxel at a time, also inside a solid tile of one material
  (`pjv_scene.sc`'s tile march steps a solid block's leaf voxel by voxel). A ray through 3 m of water at 5 cm is
  ~60 steps, more at the island's finer voxels. W5: step over a solid see-through tile whole.
- Not yet looked at: the Terraformer's water and the ultra-res river, with it on.

