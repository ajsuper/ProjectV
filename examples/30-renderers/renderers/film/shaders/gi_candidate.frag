layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[4];

// gi_candidate.frag -- pass 2, the lighting grid (a quarter of the render resolution each way; film_common.sc's
// filmGiTexel): ReSTIR GI's new candidate (plan D10), one a lighting texel a frame, for this frame's visible
// point of its 2x2 block of render texels.
//
// A pass of its own, at this size: inside gi_sample, the tracing code made the GPU run the whole pass with
// few pixels in flight, and the pass cost nearly as much whether a quarter or a sixteenth of its texels traced
// (2.8 and 1.5 ms at 2560x1440 against 0.14 with none). Here only the texels that trace run.
//
// The candidate: one cosine-weighted ray about the face's normal, at most filmSky.x and coarse past
// FILM_SKY_LOD voxels. A miss brings the sky's radiance in that direction times the far visibility there (the
// probes, sky_probe.sc). A hit brings back its emission and the ground bounce -- its albedo under the sun
// through a shadow ray from the hit. One bounce, never more. filmSky.w off: no ray, the open sky.
//
// Inputs: 0 gPos, 1 gNormal, 2 probeSH, 3 probePos. Outputs: cand0 (xs, the bounce's share), cand1 (L; a 1 a
// candidate, 0 none: the sky), cand2 (ns: zero for the sky).

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include <pjv_random.sc>      // pjvHashSeed, pjvRandomUnit
#include "film_trace.sc"
#include "gi_reservoir.sc"

SAMPLER2D(gPos, 0);
SAMPLER2D(gNormal, 1);
SAMPLER2D(probeSH, 2);
SAMPLER2D(probePos, 3);
#include "sky_probe.sc"

uniform vec4 filmLights;   // x the emitter list's count: its emitters are the DI's, not the sky rays'

void main() {
    ivec2 g = ivec2(gl_FragCoord.xy);
    ivec2 p = filmGiTexel(g, ivec2(textureSize(gPos, 0)));
    vec4 surface = texelFetch(gPos, p, 0);
    if (surface.w < 0.0) {
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[1] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[2] = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    vec3 P = surface.xyz;
    float t = surface.w;
    uint state = pjvHashSeed(uvec3(uvec2(p), uint(mod(frameCount.x, 16777216.0))));
    float u1 = pjvRandomUnit(state);
    float u2 = pjvRandomUnit(state);
    float rr = sqrt(u1);
    float phi = 2.0 * FILM_PI * u2;
    vec3 T, B;
    filmBasis(N, T, B);
    vec3 dir = normalize(T * (rr * cos(phi)) + B * (rr * sin(phi)) + N * sqrt(max(1.0 - u1, 0.0)));
    vec3 origin = P + N * filmSettings.y;

    GiReservoir c = giEmpty();
    c.xs = origin + dir * 1.0e4;
    c.L = pathSky(dir);
    if (filmSky.w > 0.5) {
        // Two rays through one call site: the hemisphere's, then (on a hit) the sun's from the hit.
        vec3 rayOrigin = origin;
        vec3 rayDir = dir;
        int kind = FILM_KIND_SKY;
        float reach = filmSky.x;
        vec3 albedo = vec3(0.0, 0.0, 0.0);
        vec3 sunLight = vec3(0.0, 0.0, 0.0);
        int rays = min(int(filmSettings.x), 2);
        for (int i = 0; i < rays; i++) {
            FilmHit hit = filmTrace(rayOrigin, rayDir, kind, reach);
            if (kind == FILM_KIND_SKY) {
                if (!hit.hit) {
                    c.L *= filmFarVisibility(p, P, N, t, dir);
                    break;
                }
                vec3 n = dot(hit.normal, hit.normal) > 0.5 ? normalize(hit.normal) : -dir;
                c.xs = origin + dir * hit.t;
                c.ns = n;
                c.L = filmLights.x > 0.5 ? vec3(0.0, 0.0, 0.0) : hit.emission;   // the DI carries emitters
                albedo = hit.albedo;
                float facing = dot(n, normalize(SUN_DIR));
                if (facing <= 0.0 || filmSky.z <= 0.0) break;
                sunLight = SUN_COLOR * facing;
                rayOrigin = c.xs + n * filmSettings.y;
                rayDir = normalize(SUN_DIR);
                kind = FILM_KIND_SHADOW_INDIRECT;
                reach = 1.0e30;
            } else {
                if (!hit.hit) {
                    vec3 bounced = albedo * (1.0 / FILM_PI) * sunLight * filmSky.z;
                    c.L += bounced;
                    c.share = filmLum(c.L) > 1e-6 ? filmLum(bounced) / filmLum(c.L) : 0.0;
                }
            }
        }
    }
    pjv_FragData[0] = vec4(c.xs, c.share);
    pjv_FragData[1] = vec4(c.L, 1.0);
    pjv_FragData[2] = vec4(c.ns, 0.0);
}
