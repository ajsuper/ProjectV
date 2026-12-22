// sea_common.sc -- what sea_classify.comp and sea_cells.comp share: the chunk's place in the sea, the time, the shape,
// the buffers, and the counts they add to.
#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_arithmetic : require

uniform vec4 seaChunk;   // xz: the chunk's corner in the sea's voxels; y: the sea level in the chunk's voxels; w: the first slot
uniform vec4 seaTime;    // x: now; z: 1 to name every block (the first frame, or after a frame lost); w: the clear
                         // water's bottom, voxels from the sea level
uniform vec4 seaShape;   // x: the graded layer's voxels; y: the depths' flow; z: the sea's columns a side; w: 1 clear

// Counts this frame (main.cpp zeroes them, reads them back): voxels the cells jobs changed, voxels they decided, blocks
// the classify jobs changed whole, blocks they sent to cells.
PJV_BUFFER(0) SeaCounts { uint seaCounts[]; };
// A column's surface (surface.comp): height, foam, crest, the ground's top (voxels from the sea level; -1e9: none).
PJV_BUFFER(1) SeaSurface { vec4 seaSurface[]; };
// A block column's lowest and highest surface voxel (surface.comp), now and a frame ago.
#ifndef SEA_NO_RANGES   // sea_cells.comp reads none, and takes slot 2 for the land
PJV_BUFFER(2) SeaRangeNow { ivec2 seaRangeNow[]; };
PJV_BUFFER(3) SeaRangeBefore { ivec2 seaRangeBefore[]; };
#endif

void seaCount(uint index, uint n) {
    uint total = subgroupAdd(n);
    if (subgroupElect() && total > 0u) atomicAdd(seaCounts[index], total);
}

// The sea's voxel for a chunk's voxel.
ivec3 seaVoxelAt(ivec3 local) { return ivec3(int(seaChunk.x) + local.x, local.y - int(seaChunk.y), int(seaChunk.z) + local.z); }
