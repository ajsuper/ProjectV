// probe_volume.sc -- the world-space probe grid (docs/plans/probe-lighting.md): where its probes are, how
// they sit in the atlas, and the light read back from them.
//
// Each probe holds the light arriving at its point as L1 spherical harmonics of radiance, one RGBA16F texel a
// colour channel (volR, volG, volB: c0 and the three linear terms) and a fourth for its state (volState: x the
// updates it has had, at most 255; y the share of its rays that started inside rock or hit a back face; w 1 once
// written). The grid's z layers lie side by side in the atlas, filmProbeDims.w of them to a row.
//
// Include after declaring the samplers volR, volG, volB and volState.

#ifndef FILM_PROBE_VOLUME_SC
#define FILM_PROBE_VOLUME_SC

uniform vec4 filmProbeGrid;     // xyz the probe (0,0,0)'s position, w the spacing (world units)
uniform vec4 filmProbeDims;     // xyz the probes each way, w the z layers in an atlas row
uniform vec4 filmProbeUpdate;   // x 0 off, else the update periods' factor (a power of two), y rays an update, z the least
                                // blend into the history, w the rays' reach

#define FILM_PROBE_Y0 0.282095
#define FILM_PROBE_Y1 0.488603
#define FILM_PROBE_INSIDE 0.25   // a probe whose rays found rock at least this share of the time is not used

ivec3 filmProbeDimsI() { return ivec3(filmProbeDims.xyz); }

vec3 filmProbePosition(ivec3 c) { return filmProbeGrid.xyz + vec3(c) * filmProbeGrid.w; }

ivec2 filmProbeTexel(ivec3 c) {
    ivec3 d = filmProbeDimsI();
    int layers = int(filmProbeDims.w);
    return ivec2((c.z - (c.z / layers) * layers) * d.x + c.x, (c.z / layers) * d.y + c.y);
}

// The probe at an atlas texel; false where the texel holds none.
bool filmProbeAt(ivec2 t, out ivec3 c) {
    ivec3 d = filmProbeDimsI();
    int layers = int(filmProbeDims.w);
    int lx = t.x / d.x, ly = t.y / d.y;
    c = ivec3(t.x - lx * d.x, t.y - ly * d.y, ly * layers + lx);
    return lx < layers && c.z < d.z;
}

// The light a surface facing n gets from SH coefficients a channel (r, g, b), over pi: the quantity film's
// composite multiplies by the diffuse albedo (the sky's estimate, D10). Clamped at zero (L1 rings a little).
vec3 filmProbeIrradiance(vec4 r, vec4 g, vec4 b, vec3 n) {
    vec4 basis = vec4(FILM_PROBE_Y0, (2.0 / 3.0) * FILM_PROBE_Y1 * n.x, (2.0 / 3.0) * FILM_PROBE_Y1 * n.y, (2.0 / 3.0) * FILM_PROBE_Y1 * n.z);
    return max(vec3(dot(r, basis), dot(g, basis), dot(b, basis)), vec3(0.0, 0.0, 0.0));
}

// The light at point P on a surface facing N, from the eight probes round it: trilinear, a probe inside rock or
// never written left out, and each weighted by which side of the surface it is on (the probe the normal points at
// counts most). The point is pushed out along the normal first, so a floor reads the probes above it.
// `found`: the weight the probes had (0: none usable).
vec3 filmProbeLight(vec3 P, vec3 N, out float found) {
    float spacing = filmProbeGrid.w;
    vec3 g = (P + N * (0.4 * spacing) - filmProbeGrid.xyz) / spacing;
    ivec3 d = filmProbeDimsI();
    ivec3 base = ivec3(floor(g));
    vec3 f = g - vec3(base);
    vec3 sum = vec3(0.0, 0.0, 0.0);
    float total = 0.0;
    for (int i = 0; i < 8; i++) {
        ivec3 o = ivec3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        ivec3 c = base + o;
        if (any(lessThan(c, ivec3(0, 0, 0))) || any(greaterThanEqual(c, d))) continue;
        ivec2 t = filmProbeTexel(c);
        vec4 state = texelFetch(volState, t, 0);
        if (state.w < 0.5 || state.x < 0.5 || state.y > FILM_PROBE_INSIDE) continue;
        vec3 tri = mix(vec3(1.0, 1.0, 1.0) - f, f, vec3(o));
        float w = tri.x * tri.y * tri.z;
        vec3 toProbe = filmProbePosition(c) - P;
        float side = 0.5 * (dot(normalize(toProbe + N * 1e-4), N) + 1.0);
        w *= side * side + 0.05;
        sum += w * filmProbeIrradiance(texelFetch(volR, t, 0), texelFetch(volG, t, 0), texelFetch(volB, t, 0), N);
        total += w;
    }
    found = total;
    return total > 1e-6 ? sum / total : vec3(0.0, 0.0, 0.0);
}

#endif
