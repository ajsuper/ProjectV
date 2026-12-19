layout(location = 0) in vec3 a_position;
layout(location = 4) in vec4 a_color0;
layout(location = 10) in vec2 a_texcoord0;
layout(location = 0) out vec4 v_color0;
layout(location = 4) out vec2 v_texcoord0;

#include <pjv_compat.glsl>

void main()
{
    gl_Position = vec4(a_position, 1.0);
    v_color0 = a_color0;
    v_texcoord0 = a_texcoord0 * 1.0;
}
