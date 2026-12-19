layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// display.frag -- the last pass, window: linear light to the screen.
//
//   post on (P):  chromatic aberration -> bloom (N) -> vignette (V) -> auto-exposure (E) -> grade (B)
//                 -> pjvDisplay -> film grain
//   post off:     pjvDisplay, the engine's neutral transform: tone curve, sRGB encoding, dither
//
// Every step of the post is in linear light, before the tone curve, and each is the identity when off,
// so with all three off the image is exactly the neutral one. The views (G) other than the image skip it:
// they are for reading one part of the light, which a look would only distort. Two steps sit outside the
// linear chain: the aberration is the lens's, so it comes first, on the image as it reaches the film; the
// grain is the film's, so it comes last, in display values, where its strength reads the same at every
// exposure.
// Inputs: 0 mbColor (the image, after the depth of field and the motion blur), 1 exposure, 2 bloomUp1 (bloom.sc: the sum of
// its five levels, half the window's resolution).

#include <pjv_compat.glsl>
#include <pjv_engine.sc>   // passTargetRes: the window's size
#include <pjv_color.sc>
#include <pjv_random.sc>   // pjvHash13: the grain

SAMPLER2D(mbColor, 0);
SAMPLER2D(exposure, 1);
SAMPLER2D(bloomUp1, 2);

uniform vec4 restirPost;      // x vignette strength (0 off), y grade on, z auto-exposure on, w seconds since last frame
uniform vec4 restirDenoise;   // z the view (0 the image)
uniform vec4 restirDof;       // y the bloom's share of the image (0: off)
uniform vec4 restirUpscale;   // x how much an upscaled image is sharpened (0: not at all)
uniform vec4 restirFilm;      // y the grain's strength (0: off), z its clumps' size, w the aberration at the corners (0: off);
                              // z and w in pixels at 1080 lines, scaled here to the window
uniform vec4 frameCount;      // x the frame index: the grain is new every frame

// The grade: a touch of contrast about middle grey, a touch of colour, and a slightly warm white.
#define GRADE_CONTRAST   1.08
#define GRADE_SATURATION 1.10
#define GRADE_WHITE      vec3(1.02, 1.0, 0.97)

// The image at uv. Drawn at the window's size, it is read texel for texel; smaller (a render scale under 1:
// ConstructedRenderer::renderScale), it is upscaled bilinearly -- by hand: it is a float target.
vec3 restirImage(vec2 uv, vec2 size) {
    if (abs(size.x - passTargetRes.x) < 0.5 && abs(size.y - passTargetRes.y) < 0.5) return texelFetch(mbColor, ivec2(uv * size), 0).rgb;
    vec2 pix = uv * size - 0.5;
    ivec2 base = ivec2(floor(pix));
    vec2 f = pix - floor(pix);
    ivec2 last = ivec2(size) - ivec2(1, 1);
    vec3 a = texelFetch(mbColor, clamp(base, ivec2(0, 0), last), 0).rgb;
    vec3 b = texelFetch(mbColor, clamp(base + ivec2(1, 0), ivec2(0, 0), last), 0).rgb;
    vec3 c = texelFetch(mbColor, clamp(base + ivec2(0, 1), ivec2(0, 0), last), 0).rgb;
    vec3 d = texelFetch(mbColor, clamp(base + ivec2(1, 1), ivec2(0, 0), last), 0).rgb;
    vec3 blend = mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
    // Sharpened against the four texels' mean, limited to their range so an edge gains no halo: an
    // upscale's softness taken back a little.
    vec3 mean = 0.25 * (a + b + c + d);
    vec3 lo = min(min(a, b), min(c, d)), hi = max(max(a, b), max(c, d));
    return clamp(blend + restirUpscale.x * (blend - mean) * 2.0, lo, hi);
}

// The image at uv, bilinearly, wherever uv falls between texels: the aberration's red and blue.
vec3 restirBilinear(vec2 uv, vec2 size) {
    vec2 pix = uv * size - 0.5;
    ivec2 base = ivec2(floor(pix));
    vec2 f = pix - floor(pix);
    ivec2 last = ivec2(size) - ivec2(1, 1);
    vec3 a = texelFetch(mbColor, clamp(base, ivec2(0, 0), last), 0).rgb;
    vec3 b = texelFetch(mbColor, clamp(base + ivec2(1, 0), ivec2(0, 0), last), 0).rgb;
    vec3 c = texelFetch(mbColor, clamp(base + ivec2(0, 1), ivec2(0, 0), last), 0).rgb;
    vec3 d = texelFetch(mbColor, clamp(base + ivec2(1, 1), ivec2(0, 0), last), 0).rgb;
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

// Lateral chromatic aberration: the lens bends red a little less than green and blue a little more, so
// away from the centre red lands outward and blue inward, growing with the square of the distance from
// the centre -- nothing at the middle, `pixels` (at 1080 lines) at the corners. Green is the image itself.
vec3 restirAberration(vec2 uv, vec2 size, float pixels) {
    vec3 c = restirImage(uv, size);
    vec2 d = uv - 0.5;
    vec2 aspect = vec2(size.x / size.y, 1.0);
    float r2 = dot(d * aspect, d * aspect) / dot(0.5 * aspect, 0.5 * aspect);   // 1 at a corner
    // The shift along d, in uv: `pixels` of 1080 at a corner, along the diagonal (uv's height is the screen's).
    vec2 shift = d * (r2 * (pixels / 1080.0) / length(0.5 * aspect));
    c.r = restirBilinear(uv + shift, size).r;
    c.b = restirBilinear(uv - shift, size).b;
    return c;
}

// Value noise over cells `cell` pixels wide, new each frame: the grain's clumps. Smooth within a cell
// (a quintic between hashed corners), so the grain is soft-edged blobs a little over a pixel, as film's
// dye clouds are, rather than a pixel's hard salt and pepper. Mean 0, roughly -0.5..0.5.
float restirGrainNoise(vec2 pixel, float cell, float seed) {
    vec2 p = pixel / cell;
    vec2 i = floor(p);
    vec2 f = p - i;
    f = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float a = pjvHash13(vec3(i, seed));
    float b = pjvHash13(vec3(i + vec2(1.0, 0.0), seed));
    float c = pjvHash13(vec3(i + vec2(0.0, 1.0), seed));
    float d = pjvHash13(vec3(i + vec2(1.0, 1.0), seed));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y) - 0.5;
}

// Film grain on the displayed colour: mostly in the luminance (a black-and-white grain), a quarter of it
// per channel (colour film's three layers), strongest in the midtones and fading to nothing at black and
// white -- the film's grain shows where its density is in the middle of its range.
vec3 restirGrain(vec3 shown, vec2 pixel, float strength, float cell) {
    float seed = mod(frameCount.x, 1024.0);
    float mono = restirGrainNoise(pixel, cell, seed);
    vec3 tint = vec3(restirGrainNoise(pixel, cell, seed + 1024.0),
                     restirGrainNoise(pixel, cell, seed + 2048.0),
                     restirGrainNoise(pixel, cell, seed + 3072.0));
    // Value noise is narrower than uniform: its spread is about a third of -0.5..0.5's, so scaled back up.
    vec3 n = mix(vec3(mono, mono, mono), tint, 0.25) * 2.5;
    float y = dot(shown, vec3(0.2126, 0.7152, 0.0722));
    float midtones = 4.0 * y * (1.0 - y);
    return clamp(shown + n * (strength * midtones), 0.0, 1.0);
}

void main() {
    vec2 size = vec2(textureSize(mbColor, 0));
    bool image = restirDenoise.z < 0.5;
    vec3 c = image && restirFilm.w > 0.0 ? restirAberration(v_texcoord0, size, restirFilm.w) : restirImage(v_texcoord0, size);
    if (image) {
        // The glow: the bloom's five levels, averaged, mixed in -- a share of the light moved, not added.
        if (restirDof.y > 0.0) c = mix(c, texture2D(bloomUp1, v_texcoord0).rgb * 0.2, restirDof.y);
        if (restirPost.x > 0.0) c *= pjvVignette(v_texcoord0, size.x / size.y, restirPost.x);
        if (restirPost.z > 0.5) c *= texelFetch(exposure, ivec2(0, 0), 0).x;
        if (restirPost.y > 0.5) c = pjvGrade(c, GRADE_CONTRAST, GRADE_SATURATION, GRADE_WHITE);
    }
    vec3 shown = pjvDisplay(c, 1.0, gl_FragCoord.xy);
    if (image && restirFilm.y > 0.0)
        shown = restirGrain(shown, gl_FragCoord.xy, restirFilm.y, max(restirFilm.z * passTargetRes.y / 1080.0, 1.0));
    pjv_FragColor = vec4(shown, 1.0);
}
