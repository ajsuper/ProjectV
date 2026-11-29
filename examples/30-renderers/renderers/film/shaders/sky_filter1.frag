$input v_color0
$input v_texcoord0

// sky_filter1.frag -- pass 4: sky_filter.sc, the sky's light and the emitters', at stride 1.
#define FILM_SKY_STEP 1
#define FILM_SKY_WITH_DI
#include "sky_filter.sc"
