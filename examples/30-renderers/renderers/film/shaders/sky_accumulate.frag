$input v_color0
$input v_texcoord0

// sky_accumulate.frag -- pass 3, render resolution: the sky's light, averaged over frames on the surface.
//
// This frame's ray (sky_trace) is one sample of the hemisphere; the mean of many is the light. Each texel
// finds its history where it was last frame (the G-buffer's motion vectors: its chunk's motion and the
// camera's), bilinearly, keeping only the history texels whose stored point lies on this texel's surface
// (filmSameSurface: on its plane, near). What is kept is the history's mean and its length; the new sample
// joins with weight 1 / length, the length held to filmSky.y frames (FILM_SUN_MOVING_HISTORY while the sun
// moves: the bounce carries the sun's light; none after a jump or a restart).
//
// The history's light is last frame's FIRST FILTER LEVEL (skyHistory: sky_filter1's output), not this pass's own
// mean -- SVGF's feedback (Schied et al. 2017): each frame builds on an already smoothed history, so a texel
// settles in a few frames where averaging raw samples took dozens. Its length and point are this pass's own
// (skyAcc's a, skyAccPos).
//
// Inputs: 0 skyAcc, 1 skyAccPos (last frame's: this pass's own framebuffer), 2 skyRaw, 3 gPos, 4 gNormal,
// 5 gMotion, 6 skyHistory (sky_filter1's output, last frame's).
// Outputs: skyAcc (rgb the mean, a the history length), skyAccPos (xyz the point, w the bounce share's mean).

#include <bgfx_shader.sh>
#include "film_common.sc"

SAMPLER2D(skyAcc, 0);
SAMPLER2D(skyAccPos, 1);
SAMPLER2D(skyRaw, 2);
SAMPLER2D(gPos, 3);
SAMPLER2D(gNormal, 4);
SAMPLER2D(gMotion, 5);
SAMPLER2D(skyHistory, 6);

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    vec4 fresh = texelFetch(skyRaw, p, 0);
    if (surface.w < 0.0) {
        gl_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        gl_FragData[1] = vec4(surface.xyz, 0.0);
        return;
    }
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    float t = surface.w;

    vec3 mean = vec3(0.0, 0.0, 0.0);
    float bounce = 0.0;
    float histLen = 0.0;
    bool restart = filmJitter.w > 0.5 || frameCount.z > 1.5;
    if (!restart) {
        vec2 res = passTargetRes.xy;
        vec2 motion = texelFetch(gMotion, p, 0).xy;
        vec2 pix = (vec2(p) + 0.5) / res + motion;
        pix = pix * res - 0.5;
        ivec2 base = ivec2(floor(pix));
        vec2 f = pix - floor(pix);
        ivec2 last = ivec2(res) - ivec2(1, 1);
        float weight = 0.0;
        for (int k = 0; k < 4; k++) {
            ivec2 o = ivec2(k & 1, k >> 1);
            ivec2 q = base + o;
            if (q.x < 0 || q.y < 0 || q.x > last.x || q.y > last.y) continue;
            vec4 h = texelFetch(skyAcc, q, 0);
            vec4 hp = texelFetch(skyAccPos, q, 0);
            if (h.a <= 0.0 || !filmSameSurface(hp.xyz, N, P, N, t)) continue;
            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
            mean += texelFetch(skyHistory, q, 0).rgb * w;
            bounce += hp.w * w;
            histLen += h.a * w;
            weight += w;
        }
        if (weight > 1e-3) {
            mean /= weight;
            bounce /= weight;
            histLen /= weight;
        } else {
            histLen = 0.0;
        }
    }
    if (fresh.a < 0.0) {   // this texel's off frame (the checkerboard): its history carried as it is
        gl_FragData[0] = vec4(mean, histLen);
        gl_FragData[1] = vec4(P, bounce);
        return;
    }
    float cap = frameCount.z > 0.5 ? min(filmSky.y, FILM_SUN_MOVING_HISTORY) : filmSky.y;
    float n = min(histLen + 1.0, max(cap, 1.0));
    float a = histLen > 0.0 ? 1.0 / n : 1.0;
    gl_FragData[0] = vec4(mix(mean, fresh.rgb, a), n);
    gl_FragData[1] = vec4(P, mix(bounce, fresh.a, a));
}
