// display.sc -- display.frag and display_gen.frag: the last pass, window: the film chain (plan D7), in a camera's order -- what the lens does
// to the light, the film's scatter, the film's response, its grain.
//
//   1 lens       barrel distortion and lateral chromatic aberration: where each colour of the image is read
//   2 halation   light scattered back through the film base: a tight red-orange glow round what is bright
//   3 bloom      the lens's wide glow, a share of the light moved (bloom.sc)
//   4 vignette   darker and a little warmer towards the corners
//   5 exposure   auto (exposure.frag)
//   6 print      a cinema print stock, in place of the engine's neutral curve: a sigmoid in log exposure --
//                deep, slightly cool blacks, contrast through the mids, a long shoulder -- applied per channel,
//                so highlights lose their saturation as they burn out; colour in the mids, a split tone
//                (shadows towards teal, highlights towards amber); then sRGB and the dither
//   7 grain      in display values, strongest at mid-grey
//
// Each is the identity when off. The views (G) other than the image skip it all: pjvDisplay alone.
//
// Inputs: 0 mbColor (after the depth of field and the motion blur), 1 exposure, 2 bloomUp1 (the bloom's
// five levels), 3 bloomDown1 and 4 bloomDown2 (half and quarter resolution: the halation's two small blurs).

#include <pjv_compat.glsl>
#include <pjv_engine.sc>   // passTargetRes: the window's size
#include <pjv_color.sc>
#include <pjv_random.sc>   // pjvHash13: the grain

// The image: mbColor, or a generated frame's (display_gen.frag: genColor).
#ifndef FILM_DISPLAY_IMAGE
#define FILM_DISPLAY_IMAGE mbColor
#endif
#define FILM_SAMPLER2D(name, slot) SAMPLER2D(name, slot)   // through a macro, so FILM_DISPLAY_IMAGE expands first
FILM_SAMPLER2D(FILM_DISPLAY_IMAGE, 0);
SAMPLER2D(exposure, 1);
SAMPLER2D(bloomUp1, 2);
SAMPLER2D(bloomDown1, 3);
SAMPLER2D(bloomDown2, 4);

uniform vec4 filmPost;      // x vignette strength (0 off), y the print stock on (off: pjvDisplay's neutral curve), z auto-exposure on
uniform vec4 filmDenoise;   // z the view (0 the image)
uniform vec4 filmDof;       // y the bloom's share of the image (0: off)
uniform vec4 filmUpscale;   // x how much an upscaled image is sharpened (0: not at all)
uniform vec4 filmLens;      // y the grain's strength (0: off), z its clumps' size, w the aberration at the corners (0: off);
                            // z and w in pixels at 1080 lines, scaled here to the window
uniform vec4 filmPrint;     // x the print's contrast (its sigmoid's slope per stop), y the split tone's strength,
                            // z the halation's strength (0: off), w the barrel distortion (0: none)
uniform vec4 frameCount;    // x the frame index: the grain is new every frame

// The image at uv. Drawn at the window's size, it is read texel for texel; smaller (a render scale under 1:
// ConstructedRenderer::renderScale), it is upscaled bilinearly -- by hand: it is a float target.
vec3 filmImage(vec2 uv, vec2 size) {
    if (abs(size.x - passTargetRes.x) < 0.5 && abs(size.y - passTargetRes.y) < 0.5) return texelFetch(FILM_DISPLAY_IMAGE, ivec2(uv * size), 0).rgb;
    vec2 pix = uv * size - 0.5;
    ivec2 base = ivec2(floor(pix));
    vec2 f = pix - floor(pix);
    ivec2 last = ivec2(size) - ivec2(1, 1);
    vec3 a = texelFetch(FILM_DISPLAY_IMAGE, clamp(base, ivec2(0, 0), last), 0).rgb;
    vec3 b = texelFetch(FILM_DISPLAY_IMAGE, clamp(base + ivec2(1, 0), ivec2(0, 0), last), 0).rgb;
    vec3 c = texelFetch(FILM_DISPLAY_IMAGE, clamp(base + ivec2(0, 1), ivec2(0, 0), last), 0).rgb;
    vec3 d = texelFetch(FILM_DISPLAY_IMAGE, clamp(base + ivec2(1, 1), ivec2(0, 0), last), 0).rgb;
    vec3 blend = mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
    // Sharpened against the four texels' mean, limited to their range so an edge gains no halo: an
    // upscale's softness taken back a little.
    vec3 mean = 0.25 * (a + b + c + d);
    vec3 lo = min(min(a, b), min(c, d)), hi = max(max(a, b), max(c, d));
    return clamp(blend + filmUpscale.x * (blend - mean) * 2.0, lo, hi);
}

// The image at uv, bilinearly, wherever uv falls between texels: the aberration's red and blue.
vec3 filmBilinear(vec2 uv, vec2 size) {
    vec2 pix = uv * size - 0.5;
    ivec2 base = ivec2(floor(pix));
    vec2 f = pix - floor(pix);
    ivec2 last = ivec2(size) - ivec2(1, 1);
    vec3 a = texelFetch(FILM_DISPLAY_IMAGE, clamp(base, ivec2(0, 0), last), 0).rgb;
    vec3 b = texelFetch(FILM_DISPLAY_IMAGE, clamp(base + ivec2(1, 0), ivec2(0, 0), last), 0).rgb;
    vec3 c = texelFetch(FILM_DISPLAY_IMAGE, clamp(base + ivec2(0, 1), ivec2(0, 0), last), 0).rgb;
    vec3 d = texelFetch(FILM_DISPLAY_IMAGE, clamp(base + ivec2(1, 1), ivec2(0, 0), last), 0).rgb;
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

// Lateral chromatic aberration: the lens bends red a little less than green and blue a little more, so
// away from the centre red lands outward and blue inward, growing with the square of the distance from
// the centre -- nothing at the middle, `pixels` (at 1080 lines) at the corners. Green is `c`, the image.
vec3 filmAberration(vec3 c, vec2 uv, vec2 size, float pixels) {
    vec2 d = uv - 0.5;
    vec2 aspect = vec2(size.x / size.y, 1.0);
    float r2 = dot(d * aspect, d * aspect) / dot(0.5 * aspect, 0.5 * aspect);   // 1 at a corner
    // The shift along d, in uv: `pixels` of 1080 at a corner, along the diagonal (uv's height is the screen's).
    vec2 shift = d * (r2 * (pixels / 1080.0) / length(0.5 * aspect));
    c.r = filmBilinear(uv + shift, size).r;
    c.b = filmBilinear(uv - shift, size).b;
    return c;
}

// Value noise over cells `cell` pixels wide, new each frame: the grain's clumps. Smooth within a cell
// (a quintic between hashed corners), so the grain is soft-edged blobs a little over a pixel, as film's
// dye clouds are, rather than a pixel's hard salt and pepper. Mean 0, roughly -0.5..0.5.
float filmGrainNoise(vec2 pixel, float cell, float seed) {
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
vec3 filmGrain(vec3 shown, vec2 pixel, float strength, float cell) {
#ifdef FILM_DISPLAY_GENERATED
    float seed = mod(frameCount.x + 512.0, 1024.0);   // a generated frame's grain is its own, not the real frame's
#else
    float seed = mod(frameCount.x, 1024.0);
#endif
    float mono = filmGrainNoise(pixel, cell, seed);
    vec3 tint = vec3(filmGrainNoise(pixel, cell, seed + 1024.0),
                     filmGrainNoise(pixel, cell, seed + 2048.0),
                     filmGrainNoise(pixel, cell, seed + 3072.0));
    // Value noise is narrower than uniform: its spread is about a third of -0.5..0.5's, so scaled back up.
    vec3 n = mix(vec3(mono, mono, mono), tint, 0.25) * 2.5;
    float y = dot(shown, vec3(0.2126, 0.7152, 0.0722));
    float midtones = 4.0 * y * (1.0 - y);
    return clamp(shown + n * (strength * midtones), 0.0, 1.0);
}

// Barrel distortion: the image read from further out the further from the centre, so straight lines bow
// outward a little. Zoomed in by the corner's own factor, so the corners read inside the image.
vec2 filmDistort(vec2 uv, vec2 size, float k) {
    vec2 aspect = vec2(size.x / size.y, 1.0);
    vec2 d = (uv - 0.5) * aspect;
    float r2 = dot(d, d) / dot(0.5 * aspect, 0.5 * aspect);   // 1 at a corner
    return 0.5 + (uv - 0.5) * (1.0 + k * r2) / (1.0 + k);
}

// Halation: the bright parts of two small blurs of the image (half and quarter resolution), less what the
// image itself has there, so the glow lies round a highlight rather than on it; tinted red-orange (the
// base's scatter reaches the red layer first). In exposed units: `exposure` is the auto-exposure's factor.
#define FILM_HALATION_TINT vec3(1.0, 0.32, 0.08)
#define FILM_HALATION_FROM 0.9    // exposed luminance where it starts
vec3 filmHighlight(vec3 c) {
    float l = pjvLuminance(c);
    return c * smoothstep(FILM_HALATION_FROM, FILM_HALATION_FROM * 4.0, l);
}
vec3 filmHalation(vec2 uv, vec3 image, float exposed, float strength) {
    vec3 blur = 0.5 * (texture2D(bloomDown1, uv).rgb + texture2D(bloomDown2, uv).rgb) * exposed;
    vec3 glow = max(filmHighlight(blur) - filmHighlight(image * exposed), vec3(0.0, 0.0, 0.0));
    return FILM_HALATION_TINT * pjvLuminance(glow) * strength / exposed;
}

// The print stock: a logistic in log2 exposure about mid-grey -- symmetric in stops, so the toe is as long
// as the shoulder, both soft -- landing mid-grey at FILM_PRINT_GREY, black at a hair above 0 with a cool
// cast, white approached and never reached. Partly per channel (FILM_PRINT_PER_CHANNEL): a channel nearer
// its shoulder is compressed more, so a bright saturated light slides towards white as film's does; the
// rest is the curve on the luminance, the hue kept -- per channel alone, an S-curve this steep pushed every
// mid-toned colour's saturation up with it (the greens went neon).
#define FILM_PRINT_GREY  0.17
#define FILM_PRINT_BLACK vec3(0.010, 0.013, 0.016)   // the print's density floor: deep, a little cool
#define FILM_PRINT_PER_CHANNEL 0.6
float filmPrintCurve(float x, float slope) {
    float e = log2(max(x, 1e-6) / 0.18);
    float bias = log(FILM_PRINT_GREY / (1.0 - FILM_PRINT_GREY));
    return 1.0 / (1.0 + exp(-(slope * e + bias)));
}
vec3 filmPrintStock(vec3 c, float slope, float split) {
    c = max(c, vec3(0.0, 0.0, 0.0));
    vec3 channels = vec3(filmPrintCurve(c.r, slope), filmPrintCurve(c.g, slope), filmPrintCurve(c.b, slope));
    float lin = pjvLuminance(c);
    vec3 hueKept = lin > 1e-6 ? c * (filmPrintCurve(lin, slope) / lin) : vec3(0.0, 0.0, 0.0);
    vec3 y = mix(hueKept, channels, FILM_PRINT_PER_CHANNEL);
    float l = pjvLuminance(y);
    // The split tone: shadows towards teal, highlights towards amber, each weighted by how far into its end.
    vec3 shadows = mix(vec3(1.0, 1.0, 1.0), vec3(0.88, 1.0, 1.08), split);
    vec3 highlights = mix(vec3(1.0, 1.0, 1.0), vec3(1.08, 1.0, 0.86), split);
    float toShadow = (1.0 - l) * (1.0 - l);
    float toHighlight = l * l;
    y *= mix(vec3(1.0, 1.0, 1.0), shadows, toShadow) * mix(vec3(1.0, 1.0, 1.0), highlights, toHighlight);
    return FILM_PRINT_BLACK + (1.0 - FILM_PRINT_BLACK) * clamp(y, 0.0, 1.0);
}

// The vignette, warmer as it darkens: a lens's corners lose the blue a little first.
vec3 filmVignette(vec2 uv, vec2 size, float strength) {
    float v = pjvVignette(uv, size.x / size.y, strength);
    return vec3(v, v, v) * mix(vec3(1.0, 0.94, 0.84), vec3(1.0, 1.0, 1.0), v);
}

#ifdef FILM_DISPLAY_GENERATED
// Where framegen.frag says the glow at uv is read from, in pixels (its alpha: 12 bits an axis, sixteenths of a pixel).
vec2 filmGenOffset(vec2 uv, vec2 size) {
    float packed = texelFetch(FILM_DISPLAY_IMAGE, clamp(ivec2(uv * size), ivec2(0, 0), ivec2(size) - ivec2(1, 1)), 0).a;
    float qx = floor(packed / 4096.0);
    return (vec2(qx, packed - qx * 4096.0) - 2048.0) / 16.0;
}
#endif

void main() {
    vec2 size = vec2(textureSize(FILM_DISPLAY_IMAGE, 0));
    if (filmDenoise.z > 0.5) {   // a view: the light as it is
        pjv_FragColor = vec4(pjvDisplay(filmImage(v_texcoord0, size), 1.0, gl_FragCoord.xy), 1.0);
        return;
    }
    // 1 The lens.
    vec2 uv = filmPrint.w > 0.0 ? filmDistort(v_texcoord0, size, filmPrint.w) : v_texcoord0;
    // Read bilinearly once distorted: a texel-for-texel read off the pixel centres would step every straight edge.
    vec3 c = filmPrint.w > 0.0 ? filmBilinear(uv, size) : filmImage(uv, size);
    if (filmLens.w > 0.0) c = filmAberration(c, uv, size, filmLens.w);
    float exposed = filmPost.z > 0.5 ? texelFetch(exposure, ivec2(0, 0), 0).x : 1.0;
    // 2 Halation, 3 bloom. A generated frame's glow is the real frame's, read from where its image was.
#ifdef FILM_DISPLAY_GENERATED
    vec2 glow = uv + filmGenOffset(uv, size) / size;
#else
    vec2 glow = uv;
#endif
    if (filmPrint.z > 0.0) c += filmHalation(glow, c, exposed, filmPrint.z);
    if (filmDof.y > 0.0) c = mix(c, texture2D(bloomUp1, glow).rgb * 0.2, filmDof.y);
    // 4 The vignette, 5 the exposure.
    if (filmPost.x > 0.0) c *= filmVignette(v_texcoord0, size, filmPost.x);
    c *= exposed;
    // 6 The print, or the engine's neutral curve.
    vec3 shown;
    if (filmPost.y > 0.5) {
        vec3 printed = filmPrintStock(c, filmPrint.x, filmPrint.y);
        float n = pjvInterleavedGradientNoise(gl_FragCoord.xy);
        shown = clamp(pjvLinearToSrgb(printed) + vec3(n - 0.5, n - 0.5, n - 0.5) / 255.0, 0.0, 1.0);
    } else {
        shown = pjvDisplay(c, 1.0, gl_FragCoord.xy);
    }
    // 7 Grain.
    if (filmLens.y > 0.0)
        shown = filmGrain(shown, gl_FragCoord.xy, filmLens.y, max(filmLens.z * passTargetRes.y / 1080.0, 1.0));
    pjv_FragColor = vec4(shown, 1.0);
}
