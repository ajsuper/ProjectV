#ifndef PJV_GPU_VOXELS_SC
#define PJV_GPU_VOXELS_SC

// Writing a GPU-written chunk's voxels from a compute job (graphics/gpu_voxels.h, docs/plans/gpu-compute.md G5).
// The chunk's leaves are a storage buffer, one uvec4 a 4^3 brick of its box, in pjvDenseLeafIndex order:
//
//     PJV_BUFFER(0) Leaves { uvec4 leaves[]; };
//     uvec2 mask = uvec2(0u);
//     ... pjvLeafSet(mask, voxelInBrick) for each solid voxel ...
//     leaves[pjvDenseLeafIndex(brick, bricks)] = pjvGpuLeaf(mask, materialOffset);
//
// A leaf is uniform: one material for its brick (an offset into the materials makeGpuVoxels was given).

// A child's Z-order (0..63) at `l` (0..3 an axis) in its 4^3 parent: x0 | y0<<1 | z0<<2 | x1<<3 | y1<<4 | z1<<5.
uint pjvChildZOrder(ivec3 l) {
    uvec3 u = uvec3(l);
    return (u.x & 1u) | ((u.y & 1u) << 1u) | ((u.z & 1u) << 2u) | ((u.x & 2u) << 2u) | ((u.y & 2u) << 3u) | ((u.z & 2u) << 4u);
}

// Brick `brick`'s leaf in a dense table of `bricks` (whole blocks): its block's index, x fastest, * 64, plus the
// brick's Z-order in the block (utils::denseTileLeafIndex).
uint pjvDenseLeafIndex(ivec3 brick, ivec3 bricks) {
    ivec3 blocks = bricks / 4, block = brick / 4;
    return uint(block.x + blocks.x * (block.y + blocks.y * block.z)) * 64u + pjvChildZOrder(brick - block * 4);
}

// Sets voxel `v` (0..3 an axis, in its brick) in a leaf's mask (x the high word: bit 63 is Z-order 0).
void pjvLeafSet(inout uvec2 mask, ivec3 v) {
    uint z = pjvChildZOrder(v);
    if (z < 32u) mask.x |= 0x80000000u >> z;
    else mask.y |= 0x80000000u >> (z - 32u);
}

// A uniform leaf of `mask`, its voxels material offset `materialOffset` (encodeLeafNode(offset, true)).
uvec4 pjvGpuLeaf(uvec2 mask, uint materialOffset) { return uvec4(mask.x, mask.y, (materialOffset << 2u) | 3u, 0u); }

#endif
