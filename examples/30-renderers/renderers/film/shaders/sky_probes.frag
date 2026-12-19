layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[3];

// sky_probes.frag -- pass 1c, one texel a probe (an eighth of the render resolution each way): is the sky open
// FAR from here? (Plan D11; sky_probe.sc.)
//
// A probe stands at the G-buffer's surface at its tile's centre. It traces FILM_PROBE_RAYS rays a frame over
// its hemisphere (uniform; a hash of the probe and the frame), each from the near rays' reach (filmSky.x: what
// the per-texel rays already cover) out to filmProbes.y, coarse past 16 voxels (film_trace.sc's FILM_KIND_FAR).
// Open is 1, blocked 0. Their L1 spherical harmonics (each ray's visibility times the basis over its pdf,
// 1 / 2 pi) are averaged into the probe's history -- reprojected through the tile centre's motion and kept on
// the same surface, as the sky's own -- over filmProbes.z frames (none after a restart). The sun does not
// enter: what is in the way is the scene's.
//
// Inputs: 0 probeSH, 1 probePos, 2 probeAge (last frame: this pass's own framebuffer), 3 gPos, 4 gNormal,
// 5 gMotion. Outputs: probeSH (c0..c3), probePos (xyz the point, w its normal packed; -1 none), probeAge
// (x the history's length, frames).

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include <pjv_random.sc>      // pjvHashSeed, pjvRandomUnit
#include "film_trace.sc"

SAMPLER2D(probeSH, 0);
SAMPLER2D(probePos, 1);
SAMPLER2D(probeAge, 2);
SAMPLER2D(gPos, 3);
SAMPLER2D(gNormal, 4);
SAMPLER2D(gMotion, 5);
#include "sky_probe.sc"

#define FILM_PROBE_RAYS 4   // a frame; averaged over filmProbes.z (32) frames: the far sky changes slowly

void main() {
    ivec2 probe = ivec2(gl_FragCoord.xy);
    ivec2 renderSize = ivec2(textureSize(gPos, 0));
    ivec2 centre = min(probe * FILM_PROBE_TILE + ivec2(FILM_PROBE_TILE / 2, FILM_PROBE_TILE / 2), renderSize - ivec2(1, 1));
    vec4 surface = texelFetch(gPos, centre, 0);
    if (surface.w < 0.0 || filmProbes.x < 0.5) {
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);   // no probe here: its readers skip it (probePos.w < 0)
        pjv_FragData[1] = vec4(surface.xyz, -1.0);
        pjv_FragData[2] = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, centre, 0).xyz);
    float t = surface.w;

    // This frame's rays.
    uint state = pjvHashSeed(uvec3(uvec2(probe) + uvec2(9001u, 0u), uint(mod(frameCount.x, 16777216.0))));
    vec3 T, B;
    filmBasis(N, T, B);
    vec3 origin = P + N * filmSettings.y;
    vec4 sh = vec4(0.0, 0.0, 0.0, 0.0);
    // A uniform bound: one call site, not unrolled. filmProbes.w, when set, asks for more (headsets' lean light).
    int rays = filmProbes.w > 0.5 ? int(filmProbes.w) : min(int(filmSettings.x), FILM_PROBE_RAYS);
    for (int i = 0; i < rays; i++) {
        float u1 = pjvRandomUnit(state);
        float u2 = pjvRandomUnit(state);
        float z = u1;                                  // uniform over the hemisphere: cos uniform in [0, 1]
        float s = sqrt(max(1.0 - z * z, 0.0));
        float phi = 2.0 * FILM_PI * u2;
        vec3 d = normalize(T * (s * cos(phi)) + B * (s * sin(phi)) + N * z);
        FilmHit hit = filmTrace(origin, d, FILM_KIND_FAR, filmProbes.y);
        float open = hit.hit && hit.t < filmProbes.y ? 0.0 : 1.0;
        sh += filmShBasis(d) * (open * 2.0 * FILM_PI);
    }
    sh /= float(max(rays, 1));

    // The history, through the tile centre's motion, on this surface.
    vec4 history = vec4(0.0, 0.0, 0.0, 0.0);
    float age = 0.0;
    bool restart = filmJitter.w > 0.5;
    if (!restart) {
        vec2 motion = texelFetch(gMotion, centre, 0).xy;
        vec2 then = (vec2(centre) + 0.5) / vec2(renderSize) + motion;
        ivec2 q = ivec2(floor(then * vec2(renderSize) / float(FILM_PROBE_TILE)));
        ivec2 probes = ivec2(textureSize(probeSH, 0));
        if (q.x >= 0 && q.y >= 0 && q.x < probes.x && q.y < probes.y) {
            vec4 pos = texelFetch(probePos, q, 0);
            if (pos.w >= 0.0 && filmSameSurface(pos.xyz, filmUnpackDir(pos.w), P, N, t)) {
                history = texelFetch(probeSH, q, 0);
                age = texelFetch(probeAge, q, 0).x;
            }
        }
    }
    float n = min(age + 1.0, max(filmProbes.z, 1.0));
    pjv_FragData[0] = age > 0.0 ? mix(history, sh, 1.0 / n) : sh;
    pjv_FragData[1] = vec4(P, filmPackDir(N));
    pjv_FragData[2] = vec4(n, 0.0, 0.0, 0.0);
}
