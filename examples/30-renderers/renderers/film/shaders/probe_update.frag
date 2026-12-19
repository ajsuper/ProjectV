layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[4];

// probe_update.frag -- the probe grid's atlas, a texel a probe a channel (probe_volume.sc; docs/plans/
// probe-lighting.md D3, D4, D5). Reads last frame's atlas (this pass's own framebuffer: ping-pong) and writes it
// again, every probe either kept or updated.
//
// Which probes update this frame: each every 4 frames within 1.5 m of the camera, 16 within 4 m, 64 past that
// (world units: the scene's metres), all slowed alike to keep to a budget of updates a frame (film.h), and 16
// times as rarely if it sits in rock -- each at its tile's phase, so a frame's updates are spread through the
// grid (an 8 x 4 tile of the atlas at a time: a GPU wave traces for all its probes or none). An update traces filmProbeUpdate.y rays over the sphere (a
// spherical Fibonacci set, turned at random each update) and projects what they bring back into L1 SH:
//   a miss    the sky's radiance that way;
//   a hit     its emission, its albedo times last frame's probes at the hit (the light bounces as often as the
//             history is old), and its albedo times the sun through a shadow ray from the hit.
// The result blends into the probe's history by max(1 / updates, filmProbeUpdate.z).
//
// One filmTrace call site (film_trace.sc): the hit's shadow ray is the next turn of the same loop. The probe rays
// are FILM_KIND_PROBE: a reach (filmProbeUpdate.w; past it, the sky), and voxels a few millimetres across.
//
// Inputs: 0 volR, 1 volG, 2 volB, 3 volState (last frame's). Outputs: the same, this frame's.

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include <pjv_random.sc>
#include "film_trace.sc"

SAMPLER2D(volR, 0);
SAMPLER2D(volG, 1);
SAMPLER2D(volB, 2);
SAMPLER2D(volState, 3);
#include "probe_volume.sc"

#define FILM_PROBE_MAX_RAYS 64

// Direction i of n on the sphere, evenly spread (spherical Fibonacci), turned by R.
vec3 filmProbeDirection(int i, int n, mat3 R) {
    float z = 1.0 - (2.0 * float(i) + 1.0) / float(n);
    float r = sqrt(max(1.0 - z * z, 0.0));
    float phi = float(i) * 2.39996323;
    return R * vec3(r * cos(phi), r * sin(phi), z);
}

// A random rotation (a random axis, a random angle), from two words of the update's state.
mat3 filmRandomRotation(inout uint state) {
    float u1 = pjvRandomUnit(state), u2 = pjvRandomUnit(state), u3 = pjvRandomUnit(state);
    float z = 1.0 - 2.0 * u1, r = sqrt(max(1.0 - z * z, 0.0)), phi = 2.0 * FILM_PI * u2;
    vec3 a = vec3(r * cos(phi), r * sin(phi), z);
    float angle = 2.0 * FILM_PI * u3, c = cos(angle), s = sin(angle), t = 1.0 - c;
    return mat3(t * a.x * a.x + c,       t * a.x * a.y + s * a.z, t * a.x * a.z - s * a.y,
                t * a.x * a.y - s * a.z, t * a.y * a.y + c,       t * a.y * a.z + s * a.x,
                t * a.x * a.z + s * a.y, t * a.y * a.z - s * a.x, t * a.z * a.z + c);
}

void main() {
    ivec2 t = ivec2(gl_FragCoord.xy);
    ivec3 c;
    if (filmProbeUpdate.x < 0.5 || !filmProbeAt(t, c)) {
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[1] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[2] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[3] = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    bool restart = filmJitter.w > 0.5;   // the first frame: the atlas holds nothing yet
    vec4 oldR = restart ? vec4(0.0, 0.0, 0.0, 0.0) : texelFetch(volR, t, 0);
    vec4 oldG = restart ? vec4(0.0, 0.0, 0.0, 0.0) : texelFetch(volG, t, 0);
    vec4 oldB = restart ? vec4(0.0, 0.0, 0.0, 0.0) : texelFetch(volB, t, 0);
    vec4 state = restart ? vec4(0.0, 0.0, 0.0, 0.0) : texelFetch(volState, t, 0);
    if (state.w < 0.5 || any(isnan(oldR)) || any(isnan(oldG)) || any(isnan(oldB))) {
        oldR = vec4(0.0, 0.0, 0.0, 0.0);
        oldG = oldR;
        oldB = oldR;
        state = vec4(0.0, 0.0, 0.0, 1.0);
    }

    // When: by distance from the camera (the 8 x 4 atlas tile's centre: a tile updates together, so a GPU wave
    // traces for all its probes or none), rarer in rock, at the tile's own phase.
    vec3 P = filmProbePosition(c);
    ivec2 tile = t / ivec2(8, 4);
    ivec3 middle;
    filmProbeAt(tile * ivec2(8, 4) + ivec2(4, 2), middle);
    float fromCamera = length(filmProbePosition(middle) - pjvViewPosition());
    // The bands' periods times the budget's factor (filmProbeUpdate.x, a power of two: film.h's probeBudget), 16
    // times longer in rock; a probe never written fills in within 16 frames. All powers of two up to 4096, so a
    // probe that changes period keeps its tile's phase.
    float period = (fromCamera < 1.5 ? 4.0 : (fromCamera < 4.0 ? 16.0 : 64.0)) * filmProbeUpdate.x;
    if (state.x > 2.5 && state.y > FILM_PROBE_INSIDE) period *= 16.0;
    if (state.x < 0.5) period = 16.0;
    period = min(period, 4096.0);
    ivec3 d = filmProbeDimsI();
    uint id = uint(c.x + d.x * (c.y + d.y * c.z));
    uint phase = pjvHashSeed(uvec3(uint(tile.x), uint(tile.y), 77u)) % 4096u;
    uint frame = uint(mod(frameCount.x, 16777216.0));
    if (((frame + phase) % uint(period)) != 0u) {
        pjv_FragData[0] = oldR;
        pjv_FragData[1] = oldG;
        pjv_FragData[2] = oldB;
        pjv_FragData[3] = state;
        return;
    }

    uint seed = pjvHashSeed(uvec3(id, frame, 911u));
    mat3 R = filmRandomRotation(seed);
    int rays = clamp(int(filmProbeUpdate.y), 1, FILM_PROBE_MAX_RAYS);
    vec3 toSun = normalize(SUN_DIR);
    vec4 sumR = vec4(0.0, 0.0, 0.0, 0.0), sumG = sumR, sumB = sumR;
    float rock = 0.0;

    int ray = 0;
    bool shadow = false;         // this turn is the last hit's shadow ray
    vec3 dir = vec3(0.0, 0.0, 1.0);
    vec3 hitPos = P, hitNormal = vec3(0.0, 1.0, 0.0);
    vec3 carried = vec3(0.0, 0.0, 0.0);   // the hit's light, less the sun's
    vec3 sunHere = vec3(0.0, 0.0, 0.0);   // the sun's, if the shadow ray gets through
    for (int i = 0; i < 2 * FILM_PROBE_MAX_RAYS; i++) {
        if (ray >= rays) break;
        vec3 origin = P;
        vec3 direction;
        int kind;
        float reach;
        if (shadow) {
            origin = hitPos + hitNormal * filmSettings.y;
            direction = toSun;
            kind = FILM_KIND_SHADOW_INDIRECT;
            reach = filmProbeUpdate.w;   // past the probe rays' reach the sun is taken to get through
        } else {
            dir = filmProbeDirection(ray, rays, R);
            direction = dir;
            kind = FILM_KIND_PROBE;
            reach = filmProbeUpdate.w;
        }
        FilmHit hit = filmTrace(origin, direction, kind, reach);
        vec3 L = vec3(0.0, 0.0, 0.0);
        bool done = true;
        if (shadow) {
            L = carried + (hit.hit ? vec3(0.0, 0.0, 0.0) : sunHere);
            shadow = false;
        } else if (hit.inside) {
            rock += 1.0;
        } else if (!hit.hit) {
            L = pathSky(dir);
        } else {
            vec3 n = dot(hit.normal, hit.normal) > 0.5 ? normalize(hit.normal) : -dir;
            if (dot(n, dir) > 0.0) rock += 1.0;   // a back face: this probe is inside something
            hitPos = P + dir * hit.t;
            hitNormal = n;
            float unused;
            carried = hit.emission + hit.albedo * filmProbeLight(hitPos, n, unused);
            float facing = dot(n, toSun);
            if (facing > 0.0 && filmSky.z > 0.0) {
                sunHere = hit.albedo * (1.0 / FILM_PI) * SUN_COLOR * facing * filmSky.z;
                shadow = true;
                done = false;
            } else {
                L = carried;
            }
        }
        if (!done) continue;
        vec4 basis = vec4(FILM_PROBE_Y0, FILM_PROBE_Y1 * dir.x, FILM_PROBE_Y1 * dir.y, FILM_PROBE_Y1 * dir.z);
        sumR += L.r * basis;
        sumG += L.g * basis;
        sumB += L.b * basis;
        ray++;
    }
    float w = 4.0 * FILM_PI / float(rays);
    float alpha = max(1.0 / (state.x + 1.0), filmProbeUpdate.z);
    pjv_FragData[0] = mix(oldR, sumR * w, alpha);
    pjv_FragData[1] = mix(oldG, sumG * w, alpha);
    pjv_FragData[2] = mix(oldB, sumB * w, alpha);
    pjv_FragData[3] = vec4(min(state.x + 1.0, 255.0), rock / float(rays), 0.0, 1.0);
}
