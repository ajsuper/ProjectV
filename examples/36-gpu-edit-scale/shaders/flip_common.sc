// flip_common.sc -- the sea's particles (docs/plans/tall-cell-sea.md, section F): the band's water carried as
// particles (APIC), the grid kept for the pressure. A particle is four vec4s: (position in metres, alive), (velocity,
// C[0].x), (C[0].yz, C[1].xy), (C[1].z, C[2].xyz) -- C[a] the gradient of velocity component a (APIC's affine part).
// A free list holds the dead ones' indices: [0] how many, then the indices.

#ifndef FLIP_COMMON_SC
#define FLIP_COMMON_SC

uniform vec4 flipParams;   // x the particles' room, y a particle's radius (m), z the fixed point's scale, w a seed (steps)
uniform vec4 flipGround;   // x 1: the land given, y voxels a metre, z the land's columns a side, w the step a particle climbs (m)
uniform vec4 flipZones;    // x the edge zones' width (m; 0: none); y the swell's wavelength (m), z its amplitude now (m), w the time (s)
uniform vec4 flipDrain;       // a drain: xz its centre, z its radius (0: none), w its top -- particles under it go
uniform vec4 flipSourceAt;    // a source: its centre (metres), w its radius (0: none)
uniform vec4 flipSourceVel;   // its water's velocity (m/s); w its flow (m^3/s)
bool flipInDrain(vec3 p, float margin) {
    return flipDrain.z > 0.0 && p.y < flipDrain.w + margin && distance(p.xz, flipDrain.xy) < flipDrain.z + margin;
}

struct Particle { vec3 p; bool alive; vec3 v; vec3 c[3]; };

// How hard the edges pull the water here toward the swell or still water (sim_waves.comp's), 0 away from them.
float flipPull(vec3 p) {
    float width = flipZones.x;
    if (width <= 0.0) return 0.0;
    float lx = float(simNX()) * simH(), lz = float(simNZ()) * simH();
    float inflow = p.x < width ? 1.0 - p.x / width : 0.0;
    float edge = min(min(lx - p.x, p.z), lz - p.z);
    float outflow = edge < width ? 1.0 - edge / width : 0.0;
    return max(inflow * inflow, outflow * outflow);
}

// The level the edges hold the water to here: the swell's at the windward edge, still water's (0) at the others.
float flipTarget(vec3 p) {
    float width = flipZones.x;
    float lx = float(simNX()) * simH(), lz = float(simNZ()) * simH();
    float inflow = p.x < width ? 1.0 - p.x / width : 0.0;
    float edge = min(min(lx - p.x, p.z), lz - p.z);
    float outflow = edge < width ? 1.0 - edge / width : 0.0;
    // Where the windward zone meets a side's, the swell fades into still water across the corner (a step between them
    // along its diagonal set seeding against deleting there, and the sea shook itself apart from it).
    inflow *= inflow;
    outflow *= outflow;
    float share = inflow + outflow > 0.0 ? inflow / (inflow + outflow) : 0.0;
    float k = 6.2831853 / flipZones.y, omega = sqrt(simGeom.w * k);
    return share * flipZones.z * cos(k * p.x - omega * flipZones.w);
}

// Whether band cell c's particles are spray: two or fewer, over a cell not mostly full -- water thrown into the air,
// not a thin crest on the sea (count: a cell's particles, the last step's; cells outside the band count none).
bool flipSpray(int here, int below) { return here <= 2 && below < 6; }

uint flipHash(uint a, uint b) {
    uint h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u) * 0x85EBCA77u;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return h;
}
float flipRandom(uint a, uint b) { return float(flipHash(a, b) >> 8) / 16777216.0; }

// A band cell (x, band row from 0, z) as the level set's index.
uint flipCell(ivec3 c) { return uint(c.x + simNX() * (c.y + (simRows() - 1) * c.z)); }
ivec3 flipCellOf(vec3 p) {
    float h = simH();
    return ivec3(floor(p.x / h), floor((p.y - simGeom.y) / h), floor(p.z / h));
}
vec3 flipCentre(ivec3 c) { float h = simH(); return vec3((float(c.x) + 0.5) * h, simGeom.y + (float(c.y) + 0.5) * h, (float(c.z) + 0.5) * h); }

// How many particles a band cell should hold where that is known; -1 where it is the particles' own say (at the
// surface). In the edges' zones, the share of eight their level leaves under water; in the band's lowest row over the
// open sea's deep (openDeep: no land under it), eight; and under water -- the cell above holding most of a cell's
// worth (above: its count) -- eight. (FLIP's particles drift into clumps and gaps as they go, the solve being
// inexact: a gap left deep in the sea read as air, a bubble the sea fell into. These are thinned and filled.)
int flipWanted(ivec3 c, bool openDeep, int above) {
    vec3 centre = flipCentre(c);
    float h = simH(), bottomY = centre.y - 0.5 * h, level;
    if (flipPull(centre) > 0.1) {
        // Only cells wholly under the zone's level: the one its surface crosses is the particles' own (topped up and
        // thinned by turns there, a shore's in a zone flickered).
        level = flipTarget(centre);
        if (level < bottomY + h) return -1;
    } else if ((c.y == 0 && openDeep) || above >= 6) level = bottomY + h;
    else return -1;
    return int(round(8.0 * clamp((level - bottomY) / h, 0.0, 1.0)));
}
#endif
