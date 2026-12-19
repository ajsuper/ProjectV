layout(location = 0) in vec2 a_position;
layout(location = 10) in vec2 a_texcoord0;
layout(location = 4) in vec4 a_color0;
layout(location = 0) out vec4 v_color0;
layout(location = 4) out vec2 v_texcoord0;
uniform mat4 u_modelViewProj;

// =============================================================================
// vs_rmlui.sc  --  Vertex shader for RmlUi geometry (the UI's user layer).
//
// RmlUi's vertex is a 2D position in window pixels, a premultiplied RGBA byte
// colour and one UV (Rml::Vertex). The backend folds RmlUi's transform and the
// geometry's translation into the model matrix (bgfx::setTransform) and sets the
// window's orthographic projection as the view transform, so u_modelViewProj
// carries all of it. Its own directory, as ImGui's has.
// =============================================================================

#include <pjv_compat.glsl>

void main() {
    gl_Position = mul(u_modelViewProj, vec4(a_position.xy, 0.0, 1.0));
    v_texcoord0 = a_texcoord0;
    v_color0 = a_color0;
}
