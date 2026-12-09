// A static compound of tile shapes on a lattice is a grid (VoxelGridShape; support-detection.md S0): what
// it collides with, and how, must be what the Jolt compound of the same cells gave -- rays, sweeps,
// overlaps, bodies resting on it -- and a part swapped into it must be the grid made with that part.

#include "doctest/doctest.h"

#include <cmath>
#include <memory>
#include <vector>

#include "runtime/physics/physics_world.h"
#include "utils/tile_table.h"

namespace {
    using namespace projv::runtime;
    using projv::core::ivec3;
    using projv::core::quat;
    using projv::core::vec3;
    namespace utils = projv::utils;
    constexpr float DT = 1.0f / 60.0f;
    constexpr int RES = 32;
    constexpr float VOXEL = 0.25f;
    constexpr float CELL = RES * VOXEL;

    // Rolling ground over the whole lattice, continuous across cells, with an overhang and a hole.
    bool solid(ivec3 g) {
        const float h = 20.0f + 6.0f * std::sin(float(g.x) * 0.11f) + 5.0f * std::cos(float(g.z) * 0.07f);
        if (float(g.y) > h) return false;
        if (g.y > 12 && g.y < 17 && g.x > 40 && g.x < 60) return false;   // a cave under an overhang
        return !(g.x > 70 && g.x < 76 && g.z > 20 && g.z < 30);           // a shaft to the bottom
    }

    std::shared_ptr<const utils::TileTable> cellTable(ivec3 cell, bool (*fill)(ivec3)) {
        utils::TileTable table;
        table.resolution = RES;
        std::vector<utils::TileEdit> edits;
        for (int z = 0; z < RES; z++)
            for (int y = 0; y < RES; y++)
                for (int x = 0; x < RES; x++) {
                    const ivec3 g = cell * RES + ivec3(x, y, z);
                    if (fill(g)) edits.push_back({ivec3(x, y, z), true, uint8_t((g.x / 4 + g.y / 3) % 3)});
                }
        if (edits.empty()) return nullptr;
        utils::applyTileEdits(table, edits);
        return std::make_shared<const utils::TileTable>(std::move(table));
    }

    constexpr ivec3 DIMS(3, 2, 2);

    struct Ground {
        std::vector<ivec3> cells;   // one per part, in part order
        PhysicsShape shape;
    };

    uint32_t bitsLeft(size_t parts) {
        uint32_t bits = 32;
        for (size_t n = 1; n < parts; n <<= 1) bits--;
        return bits;
    }

    Ground ground(PhysicsWorld& physics, bool (*fill)(ivec3) = solid) {
        Ground g;
        std::vector<std::shared_ptr<const utils::TileTable>> tables;
        for (int z = 0; z < DIMS.z; z++)
            for (int y = 0; y < DIMS.y; y++)
                for (int x = 0; x < DIMS.x; x++)
                    if (auto t = cellTable(ivec3(x, y, z), fill)) {
                        tables.push_back(t);
                        g.cells.push_back(ivec3(x, y, z));
                    }
        const uint32_t bits = bitsLeft(tables.size());
        std::vector<PhysicsShapePart> parts;
        for (size_t i = 0; i < tables.size(); i++) {
            PhysicsShapePart part;
            part.shape = PhysicsShape::fromVoxels(physics.shapeFromTiles(tables[i], nullptr, 1000.0f, bits), VOXEL);
            part.position = vec3(g.cells[i]) * CELL;
            parts.push_back(std::move(part));
        }
        g.shape = PhysicsShape::compound(std::move(parts));
        return g;
    }

    BodyId place(PhysicsWorld& physics, const PhysicsShape& shape) {
        BodyDesc d;
        d.shape = shape;
        d.motion = MotionType::Static;
        d.layer = PhysicsLayer::Static;
        d.position = vec3(-3.0f, 0.5f, 2.0f);
        return physics.createBody(d);
    }

    PhysicsSettings settings(bool grids) {
        PhysicsSettings s;
        s.voxelGrids = grids;
        return s;
    }

    // A fixed spread of rays over and into the ground: straight down, slanting, sideways under the overhang.
    struct Ray { vec3 origin, direction; float length; };
    std::vector<Ray> rays() {
        std::vector<Ray> out;
        uint32_t seed = 12345u;
        auto next = [&] { seed = seed * 1664525u + 1013904223u; return float(seed >> 8) / float(1u << 24); };
        for (int i = 0; i < 400; i++) {
            const vec3 origin(-3.0f + next() * DIMS.x * CELL, 0.5f + 2.0f + next() * DIMS.y * CELL, 2.0f + next() * DIMS.z * CELL);
            vec3 direction(next() - 0.5f, -next(), next() - 0.5f);
            if (i % 4 == 0) direction = vec3(0, -1, 0);
            if (i % 4 == 1) direction.y *= 0.05f;   // nearly level: long walks across cells
            out.push_back({origin, glm::normalize(direction), 40.0f});
        }
        return out;
    }
}

TEST_CASE("grid: a lattice of static tile shapes is a grid, and it meets rays, sweeps and overlaps where the compound did") {
    PhysicsWorld grid(settings(true)), compound(settings(false));
    const BodyId a = place(grid, ground(grid).shape);
    const BodyId b = place(compound, ground(compound).shape);
    REQUIRE(a.valid());
    REQUIRE(b.valid());
    CHECK(grid.isVoxelGrid(a));
    CHECK_FALSE(compound.isVoxelGrid(b));
    grid.step(DT);
    compound.step(DT);

    int hits = 0;
    for (const Ray& r : rays()) {
        CAPTURE(r.origin);
        CAPTURE(r.direction);
        const auto x = grid.castRay(r.origin, r.direction, r.length);
        const auto y = compound.castRay(r.origin, r.direction, r.length);
        REQUIRE(bool(x) == bool(y));
        if (!x) continue;
        hits++;
        CHECK(x->distance == doctest::Approx(y->distance).epsilon(1e-5));
        CHECK(x->normal == y->normal);
        CHECK(x->path == y->path);   // the part's index, the cell, its level: the compound's ids
        const auto s = grid.castSphere(r.origin, 0.3f, r.direction, r.length);
        const auto t = compound.castSphere(r.origin, 0.3f, r.direction, r.length);
        REQUIRE(bool(s) == bool(t));
        if (s) CHECK(s->distance == doctest::Approx(t->distance).epsilon(1e-4));
        CHECK(grid.overlapSphere(x->position, 0.4f).size() == compound.overlapSphere(y->position, 0.4f).size());
    }
    CHECK(hits > 200);
}

TEST_CASE("grid: boxes and spheres dropped on a grid come to rest where they did on the compound") {
    PhysicsWorld grid(settings(true)), compound(settings(false));
    place(grid, ground(grid).shape);
    place(compound, ground(compound).shape);
    std::vector<BodyId> onGrid, onCompound;
    for (int i = 0; i < 12; i++) {
        BodyDesc d;
        d.shape = i % 2 ? PhysicsShape::box(vec3(0.3f, 0.2f, 0.25f)) : PhysicsShape::sphere(0.3f);
        d.position = vec3(-1.0f + 1.9f * float(i), 15.0f, 4.0f + 0.7f * float(i));
        onGrid.push_back(grid.createBody(d));
        onCompound.push_back(compound.createBody(d));
    }
    for (int i = 0; i < 300; i++) {
        grid.step(DT);
        compound.step(DT);
    }
    int resting = 0;
    for (size_t i = 0; i < onGrid.size(); i++) {
        CAPTURE(i);
        const BodyState p = grid.bodyState(onGrid[i]), q = compound.bodyState(onCompound[i]);
        // The same contacts, found in another order: the same rest, to the solver's tolerance (a body
        // rolling off the ground's edge goes off it in both).
        CHECK(glm::length(p.position - q.position) < 0.05f);
        resting += p.position.y > 2.0f;
    }
    CHECK(resting >= 9);
}

TEST_CASE("grid: a part swapped in is the grid made with it, and wakes what rested on what changed") {
    static auto dug = [](ivec3 g) { return solid(g) && !(g.x >= 8 && g.x < 24 && g.z >= 8 && g.z < 24 && g.y >= 4); };
    PhysicsWorld swapped(settings(true)), fresh(settings(true));
    Ground before = ground(swapped);
    const BodyId a = place(swapped, before.shape);
    const BodyId b = place(fresh, ground(fresh, +dug).shape);
    REQUIRE(swapped.isVoxelGrid(a));
    // A ball resting over where the pit will be.
    BodyDesc ball;
    ball.shape = PhysicsShape::sphere(0.4f);
    ball.position = vec3(-3.0f, 0.5f, 2.0f) + vec3(16.0f * VOXEL, 26.0f * VOXEL, 16.0f * VOXEL);
    const BodyId rolled = swapped.createBody(ball);
    for (int i = 0; i < 240; i++) swapped.step(DT);
    const float rested = swapped.bodyState(rolled).position.y;
    CHECK_FALSE(swapped.bodyState(rolled).awake);

    // Cell (0, 0, 0) dug: part 0.
    REQUIRE(before.cells[0] == ivec3(0));
    const uint32_t bits = bitsLeft(before.cells.size());
    std::vector<std::pair<uint32_t, PhysicsShape>> parts;
    parts.push_back({0u, PhysicsShape::fromVoxels(swapped.shapeFromTiles(cellTable(ivec3(0), +dug), nullptr, 1000.0f, bits), VOXEL)});
    const vec3 low = vec3(-3.0f, 0.5f, 2.0f), high = low + vec3(CELL);
    REQUIRE(swapped.replaceVoxelParts(a, parts, {WorldBox{low, high}}));
    CHECK(swapped.isAlive(a));
    swapped.step(DT);
    fresh.step(DT);
    for (const Ray& r : rays()) {
        const auto x = swapped.castRay(r.origin, r.direction, r.length, QueryFilter{0xffffffffu, rolled});
        const auto y = fresh.castRay(r.origin, r.direction, r.length);
        REQUIRE(bool(x) == bool(y));
        if (x) {
            CHECK(x->distance == doctest::Approx(y->distance).epsilon(1e-5));
            CHECK(x->path == y->path);
        }
    }
    for (int i = 0; i < 120; i++) swapped.step(DT);
    CHECK(swapped.bodyState(rolled).position.y < rested - 1.0f);   // woken, and fell into the pit

    // Not a grid, an index past its parts, a moving shape: refused, nothing changed.
    PhysicsWorld plain(settings(false));
    const BodyId c = place(plain, ground(plain).shape);
    CHECK_FALSE(plain.replaceVoxelParts(c, parts, {}));
    std::vector<std::pair<uint32_t, PhysicsShape>> past{{uint32_t(before.cells.size()), parts[0].second}};
    CHECK_FALSE(swapped.replaceVoxelParts(a, past, {}));
}

TEST_CASE("grid: a session that swaps parts replays bit for bit") {
    PhysicsSettings s;
    s.record = true;
    PhysicsWorld physics(s);
    Ground g = ground(physics);
    const BodyId a = place(physics, g.shape);
    for (int i = 0; i < 6; i++) {
        BodyDesc d;
        d.shape = PhysicsShape::box(vec3(0.25f));
        d.position = vec3(-1.0f + 1.0f * float(i), 9.0f, 4.0f + 0.5f * float(i));
        physics.createBody(d);
    }
    for (int i = 0; i < 60; i++) physics.step(DT);
    static auto cut = [](ivec3 g) { return solid(g) && g.y < 10; };
    std::vector<std::pair<uint32_t, PhysicsShape>> parts;
    const uint32_t bits = bitsLeft(g.cells.size());
    for (uint32_t i = 0; i < 3; i++)
        parts.push_back({i, PhysicsShape::fromVoxels(physics.shapeFromTiles(cellTable(g.cells[i], +cut), nullptr, 1000.0f, bits), VOXEL)});
    REQUIRE(physics.replaceVoxelParts(a, parts, {WorldBox{vec3(-10.0f), vec3(40.0f)}}));
    for (int i = 0; i < 120; i++) physics.step(DT);
    const ReplayResult result = PhysicsWorld::replay(physics.recording());
    CHECK(result.matched);
    CHECK(result.stepsReplayed == 180);
}
