layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[2];

// composite_lean.frag -- headsets only: film::makeLean puts it in place of composite.frag (docs/plans/xr.md, L1).
// Render resolution, as composite. The light before the sun without ReSTIR GI's chain or the screen-space
// reflection: the sky's light from the sky probes alone.
//
// The probes (sky_probes.frag; sky_probe.sc) keep, as L1 spherical harmonics, how open the sky is in each
// direction. In film they start where the per-texel GI rays end; in lean mode their rays start at the surface
// (filmSky.x is 0), so they hold all of it. The sky's light on a surface is then the sky's radiance times that
// openness, averaged over the cosine lobe -- five fixed directions round the normal, the lobe's centre and a
// ring at 50 degrees -- the same quantity composite reads from sky_filter2 (the mean radiance over the lobe; the
// diffuse albedo turns it into light). Coarser than the traced sky (a probe is 8x8 render texels) and without
// the ground bounce; the contact AO (ao_apply) puts back the corners.
//
// The specular: the sky as a rough reflection, as composite's fallback is, turning to the sky in the mirror
// direction (with its openness) on glossy surfaces.
//
// The emitters' light: the flood light (film_flood.h), their light flood-filled through a coarse grid of the scene's
// walls, read trilinearly half a cell off the surface -- smooth, noise-free, and stopped by walls -- and, near a
// lamp, the lamp itself per pixel (filmFloodClose): its falloff the grid is too coarse for.
//
// Inputs, each by itself: 0 probeSH (filtered), 1 probePos, 2 gPos, 3 gNormal, 4 gAlbedo, 5 gDirect, 6 floodLight,
// 7 floodClose, 8 floodLamps.
// Outputs: litDirect, litIndirect (as composite).

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include "film_common.sc"

SAMPLER2D(probeSH, 0);
SAMPLER2D(probePos, 1);
SAMPLER2D(gPos, 2);
SAMPLER2D(gNormal, 3);
SAMPLER2D(gAlbedo, 4);
SAMPLER2D(gDirect, 5);
SAMPLER2D(floodLight, 6);
SAMPLER2D(floodClose, 7);
SAMPLER2D(floodLamps, 8);

uniform vec4 filmFlood;   // the flood light's grid: xyz its origin, w its cell (world units; 0: none)

// The grid (film_flood.h): its size in cells, and its layers (y) laid FILM_FLOOD_TILES to an atlas row.
#define FILM_FLOOD_X 384
#define FILM_FLOOD_Y 64
#define FILM_FLOOD_Z 384
#define FILM_FLOOD_TILES 8

// One layer of the flood light at (x, z) in cells, bilinearly, by hand (within its tile).
vec3 filmFloodLayer(vec2 g, float y) {
    vec2 p = clamp(g, vec2(0.0, 0.0), vec2(float(FILM_FLOOD_X - 1), float(FILM_FLOOD_Z - 1)));
    ivec2 a = ivec2(floor(p));
    ivec2 b = min(a + ivec2(1, 1), ivec2(FILM_FLOOD_X - 1, FILM_FLOOD_Z - 1));
    vec2 f = p - vec2(a);
    int layer = int(y);
    ivec2 tile = ivec2((layer - (layer / FILM_FLOOD_TILES) * FILM_FLOOD_TILES) * FILM_FLOOD_X, (layer / FILM_FLOOD_TILES) * FILM_FLOOD_Z);
    vec3 c00 = texelFetch(floodLight, tile + ivec2(a.x, a.y), 0).rgb;
    vec3 c10 = texelFetch(floodLight, tile + ivec2(b.x, a.y), 0).rgb;
    vec3 c01 = texelFetch(floodLight, tile + ivec2(a.x, b.y), 0).rgb;
    vec3 c11 = texelFetch(floodLight, tile + ivec2(b.x, b.y), 0).rgb;
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
}

// The emitters' light at P: the grid, trilinearly.
vec3 filmFloodAt(vec3 P) {
    if (filmFlood.w <= 0.0) return vec3(0.0, 0.0, 0.0);
    vec3 g = (P - filmFlood.xyz) / filmFlood.w - 0.5;
    if (g.y < -1.0 || g.y > float(FILM_FLOOD_Y)) return vec3(0.0, 0.0, 0.0);
    float y = clamp(g.y, 0.0, float(FILM_FLOOD_Y - 1));
    float y0 = floor(y);
    float y1 = min(y0 + 1.0, float(FILM_FLOOD_Y - 1));
    return mix(filmFloodLayer(g.xz, y0), filmFloodLayer(g.xz, y1), y - y0);
}

// The close lamps (film_flood.h): the share of a lamp's light the grid leaves out near it, per pixel.
#define FILM_FLOOD_CLOSE_START 0.5
#define FILM_FLOOD_CLOSE_END 1.5
#define FILM_FLOOD_LAMP_TEXELS 7
#define FILM_FLOOD_LAMP_ROW 64

// The lamps listed in P's cell, each at P's own distance and through N: its intensity toward P (its faces'
// projected area), / (pi d^2), times the cosine at P and the flood's openness from it to this cell.
vec3 filmFloodClose(vec3 P, vec3 N) {
    if (filmFlood.w <= 0.0) return vec3(0.0, 0.0, 0.0);
    ivec3 c = ivec3(floor((P + N * (0.01 * filmFlood.w) - filmFlood.xyz) / filmFlood.w));
    if (c.x < 0 || c.y < 0 || c.z < 0 || c.x >= FILM_FLOOD_X || c.y >= FILM_FLOOD_Y || c.z >= FILM_FLOOD_Z) return vec3(0.0, 0.0, 0.0);
    ivec2 tile = ivec2((c.y - (c.y / FILM_FLOOD_TILES) * FILM_FLOOD_TILES) * FILM_FLOOD_X, (c.y / FILM_FLOOD_TILES) * FILM_FLOOD_Z);
    vec4 slots = texelFetch(floodClose, tile + c.xz, 0);
    float closeStart = FILM_FLOOD_CLOSE_START * filmFlood.w, closeEnd = FILM_FLOOD_CLOSE_END * filmFlood.w;
    float soft = 0.05 * filmFlood.w;   // a lamp is not a point: its light no more than at this distance
    vec3 sum = vec3(0.0, 0.0, 0.0);
    for (int i = 0; i < 4; i++) {
        float raw = i == 0 ? slots.x : i == 1 ? slots.y : i == 2 ? slots.z : slots.w;
        int code = int(raw * 65535.0 + 0.5);
        if (code < 16) continue;
        int lamp = code / 16 - 1;
        float open = float(code - (code / 16) * 16) / 15.0;
        ivec2 at = ivec2((lamp - (lamp / FILM_FLOOD_LAMP_ROW) * FILM_FLOOD_LAMP_ROW) * FILM_FLOOD_LAMP_TEXELS, lamp / FILM_FLOOD_LAMP_ROW);
        vec3 L = texelFetch(floodLamps, at, 0).xyz - P;
        float d = length(L);
        float share = 1.0 - smoothstep(closeStart, closeEnd, d);
        if (share <= 0.0 || d <= 0.0) continue;
        vec3 w = -L / d;   // from the lamp toward P
        vec3 intensity = texelFetch(floodLamps, at + ivec2(1, 0), 0).rgb * max(-w.x, 0.0)
                       + texelFetch(floodLamps, at + ivec2(2, 0), 0).rgb * max(w.x, 0.0)
                       + texelFetch(floodLamps, at + ivec2(3, 0), 0).rgb * max(-w.y, 0.0)
                       + texelFetch(floodLamps, at + ivec2(4, 0), 0).rgb * max(w.y, 0.0)
                       + texelFetch(floodLamps, at + ivec2(5, 0), 0).rgb * max(-w.z, 0.0)
                       + texelFetch(floodLamps, at + ivec2(6, 0), 0).rgb * max(w.z, 0.0);
        sum += intensity * (share * open * max(dot(N, -w), 0.0) / (3.14159265 * (d * d + soft * soft)));
    }
    return sum;
}

#include "sky_probe.sc"

void main() {
    ivec2 q = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, q, 0);
    vec4 direct = texelFetch(gDirect, q, 0);
    if (surface.w < 0.0) {
        pjv_FragData[0] = vec4(direct.rgb, 1.0);
        pjv_FragData[1] = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, q, 0).xyz);
    vec3 albedo = texelFetch(gAlbedo, q, 0).rgb;
    vec2 mat = filmUnpackMaterial(direct.a);
    vec3 V = normalize(pjvViewPosition() - P);

    // The sky's light: its radiance times its openness, over the cosine lobe.
    vec3 T, B;
    filmBasis(N, T, B);
    vec3 sky = pathSky(N) * filmFarVisibility(q, P, N, surface.w, N);
    const float ringSin = 0.766044, ringCos = 0.642788;   // 50 degrees off the normal
    for (int i = 0; i < 4; i++) {
        vec2 around = i == 0 ? vec2(1.0, 0.0) : i == 1 ? vec2(0.0, 1.0) : i == 2 ? vec2(-1.0, 0.0) : vec2(0.0, -1.0);
        vec3 d = normalize(N * ringCos + (T * around.x + B * around.y) * ringSin);
        sky += pathSky(d) * filmFarVisibility(q, P, N, surface.w, d);
    }
    sky /= 5.0;

    PjvBsdf bsdf = pjvBsdf(albedo, mat.x, mat.y);
    vec3 R = reflect(-V, N);
    vec3 mirrored = pathSky(R) * filmFarVisibility(q, P, N, surface.w, R);
    vec3 specular = pjvSpecularAlbedo(bsdf, max(dot(N, V), 0.0)) * mix(sky, mirrored, smoothstep(0.3, 0.9, mat.x));
    // Half a cell off the surface, so a wall reads the light on its own side more than the other's.
    vec3 flooded = filmFloodAt(P + N * 0.5 * filmFlood.w) + filmFloodClose(P, N);
    vec3 indirect = bsdf.diffuseAlbedo * (sky + flooded) + specular;
    if (filmView(FILM_VIEW_SKY)) indirect = sky + flooded;   // in lean mode: all the light but the sun

    pjv_FragData[0] = vec4(direct.rgb, 1.0);
    pjv_FragData[1] = vec4(indirect, 1.0);
}
