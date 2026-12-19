layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// =============================================================================
// rmlui.frag  --  Fragment shader for RmlUi geometry.
//
// Textured and untextured geometry alike: untextured draws bind a 1x1 white
// texture, which leaves the vertex colour as it is. Colours are premultiplied
// (RmlUi's convention); the backend blends ONE, INV_SRC_ALPHA.
// =============================================================================

#include <pjv_compat.glsl>

SAMPLER2D(s_rmluiTexture, 0);

void main() {
    pjv_FragColor = texture2D(s_rmluiTexture, v_texcoord0) * v_color0;
}
