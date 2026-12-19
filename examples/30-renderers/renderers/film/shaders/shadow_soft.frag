layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[2];

// shadow_soft.frag -- render resolution, after the SSAO: the sun's light through the surface's BSDF
// (pjv_bsdf.sc: the diffuse lobe and the specular highlight), with a soft-edged shadow.
//
// The sun is a disc (PATH_SUN_HALF_ANGLE), and a glossy surface mirrors the whole of it: its lobe is
// widened by the disc's half-width before it is evaluated at the disc's centre, so a mirror shows a sun
// the disc's size rather than a point, and a rough surface is unchanged.
//
// The G-buffer traces one shadow ray at the sun's centre: a hard edge, noise-free. A real sun is a disc,
// so its shadow's edge is a penumbra as wide as the blocker's distance times the disc's angle
// (filmLook.z, the width per unit of distance). Here, as in PCSS, from the screen -- its taps on the surface's
// own plane (filmSurfaceTap), so a penumbra is round on the ground and foreshortened on screen:
//   1. look for shadowed texels of this surface within reach; their blockers' mean distance sizes the
//      penumbra (none found: nothing to soften -- a lit texel far from a shadow, or a shadow's interior);
//   2. average the sun's visibility over a disc of that width, on this surface only (plane and normal),
//      so a shadow does not soften across a step onto another face.
// The taps turn each frame and per pixel; shadow_blur.frag then averages what is left of the pattern over a
// share of the penumbra's width, on the surface, so the penumbra is smooth in each frame alone -- not only
// once the resolve has accumulated it, which it cannot while the sun moves (the direct light keeps no
// history that could lag the sun).
//
// Outputs: sunRaw -- rgb the sun's light leaving the surface towards the camera unshadowed (BSDF x sun x
// cosine), a the visibility; sunPenumbra -- r the penumbra's half-width in render texels (0: a hard edge or
// none, nothing for the blur to do).
// Inputs: 0-5 the G-buffer (gPos 0, gNormal 1 -- w the blocker distance, gAlbedo 2 -- a the visibility,
// gDirect 3 -- a the material); 7 gSoftNormal (resource): the blurred normal the light is shaded with
// (normal_blur.frag) -- the shadow's plane and normal tests keep the G-buffer's.

#include <pjv_compat.glsl>
#include <pjv_camera.sc>      // the engine camera: pjvView*, pjvPrevView*
#include <pjv_random.sc>     // pjvInterleavedGradientNoise
#include "film_common.sc"

SAMPLER2D(gPos, 0);
SAMPLER2D(gNormal, 1);
SAMPLER2D(gAlbedo, 2);
SAMPLER2D(gDirect, 3);
SAMPLER2D(gSoftNormal, 7);

#define SOFT_SEARCH_TAPS 16
#define SOFT_FILTER_TAPS 32
// Render texels' widths at this distance: the widest half-penumbra, and how far step 1 looks. A cost cap that
// must rarely bind: it is in texels, so it binds near the camera, where it clipped a penumbra to a hard edge
// that the same shadow seen from further off kept whole (16: a 20 cm half-penumbra, 5 m from its blocker, was
// cut to 15 cm seen from 5 m). The taps are as many however wide the disc; only their reads spread out.
#define SOFT_MAX_RADIUS 48.0

// Foliage (plan D14, filmLook.w its glow's strength; 0: off) -- Santa Fe's leaf light, for this look. A leaf wraps
// the sun round its terminator (FILM_LEAF_WRAP), and glows with the light through it: its diffuse colour, warmed
// (FILM_LEAF_TINT), only looking toward the sun through it (FILM_LEAF_LOBE: none with the sun behind the camera),
// the most on a face turned from the sun, flat over each face (a shape within a voxel read as cubes). It is under
// the leaf's own visibility, from its voxel's centre. (Lit leaves' visibility once spread to the leaves round
// them on screen, to carry light into a crown: it drew a soft disc round each lit leaf on the canopy behind it.)
#define FILM_LEAF_WRAP 0.5
#define FILM_LEAF_TINT vec3(1.3, 1.08, 0.55)
#define FILM_LEAF_LOBE 4.0           // the forward lobe's power: half strength 33 degrees from the sun
#define FILM_LEAF_EDGE_ON 0.35       // the glow of a face edge-on to the sun, of one turned from it
#define FILM_LEAF_GAIN 1.5           // x filmLook.w (0.6) x the tint: at its peak about what a face square to the sun takes

// The i-th of n points of a golden-angle spiral filling the unit disc, turned by `turn`.
vec2 softDisc(int i, int n, float turn) {
    float r = sqrt((float(i) + 0.5) / float(n));
    float a = float(i) * 2.39996323 + turn;
    return vec2(cos(a), sin(a)) * r;
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    if (surface.w < 0.0) { pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0); pjv_FragData[1] = vec4(0.0, 0.0, 0.0, 0.0); return; }
    vec4 nb = texelFetch(gNormal, p, 0);
    vec4 ab = texelFetch(gAlbedo, p, 0);
    vec3 P = surface.xyz;
    vec3 N = normalize(nb.xyz);
    vec3 toSun = normalize(SUN_DIR);
    vec3 shadingN = normalize(texelFetch(gSoftNormal, p, 0).xyz + vec3(0.0, 1e-6, 0.0));
    float facing = max(dot(shadingN, toSun), 0.0);
    float packed = texelFetch(gDirect, p, 0).a;
    vec2 material = filmUnpackMaterial(packed);
    PjvBsdf bsdf = pjvBsdf(ab.rgb, material.x, material.y);
    // Water's waves too short for a texel to hold (gSoftNormal.w) roughen the lobe: slope variance s2 is a GGX alpha^2 of 2 s2.
    float lostSlope = texelFetch(gSoftNormal, p, 0).w;
    bsdf.alpha = sqrt(bsdf.alpha * bsdf.alpha + 0.25 * PATH_SUN_HALF_ANGLE * PATH_SUN_HALF_ANGLE + 2.0 * lostSlope);
    vec3 f;
    float pdf;
    pjvBsdfEvaluate(bsdf, shadingN, normalize(pjvViewPosition() - P), toSun, f, pdf);
    vec3 sunLit = facing > 0.0 ? f * SUN_COLOR * facing : vec3(0.0, 0.0, 0.0);
    float texel = max(filmSettings.w * surface.w, 1.0e-4);           // a render texel's width here
    float finest = filmSettings.y * 20.0;                             // the finest voxel's edge

    // Foliage: the wrap's extra light, and the glow (its own visibility below).
    bool leaf = filmLook.w > 0.0 && filmTransmission(packed) >= FILM_LEAF_FROM;
    vec3 glow = vec3(0.0, 0.0, 0.0);
    if (leaf) {
        float raw = dot(shadingN, toSun);
        float wrapped = max((raw + FILM_LEAF_WRAP) / (1.0 + FILM_LEAF_WRAP), 0.0);
        sunLit += ab.rgb / 3.14159265 * SUN_COLOR * max(wrapped - max(raw, 0.0), 0.0);
        float toward = max(dot(normalize(P - pjvViewPosition()), toSun), 0.0);
        // Through the leaf, the most where the sun meets its far side square on: a face turned from the sun
        // glows more than one edge-on to it, so a voxel's faces stay apart (not one flat colour).
        float through = FILM_LEAF_EDGE_ON + (1.0 - FILM_LEAF_EDGE_ON) * max(-raw, 0.0);
        glow = ab.rgb / 3.14159265 * FILM_LEAF_TINT * SUN_COLOR * pow(toward, FILM_LEAF_LOBE) * through * FILM_LEAF_GAIN * filmLook.w;
    }

    // The sun's visibility: the G-buffer's, softened over the penumbra (below).
    float vis = ab.a;
    float radius = 0.0;
    if ((facing > 0.0 || leaf) && filmLook.z > 0.0) {
        ivec2 last = ivec2(passTargetRes.xy) - ivec2(1, 1);
        float plane = finest * 1.5 + texel;                                 // "the same surface", along N
        float turn = 6.2831853 * fract(pjvInterleavedGradientNoise(vec2(p)) + frameCount.x * 0.618034);
        // Taps on the surface's plane (filmSurfaceTap): a penumbra is round on the ground, not on the screen.
        vec3 T, B;
        filmBasis(N, T, B);
        float reach = SOFT_MAX_RADIUS * texel;   // world units

        // 1. The blockers within reach.
        float blockers = ab.a < 0.5 && nb.w > 0.0 ? nb.w : 0.0;
        float found = ab.a < 0.5 && nb.w > 0.0 ? 1.0 : 0.0;
        for (int i = 0; i < SOFT_SEARCH_TAPS; i++) {
            ivec2 q;
            if (!filmSurfaceTap(P, T, B, softDisc(i, SOFT_SEARCH_TAPS, turn), reach, q)) continue;
            vec4 qs = texelFetch(gPos, q, 0);
            vec4 qn = texelFetch(gNormal, q, 0);
            if (qs.w < 0.0 || abs(dot(qs.xyz - P, N)) > plane || dot(qn.xyz, N) < 0.9) continue;
            if (texelFetch(gAlbedo, q, 0).a < 0.5 && qn.w > 0.0) { blockers += qn.w; found += 1.0; }
        }
        radius = found > 0.0 ? min(0.5 * (blockers / found) * filmLook.z / texel, SOFT_MAX_RADIUS) : 0.0;   // texels' widths
        if (radius >= 0.5) {
            // 2. The visibility over the penumbra's disc, on this surface.
            float worldRadius = radius * texel;
            float sum = ab.a;
            float weight = 1.0;
            for (int i = 0; i < SOFT_FILTER_TAPS; i++) {
                ivec2 q;
                if (!filmSurfaceTap(P, T, B, softDisc(i, SOFT_FILTER_TAPS, turn), worldRadius, q)) continue;
                vec4 qs = texelFetch(gPos, q, 0);
                if (qs.w < 0.0 || abs(dot(qs.xyz - P, N)) > plane || dot(texelFetch(gNormal, q, 0).xyz, N) < 0.9) continue;
                sum += texelFetch(gAlbedo, q, 0).a;
                weight += 1.0;
            }
            vis = sum / weight;
        } else {
            radius = 0.0;
        }
    }

    // Out: the light unshadowed and its visibility (shadow_blur averages the visibility); the glow is under the
    // leaf's own (its sun ray left from the voxel's centre: the far side's sun).
    pjv_FragData[0] = vec4(sunLit + glow, vis);
    pjv_FragData[1] = vec4(radius, 0.0, 0.0, 0.0);
}
