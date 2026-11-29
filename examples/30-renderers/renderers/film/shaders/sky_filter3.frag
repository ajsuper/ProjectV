$input v_color0
$input v_texcoord0

// sky_filter3.frag -- pass 4c: sky_filter.sc, the sky's light and the emitters', at stride 4.
#define FILM_SKY_STEP 4
#define FILM_SKY_WITH_DI
#include "sky_filter.sc"
