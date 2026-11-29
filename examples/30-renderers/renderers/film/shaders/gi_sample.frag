$input v_color0
$input v_texcoord0

// gi_sample.frag -- pass 2, render resolution: a new sample of the sky's light, and last frame's reservoir
// reused (ReSTIR GI's initial candidate and temporal reuse; gi_reservoir.sc, plan D10).
//
// The candidate, on a checkerboard (half the texels a frame): one cosine-weighted ray about the face's
// normal, at most filmSky.x and coarse past FILM_SKY_LOD voxels. A miss brings the sky's radiance in that
// direction. A hit brings back its emission and the ground bounce -- its albedo under the sun through a
// SHADOW RAY FROM THE HIT (coarse past 16 voxels): the sun it really gets. (F1 read that from the G-buffer and
// guessed half for a hit the camera did not see; a ceiling inside a sunlit room came out lit, the leak.)
// One bounce, never more.
//
// Then the reservoir this texel had last frame, found through the motion vectors and kept only if it was
// formed on this surface (its visible point on this plane), its M held to filmRestir.z (4 while the sun moves:
// its L is the old sun's; none after a jump or a restart). Its light is reused as it is, judged by this
// texel's cosine.
//
// filmSky.w off: no ray, the open sky in the candidate's direction. filmRestir.x off: no temporal reuse.
//
// A ray that escapes its reach brings the sky times the far visibility in its direction (sky_probe.sc, plan
// D11): past 64 voxels the probes say whether a roof is there.
//
// Inputs: 0-3 the temporal reservoirs (last frame: this pass's own framebuffer), 4 gPos, 5 gNormal, 6 gMotion,
// 7 probeSH, 8 probePos.
// Outputs: the temporal reservoirs (gi_reservoir.sc's layout), for gi_spatial and the next frame.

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
SAMPLER2D(gMotion, 6);
SAMPLER2D(probeSH, 7);
SAMPLER2D(probePos, 8);
#include "sky_probe.sc"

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

    // The candidate, where the checkerboard traces this frame (every texel after a restart).
    if (((p.x + p.y + int(mod(frameCount.x, 2.0))) & 1) == 0 || restart) {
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
                    c.L = hit.emission;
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
        // Drawn cosine-weighted (pdf cos / pi), judged by luminance x cos: the weight is pi x luminance.
        bool took = giUpdate(r, c, FILM_PI * filmLum(c.L), 1.0, pjvRandomUnit(state));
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
