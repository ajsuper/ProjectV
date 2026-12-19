layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[2];

// sky_filter4.frag -- pass 4d: sky_filter.sc at stride 8.
#define FILM_SKY_STEP 8
#include "sky_filter.sc"
