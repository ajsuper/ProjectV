$input v_color0
$input v_texcoord0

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

#include <bgfx_shader.sh>
#include <pjv_camera.sc>      // the engine camera: pjvView*, pjvPrevView*
#include <pjv_random.sc>     // pjvInterleavedGradientNoise
#include "film_common.sc"

SAMPLER2D(gPos, 0);
SAMPLER2D(gNormal, 1);
SAMPLER2D(gAlbedo, 2);
SAMPLER2D(gDirect, 3);
SAMPLER2D(gFace, 4);
SAMPLER2D(gSoftNormal, 7);

#define SOFT_SEARCH_TAPS 16
#define SOFT_FILTER_TAPS 32
// Render texels' widths at this distance: the widest half-penumbra, and how far step 1 looks. A cost cap that
// must rarely bind: it is in texels, so it binds near the camera, where it clipped a penumbra to a hard edge
// that the same shadow seen from further off kept whole (16: a 20 cm half-penumbra, 5 m from its blocker, was
// cut to 15 cm seen from 5 m). The taps are as many however wide the disc; only their reads spread out.
#define SOFT_MAX_RADIUS 48.0

// Foliage (plan D14, filmLook.w its glow's strength; 0: off) -- Santa Fe's leaf light, for this look. A leaf wraps
// the sun round its terminator (FILM_LEAF_WRAP), and glows with the light through it: its colour, warmed
// (FILM_LEAF_TINT), most looking toward the sun through it, a little from anywhere, brighter at its voxel face's rim
// on the sun's side (light in at the far side reaches the near face's edge first). The glow's visibility is the
// G-buffer's (from the voxel's centre: its far side's sun), or that of the lit leaves within FILM_LEAF_SPREAD at
// about its depth, if better: light the crown's edge finds carries on into it.
#define FILM_LEAF_WRAP 0.5
#define FILM_LEAF_TINT vec3(1.3, 1.08, 0.55)
#define FILM_LEAF_SPREAD 15.0        // finest voxels
#define FILM_LEAF_SPREAD_SHARE 0.6   // of the best neighbour's visibility
#define FILM_LEAF_SPREAD_TAPS 12

// Where P sits on its voxel face, as a glow multiplier: 0.7 in the middle to 1 at the rim, the sun's side brighter.
float filmLeafRim(vec3 P, vec3 N, vec3 faceCentre, float edge, vec3 toSun) {
    vec3 d = P - faceCentre;
    d -= N * dot(d, N);
    float halfEdge = max(edge * 0.5, 1e-6);
    vec3 an = abs(N);
    vec3 t = abs(d) / halfEdge;
    float rim = clamp(max(max(t.x * (1.0 - an.x), t.y * (1.0 - an.y)), t.z * (1.0 - an.z)), 0.0, 1.0);
    vec3 Lt = toSun - N * dot(toSun, N);
    float along = dot(d, Lt) / max(halfEdge * length(Lt), 1e-6);
    float ramp = rim * rim * mix(0.45, 1.0, clamp(0.5 + 0.5 * along, 0.0, 1.0));
    return mix(0.7, 1.0, clamp(ramp, 0.0, 1.0));
}

// The i-th of n points of a golden-angle spiral filling the unit disc, turned by `turn`.
vec2 softDisc(int i, int n, float turn) {
    float r = sqrt((float(i) + 0.5) / float(n));
    float a = float(i) * 2.39996323 + turn;
    return vec2(cos(a), sin(a)) * r;
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    if (surface.w < 0.0) { gl_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0); gl_FragData[1] = vec4(0.0, 0.0, 0.0, 0.0); return; }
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
        vec4 face = texelFetch(gFace, p, 0);
        float rim = face.w > 0.0 ? filmLeafRim(P, N, face.xyz, face.w, toSun) : 1.0;
        float toward = max(dot(normalize(P - pjvViewPosition()), toSun), 0.0);
        glow = ab.rgb * FILM_LEAF_TINT * SUN_COLOR * (toward * toward * toward + 0.22) * rim * filmLook.w;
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

    // The glow's visibility: its own, or carried in from the lit leaves round it at about its depth (screen
    // taps: a crown is a volume, not a plane), the nearer counting more.
    float glowVis = vis;
    if (leaf) {
        float spread = FILM_LEAF_SPREAD * finest;
        float pixels = min(spread / texel, 32.0);
        float turn = 6.2831853 * fract(pjvInterleavedGradientNoise(vec2(p) + 17.0) + frameCount.x * 0.618034);
        ivec2 last = ivec2(passTargetRes.xy) - ivec2(1, 1);
        float best = 0.0;
        for (int i = 0; i < FILM_LEAF_SPREAD_TAPS; i++) {
            vec2 d = softDisc(i, FILM_LEAF_SPREAD_TAPS, turn);
            ivec2 q = clamp(p + ivec2(d * pixels), ivec2(0, 0), last);
            vec4 qs = texelFetch(gPos, q, 0);
            if (qs.w < 0.0 || abs(qs.w - surface.w) > spread) continue;
            if (filmTransmission(texelFetch(gDirect, q, 0).a) < FILM_LEAF_FROM) continue;
            best = max(best, texelFetch(gAlbedo, q, 0).a * (1.0 - 0.5 * length(d)));
        }
        glowVis = max(vis, FILM_LEAF_SPREAD_SHARE * best);
    }

    // Out: the light unshadowed and one visibility, so that their product is the direct's and the glow's,
    // each under its own (shadow_blur averages the visibility).
    float shown = max(vis, glowVis);
    vec3 light = shown > 1e-4 ? (sunLit * vis + glow * glowVis) / shown : sunLit;
    gl_FragData[0] = vec4(light, shown);
    gl_FragData[1] = vec4(radius, 0.0, 0.0, 0.0);
}
