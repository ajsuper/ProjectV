layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// resolve.frag -- pass 14, window resolution: temporal accumulation of the reconstructed image. The
// G-buffer traces each render texel through the centre of a different one of the window pixels it covers
// every frame (2x2 of them, in turn), and the reconstruction rebuilds the window from each; this averages
// those four, and what noise the denoiser left.
//
//   * a pixel that did not move (its motion vector under a hundredth of a pixel, the camera still): its own
//     history is kept, held only loosely to this frame's 3x3 (FILM_CLIP_STILL spreads: a shadow sweeping over
//     still ground -- a cloud's, a rabbit's -- is taken at once; unheld, it crept in over 64 frames). A still view repeats the jitter's sixteen points, so it settles to their
//     average and stays. (Rejecting history whenever the hit changed surface threw it away every frame
//     wherever voxels are smaller than a pixel: the distant shimmer.)
//   * a pixel that moved -- the camera, or the object under it (gMotion: its chunk's own motion and the
//     camera's) -- reads its history where it was last frame, bilinearly, clamped into the colour range of
//     this frame's 3x3 neighbourhood (variance clipping, FILM_CLIP_MOVED spreads inside its range: drops what
//     was uncovered or changed -- the range alone kept the grass behind a rabbit on the rabbit's edges), and
//     held to 24 frames so changing light and moving things are not dragged along (16 until the island's
//     foliage boiled under a moving camera: a stable image is worth a little drag). (Before motion vectors a
//     still camera kept every pixel's history, and anything that moved smeared.)
//   * a still pixel that showed something moving last frame (the history's length is stored negative for
//     a pixel that moved) is what a moving thing just uncovered: its history is the thing, so it is clamped
//     too, and cut to 4 frames. Without this a body crossing a still view left a trail behind it.
//   * emitters moving (frameCount.w: a chunk that carries emissive voxels moved -- film.h): the light on what
//     stands still changes too, so every pixel's history is clamped to this frame's 3x3 and held to 24 frames;
//     kept whole, a lamp passing a wall left its light there.
//   * water and mirrors: what they show moves with neither the camera nor the surface (the waves move under
//     a still view; a reflection slides across its mirror as the camera does), so their history follows
//     the surface's motion only roughly. It is always clamped, and held to 8 frames on water (8 on a mirror
//     while the camera moves): the waves stay sharp, and a reflection does not trail.

// Inputs: 0 reconstructed; 1-7 the G-buffer (gPos 1, gDirect 4, gMotion 7); 8 resolved (last frame, this pass's own output).
// Output: rgb the colour, a its history length in frames (negative: something moved under it this frame,
// the camera still).

#include <pjv_compat.glsl>
#include "film_common.sc"

SAMPLER2D(reconstructed, 0);
SAMPLER2D(gPos, 1);
SAMPLER2D(gDirect, 4);
SAMPLER2D(gMotion, 7);
SAMPLER2D(resolved, 8);

#define FILM_CLIP_MOVED 1.25   // spreads: history that moved (the camera, or an object under it)
#define FILM_CLIP_STILL 2.5    // spreads: history that did not

// History held to this frame's mean +- k spreads, and inside its range.
vec3 filmClipHistory(vec3 history, vec3 lo, vec3 hi, vec3 mean, vec3 spread, float k) {
    return clamp(history, max(lo, mean - spread * k), min(hi, mean + spread * k));
}

void main() {
    ivec2 at = ivec2(gl_FragCoord.xy);
    vec3 current = texelFetch(reconstructed, at, 0).rgb;
    if (filmJitter.w > 0.5) {   // the first frame: no history yet
        pjv_FragColor = vec4(current, 1.0);
        return;
    }
    vec2 res = passTargetRes.xy;
    ivec2 last = ivec2(res) - ivec2(1, 1);

    // This frame's 3x3: its range, and its mean and spread (variance clipping: history is held to mean +- k x
    // the spread, inside the range). Tight where the history moved (an object's edge keeps none of what was
    // behind it); loose where it did not, so a still image keeps its history but a shadow sweeping over still
    // ground -- a cloud's, a rabbit's -- is taken at once instead of creeping in over 64 frames.
    vec3 lo = current, hi = current, sum = vec3(0.0, 0.0, 0.0), sumSq = vec3(0.0, 0.0, 0.0);
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            vec3 c = texelFetch(reconstructed, clamp(at + ivec2(x, y), ivec2(0, 0), last), 0).rgb;
            lo = min(lo, c);
            hi = max(hi, c);
            sum += c;
            sumSq += c * c;
        }
    vec3 mean = sum / 9.0;
    vec3 spread = sqrt(max(sumSq / 9.0 - mean * mean, vec3(0.0, 0.0, 0.0)));

    vec3 historyColour = vec3(0.0, 0.0, 0.0);
    float historyLength = 0.0;
    vec2 centre = (vec2(at) + 0.5) / res;
    // The motion of the nearest surface in the 3x3 render texels round this pixel: at a moving object's
    // edge the pixel follows the object, not the background behind it, so the object leaves no trail.
    vec2 renderRes = vec2(textureSize(gMotion, 0));
    ivec2 texel = min(ivec2(centre * renderRes), ivec2(renderRes) - ivec2(1, 1));
    vec2 motion = texelFetch(gMotion, texel, 0).xy;
    float nearest = 1e30;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            ivec2 q = clamp(texel + ivec2(x, y), ivec2(0, 0), ivec2(renderRes) - ivec2(1, 1));
            float d = texelFetch(gPos, q, 0).w;
            if (d >= 0.0 && d < nearest) {
                nearest = d;
                motion = texelFetch(gMotion, q, 0).xy;
            }
        }
    bool moved = frameCount.y > 0.5 || length(motion * res) > 0.01;
    float packed = texelFetch(gDirect, texel, 0).a;
    bool water = filmIsWater(packed);
    bool mirror = water || filmUnpackMaterial(packed).x >= FILM_MIRROR_GLOSSINESS;
    bool uncovered = false;
    if (!moved) {
        vec4 h = texelFetch(resolved, at, 0);
        historyColour = h.rgb;
        historyLength = abs(h.a);
        uncovered = h.a < 0.0 || water || frameCount.w > 0.5;   // emitters moving: the light on still things changes
    }
    if (!moved && !uncovered && historyLength > 0.0)
        historyColour = filmClipHistory(historyColour, lo, hi, mean, spread, FILM_CLIP_STILL);
    if (uncovered) {
        historyLength = min(historyLength, water ? 8.0 : frameCount.w > 0.5 ? 24.0 : 4.0);
        historyColour = filmClipHistory(historyColour, lo, hi, mean, spread, FILM_CLIP_MOVED);
    } else if (moved) {
        vec2 pix = (centre + motion) * res - 0.5;   // in texel-centre space
        float weight = 0.0;
        ivec2 base = ivec2(floor(pix));
        vec2 f = pix - floor(pix);
        for (int k = 0; k < 4; k++) {
            ivec2 o = ivec2(k & 1, k >> 1);
            ivec2 q = base + o;
            if (q.x < 0 || q.y < 0 || q.x > last.x || q.y > last.y) continue;
            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
            vec4 h = texelFetch(resolved, q, 0);
            historyColour += h.rgb * w;
            historyLength += abs(h.a) * w;
            weight += w;
        }
        if (weight > 1e-3) {
            historyColour /= weight;
            historyLength = min(historyLength / weight, water ? 8.0 : mirror ? 8.0 : 24.0);
            historyColour = filmClipHistory(historyColour, lo, hi, mean, spread, FILM_CLIP_MOVED);
        } else {
            historyLength = 0.0;
        }
    }

    float newLength = min(historyLength + 1.0, moved ? min(filmSettings.z, 24.0) : filmSettings.z);
    vec3 colour = historyLength > 0.0 ? mix(historyColour, current, 1.0 / newLength) : current;
    // Marked only under a still camera: a moving one moves every pixel, and its stopping uncovers nothing.
    bool objectMoved = frameCount.y < 0.5 && length(motion * res) > 0.01;
    pjv_FragColor = vec4(colour, objectMoved ? -newLength : newLength);
}
