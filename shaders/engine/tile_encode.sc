#ifndef TILE_ENCODE_SC
#define TILE_ENCODE_SC

// The GPU's tile-table encoder (graphics/gpu_tiles.h; docs/plans/gpu-compute.md, G8-G10): the engine's
// shaders/engine/tile_*.comp re-encode a chunk's table from a source table (and, for the blocks an edit touched,
// their cells), giving the bytes utils::tileTableOverCube gives for the same voxels. Both tables use the cube's
// layout (utils::tileCubeLayout): region and block boxes the whole cube, from the origin, x fastest.
//
// Seven passes, each over what it names:
//   tile_triage      a block an invocation: a block known whole without its bricks (empty, or solid of one slot) gets
//                    its record, entry and start; the rest are listed for the two brick passes
//   tile_stats       a listed block a group (64: a brick an invocation): its masks, and its leaves and bytes, counted
//   tile_regions     a region a group (64: a block an invocation): its masks; its blocks' runs placed in it
//   tile_scan        one group: each region's run of leaves and bytes placed in the table
//   tile_clear       the destination's material words zeroed (bytes are or-ed in)
//   tile_write       a listed block a group: its entry, its full bricks' bytes, its leaves and theirs
//   tile_regions_write  a region a group: its entry, its start, its solid blocks' bytes
// A block an edit touched is re-encoded from its voxels, canonical as the CPU's encodeLeaves makes it: a brick of
// 64 voxels of one slot is full, a leaf is uniform when its slots are all one, and a block of 64 full bricks of one
// slot is solid. Any other is carried over as the source holds it, as the CPU's readBlock carries it.

// Buffers. Tables are uint words: texel t is words 4t..4t+3. Material bytes four to a word, little-endian.
PJV_BUFFER(0) TileSrc      { uint src[]; };
PJV_BUFFER(1) TileSrcBytes { uint srcBytes[]; };
PJV_BUFFER(2) TileDst      { uint dst[]; };
PJV_BUFFER(3) TileDstBytes { uint dstBytes[]; };
// The encoder's own words (graphics/gpu_tiles.cpp lays them out; tileWork names where each part starts):
//   header     48 words: leaves, bytes, 1 when either passed its capacity, then the edit state (pjv_gpu_edit.sc)
//   touched    a word a block: 0, or what an edit made of it (PJV_EDIT_KIND_*: its cells, cleared, solid)
//   blockRec   8 words a block: occupied hi, lo, full hi, lo, flags (1 occupied, 2 solid; slot << 8), leaves,
//              full-brick bytes, leaf bytes
//   blockLocal 2 words a block: its first leaf and its first byte, from its region's
//   regionRec  4 words a region: full blocks, leaves, bytes, 0
//   regionBase 2 words a region: its first leaf and its first byte in the table
//   triage     4 words, then a word a block: how many blocks are listed, the brick passes' groups (256, rows, 1:
//              their indirect arguments), then the listed blocks' indices (in no order: what each writes is placed
//              by the scan). tile_regions_write empties it for the next encode.
#include <pjv_gpu_edit.sc>
#define work pjvEditWork
// An edited block's voxels (pjv_gpu_edit.sc's cells slots): 4096 cells, 16 bits each (0 empty, slot + 1), two to a
// word, x fastest.
#define cells pjvEditCells

uniform vec4 tileLayout;    // the cube layout: region starts, block masks, block starts, leaf start (texels)
uniform vec4 tileDims;      // blocks an axis, regions an axis, the destination's leaf and byte capacity
uniform vec4 tileWork;      // where touched, blockRec, blockLocal, regionRec start in `work`
uniform vec4 tileWork2;     // where regionBase and triage start in `work`; zw unused

#define PJV_TILE_REGION_MASKS 1u
uint pjvTileRegionStarts() { return uint(tileLayout.x); }
uint pjvTileBlockMasks()   { return uint(tileLayout.y); }
uint pjvTileBlockStarts()  { return uint(tileLayout.z); }
uint pjvTileLeafStart()    { return uint(tileLayout.w); }
int  pjvTileBlocks()       { return int(tileDims.x); }
int  pjvTileRegions()      { return int(tileDims.y); }
uint pjvTileTouched()      { return uint(tileWork.x); }
uint pjvTileBlockRec()     { return uint(tileWork.y); }
uint pjvTileBlockLocal()   { return uint(tileWork.z); }
uint pjvTileRegionRec()    { return uint(tileWork.w); }
uint pjvTileRegionBase()   { return uint(tileWork2.x); }
uint pjvTileTriage()       { return uint(tileWork2.y); }

// A child's Z-order at `l` (0..3 an axis) in its 4^3 parent, and back.
uint pjvTileZ(ivec3 l) {
    uvec3 u = uvec3(l);
    return (u.x & 1u) | ((u.y & 1u) << 1u) | ((u.z & 1u) << 2u) | ((u.x & 2u) << 2u) | ((u.y & 2u) << 3u) | ((u.z & 2u) << 4u);
}
ivec3 pjvTileChildAt(uint z) {
    return ivec3(int((z & 1u) | ((z >> 2u) & 2u)), int(((z >> 1u) & 1u) | ((z >> 3u) & 2u)), int(((z >> 2u) & 1u) | ((z >> 4u) & 2u)));
}

// Masks: hi:lo, bit 63 is Z-order 0.
bool pjvTileBit(uvec2 m, uint z) { return z < 32u ? ((m.x >> (31u - z)) & 1u) != 0u : ((m.y >> (63u - z)) & 1u) != 0u; }
uvec2 pjvTileBitMask(uint z) { return z < 32u ? uvec2(0x80000000u >> z, 0u) : uvec2(0u, 0x80000000u >> (z - 32u)); }
// The set bits before child z.
uint pjvTileRank(uvec2 m, uint z) {
    if (z == 0u) return 0u;
    if (z < 32u) return uint(bitCount(m.x >> (32u - z)));
    if (z == 32u) return uint(bitCount(m.x));
    return uint(bitCount(m.x)) + uint(bitCount(m.y >> (64u - z)));
}
uint pjvTileCount(uvec2 m) { return uint(bitCount(m.x) + bitCount(m.y)); }

int pjvTileBlockIndex(ivec3 b) { int n = pjvTileBlocks(); return b.x + n * (b.y + n * b.z); }
int pjvTileRegionIndex(ivec3 r) { int n = pjvTileRegions(); return r.x + n * (r.y + n * r.z); }
ivec3 pjvTileBlockAt(uint i) { int n = pjvTileBlocks(); return ivec3(int(i) % n, (int(i) / n) % n, int(i) / (n * n)); }

// The block a brick pass's group takes from the triage's list (groups 256 a row); false past its end. The group's
// branch: take it before any barrier.
bool pjvTileListedBlock(out ivec3 block) {
    uint i = gl_WorkGroupID.x + 256u * gl_WorkGroupID.y;
    block = ivec3(0);
    if (i >= work[pjvTileTriage()]) return false;
    block = pjvTileBlockAt(work[pjvTileTriage() + 4u + i]);
    return true;
}

uint pjvTileSrcByte(uint i) { return (srcBytes[i >> 2u] >> ((i & 3u) * 8u)) & 0xFFu; }
void pjvTileDstByte(uint i, uint value) {
    if (i < uint(tileDims.w)) atomicOr(dstBytes[i >> 2u], (value & 0xFFu) << ((i & 3u) * 8u));
}

// One 4^3 brick of the block being encoded, as its source holds it. Its k-th set voxel's slot: `slot` when
// `step` is 0 (one slot for the brick), else the source byte `base + k` (a leaf's run) -- or, from `cells`,
// read off them (`cellBase` set).
struct PjvTileBrick {
    uvec2 mask;
    uint slot;       // the slot when all are one (step 0)
    uint base;       // the first byte of its run in srcBytes
    uint step;       // 0: one slot; 1: a run of bytes
    int cellBase;    // >= 0: the block's first cell word in `cells`, the brick's voxels read there
    uint brickZ;     // the brick's Z-order in its block (for cells)
};

uint pjvTileCell(int cellBase, ivec3 p) {
    uint i = uint(p.x + 16 * (p.y + 16 * p.z));
    return (cells[uint(cellBase) + (i >> 1u)] >> ((i & 1u) * 16u)) & 0xFFFFu;
}

// The slot of voxel z of the brick (z must be set), and k, its rank among the set ones.
uint pjvTileBrickSlot(PjvTileBrick b, uint z, uint k) {
    if (b.cellBase >= 0) return pjvTileCell(b.cellBase, pjvTileChildAt(b.brickZ) * 4 + pjvTileChildAt(z)) - 1u;
    if (b.step == 0u) return b.slot;
    return pjvTileSrcByte(b.base + k);
}

PjvTileBrick pjvTileReadTableBrick(ivec3 block, uint zr);

// Whether a block no edit touched is solid in the source (its region's full mask): what the encoder carries it over
// as, as the CPU's readBlock.
bool pjvTileSourceSolid(ivec3 block) {
    ivec3 region = block / 4;
    uint rt = (PJV_TILE_REGION_MASKS + uint(pjvTileRegionIndex(region))) * 4u;
    return pjvTileBit(uvec2(src[rt + 2u], src[rt + 3u]), pjvTileZ(block - region * 4));
}
bool pjvTileCarried(ivec3 block) { return work[pjvTileTouched() + uint(pjvTileBlockIndex(block))] == 0u; }

// Brick `zr` of block `block` from the source: an edited block from its cells, any other from the source table.
PjvTileBrick pjvTileReadBrick(ivec3 block, uint zr) {
    PjvTileBrick b;
    b.mask = uvec2(0u);
    b.slot = 0u;
    b.base = 0u;
    b.step = 0u;
    b.cellBase = -1;
    b.brickZ = zr;
    int bi = pjvTileBlockIndex(block);
    uint touched = work[pjvTileTouched() + uint(bi)];
    uint kind = touched >> 30u;
    if (kind == PJV_EDIT_KIND_CLEAR) return b;
    if (kind == PJV_EDIT_KIND_SOLID) {
        b.mask = uvec2(0xFFFFFFFFu);
        b.slot = touched & 0xFFu;
        return b;
    }
    if (kind == PJV_EDIT_KIND_CELLS) {
        b.cellBase = int((touched & 0x3FFFFFFFu) * 2048u);
        for (uint z = 0u; z < 64u; z++) {
            ivec3 p = pjvTileChildAt(zr) * 4 + pjvTileChildAt(z);
            if (pjvTileCell(b.cellBase, p) != 0u) b.mask |= pjvTileBitMask(z);
        }
        return b;
    }
    return pjvTileReadTableBrick(block, zr);
}

// The same from the source table alone, whatever an edit made of the block (the edit decode pass).
PjvTileBrick pjvTileReadTableBrick(ivec3 block, uint zr) {
    PjvTileBrick b;
    b.mask = uvec2(0u);
    b.slot = 0u;
    b.base = 0u;
    b.step = 0u;
    b.cellBase = -1;
    b.brickZ = zr;
    int bi = pjvTileBlockIndex(block);
    ivec3 region = block / 4;
    int ri = pjvTileRegionIndex(region);
    uint rt = (PJV_TILE_REGION_MASKS + uint(ri)) * 4u;
    uvec2 rOcc = uvec2(src[rt], src[rt + 1u]), rFull = uvec2(src[rt + 2u], src[rt + 3u]);
    uint zb = pjvTileZ(block - region * 4);
    if (!pjvTileBit(rOcc, zb)) return b;
    if (pjvTileBit(rFull, zb)) {   // a solid block: every brick full, its one slot
        b.mask = uvec2(0xFFFFFFFFu);
        b.slot = pjvTileSrcByte(src[pjvTileRegionStarts() * 4u + uint(ri)] + pjvTileRank(rFull, zb));
        return b;
    }
    uint bt = (pjvTileBlockMasks() + uint(bi)) * 4u;
    uvec2 occ = uvec2(src[bt], src[bt + 1u]), full = uvec2(src[bt + 2u], src[bt + 3u]);
    if (!pjvTileBit(occ, zr)) return b;
    uint start0 = src[pjvTileBlockStarts() * 4u + uint(bi) * 2u], start1 = src[pjvTileBlockStarts() * 4u + uint(bi) * 2u + 1u];
    if (pjvTileBit(full, zr)) {
        b.mask = uvec2(0xFFFFFFFFu);
        b.slot = pjvTileSrcByte(start1 + pjvTileRank(full, zr));
        return b;
    }
    uint leaf = (pjvTileLeafStart() + start0 + pjvTileRank(occ & ~full, zr)) * 4u;
    b.mask = uvec2(src[leaf], src[leaf + 1u]);
    uint data3 = src[leaf + 2u];
    if ((data3 & 2u) != 0u) b.slot = pjvTileSrcByte(data3 >> 2u);
    else { b.base = data3 >> 2u; b.step = 1u; }
    return b;
}

// What the encoder makes of a brick: its voxel count, whether its slots are all one (and the first), full.
struct PjvTileBrickCode {
    uint count;
    bool oneSlot;
    uint first;
    bool full;
    uint bytes;   // its leaf's run: 1 when uniform, else count; 0 when empty or full
};

PjvTileBrickCode pjvTileEncodeBrick(PjvTileBrick b) {
    PjvTileBrickCode c;
    c.count = pjvTileCount(b.mask);
    c.oneSlot = true;
    c.first = 0u;
    if (c.count > 0u) {
        if (b.cellBase < 0) {
            // Carried over from the source as it is, as the CPU's readBlock does: a leaf's run is one slot when the
            // leaf says so, never re-proved voxel by voxel.
            c.first = b.step == 0u ? b.slot : pjvTileSrcByte(b.base);
            c.oneSlot = b.step == 0u;
        } else {
            uint k = 0u;
            for (uint z = 0u; z < 64u; z++) {
                if (!pjvTileBit(b.mask, z)) continue;
                uint s = pjvTileBrickSlot(b, z, k);
                if (k == 0u) c.first = s;
                else if (s != c.first) { c.oneSlot = false; break; }
                k++;
            }
        }
    }
    c.full = c.count == 64u && c.oneSlot;
    c.bytes = (c.count == 0u || c.full) ? 0u : (c.oneSlot ? 1u : c.count);
    return c;
}

#endif
