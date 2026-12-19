layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// bloom_up1.frag -- the bloom's level 1 up: bloomDown1 plus a tent of the level below (bloom.sc).
// Inputs: 0 bloomUp2, 1 bloomDown1.

#include <pjv_compat.glsl>

SAMPLER2D(bloomUp2, 0);
SAMPLER2D(bloomDown1, 1);
#define BLOOM_SMALL bloomUp2
#define BLOOM_LEVEL bloomDown1
#include "bloom.sc"
