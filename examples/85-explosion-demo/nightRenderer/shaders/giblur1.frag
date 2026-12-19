layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// giblur1.frag -- the ray GI's blur, first pass (stride 1). See grr_giblur.sc.
// Inputs: FBO 8 (giaccum: the light slot 0, its points slot 1), FBO 1 (G-buffer, slots 2..7).

#include <pjv_compat.glsl>
#include <grr_common.sc>

SAMPLER2D(giIn,    0);
SAMPLER2D(gPos,    2);
SAMPLER2D(gNormal, 3);
#define GIBLUR_STRIDE 1.0
#include <grr_giblur.sc>
