$input v_color0
$input v_texcoord0

// stereo.frag -- headsets only (film::addStereoPass adds it; the gallery's film has no such pass), window
// resolution, between reconstruct and resolve: this eye's reconstructed image with the other eye's resolved
// one blended in wherever both eyes see the same surface (docs/plans/xr.md, S1).
//
// The eyes are 64 mm apart and see nearly the same surfaces at the same moment, and what film computes about
// a surface -- the sun, the sky, the emitters, the contact shadow -- does not depend on where it is seen from.
// So each eye's TAA takes the other eye's accumulated image as a second sample: twice the samples behind every
// pixel. The other image is the second eye's from this frame for the first eye drawn, the first's from last
// frame (through the camera it was drawn from) for the first: either way already resolved, so it is a clean
// sample, not another noisy one.
//
// Per pixel: the surface point -- this pixel's own ray at the distance the G-buffer found under it, sharper
// than the G-buffer texel's centre -- projected into the other eye's camera; its colour there kept only where
// the other eye's G-buffer saw the same surface (its distance to that point within FILM_STEREO_TOLERANCE),
// weighed by how settled the other eye's history is, and less on glossy surfaces, whose reflection differs
// between the eyes; none on water and mirrors. Sky passes through.
//
// Inputs (resourceTexturesIDs, each by itself): 0 reconstructed, 1 gPos, 2 the other eye's resolved, 3 the
// other eye's gPos, 4 gDirect. The other eye's two are its textures, aliased in by film::linkStereo.
// Output: the colour resolve reads in place of reconstructed.

#include <bgfx_shader.sh>
#include "film_common.sc"

SAMPLER2D(reconstructed, 0);
SAMPLER2D(gPos, 1);
SAMPLER2D(otherResolved, 2);
SAMPLER2D(otherPos, 3);
SAMPLER2D(gDirect, 4);

uniform vec4 filmStereo;        // x 1 on, y the most of the other eye taken (0..1), z frames of its history it takes to be
                                // trusted, w the other eye's foveation (CameraView::foveation)
uniform vec4 filmOtherPos;      // the other eye's camera, as it drew the image read: xyz its position
uniform vec4 filmOtherDir;      // xyz forward
uniform vec4 filmOtherUp;       // xyz up
uniform vec4 filmOtherFrustum;  // the tangents to its image's left, right, top and bottom edges

#define FILM_STEREO_TOLERANCE 0.03   // of the distance: the other eye's surface is this one within 3%

// The other eye's resolved colour at uv, and its history length. Catmull-Rom (16 texels), not bilinear: the
// eyes take from each other every frame, so a softening resample would compound -- bilinear did, visibly. The
// colour is held to its 2x2's range, so the kernel's negative lobes cannot ring.
float filmCatmullRom(float x) {
    x = abs(x);
    return x < 1.0 ? 1.5 * x * x * x - 2.5 * x * x + 1.0 : x < 2.0 ? -0.5 * x * x * x + 2.5 * x * x - 4.0 * x + 2.0 : 0.0;
}

vec4 filmOtherColour(vec2 uv) {
    ivec2 size = textureSize(otherResolved, 0);
    vec2 p = uv * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(p));
    vec2 f = p - floor(p);
    vec3 sum = vec3(0.0, 0.0, 0.0);
    float weights = 0.0, history = 0.0;
    vec3 lo = vec3(1e30, 1e30, 1e30), hi = vec3(-1e30, -1e30, -1e30);
    for (int y = -1; y <= 2; y++)
        for (int x = -1; x <= 2; x++) {
            ivec2 q = clamp(base + ivec2(x, y), ivec2(0, 0), size - ivec2(1, 1));
            vec4 c = texelFetch(otherResolved, q, 0);
            float w = filmCatmullRom(float(x) - f.x) * filmCatmullRom(float(y) - f.y);
            sum += c.rgb * w;
            weights += w;
            if (x >= 0 && x <= 1 && y >= 0 && y <= 1) {
                lo = min(lo, c.rgb);
                hi = max(hi, c.rgb);
                history += abs(c.a) * 0.25;
            }
        }
    return vec4(clamp(sum / weights, lo, hi), history);
}

void main() {
    ivec2 at = ivec2(gl_FragCoord.xy);
    vec3 current = texelFetch(reconstructed, at, 0).rgb;
    gl_FragColor = vec4(current, 1.0);
    if (filmStereo.x < 0.5) return;

    vec2 res = passTargetRes.xy;
    vec2 uv = (vec2(at) + 0.5) / res;
    ivec2 gSize = textureSize(gPos, 0);
    ivec2 texel = min(ivec2(uv * vec2(gSize)), gSize - ivec2(1, 1));
    vec4 surface = texelFetch(gPos, texel, 0);
    if (surface.w < 0.0) return;   // sky

    float packed = texelFetch(gDirect, texel, 0).a;
    float gloss = filmUnpackMaterial(packed).x;
    if (filmIsWater(packed) || gloss >= FILM_MIRROR_GLOSSINESS) return;

    // The point this pixel sees: its own ray at the G-buffer's distance.
    vec3 P = pjvViewPosition() + pjvViewRayDirection(uv, res) * surface.w;

    // Where the other eye saw it, and whether it saw this surface there or something in front of it.
    PjvCameraBasis other = pjvCameraBasisUp(filmOtherDir.xyz, filmOtherUp.xyz);
    bool inFront;
    vec2 otherUV = pjvFrustumUV(P, filmOtherPos.xyz, other, filmOtherFrustum, filmStereo.w, inFront);
    if (!inFront || otherUV.x <= 0.0 || otherUV.y <= 0.0 || otherUV.x >= 1.0 || otherUV.y >= 1.0) return;
    ivec2 oSize = textureSize(otherPos, 0);
    vec4 otherSurface = texelFetch(otherPos, min(ivec2(otherUV * vec2(oSize)), oSize - ivec2(1, 1)), 0);
    float distance = length(P - filmOtherPos.xyz);
    if (otherSurface.w < 0.0 || abs(otherSurface.w - distance) > FILM_STEREO_TOLERANCE * distance) return;

    vec4 seen = filmOtherColour(otherUV);
    float settled = clamp(seen.a / max(filmStereo.z, 1.0), 0.0, 1.0);
    float weight = filmStereo.y * settled * (1.0 - smoothstep(0.3, 0.7, gloss));
    gl_FragColor = vec4(mix(current, seen.rgb, weight), 1.0);
}
