// gi_reservoir.sc -- the sky's light as ReSTIR GI reservoirs (Ouyang et al. 2021; plan D10), for gi_sample
// and gi_spatial.
//
// A reservoir holds one sample of the hemisphere over a visible point: where its ray went -- a hit point
// and that face's normal, or (a miss) a point 10^4 out along the direction, the sky -- and the light that
// came back along it, L. The target it is resampled by is p(y) = luminance(L) * cos, the cosine at the
// visible point it is being judged for; candidates are drawn cosine-weighted (pdf cos / pi), so a fresh one
// weighs pi * luminance(L). W is the unbiased contribution weight, wSum / (M p(y)): the estimate of the
// sky's light over the hemisphere -- the integral of L cos / pi, what the composite multiplies the albedo by
// -- is L cos / pi * W.
//
// Layout, four RGBA32F texels a texel (framebuffer 6, the temporal reservoirs):
//   0: xs.xyz, W              1: L.rgb, M
//   2: ns.xyz (0: the sky), the hit's sun share of L (the bounce's share, view 5)
//   3: the visible point it was formed at, xyz; w its normal packed (filmPackDir), -1: no surface

#ifndef FILM_GI_RESERVOIR_SC
#define FILM_GI_RESERVOIR_SC

struct GiReservoir {
    vec3  xs;      // the sample's point (a hit, or 10^4 out along a sky direction)
    vec3  L;       // the light it brings back
    vec3  ns;      // its face's normal; zero for the sky
    float share;   // the bounce's share of L (0 the sky or an emitter, 1 the sun off a surface)
    float W;
    float M;
    float wSum;    // only while resampling
};

GiReservoir giEmpty() {
    GiReservoir r;
    r.xs = vec3(0.0, 0.0, 0.0);
    r.L = vec3(0.0, 0.0, 0.0);
    r.ns = vec3(0.0, 0.0, 0.0);
    r.share = 0.0;
    r.W = 0.0;
    r.M = 0.0;
    r.wSum = 0.0;
    return r;
}

bool giIsSky(GiReservoir r) { return dot(r.ns, r.ns) < 0.5; }

GiReservoir giUnpack(vec4 a, vec4 b, vec4 c) {
    GiReservoir r;
    r.xs = a.xyz;
    r.W = a.w;
    r.L = b.rgb;
    r.M = b.a;
    r.ns = c.xyz;
    r.share = c.w;
    r.wSum = 0.0;
    return r;
}

// The target at visible point (P, N): the light's luminance times the cosine towards the sample.
float giTarget(GiReservoir r, vec3 P, vec3 N) {
    vec3 d = normalize(r.xs - P);
    return filmLum(r.L) * max(dot(N, d), 0.0);
}

// Streaming resampling: `c` joins `r` with resampling weight w and its own count of candidates m. True when
// it took c's sample.
bool giUpdate(inout GiReservoir r, GiReservoir c, float w, float m, float u) {
    r.wSum += w;
    r.M += m;
    if (w > 0.0 && u * r.wSum < w) {
        r.xs = c.xs;
        r.L = c.L;
        r.ns = c.ns;
        r.share = c.share;
        return true;
    }
    return false;
}

// W from wSum, for the sample it settled on, judged at (P, N).
void giFinalize(inout GiReservoir r, vec3 P, vec3 N) {
    float p = giTarget(r, P, N);
    r.W = p > 0.0 && r.M > 0.0 ? r.wSum / (r.M * p) : 0.0;
}

// A macro, not a function: bgfx's HLSL-family translation only lets main() write the outputs.
#define giWrite(GI_R, GI_P, GI_N, GI_FORMED) \
    pjv_FragData[0] = vec4((GI_R).xs, (GI_R).W); \
    pjv_FragData[1] = vec4((GI_R).L, (GI_R).M); \
    pjv_FragData[2] = vec4((GI_R).ns, (GI_R).share); \
    pjv_FragData[3] = vec4((GI_P), (GI_FORMED) ? filmPackDir(GI_N) : -1.0)

#endif
