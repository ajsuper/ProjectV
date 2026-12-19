layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[4];

// gi_sample.frag -- pass 2b, the lighting grid: ReSTIR GI's new candidate and temporal reuse (gi_reservoir.sc,
// plan D10), for this frame's visible point of the texel's 2x2 block of render texels (filmGiTexel).
//
// The candidate: gi_candidate traced it for this same texel and point. No ray is traced here.
//
// Then the reservoir this texel had last frame, found through the motion vectors and kept only if it was
// formed on this surface (its visible point on this plane, as a lighting texel tells), its M held to filmRestir.z (4 while the sun moves:
// its L is the old sun's; none after a jump or a restart). Its light is reused as it is, judged by this
// texel's cosine. filmRestir.x off: no temporal reuse.
//
// Inputs: 0-3 the temporal reservoirs (last frame: this pass's own framebuffer), 4 gPos, 5 gNormal, 6 gMotion,
// 7 cand0, 8 cand1, 9 cand2 (gi_candidate).
// Outputs: the temporal reservoirs (gi_reservoir.sc's layout), for gi_spatial and the next frame.

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include <pjv_random.sc>      // pjvHashSeed, pjvRandomUnit
#include "film_common.sc"
#include "gi_reservoir.sc"

SAMPLER2D(res0, 0);
SAMPLER2D(res1, 1);
SAMPLER2D(res2, 2);
SAMPLER2D(res3, 3);
SAMPLER2D(gPos, 4);
SAMPLER2D(gNormal, 5);
SAMPLER2D(gMotion, 6);
SAMPLER2D(cand0, 7);
SAMPLER2D(cand1, 8);
SAMPLER2D(cand2, 9);

uniform vec4 filmRestir;   // x temporal reuse on, y spatial neighbours (0: none), z M's cap, w the spatial radius (texels)

void main() {
    ivec2 g = ivec2(gl_FragCoord.xy);
    ivec2 renderSize = ivec2(textureSize(gPos, 0));
    ivec2 p = filmGiTexel(g, renderSize);
    vec4 surface = texelFetch(gPos, p, 0);
    GiReservoir r = giEmpty();
    if (surface.w < 0.0) {
        giWrite(r, surface.xyz, vec3(0.0, 1.0, 0.0), false);
        return;
    }
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    vec3 P = surface.xyz;
    float t = surface.w;
    uint state = pjvHashSeed(uvec3(uvec2(g), uint(mod(frameCount.x, 16777216.0))));
    bool restart = filmJitter.w > 0.5 || frameCount.z > 1.5;

    // This frame's candidate (gi_candidate, the same texel).
    vec4 c1 = texelFetch(cand1, g, 0);
    if (c1.a > 0.5) {
        GiReservoir c = giEmpty();
        vec4 c0 = texelFetch(cand0, g, 0);
        c.xs = c0.xyz;
        c.share = c0.w;
        c.L = c1.rgb;
        c.ns = texelFetch(cand2, g, 0).xyz;
        // Drawn cosine-weighted (pdf cos / pi), judged by luminance x cos: the weight is pi x luminance.
        bool took = giUpdate(r, c, FILM_PI * filmLum(c.L), 1.0, pjvRandomUnit(state));
    }

    // Last frame's reservoir on this surface.
    if (filmRestir.x > 0.5 && !restart) {
        vec2 res = passTargetRes.xy;   // the lighting grid's
        vec2 motion = texelFetch(gMotion, p, 0).xy;
        // The texel the motion lands on, or the nearest of its 3x3 on this surface: a lighting texel's point is
        // one of four render texels and moves with the camera, so through foliage the one texel was often
        // another voxel, and the history was dropped.
        ivec2 centre = ivec2(floor(((vec2(p) + 0.5) / vec2(renderSize) + motion) * res));
        ivec2 q = ivec2(-1, -1);
        float best = 1e30;
        for (int k = 0; k < 9; k++) {
            ivec2 o = centre + ivec2(k % 3 - 1, k / 3 - 1);
            if (o.x < 0 || o.y < 0 || o.x >= int(res.x) || o.y >= int(res.y)) continue;
            vec4 formed = texelFetch(res3, o, 0);
            if (formed.w < 0.0 || !filmSameSurfaceGi(formed.xyz, filmUnpackDir(formed.w), P, N, t)) continue;
            float d = distance(formed.xyz, P) * (k == 4 ? 0.5 : 1.0);
            if (d < best) { best = d; q = o; }
        }
        if (q.x >= 0) {
            {
                GiReservoir h = giUnpack(texelFetch(res0, q, 0), texelFetch(res1, q, 0), texelFetch(res2, q, 0));
                float cap = frameCount.z > 0.5 ? min(filmRestir.z, 4.0) : filmRestir.z;
                float m = min(h.M, cap);
                bool kept = giUpdate(r, h, giTarget(h, P, N) * h.W * m, m, pjvRandomUnit(state));
            }
        }
    }
    giFinalize(r, P, N);
    giWrite(r, P, N, true);
}
