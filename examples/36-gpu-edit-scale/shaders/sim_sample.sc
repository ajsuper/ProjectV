// sim_sample.sc -- the band's velocities read at a point (trilinear, each component on its own faces; clamped to the
// band and the walls). Needs PJV_BUFFER(0) u, (1) v, (2) w.

PJV_BUFFER(0) SimVelU { float vu[]; };
PJV_BUFFER(1) SimVelV { float vv[]; };
PJV_BUFFER(2) SimVelW { float vw[]; };

float simFetch(int axis, ivec3 f) {
    if (axis == 0) return vu[simU(f)];
    if (axis == 1) return vv[simV(f)];
    return vw[simW(f)];
}

// Component `axis` at a point (metres).
float simSample(int axis, vec3 p) {
    float h = simH();
    vec3 g;
    ivec3 hi;
    // Grid coordinates on the component's faces: a band row j's centre is j, its bottom face j (v).
    float row = (p.y - simGeom.y) / h + 0.5;
    if (axis == 0) { g = vec3(p.x / h, row, p.z / h - 0.5); hi = ivec3(simNX(), simRows() - 1, simNZ() - 1); }
    else if (axis == 1) { g = vec3(p.x / h - 0.5, row + 0.5, p.z / h - 0.5); hi = ivec3(simNX() - 1, simRows(), simNZ() - 1); }
    else { g = vec3(p.x / h - 0.5, row, p.z / h); hi = ivec3(simNX() - 1, simRows() - 1, simNZ()); }
    g = clamp(g, vec3(0.0, 1.0, 0.0), vec3(hi));
    ivec3 a = min(ivec3(floor(g)), hi), b = min(a + 1, hi);
    vec3 f = g - vec3(a);
    float c00 = mix(simFetch(axis, ivec3(a.x, a.y, a.z)), simFetch(axis, ivec3(b.x, a.y, a.z)), f.x);
    float c10 = mix(simFetch(axis, ivec3(a.x, b.y, a.z)), simFetch(axis, ivec3(b.x, b.y, a.z)), f.x);
    float c01 = mix(simFetch(axis, ivec3(a.x, a.y, b.z)), simFetch(axis, ivec3(b.x, a.y, b.z)), f.x);
    float c11 = mix(simFetch(axis, ivec3(a.x, b.y, b.z)), simFetch(axis, ivec3(b.x, b.y, b.z)), f.x);
    return mix(mix(c00, c10, f.y), mix(c01, c11, f.y), f.z);
}
vec3 simVelocity(vec3 p) { return vec3(simSample(0, p), simSample(1, p), simSample(2, p)); }
// Where the water at p was a step ago (second-order: the velocity halfway along).
vec3 simBacktrace(vec3 p, float dt) {
    vec3 mid = p - 0.5 * dt * simVelocity(p);
    return p - dt * simVelocity(mid);
}
