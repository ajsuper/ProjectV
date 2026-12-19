layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// ao_atrous.sc at a step of 2 texels (santa-fe-reference S22d).
#define SF_ATROUS_STEP 2
#include "ao_atrous.sc"
