$input v_color0
$input v_texcoord0

// probe_gather.frag -- each render texel's indirect light from the probe grid (probe_volume.sc's
// filmProbeLight; docs/plans/probe-lighting.md D5, D6), written where composite reads film's own: skyFinal (the
// light over pi, before the albedo) and diDenoised (nothing: the probes carry the emitters' light too). Runs in
// place of the sky's ReSTIR GI, the emitters' ReSTIR DI and their accumulation and filters.
//
// Inputs: 0 volR, 1 volG, 2 volB, 3 volState (this frame's), 4 gPos, 5 gNormal. Outputs: skyFinal, diDenoised.

#include <bgfx_shader.sh>
#include "film_common.sc"

SAMPLER2D(volR, 0);
SAMPLER2D(volG, 1);
SAMPLER2D(volB, 2);
SAMPLER2D(volState, 3);
SAMPLER2D(gPos, 4);
SAMPLER2D(gNormal, 5);
#include "probe_volume.sc"

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 surface = texelFetch(gPos, p, 0);
    if (surface.w < 0.0) {
        gl_FragData[0] = vec4(0.0, 0.0, 0.0, 1.0);
        gl_FragData[1] = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec3 N = normalize(texelFetch(gNormal, p, 0).xyz);
    float found;
    vec3 light = filmProbeLight(surface.xyz, N, found);
    gl_FragData[0] = vec4(light, 1.0);
    gl_FragData[1] = vec4(0.0, 0.0, 0.0, 1.0);
}
