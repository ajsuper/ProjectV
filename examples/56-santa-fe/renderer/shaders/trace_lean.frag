layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[8];

// The trace pass without what only the reference renderer asks for (santa-fe-reference S26): the diffuse ray and
// its bounce's sun ray, and the haze's traced shafts. Compiled out rather than switched off: the full shader's
// registers are sized for its every path, and the leaner one keeps more rays in flight (1.25 ms of 13.8 a frame,
// optimized preset, 1600 x 900, RTX 3070). main.cpp draws with it whenever those features are off.
#define SF_LEAN 1
#include "trace.sc"
