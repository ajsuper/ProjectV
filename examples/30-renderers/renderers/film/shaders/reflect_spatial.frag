layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// reflect_spatial.frag -- render resolution, after reflect.frag: the glossy reflection's one mirror ray a texel,
// blurred over the neighbours whose rays the lobe could have sent -- the lobe's blur, in screen space. (Stochastic screen-space reflections'
// resolve, Stachowiak 2015, without the BRDF-ratio weights: a lobe's rays are alike enough across one
// surface that an even average is close, and it is what keeps a grazing glossy floor from sparkling.)
//
// The footprint is what the lobe spreads a reflection over, seen from here: a reflected point the ray's
// length away moves about length * alpha across the lobe, so neighbours within that distance on the surface
// saw the same blur of the world. In render texels: length * alpha / (t * texel width per unit distance),
// up to FILM_REFLECT_RADIUS. A sharp lobe or a near reflection keeps a small one and stays sharp; a rough
// lobe reflecting the far distance (the sky) takes the widest.
//
// FILM_REFLECT_TAPS taps on a Vogel disc in the surface's own plane (filmSurfaceTap: round on the surface, an
// ellipse on screen), turned per pixel and per frame -- the image's resolve smooths the turning; a fixed
// pattern stamped blocky copies -- Gaussian-weighted, each counted when it is the same surface -- face normal, plane, glossiness within 0.1 -- and
// weighted 1 / (1 + luminance) (Karis): a lone bright ray (the sun's disc through a rough lobe) is spread,
// not stamped as a blotch. Mirrors and water pass through: their one ray is exact.
//
// Inputs: 0 reflection, 1 reflectHit (reflect.frag); 2 gPos, 3 gNormal, 4 gDirect (resources).
// Output: reflectSpatial -- as reflection (rgb the light times the specular albedo, a how much it replaces).

#include <pjv_compat.glsl>
#include "film_common.sc"

SAMPLER2D(reflection, 0);
SAMPLER2D(reflectHit, 1);
SAMPLER2D(gPos, 2);
SAMPLER2D(gNormal, 3);
SAMPLER2D(gDirect, 4);

#define FILM_REFLECT_TAPS   16
#define FILM_REFLECT_RADIUS 24.0   // render texels, at most

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 centre = texelFetch(reflection, p, 0);
    float packed = texelFetch(gDirect, p, 0).a;
    vec2 material = filmUnpackMaterial(packed);
    vec4 surface = texelFetch(gPos, p, 0);
    if (centre.a <= 0.0 || surface.w < 0.0 || filmIsWater(packed) || material.x >= FILM_MIRROR_GLOSSINESS) {
        pjv_FragColor = centre;
        return;
    }
    vec3 x = surface.xyz;
    vec3 n = normalize(texelFetch(gNormal, p, 0).xyz + vec3(0.0, 1e-6, 0.0));
    float t = surface.w;
    float alpha = pjvBsdfAlpha(material.x);
    // The specular blur (filmPreset.y; the panel's): the lobe's footprint scaled, and its cap with it -- 0 no
    // sharing (each texel's own ray), 1 the lobe's own spread, more a softer reflection than the surface has.
    // In world units on the surface: the lobe spreads a reflection length x alpha across it.
    float texelWorld = max(t * filmSettings.w, 1e-6);
    float worldRadius = min(texelFetch(reflectHit, p, 0).x * alpha * filmPreset.y,
                            FILM_REFLECT_RADIUS * max(filmPreset.y, 1.0) * texelWorld);
    float radius = worldRadius / texelWorld;   // texels' widths, for the test below
    float plane = 0.004 * t + 20.0 * filmSettings.y + 2.0 * t * filmSettings.w;

    float wc = 1.0 / (1.0 + filmLum(centre.rgb));
    vec3 sum = centre.rgb * wc;
    float total = wc;
    if (radius >= 1.0) {
        // Turned per pixel and per frame, so no tap pattern shows (a fixed one stamped visible copies of the
        // reflection: blocks); the image's own resolve smooths the turning, as it does the sun's penumbra.
        float turn = 6.2831853 * fract(pjvInterleavedGradientNoise(vec2(p) + vec2(5.0, 11.0)) + frameCount.x * 0.618034);
        vec3 T, B;
        filmBasis(n, T, B);   // taps on the surface's plane (filmSurfaceTap): the lobe's blur lies on the surface
        for (int i = 0; i < FILM_REFLECT_TAPS; i++) {
            // Vogel's disc: even coverage for any count, the golden angle apart; Gaussian weights.
            float u = (float(i) + 0.5) / float(FILM_REFLECT_TAPS);
            float a = float(i) * 2.3999632 + turn;
            ivec2 q;
            if (!filmSurfaceTap(x, T, B, vec2(cos(a), sin(a)) * sqrt(u), worldRadius, q)) continue;
            vec4 qs = texelFetch(gPos, q, 0);
            vec4 qc = texelFetch(reflection, q, 0);
            if (qs.w < 0.0 || qc.a <= 0.0) continue;
            vec3 qn = texelFetch(gNormal, q, 0).xyz;
            if (dot(qn, n) < 0.9 || abs(dot(qs.xyz - x, n)) > plane) continue;
            if (abs(filmUnpackMaterial(texelFetch(gDirect, q, 0).a).x - material.x) > 0.1) continue;
            float w = exp(-2.0 * u) / (1.0 + filmLum(qc.rgb));
            sum += qc.rgb * w;
            total += w;
        }
    }
    pjv_FragColor = vec4(sum / total, centre.a);
}
