$input v_color0
$input v_texcoord0

// reflect.frag -- pass 5d, render resolution: specular reflections from the screen (plan D12); reflect_trace
// finishes what the screen cannot show.
//
// For surfaces of glossiness FILM_SSR_FROM and up: the reflected ray -- the mirror direction about the shading
// normal, on every surface; a glossy lobe's blur is reflect_spatial's, in screen space, with no history --
// marched through the screen (restir-pt's march): FILM_SSR_STEPS steps, each FILM_SSR_GROWTH times the last.
// Where a step goes behind what the screen shows, the crossing is found by halving the step FILM_SSR_REFINE
// times; within a thin shell of that surface (two voxels), and facing the ray, it found it: last frame's image
// where that point was last frame -- through ITS motion vector (gMotion: its chunk's motion and the camera's), not the
// camera's alone, which read a moving lamp's reflection from where the lamp no longer was and left a hollow
// copy of it beside the real one -- faded towards the screen's edge.
//
// No ray here: inside this pass a ray's code held the whole march to few pixels in flight. reflect_trace traces
// one for what the screen did not show.
//
// Outputs: reflectScreen -- rgb what the screen showed, a how much of it (0 nothing; -1 not a reflecting texel);
// reflectDir -- xyz the reflected direction, w how far the reflected point is (1e4: none found yet).
//
// Inputs: 0 gPos, 1 gNormal, 2 gDirect, 3 gSoftNormal, 4 resolved (last frame's image), 5 gMotion.

#include <bgfx_shader.sh>
#include <pjv_camera.sc>
#include <pjv_random.sc>      // pjvInterleavedGradientNoise
#include "film_common.sc"

SAMPLER2D(gPos, 0);
SAMPLER2D(gNormal, 1);
SAMPLER2D(gDirect, 2);
SAMPLER2D(gSoftNormal, 3);
SAMPLER2D(resolved, 4);
SAMPLER2D(gMotion, 5);

#define FILM_SSR_FROM 0.3
#define FILM_SSR_STEPS 24
#define FILM_SSR_RAY_FROM 0.7   // the glossiest a surface is before a reflection off the screen gets its own ray
#define FILM_SSR_GROWTH 1.2
#define FILM_SSR_REFINE 5      // halvings of the step that crossed a surface

// Last frame's image at uv, bilinearly (a float target: by hand).
vec3 filmLastFrame(vec2 uv) {
    vec2 size = vec2(textureSize(resolved, 0));
    vec2 pix = uv * size - 0.5;
    ivec2 base = ivec2(floor(pix));
    vec2 f = pix - floor(pix);
    ivec2 last = ivec2(size) - ivec2(1, 1);
    vec3 a = texelFetch(resolved, clamp(base, ivec2(0, 0), last), 0).rgb;
    vec3 b = texelFetch(resolved, clamp(base + ivec2(1, 0), ivec2(0, 0), last), 0).rgb;
    vec3 c = texelFetch(resolved, clamp(base + ivec2(0, 1), ivec2(0, 0), last), 0).rgb;
    vec3 d = texelFetch(resolved, clamp(base + ivec2(1, 1), ivec2(0, 0), last), 0).rgb;
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

// The ray from `origin` along R through the screen: rgb last frame's light where it meets what this frame's
// G-buffer shows, a how far (0 not found .. 1 found, fading towards the screen's edge). Steps start at half
// filmLook.x (two finest voxels).
vec4 filmScreenReflection(vec3 origin, vec3 face, vec3 R, inout float reach) {
    vec2 res = passTargetRes.xy;
    float finest = 20.0 * filmSettings.y;
    float stride = 0.5 * filmLook.x;
    vec3 Q = origin;
    for (int i = 0; i < FILM_SSR_STEPS; i++) {
        vec3 before = Q;
        Q += R * stride;
        bool inFront;
        vec2 uv = filmWorldToUV(Q, pjvViewPosition(), pjvViewDirection(), res, inFront);
        if (!inFront || uv.x < 0.0 || uv.y < 0.0 || uv.x >= 1.0 || uv.y >= 1.0) break;
        vec4 seen = texelFetch(gPos, ivec2(uv * res), 0);
        if (seen.w < 0.0 || length(Q - pjvViewPosition()) <= seen.w) { stride *= FILM_SSR_GROWTH; continue; }
        // The step went behind what the screen shows: find where it crossed, between the last two points.
        vec3 lo = before, hi = Q;
        for (int k = 0; k < FILM_SSR_REFINE; k++) {
            vec3 mid = 0.5 * (lo + hi);
            vec2 m = filmWorldToUV(mid, pjvViewPosition(), pjvViewDirection(), res, inFront);
            vec4 sm = texelFetch(gPos, ivec2(clamp(m, vec2(0.0, 0.0), vec2(0.9999, 0.9999)) * res), 0);
            if (sm.w >= 0.0 && length(mid - pjvViewPosition()) > sm.w) hi = mid; else lo = mid;
        }
        uv = filmWorldToUV(hi, pjvViewPosition(), pjvViewDirection(), res, inFront);
        ivec2 q = ivec2(clamp(uv, vec2(0.0, 0.0), vec2(0.9999, 0.9999)) * res);
        seen = texelFetch(gPos, q, 0);
        float behind = length(hi - pjvViewPosition()) - seen.w;
        // Only a crossing within a thin shell is the surface: further behind, the ray passed behind something
        // (a floating lamp) -- the thick test drew a hollow copy of it -- and marches on. A grazing ray "hits"
        // the floor just beyond in its own plane, which no flat mirror shows.
        bool ownPlane = abs(dot(seen.xyz - origin, face)) < 0.5 * filmLook.x;
        if (seen.w < 0.0 || ownPlane || behind > 2.0 * finest + stride / float(1 << FILM_SSR_REFINE)) {
            stride *= FILM_SSR_GROWTH;
            continue;
        }
        // The surface it reached faces away from the ray: its back, which the screen cannot show. Nothing found
        // (reflect_trace's ray answers).
        if (dot(texelFetch(gNormal, q, 0).xyz, R) > 0.0) return vec4(0.0, 0.0, 0.0, 0.0);
        // Where that point was last frame: its own motion (a moving chunk's included).
        vec2 then = (vec2(q) + 0.5) / res + texelFetch(gMotion, q, 0).xy;
        if (then.x < 0.0 || then.y < 0.0 || then.x >= 1.0 || then.y >= 1.0) return vec4(0.0, 0.0, 0.0, 0.0);
        vec2 edge = min(then, 1.0 - then);
        reach = length(seen.xyz - origin);
        return vec4(filmLastFrame(then), smoothstep(0.0, 0.08, min(edge.x, edge.y)));
    }
    return vec4(0.0, 0.0, 0.0, 0.0);
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    float packed = texelFetch(gDirect, p, 0).a;
    vec2 material = filmUnpackMaterial(packed);
    bool water = filmIsWater(packed);
    if (surface.w < 0.0 || filmPreset.x < 0.5 || (material.x < FILM_SSR_FROM && !water)) {
        gl_FragData[0] = vec4(0.0, 0.0, 0.0, -1.0);
        gl_FragData[1] = vec4(0.0, 0.0, 0.0, 1.0e4);
        return;
    }
    vec3 P = surface.xyz;
    vec3 face = normalize(texelFetch(gNormal, p, 0).xyz + vec3(0.0, 1e-6, 0.0));
    vec3 N = normalize(texelFetch(gSoftNormal, p, 0).xyz + vec3(0.0, 1e-6, 0.0));
    vec3 V = normalize(pjvViewPosition() - P);
    vec3 R = reflect(-V, N);
    if (dot(R, face) < 0.0) R = R - 2.0 * dot(R, face) * face;   // folded back out of the face
    vec3 origin = P + face * filmSettings.y;
    float reach = 1.0e4;
    vec4 screen = filmScreenReflection(origin, face, R, reach);
    gl_FragData[0] = screen;
    gl_FragData[1] = vec4(R, reach);
}
