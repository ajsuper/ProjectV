layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[2];

// gi_upsample.frag -- pass 2e, render resolution: the sky's and the emitters' light from the lighting grid
// (gi_spatial's, a quarter of the render resolution each way) back to each render texel, for sky_accumulate.
//
// Edge-aware: the 3x3 lighting texels round this one, each counted where the point it shaded this frame (res3)
// lies on this texel's surface -- its normal near, its point on this plane -- weighted by how near it is, in
// lighting texels' widths at this distance. A texel no neighbour matches (a thin edge, a sliver) takes their
// plain average rather than nothing. Over four frames each lighting texel shades every render texel of its
// block (filmGiTexel), and sky_accumulate averages the frames: the detail comes back where it holds still.
//
// The emitters' light (diRawGi) is brought up the same way, apart (di_accumulate).
//
// Inputs: 0 skyRawGi (rgb the light, a the bounce's share), 1 res3 (the lighting texels' points), 2 gPos,
// 3 gNormal, 4 diRawGi. Outputs: skyRaw, diRaw.

#include <pjv_compat.glsl>
#include "film_common.sc"

SAMPLER2D(skyRawGi, 0);
SAMPLER2D(res3, 1);
SAMPLER2D(gPos, 2);
SAMPLER2D(gNormal, 3);
SAMPLER2D(diRawGi, 4);

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    if (surface.w < 0.0) {
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[1] = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    float t = surface.w;
    float width = 2.0 * t * filmSettings.w;   // a lighting texel's width here, world units
    ivec2 size = ivec2(textureSize(skyRawGi, 0));
    ivec2 g0 = p / 2;

    vec4 sum = vec4(0.0, 0.0, 0.0, 0.0);
    vec3 diSum = vec3(0.0, 0.0, 0.0);
    vec3 diAny = vec3(0.0, 0.0, 0.0);
    float total = 0.0;
    vec4 anySum = vec4(0.0, 0.0, 0.0, 0.0);
    float anyTotal = 0.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            ivec2 g = clamp(g0 + ivec2(x, y), ivec2(0, 0), size - ivec2(1, 1));
            vec4 formed = texelFetch(res3, g, 0);
            if (formed.w < 0.0) continue;
            vec4 light = texelFetch(skyRawGi, g, 0);
            vec3 emitted = texelFetch(diRawGi, g, 0).rgb;
            vec3 d = formed.xyz - P;
            float w = 1.0 / (1.0 + dot(d, d) / max(width * width, 1e-12));
            anySum += light * w;
            diAny += emitted * w;
            anyTotal += w;
            vec3 n = filmUnpackDir(formed.w);
            if (dot(n, N) < 0.9 || !filmSameSurfaceGi(formed.xyz, n, P, N, t)) continue;
            sum += light * w;
            diSum += emitted * w;
            total += w;
        }
    if (total > 1e-6) {
        pjv_FragData[0] = sum / total;
        pjv_FragData[1] = vec4(diSum / total, 1.0);
    } else if (anyTotal > 1e-6) {
        pjv_FragData[0] = anySum / anyTotal;
        pjv_FragData[1] = vec4(diAny / anyTotal, 1.0);
    } else {
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[1] = vec4(0.0, 0.0, 0.0, 0.0);
    }
}
