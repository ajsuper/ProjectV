$input v_color0
$input v_texcoord0

// sky_filter4.frag -- pass 4d: sky_filter.sc at stride 8.
#define FILM_SKY_STEP 8
#include "sky_filter.sc"
