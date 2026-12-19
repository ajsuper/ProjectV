layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// di_sample.frag -- pass 2c, the lighting grid: the emitters' light, ReSTIR DI's candidates and temporal reuse
// (Bitterli et al. 2020; plan D13), for this frame's visible point of the texel's block (filmGiTexel). No ray: the
// visibility is gi_spatial's.
//
// filmLights.z candidates, each a light drawn in proportion to its power (di_light.sc's alias table), resampled
// by the target -- the luminance of what it would give this point unshadowed (filmLightContribution) -- over
// its draw's probability. Then last frame's final reservoir (gi_spatial's, its visibility applied: a light
// that was blocked there comes back with W 0), found through the motion vectors and kept on the same surface,
// its M held to filmRestir.z (4 while the sun moves; none after a restart).
//
// A reservoir: x the light's index (-1 none), y W, z M. The light is where it is, so the index is all a
// neighbour or the next frame needs to judge it.
//
// Inputs: 0 diFinal, 1 diFinalPos (last frame: gi_spatial's), 2 gPos, 3 gNormal, 4 gMotion, 5 emitters.
// Output: diRes.

#include <pjv_compat.glsl>
#include <pjv_scene.sc>
#include <pjv_random.sc>      // pjvHashSeed, pjvRandomUnit
#include "film_common.sc"

SAMPLER2D(diFinal, 0);
SAMPLER2D(diFinalPos, 1);
SAMPLER2D(gPos, 2);
SAMPLER2D(gNormal, 3);
SAMPLER2D(gMotion, 4);
SAMPLER2D(emitters, 5);
#include "di_light.sc"

uniform vec4 filmRestir;   // z M's cap

#define FILM_DI_MAX_CANDIDATES 16

void main() {
    ivec2 g = ivec2(gl_FragCoord.xy);
    ivec2 renderSize = ivec2(textureSize(gPos, 0));
    ivec2 p = filmGiTexel(g, renderSize);
    vec4 surface = texelFetch(gPos, p, 0);
    if (surface.w < 0.0 || filmLights.x < 0.5) {
        pjv_FragColor = vec4(-1.0, 0.0, 0.0, 0.0);
        return;
    }
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    float t = surface.w;
    uint state = pjvHashSeed(uvec3(uvec2(g) + uvec2(0u, 7777u), uint(mod(frameCount.x, 16777216.0))));

    float chosen = -1.0;
    float chosenTarget = 0.0;
    float wSum = 0.0;
    float M = 0.0;
    int count = int(min(filmLights.z, float(FILM_DI_MAX_CANDIDATES)));
    for (int k = 0; k < FILM_DI_MAX_CANDIDATES; k++) {
        if (k >= count) break;
        int index = filmLightPick(pjvRandomUnit(state));
        FilmLight l = filmLightAt(index);
        float target = filmLightTargetAt(l, P, N);
        float pdf = l.power / max(filmLights.y, 1e-12);
        float w = pdf > 0.0 ? target / pdf : 0.0;
        wSum += w;
        M += 1.0;
        if (w > 0.0 && pjvRandomUnit(state) * wSum < w) { chosen = float(index); chosenTarget = target; }
    }

    // Last frame's, on this surface.
    bool restart = filmJitter.w > 0.5 || frameCount.z > 1.5;
    if (!restart) {
        vec2 res = passTargetRes.xy;   // the lighting grid's
        vec2 motion = texelFetch(gMotion, p, 0).xy;
        // The texel the motion lands on, or the nearest of its 3x3 on this surface (gi_sample's).
        ivec2 centre = ivec2(floor(((vec2(p) + 0.5) / vec2(renderSize) + motion) * res));
        ivec2 q = ivec2(-1, -1);
        float best = 1e30;
        for (int k = 0; k < 9; k++) {
            ivec2 o = centre + ivec2(k % 3 - 1, k / 3 - 1);
            if (o.x < 0 || o.y < 0 || o.x >= int(res.x) || o.y >= int(res.y)) continue;
            vec4 formed = texelFetch(diFinalPos, o, 0);
            float light = texelFetch(diFinal, o, 0).x;
            if (formed.w < 0.0 || light < 0.0 || light >= filmLights.x) continue;
            if (!filmSameSurfaceGi(formed.xyz, filmUnpackDir(formed.w), P, N, t)) continue;
            float d = distance(formed.xyz, P) * (k == 4 ? 0.5 : 1.0);
            if (d < best) { best = d; q = o; }
        }
        if (q.x >= 0) {
            vec4 h = texelFetch(diFinal, q, 0);
            {
                float cap = frameCount.z > 0.5 ? min(filmRestir.z, 4.0) : filmRestir.z;
                float m = min(h.z, cap);
                float target = filmLightTargetAt(filmLightAt(int(h.x)), P, N);
                float w = target * h.y * m;
                wSum += w;
                M += m;
                if (w > 0.0 && pjvRandomUnit(state) * wSum < w) { chosen = h.x; chosenTarget = target; }
            }
        }
    }
    float W = chosen >= 0.0 && chosenTarget > 0.0 ? wSum / (M * chosenTarget) : 0.0;
    pjv_FragColor = vec4(chosen, W, M, 0.0);
}
