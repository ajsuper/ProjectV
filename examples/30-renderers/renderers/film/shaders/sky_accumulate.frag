layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[3];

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
// The emitters' light is accumulated here too, through the same reprojection (it was di_accumulate, a pass of its
// own reading the same surfaces): its own history, held to FILM_DI_HISTORY frames. While emitters move
// (frameCount.w) it is clamped to this frame's 3x3 of its raw estimate (its range, widened by
// FILM_DI_CLAMP_SLACK of its mean) and held to FILM_DI_HISTORY_MOVING -- short and clamped, so a moving lamp
// leaves no trail; none after a restart. Otherwise it is not clamped: what a still lamp casts on a surface does
// not change as the camera moves, and the clamp to a noisy estimate's range kept the noise (it never settled).
//
// Inputs: 0 skyAcc, 1 skyAccPos, 2 diAcc (last frame's: this pass's own framebuffer), 3 skyRaw, 4 gPos,
// 5 gNormal, 6 gMotion, 7 skyHistory (sky_filter1's output, last frame's), 8 diRaw (gi_upsample's).
// Outputs: skyAcc (rgb the mean, a the history length), skyAccPos (xyz the point, w the bounce share's mean),
// diAcc (rgb the emitters' light, a its history length).

#include <pjv_compat.glsl>
#include "film_common.sc"

SAMPLER2D(skyAcc, 0);
SAMPLER2D(skyAccPos, 1);
SAMPLER2D(diAcc, 2);
SAMPLER2D(skyRaw, 3);
SAMPLER2D(gPos, 4);
SAMPLER2D(gNormal, 5);
SAMPLER2D(gMotion, 6);
SAMPLER2D(skyHistory, 7);
SAMPLER2D(diRaw, 8);

#define FILM_DI_HISTORY        64.0
#define FILM_DI_HISTORY_MOVING 12.0   // the clamp keeps it from trailing
#define FILM_DI_CLAMP_SLACK    0.25

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    vec4 fresh = texelFetch(skyRaw, p, 0);
    if (surface.w < 0.0) {
        pjv_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        pjv_FragData[1] = vec4(surface.xyz, 0.0);
        pjv_FragData[2] = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    float t = surface.w;

    vec3 mean = vec3(0.0, 0.0, 0.0);
    float bounce = 0.0;
    float histLen = 0.0;
    vec3 diHistory = vec3(0.0, 0.0, 0.0);
    float diLen = 0.0;
    bool restart = filmJitter.w > 0.5 || frameCount.z > 1.5;   // the sky's: also a new sun
    if (filmJitter.w < 0.5) {   // the emitters' history survives a new sun
        vec2 res = passTargetRes.xy;
        vec2 motion = texelFetch(gMotion, p, 0).xy;
        vec2 pix = (vec2(p) + 0.5) / res + motion;
        pix = pix * res - 0.5;
        ivec2 base = ivec2(floor(pix));
        vec2 f = pix - floor(pix);
        ivec2 last = ivec2(res) - ivec2(1, 1);
        float weight = 0.0;
        float diWeight = 0.0;
        for (int k = 0; k < 4; k++) {
            ivec2 o = ivec2(k & 1, k >> 1);
            ivec2 q = base + o;
            if (q.x < 0 || q.y < 0 || q.x > last.x || q.y > last.y) continue;
            vec4 hp = texelFetch(skyAccPos, q, 0);
            if (!filmSameSurface(hp.xyz, N, P, N, t)) continue;
            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
            vec4 h = texelFetch(skyAcc, q, 0);
            if (!restart && h.a > 0.0) {
                mean += texelFetch(skyHistory, q, 0).rgb * w;
                bounce += hp.w * w;
                histLen += h.a * w;
                weight += w;
            }
            vec4 d = texelFetch(diAcc, q, 0);
            if (d.a > 0.0) {
                diHistory += d.rgb * w;
                diLen += d.a * w;
                diWeight += w;
            }
        }
        if (weight > 1e-3) {
            mean /= weight;
            bounce /= weight;
            histLen /= weight;
        } else {
            histLen = 0.0;
        }
        if (diWeight > 1e-3) {
            diHistory /= diWeight;
            diLen /= diWeight;
        } else {
            diLen = 0.0;
        }
    }

    // The emitters' light: its history clamped to this frame's neighbourhood, then this frame's joined.
    vec3 diFresh = texelFetch(diRaw, p, 0).rgb;
    if (diLen > 0.0 && frameCount.w > 0.5) {
        ivec2 lastTexel = ivec2(passTargetRes.xy) - ivec2(1, 1);
        vec3 lo = diFresh, hi = diFresh, around = vec3(0.0, 0.0, 0.0);
        for (int y = -1; y <= 1; y++)
            for (int x = -1; x <= 1; x++) {
                vec3 c = texelFetch(diRaw, clamp(p + ivec2(x, y), ivec2(0, 0), lastTexel), 0).rgb;
                lo = min(lo, c);
                hi = max(hi, c);
                around += c;
            }
        around /= 9.0;
        diHistory = clamp(diHistory, max(lo - FILM_DI_CLAMP_SLACK * around, vec3(0.0, 0.0, 0.0)), hi + FILM_DI_CLAMP_SLACK * around);
    }
    float diN = min(diLen + 1.0, frameCount.w > 0.5 ? FILM_DI_HISTORY_MOVING : FILM_DI_HISTORY);
    pjv_FragData[2] = vec4(diLen > 0.0 ? mix(diHistory, diFresh, 1.0 / diN) : diFresh, diN);
    float cap = frameCount.z > 0.5 ? min(filmSky.y, FILM_SUN_MOVING_HISTORY) : filmSky.y;
    float n = min(histLen + 1.0, max(cap, 1.0));
    float a = histLen > 0.0 ? 1.0 / n : 1.0;
    pjv_FragData[0] = vec4(mix(mean, fresh.rgb, a), n);
    pjv_FragData[1] = vec4(P, mix(bounce, fresh.a, a));
}
