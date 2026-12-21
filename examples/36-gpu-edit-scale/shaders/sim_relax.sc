// sim_relax.sc -- the pressure equation at a cell (sim_smooth.comp, sim_residual.comp, sim_coarsest.comp): the sum over
// its faces of coeff * (P_neighbour - P_cell) is the flux the cell's velocities carry out of it, negated (b). A wall,
// the floor or a solid takes no flux; air holds the pressure at 0 at the surface, which on the finest level lies
// where the level set crosses zero between the two cells (the ghost fluid), on a coarser one halfway.
//
// Needs: PJV_BUFFER(0) P, (1) b, (2) type, and on the finest level (simParams.y 1) (3) the level set.

PJV_BUFFER(0) SimP { float P[]; };
PJV_BUFFER(1) SimB { float b[]; };
PJV_BUFFER(2) SimType { uint type[]; };
PJV_BUFFER(3) SimPhi { float phi[]; };

// The fraction of the way from fluid cell c to air neighbour n where the surface lies.
float simTheta(ivec3 c, ivec3 n) {
    if (simParams.y < 0.5) return 0.5;
    if (n.y >= simRows() || c.y < 1) return 1.0;
    float a = phi[simPhi(c)], o = phi[simPhi(n)];
    return clamp(a / min(a - o, -1e-6), 0.05, 1.0);
}

// The diagonal (D) and the neighbours' sum (S) at fluid cell c: D P_c - S = b at the solution.
void simStencil(ivec3 c, out float D, out float S) {
    D = 0.0;
    S = 0.0;
    const ivec3 dirs[6] = ivec3[6](ivec3(-1, 0, 0), ivec3(1, 0, 0), ivec3(0, 0, -1), ivec3(0, 0, 1), ivec3(0, -1, 0), ivec3(0, 1, 0));
    for (int d = 0; d < 6; d++) {
        ivec3 n = c + dirs[d];
        if (n.x < 0 || n.x >= simNX() || n.z < 0 || n.z >= simNZ() || n.y < 0) continue;   // a wall, the floor
        float coeff = d < 4 ? simSideCoeff(c.y) : (d == 4 ? simUpCoeff(c.y - 1) : simUpCoeff(c.y));
        if (n.y >= simRows()) {   // above the band: air, a band cell's height away
            D += simH() / simTheta(c, n);
            continue;
        }
        uint t = type[simCell(n)];
        if (t == SIM_SOLID) continue;
        if (t == SIM_FLUID) {
            D += coeff;
            S += coeff * P[simCell(n)];
        } else {
            D += coeff / simTheta(c, n);
        }
    }
}
