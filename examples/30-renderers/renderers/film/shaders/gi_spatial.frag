$input v_color0
$input v_texcoord0

// gi_spatial.frag -- pass 2b, render resolution: the neighbours' samples reused (ReSTIR GI's spatial reuse;
// gi_reservoir.sc, plan D10), resolved to the sky's light for sky_accumulate.
//
// filmRestir.y neighbours, drawn in a disc of filmRestir.w texels, each kept only on this surface (its
// normal within 25 degrees, its point on this plane). A neighbour's sample is judged from here: a hit is
// reconnected to this visible point, its weight times the Jacobian of that change -- the cosine at the hit
// towards here over towards the neighbour, times the squared distances the other way round (held to 10) --
// and a sky direction is the same direction, Jacobian 1.
//
// The sample chosen, if it is a neighbour's, is then tested by ONE VISIBILITY RAY from here: to the hit (short
// of it), or along the sky's direction as far as the sky rays look. Blocked, it brings nothing. That is what
// keeps a neighbour's light from passing through a wall into a room -- the price of borrowing it.
//
// Output (skyRaw, as F1's sky_trace wrote it): rgb the estimate of the sky's light over the hemisphere, the
// integral of L cos / pi (the composite multiplies it by the albedo); a the bounce's share of it.
//
// Inputs: 0-3 the temporal reservoirs (gi_sample, this frame), 4 gPos, 5 gNormal.

#include <bgfx_shader.sh>
#include <pjv_camera.sc>
#include <pjv_random.sc>      // pjvHashSeed, pjvRandomUnit
#include "film_trace.sc"
#include "gi_reservoir.sc"

SAMPLER2D(res0, 0);
SAMPLER2D(res1, 1);
SAMPLER2D(res2, 2);
SAMPLER2D(res3, 3);
SAMPLER2D(gPos, 4);
SAMPLER2D(gNormal, 5);

uniform vec4 filmRestir;   // x temporal reuse on, y spatial neighbours (0: none), z M's cap, w the spatial radius (texels)

#define GI_MAX_NEIGHBOURS 8
#define GI_MAX_JACOBIAN 10.0

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    if (surface.w < 0.0) {
        gl_FragColor = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    vec3 P = surface.xyz;
    float t = surface.w;
    uint state = pjvHashSeed(uvec3(uvec2(p), uint(mod(frameCount.x, 16777216.0)) + 7919u));
    ivec2 last = ivec2(passTargetRes.xy) - ivec2(1, 1);

    GiReservoir own = giUnpack(texelFetch(res0, p, 0), texelFetch(res1, p, 0), texelFetch(res2, p, 0));
    GiReservoir r = giEmpty();
    giUpdate(r, own, giTarget(own, P, N) * own.W * own.M, own.M, pjvRandomUnit(state));
    bool borrowed = false;

    int count = int(min(filmRestir.y, float(GI_MAX_NEIGHBOURS)));
    for (int k = 0; k < GI_MAX_NEIGHBOURS; k++) {
        if (k >= count) break;
        float a = 2.0 * FILM_PI * pjvRandomUnit(state);
        float d = filmRestir.w * sqrt(pjvRandomUnit(state));
        ivec2 q = clamp(p + ivec2(round(vec2(cos(a), sin(a)) * d)), ivec2(0, 0), last);
        if (q.x == p.x && q.y == p.y) continue;
        vec4 sq = texelFetch(gPos, q, 0);
        if (sq.w < 0.0) continue;
        vec3 nq = normalize(texelFetch(gNormal, q, 0).xyz);
        if (dot(nq, N) < 0.9 || !filmSameSurface(sq.xyz, nq, P, N, t)) continue;
        GiReservoir h = giUnpack(texelFetch(res0, q, 0), texelFetch(res1, q, 0), texelFetch(res2, q, 0));
        if (h.M <= 0.0 || h.W <= 0.0) continue;
        float jacobian = 1.0;
        if (!giIsSky(h)) {
            vec3 toHere = P - h.xs;
            vec3 toThere = sq.xyz - h.xs;
            float dHere = dot(toHere, toHere);
            float dThere = dot(toThere, toThere);
            float cosHere = abs(dot(h.ns, toHere)) / sqrt(max(dHere, 1e-12));
            float cosThere = abs(dot(h.ns, toThere)) / sqrt(max(dThere, 1e-12));
            jacobian = cosThere > 1e-4 ? min((cosHere / cosThere) * (dThere / max(dHere, 1e-12)), GI_MAX_JACOBIAN) : 0.0;
            // A hit behind this visible point's own face cannot light it.
            if (dot(h.ns, toHere) <= 0.0) jacobian = 0.0;
        }
        if (giUpdate(r, h, giTarget(h, P, N) * h.W * h.M * jacobian, h.M, pjvRandomUnit(state))) borrowed = true;
    }
    giFinalize(r, P, N);

    // A borrowed sample must be visible from here: one ray, through one call site.
    if (borrowed && r.W > 0.0 && filmSky.w > 0.5) {
        vec3 origin = P + N * filmSettings.y;
        vec3 toSample = r.xs - origin;
        float dist = length(toSample);
        vec3 dir = toSample / max(dist, 1e-6);
        float reach = giIsSky(r) ? filmSky.x : max(dist - 4.0 * filmSettings.y, 0.0);
        int rays = min(int(filmSettings.x), 1);
        for (int i = 0; i < rays; i++) {
            FilmHit hit = filmTrace(origin, dir, FILM_KIND_SHADOW_INDIRECT, reach);
            if (hit.hit && hit.t < reach) r.W = 0.0;
        }
    }

    vec3 d = normalize(r.xs - P);
    vec3 estimate = r.L * (max(dot(N, d), 0.0) / FILM_PI) * r.W;
    gl_FragColor = vec4(estimate, r.share);
}
