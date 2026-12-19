layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[2];

// sky_filter2.frag -- pass 4b: sky_filter.sc, the sky's light and the emitters', at stride 2.
#define FILM_SKY_STEP 2
#define FILM_SKY_WITH_DI
#include "sky_filter.sc"
