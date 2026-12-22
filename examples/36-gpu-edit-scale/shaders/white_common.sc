// white_common.sc -- the sea's whitewater (Ihmsen, Akinci, Akinci and Teschner 2012, "Unified spray, foam and air
// bubbles for particle-based fluids"): particles apart from the water's, made where the water mixes with air, carried
// by it, never pushing it. Two vec4s each: (position in metres, kind: 0 none, 1 spray, 2 foam, 3 a bubble), (velocity,
// the seconds it has left). A free list as the water's: [0] how many, then the indices.

#ifndef WHITE_COMMON_SC
#define WHITE_COMMON_SC

#define WHITE_SPRAY 1.0
#define WHITE_FOAM 2.0
#define WHITE_BUBBLE 3.0

#ifndef WHITE_NO_PHI
// The level set at a point (trilinear over the band's cells; clamped to them). Needs Phi { float phi[]; }.
float whitePhi(vec3 p) {
    float h = simH();
    int band = simRows() - 1;
    vec3 g = vec3(p.x / h - 0.5, (p.y - simGeom.y) / h - 0.5, p.z / h - 0.5);
    if (g.y > float(band) - 0.5) return (g.y - float(band) + 1.5) * h;   // over the band: air
    g = clamp(g, vec3(0.0), vec3(simNX() - 1, band - 1, simNZ() - 1));
    ivec3 a = ivec3(floor(g)), b = min(a + 1, ivec3(simNX() - 1, band - 1, simNZ() - 1));
    vec3 f = g - vec3(a);
    float c00 = mix(phi[flipCell(ivec3(a.x, a.y, a.z))], phi[flipCell(ivec3(b.x, a.y, a.z))], f.x);
    float c10 = mix(phi[flipCell(ivec3(a.x, b.y, a.z))], phi[flipCell(ivec3(b.x, b.y, a.z))], f.x);
    float c01 = mix(phi[flipCell(ivec3(a.x, a.y, b.z))], phi[flipCell(ivec3(b.x, a.y, b.z))], f.x);
    float c11 = mix(phi[flipCell(ivec3(a.x, b.y, b.z))], phi[flipCell(ivec3(b.x, b.y, b.z))], f.x);
    return mix(mix(c00, c10, f.y), mix(c01, c11, f.y), f.z);
}
#endif

// Ihmsen's clamp: a potential mapped from [lo, hi] to [0, 1].
float whiteClamp(float value, float lo, float hi) { return (min(value, hi) - min(value, lo)) / (hi - lo); }
#endif
