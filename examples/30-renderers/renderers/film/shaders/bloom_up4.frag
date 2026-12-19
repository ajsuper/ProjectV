layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// bloom_up4.frag -- the bloom's level 4 up: bloomDown4 plus a tent of the level below (bloom.sc).
// Inputs: 0 bloomDown5, 1 bloomDown4.

#include <pjv_compat.glsl>

SAMPLER2D(bloomDown5, 0);
SAMPLER2D(bloomDown4, 1);
#define BLOOM_SMALL bloomDown5
#define BLOOM_LEVEL bloomDown4
#include "bloom.sc"
