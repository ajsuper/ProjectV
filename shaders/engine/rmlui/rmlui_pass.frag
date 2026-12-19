layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// rmlui_pass.frag -- a texture, scaled by u_rmluiColour: copies, opacity, the layers' composites
// (docs/plans/ui.md, D20; RmlUi's GL3 passthrough). Premultiplied in, premultiplied out.

#include <pjv_compat.glsl>

SAMPLER2D(s_rmluiTexture, 0);
uniform vec4 u_rmluiColour;

void main() {
    pjv_FragColor = texture2D(s_rmluiTexture, v_texcoord0) * u_rmluiColour;
}
