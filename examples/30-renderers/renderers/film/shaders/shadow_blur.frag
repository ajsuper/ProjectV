layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// shadow_blur.frag -- render resolution, after shadow_soft.frag: the penumbra's visibility averaged over
// FILM_SHADOW_BLUR of its own half-width (at most FILM_SHADOW_BLUR_MAX texels), on this surface only
// (plane and face normal, as shadow_soft's own taps), with a tent's weights; its taps on the surface's own
// plane (filmSurfaceTap), round on the ground rather than on the screen. shadow_soft averages 32 binary
// visibilities on a disc that turns per pixel and per frame, so each texel's answer is off by a few
// percent in its own direction: speckle, which the resolve smoothed only while the light held still. This
// takes it out within the frame, so the direct light needs no history -- and keeps none, so it never lags
// the sun. Texels with no penumbra (a hard edge, a shadow's interior, open light) pass through; a penumbra's
// taps still read them (their visibility is exact).
//
// Inputs: 0 sunRaw (rgb the unshadowed sun light, a the visibility), 1 sunPenumbra (r the half-width,
// render texels); 2 gPos, 3 gNormal (resources).
// Output: sunLight -- rgb the sun's light leaving the surface (unshadowed x visibility), a 0.

#include <pjv_compat.glsl>
#include <pjv_random.sc>     // pjvInterleavedGradientNoise
#include "film_common.sc"

SAMPLER2D(sunRaw, 0);
SAMPLER2D(sunPenumbra, 1);
SAMPLER2D(gPos, 2);
SAMPLER2D(gNormal, 3);

#define FILM_SHADOW_BLUR      0.6    // of the penumbra's half-width
#define FILM_SHADOW_BLUR_MAX  24.0   // render texels; as shadow_soft's cap, it must rarely bind (near the camera)
#define FILM_SHADOW_BLUR_TAPS 16

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 centre = texelFetch(sunRaw, p, 0);
    float penumbra = texelFetch(sunPenumbra, p, 0).x;
    float radius = min(penumbra * FILM_SHADOW_BLUR, FILM_SHADOW_BLUR_MAX);
    if (radius < 1.0) { pjv_FragColor = vec4(centre.rgb * centre.a, 0.0); return; }
    vec4 surface = texelFetch(gPos, p, 0);
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz + vec3(0.0, 1e-6, 0.0));
    float texel = max(filmSettings.w * surface.w, 1.0e-4);
    float plane = filmSettings.y * 20.0 * 1.5 + texel;
    ivec2 last = ivec2(passTargetRes.xy) - ivec2(1, 1);
    float turn = 6.2831853 * fract(pjvInterleavedGradientNoise(vec2(p) + vec2(17.0, 31.0)) + frameCount.x * 0.618034);
    vec3 T, B;
    filmBasis(N, T, B);   // taps on the surface's plane (filmSurfaceTap)

    float sum = centre.a;
    float weight = 1.0;
    for (int i = 0; i < FILM_SHADOW_BLUR_TAPS; i++) {
        float u = (float(i) + 0.5) / float(FILM_SHADOW_BLUR_TAPS);
        float a = float(i) * 2.39996323 + turn;
        ivec2 q;
        if (!filmSurfaceTap(P, T, B, vec2(cos(a), sin(a)) * sqrt(u), radius * texel, q)) continue;
        vec4 qs = texelFetch(gPos, q, 0);
        if (qs.w < 0.0 || abs(dot(qs.xyz - P, N)) > plane || dot(texelFetch(gNormal, q, 0).xyz, N) < 0.9) continue;
        float w = 1.0 - 0.75 * sqrt(u);   // a tent: the near taps count most
        sum += texelFetch(sunRaw, q, 0).a * w;
        weight += w;
    }
    pjv_FragColor = vec4(centre.rgb * (sum / weight), 0.0);
}
