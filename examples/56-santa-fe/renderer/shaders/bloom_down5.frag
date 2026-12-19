layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// bloom_down5.frag -- the bloom's level 5 down, from level 4 (bloom.sc). Inputs: 0 bloomDown4.

#include <pjv_compat.glsl>

SAMPLER2D(bloomDown4, 0);
#define BLOOM_SOURCE bloomDown4
#include "bloom.sc"
