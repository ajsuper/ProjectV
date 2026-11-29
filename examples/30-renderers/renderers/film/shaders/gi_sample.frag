$input v_color0
$input v_texcoord0

// gi_sample.frag -- pass 2b, render resolution: ReSTIR GI's new candidate and temporal reuse (gi_reservoir.sc,
// plan D10).
//
// The candidate: gi_candidate traced it, at a quarter of this resolution, for one texel of each 2x2 block a
// frame (each in turn); the texel whose turn it is takes it in. No ray is traced here.
//
// Then the reservoir this texel had last frame, found through the motion vectors and kept only if it was
// formed on this surface (its visible point on this plane), its M held to filmRestir.z (4 while the sun moves:
// its L is the old sun's; none after a jump or a restart). Its light is reused as it is, judged by this
// texel's cosine. filmRestir.x off: no temporal reuse.
//
// Inputs: 0-3 the temporal reservoirs (last frame: this pass's own framebuffer), 4 gPos, 5 gNormal, 6 gMotion,
// 7 cand0, 8 cand1, 9 cand2 (gi_candidate).
// Outputs: the temporal reservoirs (gi_reservoir.sc's layout), for gi_spatial and the next frame.

#include <bgfx_shader.sh>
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
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    GiReservoir r = giEmpty();
    if (surface.w < 0.0) {
        giWrite(r, surface.xyz, vec3(0.0, 1.0, 0.0), false);
        return;
    }
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    vec3 P = surface.xyz;
    float t = surface.w;
    uint state = pjvHashSeed(uvec3(uvec2(p), uint(mod(frameCount.x, 16777216.0))));
    bool restart = filmJitter.w > 0.5 || frameCount.z > 1.5;

    // This frame's candidate, where it is this texel's turn (gi_candidate: one texel of each 2x2 block a frame).
    int turn = int(mod(frameCount.x, 4.0));
    ivec2 offset = turn == 0 ? ivec2(0, 0) : turn == 1 ? ivec2(1, 1) : turn == 2 ? ivec2(1, 0) : ivec2(0, 1);
    if ((p.x & 1) == offset.x && (p.y & 1) == offset.y) {
        ivec2 g = p / 2;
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
    }

    // Last frame's reservoir on this surface.
    if (filmRestir.x > 0.5 && !restart) {
        vec2 res = passTargetRes.xy;
        vec2 motion = texelFetch(gMotion, p, 0).xy;
        ivec2 q = ivec2(floor(((vec2(p) + 0.5) / res + motion) * res));
        if (q.x >= 0 && q.y >= 0 && q.x < int(res.x) && q.y < int(res.y)) {
            vec4 formed = texelFetch(res3, q, 0);
            if (formed.w >= 0.0 && filmSameSurface(formed.xyz, filmUnpackDir(formed.w), P, N, t)) {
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
