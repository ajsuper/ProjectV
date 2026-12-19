layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// bloom_down1.frag -- the bloom's first level down, half the window, from the image after the depth of field and the motion blur; each tap weighted by 1 / (1 + luminance) (bloom.sc).
// Inputs: 0 mbColor.

#include <pjv_compat.glsl>

SAMPLER2D(mbColor, 0);
#define BLOOM_SOURCE mbColor
#define BLOOM_KARIS
#include "bloom.sc"
