layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragData[8];

// The trace pass, everything in (santa-fe-reference): its body is trace.sc, shared with trace_lean.frag.
#include "trace.sc"
