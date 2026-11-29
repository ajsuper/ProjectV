$input v_color0
$input v_texcoord0

// sky_filter1.frag -- pass 4: sky_filter.sc at stride 1.
#define FILM_SKY_STEP 1
#include "sky_filter.sc"
