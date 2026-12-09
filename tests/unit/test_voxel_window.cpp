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

namespace {
    // A window with nothing read: a box of empty cells to draw into, as a pass sees one.
    utils::VoxelWindow blankWindow(ivec3 low, ivec3 high) {
        utils::VoxelWindow window;
        window.coreLow = window.low = low;
        window.coreHigh = window.high = high;
        window.size = high - low + ivec3(1);
        const size_t cells = size_t(window.size.x) * size_t(window.size.y) * size_t(window.size.z);
        window.solid.assign(cells, 0);
        window.slot.assign(cells, 0);
        window.readSolid = window.solid;
        window.readSlot = window.slot;
        return window;
    }
    size_t solidCount(const utils::VoxelWindow& window) {
        size_t n = 0;
        for (uint8_t cell : window.solid) n += cell;
        return n;
    }
}

TEST_CASE("dilate grows one layer and erode peels one, whatever the loop order") {
    utils::VoxelWindow window = blankWindow(ivec3(-5), ivec3(5));
    window.set({0, 0, 0}, true, 3);
    CHECK(utils::dilateVoxels(window, window.low, window.high) == 6);   // a plus, not a run across the box
    CHECK(solidCount(window) == 7);
    CHECK(window.slotAt({1, 0, 0}) == 3);                               // grown in its neighbour's slot
    CHECK(utils::dilateVoxels(window, window.low, window.high) == 18);  // the next layer: 25 in all
    CHECK(solidCount(window) == 25);

    utils::VoxelWindow cube = blankWindow(ivec3(0), ivec3(8));
    for (int z = 2; z <= 6; z++)
        for (int y = 2; y <= 6; y++)
            for (int x = 2; x <= 6; x++) cube.set({x, y, z}, true, 1);
    CHECK(utils::erodeVoxels(cube, cube.low, cube.high) == 125 - 27);
    CHECK(solidCount(cube) == 27);

    // A filter limits what may change: only the +x half grows.
    utils::VoxelWindow half = blankWindow(ivec3(-5), ivec3(5));
    half.set({0, 0, 0}, true, 1);
    CHECK(utils::dilateVoxels(half, half.low, half.high, [](ivec3 c) { return c.x > 0; }) == 1);
}

TEST_CASE("smoothing removes a spike, fills a dent, leaves a flat face, and is order independent") {
    // A slab, top at y = 0, with a one-voxel spike on it and a one-voxel dent in it.
    utils::VoxelWindow window = blankWindow(ivec3(-6, -4, -6), ivec3(6, 4, 6));
    for (int z = -6; z <= 6; z++)
        for (int x = -6; x <= 6; x++)
            for (int y = -4; y <= 0; y++) window.set({x, y, z}, true, x < 0 ? 1 : 2);
    window.set({-3, 1, 0}, true, 1);   // spike
    window.set({3, 0, 0}, false);      // dent
    utils::smoothVoxels(window, ivec3(-5, -3, -5), ivec3(5, 3, 5));
    CHECK_FALSE(window.solidAt({-3, 1, 0}));
    CHECK(window.solidAt({3, 0, 0}));
    CHECK(window.slotAt({3, 0, 0}) == 2);   // filled as the wall around it
    CHECK(utils::smoothVoxels(window, ivec3(-5, -3, -5), ivec3(5, 3, 5)) == 0);   // a flat face: nothing

    // Noise smoothed, and the same noise mirrored in x smoothed: mirror images of each other. A pass
    // that decided against a half-updated window would sweep its bias into the result.
    std::mt19937 random(11);
    utils::VoxelWindow noise = blankWindow(ivec3(-8), ivec3(8)), mirrored = blankWindow(ivec3(-8), ivec3(8));
    for (int z = -8; z <= 8; z++)
        for (int y = -8; y <= 8; y++)
            for (int x = -8; x <= 8; x++)
                if (random() % 2) {
                    noise.set({x, y, z}, true, 1);
                    mirrored.set({-x, y, z}, true, 1);
                }
    utils::smoothVoxels(noise, ivec3(-7), ivec3(7));
    utils::smoothVoxels(mirrored, ivec3(-7), ivec3(7));
    size_t differences = 0;
    for (int z = -8; z <= 8; z++)
        for (int y = -8; y <= 8; y++)
            for (int x = -8; x <= 8; x++) differences += noise.solidAt({x, y, z}) != mirrored.solidAt({-x, y, z});
    CHECK(differences == 0);
}

TEST_CASE("a pass run in a window over a component is written back as one edit") {
    projv::Scene scene;
    ComponentHandle h = chunkComponent(scene);
    std::vector<ivec3> slab;
    for (int z = 0; z < 16; z++)
        for (int x = 0; x < 16; x++)
            for (int y = 0; y < 4; y++) slab.push_back({x, y, z});
    add(scene, h, slab);
    utils::VoxelWindow window;
    REQUIRE(utils::readVoxelWindow(scene, h, ivec3(4, 0, 4), ivec3(11, 8, 11), 1, window) == utils::WindowStatus::Ok);
    CHECK(utils::dilateVoxels(window, window.coreLow, window.coreHigh) == 64);   // one layer on top
    CHECK(utils::writeVoxelWindow(scene, window, true) == 64);
    utils::updateScene(scene);
    CHECK(utils::componentVoxel(scene, utils::componentSpace(scene, h), {8, 4, 8}));
    CHECK_FALSE(utils::componentVoxel(scene, utils::componentSpace(scene, h), {2, 4, 2}));   // outside the core
}
