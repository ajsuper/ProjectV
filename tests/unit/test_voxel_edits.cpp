// Voxel edits that remove nothing must change nothing: no grid growth, no empty cells, no chunk
// turned into a grid. And a chunk carved down to nothing is known to have no geometry, so the GPU
// upload can draw it as empty (a bomb crater in examples/16-sandbox once drew other parts of the
// arena where cells had been emptied or created empty).

#include "doctest/doctest.h"

#include <algorithm>
#include <tuple>
#include <vector>

#include "utils/blob_voxels.h"
#include "utils/editing.h"
#include "utils/tile_table.h"
#include "utils/scene_query.h"

namespace {
    using projv::ComponentHandle;
    using projv::core::ivec3;
    namespace utils = projv::utils;

    std::vector<projv::PendingVoxelOp> box(ivec3 low, ivec3 high, bool add) {
        std::vector<projv::PendingVoxelOp> ops;
        for (int z = low.z; z <= high.z; z++)
            for (int y = low.y; y <= high.y; y++)
                for (int x = low.x; x <= high.x; x++) ops.push_back({add, ivec3(x, y, z), 0x3FFFFFFFu});
        return ops;
    }

    size_t liveCells(const projv::Scene& scene, ComponentHandle h) {
        const projv::SceneGrid& g = scene.grids[size_t(scene.components[h].gridIndex)];
        size_t n = 0;
        for (int32_t c : g.cellToChunk) n += c >= 0;
        return n;
    }
}

TEST_CASE("removing voxels where a grid has no cells neither grows it nor makes cells") {
    projv::Scene scene;
    ComponentHandle h = utils::addComponent(scene, projv::ComponentKind::Chunk, "g", projv::INVALID_COMPONENT_HANDLE, 16, 0.5f);
    utils::queueVoxelAdd(scene, h, box({0, 0, 0}, {39, 1, 39}, true));   // a 3x1x3-cell floor
    utils::updateScene(scene);
    REQUIRE(scene.components[h].kind == projv::ComponentKind::Grid);
    const projv::SceneGrid& grid = scene.grids[size_t(scene.components[h].gridIndex)];
    ivec3 dims = grid.dims, origin = grid.originCellCoord;
    size_t cells = liveCells(scene, h), chunks = scene.chunks.size();

    // A crater that reaches below, above and beside the floor: most of it is empty space.
    utils::queueVoxelRemove(scene, h, box({-20, -20, -20}, {60, 40, 60}, false));
    utils::updateScene(scene);
    CHECK(grid.dims == dims);
    CHECK(grid.originCellCoord == origin);
    CHECK(liveCells(scene, h) == cells);
    CHECK(scene.chunks.size() == chunks);
    // ...and it did remove what was there: every cell is carved hollow, and known to be.
    for (int32_t c : grid.cellToChunk)
        if (c >= 0) CHECK_FALSE(utils::chunkHasGeometry(scene, projv::ChunkHandle(c)));
}

TEST_CASE("removing voxels outside a chunk's cube does not turn it into a grid") {
    projv::Scene scene;
    ComponentHandle h = utils::addComponent(scene, projv::ComponentKind::Chunk, "c", projv::INVALID_COMPONENT_HANDLE, 16, 0.5f);
    utils::queueVoxelAdd(scene, h, box({0, 0, 0}, {3, 3, 3}, true));
    utils::updateScene(scene);
    utils::queueVoxelRemove(scene, h, box({-4, -4, -4}, {20, 1, 20}, false));
    utils::updateScene(scene);
    CHECK(scene.components[h].kind == projv::ComponentKind::Chunk);
    projv::ChunkHandle chunk = scene.components[h].chunkHandle;
    CHECK(utils::chunkHasGeometry(scene, chunk));   // rows 2 and 3 are left

    // Adding outside the cube still grows it into a grid: placing voxels is what grows things.
    utils::queueVoxelAdd(scene, h, box({20, 0, 0}, {20, 0, 0}, true));
    utils::updateScene(scene);
    CHECK(scene.components[h].kind == projv::ComponentKind::Grid);
}

namespace {
    // Every voxel of a component's chunks, by chunk: (cell, position in it, slot), sorted; and each chunk's table.
    struct Voxels {
        std::vector<std::tuple<int32_t, int, int, int, uint8_t>> voxels;
        std::vector<std::pair<int32_t, std::vector<uint32_t>>> texels;
    };
    Voxels voxelsOf(const projv::Scene& scene, ComponentHandle h) {
        Voxels out;
        const projv::ComponentRecord& comp = scene.components[h];
        std::vector<size_t> chunks;
        if (comp.kind == projv::ComponentKind::Chunk) chunks.push_back(comp.chunkHandle);
        else
            for (int32_t c : scene.grids[size_t(comp.gridIndex)].cellToChunk)
                if (c >= 0) chunks.push_back(size_t(c));
        for (size_t c : chunks) {
            const projv::Chunk& chunk = scene.chunks[c];
            if (chunk.geometryPoolIndex < 0) continue;
            const utils::TileTable& t = utils::blobTiles(scene.geometryPool[size_t(chunk.geometryPoolIndex)]);
            utils::forEachTileVoxel(t, [&](ivec3 p, uint8_t slot) { out.voxels.push_back({chunk.cellIndex, p.x, p.y, p.z, slot}); });
            out.texels.push_back({chunk.cellIndex, t.texels});
        }
        std::sort(out.voxels.begin(), out.voxels.end());
        std::sort(out.texels.begin(), out.texels.end());
        return out;
    }
}

TEST_CASE("removeVoxelsNow and placeVoxelsNow take blocks: whole or partly named, what listing their voxels does") {
    // support-detection.md S4: a big piece's voxels moved by 16^3 block. A level of random boxes; voxels named
    // as a list on one copy and, block by block, as VoxelBlocks (a whole one, a partly named one, one named
    // beside listed voxels) on the other; then a piece placed both ways.
    uint32_t seed = 7;
    auto next = [&](int n) {
        seed = seed * 1664525u + 1013904223u;
        return int((seed >> 8) % uint32_t(n));
    };
    const uint32_t colours[3] = {0x20080200u, 0x3FF00000u, 0x000FFC00u};
    projv::Scene listed, blocked;
    ComponentHandle a = utils::addComponent(listed, projv::ComponentKind::Chunk, "a", projv::INVALID_COMPONENT_HANDLE, 64, 0.5f);
    ComponentHandle b = utils::addComponent(blocked, projv::ComponentKind::Chunk, "b", projv::INVALID_COMPONENT_HANDLE, 64, 0.5f);
    for (int i = 0; i < 30; i++) {
        const ivec3 low(next(55), next(55), next(55));
        std::vector<projv::PendingVoxelOp> ops = box(low, glm::min(low + ivec3(next(24), next(24), next(24)), ivec3(63)), true);
        const uint32_t colour = colours[next(3)];
        for (auto& o : ops) o.packedColor = colour;
        utils::queueVoxelAdd(listed, a, ops);
        utils::queueVoxelAdd(blocked, b, ops);
    }
    utils::updateScene(listed);
    utils::updateScene(blocked);
    REQUIRE(voxelsOf(listed, a).voxels == voxelsOf(blocked, b).voxels);

    // Removed: the whole block at (16, 16, 16); half the block at (32, 0, 0), as cells; random voxels in the
    // block at (0, 32, 32), as cells, with a few of them listed too.
    std::vector<ivec3> gone, rest;
    std::vector<utils::VoxelBlock> blocks;
    blocks.push_back(utils::VoxelBlock{ivec3(16), 0, 4096, nullptr});
    for (int i = 0; i < 4096; i++) gone.push_back(ivec3(16) + ivec3(i & 15, (i >> 4) & 15, i >> 8));
    auto half = std::make_shared<std::array<uint16_t, 4096>>();
    auto some = std::make_shared<std::array<uint16_t, 4096>>();
    for (int i = 0; i < 4096; i++) {
        if ((i & 15) < 8) { (*half)[size_t(i)] = 1; gone.push_back(ivec3(32, 0, 0) + ivec3(i & 15, (i >> 4) & 15, i >> 8)); }
        if (next(3) == 0) { (*some)[size_t(i)] = 1; gone.push_back(ivec3(0, 32, 32) + ivec3(i & 15, (i >> 4) & 15, i >> 8)); }
    }
    blocks.push_back(utils::VoxelBlock{ivec3(32, 0, 0), 0, uint16_t(std::count(half->begin(), half->end(), 1)), half});
    blocks.push_back(utils::VoxelBlock{ivec3(0, 32, 32), 0, uint16_t(std::count(some->begin(), some->end(), 1)), some});
    for (int i = 0; i < 200; i++) rest.push_back(ivec3(next(16), 32 + next(16), 32 + next(16)));
    for (int i = 0; i < 3000; i++) rest.push_back(ivec3(next(64), next(64), next(64)));
    gone.insert(gone.end(), rest.begin(), rest.end());
    utils::removeVoxelsNow(listed, a, gone);
    utils::updateScene(listed);
    utils::removeVoxelsNow(blocked, b, rest, blocks);
    utils::updateScene(blocked);
    const Voxels la = voxelsOf(listed, a), bb = voxelsOf(blocked, b);
    CHECK(la.voxels == bb.voxels);
    CHECK(la.texels == bb.texels);

    // Placed in a new piece (a grid as it grows): a whole one-slot block, a partly filled block of two slots,
    // listed voxels, one of them inside the partial block with another slot (the list's wins: it goes last).
    ComponentHandle pa = utils::addComponent(listed, projv::ComponentKind::Chunk, "pa", projv::INVALID_COMPONENT_HANDLE, 16, 0.5f);
    ComponentHandle pb = utils::addComponent(blocked, projv::ComponentKind::Chunk, "pb", projv::INVALID_COMPONENT_HANDLE, 16, 0.5f);
    listed.components[pa].materialPalette = listed.components[a].materialPalette;
    blocked.components[pb].materialPalette = blocked.components[b].materialPalette;
    const size_t slots = listed.components[a].materialPalette.size();
    REQUIRE(slots >= 3);
    std::vector<ivec3> at, extra;
    std::vector<uint8_t> slotOf, extraSlots;
    std::vector<utils::VoxelBlock> placed;
    placed.push_back(utils::VoxelBlock{ivec3(32, 0, 16), 2, 4096, nullptr});
    for (int i = 0; i < 4096; i++) { at.push_back(ivec3(32, 0, 16) + ivec3(i & 15, (i >> 4) & 15, i >> 8)); slotOf.push_back(2); }
    auto mixed = std::make_shared<std::array<uint16_t, 4096>>();
    for (int i = 0; i < 4096; i++)
        if (next(2)) {
            const uint8_t sl = uint8_t(next(2));
            (*mixed)[size_t(i)] = uint16_t(sl + 1);
            at.push_back(ivec3(0, 16, 48) + ivec3(i & 15, (i >> 4) & 15, i >> 8));
            slotOf.push_back(sl);
        }
    placed.push_back(utils::VoxelBlock{ivec3(0, 16, 48), 0, uint16_t(4096 - std::count(mixed->begin(), mixed->end(), 0)), mixed});
    for (int i = 0; i < 2000; i++) {
        extra.push_back(i < 50 ? ivec3(0, 16, 48) + ivec3(next(16), next(16), next(16)) : ivec3(next(70), next(40), next(70)));
        extraSlots.push_back(uint8_t(next(int(slots))));
    }
    at.insert(at.end(), extra.begin(), extra.end());
    slotOf.insert(slotOf.end(), extraSlots.begin(), extraSlots.end());
    utils::placeVoxelsNow(listed, pa, at, slotOf);
    utils::updateScene(listed);
    utils::placeVoxelsNow(blocked, pb, extra, extraSlots, placed);
    utils::updateScene(blocked);
    REQUIRE(listed.components[pa].kind == blocked.components[pb].kind);
    const Voxels lp = voxelsOf(listed, pa), bp = voxelsOf(blocked, pb);
    CHECK(lp.voxels.size() > 6000);
    CHECK(lp.voxels == bp.voxels);
    CHECK(lp.texels == bp.texels);
}

TEST_CASE("removeVoxelsNow and placeVoxelsNow leave what the queue leaves, voxel for voxel and table for table") {
    // A grid of 16^3 cells and one 64^3 chunk, of random boxes in three colours; random voxels and whole blocks
    // removed, the queue's way and at once; then a piece made of what was removed, both ways.
    for (uint32_t resolution : {16u, 64u}) {
        CAPTURE(resolution);
        uint32_t seed = 99;
        auto next = [&](int n) {
            seed = seed * 1664525u + 1013904223u;
            return int((seed >> 8) % uint32_t(n));
        };
        const uint32_t colours[3] = {0x20080200u, 0x3FF00000u, 0x000FFC00u};
        projv::Scene queued, now;
        ComponentHandle a = utils::addComponent(queued, projv::ComponentKind::Chunk, "a", projv::INVALID_COMPONENT_HANDLE, resolution, 0.5f);
        ComponentHandle b = utils::addComponent(now, projv::ComponentKind::Chunk, "b", projv::INVALID_COMPONENT_HANDLE, resolution, 0.5f);
        const int span = resolution == 16 ? 60 : 63;
        for (int i = 0; i < 30; i++) {
            const ivec3 low(next(span - 8), next(span - 8), next(span - 8));
            const ivec3 high = low + ivec3(next(24), next(24), next(24));
            std::vector<projv::PendingVoxelOp> ops = box(low, glm::min(high, ivec3(span)), true);
            const uint32_t colour = colours[next(3)];
            for (auto& o : ops) o.packedColor = colour;
            utils::queueVoxelAdd(queued, a, ops);
            utils::queueVoxelAdd(now, b, ops);
        }
        utils::updateScene(queued);
        utils::updateScene(now);
        REQUIRE(voxelsOf(queued, a).voxels == voxelsOf(now, b).voxels);
        // What goes: two whole 16^3 blocks (solid or not) and random voxels, some empty, some twice.
        std::vector<ivec3> gone;
        for (int z = 16; z < 32; z++)
            for (int y = 16; y < 32; y++)
                for (int x = 0; x < 32; x++) gone.push_back(ivec3(x, y, z));
        for (int z = 0; z < 16; z++)   // three quarters of a block
            for (int y = 32; y < 48; y++)
                for (int x = 32; x < 44; x++) gone.push_back(ivec3(x, y, z));
        for (int i = 0; i < 20000; i++) gone.push_back(ivec3(next(span + 4) - 2, next(span + 4) - 2, next(span + 4) - 2));
        std::vector<projv::PendingVoxelOp> ops;
        for (ivec3 p : gone) ops.push_back({false, p, 0});
        utils::queueVoxelRemove(queued, a, ops);
        utils::updateScene(queued);
        utils::removeVoxelsNow(now, b, gone);
        utils::updateScene(now);
        const Voxels qa = voxelsOf(queued, a), nb = voxelsOf(now, b);
        CHECK(qa.voxels == nb.voxels);
        CHECK(qa.texels == nb.texels);

        // A piece of random voxels and slots, a solid one-slot block among them.
        ComponentHandle pa = utils::addComponent(queued, projv::ComponentKind::Chunk, "pa", projv::INVALID_COMPONENT_HANDLE, 16, 0.5f);
        ComponentHandle pb = utils::addComponent(now, projv::ComponentKind::Chunk, "pb", projv::INVALID_COMPONENT_HANDLE, 16, 0.5f);
        queued.components[pa].materialPalette = queued.components[a].materialPalette;
        now.components[pb].materialPalette = now.components[b].materialPalette;
        const size_t slots = queued.components[a].materialPalette.size();
        REQUIRE(slots >= 3);
        std::vector<ivec3> at;
        std::vector<uint8_t> slotOf;
        for (int z = 32; z < 48; z++)
            for (int y = 0; y < 16; y++)
                for (int x = 16; x < 32; x++) { at.push_back(ivec3(x, y, z)); slotOf.push_back(1); }
        for (int z = 48; z < 64; z++)   // three quarters of a block, one slot
            for (int y = 16; y < 32; y++)
                for (int x = 16; x < 28; x++) { at.push_back(ivec3(x, y, z)); slotOf.push_back(2); }
        for (int i = 0; i < 30000; i++) {
            at.push_back(ivec3(next(70), next(40), next(70)));
            slotOf.push_back(uint8_t(next(int(slots))));
        }
        std::vector<projv::PendingVoxelOp> adds;
        for (size_t i = 0; i < at.size(); i++) adds.push_back({true, at[i], queued.components[pa].materialPalette[slotOf[i]].packedColor, slotOf[i]});
        utils::queueVoxelAdd(queued, pa, adds);
        utils::updateScene(queued);
        utils::placeVoxelsNow(now, pb, at, slotOf);
        utils::updateScene(now);
        REQUIRE(queued.components[pa].kind == now.components[pb].kind);
        const Voxels qp = voxelsOf(queued, pa), np = voxelsOf(now, pb);
        CHECK(qp.voxels.size() > 30000);
        CHECK(qp.voxels == np.voxels);
        CHECK(qp.texels == np.texels);
    }
}

TEST_CASE("a GPU-edited chunk's CPU edits are handed to the GPU, its table untouched, its cube kept") {
    projv::Scene scene;
    ComponentHandle h = utils::addComponent(scene, projv::ComponentKind::Chunk, "c", projv::INVALID_COMPONENT_HANDLE, 16, 0.5f);
    utils::queueVoxelAdd(scene, h, box({0, 0, 0}, {3, 3, 3}, true));
    utils::updateScene(scene);
    const uint32_t chunk = scene.components[h].chunkHandle;
    projv::GeometryBlob& blob = scene.geometryPool[size_t(scene.chunks[chunk].geometryPoolIndex)];
    const utils::TileTable before = utils::blobTiles(blob);
    blob.gpuEdited = true;   // as graphics::GpuEditable leaves it

    utils::queueVoxelRemove(scene, h, box({0, 0, 0}, {1, 0, 0}, false));
    utils::queueVoxelAdd(scene, h, {{true, ivec3(8, 8, 8), 0x3FFFFFFFu},
                                    {true, ivec3(20, 0, 0), 0x3FFFFFFFu}});   // outside the cube: dropped, never a grid
    utils::updateScene(scene);
    const projv::GeometryBlob& after = scene.geometryPool[size_t(scene.chunks[chunk].geometryPoolIndex)];
    CHECK(scene.components[h].kind == projv::ComponentKind::Chunk);
    CHECK(utils::blobTiles(after).texels == before.texels);
    REQUIRE(after.gpuPendingEdits.size() == 3);
    CHECK(after.gpuPendingEdits[0].voxel == ivec3(0, 0, 0));
    CHECK_FALSE(after.gpuPendingEdits[0].add);
    CHECK(after.gpuPendingEdits[2].voxel == ivec3(8, 8, 8));
    CHECK(after.gpuPendingEdits[2].add);
}

TEST_CASE("a GPU-edited chunk's removeVoxelsNow and placeVoxelsNow are handed to the GPU too") {
    projv::Scene scene;
    ComponentHandle h = utils::addComponent(scene, projv::ComponentKind::Chunk, "c", projv::INVALID_COMPONENT_HANDLE, 64, 0.5f);
    utils::queueVoxelAdd(scene, h, box({0, 0, 0}, {31, 15, 15}, true));
    utils::updateScene(scene);
    const uint32_t chunk = scene.components[h].chunkHandle;
    projv::GeometryBlob& blob = scene.geometryPool[size_t(scene.chunks[chunk].geometryPoolIndex)];
    const utils::TileTable before = utils::blobTiles(blob);
    blob.gpuEdited = true;
    utils::VoxelBlock whole;
    whole.corner = ivec3(16, 0, 0);
    utils::removeVoxelsNow(scene, h, {ivec3(1, 2, 3)}, {whole});
    utils::placeVoxelsNow(scene, h, {ivec3(40, 40, 40)}, {5});
    const projv::GeometryBlob& after = scene.geometryPool[size_t(scene.chunks[chunk].geometryPoolIndex)];
    CHECK(utils::blobTiles(after).texels == before.texels);
    const auto& edits = after.gpuPendingEdits;
    REQUIRE(edits.size() >= 4096 + 2);
    CHECK(std::count_if(edits.begin(), edits.end(), [](const utils::TileEdit& e) { return !e.add; }) == 4097);
    CHECK(std::any_of(edits.begin(), edits.end(), [](const utils::TileEdit& e) { return !e.add && e.voxel == ivec3(1, 2, 3); }));
    CHECK(std::any_of(edits.begin(), edits.end(), [](const utils::TileEdit& e) { return !e.add && e.voxel == ivec3(31, 15, 15); }));
    CHECK(std::any_of(edits.begin(), edits.end(), [](const utils::TileEdit& e) { return e.add && e.voxel == ivec3(40, 40, 40) && e.slot == 5; }));
}
