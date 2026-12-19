layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[4];

// gi_spatial.frag -- pass 2d, the lighting grid: the neighbours' samples reused (ReSTIR GI's spatial reuse;
// gi_reservoir.sc, plan D10), resolved to the sky's light for gi_upsample. Each texel's visible point this frame,
// and its neighbours', are what gi_sample formed their reservoirs at (res3).
//
// filmRestir.y neighbours, drawn in a disc of filmRestir.w lighting texels, each kept only on this surface (its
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
// The emitters' light joins here too (ReSTIR DI; plan D13): di_sample's reservoir and those of the same
// neighbours, each judged from here by its light's unshadowed contribution (the light is where it is: no
// Jacobian), then ONE SHADOW RAY to the light chosen. Its estimate is kept apart from the sky's (diRawGi): an
// emitter can move, and the sky's long history would drag its light along (di_accumulate keeps a short one). The chosen reservoir, its W 0 if the ray was blocked, is
// next frame's temporal history (di_sample).
//
// Inputs: 0-3 the temporal reservoirs (gi_sample, this frame), 4 diRes (di_sample), 5 emitters.
// Outputs: skyRawGi, diFinal (the light, W, M), diFinalPos (this point, its normal packed), diRawGi (the
// emitters' estimate).

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include <pjv_random.sc>      // pjvHashSeed, pjvRandomUnit
#include "film_trace.sc"
#include "gi_reservoir.sc"

SAMPLER2D(res0, 0);
SAMPLER2D(res1, 1);
SAMPLER2D(res2, 2);
SAMPLER2D(res3, 3);
SAMPLER2D(diRes, 4);
SAMPLER2D(emitters, 5);
#include "di_light.sc"

uniform vec4 filmRestir;   // x temporal reuse on, y spatial neighbours (0: none), z M's cap, w the spatial radius (texels)

#define GI_MAX_NEIGHBOURS 8
#define GI_MAX_JACOBIAN 10.0

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 formed = texelFetch(res3, p, 0);
    if (formed.w < 0.0) {
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[1] = vec4(-1.0, 0.0, 0.0, 0.0);
        pjv_FragData[2] = vec4(formed.xyz, -1.0);
        pjv_FragData[3] = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    vec3 N = filmUnpackDir(formed.w);
    vec3 P = formed.xyz;
    float t = length(P - pjvViewPosition());
    uint state = pjvHashSeed(uvec3(uvec2(p), uint(mod(frameCount.x, 16777216.0)) + 7919u));
    ivec2 last = ivec2(passTargetRes.xy) - ivec2(1, 1);

    GiReservoir own = giUnpack(texelFetch(res0, p, 0), texelFetch(res1, p, 0), texelFetch(res2, p, 0));
    GiReservoir r = giEmpty();
    giUpdate(r, own, giTarget(own, P, N) * own.W * own.M, own.M, pjvRandomUnit(state));
    bool borrowed = false;

    // The emitters' reservoir: this texel's own first.
    vec4 diOwn = texelFetch(diRes, p, 0);
    float diLight = -1.0;
    float diTarget = 0.0;
    float diSum = 0.0;
    float diM = 0.0;
    bool di = filmLights.x > 0.5;
    if (di && diOwn.x >= 0.0) {
        float target = filmLightTargetAt(filmLightAt(int(diOwn.x)), P, N);
        diSum = target * diOwn.y * diOwn.z;
        diM = diOwn.z;
        if (diSum > 0.0) { diLight = diOwn.x; diTarget = target; }
    } else if (di) {
        diM = diOwn.z;
    }

    int count = int(min(filmRestir.y, float(GI_MAX_NEIGHBOURS)));
    for (int k = 0; k < GI_MAX_NEIGHBOURS; k++) {
        if (k >= count) break;
        float a = 2.0 * FILM_PI * pjvRandomUnit(state);
        float d = filmRestir.w * sqrt(pjvRandomUnit(state));
        ivec2 q = clamp(p + ivec2(round(vec2(cos(a), sin(a)) * d)), ivec2(0, 0), last);
        if (q.x == p.x && q.y == p.y) continue;
        vec4 sq = texelFetch(res3, q, 0);
        if (sq.w < 0.0) continue;
        vec3 nq = filmUnpackDir(sq.w);
        if (dot(nq, N) < 0.9 || !filmSameSurfaceGi(sq.xyz, nq, P, N, t)) continue;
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

    // The emitters: the same neighbours' choices, judged from here (a second pass over them, so the sky's loop
    // keeps its registers).
    if (di) {
        uint diState = pjvHashSeed(uvec3(uvec2(p), uint(mod(frameCount.x, 16777216.0)) + 7919u));
        for (int k = 0; k < GI_MAX_NEIGHBOURS; k++) {
            if (k >= count) break;
            float a = 2.0 * FILM_PI * pjvRandomUnit(diState);
            float d = filmRestir.w * sqrt(pjvRandomUnit(diState));
            ivec2 q = clamp(p + ivec2(round(vec2(cos(a), sin(a)) * d)), ivec2(0, 0), last);
            if (q.x == p.x && q.y == p.y) continue;
            vec4 sq = texelFetch(res3, q, 0);
            if (sq.w < 0.0) continue;
            vec3 nq = filmUnpackDir(sq.w);
            if (dot(nq, N) < 0.9 || !filmSameSurfaceGi(sq.xyz, nq, P, N, t)) continue;
            vec4 h = texelFetch(diRes, q, 0);
            if (h.x < 0.0 || h.y <= 0.0) continue;
            float target = filmLightTargetAt(filmLightAt(int(h.x)), P, N);
            float w = target * h.y * h.z;
            diSum += w;
            diM += h.z;
            if (w > 0.0 && pjvRandomUnit(state) * diSum < w) { diLight = h.x; diTarget = target; }
        }
    }
    float diW = diLight >= 0.0 && diTarget > 0.0 ? diSum / (diM * diTarget) : 0.0;

    // The rays, through one call site: a borrowed sky sample's visibility, then the emitter's shadow.
    vec3 origin = P + N * filmSettings.y;
    bool skyRay = borrowed && r.W > 0.0 && filmSky.w > 0.5;
    bool lightRay = diW > 0.0;
    FilmLight light;
    vec3 lightTarget = P;
    if (lightRay) {
        light = filmLightAt(int(diLight));
        lightTarget = filmLightTarget(light, P);
    }
    int rays = min(int(filmSettings.x), 2);
    for (int i = 0; i < rays; i++) {
        bool forSky = i == 0;
        if (forSky ? !skyRay : !lightRay) continue;
        vec3 toSample = (forSky ? r.xs : lightTarget) - origin;
        float dist = length(toSample);
        vec3 dir = toSample / max(dist, 1e-6);
        float reach = forSky ? (giIsSky(r) ? filmSky.x : max(dist - 4.0 * filmSettings.y, 0.0))
                             : max(dist - FILM_LIGHT_MARGIN * light.edge, 0.0);
        FilmHit hit = filmTrace(origin, dir, forSky ? FILM_KIND_SHADOW_INDIRECT : FILM_KIND_LIGHT, reach);
        if (hit.hit && hit.t < reach) {
            if (forSky) r.W = 0.0;
            else diW = 0.0;
        }
    }

    vec3 d = normalize(r.xs - P);
    vec3 estimate = r.L * (max(dot(N, d), 0.0) / FILM_PI) * r.W;
    vec3 emitted = diW > 0.0 ? filmLightContribution(light, P, N) * diW : vec3(0.0, 0.0, 0.0);
    pjv_FragData[0] = vec4(estimate, r.share);
    pjv_FragData[3] = vec4(emitted, 1.0);
    pjv_FragData[1] = vec4(diLight, diW, diM, 0.0);
    pjv_FragData[2] = vec4(P, filmPackDir(N));
}
