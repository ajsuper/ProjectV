#ifndef PJV_VOXEL_POOL_SC
#define PJV_VOXEL_POOL_SC

// The voxel pool (data_structures/gpuData.h, docs/plans/scene-optimization.md D8, D9): every chunk's tile
// table and material bytes, in RGBA32U texels. Pages of 2^PJV_POOL_PAGE_SHIFT texels, each one layer of a
// texture array 2^PJV_POOL_WIDTH_SHIFT texels wide, an index being page << PJV_POOL_PAGE_SHIFT | offset.
// Two banks by kind -- voxelBank0 the tables (pjvGeometryTexel), voxelBank1 the material bytes
// (pjvMaterialByte) -- so no fetch chooses a bank: one that did cost the march 7-10%.
//
// Kept in step with gpuData.h by hand: GPU_POOL_WIDTH_SHIFT, GPU_POOL_PAGE_SHIFT.
#define PJV_POOL_WIDTH_SHIFT 12u
#define PJV_POOL_PAGE_SHIFT  24u

// The banks: unsigned array samplers (pjv_compat.glsl's USAMPLER2DARRAY: the stage is the binding).
#define PJV_USAMPLER2DARRAY(_name, _reg) USAMPLER2DARRAY(_name, _reg)
#define PJV_POOL_LOAD(_bank, _xy, _layer) texelFetch(_bank, ivec3(_xy, _layer), 0)
PJV_USAMPLER2DARRAY(voxelBank0, 14);
PJV_USAMPLER2DARRAY(voxelBank1, 9);

// Where texel `index` of a bank is: x, y in its layer, and the layer.
ivec3 pjvPoolCoord(uint index) {
    uint local = index & ((1u << PJV_POOL_PAGE_SHIFT) - 1u);
    return ivec3(int(local & ((1u << PJV_POOL_WIDTH_SHIFT) - 1u)), int(local >> PJV_POOL_WIDTH_SHIFT),
                 int(index >> PJV_POOL_PAGE_SHIFT));
}

// A texel of a chunk's tile table (or envelope), by its index in the geometry bank.
uvec4 pjvGeometryTexel(uint index) {
    ivec3 c = pjvPoolCoord(index);
    return PJV_POOL_LOAD(voxelBank0, c.xy, c.z);
}

// One material byte: byte `offset` of the bytes starting at texel `start` of the material bank. Sixteen
// to a texel, four to a word, little-endian, as the CPU copies them in.
uint pjvMaterialByte(uint start, uint offset) {
    ivec3 c = pjvPoolCoord(start + (offset >> 4u));
    uvec4 t = PJV_POOL_LOAD(voxelBank1, c.xy, c.z);
    uint word = t[(offset >> 2u) & 3u];
    return (word >> ((offset & 3u) * 8u)) & 0xFFu;
}

#endif
