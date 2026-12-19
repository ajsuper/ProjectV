layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// The compute pass's image to the window, texel for texel.
#include <pjv_compat.glsl>

SAMPLER2D(s_colour, 0);

void main() {
    pjv_FragColor = texelFetch(s_colour, ivec2(gl_FragCoord.xy), 0);
}
