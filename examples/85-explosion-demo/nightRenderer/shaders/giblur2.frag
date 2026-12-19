layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// giblur2.frag -- the ray GI's blur, second pass (stride 3). See grr_giblur.sc.
// Inputs: FBO 9 (giblur1, slot 0), FBO 1 (G-buffer, slots 1..6).

#include <pjv_compat.glsl>
#include <grr_common.sc>

SAMPLER2D(giIn,    0);
SAMPLER2D(gPos,    1);
SAMPLER2D(gNormal, 2);
#define GIBLUR_STRIDE 3.0
#include <grr_giblur.sc>
