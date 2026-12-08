// sky_probe.sc -- the sky probes' far visibility (plan D11), for the passes that read it: gi_sample (a near ray
// that escapes) and reflect (a reflection that finds nothing).
//
// One probe per FILM_PROBE_TILE x FILM_PROBE_TILE render texels, at the G-buffer's surface at the tile's
// centre. Each keeps, as L1 spherical harmonics, whether the sky is open from FAR -- past the near rays' reach
// (filmSky.x) and out to filmProbes.y -- over its hemisphere: c0 how open overall, c1..c3 towards where.
//
// The includer declares the two samplers, probeSH and probePos (bgfx's HLSL translation takes no sampler as a
// function's argument), before including this.
//
// probeSH: (c0, c1, c2, c3) for Y0 = 0.282095, Y1..3 = 0.488603 (y, z, x). probePos: xyz the probe's point,
// w its normal (filmPackDir), -1 none (the tile's centre saw sky).

#ifndef FILM_SKY_PROBE_SC
#define FILM_SKY_PROBE_SC

#define FILM_PROBE_TILE 8

uniform vec4 filmProbes;   // x on, y the far reach (world units), z the probes' history (frames), w rays a frame (0: FILM_PROBE_RAYS)

vec4 filmShBasis(vec3 d) {
    return vec4(0.282095, 0.488603 * d.y, 0.488603 * d.z, 0.488603 * d.x);
}

// The far visibility towards d (0 shut .. 1 open) at (P, N), from the four probes round render texel `p`:
// bilinear, each weighted by lying on this texel's surface (its normal near, its point on this plane). Where
// none does, the four count alike (a tile's centre on another surface still says whether the area is roofed);
// where none exists, open.
float filmFarVisibility(ivec2 p, vec3 P, vec3 N, float t, vec3 d) {
    if (filmProbes.x < 0.5) return 1.0;
    ivec2 size = ivec2(textureSize(probeSH, 0));
    vec2 f = (vec2(p) + 0.5) / float(FILM_PROBE_TILE) - 0.5;
    ivec2 base = ivec2(floor(f));
    vec2 frac = f - floor(f);
    vec4 sh = vec4(0.0, 0.0, 0.0, 0.0);
    vec4 anySh = vec4(0.0, 0.0, 0.0, 0.0);
    float weight = 0.0;
    float anyWeight = 0.0;
    for (int k = 0; k < 4; k++) {
        ivec2 o = ivec2(k & 1, k >> 1);
        ivec2 q = clamp(base + o, ivec2(0, 0), size - ivec2(1, 1));
        vec4 pos = texelFetch(probePos, q, 0);
        if (pos.w < 0.0) continue;
        float w = (o.x == 1 ? frac.x : 1.0 - frac.x) * (o.y == 1 ? frac.y : 1.0 - frac.y) + 1e-3;
        vec4 c = texelFetch(probeSH, q, 0);
        anySh += c * w;
        anyWeight += w;
        vec3 n = filmUnpackDir(pos.w);
        if (dot(n, N) < 0.8 || abs(dot(pos.xyz - P, N)) > 0.02 * t + 8.0 * filmSettings.y) continue;
        sh += c * w;
        weight += w;
    }
    if (weight > 0.0) sh /= weight;
    else if (anyWeight > 0.0) sh = anySh / anyWeight;
    else return 1.0;
    return clamp(dot(sh, filmShBasis(d)), 0.0, 1.0);
}

#endif
