// Tile tables (utils/tile_table.h): what the GPU marches in place of the tree64. Every test looks up
// each voxel through the table -- region, block, then a tile or a leaf, the shader's reads -- and
// compares its occupancy and palette slot with the tree the table was built from.

#include <algorithm>
#include "doctest/doctest.h"

#include <bit>
#include <filesystem>
#include <fstream>
#include <random>
#include <vector>

#include "data_structures/compose.h"
#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/compose_io.h"
#include "utils/block_table.h"
#include "utils/material.h"
#include "utils/tile_table.h"
#include "utils/voxel_management.h"
#include "utils/voxel_math.h"

using projv::core::ivec3;

namespace {
    struct BuiltTree {
        std::vector<uint32_t> geometry;
        std::vector<uint8_t> materialIDs;
    };

    // A tree the way the engine builds one: a brick map, compressed by updateChunkFromBrickMap. `slot`
    // gives each solid voxel its palette slot.
    template <typename Solid, typename Slot>
    BuiltTree buildTree(int resolution, Solid solid, Slot slot) {
        BuiltTree t;
        auto map = projv::utils::createVoxelBrickMap(projv::utils::computeBrickDims(uint32_t(resolution)));
        for (int z = 0; z < resolution; ++z)
            for (int y = 0; y < resolution; ++y)
                for (int x = 0; x < resolution; ++x)
                    if (solid(x, y, z)) projv::utils::brickMapSetVoxel(*map, x, y, z, uint8_t(slot(x, y, z)));
        projv::Chunk chunk;
        chunk.header.resolution = uint32_t(resolution);
        projv::utils::updateChunkFromBrickMap(chunk, *map);
        t.geometry = chunk.geometryData;
        projv::utils::bakeMaterialsFromBrickMap(t.geometry, t.materialIDs, *map);
        return t;
    }
    template <typename Solid>
    BuiltTree buildTree(int resolution, Solid solid) {
        return buildTree(resolution, solid, [](int x, int y, int z) { return (x + y + z) % 3; });
    }

    // The tree's own answer for voxel v, through its block table (itself checked against the voxels in
    // test_block_table.cpp): -1 empty, else its palette slot.
    int treeSlot(const BuiltTree& tree, const std::vector<uint32_t>& blockTable, int resolution, ivec3 v) {
        uint32_t leaf = 0, z = 0;
        if (!projv::utils::blockTableVoxel(blockTable, tree.geometry, uint32_t(resolution), v, &leaf, &z)) return -1;
        const uint32_t high = tree.geometry[leaf * 3], low = tree.geometry[leaf * 3 + 1], data3 = tree.geometry[leaf * 3 + 2];
        uint32_t offset = projv::tree64LeafMatOffset(data3);
        if (!projv::tree64LeafIsUniform(data3)) {
            const uint64_t mask = (uint64_t(high) << 32) | low;
            offset += z == 0 ? 0u : uint32_t(std::popcount(mask >> (64u - z)));
        }
        return offset < tree.materialIDs.size() ? tree.materialIDs[offset] : -2;
    }

    // Every voxel: the table's occupancy and slot against the tree's.
    int mismatches(const BuiltTree& tree, int resolution, projv::utils::TileTable* out = nullptr) {
        uint32_t stray = 0;
        projv::utils::TileTable table = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution), &stray);
        CHECK(stray == 0);
        const std::vector<uint32_t> blockTable = projv::utils::buildBlockTable(tree.geometry, uint32_t(resolution));
        int wrong = 0;
        for (int z = 0; z < resolution; ++z)
            for (int y = 0; y < resolution; ++y)
                for (int x = 0; x < resolution; ++x) {
                    uint8_t slot = 0;
                    const int got = projv::utils::tileTableVoxel(table, {x, y, z}, &slot) ? int(slot) : -1;
                    if (got != treeSlot(tree, blockTable, resolution, {x, y, z})) ++wrong;
                }
        if (out) *out = std::move(table);
        return wrong;
    }
}

TEST_CASE("tile table: its index covers only the box its content spans") {
    using namespace projv::utils;
    // One voxel deep in a 1024^3 chunk: one region and one block, not 4096 and 262,144.
    TileTable t;
    t.resolution = 1024;
    applyTileEdits(t, {{{900, 10, 500}, true, 3}});
    TileLayout L = tileTableLayout(t);
    CHECK(L.regionOrigin == projv::core::ivec3(14, 0, 7));
    CHECK(L.regionDims == projv::core::ivec3(1));
    CHECK(L.blockOrigin == projv::core::ivec3(56, 0, 31));
    CHECK(L.blockDims == projv::core::ivec3(1));
    CHECK(t.leafStart == 1 + 1 + 1 + 1 + 1);   // header, region masks, region starts, block masks, block starts
    CHECK(tileTableWellFormed(t));
    uint8_t slot = 0;
    CHECK(tileTableVoxel(t, {900, 10, 500}, &slot));
    CHECK(slot == 3);
    CHECK_FALSE(tileTableVoxel(t, {0, 0, 0}));
    CHECK_FALSE(tileTableVoxel(t, {1023, 1023, 1023}));

    // A second voxel far off grows both boxes to span the two; taking it away shrinks them back.
    applyTileEdits(t, {{{20, 1000, 30}, true, 5}});
    L = tileTableLayout(t);
    CHECK(L.regionOrigin == projv::core::ivec3(0, 0, 0));
    CHECK(L.regionDims == projv::core::ivec3(15, 16, 8));
    CHECK(L.blockOrigin == projv::core::ivec3(1, 0, 1));
    CHECK(L.blockDims == projv::core::ivec3(56, 63, 31));
    CHECK(tileTableVoxel(t, {20, 1000, 30}, &slot));
    CHECK(slot == 5);
    CHECK(tileTableVoxel(t, {900, 10, 500}, &slot));
    CHECK(slot == 3);
    CHECK(tileTableVoxelCount(t) == 2);
    applyTileEdits(t, {{{20, 1000, 30}, false, 0}});
    L = tileTableLayout(t);
    CHECK(L.blockDims == projv::core::ivec3(1));
    CHECK(t.leafStart == 5);

    // A full 64^3 chunk: one region, 64 blocks, all tiles.
    TileTable full;
    full.resolution = 64;
    std::vector<TileEdit> fill;
    for (int z = 0; z < 64; ++z)
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) fill.push_back({{x, y, z}, true, 1});
    applyTileEdits(full, fill);
    CHECK(full.leafStart == 1 + 1 + 1 + 64 + 32);
    CHECK(full.fullBlocks == 64);
}

TEST_CASE("tile table: a box that leaves the chunk, or a block box outside its region box, is malformed") {
    using namespace projv::utils;
    TileTable t;
    t.resolution = 256;
    applyTileEdits(t, {{{100, 100, 100}, true, 0}, {{101, 100, 100}, true, 1}});
    REQUIRE(tileTableWellFormed(t));
    TileTable beyond = t;
    beyond.texels[0] = 4u;   // region box origin x = 4, past the chunk's four regions
    CHECK_FALSE(tileTableWellFormed(beyond));
    TileTable apart = t;
    apart.texels[2] = 0u;    // block box at the origin, outside region (1, 1, 1)
    CHECK_FALSE(tileTableWellFormed(apart));
    TileTable huge = t;
    huge.texels[3] = 0x3FFFFFFFu;   // a block box 1024 a side
    CHECK_FALSE(tileTableWellFormed(huge));
}

TEST_CASE("tile table: finds exactly the tree's voxels and materials, at every resolution") {
    for (int resolution : {4, 16, 64}) {
        CAPTURE(resolution);
        std::mt19937 random(uint32_t(resolution) * 7919u);
        std::vector<uint8_t> solid(size_t(resolution) * resolution * resolution);
        for (auto& s : solid) s = (random() % 7) == 0;
        auto at = [&](int x, int y, int z) { return solid[size_t(x) + size_t(resolution) * (size_t(y) + size_t(resolution) * z)] != 0; };
        CHECK(mismatches(buildTree(resolution, at), resolution) == 0);
    }
}

TEST_CASE("tile table: a sparse 256^3 tree, with whole empty regions") {
    auto at = [](int x, int y, int z) {
        auto ball = [](int x, int y, int z, int cx, int cy, int cz, int r) {
            int dx = x - cx, dy = y - cy, dz = z - cz;
            return dx * dx + dy * dy + dz * dz < r * r;
        };
        return y < 3 || ball(x, y, z, 70, 40, 90, 20) || ball(x, y, z, 200, 150, 30, 9) || (x == 255 && y == 255 && z == 255);
    };
    CHECK(mismatches(buildTree(256, at), 256) == 0);
}

TEST_CASE("tile table: empty and full trees") {
    for (int resolution : {4, 16, 64}) {
        CAPTURE(resolution);
        projv::utils::TileTable full;
        CHECK(mismatches(buildTree(resolution, [](int, int, int) { return true; }, [](int, int, int) { return 2; }), resolution, &full) == 0);
        CHECK(full.partialBricks == 0);   // one material, wholly solid: tiles all the way down
        CHECK(mismatches(buildTree(resolution, [](int, int, int) { return false; }), resolution) == 0);
    }
}

TEST_CASE("tile table: a solid interior is tiles, its surface is leaves") {
    // A solid ball of one material, its outermost voxels another -- the case the format is for.
    const int resolution = 256;
    auto inside = [](int x, int y, int z) {
        const int dx = x - 128, dy = y - 120, dz = z - 132;
        return dx * dx + dy * dy + dz * dz < 100 * 100;
    };
    auto slot = [&](int x, int y, int z) {
        return (inside(x + 1, y, z) && inside(x - 1, y, z) && inside(x, y + 1, z) && inside(x, y - 1, z)) ? 1 : 2;
    };
    BuiltTree tree = buildTree(resolution, inside, slot);
    projv::utils::TileTable table;
    CHECK(mismatches(tree, resolution, &table) == 0);
    CHECK(table.fullBlocks > 500);    // ~690 of the ball's 16^3 blocks lie wholly inside its surface layer
    CHECK(table.fullBricks > 1000);
    // Far less than a leaf per brick, which is what the tree pays.
    size_t treeLeaves = 0;
    for (size_t i = 2; i < tree.geometry.size(); i += 3) treeLeaves += projv::tree64IsLeaf(tree.geometry[i]) ? 1 : 0;
    CHECK(table.partialBricks * 4 < treeLeaves);
}

TEST_CASE("tile table: bricks that are full but of mixed materials stay leaves") {
    const int resolution = 64;
    BuiltTree tree = buildTree(resolution, [](int, int y, int) { return y < 40; }, [](int x, int, int) { return x % 2; });
    projv::utils::TileTable table;
    CHECK(mismatches(tree, resolution, &table) == 0);
    CHECK(table.fullBricks == 0);
    CHECK(table.fullBlocks == 0);
}

TEST_CASE("tile table: storage LOD -- built from the downsampled tree, at the reduced resolution") {
    const int resolution = 64;
    BuiltTree tree = buildTree(resolution, [](int x, int y, int z) { return (x / 5 + y / 7 + z / 3) % 4 == 0 && y < 40; });
    for (uint32_t steps : {1u, 2u}) {
        CAPTURE(steps);
        BuiltTree coarse;
        uint32_t dropped = projv::utils::downsampleTree64(tree.geometry, tree.materialIDs, steps, coarse.geometry, coarse.materialIDs);
        const int coarseResolution = int(projv::resolutionAtLOD(resolution, dropped));
        CHECK(mismatches(coarse, coarseResolution) == 0);
    }
}

// ---- Edits in place (applyTileEdits), and walking a table ------------------------------------------

namespace {
    // A table and the voxels it should hold (-1 empty, else the slot), kept side by side.
    struct Reference {
        int resolution;
        std::vector<int> cells;
        explicit Reference(int r) : resolution(r), cells(size_t(r) * r * r, -1) {}
        int& at(ivec3 v) { return cells[size_t(v.x) + size_t(resolution) * (size_t(v.y) + size_t(resolution) * v.z)]; }
    };

    int differences(const projv::utils::TileTable& table, Reference& ref) {
        int wrong = 0;
        for (int z = 0; z < ref.resolution; ++z)
            for (int y = 0; y < ref.resolution; ++y)
                for (int x = 0; x < ref.resolution; ++x) {
                    uint8_t slot = 0;
                    const int got = projv::utils::tileTableVoxel(table, {x, y, z}, &slot) ? int(slot) : -1;
                    if (got != ref.at({x, y, z})) ++wrong;
                }
        return wrong;
    }

    void edit(projv::utils::TileTable& table, Reference& ref, const std::vector<projv::utils::TileEdit>& edits) {
        projv::utils::applyTileEdits(table, edits);
        for (const auto& e : edits) ref.at(e.voxel) = e.add ? int(e.slot) : -1;
    }
}

TEST_CASE("tile edits: random adds and removes match a voxel grid, at every resolution") {
    for (int resolution : {4, 16, 64, 256}) {
        CAPTURE(resolution);
        std::mt19937 random(uint32_t(resolution) * 31u + 7u);
        projv::utils::TileTable table;
        table.resolution = uint32_t(resolution);
        Reference ref(resolution);
        for (int round = 0; round < 6; ++round) {
            std::vector<projv::utils::TileEdit> edits;
            for (int i = 0; i < 400; ++i) {
                projv::utils::TileEdit e;
                // Clustered, so some bricks and blocks fill and empty, not just scattered voxels.
                const int c = resolution > 16 ? int(random() % uint32_t(resolution - 8)) : 0;
                e.voxel = {std::min(c + int(random() % 8u), resolution - 1), std::min(int(random() % 8u), resolution - 1),
                           std::min(c / 2 + int(random() % 8u), resolution - 1)};
                e.add = (random() % 4) != 0;
                e.slot = uint8_t(random() % 3);
                edits.push_back(e);
            }
            edit(table, ref, edits);
            CHECK(differences(table, ref) == 0);
        }
    }
}

TEST_CASE("tile edits: a block filled with one material becomes a tile; cut into, it becomes leaves") {
    projv::utils::TileTable table;
    table.resolution = 64;
    Reference ref(64);
    std::vector<projv::utils::TileEdit> fill;
    for (int z = 16; z < 32; ++z)
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) fill.push_back({{x, y, z}, true, 5});
    edit(table, ref, fill);
    CHECK(differences(table, ref) == 0);
    CHECK(table.fullBlocks == 1);
    CHECK(table.partialBricks == 0);
    CHECK(projv::utils::tileTableVoxelCount(table) == 4096);

    edit(table, ref, {{{3, 3, 20}, false, 0}, {{12, 9, 30}, true, 2}});   // a hole, and one other material
    CHECK(differences(table, ref) == 0);
    CHECK(table.fullBlocks == 0);
    CHECK(table.partialBricks == 2);   // only the two bricks the edits went through
    CHECK(table.fullBricks == 62);
    CHECK(projv::utils::tileTableVoxelCount(table) == 4095);
}

TEST_CASE("tile edits: a table edited down to nothing is empty; edited back up, it holds what was added") {
    projv::utils::TileTable table;
    table.resolution = 16;
    Reference ref(16);
    edit(table, ref, {{{1, 2, 3}, true, 1}, {{15, 15, 15}, true, 4}});
    CHECK(differences(table, ref) == 0);
    edit(table, ref, {{{1, 2, 3}, false, 0}, {{15, 15, 15}, false, 0}});
    CHECK(table.texels.empty());
    CHECK(differences(table, ref) == 0);
    edit(table, ref, {{{7, 0, 9}, true, 3}});
    CHECK(differences(table, ref) == 0);
    CHECK(projv::utils::tileTableVoxelCount(table) == 1);
}

TEST_CASE("tile edits: on a table built from a tree, the edited table equals one built from the edited tree") {
    const int resolution = 64;
    auto solid = [](int x, int y, int z) { return y < 20 || (x - 32) * (x - 32) + (z - 32) * (z - 32) < 64; };
    BuiltTree tree = buildTree(resolution, solid, [](int, int y, int) { return y < 10 ? 0 : 1; });
    projv::utils::TileTable table = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
    std::vector<projv::utils::TileEdit> edits;
    for (int x = 10; x < 30; ++x) edits.push_back({{x, 19, 40}, false, 0});
    for (int y = 20; y < 30; ++y) edits.push_back({{5, y, 5}, true, 2});
    projv::utils::applyTileEdits(table, edits);
    auto after = [&](int x, int y, int z) {
        if (x == 5 && z == 5 && y >= 20 && y < 30) return true;
        if (y == 19 && z == 40 && x >= 10 && x < 30) return false;
        return solid(x, y, z);
    };
    auto slotAfter = [&](int x, int y, int z) { return (x == 5 && z == 5 && y >= 20 && y < 30) ? 2 : (y < 10 ? 0 : 1); };
    BuiltTree edited = buildTree(resolution, after, slotAfter);
    projv::utils::TileTable fresh = projv::utils::buildTileTable(edited.geometry, edited.materialIDs, uint32_t(resolution));
    CHECK(table.texels == fresh.texels);
    CHECK(table.materials == fresh.materials);
}

TEST_CASE("tile table: walking it visits each voxel once with its slot; count, bounds and the tree round trip") {
    const int resolution = 64;
    auto solid = [](int x, int y, int z) { return (x * 7 + y * 3 + z * 5) % 9 == 0 || (y > 40 && y < 58); };
    BuiltTree tree = buildTree(resolution, solid, [](int x, int, int) { return x / 22; });
    projv::utils::TileTable table = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
    std::vector<int> seen(size_t(resolution) * resolution * resolution, -1);
    uint64_t visits = 0;
    projv::utils::forEachTileVoxel(table, [&](ivec3 p, uint8_t slot) {
        int& s = seen[size_t(p.x) + size_t(resolution) * (size_t(p.y) + size_t(resolution) * p.z)];
        CHECK(s == -1);
        s = slot;
        ++visits;
    });
    uint64_t expected = 0;
    ivec3 wantLow(resolution), wantHigh(-1);
    for (int z = 0; z < resolution; ++z)
        for (int y = 0; y < resolution; ++y)
            for (int x = 0; x < resolution; ++x)
                if (solid(x, y, z)) {
                    ++expected;
                    wantLow = glm::min(wantLow, ivec3(x, y, z));
                    wantHigh = glm::max(wantHigh, ivec3(x, y, z));
                    CHECK(seen[size_t(x) + size_t(resolution) * (size_t(y) + size_t(resolution) * z)] == x / 22);
                }
    CHECK(visits == expected);
    CHECK(projv::utils::tileTableVoxelCount(table) == expected);
    ivec3 low, high;
    REQUIRE(projv::utils::tileTableBounds(table, low, high));
    CHECK(low == wantLow);
    CHECK(high == wantHigh);

    BuiltTree back;
    projv::utils::treeFromTileTable(table, back.geometry, back.materialIDs);
    CHECK(mismatches(back, resolution) == 0);   // the round-tripped tree's voxels and slots
    projv::utils::TileTable again = projv::utils::buildTileTable(back.geometry, back.materialIDs, uint32_t(resolution));
    CHECK(again.texels == table.texels);
    CHECK(again.materials == table.materials);
}

// ---- .data v4: tile tables on disk ------------------------------------------------------------------

TEST_CASE(".data v4: a block given as a tree is written as its tile table and read back as one") {
    const int resolution = 64;
    BuiltTree tree = buildTree(resolution, [](int x, int y, int z) { return y < 12 || (x + z) % 9 == 0; },
                               [](int x, int y, int) { return y < 6 ? 0 : x % 3; });
    projv::DataFile file;
    file.resolution = uint32_t(resolution);
    file.voxelScale = 0.25f;
    projv::DataBlock block;
    block.geometry = tree.geometry;
    block.materialIDs = tree.materialIDs;
    file.blocks.push_back(block);
    const std::string path = (std::filesystem::temp_directory_path() / "projv_tiles_v4_tree.data").string();
    REQUIRE(projv::utils::writeDataFile(path, file));
    projv::DataFile back = projv::utils::readDataFile(path);
    std::filesystem::remove(path);
    CHECK(back.version == 5);
    REQUIRE(back.blocks.size() == 1);
    CHECK(back.blocks[0].geometry.empty());
    const projv::utils::TileTable expected = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
    const projv::utils::TileTable& got = back.blocks[0].tiles;
    CHECK(got.resolution == uint32_t(resolution));
    CHECK(got.leafStart == expected.leafStart);
    CHECK(got.texels == expected.texels);
    CHECK(got.materials == expected.materials);
    CHECK(got.fullBlocks == expected.fullBlocks);
    CHECK(got.fullBricks == expected.fullBricks);
    CHECK(got.partialBricks == expected.partialBricks);
}

TEST_CASE(".data v4: a tile table round-trips byte for byte, through the whole file and one block") {
    const int resolution = 256;
    BuiltTree tree = buildTree(resolution, [](int x, int y, int z) {
        const int dx = x - 120, dy = y - 100, dz = z - 140;
        return dx * dx + dy * dy + dz * dz < 70 * 70 || y < 2;
    }, [](int, int y, int) { return y < 2 ? 4 : 1; });
    projv::DataFile file;
    file.resolution = uint32_t(resolution);
    file.voxelScale = 1.0f;
    projv::DataBlock block;
    block.tiles = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
    REQUIRE(block.tiles.fullBlocks > 0);
    file.blocks.push_back(block);
    const std::string path = (std::filesystem::temp_directory_path() / "projv_tiles_v4_tiles.data").string();
    REQUIRE(projv::utils::writeDataFile(path, file));
    projv::DataFile back = projv::utils::readDataFile(path);
    projv::DataBlock one = projv::utils::readDataBlock(path, 0u);
    std::filesystem::remove(path);
    REQUIRE(back.blocks.size() == 1);
    CHECK(back.blocks[0].tiles.texels == block.tiles.texels);
    CHECK(back.blocks[0].tiles.materials == block.tiles.materials);
    CHECK(one.tiles.texels == block.tiles.texels);
    CHECK(one.tiles.materials == block.tiles.materials);
    CHECK(one.tiles.fullBlocks == block.tiles.fullBlocks);
}

TEST_CASE(".data v5: each block stores its coarser levels, and a coarse read reads only its level") {
    const int resolution = 256;
    BuiltTree tree = buildTree(resolution, [](int x, int y, int z) {
        return y < 40 + (x * 7 + z * 3) % 23 || ((x / 9 + z / 5) % 4 == 0 && y < 120);
    }, [](int x, int y, int z) { return (x / 4 + y / 8 + z / 16) % 5; });
    projv::DataFile file;
    file.resolution = uint32_t(resolution);
    file.voxelScale = 0.5f;
    projv::DataBlock block;
    block.tiles = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
    file.blocks.push_back(block);
    const std::string path = (std::filesystem::temp_directory_path() / "projv_tiles_v5.data").string();
    REQUIRE(projv::utils::writeDataFile(path, file));
    const projv::DataFileHeader header = projv::utils::readDataFileHeader(path);
    REQUIRE(header.blocks.size() == 1);
    const projv::BlockEntry& entry = header.blocks[0];
    CHECK(header.version == 5);
    CHECK(entry.levelCount == 3);   // 256 -> 64 -> 16 -> 4

    const uint64_t full = uint64_t(entry.geometryLength) * 4 + entry.materialLength;
    for (uint32_t lod = 1; lod <= 4; lod++) {
        INFO("level " << lod);
        const uint64_t before = projv::utils::dataBytesRead();
        projv::DataBlock coarse = projv::utils::readDataBlockLevel(path, entry, lod);
        const uint64_t read = projv::utils::dataBytesRead() - before;
        const projv::utils::TileTable expect = projv::utils::downsampleTileTable(block.tiles, lod);
        CHECK(coarse.tiles.resolution == expect.resolution);
        CHECK(coarse.tiles.texels == expect.texels);
        CHECK(coarse.tiles.materials == expect.materials);
        CHECK(coarse.tiles.partialBricks == expect.partialBricks);
        const uint32_t stored = std::min(lod, 3u) - 1;
        CHECK(read == uint64_t(entry.levels[stored].tableLength) * 4 + entry.levels[stored].materialLength);
        CHECK(read * 4 < full);   // the level, not the block
    }
    // Level 0 is the block itself; the whole file reads as before.
    CHECK(projv::utils::readDataBlockLevel(path, entry, 0).tiles.texels == block.tiles.texels);
    CHECK(projv::utils::readDataFile(path).blocks[0].tiles.texels == block.tiles.texels);

    // Without levels (a spill file), a coarse read falls back to the block, downsampled.
    file.writeLevels = false;
    REQUIRE(projv::utils::writeDataFile(path, file));
    const projv::BlockEntry bare = projv::utils::readDataFileHeader(path).blocks[0];
    CHECK(bare.levelCount == 0);
    CHECK(projv::utils::readDataBlockLevel(path, bare, 2).tiles.texels == projv::utils::downsampleTileTable(block.tiles, 2).texels);
    std::filesystem::remove(path);
}

TEST_CASE(".data v4 still reads, whole and coarse") {
    // A v4 file as v4 wrote it: the 24-byte header, a 64-byte entry, the table's words, its bytes.
    const int resolution = 64;
    BuiltTree tree = buildTree(resolution, [](int x, int y, int z) { return y < 10 + (x + z) % 7; },
                               [](int x, int, int z) { return (x + z) % 3; });
    const projv::utils::TileTable table = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
    const std::string path = (std::filesystem::temp_directory_path() / "projv_tiles_v4_hand.data").string();
    {
        std::ofstream out(path, std::ios::binary);
        auto put = [&](const auto& v) { out.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
        out.write("PVDT", 4);
        put(uint32_t(4)); put(uint32_t(0)); put(uint32_t(1)); put(uint32_t(resolution)); put(0.5f);
        const uint64_t geomOff = 24 + 64, matOff = geomOff + table.texels.size() * 4;
        put(int32_t(0)); put(int32_t(0)); put(int32_t(0)); put(uint32_t(0));
        put(geomOff); put(uint32_t(table.texels.size()));
        put(matOff); put(uint32_t(table.materials.size()));
        put(uint64_t(0)); put(uint32_t(0)); put(uint64_t(0)); put(uint32_t(0));
        out.write(reinterpret_cast<const char*>(table.texels.data()), std::streamsize(table.texels.size() * 4));
        out.write(reinterpret_cast<const char*>(table.materials.data()), std::streamsize(table.materials.size()));
    }
    const projv::DataFileHeader header = projv::utils::readDataFileHeader(path);
    REQUIRE(header.blocks.size() == 1);
    CHECK(header.version == 4);
    CHECK(header.blocks[0].levelCount == 0);
    CHECK(projv::utils::readDataFile(path).blocks[0].tiles.texels == table.texels);
    const projv::DataBlock coarse = projv::utils::readDataBlockLevel(path, header.blocks[0], 1);
    CHECK(coarse.tiles.texels == projv::utils::downsampleTileTable(table, 1).texels);
    CHECK(coarse.tiles.materials == projv::utils::downsampleTileTable(table, 1).materials);
    std::filesystem::remove(path);
}

TEST_CASE(".data v3 still reads: as a tree, which builds the same voxels as tiles") {
    projv::DataFile file = projv::utils::readDataFile((std::filesystem::path(PROJV_TEST_DATA_DIR) / "v3_pylon.data").string());
    CHECK(file.version == 3);
    REQUIRE(!file.blocks.empty());
    const projv::DataBlock& b = file.blocks[0];
    CHECK(b.tiles.texels.empty());
    REQUIRE(!b.geometry.empty());
    const projv::utils::TileTable tiles = projv::utils::buildTileTable(b.geometry, b.materialIDs, file.resolution);
    BuiltTree tree{b.geometry, b.materialIDs};
    CHECK(mismatches(tree, int(file.resolution)) == 0);
    CHECK(projv::utils::tileTableVoxelCount(tiles) > 0);
}

TEST_CASE("tile table: well-formed is every table built, and none whose offsets leave it") {
    const int resolution = 64;
    BuiltTree tree = buildTree(resolution, [](int x, int y, int z) { return y < 20 || (x * z) % 7 == 0; },
                               [](int x, int, int) { return x % 4; });
    const projv::utils::TileTable good = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
    CHECK(projv::utils::tileTableWellFormed(good));
    CHECK(projv::utils::tileTableWellFormed(projv::utils::TileTable{}));

    projv::utils::TileTable shortMaterials = good;
    shortMaterials.materials.resize(shortMaterials.materials.size() / 2);
    CHECK_FALSE(projv::utils::tileTableWellFormed(shortMaterials));

    projv::utils::TileTable missingLeaves = good;
    missingLeaves.texels.resize(missingLeaves.texels.size() - 4 * 8);
    CHECK_FALSE(projv::utils::tileTableWellFormed(missingLeaves));

    projv::utils::TileTable wrongResolution = good;
    wrongResolution.resolution = 16;   // its boxes leave a 16^3 chunk (at 256 they fit, and it reads the same)
    CHECK_FALSE(projv::utils::tileTableWellFormed(wrongResolution));

    projv::utils::TileTable fullOutsideOccupied = good;
    fullOutsideOccupied.texels[4] = 0;   // region 0 (texel 1, after the header) occupies nothing, but its full bits stay
    fullOutsideOccupied.texels[5] = 0;
    fullOutsideOccupied.texels[6] |= 1u;
    CHECK_FALSE(projv::utils::tileTableWellFormed(fullOutsideOccupied));

    projv::utils::TileTable badLeaf = good;
    badLeaf.texels[size_t(badLeaf.leafStart) * 4 + 2] = projv::encodeLeafNode(uint32_t(good.materials.size()), true);
    CHECK_FALSE(projv::utils::tileTableWellFormed(badLeaf));
}

TEST_CASE("tile table: palette slot 255 survives the build and edits") {
    // The dense block grid holds slot + 1: a byte would wrap 255 to empty.
    const int resolution = 16;
    BuiltTree tree = buildTree(resolution, [](int x, int y, int) { return x < 3 && y < 3; }, [](int, int, int) { return 255; });
    projv::utils::TileTable t = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
    CHECK(projv::utils::tileTableVoxelCount(t) == 3 * 3 * 16);
    uint8_t slot = 0;
    CHECK(projv::utils::tileTableVoxel(t, {1, 1, 1}, &slot));
    CHECK(slot == 255);
    projv::utils::applyTileEdits(t, {{{10, 10, 10}, true, 255}});
    CHECK(projv::utils::tileTableVoxelCount(t) == 3 * 3 * 16 + 1);
    CHECK(projv::utils::tileTableVoxel(t, {10, 10, 10}, &slot));
    CHECK(slot == 255);
}

TEST_CASE("tile table: storage LOD from the table is the table of the downsampled tree, byte for byte") {
    for (int resolution : {16, 64, 256, 1024}) {
        CAPTURE(resolution);
        std::mt19937 random(uint32_t(resolution) * 17u + 3u);
        projv::utils::TileTable table;
        table.resolution = uint32_t(resolution);
        std::vector<projv::utils::TileEdit> edits;
        // A solid cube of one slot and another of two (tiles, and full blocks of mixed bricks), then
        // clustered voxels of three slots scattered over the whole cube (leaves, far-apart regions).
        const int cube = std::min(resolution / 2, 32);
        for (int z = 0; z < cube; ++z)
            for (int y = 0; y < cube; ++y)
                for (int x = 0; x < cube; ++x) {
                    edits.push_back({{x, y, z}, true, 7});
                    edits.push_back({{resolution - 1 - x, y, z}, true, uint8_t(x / 4 % 2 ? 255 : 9)});
                }
        for (int i = 0; i < 3000; ++i) {
            const ivec3 c{int(random() % uint32_t(resolution)), int(random() % uint32_t(resolution)), int(random() % uint32_t(resolution))};
            const ivec3 v = glm::min(c + ivec3(int(random() % 6u), int(random() % 6u), int(random() % 6u)), ivec3(resolution - 1));
            edits.push_back({v, (random() % 5) != 0, uint8_t(random() % 3)});
        }
        projv::utils::applyTileEdits(table, edits);

        std::vector<uint32_t> tree;
        std::vector<uint8_t> treeMaterials;
        projv::utils::treeFromTileTable(table, tree, treeMaterials);
        CHECK(projv::utils::downsampleTileTable(table, 0).texels == table.texels);
        for (uint32_t steps = 1; steps <= 6; ++steps) {
            CAPTURE(steps);
            std::vector<uint32_t> coarse;
            std::vector<uint8_t> coarseMaterials;
            const uint32_t dropped = projv::utils::downsampleTree64(tree, treeMaterials, steps, coarse, coarseMaterials);
            const projv::utils::TileTable viaTree = projv::utils::buildTileTable(coarse, coarseMaterials, projv::resolutionAtLOD(uint32_t(resolution), dropped));
            const projv::utils::TileTable direct = projv::utils::downsampleTileTable(table, steps);
            CHECK(direct.resolution == viaTree.resolution);
            CHECK(direct.texels == viaTree.texels);
            CHECK(direct.materials == viaTree.materials);
            CHECK(direct.fullBlocks == viaTree.fullBlocks);
            CHECK(direct.partialBricks == viaTree.partialBricks);
            CHECK(projv::utils::tileTableWellFormed(direct));
        }
    }
}

TEST_CASE("blob voxels: tiles made from a tree replace it; a refine installs a table at its new resolution") {
    projv::Scene scene;
    projv::ChunkHeader header;
    header.resolution = 64;
    scene.chunks.push_back(projv::utils::createChunk(header));
    projv::Chunk& chunk = scene.chunks.back();
    chunk.alive = true;
    BuiltTree tree = buildTree(64, [](int x, int y, int z) { return y < 20 + (x + z) % 7; }, [](int x, int, int) { return x / 16; });
    chunk.geometryData = tree.geometry;
    const int32_t pool = projv::internChunkGeometry(scene, chunk);
    REQUIRE(pool >= 0);
    projv::GeometryBlob& blob = scene.geometryPool[size_t(pool)];
    projv::utils::setBlobTreeMaterials(blob, tree.materialIDs);
    CHECK(blob.voxelForm == projv::GeometryBlob::VoxelForm::Tree);

    // Read as tiles: the table is the tree's, and the tree is gone.
    const projv::utils::TileTable expected = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, 64);
    CHECK(projv::utils::blobTiles(blob).texels == expected.texels);
    CHECK(blob.voxelForm == projv::GeometryBlob::VoxelForm::Tiles);
    CHECK(blob.treeNodes.empty());
    CHECK(projv::utils::blobVoxelBytes(blob) == expected.texels.size() * 4 + expected.materials.size());
    // A tree asked for again is built from the tiles, and holds the same voxels.
    const std::vector<uint32_t> again = projv::utils::blobTree(blob);
    CHECK(projv::utils::buildTileTable(again, projv::utils::blobTreeMaterials(blob), 64).texels == expected.texels);
    // Materials for a tree already read as tiles are refused, not joined to a tree they were not baked for.
    projv::utils::setBlobTreeMaterials(blob, std::vector<uint8_t>(tree.materialIDs.size(), 9));
    CHECK(projv::utils::blobTiles(blob).materials == expected.materials);

    // A refine: regenerated at 256^3, installed as a table, the chunk's resolution raised with it.
    projv::utils::TileTable finer;
    finer.resolution = 256;
    projv::utils::applyTileEdits(finer, {{{200, 3, 100}, true, 4}, {{7, 250, 7}, true, 1}});
    blob.renderLOD = 1;
    projv::utils::replaceChunkTiles(scene, 0, finer, 256);
    const projv::GeometryBlob& refined = scene.geometryPool[size_t(scene.chunks[0].geometryPoolIndex)];
    CHECK(scene.chunks[0].header.resolution == 256);
    CHECK(refined.renderLOD == 0);
    CHECK(projv::utils::blobTiles(refined).texels == finer.texels);
    // Without a resolution, the chunk keeps its own.
    projv::utils::replaceChunkTiles(scene, 0, finer);
    CHECK(scene.chunks[0].header.resolution == 256);
}


TEST_CASE("tile edits: edits in place leave the table a fresh build of the same voxels gives") {
    // Each round's edits are few and inside the box, so most go in place; some empty a block on the box's
    // edge or fill one outside it, and repack. Either way the bytes must be the canonical ones.
    for (int resolution : {64, 256}) {
        CAPTURE(resolution);
        BuiltTree tree = buildTree(resolution, [](int x, int y, int z) { return y < 30 + (x * 3 + z) % 9 || (x > 40 && x < 52 && y < 60); },
                                   [](int x, int y, int z) { return y < 20 ? 3 : (x + z) % 4 == 0 ? 1 : 2; });
        projv::utils::TileTable table = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
        Reference ref(resolution);
        projv::utils::forEachTileVoxel(table, [&](ivec3 p, uint8_t slot) { ref.at(p) = slot; });
        std::mt19937 random(uint32_t(resolution) + 11u);
        for (int round = 0; round < 24; ++round) {
            CAPTURE(round);
            std::vector<projv::utils::TileEdit> edits;
            const ivec3 c{int(random() % uint32_t(resolution - 20)), int(random() % 60u), int(random() % uint32_t(resolution - 20))};
            const int kind = round % 4;
            for (int i = 0; i < 300; ++i) {
                projv::utils::TileEdit e;
                e.voxel = glm::min(c + ivec3(int(random() % 20u), int(random() % 20u), int(random() % 20u)), ivec3(resolution - 1));
                e.add = kind == 0 ? false : kind == 1 ? true : (random() % 2) != 0;
                e.slot = uint8_t(kind == 3 ? 3 : random() % 5);   // kind 3 fills with the interior's slot: tiles form
                edits.push_back(e);
            }
            if (kind == 1) {   // a whole block of one slot, to become a tile and back
                for (int z = 0; z < 16; ++z)
                    for (int y = 32; y < 48; ++y)
                        for (int x = 0; x < 16; ++x) edits.push_back({{x, y, z}, round % 8 == 1, 3});
            }
            edit(table, ref, edits);
            CHECK(differences(table, ref) == 0);
            std::vector<uint32_t> again;
            std::vector<uint8_t> againMaterials;
            projv::utils::treeFromTileTable(table, again, againMaterials);
            const projv::utils::TileTable fresh = projv::utils::buildTileTable(again, againMaterials, uint32_t(resolution));
            CHECK(table.texels == fresh.texels);
            CHECK(table.materials == fresh.materials);
            CHECK(table.leafStart == fresh.leafStart);
            CHECK(table.fullBlocks == fresh.fullBlocks);
            CHECK(table.fullBricks == fresh.fullBricks);
            CHECK(table.partialBricks == fresh.partialBricks);
            CHECK(projv::utils::tileTableWellFormed(table));
        }
    }
}

// D15 (docs/plans/scene-optimization.md): what the GPU is given keeps every voxel and every colour a ray
// can reach, and drops the colours of solid mixed bricks that no ray can reach.
namespace {
    bool hasEmptyNeighbour(const projv::utils::TileTable& t, ivec3 v, int resolution) {
        static const ivec3 kDirs[6] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
        for (const ivec3& d : kDirs) {
            const ivec3 q = v + d;
            if (q.x < 0 || q.y < 0 || q.z < 0 || q.x >= resolution || q.y >= resolution || q.z >= resolution) return true;
            if (!projv::utils::tileTableVoxel(t, q)) return true;
        }
        return false;
    }
}

TEST_CASE("sealed tiles: a solid cube of mixed slots keeps its voxels and its visible colours, its buried bricks become tiles") {
    const int res = 64;
    // A 40^3 cube, slots varying voxel by voxel.
    const BuiltTree tree = buildTree(res, [](int x, int y, int z) { return x >= 8 && y >= 8 && z >= 8 && x < 48 && y < 48 && z < 48; },
                                     [](int x, int y, int z) { return 1 + (x * 7 + y * 3 + z) % 5; });
    const projv::utils::TileTable table = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(res));
    std::bitset<256> sealable;
    sealable.set();
    projv::utils::TileTable sealed;
    REQUIRE(projv::utils::sealBuriedBricks(table, sealable, sealed));
    CHECK(projv::utils::tileTableWellFormed(sealed));
    CHECK(sealed.texels.size() + sealed.materials.size() / 4 < table.texels.size() + table.materials.size() / 4);
    CHECK(sealed.fullBricks > table.fullBricks);

    int exposed = 0;
    for (int z = 0; z < res; ++z)
        for (int y = 0; y < res; ++y)
            for (int x = 0; x < res; ++x) {
                const ivec3 v{x, y, z};
                uint8_t before = 0, after = 0;
                const bool solidBefore = projv::utils::tileTableVoxel(table, v, &before);
                const bool solidAfter = projv::utils::tileTableVoxel(sealed, v, &after);
                REQUIRE(solidBefore == solidAfter);
                if (solidBefore && hasEmptyNeighbour(table, v, res)) {
                    ++exposed;
                    REQUIRE(before == after);
                }
            }
    CHECK(exposed > 0);
    // Sealing what is sealed finds nothing more.
    projv::utils::TileTable again;
    CHECK_FALSE(projv::utils::sealBuriedBricks(sealed, sealable, again));
}

TEST_CASE("sealed tiles: a brick beside a slot light passes through keeps its colours") {
    const int res = 64;
    // A solid 48^3 cube; slot 9 (not sealable: glass, leaves) fills the plane z == 24.
    const BuiltTree tree = buildTree(res, [](int x, int y, int z) { return x < 48 && y < 48 && z < 48; },
                                     [](int x, int y, int z) { return z == 24 ? 9 : 1 + (x + y * 2 + z * 3) % 4; });
    const projv::utils::TileTable table = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(res));
    std::bitset<256> sealable;
    sealable.set();
    sealable.reset(9);
    projv::utils::TileTable sealed;
    REQUIRE(projv::utils::sealBuriedBricks(table, sealable, sealed));
    // Bricks z 20..27 hold or touch the glass plane: every voxel there keeps its slot.
    for (int z = 20; z < 28; ++z)
        for (int y = 0; y < 48; ++y)
            for (int x = 0; x < 48; ++x) {
                uint8_t before = 0, after = 0;
                REQUIRE(projv::utils::tileTableVoxel(table, ivec3(x, y, z), &before));
                REQUIRE(projv::utils::tileTableVoxel(sealed, ivec3(x, y, z), &after));
                REQUIRE(before == after);
            }
}

TEST_CASE("sealed tiles: nothing to seal leaves the table as it is") {
    const int res = 64;
    std::bitset<256> sealable;
    sealable.set();
    projv::utils::TileTable out;
    // One slot throughout: its bricks are already tiles.
    const BuiltTree uniform = buildTree(res, [](int, int, int) { return true; }, [](int, int, int) { return 2; });
    CHECK_FALSE(projv::utils::sealBuriedBricks(projv::utils::buildTileTable(uniform.geometry, uniform.materialIDs, uint32_t(res)), sealable, out));
    // Mixed slots, but nothing sealable.
    const BuiltTree mixed = buildTree(res, [](int, int, int) { return true; });
    CHECK_FALSE(projv::utils::sealBuriedBricks(projv::utils::buildTileTable(mixed.geometry, mixed.materialIDs, uint32_t(res)), std::bitset<256>{}, out));
    CHECK_FALSE(projv::utils::sealBuriedBricks(projv::utils::TileTable{}, sealable, out));
}

TEST_CASE("tile table builder: a block at a time gives what buildTileTable gives for the same voxels") {
    for (int resolution : {4, 16, 64}) {
        CAPTURE(resolution);
        // Sparse noise above a solid floor of one slot (whole solid blocks at 64), the slots mixed above.
        std::mt19937 random(uint32_t(resolution) * 31u);
        std::vector<int> slots(size_t(resolution) * resolution * resolution, -1);
        auto index = [&](int x, int y, int z) { return size_t(x) + size_t(resolution) * (size_t(y) + size_t(resolution) * z); };
        for (int z = 0; z < resolution; ++z)
            for (int y = 0; y < resolution; ++y)
                for (int x = 0; x < resolution; ++x) {
                    if (y < resolution / 2 && resolution >= 64) slots[index(x, y, z)] = 7;
                    else if (random() % 5 == 0) slots[index(x, y, z)] = int(random() % 4);
                }
        const BuiltTree tree = buildTree(resolution, [&](int x, int y, int z) { return slots[index(x, y, z)] >= 0; },
                                         [&](int x, int y, int z) { return slots[index(x, y, z)]; });
        const projv::utils::TileTable expected = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));

        projv::utils::TileTableBuilder builder{uint32_t(resolution)};
        const int blocks = std::max(resolution / 16, 1);
        for (int bz = 0; bz < blocks; ++bz)
            for (int by = 0; by < blocks; ++by)
                for (int bx = 0; bx < blocks; ++bx) {
                    if (resolution >= 64 && by * 16 + 15 < resolution / 2) {   // under the floor's top
                        builder.addSolid({bx, by, bz}, 7);
                        continue;
                    }
                    projv::utils::TileBlockCells cells{};
                    for (int z = 0; z < 16; ++z)
                        for (int y = 0; y < 16; ++y)
                            for (int x = 0; x < 16; ++x) {
                                const ivec3 v(bx * 16 + x, by * 16 + y, bz * 16 + z);
                                if (v.x >= resolution || v.y >= resolution || v.z >= resolution) {
                                    cells[size_t(x + 16 * (y + 16 * z))] = 1;   // outside the cube: ignored
                                    continue;
                                }
                                const int slot = slots[index(v.x, v.y, v.z)];
                                cells[size_t(x + 16 * (y + 16 * z))] = uint16_t(slot + 1);
                            }
                    builder.add({bx, by, bz}, cells);
                }
        builder.add({blocks, 0, 0}, projv::utils::TileBlockCells{});   // outside: ignored
        const projv::utils::TileTable built = builder.finish();
        CHECK(built.texels == expected.texels);
        CHECK(built.materials == expected.materials);
        CHECK(built.leafStart == expected.leafStart);
        CHECK(built.fullBlocks == expected.fullBlocks);
        CHECK(projv::utils::tileTableWellFormed(built));
        CHECK(builder.finish().texels.empty());   // empty after
    }
}

TEST_CASE("tile table: its bounds by boxes are its solid voxels' bounds") {
    for (int resolution : {4, 16, 64}) {
        for (int trial = 0; trial < 4; ++trial) {
            CAPTURE(resolution);
            CAPTURE(trial);
            std::mt19937 random(uint32_t(resolution * 101 + trial));
            const ivec3 lo(int(random() % uint32_t(resolution)), int(random() % uint32_t(resolution)), int(random() % uint32_t(resolution)));
            const ivec3 hi = glm::min(lo + ivec3(int(random() % 40u)), ivec3(resolution - 1));
            // A box, solid where trial says: whole (tiles), or sparse (leaves).
            const BuiltTree tree = buildTree(resolution, [&](int x, int y, int z) {
                if (x < lo.x || y < lo.y || z < lo.z || x > hi.x || y > hi.y || z > hi.z) return false;
                return trial % 2 == 0 || ((x * 7 + y * 13 + z * 3) % 5) == 0 || ivec3(x, y, z) == lo || ivec3(x, y, z) == hi;
            }, [&](int, int, int) { return trial == 2 ? 1 : 0; });
            const projv::utils::TileTable table = projv::utils::buildTileTable(tree.geometry, tree.materialIDs, uint32_t(resolution));
            ivec3 wantLow(1 << 20), wantHigh(-1);
            projv::utils::forEachTileVoxel(table, [&](ivec3 p, uint8_t) { wantLow = glm::min(wantLow, p); wantHigh = glm::max(wantHigh, p); });
            ivec3 low, high;
            REQUIRE(projv::utils::tileTableBounds(table, low, high));
            CHECK(low == wantLow);
            CHECK(high == wantHigh);
        }
    }
    ivec3 low, high;
    CHECK_FALSE(projv::utils::tileTableBounds(projv::utils::TileTable{}, low, high));
}

TEST_CASE("tile block edits: a ball filled and carved a block at a time matches a voxel grid") {
    // A table with something in it first, then a ball added over it (only empty voxels take the slot), then a
    // smaller ball carved: each a list of blocks and a dense edit, as a 3D brush does it.
    const int resolution = 64;
    projv::utils::TileTable table;
    table.resolution = uint32_t(resolution);
    Reference ref(resolution);
    std::vector<projv::utils::TileEdit> ground;
    for (int z = 0; z < resolution; ++z)
        for (int x = 0; x < resolution; ++x)
            for (int y = 0; y < 20 + (x + z) % 7; ++y) ground.push_back({{x, y, z}, true, uint8_t(1 + (y / 8) % 2)});
    edit(table, ref, ground);
    auto ball = [&](ivec3 c, int r, bool add, uint8_t slot) {
        std::vector<ivec3> blocks;
        for (int bz = 0; bz < resolution / 16; ++bz)
            for (int by = 0; by < resolution / 16; ++by)
                for (int bx = 0; bx < resolution / 16; ++bx) blocks.push_back({bx, by, bz});
        auto inside = [&](ivec3 v) { const ivec3 d = v - c; return d.x * d.x + d.y * d.y + d.z * d.z <= r * r; };
        projv::utils::editTileBlocks(table, blocks, [&](ivec3 b, projv::utils::TileBlockCells& cells) {
            for (int z = 0; z < 16; ++z)
                for (int y = 0; y < 16; ++y)
                    for (int x = 0; x < 16; ++x) {
                        if (!inside(b * 16 + ivec3(x, y, z))) continue;
                        uint16_t& cell = cells[size_t(x) + 16 * (size_t(y) + 16 * size_t(z))];
                        if (add && !cell) cell = uint16_t(slot + 1);
                        if (!add) cell = 0;
                    }
        });
        for (int z = 0; z < resolution; ++z)
            for (int y = 0; y < resolution; ++y)
                for (int x = 0; x < resolution; ++x) {
                    if (!inside({x, y, z})) continue;
                    int& v = ref.at({x, y, z});
                    if (add && v < 0) v = slot;
                    if (!add) v = -1;
                }
    };
    ball({30, 24, 33}, 17, true, 7);
    CHECK(differences(table, ref) == 0);
    ball({26, 20, 30}, 9, false, 0);
    CHECK(differences(table, ref) == 0);
    CHECK(projv::utils::tileTableWellFormed(table));
    // Carved down to nothing: empty, as applyTileEdits leaves it.
    ball({32, 32, 32}, 200, false, 0);
    CHECK(table.texels.empty());
}

TEST_CASE("tile block edits: whole-block fills and clears match a voxel grid, and count what they change") {
    // Blocks wholly inside a brush go as one op: FillEmpty fills only empty voxels (an empty block becomes a solid
    // tile, a full one is left alone), Clear empties the block. The rest are edited cell by cell.
    const int resolution = 64;
    projv::utils::TileTable table;
    table.resolution = uint32_t(resolution);
    Reference ref(resolution);
    std::vector<projv::utils::TileEdit> ground;
    for (int z = 0; z < resolution; ++z)
        for (int x = 0; x < resolution; ++x)
            for (int y = 0; y < 20 + (x + z) % 7; ++y) ground.push_back({{x, y, z}, true, uint8_t(1 + (y / 8) % 2)});
    edit(table, ref, ground);
    using Op = projv::utils::TileBlockOp;
    auto apply = [&](Op::Kind whole, uint8_t slot, ivec3 lo, ivec3 hi) {   // blocks lo..hi whole, the row above by cells
        std::vector<Op> ops;
        for (int bz = lo.z; bz <= hi.z; ++bz)
            for (int bx = lo.x; bx <= hi.x; ++bx) {
                for (int by = lo.y; by <= hi.y; ++by) ops.push_back({{bx, by, bz}, whole, slot});
                if (hi.y + 1 < resolution / 16) ops.push_back({{bx, hi.y + 1, bz}, Op::Cells, slot});
            }
        uint64_t expected = 0;
        for (int z = lo.z * 16; z < (hi.z + 1) * 16; ++z)
            for (int y = lo.y * 16; y < (hi.y + 1) * 16; ++y)
                for (int x = lo.x * 16; x < (hi.x + 1) * 16; ++x) {
                    int& v = ref.at({x, y, z});
                    if (whole == Op::FillEmpty && v < 0) { v = slot; expected++; }
                    if (whole == Op::Clear && v >= 0) { v = -1; expected++; }
                }
        // The cells row: the bottom voxel of each column set to the slot.
        for (int z = lo.z * 16; z < (hi.z + 1) * 16; ++z)
            for (int x = lo.x * 16; x < (hi.x + 1) * 16; ++x)
                if ((hi.y + 1) * 16 < resolution) ref.at({x, (hi.y + 1) * 16, z}) = slot;
        const uint64_t changed = projv::utils::editTileBlocks(table, ops, [&](ivec3, projv::utils::TileBlockCells& cells) {
            for (int z = 0; z < 16; ++z)
                for (int x = 0; x < 16; ++x) cells[size_t(x) + 16 * 16 * size_t(z)] = uint16_t(slot + 1);
        });
        CHECK(changed == expected);
    };
    apply(Op::FillEmpty, 5, {0, 0, 0}, {1, 1, 1});   // the ground's blocks, part full, and empty ones above it
    CHECK(differences(table, ref) == 0);
    apply(Op::FillEmpty, 6, {0, 0, 0}, {1, 1, 1});   // nothing empty left: unchanged
    CHECK(differences(table, ref) == 0);
    apply(Op::Clear, 0, {1, 0, 1}, {3, 1, 3});
    CHECK(differences(table, ref) == 0);
    CHECK(projv::utils::tileTableWellFormed(table));
}

TEST_CASE("tile block reads: a block read gives what editTileBlocks hands its callback, and nothing outside") {
    const int resolution = 64;
    projv::utils::TileTable table;
    table.resolution = uint32_t(resolution);
    Reference ref(resolution);
    std::vector<projv::utils::TileEdit> ground;   // solid tiles, partial blocks, leaves and empty blocks
    for (int z = 0; z < resolution; ++z)
        for (int x = 0; x < resolution; ++x)
            for (int y = 0; y < 20 + (x + z) % 7; ++y) ground.push_back({{x, y, z}, true, uint8_t(1 + (y / 8) % 2)});
    for (int i = 0; i < 300; ++i) ground.push_back({{(i * 37) % 64, 40 + (i * 11) % 20, (i * 53) % 64}, true, uint8_t(3 + i % 4)});
    edit(table, ref, ground);
    projv::utils::TileBlockCells cells;
    for (int bz = 0; bz < resolution / 16; ++bz)
        for (int by = 0; by < resolution / 16; ++by)
            for (int bx = 0; bx < resolution / 16; ++bx) {
                projv::utils::readTileBlock(table, {bx, by, bz}, cells);
                int wrong = 0;
                for (int z = 0; z < 16; ++z)
                    for (int y = 0; y < 16; ++y)
                        for (int x = 0; x < 16; ++x) {
                            const int v = ref.at(ivec3(bx, by, bz) * 16 + ivec3(x, y, z));
                            wrong += cells[size_t(x) + 16 * (size_t(y) + 16 * size_t(z))] != uint16_t(v < 0 ? 0 : v + 1);
                        }
                CHECK(wrong == 0);
            }
    projv::utils::readTileBlock(table, {4, 0, 0}, cells);   // outside the cube
    CHECK(std::all_of(cells.begin(), cells.end(), [](uint16_t c) { return c == 0; }));
    projv::utils::readTileBlock(projv::utils::TileTable{}, {0, 0, 0}, cells);   // an empty table
    CHECK(std::all_of(cells.begin(), cells.end(), [](uint16_t c) { return c == 0; }));
}

TEST_CASE("tile table: a dense table keeps a leaf for every brick, empty or full, where denseTileLeafIndex says") {
    using projv::core::ivec3;
    const ivec3 bricks(8, 4, 12);   // 32 x 16 x 48 voxels: 2 x 1 x 3 blocks, regions 1 x 1 x 1
    auto sphere = [](ivec3 v) {
        const ivec3 d = v - ivec3(16, 8, 24);
        return d.x * d.x + d.y * d.y + d.z * d.z < 100;
    };
    projv::utils::TileTable t = projv::utils::denseTileTable(64, bricks, {7, 9}, sphere);
    REQUIRE(projv::utils::tileTableWellFormed(t));
    CHECK(t.partialBricks == uint32_t(8 * 4 * 12));
    CHECK(t.texels.size() / 4 - t.leafStart == size_t(8 * 4 * 12));
    int mismatched = 0;
    for (int z = 0; z < 48; z++)
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 32; x++) {
                uint8_t slot = 0;
                const bool solid = projv::utils::tileTableVoxel(t, ivec3(x, y, z), &slot);
                if (solid != sphere(ivec3(x, y, z)) || (solid && slot != 7)) mismatched++;
            }
    CHECK(mismatched == 0);
    // Every brick has its own leaf: writing one brick's mask through its index changes that brick alone.
    const ivec3 brick(5, 3, 10);
    uint32_t* leaf = &t.texels[(t.leafStart + projv::utils::denseTileLeafIndex(brick, bricks)) * 4];
    leaf[0] = leaf[1] = 0xFFFFFFFFu;
    leaf[2] = projv::encodeLeafNode(1, true);
    uint8_t slot = 0;
    CHECK(projv::utils::tileTableVoxel(t, brick * 4 + ivec3(1, 2, 3), &slot));
    CHECK(slot == 9);
    CHECK_FALSE(projv::utils::tileTableVoxel(t, (brick + ivec3(1, 0, 0)) * 4 + ivec3(1, 2, 3)));
    // Not whole blocks: refused (an empty table).
    CHECK(projv::utils::denseTileTable(64, ivec3(6, 4, 4), {1}).texels.empty());
}
