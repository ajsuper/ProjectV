layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// =============================================================================
// xr_output.frag  --  An eye's image to its headset swapchain (xr/, docs/plans/xr.md P1, F1).
//
// Over the engine's fullscreen quad, at the swapchain's size: the renderer's image of the eye, unwarped
// and sharpened.
//
// Unwarp. A foveated eye (CameraView::foveation, k > 0) is rendered with each axis of its image laid out
// in atan(k * tangent) rather than the tangent, so its pixels are dense round the eye's forward axis and
// sparse toward the edges; the swapchain's pixels are even in the tangent. Each output pixel's tangent is
// found from its place in the frustum and taken back to the warped image. k = 0 is the identity.
//
// Sharpen. Contrast-adaptive sharpening (CAS, Lottes): a five-tap cross round the point, spaced a source
// texel apart -- the resolution the softness is at -- its negative lobe scaled down where the cross is
// already contrasty, so edges sharpen without ringing and flat areas stay flat. On the image as the
// renderer finished it (display-referred).
// =============================================================================

#include <pjv_compat.glsl>

SAMPLER2D(s_xrSource, 0);

uniform vec4 u_xrOutput;    // x sharpening (0 off .. 1 strongest), y foveation k (0: none), zw one source texel in uv
uniform vec4 u_xrFrustum;   // the eye's tangents to its left, right, top and bottom edges

// One axis: where tangent t lies in a foveated image whose edges are the tangents a and b.
float xrWarp(float t, float a, float b, float k) {
    if (k <= 0.0) return (t - a) / (b - a);
    float ga = atan(k * a);
    return (atan(k * t) - ga) / (atan(k * b) - ga);
}

void main() {
    vec4 f = u_xrFrustum;
    vec2 tangent = vec2(mix(f.x, f.y, v_texcoord0.x), mix(f.z, f.w, v_texcoord0.y));
    vec2 uv = vec2(xrWarp(tangent.x, f.x, f.y, u_xrOutput.y), xrWarp(tangent.y, f.z, f.w, u_xrOutput.y));

    vec3 e = texture2D(s_xrSource, uv).rgb;
    float sharpen = u_xrOutput.x;
    if (sharpen <= 0.0) {
        pjv_FragColor = vec4(e, 1.0);
        return;
    }
    vec2 texel = u_xrOutput.zw;
    vec3 b = texture2D(s_xrSource, uv - vec2(0.0, texel.y)).rgb;
    vec3 d = texture2D(s_xrSource, uv - vec2(texel.x, 0.0)).rgb;
    vec3 g = texture2D(s_xrSource, uv + vec2(texel.x, 0.0)).rgb;
    vec3 h = texture2D(s_xrSource, uv + vec2(0.0, texel.y)).rgb;
    vec3 lo = min(e, min(min(b, d), min(g, h)));
    vec3 hi = max(e, max(max(b, d), max(g, h)));
    // How much room the cross leaves before clipping, as CAS measures it: little where it is already contrasty.
    vec3 amp = sqrt(clamp(min(lo, vec3(1.0, 1.0, 1.0) - hi) / max(hi, vec3(1e-4, 1e-4, 1e-4)), 0.0, 1.0));
    vec3 w = -amp / mix(8.0, 5.0, clamp(sharpen, 0.0, 1.0));
    vec3 sharpened = (e + w * (b + d + g + h)) / (vec3(1.0, 1.0, 1.0) + 4.0 * w);
    pjv_FragColor = vec4(clamp(sharpened, vec3(0.0, 0.0, 0.0), vec3(1.0, 1.0, 1.0)), 1.0);
}
