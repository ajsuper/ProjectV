// The dense voxel window (utils/voxel_window.h): a box of a component read into flat arrays, across
// grid blocks, and written back as the difference.

#include "doctest/doctest.h"

#include <random>
#include <vector>

#include "utils/component_space.h"
#include "utils/editing.h"
#include "utils/scene_query.h"
#include "utils/voxel_window.h"

namespace {
    using projv::ComponentHandle;
    using projv::core::ivec3;
    namespace utils = projv::utils;

    constexpr uint32_t RED = 0x3FF00000u, BLUE = 0x000003FFu;

    ComponentHandle chunkComponent(projv::Scene& scene) {
        return utils::addComponent(scene, projv::ComponentKind::Chunk, "c", projv::INVALID_COMPONENT_HANDLE, 16, 1.0f);
    }
    void add(projv::Scene& scene, ComponentHandle h, const std::vector<ivec3>& voxels, uint32_t color = RED) {
        std::vector<projv::PendingVoxelOp> ops;
        for (ivec3 v : voxels) ops.push_back({true, v, color});
        REQUIRE(utils::queueVoxelAdd(scene, h, ops));
        utils::updateScene(scene);
    }
    // A grid component holding scattered voxels in two colours, across several blocks.
    ComponentHandle scattered(projv::Scene& scene, std::vector<ivec3>& red, std::vector<ivec3>& blue) {
        ComponentHandle h = chunkComponent(scene);
        std::mt19937 random(7);
        std::uniform_int_distribution<int> coord(-20, 35);
        for (int i = 0; i < 400; i++) (i % 3 ? red : blue).push_back({coord(random), coord(random), coord(random)});
        add(scene, h, red);
        add(scene, h, blue, BLUE);
        REQUIRE(scene.components[h].kind == projv::ComponentKind::Grid);
        return h;
    }
}

TEST_CASE("a window reads exactly what the component holds, across blocks") {
    projv::Scene scene;
    std::vector<ivec3> red, blue;
    ComponentHandle h = scattered(scene, red, blue);
    utils::ComponentSpace space = utils::componentSpace(scene, h);

    utils::VoxelWindow window;
    REQUIRE(utils::readVoxelWindow(scene, h, ivec3(-10), ivec3(25), 3, window) == utils::WindowStatus::Ok);
    CHECK(window.low == ivec3(-13));
    CHECK(window.high == ivec3(28));
    size_t mismatches = 0, solid = 0;
    for (int z = window.low.z; z <= window.high.z; z++)
        for (int y = window.low.y; y <= window.high.y; y++)
            for (int x = window.low.x; x <= window.high.x; x++) {
                uint8_t slot = 0;
                const bool held = utils::componentVoxel(scene, space, {x, y, z}, &slot);
                const bool read = window.solidAt({x, y, z});
                if (held != read || (held && slot != window.slotAt({x, y, z}))) mismatches++;
                solid += read;
            }
    CHECK(mismatches == 0);
    CHECK(solid > 50);
    CHECK_FALSE(window.solidAt({1000, 0, 0}));
    CHECK(window.solidAt({1000, 0, 0}, true));   // the caller picks what outside reads as
}

TEST_CASE("writing a window back changes only what the caller changed") {
    projv::Scene scene;
    ComponentHandle h = chunkComponent(scene);
    add(scene, h, {{1, 1, 1}, {2, 1, 1}, {3, 1, 1}});
    add(scene, h, {{4, 1, 1}}, BLUE);

    utils::VoxelWindow window;
    REQUIRE(utils::readVoxelWindow(scene, h, ivec3(0), ivec3(6), 1, window) == utils::WindowStatus::Ok);
    CHECK(utils::writeVoxelWindow(scene, window) == 0);   // nothing changed, nothing queued

    const uint8_t blueSlot = window.slotAt({4, 1, 1});
    const size_t paletteBefore = scene.components[h].materialPalette.size();
    window.set({2, 1, 1}, false);              // carve
    window.set({5, 1, 1}, true, blueSlot);     // grow, in an existing entry
    window.set({1, 1, 1}, true, blueSlot);     // recolour
    window.set({7, 1, 1}, true, blueSlot);     // in the margin
    CHECK(utils::writeVoxelWindow(scene, window, true) == 3);   // the margin's change is left
    utils::updateScene(scene);

    utils::ComponentSpace space = utils::componentSpace(scene, h);
    uint8_t slot = 0;
    CHECK_FALSE(utils::componentVoxel(scene, space, {2, 1, 1}));
    CHECK(utils::componentVoxel(scene, space, {5, 1, 1}, &slot));
    CHECK(slot == blueSlot);
    CHECK(utils::componentVoxel(scene, space, {1, 1, 1}, &slot));
    CHECK(slot == blueSlot);
    CHECK(utils::componentVoxel(scene, space, {3, 1, 1}));
    CHECK_FALSE(utils::componentVoxel(scene, space, {7, 1, 1}));
    CHECK(scene.components[h].materialPalette.size() == paletteBefore);   // no entry was added
}

TEST_CASE("a window writes across a grid's blocks, and refuses what it cannot read") {
    projv::Scene scene;
    std::vector<ivec3> red, blue;
    ComponentHandle h = scattered(scene, red, blue);
    utils::VoxelWindow window;
    REQUIRE(utils::readVoxelWindow(scene, h, ivec3(-20), ivec3(35), 0, window) == utils::WindowStatus::Ok);
    // Clear everything: one write empties every block it reaches.
    for (uint8_t& cell : window.solid) cell = 0;
    CHECK(utils::writeVoxelWindow(scene, window) > 0);
    utils::updateScene(scene);
    ivec3 low, high;
    CHECK_FALSE(utils::componentContentBounds(scene, h, low, high));

    CHECK(utils::readVoxelWindow(scene, h, ivec3(0), ivec3(-1), 0, window) == utils::WindowStatus::Invalid);
    CHECK(utils::readVoxelWindow(scene, h, ivec3(0), ivec3(1000), 0, window, 1u << 20) == utils::WindowStatus::TooLarge);
    ComponentHandle folder = utils::addComponent(scene, projv::ComponentKind::Asset, "f", projv::INVALID_COMPONENT_HANDLE, 16, 1.0f);
    CHECK(utils::readVoxelWindow(scene, folder, ivec3(0), ivec3(1), 0, window) == utils::WindowStatus::Invalid);
}
