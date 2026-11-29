$input v_color0
$input v_texcoord0

// display_gen.frag -- the film chain on a generated frame's image (framegen.frag; docs/plans/frame-generation.md),
// with grain of its own. display.sc; inputs as display.frag's, genColor in mbColor's place.

#define FILM_DISPLAY_IMAGE genColor
#define FILM_DISPLAY_GENERATED
#include "display.sc"
