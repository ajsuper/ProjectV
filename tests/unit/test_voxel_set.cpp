// Voxel sets (utils/voxel_set.h): resampling components onto a lattice, set booleans, and writing a set
// into a component with its palette merged.

#include "doctest/doctest.h"

#include <cmath>
#include <map>
#include <random>
#include <set>
#include <tuple>
#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "utils/component_space.h"
#include "utils/editing.h"
#include "utils/material.h"
#include "utils/scene_query.h"
#include "utils/voxel_set.h"

namespace {
    using projv::ComponentHandle;
    using projv::core::ivec3;
    using projv::core::quat;
    using projv::core::vec3;
    namespace utils = projv::utils;

    constexpr uint32_t RED = 0x3FF00000u, GREEN = 0x000FFC00u;

    ComponentHandle chunk(projv::Scene& scene, uint32_t resolution = 16, float voxel = 1.0f,
                          ComponentHandle parent = projv::INVALID_COMPONENT_HANDLE) {
        return utils::addComponent(scene, projv::ComponentKind::Chunk, "c", parent, resolution, voxel);
    }
    void add(projv::Scene& scene, ComponentHandle h, const std::vector<ivec3>& voxels, uint32_t color = RED) {
        std::vector<projv::PendingVoxelOp> ops;
        for (ivec3 v : voxels) ops.push_back({true, v, color});
        REQUIRE(utils::queueVoxelAdd(scene, h, ops));
        utils::updateScene(scene);
    }
    std::vector<ivec3> box(ivec3 low, ivec3 high) {
        std::vector<ivec3> out;
        for (int z = low.z; z <= high.z; z++)
            for (int y = low.y; y <= high.y; y++)
                for (int x = low.x; x <= high.x; x++) out.push_back({x, y, z});
        return out;
    }
    // Every solid voxel's centre in the world, rounded to a millimetre: where a component's voxels are.
    std::set<std::tuple<int, int, int>> worldCentres(const projv::Scene& scene, ComponentHandle h) {
        std::set<std::tuple<int, int, int>> out;
        utils::ComponentSpace space = utils::componentSpace(scene, h);
        for (const auto& v : utils::componentVoxels(scene, h)) {
            vec3 w = utils::componentVoxelToWorld(space, v.position) * 1000.0f;
            out.insert({int(std::lround(w.x)), int(std::lround(w.y)), int(std::lround(w.z))});
        }
        return out;
    }
}

TEST_CASE("set booleans: union takes the added material, subtract and intersect keep their own") {
    utils::VoxelSet a, b;
    projv::Material red, green;
    red.packedColor = RED;
    green.packedColor = GREEN;
    const uint16_t ar = a.internMaterial(red), bg = b.internMaterial(green);
    for (ivec3 c : box({0, 0, 0}, {2, 0, 0})) a.set(c, ar);
    for (ivec3 c : box({2, 0, 0}, {4, 0, 0})) b.set(c, bg);

    utils::VoxelSet u = a;
    utils::combineVoxelSets(u, b, utils::SetOp::Union);
    CHECK(u.size() == 5);
    CHECK(u.palette[size_t(u.find({2, 0, 0}))].packedColor == GREEN);
    CHECK(u.palette[size_t(u.find({0, 0, 0}))].packedColor == RED);

    utils::VoxelSet s = a;
    utils::combineVoxelSets(s, b, utils::SetOp::Subtract);
    CHECK(s.size() == 2);
    CHECK_FALSE(s.contains({2, 0, 0}));

    utils::VoxelSet i = a;
    utils::combineVoxelSets(i, b, utils::SetOp::Intersect);
    REQUIRE(i.size() == 1);
    CHECK(i.palette[size_t(i.find({2, 0, 0}))].packedColor == RED);
}

TEST_CASE("a voxel set agrees with a map through churn: tombstones revived, rehashes, negative cells") {
    utils::VoxelSet set;
    std::map<std::tuple<int, int, int>, uint16_t> truth;
    std::mt19937 random(7);
    std::uniform_int_distribution<int> axis(-40, 40), what(0, 9);
    for (int step = 0; step < 200000; step++) {
        const ivec3 c(axis(random), axis(random), axis(random) * 1000);   // far apart on z: the key's range
        const auto k = std::make_tuple(c.x, c.y, c.z);
        if (what(random) < 6) {
            const uint16_t m = uint16_t(step % 5);
            set.set(c, m);
            truth[k] = m;
        } else {
            set.erase(c);
            truth.erase(k);
        }
    }
    REQUIRE(set.size() == truth.size());
    size_t agreed = 0;
    set.forEach([&](ivec3 c, uint16_t m) {
        auto it = truth.find(std::make_tuple(c.x, c.y, c.z));
        agreed += it != truth.end() && it->second == m;
    });
    CHECK(agreed == truth.size());
    for (const auto& [k, m] : truth) CHECK(set.find(ivec3(std::get<0>(k), std::get<1>(k), std::get<2>(k))) == int(m));
}

TEST_CASE("intersect gives one answer whichever side is smaller") {
    projv::Material red, green;
    red.packedColor = RED;
    green.packedColor = GREEN;
    utils::VoxelSet big, small;
    const uint16_t r = big.internMaterial(red), g = small.internMaterial(green);
    for (ivec3 c : box({0, 0, 0}, {9, 9, 9})) big.set(c, r);
    for (ivec3 c : box({8, 8, 8}, {11, 11, 11})) small.set(c, g);
    utils::VoxelSet a = big, b = small;
    utils::combineVoxelSets(a, small, utils::SetOp::Intersect);   // scans `small`
    utils::combineVoxelSets(b, big, utils::SetOp::Intersect);     // scans `b`
    CHECK(a.size() == 8);
    CHECK(b.size() == 8);
    a.forEach([&](ivec3 c, uint16_t m) {
        CHECK(a.palette[m].packedColor == RED);
        CHECK(b.contains(c));
    });
    b.forEach([&](ivec3, uint16_t m) { CHECK(b.palette[m].packedColor == GREEN); });
}

TEST_CASE("resampling is a pull: every lattice cell whose centre is in a source voxel, and no other") {
    projv::Scene scene;
    ComponentHandle source = chunk(scene, 16, 0.5f);
    utils::setComponentTransform(scene, source, vec3(1.3f, -0.4f, 2.1f),
                                 glm::angleAxis(0.6f, glm::normalize(vec3(1, 2, 0.5f))), 1.0f);
    // A one-voxel wall and a block: the wall is what a push would perforate.
    std::vector<ivec3> voxels = box({0, 0, 7}, {15, 15, 7});
    for (ivec3 c : box({2, 2, 2}, {5, 6, 4})) voxels.push_back(c);
    add(scene, source, voxels);

    utils::ComponentSpace lattice = utils::latticeSpace(vec3(0.1f, 0.2f, -0.3f), quat(1, 0, 0, 0), 0.4f);
    utils::VoxelSet set;
    utils::ResampleReport report = utils::resampleIntoLattice(scene, source, lattice, set);
    REQUIRE(report.ok);
    REQUIRE(set.size() > 0);

    // Brute force over a box around the result: the definition, cell by cell.
    utils::ComponentSpace space = utils::componentSpace(scene, source);
    ivec3 low, high;
    REQUIRE(set.bounds(low, high));
    size_t wrong = 0;
    for (ivec3 c : box(low - ivec3(2), high + ivec3(2))) {
        const bool expected = utils::componentVoxel(scene, space,
                                                    utils::worldToComponentVoxel(space, utils::componentVoxelToWorld(lattice, c)));
        wrong += expected != set.contains(c);
    }
    CHECK(wrong == 0);

    // The wall stays closed: every lattice column through it along the wall's normal meets it.
    vec3 normal = glm::mat3_cast(space.rotation) * vec3(0, 0, 1);
    size_t open = 0, tried = 0;
    for (int v = 3; v <= 12; v++)
        for (int u = 3; u <= 12; u++) {
            vec3 onWall = utils::componentVoxelToWorld(space, {u, v, 7});
            bool met = false;
            for (float t = -2.0f; t <= 2.0f && !met; t += 0.05f)
                met = set.contains(utils::worldToComponentVoxel(lattice, onWall + normal * t));
            open += !met;
            tried++;
        }
    CHECK(tried == 100);
    CHECK(open == 0);
}

TEST_CASE("a quarter turn resamples exactly, and a walk past its budget says which component") {
    projv::Scene scene;
    ComponentHandle source = chunk(scene, 16, 1.0f);
    utils::setComponentTransform(scene, source, vec3(4, 0, 0), glm::angleAxis(glm::radians(90.0f), vec3(0, 1, 0)), 1.0f);
    std::vector<ivec3> voxels = box({0, 0, 0}, {6, 2, 3});
    add(scene, source, voxels);
    utils::VoxelSet set;
    REQUIRE(utils::resampleIntoLattice(scene, source, utils::latticeSpace(vec3(0), quat(1, 0, 0, 0), 1.0f), set).ok);
    CHECK(set.size() == voxels.size());
    ivec3 low, high;
    REQUIRE(set.bounds(low, high));
    CHECK(high - low + ivec3(1) == ivec3(4, 3, 7));   // x and z swapped

    utils::VoxelSet partial;
    utils::ResampleReport over = utils::resampleIntoLattice(scene, source, utils::latticeSpace(vec3(0), quat(1, 0, 0, 0), 0.1f),
                                                            partial, 1000);
    CHECK(over.overBudget);
    CHECK(over.overBudgetComponent == source);
}

TEST_CASE("merging a component into another carries whole materials, and its voxels stay put") {
    projv::Scene scene;
    ComponentHandle target = chunk(scene, 64, 0.25f), source = chunk(scene, 16, 0.25f);
    utils::setComponentPosition(scene, source, vec3(2.0f, 0.5f, 1.0f));   // whole voxels off the target's lattice
    add(scene, target, box({0, 0, 0}, {3, 0, 3}));
    add(scene, source, box({0, 0, 0}, {1, 1, 1}), GREEN);
    // A glowing entry: emission is part of what is carried, not only the colour.
    const uint8_t glowSlot = scene.components[source].materialPalette.size() > 1 ? 1 : 0;
    REQUIRE(utils::setMaterialProperties(scene, source, glowSlot, 0x3FFFFFFFu, 0x10203040u, 0x55000000u));
    REQUIRE(utils::setMaterialPhysics(scene, source, glowSlot, "stone"));

    auto expected = worldCentres(scene, target);
    for (auto c : worldCentres(scene, source)) expected.insert(c);

    utils::WriteReport report = utils::mergeComponentInto(scene, source, target);
    REQUIRE(report.status == utils::WriteReport::Status::Ok);
    CHECK(report.added == 8);
    CHECK(report.paletteAdded == 1);
    utils::updateScene(scene);
    CHECK(worldCentres(scene, target) == expected);

    const projv::Material& carried = scene.components[target].materialPalette.back();
    CHECK(carried.packedColor == GREEN);
    CHECK(carried.packedSurface == 0x10203040u);
    CHECK(carried.packedExtra == 0x55000000u);
    CHECK(carried.physics == "stone");

    // Merging again adds nothing new to the palette: the entry is recognised.
    CHECK(utils::mergeComponentInto(scene, source, target).paletteAdded == 0);
}

TEST_CASE("a union that would overflow the palette is refused whole, by name and count") {
    projv::Scene scene;
    ComponentHandle target = chunk(scene), source = chunk(scene);
    scene.components[target].name = "wall";
    while (scene.components[target].materialPalette.size() < projv::MAX_PALETTE_ENTRIES - 2)
        REQUIRE(utils::addMaterial(scene, target, "", uint32_t(scene.components[target].materialPalette.size()) * 7u) !=
                projv::INVALID_MATERIAL);
    for (int i = 0; i < 5; i++) add(scene, source, {{i, 0, 0}}, 0x20000000u + uint32_t(i) * 1031u);
    const size_t paletteBefore = scene.components[target].materialPalette.size();

    utils::WriteReport report = utils::mergeComponentInto(scene, source, target);
    CHECK(report.status == utils::WriteReport::Status::PaletteFull);
    CHECK(report.paletteOver == 3);   // 253 + 5 = 258, three past 255
    CHECK(report.message.find("\"wall\"") != std::string::npos);
    CHECK(scene.components[target].materialPalette.size() == paletteBefore);
    CHECK(scene.components[target].editQueue.ops.empty());
}

TEST_CASE("subtract and intersect carve a component, and a recorded write can be undone exactly") {
    projv::Scene scene;
    ComponentHandle target = chunk(scene), cutter = chunk(scene);
    add(scene, target, box({0, 0, 0}, {7, 7, 7}));
    add(scene, cutter, box({4, 4, 4}, {9, 9, 9}));
    const auto original = utils::componentVoxels(scene, target);

    utils::WriteSettings record;
    record.recordPrevious = true;
    utils::WriteReport carved = utils::mergeComponentInto(scene, cutter, target, utils::SetOp::Subtract, record);
    REQUIRE(carved.status == utils::WriteReport::Status::Ok);
    CHECK(carved.removed == 64);
    utils::updateScene(scene);
    CHECK(utils::getComponentVoxelCount(scene, target) == 512 - 64);

    // Undo from the report: put back what each cell held.
    std::vector<projv::PendingVoxelOp> back;
    for (size_t i = 0; i < carved.wereSolid.size(); i++) {
        projv::PendingVoxelOp op{true, carved.wereSolid[i], 0u};
        op.slot = carved.wereSlots[i];
        back.push_back(op);
    }
    utils::queueVoxelAdd(scene, target, back);
    utils::updateScene(scene);
    const auto restored = utils::componentVoxels(scene, target);
    REQUIRE(restored.size() == original.size());
    for (size_t i = 0; i < original.size(); i++) {
        CHECK(restored[i].position == original[i].position);
        CHECK(restored[i].slot == original[i].slot);
    }

    utils::WriteReport kept = utils::mergeComponentInto(scene, cutter, target, utils::SetOp::Intersect);
    REQUIRE(kept.status == utils::WriteReport::Status::Ok);
    utils::updateScene(scene);
    CHECK(utils::getComponentVoxelCount(scene, target) == 64);
}

TEST_CASE("a set becomes a component of its own where the lattice put it, under a scaled parent") {
    projv::Scene scene;
    ComponentHandle source = chunk(scene, 16, 0.5f);
    utils::setComponentTransform(scene, source, vec3(3, 1, -2), glm::angleAxis(glm::radians(90.0f), vec3(0, 0, 1)), 1.0f);
    add(scene, source, box({1, 2, 3}, {6, 4, 5}));
    add(scene, source, {{9, 9, 9}}, GREEN);
    ComponentHandle folder = utils::addComponent(scene, projv::ComponentKind::Asset, "folder",
                                                 projv::INVALID_COMPONENT_HANDLE, 16, 1.0f);
    utils::setComponentTransform(scene, folder, vec3(-5, 2, 0), glm::angleAxis(0.3f, vec3(0, 1, 0)), 2.0f);

    // On the source's own lattice: the new component must land voxel for voxel on it.
    utils::ComponentSpace lattice = utils::componentSpace(scene, source);
    utils::VoxelSet set;
    REQUIRE(utils::resampleIntoLattice(scene, source, lattice, set).ok);
    utils::WriteReport made = utils::createComponentFromVoxelSet(scene, set, lattice, folder, "baked");
    REQUIRE(made.status == utils::WriteReport::Status::Ok);
    utils::updateScene(scene);
    CHECK(scene.components[made.component].parent == folder);
    CHECK(worldCentres(scene, made.component) == worldCentres(scene, source));
}
