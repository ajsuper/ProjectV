#ifndef PROJECTV_TILE_TABLE_H
#define PROJECTV_TILE_TABLE_H

#include <array>
#include <bitset>
#include <cstdint>
#include <memory>
#include <functional>
#include <vector>

#include "core/math.h"

// A chunk's tile table: its voxels as three fixed levels -- 64^3 regions, 16^3 blocks, 4^3 bricks --
// the form the GPU marches (docs/plans/voxel-storage-tiles.md).
//
// The region and block levels are dense over the box the chunk's content spans and addressed straight
// from a voxel's coordinate, as the block table's were, so no read waits on another. Each entry carries two masks
// over its 64 children:
//   occupied  which children hold anything
//   full      which children are entirely solid, all one material -- a "tile"
// A full child has nothing below it: its material is one byte in a list ranked by the full mask. Only
// partly filled bricks have leaves. So a solid interior costs a bit and a byte per brick (per block when
// the whole block is one material), where the tree64 it replaces paid a leaf node for every 4^3 of it:
// memory follows the surface, not the volume.
//
// Leaves keep the tree64's leaf encoding exactly (voxel mask; data3 = encodeLeafNode(material offset,
// uniform)), and a full child is read as a synthetic leaf -- every bit set, uniform, its material offset
// the tile's byte -- so everything that reads leaves (materials, animation, the peel) is unchanged.
//
// It is a blob's stored form (utils/blob_voxels.h), what .data v4 holds, and what the GPU is given as
// it is; buildTileTable makes one from a tree (an old file, the brick-map authoring path).
//
// Layout, in RGBA32U texels (4 words). The dense levels cover only the box the content spans -- in
// regions (64^3, the region level's own grid) and in blocks (16^3) -- not the chunk's whole cube, so a
// big, sparse chunk (a long pipe, a crane) pays for its box rather than its cube:
//   [0]                         header: region box origin, region box size - 1, block box origin, block
//                               box size - 1, each packed 10 bits an axis (x | y << 10 | z << 20)
//   [1, 1 + RC)                 region masks:  (occupied hi, occupied lo, full hi, full lo), RC the
//                               region box's volume, x-fastest over the box
//   [.., + RS)                  region starts: one word per region, four to a texel -- its first
//                               full-block material (region i: texel i/4, word i%4)
//   [.., + BC)                  block masks:   (occupied hi, occupied lo, full hi, full lo), BC the block
//                               box's volume, x-fastest over the box
//   [.., + BS)                  block starts:  two words per block, two blocks to a texel -- its first
//                               partial leaf (relative to the leaves) and its first full-brick material
//   [leafStart, ...)            leaves:        (voxel mask hi, lo, encodeLeafNode(material, uniform), 0),
//                               in rank order over each block's partial bricks (occupied & ~full)
// with RS = ceil(RC/4), BS = ceil(BC/2). A coordinate outside a box is empty. The region box holds the
// block box (block b is in region b/4); a region's mask bits are Z-orders of its blocks by their
// position in the chunk, so boxes never change what a bit means. Masks keep the tree's convention
// (bit 63 of hi:lo is Z-order child 0). Material offsets index `materials`. A block that is itself a
// full tile has nothing stored at its block entry: the region's full bit answers for all of it.
namespace projv::utils {
    struct TileTable {
        uint32_t resolution = 0;
        std::vector<uint32_t> texels;     // 4 words each; empty for an empty tree
        uint32_t leafStart = 0;           // the texel the leaves start at (TileLayout::leafStart)
        std::vector<uint8_t> materials;   // palette slots, indexed by the material offsets above
        // What it holds
        uint32_t fullBlocks = 0, fullBricks = 0, partialBricks = 0;
    };

    // Where a table's arrays are, from its header texel.
    struct TileLayout {
        core::ivec3 regionOrigin{0}, regionDims{0}, blockOrigin{0}, blockDims{0};
        size_t regionCount = 0, blockCount = 0;
        size_t regionMasks = 1, regionStarts = 1, blockMasks = 1, blockStarts = 1, leafStart = 1;
        // A region's / block's index in its box (chunk coordinates of the region / block), -1 outside it.
        int64_t regionIndex(core::ivec3 region) const;
        int64_t blockIndex(core::ivec3 block) const;
    };
    TileLayout tileTableLayout(const TileTable& table);

    // The tile table of `tree64` (3 words per node, root first) and its materials. `strayLeaves`, when
    // given, counts leaves found above the 4^3 level, which no tree the engine builds or downsamples
    // contains, and which the table cannot represent (they are dropped).
    TileTable buildTileTable(const std::vector<uint32_t>& tree64, const std::vector<uint8_t>& materialIDs,
                             uint32_t resolution, uint32_t* strayLeaves = nullptr);

    // One 16^3 block's voxels as a dense grid, x-fastest: 0 empty, slot + 1 solid (16 bits, so slot 255
    // is not empty).
    using TileBlockCells = std::array<uint16_t, 4096>;

    // A table built a 16^3 block at a time, for code that makes voxels rather than editing them (a world
    // generator): each block is encoded as it is added, so only encoded blocks are held. Gives the table
    // buildTileTable gives for the same voxels. In a table of resolution 4, only cells x, y, z < 4 of
    // block (0, 0, 0) count.
    class TileTableBuilder {
    public:
        explicit TileTableBuilder(uint32_t resolution);
        ~TileTableBuilder();
        TileTableBuilder(TileTableBuilder&&) noexcept;
        TileTableBuilder& operator=(TileTableBuilder&&) noexcept;
        // Block `block` (in 16^3 blocks, inside the table's cube) is `cells`; added again, the last wins.
        // An empty block is dropped.
        void add(core::ivec3 block, const TileBlockCells& cells);
        // Block `block` solid, all `slot`.
        void addSolid(core::ivec3 block, uint8_t slot);
        // Takes `other`'s blocks, which replace any of these at the same place; `other` is empty after. Builders
        // filled on different threads (disjoint blocks) merge into one table this way.
        void absorb(TileTableBuilder&& other);
        // The table; the builder is empty after.
        TileTable finish();
    private:
        struct Blocks;
        uint32_t resolution_;
        std::unique_ptr<Blocks> blocks_;
    };

    // Whether voxel `v` is set, looked up the way the shader does: region, block, then a tile or a leaf.
    // On a hit, `slot` is its palette slot.
    bool tileTableVoxel(const TileTable& table, const core::ivec3& v, uint8_t* slot = nullptr);
    // A dense table (docs/plans/gpu-compute.md, G5): every 4^3 brick in [0, bricks) a leaf, empty or not, so its
    // voxels can be rewritten in place -- by a GPU job -- without the table changing shape. `bricks` is whole
    // blocks (each a multiple of 4) within `resolution`. Each leaf starts as `filled`'s voxels (nullptr: empty),
    // uniform, material offset 0; `materials` are the palette slots a leaf's offset indexes. Brick b's leaf is
    // texel leafStart + denseTileLeafIndex(b, bricks).
    TileTable denseTileTable(uint32_t resolution, core::ivec3 bricks, std::vector<uint8_t> materials,
                             const std::function<bool(core::ivec3 voxel)>& filled = nullptr);
    // A dense table's leaf for brick `brick`: its block's index (x fastest over the blocks) * 64 + the brick's
    // Z-order in the block. pjv_gpu_voxels.sc has the same.
    uint32_t denseTileLeafIndex(core::ivec3 brick, core::ivec3 bricks);

    // A table whose region and block boxes are the whole cube of `resolution` (16 to 16384), rather than the box its
    // content spans: what a chunk edited on the GPU holds (graphics/gpu_tiles.h; docs/plans/gpu-compute.md, G10), so
    // an edit anywhere lands in a box that exists. The same voxels, the same encoding past the header and the index
    // levels' extent; an empty table becomes the cube's empty index.
    TileTable tileTableOverCube(const TileTable& table, uint32_t resolution);
    // The layout of such a table.
    TileLayout tileCubeLayout(uint32_t resolution);

    // Whether 16^3 block `block` (in blocks) has a voxel, read off its region's mask.
    bool tileTableBlockOccupied(const TileTable& table, const TileLayout& layout, const core::ivec3& block);
    // Whether 4^3 brick `brick` (in bricks) has a voxel.
    bool tileTableBrickOccupied(const TileTable& table, const TileLayout& layout, const core::ivec3& brick);

    // One voxel edit: set `voxel` to palette slot `slot` (`add`), or clear it.
    struct TileEdit {
        core::ivec3 voxel;
        bool add = true;
        uint8_t slot = 0;
    };

    // Applies `edits`, in order, to the table in place. Only the 16^3 blocks they touch are decoded and
    // re-encoded -- a block that ends up solid and one material becomes a tile, a tile cut into becomes
    // leaves only where it has to -- and the rest are carried over as they are. Edits outside the
    // table's cube are ignored. A table edited down to nothing is left empty (no texels), as an empty
    // tree builds one. `table.resolution` must be set, which it is on any table built from a tree.
    void applyTileEdits(TileTable& table, const std::vector<TileEdit>& edits);

    // Edits whole 16^3 blocks: for each block of `blocks` (in 16^3 blocks, inside the table's cube; a block
    // listed twice is edited twice), `edit(block, cells)` gets its voxels as a dense grid (0 empty, slot + 1
    // solid) to change in place; then the table is rebuilt once. For edits that cover many blocks -- a 3D
    // brush filling or carving a volume -- where one TileEdit a voxel would be millions; applyTileEdits is the
    // one for a few voxels. `edit` runs on the calling thread.
    void editTileBlocks(TileTable& table, const std::vector<core::ivec3>& blocks,
                        const std::function<void(core::ivec3 block, TileBlockCells& cells)>& edit);

    // One block of an editTileBlocks call: its cells edited by the callback (`Cells`), or the whole block at once,
    // never decoded when it need not be -- its empty voxels filled with `slot` (`FillEmpty`: an empty block becomes
    // one solid tile, a block with no empty voxel stays as it is) or every voxel cleared (`Clear`). For a volume
    // brush, whose blocks are mostly wholly inside it: only the blocks its surface crosses are edited voxel by voxel.
    struct TileBlockOp {
        enum Kind : uint8_t { Cells, FillEmpty, Clear };
        core::ivec3 block{0};
        Kind kind = Cells;
        uint8_t slot = 0;
    };
    // As above, a block op at a time; returns the voxels the whole-block ops (FillEmpty, Clear) changed.
    uint64_t editTileBlocks(TileTable& table, const std::vector<TileBlockOp>& ops,
                            const std::function<void(core::ivec3 block, TileBlockCells& cells)>& edit);

    // One 16^3 block's voxels (in 16^3 blocks) as a dense grid, 0 empty, slot + 1 solid: what editTileBlocks hands
    // its callback, without the rebuild -- a block-wise program waking a block it keeps encoded. Outside the
    // table's cube, or where it holds nothing: all 0. Reads only, so any number of threads may read one table.
    void readTileBlock(const TileTable& table, core::ivec3 block, TileBlockCells& cells);

    // Storage LOD: the table `lodSteps` levels coarser, each step 4x per axis, at
    // resolutionAtLOD(resolution, lodSteps) (clamped by clampRenderLOD, so the result is never below 4^3).
    // A coarse voxel is solid when any voxel it covers is, and takes the slot of the first of them in
    // Z-order -- the voxels downsampleTree64 keeps, so the result is the table of the downsampled tree,
    // made without one. Zero steps returns the table as it is.
    TileTable downsampleTileTable(const TileTable& table, uint32_t lodSteps);

    // The table as the GPU needs to see it, with buried colour dropped (docs/plans/scene-optimization.md
    // D15). A brick that is solid, of more than one palette slot, and has every voxel on its six faces
    // covered by a solid neighbour brick, becomes a full tile of its most common slot: a leaf and up to 64
    // material bytes become one byte, for colours no ray reaches. Only bricks whose slots are all in
    // `sealable` take part -- as candidates, and as the neighbours that cover one; a brick holding any
    // other slot counts as empty, so a brick is never sealed behind something light passes through.
    // Neighbours are looked up inside the table only, so a brick on its box's faces stays as it is.
    // Returns false, leaving `out` untouched, when no brick qualifies; the voxels' occupancy never changes.
    bool sealBuriedBricks(const TileTable& table, const std::bitset<256>& sealable, TileTable& out);

    // Whether a table's offsets all stay inside it: every leaf and material index its masks and starts
    // imply, and the full bits within the occupied ones. For a table from somewhere untrusted -- the wire,
    // a file -- before anything reads it; a table this engine built always passes.
    bool tileTableWellFormed(const TileTable& table);

    // Recomputes the counts (fullBlocks, fullBricks, partialBricks) of a table whose texels, materials,
    // resolution and leafStart were set directly -- one read back from a file.
    void tileTableRecount(TileTable& table);

    // How many solid voxels the table holds: its leaves' set bits, 64 a full brick, 4096 a full block.
    uint64_t tileTableVoxelCount(const TileTable& table);

    // The box its solid voxels occupy, inclusive. False when it holds none.
    bool tileTableBounds(const TileTable& table, core::ivec3& low, core::ivec3& high);

    // Every solid voxel of the table, `visit(position, slot)`, block by block (regions in linear order,
    // blocks and bricks in Z-order). A tile visits all of its voxels.
    template <typename Visit>
    void forEachTileVoxel(const TileTable& table, Visit&& visit);

    // The solid voxels inside the box [low, high] (inclusive), `visit(position, slot)`: only the blocks and
    // bricks the box reaches are looked at, and in a tile only the cells inside it. In no fixed order.
    template <typename Visit>
    void forEachTileVoxelIn(const TileTable& table, core::ivec3 low, core::ivec3 high, Visit&& visit);

    namespace tile_detail {
        // One brick's voxels: `mask` (the tree's convention, bit 63 = Z-order 0) at `origin`, their
        // slots from `materials` at `offset` -- one byte for all when `uniform`, else one per set bit.
        template <typename Visit>
        void visitBrick(core::ivec3 origin, uint64_t mask, bool uniform, uint32_t offset,
                        const std::vector<uint8_t>& materials, Visit& visit);
    }
}

#include "utils/tile_table_inl.h"

#endif
