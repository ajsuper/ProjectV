// The ray bench's picture: the normal, darkened where the sun's ray was blocked and where the bounce met
// something near. Two runs (software, ray queries) that found the same hits draw the same image.
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;
#include <pjv_compat.glsl>
SAMPLER2D(gHit, 0);
SAMPLER2D(gNormal, 1);
SAMPLER2D(gShadow, 2);
SAMPLER2D(gBounce, 3);

void main() {
    vec4 at = texture2D(gHit, v_texcoord0);
    if (at.w < 0.0) {
        pjv_FragColor = vec4(0.45, 0.6, 0.85, 1.0);
        return;
    }
    vec3 n = texture2D(gNormal, v_texcoord0).xyz;
    float lit = texture2D(gShadow, v_texcoord0).x;
    float bounce = texture2D(gBounce, v_texcoord0).x;
    float open = bounce < 0.0 ? 1.0 : clamp(bounce / 20.0, 0.0, 1.0);
    vec3 c = (n * 0.5 + 0.5) * (0.35 + 0.65 * lit) * (0.5 + 0.5 * open);
    pjv_FragColor = vec4(c, 1.0);
}
