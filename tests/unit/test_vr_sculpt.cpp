// The VR sculptor's model (examples/73-vr/sculpt.h): strokes, undo, the menu's layout, the starting island
// (terrain.h) -- and its
// edits through the engine's edit queue, on a sculpture that grows past its first chunk both ways.
#include <doctest/doctest.h>

#include <cmath>
#include <set>
#include <tuple>

#include "sculpt.h"
#include "terrain.h"
#include "utils/editing.h"
#include "utils/scene_query.h"

using sculpt::Change;
using sculpt::ivec3;
using sculpt::vec2;
using sculpt::vec3;

TEST_CASE("vr sculpt: a stamp fills the voxels whose centres are within the radius, once") {
    sculpt::Sculpture s;
    const uint32_t red = sculpt::paletteColour(4);
    const std::vector<Change> first = s.stamp(vec3(0.0f), 2.0f, red);
    // Centres at +-0.5 and +-1.5 per axis: the ones within 2 of the origin.
    size_t expected = 0;
    for (int z = -2; z < 2; ++z)
        for (int y = -2; y < 2; ++y)
            for (int x = -2; x < 2; ++x)
                if (glm::length(vec3(x, y, z) + 0.5f) <= 2.0f) ++expected;
    CHECK(first.size() == expected);
    CHECK(s.size() == expected);
    for (const Change& c : first) CHECK((c.before == 0 && c.after == red));
    CHECK(s.stamp(vec3(0.0f), 2.0f, red).empty());   // nothing changes the second time

    const uint32_t blue = sculpt::paletteColour(10);
    const std::vector<Change> repaint = s.stamp(vec3(0.0f), 1.0f, blue);   // the middle eight, recoloured
    CHECK(repaint.size() == 8);
    CHECK(s.size() == expected);
    CHECK(s.at(ivec3(0)) == blue);
}

TEST_CASE("vr sculpt: a fast stroke leaves a line, not dots") {
    sculpt::Sculpture s;
    s.stamp(vec3(0.0f), 1.5f, sculpt::paletteColour(0));
    s.segment(vec3(0.0f), vec3(40.0f, 0.0f, 0.0f), 1.5f, sculpt::paletteColour(0));
    for (int x = 0; x < 40; ++x) CHECK(s.at(ivec3(x, 0, 0)) != 0);
}

TEST_CASE("vr sculpt: a stroke that visits only the brush's leading edge fills what every whole sphere would") {
    // A wobbling path, a radius not a whole number: the skipped voxels must be exactly the ones already set.
    std::vector<vec3> path;
    for (int i = 0; i < 40; ++i) path.push_back(vec3(float(i) * 1.7f, 4.0f * std::sin(float(i) * 0.4f), float(i % 7) * 0.9f));
    const float radius = 6.3f;
    const uint32_t colour = sculpt::paletteColour(2);
    sculpt::Sculpture fast, whole;
    fast.stamp(path[0], radius, colour);
    whole.stamp(path[0], radius, colour);
    for (size_t i = 1; i < path.size(); ++i) {
        fast.segment(path[i - 1], path[i], radius, colour);
        // The same spheres, each stamped whole.
        const float spacing = radius / 3.0f;
        const int steps = std::max(int(std::ceil(glm::length(path[i] - path[i - 1]) / spacing)), 1);
        for (int k = 1; k <= steps; ++k) whole.stamp(glm::mix(path[i - 1], path[i], float(k) / float(steps)), radius, colour);
    }
    CHECK(fast.size() == whole.size());
    CHECK(fast.voxels() == whole.voxels());
    CHECK(fast.segment(path.back(), path.back(), radius, colour).empty());   // a still hand visits nothing new
}

TEST_CASE("vr sculpt: the eraser removes, and undo puts each stroke back as it was") {
    sculpt::Sculpture s;
    const uint32_t red = sculpt::paletteColour(4), green = sculpt::paletteColour(7);
    s.beginStroke();
    s.stamp(vec3(0.0f), 4.0f, red);
    s.endStroke();
    const auto afterRed = s.voxels();

    s.beginStroke();
    s.segment(vec3(-2.0f, 0.0f, 0.0f), vec3(2.0f, 0.0f, 0.0f), 2.0f, green);   // a voxel touched twice in one stroke
    s.stamp(vec3(0.0f), 2.0f, green);
    s.endStroke();

    s.beginStroke();
    const std::vector<Change> erased = s.stamp(vec3(3.0f, 0.0f, 0.0f), 3.0f, 0);
    s.endStroke();
    CHECK(!erased.empty());
    for (const Change& c : erased) CHECK(c.after == 0);
    CHECK(s.undoSteps() == 3);

    s.undo();   // the erase
    s.undo();   // the green
    CHECK(s.voxels() == afterRed);
    s.undo();
    CHECK(s.size() == 0);
    CHECK(s.undo().empty());   // nothing left to undo
}

TEST_CASE("vr sculpt: clear is one undo step, and an empty stroke is none") {
    sculpt::Sculpture s;
    s.beginStroke();
    s.stamp(vec3(5.0f), 3.0f, sculpt::paletteColour(1));
    s.endStroke();
    const size_t n = s.size();
    s.beginStroke();
    s.endStroke();
    CHECK(s.undoSteps() == 1);
    CHECK(s.clear().size() == n);
    CHECK(s.size() == 0);
    s.undo();
    CHECK(s.size() == n);
}

TEST_CASE("vr sculpt: undo keeps 32 strokes") {
    sculpt::Sculpture s;
    for (int i = 0; i < 40; ++i) {
        s.beginStroke();
        s.stamp(vec3(float(i * 4), 0.0f, 0.0f), 1.0f, sculpt::paletteColour(i % 16));
        s.endStroke();
    }
    CHECK(s.undoSteps() == sculpt::UNDO_DEPTH);
}

TEST_CASE("vr sculpt: the menu's buttons fit the panel and do not overlap, and each is hit at its middle") {
    const auto& buttons = sculpt::menuButtons();
    CHECK(buttons.size() == 16 + 4 + 4 + 2);
    std::set<std::tuple<int, int>> taken;
    for (size_t i = 0; i < buttons.size(); ++i) {
        const sculpt::Button& b = buttons[i];
        CHECK(b.lo.x >= 1);
        CHECK(b.lo.y >= sculpt::PLATE_BOTTOM + 1);
        CHECK(b.hi.x <= sculpt::PANEL - 2);
        CHECK(b.hi.y <= sculpt::PANEL - 2);
        // With the frame's ring round it, still apart from every other.
        for (int y = b.lo.y - 1; y <= b.hi.y + 1; ++y)
            for (int x = b.lo.x - 1; x <= b.hi.x + 1; ++x) CHECK(taken.insert({x, y}).second);
        CHECK(sculpt::menuHit((vec2(b.lo) + vec2(b.hi) + 1.0f) * 0.5f) == int(i));
    }
    CHECK(sculpt::menuHit(vec2(0.5f, 0.5f)) == -1);
}

TEST_CASE("vr sculpt: the menu redraws only what a new choice changes") {
    sculpt::MenuState a, b;
    b.colour = 5;
    const auto changes = sculpt::diff(sculpt::menuVoxels(a), sculpt::menuVoxels(b));
    CHECK(!changes.empty());
    CHECK(changes.size() < 200);   // two frames and the brush column's dots, not the panel
    CHECK(sculpt::diff(sculpt::menuVoxels(b), sculpt::menuVoxels(b)).empty());
}

TEST_CASE("vr sculpt: strokes through the engine's edit queue, growing the sculpture past its chunk both ways") {
    projv::Scene scene;
    const projv::ComponentHandle h =
        projv::utils::addComponent(scene, projv::ComponentKind::Chunk, "sculpture", projv::INVALID_COMPONENT_HANDLE, 16, 0.025f);
    REQUIRE(h != projv::INVALID_COMPONENT_HANDLE);

    sculpt::Sculpture s;
    auto apply = [&](const std::vector<Change>& changes) {
        std::vector<projv::PendingVoxelOp> removes;
        const std::vector<projv::PendingVoxelOp> adds = sculpt::toOps(changes, &removes);
        if (!adds.empty()) projv::utils::queueVoxelAdd(scene, h, adds);
        if (!removes.empty()) projv::utils::queueVoxelRemove(scene, h, removes);
        projv::utils::updateScene(scene);
    };
    apply(s.segment(vec3(-30.0f, 5.0f, -20.0f), vec3(30.0f, 5.0f, 20.0f), 4.0f, sculpt::paletteColour(4)));
    CHECK(projv::utils::getComponentVoxelCount(scene, h) == s.size());
    apply(s.stamp(vec3(0.0f, 5.0f, 0.0f), 6.0f, 0));
    CHECK(projv::utils::getComponentVoxelCount(scene, h) == s.size());
    apply(s.clear());
    CHECK(projv::utils::getComponentVoxelCount(scene, h) == 0);
    apply(s.undo());
    CHECK(projv::utils::getComponentVoxelCount(scene, h) == s.size());
    CHECK(s.size() > 0);
}

TEST_CASE("vr sculpt: the island is the same every time, solid through, with a small palette") {
    const sculpt::IslandShape shape;
    const auto island = sculpt::islandVoxels(shape);
    CHECK(island == sculpt::islandVoxels(shape));
    CHECK(island.size() > 500000);
    CHECK(island.size() < 4000000);   // what a sculpture can hold and the edit queue take at start

    std::set<uint32_t> colours;
    size_t empty = 0, outside = 0;
    for (const auto& [v, colour] : island) {
        empty += colour == 0u;
        colours.insert(colour);
        outside += std::abs(v.x) > shape.radius || std::abs(v.z) > shape.radius;
    }
    CHECK(empty == 0);
    CHECK(outside == 0);
    CHECK(colours.size() <= 16);   // a component's palette holds 255; the menu's 16 share it

    // Solid: under the centre column's top, every voxel down to its underside is filled.
    int topY = -1000, bottomY = 1000;
    for (int y = -200; y <= 200; ++y)
        if (island.count(ivec3(0, y, 0))) topY = std::max(topY, y), bottomY = std::min(bottomY, y);
    REQUIRE(topY > bottomY);
    for (int y = bottomY; y <= topY; ++y) CHECK(island.count(ivec3(0, y, 0)) == 1);
    CHECK(topY - bottomY > shape.depth / 2);
    const sculpt::IslandColours named;
    bool water = false;
    for (const auto& [v, colour] : island) water = water || colour == named.water;
    CHECK(water);   // the pond
}

TEST_CASE("vr sculpt: a loaded piece is no undo step, but Clear takes it and undo puts it back") {
    sculpt::Sculpture s;
    std::unordered_map<ivec3, uint32_t, sculpt::VoxelHash> piece;
    for (int x = 0; x < 10; ++x) piece[ivec3(x, 0, 0)] = sculpt::paletteColour(3);
    CHECK(s.load(piece).size() == 10);
    CHECK(s.undoSteps() == 0);
    CHECK(s.undo().empty());
    CHECK(s.size() == 10);
    CHECK(s.load(piece).empty());   // nothing changes the second time
    s.clear();
    CHECK(s.size() == 0);
    s.undo();
    CHECK(s.voxels() == piece);
}
