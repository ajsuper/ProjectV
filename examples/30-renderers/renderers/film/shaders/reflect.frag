$input v_color0
$input v_texcoord0

// reflect.frag -- pass 5d, render resolution: specular reflections from the screen (plan D12).
//
// For surfaces of glossiness FILM_SSR_FROM and up: the reflected ray -- about a half vector drawn from the
// surface's own GGX lobe, turned each frame, so the image's resolve averages it into the lobe's blur; about
// the shading normal itself on mirrors and water -- marched through the screen (restir-pt's march, its
// performance preset's): FILM_SSR_STEPS steps, each FILM_SSR_GROWTH times the last. Where it goes behind what
// the screen shows, by less than a step, it found that: last frame's image there (resolved, through last
// frame's camera), faded towards the screen's edge.
//
// Where it finds nothing on the screen -- off its edge, behind the camera -- ONE RAY along it, as far as the
// sky rays look (filmSky.x): a hit shows that surface's albedo lit as this place is (the texel's own sky
// light) plus its emission; a miss the sky in that direction times the far visibility there (the probes,
// sky_probe.sc). So a mirror in a closed room shows a dim wall, not the open sky -- the screen alone, falling
// back to the sky, lit a room's mirror with clouds.
//
// Outputs: reflection -- rgb the specular light, the lobe's directional albedo applied; a how far it replaces
// the composite's sky specular (rising over FILM_SSR_FROM .. + 0.15). reflectHit -- x how far the reflected
// point is (1e4: the sky), for reflect_spatial's footprint. reflect_spatial and reflect_temporal (restir-pt's,
// copied) then share a glossy lobe's one ray with its neighbours and average it over frames.
//
// Inputs: 0 gPos, 1 gNormal, 2 gAlbedo, 3 gDirect, 4 gSoftNormal, 5 resolved (last frame's image), 6 skyFinal
// (sky_filter2), 7 probeSH, 8 probePos.

#include <bgfx_shader.sh>
#include <pjv_camera.sc>
#include <pjv_random.sc>      // pjvInterleavedGradientNoise
#include "film_trace.sc"

SAMPLER2D(gPos, 0);
SAMPLER2D(gNormal, 1);
SAMPLER2D(gAlbedo, 2);
SAMPLER2D(gDirect, 3);
SAMPLER2D(gSoftNormal, 4);
SAMPLER2D(resolved, 5);
SAMPLER2D(skyFinal, 6);
SAMPLER2D(probeSH, 7);
SAMPLER2D(probePos, 8);
#include "sky_probe.sc"

#define FILM_SSR_FROM 0.3
#define FILM_SSR_STEPS 24
#define FILM_SSR_RAY_FROM 0.7   // the glossiest a surface is before a reflection off the screen gets its own ray
#define FILM_SSR_GROWTH 1.2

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
    float stride = 0.5 * filmLook.x;
    vec3 Q = origin;
    for (int i = 0; i < FILM_SSR_STEPS; i++) {
        Q += R * stride;
        bool inFront;
        vec2 uv = filmWorldToUV(Q, pjvViewPosition(), pjvViewDirection(), res, inFront);
        if (!inFront || uv.x < 0.0 || uv.y < 0.0 || uv.x >= 1.0 || uv.y >= 1.0) break;
        vec4 seen = texelFetch(gPos, ivec2(uv * res), 0);
        float depth = length(Q - pjvViewPosition());
        // Behind what the screen shows by less than a step and a bit: the ray went into it -- unless that lies
        // in the surface's own plane (a grazing ray "hits" the floor just beyond), which no flat mirror shows.
        bool ownPlane = abs(dot(seen.xyz - origin, face)) < 0.5 * filmLook.x;
        if (seen.w >= 0.0 && !ownPlane && depth > seen.w && depth - seen.w < stride * 1.5 + filmLook.x) {
            vec2 then = filmWorldToUV(seen.xyz, pjvPrevViewPosition(), pjvPrevViewDirection(), res, inFront);
            if (!inFront || then.x < 0.0 || then.y < 0.0 || then.x >= 1.0 || then.y >= 1.0) return vec4(0.0, 0.0, 0.0, 0.0);
            vec2 edge = min(then, 1.0 - then);
            reach = length(seen.xyz - origin);
            return vec4(filmLastFrame(then), smoothstep(0.0, 0.08, min(edge.x, edge.y)));
        }
        stride *= FILM_SSR_GROWTH;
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
        gl_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        gl_FragData[1] = vec4(1.0e4, 0.0, 0.0, 0.0);
        return;
    }
    vec3 P = surface.xyz;
    float t = surface.w;
    vec3 face = normalize(texelFetch(gNormal, p, 0).xyz + vec3(0.0, 1e-6, 0.0));
    vec3 N = normalize(texelFetch(gSoftNormal, p, 0).xyz + vec3(0.0, 1e-6, 0.0));
    vec3 V = normalize(pjvViewPosition() - P);
    vec3 R = reflect(-V, N);
    bool mirror = water || material.x >= FILM_MIRROR_GLOSSINESS;
    if (!mirror) {
        float u1 = fract(pjvInterleavedGradientNoise(vec2(p)) + frameCount.x * 0.618034);
        float u2 = fract(pjvInterleavedGradientNoise(vec2(p.y, p.x) + 17.0) + frameCount.x * 0.7548777);
        vec3 Rg = reflect(-V, pjvSampleGgxHalf(N, pjvBsdfAlpha(material.x), u1, u2));
        if (dot(Rg, N) > 0.0) R = Rg;   // a half vector that sends it under the surface: the mirror direction
    }
    if (dot(R, face) < 0.0) R = R - 2.0 * dot(R, face) * face;   // folded back out of the face
    vec3 origin = P + face * filmSettings.y;

    float reach = 1.0e4;
    vec4 screen = filmScreenReflection(origin, face, R, reach);
    vec3 light = screen.rgb;
    if (screen.a < 1.0) {
        // Not (all) on the screen. Glossiness FILM_SSR_RAY_FROM and up (near-mirrors, water): one ray along it,
        // through one call site. Below that the reflection is a blur, and a ray for it cost a glossy mall floor
        // 1.9 ms at 2560x1440: the sky there, dimmed as this place's sky light is (near: the texel's sky light
        // against an open sky's) and far (the probes).
        float cover;
        vec3 elsewhere = pathClouds(R, pathSky(R), cover) * filmFarVisibility(p, P, face, t, R);
        bool traced = mirror || material.x >= FILM_SSR_RAY_FROM;
        if (!traced) {
            vec3 open = pathSky(normalize(face + vec3(0.0, 1.0, 0.0))) * (0.5 + 0.5 * face.y);
            elsewhere *= clamp(filmLum(texelFetch(skyFinal, p, 0).rgb) / max(filmLum(open), 1e-4), 0.0, 1.0);
        }
        int rays = traced ? min(int(filmSettings.x), 1) : 0;
        for (int i = 0; i < rays; i++) {
            FilmHit hit = filmTrace(origin, R, FILM_KIND_SKY, filmSky.x);
            if (hit.hit) {
                elsewhere = hit.albedo * texelFetch(skyFinal, p, 0).rgb + hit.emission;
                if (screen.a <= 0.0) reach = hit.t;
            }
        }
        light = mix(elsewhere, screen.rgb, screen.a);
    }
    PjvBsdf bsdf = pjvBsdf(texelFetch(gAlbedo, p, 0).rgb, material.x, material.y);
    float replaces = mirror ? 1.0 : smoothstep(FILM_SSR_FROM, FILM_SSR_FROM + 0.15, material.x);
    gl_FragData[0] = vec4(pjvSpecularAlbedo(bsdf, max(dot(N, V), 0.0)) * light, replaces);
    gl_FragData[1] = vec4(reach, 0.0, 0.0, 0.0);
}
