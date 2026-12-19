layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// bloom_down3.frag -- the bloom's level 3 down, from level 2 (bloom.sc). Inputs: 0 bloomDown2.

#include <pjv_compat.glsl>

SAMPLER2D(bloomDown2, 0);
#define BLOOM_SOURCE bloomDown2
#include "bloom.sc"
