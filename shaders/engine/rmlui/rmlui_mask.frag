layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// rmlui_mask.frag -- a layer through a mask image's alpha (RmlUi's mask-image property).

#include <pjv_compat.glsl>

SAMPLER2D(s_rmluiTexture, 0);
SAMPLER2D(s_rmluiMask, 1);

void main() {
    pjv_FragColor = texture2D(s_rmluiTexture, v_texcoord0) * texture2D(s_rmluiMask, v_texcoord0).a;
}
