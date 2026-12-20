#ifndef PJV_GPU_EDIT_SC
#define PJV_GPU_EDIT_SC

// Editing a chunk's voxels from a compute job (graphics/gpu_edit.h; docs/plans/gpu-compute.md, E2, G15-G17). Three
// kinds of job, each queued as a stage by the program; the engine runs the rest and re-encodes the chunk's tile
// table at the frame's end, as the CPU's editTileBlocks and applyTileEdits would.
//
// A block stage's classify job: an invocation a candidate block (GpuEditable::editBlocks: a list or a box),
//     ivec3 block;
//     if (!pjvEditCandidate(block)) return;
//     if (allInside) pjvEditBlockSolid(block, slot); else if (allOutside) pjvEditBlockClear(block);
//     else if (crossed) pjvEditBlockCells(block);   // its voxels, to the cells job; a block not named is left as it is
//     (or pjvEditBlockFillEmpty(block, slot): its empty voxels filled, the rest kept -- the CPU's TileBlockOp::FillEmpty)
// ... and its cells job: an invocation a voxel of each block put into cells (its workgroup must tile 16^3),
//     PjvEditCell c;
//     if (!pjvEditCellAt(c)) return;                      // c.voxel: in the chunk
//     uint old = pjvEditCellGet(c);                       // 0 empty, slot + 1
//     pjvEditCellSet(c, inside(c.voxel) ? slot + 1u : old);
// A voxel stage's job: any invocations, appending edits; on each voxel the largest (key, value) wins (G17):
//     pjvVoxelEdit(voxel, slot + 1u, key);                // or value 0: cleared; key: 23 bits
//
// Buffers 4-6 are the engine's in these jobs; a job's own are 0-3 and 7.

// The edit state's header (words): written by the engine, read here.
#define PJV_EDIT_HELD            2u    // the last encode did not fit its table: its edits are kept staged
#define PJV_EDIT_OVERFLOW        3u    // 1 cells, 2 voxel edits, 4 edit maps: a stage that ran out of room
#define PJV_EDIT_BLOCKS          4u    // the chunk's blocks an axis
#define PJV_EDIT_TOUCHED         5u    // where the touched words start (a word a block)
#define PJV_EDIT_CELLS_CAP       6u
#define PJV_EDIT_CELLS_USED      7u
#define PJV_EDIT_STAGE_COUNT     8u    // blocks this block stage put into cells (the stage list)
#define PJV_EDIT_STAGE_NEW       9u    // the first cells slot this stage allocated
#define PJV_EDIT_EDITS_COUNT     10u
#define PJV_EDIT_EDITS_CAP       11u
#define PJV_EDIT_STAGE_LIST      12u   // where the stage list starts
#define PJV_EDIT_SLOT_BLOCK      13u   // where each cells slot's block index starts
#define PJV_EDIT_SLOT_PRIOR      14u   // where each cells slot's touched word before it starts
#define PJV_EDIT_MAPS_USED       15u
#define PJV_EDIT_MAPS_CAP        16u
#define PJV_EDIT_SLOT_MAP        17u   // where each cells slot's edit map (+1, 0 none) starts
#define PJV_EDIT_STAGE_EDITS     18u   // the first voxel edit of this voxel stage
#define PJV_EDIT_STAGE_FILLS     19u   // blocks this block stage fills (FillEmpty), listed from the stage list's end
#define PJV_EDIT_CAND_COUNT      32u   // this block stage's candidates
#define PJV_EDIT_CAND_BASE       33u   // their first entry in the list, 0xFFFFFFFF: a box
#define PJV_EDIT_CAND_BOX        34u   // the box: origin xyz, then size xyz (blocks)
// A block's touched word: 0 untouched; the kind in the top two bits.
#define PJV_EDIT_KIND_CELLS      1u    // its cells slot in the low 30 bits
#define PJV_EDIT_KIND_CLEAR      2u
#define PJV_EDIT_KIND_SOLID      3u    // its slot in the low 8 bits

// Compute shaders only (pjv_compat.glsl defines PJV_STAGE_COMPUTE): the rest uses their built-ins.
#if defined(PJV_STAGE_COMPUTE)
PJV_BUFFER(4) PjvEditWork  { uint pjvEditWork[]; };
PJV_BUFFER(5) PjvEditCells { uint pjvEditCells[]; };    // a cells slot: 4096 cells, 16 bits each, x fastest
PJV_BUFFER(6) PjvEditList  { uvec4 pjvEditList[]; };    // a block stage's candidates; a voxel stage's edits

int pjvEditBlocks() { return int(pjvEditWork[PJV_EDIT_BLOCKS]); }
int pjvEditBlockIndex(ivec3 b) { int n = pjvEditBlocks(); return b.x + n * (b.y + n * b.z); }
bool pjvEditInCube(ivec3 b) { return all(greaterThanEqual(b, ivec3(0))) && all(lessThan(b, ivec3(pjvEditBlocks()))); }

// This invocation's candidate block (classify jobs: run over the stage's candidates).
bool pjvEditCandidate(out ivec3 block) {
    uint i = gl_GlobalInvocationID.x;
    block = ivec3(0);
    if (i >= pjvEditWork[PJV_EDIT_CAND_COUNT]) return false;
    uint base = pjvEditWork[PJV_EDIT_CAND_BASE];
    if (base == 0xFFFFFFFFu) {
        uvec3 size = uvec3(pjvEditWork[PJV_EDIT_CAND_BOX + 3u], pjvEditWork[PJV_EDIT_CAND_BOX + 4u], pjvEditWork[PJV_EDIT_CAND_BOX + 5u]);
        uvec3 local = uvec3(i % size.x, (i / size.x) % size.y, i / (size.x * size.y));
        block = ivec3(local) + ivec3(pjvEditWork[PJV_EDIT_CAND_BOX], pjvEditWork[PJV_EDIT_CAND_BOX + 1u], pjvEditWork[PJV_EDIT_CAND_BOX + 2u]);
    } else {
        block = ivec3(pjvEditList[base + i].xyz);
    }
    return pjvEditInCube(block);
}

void pjvEditFlagOverflow(uint bit) { atomicOr(pjvEditWork[PJV_EDIT_OVERFLOW], bit); }

// The block's cells slot this frame, allocated (and queued to be decoded from what the block is now) if it has
// none. Any number of invocations may ask for one block at once: one claims it, and the others get
// PJV_EDIT_PENDING (the slot exists by the next dispatch). 0xFFFFFFFF when out of room.
#define PJV_EDIT_PENDING 0x3FFFFFFFu
uint pjvEditEnsureCells(int bi) {
    uint at = pjvEditWork[PJV_EDIT_TOUCHED] + uint(bi);
    uint old = pjvEditWork[at];
    if ((old >> 30u) == PJV_EDIT_KIND_CELLS) return old & 0x3FFFFFFFu;
    const uint claimed = (PJV_EDIT_KIND_CELLS << 30u) | PJV_EDIT_PENDING;
    uint seen = atomicCompSwap(pjvEditWork[at], old, claimed);
    if (seen != old) return (seen >> 30u) == PJV_EDIT_KIND_CELLS ? (seen & 0x3FFFFFFFu) : PJV_EDIT_PENDING;
    uint slot = atomicAdd(pjvEditWork[PJV_EDIT_CELLS_USED], 1u);
    if (slot >= pjvEditWork[PJV_EDIT_CELLS_CAP]) {
        pjvEditFlagOverflow(1u);
        atomicExchange(pjvEditWork[at], old);   // left as it was
        return 0xFFFFFFFFu;
    }
    pjvEditWork[pjvEditWork[PJV_EDIT_SLOT_BLOCK] + slot] = uint(bi);
    pjvEditWork[pjvEditWork[PJV_EDIT_SLOT_PRIOR] + slot] = old;
    pjvEditWork[pjvEditWork[PJV_EDIT_SLOT_MAP] + slot] = 0u;
    atomicExchange(pjvEditWork[at], (PJV_EDIT_KIND_CELLS << 30u) | slot);
    return slot;
}

// Classify: what this stage does to `block` (each candidate named at most once a stage).
void pjvEditBlockClear(ivec3 block) {
    if (!pjvEditInCube(block)) return;
    pjvEditWork[pjvEditWork[PJV_EDIT_TOUCHED] + uint(pjvEditBlockIndex(block))] = PJV_EDIT_KIND_CLEAR << 30u;
}
void pjvEditBlockSolid(ivec3 block, uint slot) {
    if (!pjvEditInCube(block)) return;
    pjvEditWork[pjvEditWork[PJV_EDIT_TOUCHED] + uint(pjvEditBlockIndex(block))] = (PJV_EDIT_KIND_SOLID << 30u) | (slot & 0xFFu);
}
void pjvEditBlockCells(ivec3 block) {
    if (!pjvEditInCube(block)) return;
    int bi = pjvEditBlockIndex(block);
    if (pjvEditEnsureCells(bi) == 0xFFFFFFFFu) return;   // (a stage names a block once: never pending here)
    uint i = atomicAdd(pjvEditWork[PJV_EDIT_STAGE_COUNT], 1u);
    if (i < pjvEditWork[PJV_EDIT_CELLS_CAP]) pjvEditWork[pjvEditWork[PJV_EDIT_STAGE_LIST] + i] = uint(bi);
}

// FillEmpty: the block's empty voxels filled with `slot`, its solid ones kept, as the CPU's TileBlockOp::FillEmpty.
// Cleared earlier this frame: solid. Solid: as it is. Otherwise its cells, filled by the engine (edit_fill.comp)
// before the stage's cells job, which does not see it.
void pjvEditBlockFillEmpty(ivec3 block, uint slot) {
    if (!pjvEditInCube(block)) return;
    int bi = pjvEditBlockIndex(block);
    uint at = pjvEditWork[PJV_EDIT_TOUCHED] + uint(bi);
    uint kind = pjvEditWork[at] >> 30u;
    if (kind == PJV_EDIT_KIND_CLEAR) { pjvEditWork[at] = (PJV_EDIT_KIND_SOLID << 30u) | (slot & 0xFFu); return; }
    if (kind == PJV_EDIT_KIND_SOLID) return;
    if (pjvEditEnsureCells(bi) == 0xFFFFFFFFu) return;
    uint i = atomicAdd(pjvEditWork[PJV_EDIT_STAGE_FILLS], 1u), cap = pjvEditWork[PJV_EDIT_CELLS_CAP];
    if (i < cap) pjvEditWork[pjvEditWork[PJV_EDIT_STAGE_LIST] + cap - 1u - i] = uint(bi) | ((slot & 0xFFu) << 24u);
}

// Cells: this invocation's voxel of a block the stage put into cells.
struct PjvEditCell {
    ivec3 voxel;   // in the chunk
    uint word;     // its word in pjvEditCells
    uint shift;    // 0 or 16
};

bool pjvEditCellAt(out PjvEditCell c) {
    c.voxel = ivec3(0);
    c.word = 0u;
    c.shift = 0u;
    uvec3 tiles = uvec3(16u) / gl_WorkGroupSize;   // the groups a block takes, an axis
    uint perBlock = tiles.x * tiles.y * tiles.z;
    uint group = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
    uint entry = group / perBlock, sub = group % perBlock;
    if (entry >= min(pjvEditWork[PJV_EDIT_STAGE_COUNT], pjvEditWork[PJV_EDIT_CELLS_CAP])) return false;
    uint bi = pjvEditWork[pjvEditWork[PJV_EDIT_STAGE_LIST] + entry];
    uint touched = pjvEditWork[pjvEditWork[PJV_EDIT_TOUCHED] + bi];
    if ((touched >> 30u) != PJV_EDIT_KIND_CELLS) return false;   // a later Clear/Solid in this stage: not by contract
    uint slot = touched & 0x3FFFFFFFu;
    uvec3 tile = uvec3(sub % tiles.x, (sub / tiles.x) % tiles.y, sub / (tiles.x * tiles.y));
    uvec3 local = tile * gl_WorkGroupSize + gl_LocalInvocationID;
    int n = pjvEditBlocks();
    ivec3 block = ivec3(int(bi) % n, (int(bi) / n) % n, int(bi) / (n * n));
    c.voxel = block * 16 + ivec3(local);
    uint cell = local.x + 16u * (local.y + 16u * local.z);
    c.word = slot * 2048u + (cell >> 1u);
    c.shift = (cell & 1u) * 16u;
    return true;
}
uint pjvEditCellGet(PjvEditCell c) { return (pjvEditCells[c.word] >> c.shift) & 0xFFFFu; }
// `value`: 0 empty, slot + 1 (a slot 0..255).
void pjvEditCellSet(PjvEditCell c, uint value) {
    atomicAnd(pjvEditCells[c.word], ~(0xFFFFu << c.shift));
    atomicOr(pjvEditCells[c.word], (value & 0xFFFFu) << c.shift);
}

// A voxel stage: one edit of voxel `voxel` (in the chunk) to `value` (0 cleared, slot + 1), ordered by `key`.
void pjvVoxelEdit(ivec3 voxel, uint value, uint key) {
    if (!pjvEditInCube(voxel / 16) || any(lessThan(voxel, ivec3(0)))) return;
    uint i = atomicAdd(pjvEditWork[PJV_EDIT_EDITS_COUNT], 1u);
    if (i >= pjvEditWork[PJV_EDIT_EDITS_CAP]) { pjvEditFlagOverflow(2u); return; }
    uvec3 u = uvec3(voxel);
    pjvEditList[i] = uvec4(u.x | (u.y << 10u) | (u.z << 20u), min(value, 256u), key & 0x7FFFFFu, 0u);
}

#endif   // PJV_STAGE_COMPUTE
#endif
