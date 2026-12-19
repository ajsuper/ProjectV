layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// =============================================================================
// frame_copy.frag  --  The frame texture to the window (docs/plans/ui.md, D18).
//
// While the UI asks for the frame as a texture, the renderer's window passes
// write it; a frame the UI did not draw from is copied to the window with this,
// over the engine's fullscreen quad (vs_quad). Colour and alpha as they are.
// =============================================================================

#include <pjv_compat.glsl>

SAMPLER2D(s_frame, 0);

void main() {
    pjv_FragColor = texture2D(s_frame, v_texcoord0);
}
