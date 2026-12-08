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
