$input v_color0
$input v_texcoord0

// sky_filter2.frag -- pass 4b: sky_filter.sc at stride 2.
#define FILM_SKY_STEP 2
#include "sky_filter.sc"
