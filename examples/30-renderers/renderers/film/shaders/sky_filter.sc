// sky_filter.sc -- the sky light's four blurs (sky_filter1..4): an a-trous step of a 5x5 B3 spline at stride
// FILM_SKY_STEP (1, 2, 4, 8: a reach of 30 render texels in all), stopped at edges -- another face's normal,
// another plane, another distance -- so the light does not bleed from a lit wall onto the floor in front of
// it. A young history (sky_accumulate's length under 16: just uncovered, or after a restart) is blurred more:
// its centre counts a tenth as much, the widest level (stride 8) reaches up to twice as far, and the wide levels
// (FILM_SKY_STEP 4 and up) apply in full; on a settled one they
// apply FILM_SKY_WIDE_SETTLED of the way, so the shading keeps some of its detail. sky_filter1's output is
// also the next frame's history (sky_accumulate).
//
// Levels 1 to 3 (FILM_SKY_WITH_DI) filter the emitters' light too, in the same pass: the same taps and edge tests,
// each light with its own history's weights -- what three passes of their own did, for one set of G-buffer
// reads. Level 4 (stride 8, which widens with the sky's history) is the sky's alone.
//
// Inputs: 0 the light (rgb, a its history length; sky_filter2 reads sky_filter1's), 1 gPos, 2 gNormal; with the
// emitters, 3 theirs (rgb, a its history length). Outputs: the light, a its history length handed on; with the
// emitters, theirs.

#include <pjv_compat.glsl>
#include "film_common.sc"

SAMPLER2D(skyIn, 0);
SAMPLER2D(gPos, 1);
SAMPLER2D(gNormal, 2);
#ifdef FILM_SKY_WITH_DI
SAMPLER2D(diIn, 3);
#endif

#define FILM_SKY_WIDE_SETTLED 0.6

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    vec4 centre = texelFetch(skyIn, p, 0);
    if (surface.w < 0.0) {
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
#ifdef FILM_SKY_WITH_DI
        pjv_FragData[1] = vec4(0.0, 0.0, 0.0, 0.0);
#endif
        return;
    }
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    float t = surface.w;
    float texel = t * filmSettings.w;
    float young = clamp(1.0 - centre.a / 16.0, 0.0, 1.0);
    // The widest level reaches further on a young history: up to twice its stride.
    int step = FILM_SKY_STEP >= 8 ? int(round(float(FILM_SKY_STEP) * (1.0 + young))) : FILM_SKY_STEP;
    float plane = 0.004 * t + 4.0 * filmSettings.y + 2.0 * texel * float(step);
    ivec2 last = ivec2(passTargetRes.xy) - ivec2(1, 1);

    vec3 sum = vec3(0.0, 0.0, 0.0);
    float total = 0.0;
#ifdef FILM_SKY_WITH_DI
    vec4 diCentre = texelFetch(diIn, p, 0);
    float diYoung = clamp(1.0 - diCentre.a / 16.0, 0.0, 1.0);
    vec3 diSum = vec3(0.0, 0.0, 0.0);
    float diTotal = 0.0;
#endif
    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++) {
            ivec2 q = clamp(p + ivec2(x, y) * step, ivec2(0, 0), last);
            vec4 s = texelFetch(gPos, q, 0);
            if (s.w < 0.0) continue;
            vec3 n = texelFetch(gNormal, q, 0).xyz;
            if (dot(n, N) < 0.9 || abs(dot(s.xyz - P, N)) > plane) continue;
            float spline = (x == 0 ? 0.375 : abs(x) == 1 ? 0.25 : 0.0625) * (y == 0 ? 0.375 : abs(y) == 1 ? 0.25 : 0.0625);
            vec4 v = texelFetch(skyIn, q, 0);
            if (v.a > 0.0) {   // no history yet (a fresh texel on its off frame): nothing to give
                float k = spline;
                if (x == 0 && y == 0) k *= mix(1.0, 0.1, young);
                sum += v.rgb * k;
                total += k;
            }
#ifdef FILM_SKY_WITH_DI
            vec4 dv = texelFetch(diIn, q, 0);
            if (dv.a > 0.0) {
                float k = spline;
                if (x == 0 && y == 0) k *= mix(1.0, 0.1, diYoung);
                diSum += dv.rgb * k;
                diTotal += k;
            }
#endif
        }
    vec3 filtered = total > 1e-6 ? sum / total : centre.rgb;
    float strength = FILM_SKY_STEP >= 4 ? mix(FILM_SKY_WIDE_SETTLED, 1.0, young) : 1.0;
    pjv_FragData[0] = vec4(mix(centre.rgb, filtered, strength), centre.a);
#ifdef FILM_SKY_WITH_DI
    vec3 diFiltered = diTotal > 1e-6 ? diSum / diTotal : diCentre.rgb;
    float diStrength = FILM_SKY_STEP >= 4 ? mix(FILM_SKY_WIDE_SETTLED, 1.0, diYoung) : 1.0;
    pjv_FragData[1] = vec4(mix(diCentre.rgb, diFiltered, diStrength), diCentre.a);
#endif
}
