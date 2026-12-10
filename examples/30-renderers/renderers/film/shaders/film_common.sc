// film_common.sc -- what every pass of the film renderer shares: its uniforms, the camera's inverse and
// the packings. Most of it is restir-pt's restir_common.sc, copied (the gallery's rule: each renderer reads
// alone); the paths' reservoirs are gone, and the sky's uniform (filmSky) is new.
//
// THE PIPELINE (render.json). "render" is the render resolution, half the window each way.
//    1 gbuffer         render   camera ray + sun shadow ray: position, normal, albedo, material, emission,
//                               the sun's visibility and blocker, the face and rotation for the reconstruction
//    1b normal_blur    render   the shading normal: outside edges bevelled, water's waves
//    1c sky_probes     1/8      far sky visibility: probes placed from the screen, tracing past the near reach
//    2 gi_candidate    GI       ReSTIR GI's candidate: a cosine ray (the sky, or a hit and its sun)
//    2b gi_sample      GI       its temporal reuse
//    2c di_sample      GI       ReSTIR DI: emitters drawn by power, temporal reuse
//    2d gi_spatial     GI       both: neighbours' samples, a visibility ray and an emitter's shadow ray
//    2e gi_upsample    render   the light, edge-aware, from the GI grid to the render resolution
//    3 sky_accumulate  render   that, accumulated on the surface over frames
//    4 sky_filter1/2   render   two edge-stopped blurs of it
//    5 ssao            render   contact occlusion: screen-space, short
//    5b shadow_soft    render   the sun through the BSDF (highlight included), its shadow softened
//    5c shadow_blur    render   the penumbra smoothed
//    5d reflect        render   screen-space specular; where it finds nothing, the sky as occluded as here
//    6 composite       render   direct; the sky light x albedo (diffuse), the specular
//    7 ao_apply        render   the contact AO on the sky light, the sun, the fog, the shafts; the views (G)
//    8 reconstruct     window   the voxel renderer's reconstruction: voxel by voxel, antialiased
//    9 resolve         window   temporal accumulation of the image
//   10-                window   meter, exposure, depth of field, motion blur, bloom; display: the film

#ifndef FILM_COMMON_SC
#define FILM_COMMON_SC

#include <pjv_path_light.sc>   // the sun and sky pt-reference renders by, and pjv_bsdf.sc
#include <pjv_math.sc>         // pjvOctEncode/Decode
#include <pjv_random.sc>       // pjvPcg, pjvRandomUnit24: one PCG state word per pixel
#include <pjv_camera.sc>      // the engine camera: pjvView*, pjvPrevView*
#include <pjv_atmosphere.sc>  // the height layers' optical depth, in closed form

#include <pjv_engine.sc>   // passTargetRes, passInputRes: engine-set
uniform vec4 frameCount;      // x = frame index, y = 1 when the camera or the sun moved this frame, w = 1 while emitters
                              // move (a chunk carrying emissive voxels moved lately: film.h), z the sun:
                              // 1 it moved a little (an orbit's step, a drag), 2 it jumped (restir_pt.h)

// While the sun moves the histories are kept, but short (frameCount.z); when it jumps they start over.
#define FILM_SUN_MOVING_HISTORY 8.0   // the light shafts' and the sky's, frames at most
uniform vec4 filmDenoise;   // z the view (G)
uniform vec4 filmJitter;    // z the light shafts' stride in render texels (2), w 1 = start every history over
uniform vec4 jitterParams;    // xy: where this frame's render texels are traced, off their centres, in texels
uniform vec4 filmLook;      // x SSAO radius (world units), y its strength on the indirect light, z the sun's
                              // penumbra width per unit of blocker distance (0: hard shadows), w the leaves' glow (D14;
                              // 0: no foliage light -- leaves shade as anything else, and stop the sun outright)
uniform vec4 filmHaze;      // the height fog: x density at the ground per world unit (0: off), y the ground's
                              // height, z the height it thins over (e-folding), w the most it hides
uniform vec4 filmAir;       // the aerial haze: x, y, z as filmHaze's, w the distance its onset grows over
uniform vec4 filmPreset;    // x screen-space specular on (reflect.frag), y the specular blur (reflect_spatial.frag: 1 the lobe's own),
                              // z the camera hit's sun traced coarse past this many voxels (0: exact), w every
                              // material's least glossiness (gbuffer.frag: a little specular everywhere)
uniform vec4 filmSky;       // the sky light (sky_trace, sky_accumulate): x the rays' reach (world units), y its
                              // history (frames, still), z the ground bounce's strength (0: off), w the traced
                              // occlusion on (0: the open sky, unoccluded)
uniform vec4 filmWater;     // see-through water (film-water D2-D3): xyz what it absorbs per world unit (r, g, b), at
                            // transparency 0.6; w how far into it the camera's ray goes (world units; 0: water is opaque)
uniform vec4 filmSettings;  // x the G-buffer's trace loop bound (a uniform, so it is not unrolled), y surface
                              // offset (world units, a twentieth of the finest voxel), z the image's longest
                              // history (resolve), w one render texel's width per unit of distance

#define FILM_PI 3.14159265

// Mirrors: what the G-buffer's material word calls one. The film renderer traces no reflections; the resolve
// still keeps a mirror's or water's history short, as restir-pt's does.
#define FILM_MIRROR_GLOSSINESS 0.9

// The views (G, filmDenoise.z).
#define FILM_VIEW_IMAGE    0
#define FILM_VIEW_INDIRECT 1
#define FILM_VIEW_DIRECT   2
#define FILM_VIEW_AO       3
#define FILM_VIEW_SKY      4   // the sky's light alone, before the albedo: its occlusion and colour
#define FILM_VIEW_BOUNCE   5   // the ground bounce's share of it
#define FILM_VIEW_SHAFTS   6
bool filmView(int view) { return abs(filmDenoise.z - float(view)) < 0.5; }

// Where world point P lands on screen (uv, top-left origin) for a camera at `position` looking along
// `forward` -- the inverse of the engine's pjvPerspectiveRay, basis and flip included.
vec2 filmWorldToUV(vec3 P, vec3 position, vec3 forward, vec2 res, out bool inFront) {
    return pjvPerspectiveUV(P, res, position, forward, pjvViewTanHalfFov(), inFront);
}

// An orthonormal basis round unit n.
void filmBasis(vec3 n, out vec3 t, out vec3 b) {
    t = normalize(abs(n.y) < 0.9 ? cross(n, vec3(0.0, 1.0, 0.0)) : cross(n, vec3(1.0, 0.0, 0.0)));
    b = cross(n, t);
}

// Packings into one float each. A float32 holds every integer below 2^24 exactly, so up to 24 bits of
// fields go in as an integer: no bit casts, nothing a render target could flush or canonicalise.
//   a unit vector     octahedral, 12 bits a coordinate (0.05 degrees)
//   a colour 0..1     8 bits a channel, square-root encoded (dark albedo keeps its steps)
//   a material        glossiness and metallic, 8 bits each (as pjvDecodeMaterial reads them)
float filmPackDir(vec3 n) {
    uvec2 q = uvec2(clamp(pjvOctEncode(n) * 0.5 + 0.5, 0.0, 1.0) * 4095.0 + 0.5);
    return float(q.x * 4096u + q.y);
}
vec3 filmUnpackDir(float f) {
    uint u = uint(f);
    return pjvOctDecode(vec2(float(u >> 12u), float(u & 4095u)) / 4095.0 * 2.0 - 1.0);
}
float filmPackColour(vec3 c) {
    uvec3 q = uvec3(sqrt(clamp(c, 0.0, 1.0)) * 255.0 + 0.5);
    return float((q.r << 16u) | (q.g << 8u) | q.b);
}
vec3 filmUnpackColour(float f) {
    uint u = uint(f);
    vec3 s = vec3(float(u >> 16u), float((u >> 8u) & 255u), float(u & 255u)) / 255.0;
    return s * s;
}
float filmPackMaterial(float glossiness, float metallic) {
    return float(uint(clamp(glossiness, 0.0, 1.0) * 255.0 + 0.5) * 256u + uint(clamp(metallic, 0.0, 1.0) * 255.0 + 0.5));
}
vec2 filmUnpackMaterial(float f) {
    uint u = uint(f);
    return vec2(float((u >> 8u) & 255u), float(u & 255u)) / 255.0;
}

// Water: a see-through material polished almost to a mirror -- the Teardown importer's (transparency 0.55,
// glossiness 0.9); its glass is half as glossy. The G-buffer marks it in the bit above the material's
// sixteen (filmUnpackMaterial ignores it), and it shades with waves (normal_blur) and reflects a ray
// (reflect.frag) rather than drawing as a flat mirror.
#define FILM_WATER_BIT 65536.0
bool filmIsWaterMaterial(float transparency, float glossiness) { return transparency > 0.3 && glossiness >= 0.85; }
bool filmIsWater(float packed) { return ((uint(packed) >> 16u) & 1u) != 0u; }

// Foliage (plan D14): the material's transmission, in the six bits above the water bit (sixty-fourths). A leaf
// (FILM_LEAF_FROM and up) wraps the sun round its terminator and glows with the light through it; something thin
// under that (a grass blade) only lets some sun through, softening its shadow.
#define FILM_TRANSMISSION_UNIT 131072.0
#define FILM_LEAF_FROM 0.25
#define FILM_GRASS_REACH 25.0   // finest voxels: a blade this near lets 55% of the sun through (soft grass shadows)
#define FILM_CROWN_DEPTH 18.0   // finest voxels: how far light gets into a crown (it falls as exp(-depth / this))
#define FILM_FOLIAGE_RAYS 3     // the sun's rays through foliage at most, past which it is dark
#define FILM_FOLIAGE_LEFT 0.05  // the sun's share left under which it is dark

// What of the sun a foliage voxel the sun's ray met lets through (D14). `transmission` the voxel's (0: solid,
// none), `leaf` whether the receiver is a leaf, `index` which ray met it (0 the first), `depth` how far along
// the sun from where the rays began (world units). A blade within FILM_GRASS_REACH: 55% (soft grass shadows),
// further: none. The first leaf a leaf's own ray meets is its own crown: 0.3 x exp(-depth / FILM_CROWN_DEPTH);
// anything else's, a crown overhead: 0.18 x exp(-depth / 3 FILM_CROWN_DEPTH). Every further leaf: half.
float filmFoliageThrough(float transmission, bool leaf, int index, float depth, float finest) {
    if (transmission <= 0.0) return 0.0;
    if (transmission < FILM_LEAF_FROM) return depth < FILM_GRASS_REACH * finest ? 0.55 : 0.0;
    float reach = (leaf ? 1.0 : 3.0) * FILM_CROWN_DEPTH * finest;
    if (index == 0) return (leaf ? 0.3 : 0.18) * exp(-depth / reach);
    return 0.5;
}
float filmPackTransmission(float transmission) { return floor(clamp(transmission, 0.0, 1.0) * 63.0 + 0.5) * FILM_TRANSMISSION_UNIT; }
float filmTransmission(float packed) { return float((uint(packed) >> 17u) & 63u) / 63.0; }

float filmLum(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// The camera ray through uv (0..1 across this pass's target, the jitter already added), built as the
// engine's pjvPerspectiveRay builds it.
vec3 filmViewDirection(vec2 uv) {
    return pjvViewRayDirection(uv, passTargetRes.xy);
}

// Distance fog: height fog -- densest at the ground (filmHaze.y), thinning with altitude over
// filmHaze.z -- integrated along the view ray exactly (an exponential's integral), so it has no onset and
// no edge: it starts as a faint haze and builds smoothly, and a ray climbing away from the ground (towards
// a hill's top, or the sky) collects less of it than one skimming the ground. It fades towards the air's
// colour in that direction (pathAir: the horizon's haze and the aureole), so the far distance melts into
// the horizon it stands against. filmHaze.x the density at the ground per world unit (0: none), w the
// most it ever hides.
//
// `lit` (0..1) is how lit the air in front of the surface is: the haze hides what is behind it everywhere,
// but only adds its own glow where daylight reaches it -- in a dark interior the air is dark too, and a
// sky-coloured veil over black walls read as grey once the exposure rose to meet it.
// The optical depth of one exponential height layer (density, ground, height, -) along the view ray.
float filmLayerDepth(vec4 layer, vec3 d, float t) {
    if (layer.x <= 0.0) return 0.0;
    float H = max(layer.z, 1e-3);
    float above = max(pjvViewPosition().y - layer.y, -4.0 * H);
    float rise = max(pjvHeightLayerRise(d.y, t, H), -20.0);
    return pjvHeightLayerOpticalDepth(layer.x * exp(-above / H), rise, t);
}

// Two layers: the ground fog (filmHaze), dense low down and gone a short way up, and the aerial haze
// (filmAir), thin but over the scene's whole height -- what takes a far mountain's contrast and turns it
// towards the sky behind it, so distance reads as distance however high the camera and the far side stand.
// The aerial haze thickens with distance: its depth is the layer's times t / filmAir.w (a density growing
// linearly from the camera), so the foreground keeps its contrast and the far distance does not.
vec3 filmFog(vec3 colour, vec3 d, float t, float lit) {
    if (t < 0.0 || (filmHaze.x <= 0.0 && filmAir.x <= 0.0)) return colour;
    float ground = filmLayerDepth(filmHaze, d, t);
    float air = filmLayerDepth(filmAir, d, t) * min(t / max(filmAir.w, 1e-3), 2.0);
    float amount = min(1.0 - exp(-(ground + air)), filmHaze.w);
    return colour * (1.0 - amount) + pathAir(d) * (amount * lit);
}

// Is (x, n) the same surface as (x0, n0) seen at distance t0, as far as a render texel can tell? Off its
// plane by more than a sliver is another surface -- the sliver growing with the texel's width at that
// distance; once that width passes a voxel the normals stop counting (one texel spans several faces, and
// the jitter lands on any of them).
bool filmSameSurfaceScaled(vec3 x, vec3 n, vec3 x0, vec3 n0, float t0, float texels) {
    float texel = t0 * filmSettings.w * texels;
    float voxel = 20.0 * filmSettings.y;
    float minCos = texel > voxel ? -0.5 : 0.9;
    return dot(n, n0) > minCos && abs(dot(x - x0, n0)) < 0.004 * t0 + 4.0 * filmSettings.y + 2.0 * texel;
}
bool filmSameSurface(vec3 x, vec3 n, vec3 x0, vec3 n0, float t0) {
    float texel = t0 * filmSettings.w;
    float voxel = 20.0 * filmSettings.y;
    float minCos = texel > voxel ? -0.5 : 0.9;
    return dot(n, n0) > minCos && abs(dot(x - x0, n0)) < 0.004 * t0 + 4.0 * filmSettings.y + 2.0 * texel;
}

// A tap on the surface's own plane, for the blurs that should be round on the surface, not on the screen
// (reflect_spatial, shadow_soft, shadow_blur): P moved by `disc` (the unit disc) times `radius` (world units)
// along T and B, the plane's axes (perpendicular to the normal), and projected to this pass's target. A floor
// seen at a grazing angle then blurs in a flat ellipse on screen, as its lobe or penumbra does, not a circle.
// False when the tap falls off the screen or behind the camera.
bool filmSurfaceTap(vec3 P, vec3 T, vec3 B, vec2 disc, float radius, out ivec2 q) {
    bool inFront;
    vec2 uv = pjvViewUV(P + (T * disc.x + B * disc.y) * radius, passTargetRes.xy, inFront);
    q = ivec2(floor(uv * passTargetRes.xy));
    return inFront && uv.x >= 0.0 && uv.y >= 0.0 && uv.x < 1.0 && uv.y < 1.0;
}

// The lighting grid (gi_candidate, gi_sample, di_sample, gi_spatial): a quarter of the window's pixels each way,
// one texel a 2x2 block of render texels. Each frame it shades one texel of its block -- each in turn, the
// diagonals first -- so over four frames every render texel is a visible point; gi_upsample brings the light
// back to the render resolution. (restir-pt's GI pixels, its surface pass's turn.)
ivec2 filmGiTexel(ivec2 g, ivec2 renderSize) {
    int turn = int(mod(frameCount.x, 4.0));
    ivec2 offset = turn == 0 ? ivec2(0, 0) : turn == 1 ? ivec2(1, 1) : turn == 2 ? ivec2(1, 0) : ivec2(0, 1);
    return min(g * 2 + offset, renderSize - ivec2(1, 1));
}
// The same surface, as far as a lighting texel (two render texels wide) can tell.
bool filmSameSurfaceGi(vec3 x, vec3 n, vec3 x0, vec3 n0, float t0) { return filmSameSurfaceScaled(x, n, x0, n0, t0, 2.0); }

#endif
