layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// display.frag -- pass 3: the engine's neutral display transform (pjvDisplay: tone curve, sRGB, dither),
// at exposure 1 and with no look on top -- what restir-pt shows with its post off (P), so the two compare.
// Input: 0 accumulated.

#include <pjv_compat.glsl>
#include <pjv_color.sc>

SAMPLER2D(accumulated, 0);

void main() {
    vec3 c = texelFetch(accumulated, ivec2(gl_FragCoord.xy), 0).rgb;
    pjv_FragColor = vec4(pjvDisplay(c, 1.0, gl_FragCoord.xy), 1.0);
}
