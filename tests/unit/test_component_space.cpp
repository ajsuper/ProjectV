// The component voxel lattice (utils/component_space.h): one voxel space per data component, loose
// Chunk or Grid, defined where no block exists yet, and the same space the edit queue speaks.

#include "doctest/doctest.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "utils/component_space.h"
#include "utils/editing.h"
#include "utils/picking.h"
#include "utils/scene_query.h"

namespace {
    using projv::ChunkHandle;
    using projv::ComponentHandle;
    using projv::core::ivec3;
    using projv::core::quat;
    using projv::core::vec3;
    namespace utils = projv::utils;

    constexpr uint32_t RED = 0x3FF00000u, BLUE = 0x000003FFu;

    ComponentHandle chunkComponent(projv::Scene& scene, uint32_t resolution = 16, float voxelScale = 0.5f) {
        return utils::addComponent(scene, projv::ComponentKind::Chunk, "c", projv::INVALID_COMPONENT_HANDLE,
                                   resolution, voxelScale);
    }

    void add(projv::Scene& scene, ComponentHandle h, const std::vector<ivec3>& voxels, uint32_t color = RED) {
        std::vector<projv::PendingVoxelOp> ops;
        for (ivec3 v : voxels) ops.push_back({true, v, color});
        REQUIRE(utils::queueVoxelAdd(scene, h, ops));
        utils::updateScene(scene);
    }

    bool near3(vec3 a, vec3 b, float tolerance = 1e-4f) {
        return std::abs(a.x - b.x) < tolerance && std::abs(a.y - b.y) < tolerance && std::abs(a.z - b.z) < tolerance;
    }

    // The centre of a chunk-local voxel in the world, from the chunk's own header: what the renderer
    // and pickVoxel place it at.
    vec3 chunkVoxelCentre(const projv::Scene& scene, ChunkHandle handle, ivec3 local) {
        const projv::Chunk& chunk = scene.chunks[handle];
        float voxel = chunk.header.scale / float(chunk.header.resolution);
        return chunk.header.position + glm::mat3_cast(chunk.header.rotation) * ((vec3(local) + 0.5f) * voxel);
    }
}

TEST_CASE("a loose chunk's space is its own header, and reads what was written") {
    projv::Scene scene;
    ComponentHandle h = chunkComponent(scene);
    utils::setComponentTransform(scene, h, vec3(3, -2, 7), glm::angleAxis(0.7f, glm::normalize(vec3(1, 2, 3))), 1.0f);
    add(scene, h, {{1, 2, 3}, {15, 0, 0}});
    add(scene, h, {{4, 4, 4}}, BLUE);

    utils::ComponentSpace space = utils::componentSpace(scene, h);
    REQUIRE(space.valid);
    CHECK_FALSE(space.isGrid);
    CHECK(space.resolution == 16);
    CHECK(space.voxelSize == doctest::Approx(0.5f));

    uint8_t red = 0, blue = 0;
    CHECK(utils::componentVoxel(scene, space, {1, 2, 3}, &red));
    CHECK(utils::componentVoxel(scene, space, {4, 4, 4}, &blue));
    CHECK(red != blue);
    CHECK_FALSE(utils::componentVoxel(scene, space, {2, 2, 2}));
    CHECK_FALSE(utils::componentVoxel(scene, space, {16, 0, 0}));   // outside the cube: not held
    CHECK_FALSE(utils::componentVoxel(scene, space, {-1, 0, 0}));

    // World <-> voxel are inverses, and agree with the chunk's header.
    for (ivec3 v : {ivec3(1, 2, 3), ivec3(15, 0, 0), ivec3(-4, 20, 9)}) {
        vec3 world = utils::componentVoxelToWorld(space, v);
        CHECK(utils::worldToComponentVoxel(space, world) == v);
    }
    CHECK(near3(utils::componentVoxelToWorld(space, {1, 2, 3}), chunkVoxelCentre(scene, space.chunk, {1, 2, 3})));

    ivec3 out;
    CHECK(utils::chunkVoxelToComponentVoxel(scene, h, space.chunk, {5, 6, 7}, out));
    CHECK(out == ivec3(5, 6, 7));
}

TEST_CASE("a grid's space is one lattice across its blocks, after growing down as well as up") {
    projv::Scene scene;
    ComponentHandle h = chunkComponent(scene, 16, 0.25f);
    utils::setComponentTransform(scene, h, vec3(-1, 4, 2), glm::angleAxis(1.1f, glm::normalize(vec3(0, 1, 1))), 1.0f);
    add(scene, h, {{0, 0, 0}});
    // Past the cube on both sides: the chunk becomes a grid, and the grid grows below its origin.
    const std::vector<ivec3> voxels = {{0, 0, 0}, {20, 3, 3}, {-1, -1, -1}, {-17, 5, 40}, {33, -20, 2}};
    add(scene, h, voxels);

    REQUIRE(scene.components[h].kind == projv::ComponentKind::Grid);
    utils::ComponentSpace space = utils::componentSpace(scene, h);
    REQUIRE(space.valid);
    CHECK(space.isGrid);
    CHECK(space.resolution == 16);
    CHECK(space.coordOrigin != ivec3(0));   // grown downward

    for (ivec3 v : voxels) {
        CAPTURE(v);
        CHECK(utils::componentVoxel(scene, space, v));
        ChunkHandle chunk;
        ivec3 local;
        REQUIRE(utils::componentVoxelToChunk(scene, space, v, chunk, local));
        // The lattice's centre is the block's own centre for that voxel: no seam between blocks.
        CHECK(near3(utils::componentVoxelToWorld(space, v), chunkVoxelCentre(scene, chunk, local)));
        ivec3 back;
        REQUIRE(utils::chunkVoxelToComponentVoxel(scene, h, chunk, local, back));
        CHECK(back == v);
        CHECK(utils::worldToComponentVoxel(space, utils::componentVoxelToWorld(space, v)) == v);
    }
    CHECK_FALSE(utils::componentVoxel(scene, space, {1, 1, 1}));
    // Far outside every block: still a place on the lattice, just not held by anything.
    ChunkHandle unused;
    ivec3 local;
    CHECK_FALSE(utils::componentVoxelToChunk(scene, space, {500, 500, 500}, unused, local));
    vec3 distant = utils::componentVoxelToWorld(space, {500, 500, 500});
    CHECK(utils::worldToComponentVoxel(space, distant) == ivec3(500, 500, 500));
}

TEST_CASE("a pick lands on the component voxel the edit queue would write") {
    projv::Scene scene;
    ComponentHandle h = chunkComponent(scene, 16, 1.0f);
    add(scene, h, {{0, 0, 0}});
    add(scene, h, {{-5, 2, 3}, {18, 2, 3}});   // a grid now, with blocks either side of the first
    REQUIRE(scene.components[h].kind == projv::ComponentKind::Grid);
    utils::ComponentSpace space = utils::componentSpace(scene, h);

    for (ivec3 target : {ivec3(-5, 2, 3), ivec3(18, 2, 3)}) {
        CAPTURE(target);
        vec3 centre = utils::componentVoxelToWorld(space, target);
        utils::VoxelPick pick = utils::pickVoxel(scene, centre + vec3(0, 50, 0), vec3(0, -1, 0));
        REQUIRE(pick.hit);
        ivec3 coord;
        REQUIRE(utils::pickToComponentVoxel(scene, pick, coord));
        CHECK(coord == target);
        // The face struck was the top: the cell above is where an additive brush writes.
        CHECK(utils::worldDirectionToComponentAxis(space, vec3(0, 1, 0)) == pick.faceNormal);
    }
}

TEST_CASE("a chunk of another component is not this component's") {
    projv::Scene scene;
    ComponentHandle a = chunkComponent(scene), b = chunkComponent(scene);
    add(scene, a, {{1, 1, 1}});
    add(scene, b, {{1, 1, 1}});
    ivec3 out;
    CHECK_FALSE(utils::chunkVoxelToComponentVoxel(scene, a, scene.components[b].chunkHandle, {1, 1, 1}, out));

    ComponentHandle folder = utils::addComponent(scene, projv::ComponentKind::Asset, "folder",
                                                 projv::INVALID_COMPONENT_HANDLE, 16, 1.0f);
    CHECK_FALSE(utils::componentSpace(scene, folder).valid);
    CHECK_FALSE(utils::componentSpace(scene, 9999).valid);
}

TEST_CASE("a turned space names the axis a world direction points along") {
    utils::ComponentSpace space = utils::latticeSpace(vec3(0), glm::angleAxis(glm::radians(90.0f), vec3(0, 1, 0)), 1.0f);
    REQUIRE(space.valid);
    CHECK(space.resolution == 0);   // mapping only
    // A quarter turn about y takes component +x to world -z.
    CHECK(utils::worldDirectionToComponentAxis(space, vec3(0, 0, -1)) == ivec3(1, 0, 0));
    CHECK(utils::worldDirectionToComponentAxis(space, vec3(0.1f, 0.9f, 0)) == ivec3(0, 1, 0));
    CHECK(utils::worldDirectionToComponentAxis(space, vec3(0)) == ivec3(0));
    // A mapping-only space holds no voxels.
    projv::Scene scene;
    CHECK_FALSE(utils::componentVoxel(scene, space, {0, 0, 0}));
    CHECK_FALSE(utils::latticeSpace(vec3(0), quat(1, 0, 0, 0), 0.0f).valid);
}

TEST_CASE("content bounds are the voxels' box, a grid's across its blocks, and follow edits") {
    projv::Scene scene;
    ComponentHandle h = chunkComponent(scene, 16, 1.0f);
    ivec3 low, high;
    CHECK_FALSE(utils::componentContentBounds(scene, h, low, high));   // nothing yet

    add(scene, h, {{3, 4, 5}, {7, 2, 9}});
    REQUIRE(utils::componentContentBounds(scene, h, low, high));
    CHECK(low == ivec3(3, 2, 5));
    CHECK(high == ivec3(7, 4, 9));
    REQUIRE(utils::chunkContentBounds(scene, scene.components[h].chunkHandle, low, high));
    CHECK(low == ivec3(3, 2, 5));

    // Grown into a grid both ways: the box spans blocks, in the component's space.
    add(scene, h, {{-20, 0, 1}, {40, 33, 2}});
    REQUIRE(scene.components[h].kind == projv::ComponentKind::Grid);
    REQUIRE(utils::componentContentBounds(scene, h, low, high));
    CHECK(low == ivec3(-20, 0, 1));
    CHECK(high == ivec3(40, 33, 9));
    CHECK(utils::componentBlocks(scene, h).size() == 3);   // the first block, one below it, one above

    // An edit that removes the extremes shrinks it: the cached bound does not go stale.
    std::vector<projv::PendingVoxelOp> remove = {{false, {-20, 0, 1}, 0}, {false, {40, 33, 2}, 0}};
    REQUIRE(utils::queueVoxelRemove(scene, h, remove));
    utils::updateScene(scene);
    REQUIRE(utils::componentContentBounds(scene, h, low, high));
    CHECK(low == ivec3(3, 2, 5));
    CHECK(high == ivec3(7, 4, 9));

    // The addressable box is the grid's whole extent, which holds the content box.
    utils::ComponentSpace space = utils::componentSpace(scene, h);
    ivec3 boxLow, boxHigh;
    REQUIRE(utils::componentAddressableBox(scene, space, boxLow, boxHigh));
    CHECK(boxLow.x <= -20);
    CHECK(boxHigh.x >= 40);
    CHECK((boxHigh - boxLow + ivec3(1)) % 16 == ivec3(0));
}

TEST_CASE("a loose chunk is one block at the origin, addressable over its cube") {
    projv::Scene scene;
    ComponentHandle h = chunkComponent(scene, 64, 0.1f);
    add(scene, h, {{1, 1, 1}});
    std::vector<utils::ComponentBlock> blocks = utils::componentBlocks(scene, h);
    REQUIRE(blocks.size() == 1);
    CHECK(blocks[0].chunk == scene.components[h].chunkHandle);
    CHECK(blocks[0].origin == ivec3(0));
    ivec3 low, high;
    REQUIRE(utils::componentAddressableBox(scene, utils::componentSpace(scene, h), low, high));
    CHECK(low == ivec3(0));
    CHECK(high == ivec3(63));
}

TEST_CASE("a hidden component is not drawn or picked, and stays readable through edits") {
    projv::Scene scene;
    ComponentHandle folder = utils::addComponent(scene, projv::ComponentKind::Asset, "folder",
                                                 projv::INVALID_COMPONENT_HANDLE, 16, 1.0f);
    ComponentHandle chunk = utils::addComponent(scene, projv::ComponentKind::Chunk, "chunk", folder, 16, 1.0f);
    ComponentHandle grid = utils::addComponent(scene, projv::ComponentKind::Chunk, "grid", folder, 16, 1.0f);
    utils::setComponentPosition(scene, grid, vec3(100, 0, 0));
    add(scene, chunk, {{2, 2, 2}});
    add(scene, grid, {{2, 2, 2}, {30, 2, 2}});
    REQUIRE(scene.components[grid].kind == projv::ComponentKind::Grid);
    const ChunkHandle chunkHandle = scene.components[chunk].chunkHandle;
    auto listed = [&](ChunkHandle h) {
        return std::find(scene.looseChunks.begin(), scene.looseChunks.end(), h) != scene.looseChunks.end();
    };
    auto pickDown = [&](ComponentHandle h) {
        vec3 centre = utils::componentVoxelToWorld(utils::componentSpace(scene, h), {2, 2, 2});
        return utils::pickVoxel(scene, centre + vec3(0, 40, 0), vec3(0, -1, 0)).hit;
    };
    REQUIRE(pickDown(chunk));
    REQUIRE(pickDown(grid));

    CHECK(utils::setComponentRendered(scene, folder, false));
    CHECK_FALSE(utils::setComponentRendered(scene, folder, false));   // already hidden: nothing changed
    CHECK_FALSE(utils::isComponentRendered(scene, chunk));
    CHECK_FALSE(listed(chunkHandle));
    CHECK_FALSE(scene.grids[size_t(scene.components[grid].gridIndex)].rendered);
    CHECK_FALSE(pickDown(chunk));
    CHECK_FALSE(pickDown(grid));
    // Hidden, not gone: the voxels read as before.
    CHECK(utils::componentVoxel(scene, utils::componentSpace(scene, chunk), {2, 2, 2}));
    CHECK(utils::componentVoxel(scene, utils::componentSpace(scene, grid), {30, 2, 2}));

    // An edit that turns the hidden chunk into a grid keeps it hidden; so does a copy.
    add(scene, chunk, {{40, 2, 2}});
    REQUIRE(scene.components[chunk].kind == projv::ComponentKind::Grid);
    CHECK_FALSE(scene.grids[size_t(scene.components[chunk].gridIndex)].rendered);
    CHECK_FALSE(pickDown(chunk));
    ComponentHandle copy = utils::duplicateComponent(scene, grid);
    REQUIRE(copy != projv::INVALID_COMPONENT_HANDLE);
    CHECK_FALSE(utils::isComponentRendered(scene, copy));

    CHECK(utils::setComponentRendered(scene, folder, true));
    CHECK(pickDown(chunk));
    CHECK(pickDown(grid));
}

TEST_CASE("a world rotation under a scaled parent is the rotation, without the scale") {
    projv::Scene scene;
    namespace utils = projv::utils;
    const projv::ComponentHandle folder =
        utils::addComponent(scene, projv::ComponentKind::Asset, "folder", projv::INVALID_COMPONENT_HANDLE, 64, 1.0f);
    const projv::ComponentHandle child = utils::addComponent(scene, projv::ComponentKind::Asset, "child", folder, 64, 1.0f);
    const projv::core::quat parentTurn = glm::angleAxis(glm::radians(30.0f), projv::core::vec3(0.0f, 1.0f, 0.0f));
    const projv::core::quat childTurn = glm::angleAxis(glm::radians(90.0f), projv::core::vec3(1.0f, 0.0f, 0.0f));
    utils::setComponentTransform(scene, folder, projv::core::vec3(3.0f, 0.0f, 0.0f), parentTurn, 2.5f);
    utils::setComponentTransform(scene, child, projv::core::vec3(0.0f, 1.0f, 0.0f), childTurn, 0.5f);

    const projv::core::quat world = utils::getComponentWorldRotation(scene, child);
    const projv::core::quat expected = parentTurn * childTurn;
    CHECK(glm::length(world) == doctest::Approx(1.0f).epsilon(1e-5));
    CHECK(std::abs(glm::dot(world, expected)) == doctest::Approx(1.0f).epsilon(1e-5));   // q and -q: the same turn
    const projv::core::quat parent = utils::getComponentWorldRotation(scene, folder);
    CHECK(std::abs(glm::dot(parent, parentTurn)) == doctest::Approx(1.0f).epsilon(1e-5));
}
