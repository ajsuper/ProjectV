layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[2];

// reflect_trace.frag -- pass 5d', render resolution: what reflect.frag's screen march could not show, and the
// reflection finished (plan D12).
//
// Surfaces glossy enough for it to matter (FILM_SSR_RAY_FROM and up: near-mirrors and water) always get ONE RAY
// along the reflected direction, as far as the probes look (filmProbes.y), and keep the screen's colour only
// where the march reached the surface that ray hit first: a hit the screen does not agree with shows that
// surface's albedo lit as this place is (the texel's own sky light) plus its emission; a miss the sky in that
// direction times the far visibility (the probes). Rougher surfaces take the screen where it found something,
// and elsewhere the sky dimmed as this place's sky light is, near and far: a ray for a blur cost a glossy floor
// 1.9 ms at 2560x1440. A pass of its
// own so the march does not carry a ray's registers.
//
// The shading normal is the half vector of the view and the reflected direction (the march reflected about
// it), so this pass needs no gSoftNormal and keeps to the nine inputs a tracing pass has.
//
// Outputs: reflection -- rgb the specular light, the lobe's directional albedo applied; a how far it replaces
// the composite's sky specular (rising over FILM_SSR_FROM .. + 0.15). reflectHit -- x how far the reflected
// point is (1e4: the sky), for reflect_spatial's footprint.
//
// Inputs: 0 reflectScreen, 1 reflectDir (reflect.frag), 2 gPos, 3 gNormal, 4 gAlbedo, 5 gDirect, 6 skyFinal,
// 7 probeSH, 8 probePos.

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include "film_trace.sc"

SAMPLER2D(reflectScreen, 0);
SAMPLER2D(reflectDir, 1);
SAMPLER2D(gPos, 2);
SAMPLER2D(gNormal, 3);
SAMPLER2D(gAlbedo, 4);
SAMPLER2D(gDirect, 5);
SAMPLER2D(skyFinal, 6);
SAMPLER2D(probeSH, 7);
SAMPLER2D(probePos, 8);
#include "sky_probe.sc"

#define FILM_SSR_FROM 0.3        // reflect.frag's
#define FILM_SSR_RAY_FROM 0.7    // from this glossiness on, every reflection gets its own ray, and the screen's only where it agrees
#define FILM_SSR_AGREE 0.1       // the screen's hit and the ray's within this share of the distance (plus four voxels)

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 screen = texelFetch(reflectScreen, p, 0);
    vec4 dir = texelFetch(reflectDir, p, 0);
    if (screen.a < 0.0) {   // not a reflecting texel
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[1] = vec4(1.0e4, 0.0, 0.0, 0.0);
        return;
    }
    vec4 surface = texelFetch(gPos, p, 0);
    vec3 P = surface.xyz;
    float t = surface.w;
    float packed = texelFetch(gDirect, p, 0).a;
    vec2 material = filmUnpackMaterial(packed);
    bool mirror = filmIsWater(packed) || material.x >= FILM_MIRROR_GLOSSINESS;
    vec3 face = normalize(texelFetch(gNormal, p, 0).xyz + vec3(0.0, 1e-6, 0.0));
    vec3 V = normalize(pjvViewPosition() - P);
    vec3 R = normalize(dir.xyz);
    vec3 N = normalize(R + V);   // the shading normal the march reflected about
    float reach = dir.w;

    vec3 light = screen.rgb;
    bool traced = mirror || material.x >= FILM_SSR_RAY_FROM;
    float cover;
    vec3 elsewhere = pathClouds(R, pathSky(R), cover) * filmFarVisibility(p, P, face, t, R);
    if (traced) {
        // Near-mirrors and water: the ray always, and the screen only where it agrees. The march sees a depth
        // buffer and cannot tell what is behind it: a ray passing behind a floating lamp read as reaching it, and
        // drew hollow copies of lamps on a glossy floor. The screen's colour has the real light on what it shows
        // (lamplight on a wall), so it is kept where the march reached what the ray hit first, at that distance
        // (FILM_SSR_AGREE); elsewhere the ray's own estimate, as far as the probes look.
        float found = -1.0;
        int rays = min(int(filmSettings.x), 1);
        for (int i = 0; i < rays; i++) {
            FilmHit hit = filmTrace(P + face * filmSettings.y, R, FILM_KIND_SKY, max(filmProbes.y, filmSky.x));
            if (hit.hit) {
                elsewhere = hit.albedo * texelFetch(skyFinal, p, 0).rgb + hit.emission;
                found = hit.t;
            }
        }
        bool agrees = screen.a > 0.0 && found > 0.0 &&
                      abs(reach - found) < FILM_SSR_AGREE * found + 4.0 * 20.0 * filmSettings.y;
        light = agrees ? mix(elsewhere, screen.rgb, screen.a) : elsewhere;
        reach = found > 0.0 ? found : 1.0e4;
    } else if (screen.a < 1.0) {
        // Rougher: the reflection is a blur, and a ray for it cost a glossy floor 1.9 ms at 2560x1440. The sky,
        // dimmed as this place's sky light is, near and far.
        vec3 open = pathSky(normalize(face + vec3(0.0, 1.0, 0.0))) * (0.5 + 0.5 * face.y);
        elsewhere *= clamp(filmLum(texelFetch(skyFinal, p, 0).rgb) / max(filmLum(open), 1e-4), 0.0, 1.0);
        light = mix(elsewhere, screen.rgb, screen.a);
    }
    PjvBsdf bsdf = pjvBsdf(texelFetch(gAlbedo, p, 0).rgb, material.x, material.y);
    float replaces = mirror ? 1.0 : smoothstep(FILM_SSR_FROM, FILM_SSR_FROM + 0.15, material.x);
    pjv_FragData[0] = vec4(pjvSpecularAlbedo(bsdf, max(dot(N, V), 0.0)) * light, replaces);
    pjv_FragData[1] = vec4(reach, 0.0, 0.0, 0.0);
}
