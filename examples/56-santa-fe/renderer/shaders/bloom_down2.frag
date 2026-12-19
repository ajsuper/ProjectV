layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// bloom_down2.frag -- the bloom's level 2 down, from level 1 (bloom.sc). Inputs: 0 bloomDown1.

#include <pjv_compat.glsl>

SAMPLER2D(bloomDown1, 0);
#define BLOOM_SOURCE bloomDown1
#include "bloom.sc"
