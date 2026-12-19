layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// bloom_down4.frag -- the bloom's level 4 down, from level 3 (bloom.sc). Inputs: 0 bloomDown3.

#include <pjv_compat.glsl>

SAMPLER2D(bloomDown3, 0);
#define BLOOM_SOURCE bloomDown3
#include "bloom.sc"
