$input v_color0
$input v_texcoord0

// sky_filter2.frag -- pass 4b: sky_filter.sc, the sky's light and the emitters', at stride 2.
#define FILM_SKY_STEP 2
#define FILM_SKY_WITH_DI
#include "sky_filter.sc"
