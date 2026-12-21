// sim_common.sc -- the tall-cell sea's grid (docs/plans/tall-cell-sea.md; sea_sim.h), shared by the sim_*.comp passes.
//
// A level's cells are rows over columns: row 0 a column's tall cell (from the floor to the band's bottom), rows 1..
// the band's regular cells, h a side. A cell (x, row, z) is x + nx * (row + rows * z). Velocities sit on the faces
// (MAC): u on x faces ((nx + 1) x rows x nz), v on y faces (nx x (rows + 1) x nz, face j the bottom of row j: 0 the
// floor, rows the band's top), w on z faces (nx x rows x (nz + 1)). The level set is the band's alone (nx x (rows -
// 1) x nz), in metres, negative in the water. Pressure is kinematic (p dt / rho): a face's velocity changes by its
// difference over the distance between the cells' centres.
//
// Lengths in metres; y from the sea level up; x and z from the sea's corner.

#ifndef SIM_COMMON_SC
#define SIM_COMMON_SC

uniform vec4 simDims;    // this level: x columns, y rows (the band's + 1), z columns, w h (a band cell's side)
uniform vec4 simGeom;    // x the tall cell's height, y the band's bottom, z dt, w gravity
uniform vec4 simParams;  // a pass's own

#define SIM_AIR 0u
#define SIM_FLUID 1u
#define SIM_SOLID 2u

int simNX() { return int(simDims.x); }
int simRows() { return int(simDims.y); }
int simNZ() { return int(simDims.z); }
float simH() { return simDims.w; }

bool simInside(ivec3 c) { return all(greaterThanEqual(c, ivec3(0))) && c.x < simNX() && c.y < simRows() && c.z < simNZ(); }
uint simCell(ivec3 c) { return uint(c.x + simNX() * (c.y + simRows() * c.z)); }
uint simU(ivec3 f) { return uint(f.x + (simNX() + 1) * (f.y + simRows() * f.z)); }
uint simV(ivec3 f) { return uint(f.x + simNX() * (f.y + (simRows() + 1) * f.z)); }
uint simW(ivec3 f) { return uint(f.x + simNX() * (f.y + simRows() * f.z)); }
uint simPhi(ivec3 c) { return uint(c.x + simNX() * ((c.y - 1) + (simRows() - 1) * c.z)); }   // c.y >= 1

float simRowHeight(int row) { return row == 0 ? simGeom.x : simH(); }
float simRowCentre(int row) { return row == 0 ? simGeom.y - 0.5 * simGeom.x : simGeom.y + (float(row) - 0.5) * simH(); }
// The coefficient of the face between two cells (area over the distance between their centres): sideways in a row,
// or between a row and the one above.
float simSideCoeff(int row) { return simRowHeight(row); }
float simUpCoeff(int row) { return simH() * simH() / (0.5 * (simRowHeight(row) + simRowHeight(row + 1))); }

#endif
