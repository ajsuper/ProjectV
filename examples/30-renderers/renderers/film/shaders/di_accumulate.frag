$input v_color0
$input v_texcoord0

// di_accumulate.frag -- render resolution: the emitters' light (ReSTIR DI's estimate, gi_upsample's diRaw),
// averaged over a few frames on the surface. Kept apart from the sky's light (sky_accumulate: 32 frames) because
// an emitter can move: a lamp passing a wall, averaged that long, left its light trailing behind it.
//
// The history is found through the motion vectors and kept on the same surface, as the sky's is, then clamped to
// this frame's 3x3 neighbourhood of the raw estimate (its range, widened by a share of its mean: ReSTIR DI is
// already smooth, but not noiseless) -- what the light was a moment ago, unless it changed. Its length is held
// to FILM_DI_HISTORY frames, FILM_DI_HISTORY_MOVING while emitters move (frameCount.w), none after a restart.
//
// Inputs: 0 diAcc, 1 diAccPos (last frame: this pass's own framebuffer), 2 diRaw, 3 gPos, 4 gNormal, 5 gMotion.
// Outputs: diAcc (rgb the light, a the history's length), diAccPos (xyz the point).

#include <bgfx_shader.sh>
#include "film_common.sc"

SAMPLER2D(diAcc, 0);
SAMPLER2D(diAccPos, 1);
SAMPLER2D(diRaw, 2);
SAMPLER2D(gPos, 3);
SAMPLER2D(gNormal, 4);
SAMPLER2D(gMotion, 5);

#define FILM_DI_HISTORY        16.0
#define FILM_DI_HISTORY_MOVING 8.0   // the clamp keeps it from trailing
#define FILM_DI_CLAMP_SLACK    0.25   // the clamp's range widened by this share of the neighbourhood's mean

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    vec3 fresh = texelFetch(diRaw, p, 0).rgb;
    if (surface.w < 0.0) {
        gl_FragData[0] = vec4(0.0, 0.0, 0.0, 0.0);
        gl_FragData[1] = vec4(surface.xyz, 0.0);
        return;
    }
    vec3 P = surface.xyz;
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    float t = surface.w;
    vec2 res = passTargetRes.xy;
    ivec2 last = ivec2(res) - ivec2(1, 1);

    // This frame's neighbourhood: the range the history may keep.
    vec3 lo = fresh, hi = fresh, mean = vec3(0.0, 0.0, 0.0);
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            vec3 c = texelFetch(diRaw, clamp(p + ivec2(x, y), ivec2(0, 0), last), 0).rgb;
            lo = min(lo, c);
            hi = max(hi, c);
            mean += c;
        }
    mean /= 9.0;
    lo = max(lo - FILM_DI_CLAMP_SLACK * mean, vec3(0.0, 0.0, 0.0));
    hi = hi + FILM_DI_CLAMP_SLACK * mean;

    vec3 history = vec3(0.0, 0.0, 0.0);
    float histLen = 0.0;
    if (filmJitter.w < 0.5) {
        vec2 motion = texelFetch(gMotion, p, 0).xy;
        vec2 pix = ((vec2(p) + 0.5) / res + motion) * res - 0.5;
        ivec2 base = ivec2(floor(pix));
        vec2 f = pix - floor(pix);
        float weight = 0.0;
        for (int k = 0; k < 4; k++) {
            ivec2 o = ivec2(k & 1, k >> 1);
            ivec2 q = base + o;
            if (q.x < 0 || q.y < 0 || q.x > last.x || q.y > last.y) continue;
            vec4 h = texelFetch(diAcc, q, 0);
            if (h.a <= 0.0 || !filmSameSurface(texelFetch(diAccPos, q, 0).xyz, N, P, N, t)) continue;
            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
            history += h.rgb * w;
            histLen += h.a * w;
            weight += w;
        }
        if (weight > 1e-3) {
            history = clamp(history / weight, lo, hi);
            histLen /= weight;
        } else {
            histLen = 0.0;
        }
    }
    float cap = frameCount.w > 0.5 ? FILM_DI_HISTORY_MOVING : FILM_DI_HISTORY;
    float n = min(histLen + 1.0, cap);
    gl_FragData[0] = vec4(histLen > 0.0 ? mix(history, fresh, 1.0 / n) : fresh, n);
    gl_FragData[1] = vec4(P, 0.0);
}
