// sea.sc -- the sea (shaders/*.comp; main.cpp mirrors its colours for --headless-check and the first table). The
// water's bulk is whole 16^3 blocks, its surface a height a column, and the voxels near the surface decided one by one
// from that height.
//
//   water     the tall-cell simulation (sea_sim.h, sim_*.comp): a swell made at one edge rolls in, the islands
//             stand in it as solids, the brush splashes it; its heights between its columns by surface.comp
//   foam      where the water is steep; it lingers
//   clear     with the renderer's transparency (T): every water voxel the one see-through slot, foam on it
//
// Coordinates: voxels across the whole sea (x, z from the sea's corner), y from the sea level up. A column is
// x + seaSize * z.

#ifndef SEA_SC
#define SEA_SC

// The sea's slots, from its first (main.cpp: SEA_NAMES): foam, bubbles, crest, surface, four shades with depth, six for
// the depths' blocks.
#define SEA_FOAM 0u
#define SEA_BUBBLES 1u
#define SEA_CREST 2u
#define SEA_SURFACE 3u
#define SEA_SHADE0 4u
#define SEA_DEEP0 8u
#define SEA_DEEP_SLOTS 6u
#define SEA_CLEAR 14u

uint seaHashU(uvec3 u) {
    uint h = u.x * 0x8da6b343u ^ u.y * 0xcb1ab31fu ^ u.z * 0xd8163841u;
    h ^= h >> 13u;
    h *= 0x5bd1e995u;
    h ^= h >> 15u;
    return h;
}
float seaHash(vec3 p) { return float(seaHashU(uvec3(ivec3(floor(p)) + 32768)) & 0xFFFFFFu) / 16777216.0; }
float seaNoise(vec3 p) {
    vec3 i = floor(p), f = p - i;
    f = f * f * (3.0 - 2.0 * f);
    float a = mix(mix(seaHash(i), seaHash(i + vec3(1, 0, 0)), f.x), mix(seaHash(i + vec3(0, 1, 0)), seaHash(i + vec3(1, 1, 0)), f.x), f.y);
    float b = mix(mix(seaHash(i + vec3(0, 0, 1)), seaHash(i + vec3(1, 0, 1)), f.x), mix(seaHash(i + vec3(0, 1, 1)), seaHash(i + vec3(1, 1, 1)), f.x), f.y);
    return mix(a, b, f.z);
}

// A deep block's slot (of SEA_DEEP_SLOTS): a slow convection, `flow` times as fast.
uint seaDeepSlot(ivec3 block, float t, float flow) {
    t *= flow;
    vec3 c = (vec3(block * 16) + 8.0) / vec3(150.0, 90.0, 150.0);
    float n = seaNoise(c + vec3(0.21, -0.13, 0.17) * t) * 0.6 + seaNoise(2.3 * c - vec3(0.11, 0.29, -0.07) * t) * 0.4;
    return uint(clamp((n - 0.5) * 2.4 + 0.5, 0.0, 0.999) * float(SEA_DEEP_SLOTS));
}

// A voxel's dither, fixed to the voxel (so a still surface does not shimmer): 0..1.
float seaDither(ivec3 v) { return float(seaHashU(uvec3(v + 65536)) & 0xFFFFu) / 65536.0; }

// The foam's lace at a column, 0..1: two scales of noise drifting with the time, so foam is patches, streaks and
// holes, thick and thin, rather than one flat white.
float seaLace(ivec3 v, float t) {
    vec3 c = vec3(float(v.x), 0.0, float(v.z));
    return 0.6 * seaNoise(c * vec3(1.0 / 9.0, 0.0, 1.0 / 9.0) + vec3(0.0, 0.5 * t, 0.0)) +
           0.4 * seaNoise(c * vec3(1.0 / 3.5, 0.0, 1.0 / 3.5) + vec3(31.0, 0.9 * t + 17.0, 7.0));
}
// The foam a voxel shows for foam s (the field times its lace): 0 none, else its slot + 1. Thick: white, heaped a voxel
// over the water; less: aerated, pale; thin, at its fraying edges: a light streak.
uint seaFoamSlot(float s) { return s > 1.0 ? SEA_FOAM + 1u : s > 0.7 ? SEA_BUBBLES + 1u : s > 0.5 ? SEA_CREST + 1u : 0u; }

// A voxel's value (0 empty, else its slot offset + 1) under a surface at `h`, with `foam` (0..1) on it and `crest`
// (the swell's height there over its amplitude, -1..1); `layer` voxels of graded water above the depths' blocks;
// `clear`: the see-through slot instead (foam stays).
uint seaVoxel(ivec3 v, float h, float foam, float crest, float layer, float t, float flow, bool clear) {
    float depth = h - (float(v.y) + 0.5);
    float s = foam > 0.2 ? foam * (0.3 + 1.2 * seaLace(v, t)) : 0.0;
    if (depth < 0.0) return depth > -1.0 && s > 1.3 ? SEA_FOAM + 1u : 0u;
    float d = seaDither(v);
    // Foam and crest are thresholds, not dithered: a dithered foam was a salt-and-pepper of voxels that shuffled as
    // the foam changed. The foam's shapes are its field's (detail.comp's streaks).
    // Clear water's foam is solid, and thicker the more of it: white water is not see-through.
    if (clear) return s > 0.7 && depth < 1.5 + 3.0 * min(s - 0.7, 1.0) ? seaFoamSlot(s) : SEA_CLEAR + 1u;
    if (depth < 2.5) {
        uint f = seaFoamSlot(s);
        if (f != 0u) return f;
        return (crest > 0.7 ? SEA_CREST : SEA_SURFACE) + 1u;
    }
    if (depth < layer) {
        if (depth < 4.0 && d < s * 0.5) return SEA_BUBBLES + 1u;
        if (depth < 5.0 && crest > 0.7 + 0.2 * d) return SEA_CREST + 1u;   // light through a crest's thin water
        float shade = (depth - 2.0) / (layer - 2.0) * 4.0 + (d - 0.5) * 1.4 - max(crest, 0.0) * 0.8;
        return SEA_SHADE0 + uint(clamp(shade, 0.0, 3.999)) + 1u;
    }
    return SEA_DEEP0 + seaDeepSlot(v >> 4, t, flow) + 1u;
}

#endif
