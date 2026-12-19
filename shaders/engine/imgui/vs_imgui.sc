layout(location = 0) in vec2 a_position;
layout(location = 10) in vec2 a_texcoord0;
layout(location = 4) in vec4 a_color0;
layout(location = 0) out vec4 v_color0;
layout(location = 4) out vec2 v_texcoord0;
uniform mat4 u_viewProj;

// =============================================================================
// vs_imgui.sc  --  Vertex shader for ImGui draw lists.
//
// ImGui emits vertices already in framebuffer pixel coordinates, so the only
// transform is the orthographic projection the backend sets as the view
// transform (see imgui_impl_bgfx.cpp). u_viewProj carries it.
//
// An engine shader (graphics::engineShader("vs_imgui")), in a directory of its
// own: ImDrawVert fixes ImGui's vertex as a 2D position, one UV and a packed
// RGBA byte colour, which cannot share the engine's fullscreen quad's, where
// a_position is a vec3.
// =============================================================================

#include <pjv_compat.glsl>

void main() {
    gl_Position = mul(u_viewProj, vec4(a_position.xy, 0.0, 1.0));
    v_texcoord0 = a_texcoord0;
    v_color0 = a_color0;
}
