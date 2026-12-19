layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// display_gen.frag -- the film chain on a generated frame's image (framegen.frag; docs/plans/frame-generation.md),
// with grain of its own. display.sc; inputs as display.frag's, genColor in mbColor's place.

#define FILM_DISPLAY_IMAGE genColor
#define FILM_DISPLAY_GENERATED
#include "display.sc"
