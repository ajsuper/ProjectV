layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[1];

// framegen.frag -- a generated frame's one pass of its own, render resolution (docs/plans/frame-generation.md):
// the last real frame's image warped to the camera's newest pose, for display_gen to put through the film chain.
//
// The camera uniforms are this frame's (pjvView*: the pose now) and the real frame's (pjvPrevView*: the gallery
// keeps the renderer's drawn camera at it). For each pixel y the real-frame texel x whose point lands on y is
// searched for: where(x) projects x's world point (gPos) through the camera now, plus its own motion carried on
// (gMotion less the camera's part, times filmFrameGen.x); x <- x + (y - where(x)) converges where the depth is
// smooth. Six starts (y, its first-order source, four neighbours at the motion's reach); converged answers
// compete on depth, the nearest in front; with none -- a disocclusion, or past the screen's edge -- the
// farthest candidate fills the hole, the background a disocclusion reveals.
//
// Inputs: 0 mbColor (the real frame's image, before the display chain), 1 gPos (xyz the point, w its distance,
// < 0 the sky), 2 gMotion (xy then - now, uv; z 1: drawn where the camera is, so it stays put on screen).
// Output: genColor -- rgb the image, a where each pixel was read its glow from (an offset, packed:
// display.sc's filmGenOffset).

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include "film_common.sc"

SAMPLER2D(mbColor, 0);
SAMPLER2D(gPos, 1);
SAMPLER2D(gMotion, 2);

uniform vec4 filmFrameGen;          // x the share of a real frame's interval to carry objects on, y 1 when
                                    // the real frame before (filmFrameGenPrev*) is known
uniform vec4 filmFrameGenPrevPos;   // xyz the camera's position at the real frame before
uniform vec4 filmFrameGenPrevDir;   // xyz its forward

#define FRAMEGEN_ITERATIONS 4
#define FRAMEGEN_CONVERGED 1.5      // pixels: a source this close to landing on y lands on it
#define FRAMEGEN_GLOW_TAPS 6        // the glow's source: the bright pixels' moves within FRAMEGEN_GLOW_REACH
#define FRAMEGEN_GLOW_REACH 32.0    // pixels

// Where the point the real frame shows at uv is in this frame (xy, uv) and how far it is (z; the sky 1e9).
//
// As uv plus its G-buffer texel's move between the two cameras -- not the texel's point projected: the G-buffer
// is half the resolution, so its texel's point lies up to two pixels from uv, and the search never converged on
// it. The move is smooth over a surface; the point's own position is not.
vec3 filmGenWhere(vec2 uv, vec2 res) {
    vec2 gres = vec2(textureSize(gPos, 0));
    ivec2 g = clamp(ivec2(uv * gres), ivec2(0, 0), ivec2(gres) - ivec2(1, 1));
    vec4 s = texelFetch(gPos, g, 0);
    bool inFront, wasInFront;
    if (s.w < 0.0) {
        // The sky: a direction, so only the camera's turn moves it.
        vec3 d = pjvPerspectiveRay(uv, res, pjvPrevViewDirection(), pjvPrevViewTanHalfFov());
        vec2 now = pjvPerspectiveUV(pjvViewPosition() + d * 1.0e6, res, pjvViewPosition(), pjvViewDirection(),
                                    pjvViewTanHalfFov(), inFront);
        return vec3(inFront ? now : vec2(-10.0, -10.0), 1.0e9);
    }
    // Drawn where the camera is (a tool in hand, gMotion.z): it stays where it is on screen.
    if (texelFetch(gMotion, g, 0).z > 0.5) return vec3(uv, s.w);
    vec2 now = pjvViewUV(s.xyz, res, inFront);
    vec2 atReal = pjvPrevViewUV(s.xyz, res, wasInFront);
    if (!inFront || !wasInFront) return vec3(-10.0, -10.0, s.w);
    vec2 moved = now - atReal;
    if (filmFrameGen.y > 0.0) {
        // Its own motion: the real frames' screen motion (then - now) less what the camera's move made of it.
        vec2 mv = texelFetch(gMotion, g, 0).xy;
        bool b;
        vec2 atBefore = pjvPerspectiveUV(s.xyz, res, filmFrameGenPrevPos.xyz, filmFrameGenPrevDir.xyz,
                                         pjvPrevViewTanHalfFov(), b);
        if (b && dot(mv, mv) > 0.0) moved -= filmFrameGen.x * (mv - (atBefore - atReal));
    }
    return vec3(uv + moved, s.w);
}

// The image at uv, bilinearly.
vec3 filmGenImage(vec2 uv, vec2 size) {
    vec2 pix = clamp(uv * size - 0.5, vec2(0.0, 0.0), size - vec2(1.0, 1.0));
    ivec2 i = ivec2(floor(pix));
    vec2 f = pix - vec2(i);
    ivec2 last = ivec2(size) - ivec2(1, 1);
    vec3 a = texelFetch(mbColor, clamp(i, ivec2(0, 0), last), 0).rgb;
    vec3 b = texelFetch(mbColor, clamp(i + ivec2(1, 0), ivec2(0, 0), last), 0).rgb;
    vec3 c = texelFetch(mbColor, clamp(i + ivec2(0, 1), ivec2(0, 0), last), 0).rgb;
    vec3 d = texelFetch(mbColor, clamp(i + ivec2(1, 1), ivec2(0, 0), last), 0).rgb;
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

void main() {
    vec2 res = passTargetRes.xy;
    vec2 y = gl_FragCoord.xy / res;
    vec3 here = filmGenWhere(y, res);
    vec2 offset = here.x > -1.0 ? here.xy - y : vec2(0.0, 0.0);
    float reach = clamp(length(offset * res) + 4.0, 4.0, 64.0) / res.y;

    vec2 best = y;
    float bestDepth = 1.0e30;
    vec2 bestMove = vec2(0.0, 0.0);
    bool found = false;
    vec2 fill = y;
    float fillDepth = -1.0;
    for (int k = 0; k < 6; k++) {
        vec2 x = k == 0 ? y : k == 1 ? y - offset
               : y + reach * vec2(k == 2 ? 1.0 : k == 3 ? -1.0 : 0.0, k == 4 ? 1.0 : k == 5 ? -1.0 : 0.0) * vec2(res.y / res.x, 1.0);
        vec3 w = filmGenWhere(x, res);
        if (w.x < -1.0) continue;
        // A neighbour moving as the surface already found does: the same surface, nothing nearer to find there.
        if (k >= 2 && found && length((w.xy - x - bestMove) * res) < 1.0) continue;
        for (int i = 0; i < FRAMEGEN_ITERATIONS; i++) {
            if (length((w.xy - y) * res) < 0.25) break;   // converged
            x = clamp(x + (y - w.xy), vec2(0.0, 0.0), vec2(1.0, 1.0));
            w = filmGenWhere(x, res);
            if (w.x < -1.0) break;
        }
        if (w.x < -1.0) continue;
        if (length((w.xy - y) * res) < FRAMEGEN_CONVERGED) {
            if (w.z < bestDepth) { best = x; bestDepth = w.z; bestMove = w.xy - x; found = true; }
        } else if (w.z > fillDepth) {
            fill = x;
            fillDepth = w.z;
        }
    }
    vec2 source = found ? best : fillDepth >= 0.0 ? fill : clamp(y - offset, vec2(0.0, 0.0), vec2(1.0, 1.0));
    // The glow's source. display_gen reads the real frame's bloom, not warped, so it is told where from (in a,
    // as an offset). Not this pixel's own source: a halo pixel is the background's, which moves less than the
    // nearer lamp that casts it, and the glow tore off the lamp's edge. The bright pixels round the source, their
    // moves weighed by their brightness: the glow goes where what makes it goes.
    vec2 glowMove = vec2(0.0, 0.0);
    float glowWeight = 0.0;
    vec2 imageSize = vec2(textureSize(mbColor, 0));
    for (int i = 0; i < FRAMEGEN_GLOW_TAPS; i++) {
        float r = sqrt((float(i) + 0.5) / float(FRAMEGEN_GLOW_TAPS)) * FRAMEGEN_GLOW_REACH;
        float a = float(i) * 2.39996323;
        vec2 x = clamp(source + vec2(cos(a), sin(a)) * r / res, vec2(0.0, 0.0), vec2(1.0, 1.0));
        vec3 w = filmGenWhere(x, res);
        if (w.x < -1.0) continue;
        vec3 c = texelFetch(mbColor, clamp(ivec2(x * imageSize), ivec2(0, 0), ivec2(imageSize) - ivec2(1, 1)), 0).rgb;
        float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
        l *= l;   // the brightest lead
        glowMove += (w.xy - x) * l;
        glowWeight += l;
    }
    vec2 glowSource = glowWeight > 0.0 ? y - glowMove / glowWeight : source;
    // a: the glow's source as an offset in pixels (12 bits an axis, sixteenths, +-128 px).
    vec2 moved = clamp((glowSource - y) * res * 16.0, vec2(-2047.0, -2047.0), vec2(2047.0, 2047.0));
    vec2 q = floor(moved + 0.5) + 2048.0;
    pjv_FragData[0] = vec4(filmGenImage(source, vec2(textureSize(mbColor, 0))), q.x * 4096.0 + q.y);
}
