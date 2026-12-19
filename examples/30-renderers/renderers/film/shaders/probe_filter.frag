layout(location = 0) in vec4 v_color0;
layout(location = 4) in vec2 v_texcoord0;
layout(location = 0) out vec4 pjv_FragColor;

// probe_filter.frag -- headsets' lean light only (film::makeLean adds it after sky_probes; docs/plans/xr.md, L1).
// One texel a probe: each probe's spherical harmonics averaged with its neighbours' on the same surface.
//
// In lean mode the probes carry all of the sky's occlusion, and a headset's view never holds still, so their
// history (filmProbes.z, short in lean mode) is often young: a probe's few rays disagree with its neighbours',
// and every 8x8 tile of the image took its own patch of light. Lower fidelity, smoother: a 5x5 Gaussian over
// the probes, each neighbour kept only where it stands on this probe's surface (its normal near, its point on
// this plane -- filmSameSurfaceScaled, at the probes' spacing), so the light does not cross a corner or an edge.
//
// Inputs (each by itself): 0 probeSH, 1 probePos (sky_probes' latest). Output: probeSHFiltered, which
// composite_lean reads in probeSH's place.

#include <pjv_compat.glsl>
#include <pjv_camera.sc>
#include "film_common.sc"

SAMPLER2D(probeSH, 0);
SAMPLER2D(probePos, 1);

#define FILM_PROBE_FILTER_RADIUS 2

void main() {
    ivec2 q = ivec2(gl_FragCoord.xy);
    ivec2 size = ivec2(textureSize(probeSH, 0));
    vec4 centre = texelFetch(probePos, q, 0);
    if (centre.w < 0.0) {
        pjv_FragColor = texelFetch(probeSH, q, 0);
        return;
    }
    vec3 P = centre.xyz;
    vec3 N = filmUnpackDir(centre.w);
    float t = length(P - pjvViewPosition());

    vec4 sum = vec4(0.0, 0.0, 0.0, 0.0);
    float weights = 0.0;
    for (int y = -FILM_PROBE_FILTER_RADIUS; y <= FILM_PROBE_FILTER_RADIUS; y++)
        for (int x = -FILM_PROBE_FILTER_RADIUS; x <= FILM_PROBE_FILTER_RADIUS; x++) {
            ivec2 o = q + ivec2(x, y);
            if (o.x < 0 || o.y < 0 || o.x >= size.x || o.y >= size.y) continue;
            vec4 pos = texelFetch(probePos, o, 0);
            if (pos.w < 0.0) continue;
            // A probe is 8 render texels from the next: the plane test allows that spacing, times how far out it is.
            if (!filmSameSurfaceScaled(pos.xyz, filmUnpackDir(pos.w), P, N, t, 8.0 * float(max(abs(x), abs(y))) + 1.0)) continue;
            float w = exp(-float(x * x + y * y) / 4.5);
            sum += texelFetch(probeSH, o, 0) * w;
            weights += w;
        }
    pjv_FragColor = weights > 0.0 ? sum / weights : texelFetch(probeSH, q, 0);
}
