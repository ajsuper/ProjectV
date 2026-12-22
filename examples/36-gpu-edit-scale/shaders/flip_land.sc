// flip_land.sc -- the land at the voxel, as the particles meet it (SeaSim::setLand): a bit a voxel of a column, from the
// band's bottom up. Needs PJV_BUFFER(4) Land { uint landBits[]; } declared first, and flip_common.sc's flipGround.

// Whether the voxel holding p is land. Under the band: the tall cells' (never land here); over it: air.
bool flipLandAt(vec3 p) {
    if (flipGround.x < 0.5) return false;
    float vpm = flipGround.y;
    int side = int(flipGround.z);
    ivec3 v = ivec3(floor(p.x * vpm), floor((p.y - simGeom.y) * vpm), floor(p.z * vpm));
    int voxels = int(round(float(simRows() - 1) * simH() * vpm)), words = (voxels + 31) / 32;
    if (v.y < 0 || v.y >= voxels) return false;
    v.xz = clamp(v.xz, ivec2(0), ivec2(side - 1));
    uint word = landBits[uint(v.x + side * v.z) * uint(words) + uint(v.y / 32)];
    return ((word >> uint(v.y % 32)) & 1u) != 0u;
}

// The top of the voxel holding p (metres): where a particle in it is set on it.
float flipVoxelTop(vec3 p) {
    float vpm = flipGround.y;
    return simGeom.y + (floor((p.y - simGeom.y) * vpm) + 1.0) / vpm;
}
