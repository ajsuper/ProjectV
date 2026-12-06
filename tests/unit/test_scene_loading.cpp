// Loading part of a scene (utils/scene_loading.h): a scene opens with its tree and no voxels, and
// each block -- one chunk, or one grid cell -- loads and unloads on its own. CPU only.

#include "utils/blob_voxels.h"
#include "doctest/doctest.h"

#include <atomic>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "utils/compose_io.h"
#include "utils/editing.h"
#include "utils/scene_loading.h"
#include "utils/scene_query.h"

namespace {
    using projv::ComponentHandle;
    using projv::INVALID_CHUNK_HANDLE;
    using projv::INVALID_COMPONENT_HANDLE;
    using projv::core::ivec3;
    using projv::core::vec3;
    namespace utils = projv::utils;

    struct TempDir {
        std::filesystem::path path;
        explicit TempDir(const std::string& name) {
            path = std::filesystem::temp_directory_path() / ("projv_unit_" + name);
            std::filesystem::remove_all(path);
            std::filesystem::create_directories(path);
        }
        ~TempDir() { std::error_code e; std::filesystem::remove_all(path, e); }
    };

    std::vector<projv::PendingVoxelOp> box(ivec3 low, ivec3 high, bool add, uint32_t colour = 0x3FFFFFFFu) {
        std::vector<projv::PendingVoxelOp> ops;
        for (int z = low.z; z <= high.z; z++)
            for (int y = low.y; y <= high.y; y++)
                for (int x = low.x; x <= high.x; x++) ops.push_back({add, ivec3(x, y, z), colour});
        return ops;
    }

    ComponentHandle named(const projv::Scene& scene, const std::string& name) {
        for (ComponentHandle h = 0; h < scene.components.size(); h++)
            if (utils::isComponentAlive(scene, h) && scene.components[h].name == name) return h;
        return INVALID_COMPONENT_HANDLE;
    }

    // A grid floor of 3x1x3 cells, moved, turned and scaled; a crate in a moved folder; and a copy
    // of the crate, which shares its .data.
    void writeScene(const std::filesystem::path& folder) {
        projv::Scene scene;
        ComponentHandle ground = utils::addComponent(scene, projv::ComponentKind::Chunk, "ground", INVALID_COMPONENT_HANDLE, 16, 0.5f);
        utils::queueVoxelAdd(scene, ground, box({0, 0, 0}, {39, 1, 39}, true));
        utils::queueVoxelAdd(scene, ground, box({20, 2, 20}, {22, 5, 22}, true, 0x0FF003FFu));
        utils::updateScene(scene);
        REQUIRE(scene.components[ground].kind == projv::ComponentKind::Grid);
        utils::setComponentTransform(scene, ground, vec3(10.0f, 0.0f, -5.0f),
                                     glm::angleAxis(glm::radians(30.0f), vec3(0, 1, 0)), 2.0f);

        ComponentHandle props = utils::addComponent(scene, projv::ComponentKind::Asset, "props", INVALID_COMPONENT_HANDLE, 4, 1.0f);
        utils::setComponentTransform(scene, props, vec3(1.0f, 0.0f, 0.0f), projv::core::quat(1, 0, 0, 0), 1.0f);
        ComponentHandle crate = utils::addComponent(scene, projv::ComponentKind::Chunk, "crate", props, 16, 0.25f);
        utils::queueVoxelAdd(scene, crate, box({2, 2, 2}, {5, 5, 5}, true));
        utils::updateScene(scene);
        utils::setComponentTransform(scene, crate, vec3(0.0f, 4.0f, 0.0f), projv::core::quat(1, 0, 0, 0), 1.0f);
        ComponentHandle copy = utils::duplicateComponent(scene, crate, props);
        REQUIRE(copy != INVALID_COMPONENT_HANDLE);
        scene.components[copy].name = "crate copy";
        utils::setComponentTransform(scene, copy, vec3(3.0f, 4.0f, 0.0f), projv::core::quat(1, 0, 0, 0), 1.0f);

        REQUIRE(utils::saveComposeToDisk(scene, INVALID_COMPONENT_HANDLE, folder.string()));
    }

    const projv::GeometryBlob& blobOf(const projv::Scene& scene, projv::ChunkHandle chunk) {
        return scene.geometryPool[size_t(scene.chunks[chunk].geometryPoolIndex)];
    }

    void checkSameChunk(const projv::Scene& a, projv::ChunkHandle ca, const projv::Scene& b, projv::ChunkHandle cb) {
        const projv::ChunkHeader& x = a.chunks[ca].header;
        const projv::ChunkHeader& y = b.chunks[cb].header;
        CHECK(glm::distance(x.position, y.position) < 1e-4f);
        CHECK(std::abs(glm::dot(x.rotation, y.rotation)) > 1.0f - 1e-5f);
        CHECK(x.scale == doctest::Approx(y.scale));
        CHECK(x.voxelScale == doctest::Approx(y.voxelScale));
        CHECK(x.resolution == y.resolution);
        CHECK(a.chunks[ca].nativeScale == doctest::Approx(b.chunks[cb].nativeScale));
        CHECK(a.chunks[ca].mutability == b.chunks[cb].mutability);
        CHECK(utils::blobTiles(blobOf(a, ca)).texels == utils::blobTiles(blobOf(b, cb)).texels);
        CHECK(utils::blobTiles(blobOf(a, ca)).materials == utils::blobTiles(blobOf(b, cb)).materials);
    }

    // The block of `component` (the cell at `coord`, for a grid).
    utils::BlockId blockOf(const utils::SceneBlocks& blocks, ComponentHandle component, ivec3 coord = ivec3(0)) {
        for (utils::BlockId id = 0; id < blocks.size(); id++) {
            const utils::SceneBlockSource& s = blocks.source(id);
            if (s.component == component && ivec3(s.entry.gridX, s.entry.gridY, s.entry.gridZ) == coord) return id;
        }
        FAIL("no such block");
        return 0;
    }
}

TEST_CASE("scene loading: a scene opens with its tree and no voxels") {
    TempDir dir("scene_loading_open");
    writeScene(dir.path);

    projv::Scene eager = utils::loadComposeFromDisk(dir.path.string());
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));

    CHECK(utils::residentVoxelBytes(scene) == 0);
    CHECK(blocks.size() == 9 + 2);   // nine floor cells, two crates
    for (const char* name : {"ground", "props", "crate", "crate copy"}) {
        ComponentHandle a = named(eager, name), b = named(scene, name);
        REQUIRE(b != INVALID_COMPONENT_HANDLE);
        CHECK(scene.components[b].kind == eager.components[a].kind);
        CHECK(scene.components[b].materialPalette.size() == eager.components[a].materialPalette.size());
        CHECK(glm::distance(utils::getComponentWorldPosition(scene, b), utils::getComponentWorldPosition(eager, a)) < 1e-5f);
    }
    const projv::SceneGrid& grid = scene.grids[size_t(scene.components[named(scene, "ground")].gridIndex)];
    CHECK(std::count(grid.cellToChunk.begin(), grid.cellToChunk.end(), projv::CELL_NOT_LOADED) == 9);
    CHECK(scene.components[named(scene, "crate")].chunkHandle == INVALID_CHUNK_HANDLE);
    CHECK(scene.looseChunks.empty());
    CHECK(utils::hasUnloadedBlocks(scene, named(scene, "ground")));
    CHECK(utils::getComponentVoxelCount(scene, named(scene, "ground")) == 0);
}

TEST_CASE("scene loading: loading every block gives what loadComposeFromDisk does") {
    TempDir dir("scene_loading_all");
    writeScene(dir.path);

    projv::Scene eager = utils::loadComposeFromDisk(dir.path.string());
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));
    blocks.loadAll(scene);

    for (const char* name : {"crate", "crate copy"}) {
        ComponentHandle a = named(eager, name), b = named(scene, name);
        REQUIRE(scene.components[b].chunkHandle < scene.chunks.size());
        checkSameChunk(eager, eager.components[a].chunkHandle, scene, scene.components[b].chunkHandle);
    }
    const projv::SceneGrid& ge = eager.grids[size_t(eager.components[named(eager, "ground")].gridIndex)];
    const projv::SceneGrid& gl = scene.grids[size_t(scene.components[named(scene, "ground")].gridIndex)];
    REQUIRE(ge.cellToChunk.size() == gl.cellToChunk.size());
    for (size_t i = 0; i < ge.cellToChunk.size(); i++) {
        REQUIRE((ge.cellToChunk[i] >= 0) == (gl.cellToChunk[i] >= 0));
        if (ge.cellToChunk[i] >= 0) checkSameChunk(eager, ge.cellToChunk[i], scene, gl.cellToChunk[i]);
    }
    CHECK(utils::residentVoxelBytes(scene) == utils::residentVoxelBytes(eager));
    CHECK(scene.looseChunks.size() == eager.looseChunks.size());
    CHECK_FALSE(utils::hasUnloadedBlocks(scene, named(scene, "ground")));

    // The copy shares the crate's voxels, as the eager loader shares them.
    ComponentHandle crate = named(scene, "crate"), copy = named(scene, "crate copy");
    CHECK(scene.chunks[scene.components[crate].chunkHandle].geometryPoolIndex ==
          scene.chunks[scene.components[copy].chunkHandle].geometryPoolIndex);
}

TEST_CASE("scene loading: one cell loads, unloads and loads again; its memory goes with it") {
    TempDir dir("scene_loading_cell");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));

    ComponentHandle ground = named(scene, "ground");
    utils::BlockId middle = blockOf(blocks, ground, ivec3(1, 0, 1));
    REQUIRE(blocks.load(scene, middle));
    const size_t bytes = utils::residentVoxelBytes(scene);
    CHECK(bytes > 0);
    const std::vector<uint32_t> geometry = utils::blobTiles(blobOf(scene, blocks.chunk(middle))).texels;
    const uint32_t voxels = utils::getComponentVoxelCount(scene, ground);
    CHECK(voxels == 16 * 2 * 16 + 9 * 4);   // a slab of the floor and the whole pillar

    // Only that cell: the rest of the grid is still on disk.
    const projv::SceneGrid& grid = scene.grids[size_t(scene.components[ground].gridIndex)];
    CHECK(std::count(grid.cellToChunk.begin(), grid.cellToChunk.end(), projv::CELL_NOT_LOADED) == 8);

    blocks.unload(scene, middle);
    CHECK_FALSE(blocks.loaded(middle));
    CHECK(utils::residentVoxelBytes(scene) == 0);
    CHECK(std::count(grid.cellToChunk.begin(), grid.cellToChunk.end(), projv::CELL_NOT_LOADED) == 9);
    CHECK(blocks.keptBlocks() == 0);   // not edited: nothing kept

    REQUIRE(blocks.load(scene, middle));
    CHECK(utils::residentVoxelBytes(scene) == bytes);
    CHECK(utils::blobTiles(blobOf(scene, blocks.chunk(middle))).texels == geometry);

    // A hundred times round leaves memory where one load left it: the pool slot is reused.
    for (int i = 0; i < 100; i++) {
        blocks.unload(scene, middle);
        REQUIRE(blocks.load(scene, middle));
    }
    CHECK(utils::residentVoxelBytes(scene) == bytes);
    CHECK(scene.geometryPool.size() <= 2);
}

TEST_CASE("scene loading: a block's bounds are known before it loads, and are its chunk's cube") {
    TempDir dir("scene_loading_bounds");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));

    for (utils::BlockId id = 0; id < blocks.size(); id++) {
        utils::WorldBox before = blocks.bounds(scene, id);
        CHECK(glm::all(glm::lessThan(before.min, before.max)));
        REQUIRE(blocks.load(scene, id));
        const projv::ChunkHeader& h = scene.chunks[blocks.chunk(id)].header;
        // The chunk's own corners, turned: the box must hold every one and touch them.
        vec3 low(1e30f), high(-1e30f);
        for (int c = 0; c < 8; c++) {
            vec3 at = h.position + glm::mat3_cast(h.rotation) * (vec3(c & 1, (c >> 1) & 1, (c >> 2) & 1) * h.scale);
            low = glm::min(low, at);
            high = glm::max(high, at);
        }
        CHECK(glm::distance(low, before.min) < 1e-4f);
        CHECK(glm::distance(high, before.max) < 1e-4f);
    }
}

TEST_CASE("scene loading: an edited block keeps its edit across an unload") {
    TempDir dir("scene_loading_edit");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));

    ComponentHandle crate = named(scene, "crate"), copy = named(scene, "crate copy");
    utils::BlockId crateBlock = blockOf(blocks, crate), copyBlock = blockOf(blocks, copy);
    REQUIRE(blocks.load(scene, crateBlock));
    REQUIRE(blocks.load(scene, copyBlock));
    CHECK_FALSE(blocks.edited(scene, crateBlock));

    utils::queueVoxelRemove(scene, crate, box({2, 2, 2}, {5, 5, 2}, false));   // one face off
    utils::updateScene(scene);
    CHECK(utils::getComponentVoxelCount(scene, crate) == 4 * 4 * 3);
    CHECK(blocks.edited(scene, crateBlock));
    CHECK_FALSE(blocks.edited(scene, copyBlock));   // its copy shared the voxels, and keeps the old ones

    blocks.unload(scene, crateBlock);
    CHECK(blocks.keptBlocks() == 1);
    CHECK(blocks.keptBytes() > 0);
    CHECK(blocks.edited(scene, crateBlock));

    REQUIRE(blocks.load(scene, crateBlock));
    CHECK(utils::getComponentVoxelCount(scene, crate) == 4 * 4 * 3);
    CHECK(utils::getComponentVoxelCount(scene, copy) == 4 * 4 * 4);
    CHECK(blocks.keptBlocks() == 0);
    CHECK(blocks.edited(scene, crateBlock));   // still not what is on disk

    // And round again: still edited, still kept.
    blocks.unload(scene, crateBlock);
    CHECK(blocks.keptBlocks() == 1);
    REQUIRE(blocks.load(scene, crateBlock));
    CHECK(utils::getComponentVoxelCount(scene, crate) == 4 * 4 * 3);
}

TEST_CASE("scene loading: edits to blocks that are not loaded are dropped, and a save is refused") {
    TempDir dir("scene_loading_refuse");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));

    ComponentHandle crate = named(scene, "crate"), ground = named(scene, "ground");
    utils::queueVoxelAdd(scene, crate, box({0, 0, 0}, {0, 0, 0}, true));
    utils::updateScene(scene);
    CHECK(scene.components[crate].chunkHandle == INVALID_CHUNK_HANDLE);
    CHECK(scene.components[crate].kind == projv::ComponentKind::Chunk);

    // The middle cell loaded, its neighbours not: an add in a neighbour is dropped, in the middle kept.
    REQUIRE(blocks.load(scene, blockOf(blocks, ground, ivec3(1, 0, 1))));
    const uint32_t before = utils::getComponentVoxelCount(scene, ground);
    utils::queueVoxelAdd(scene, ground, box({0, 5, 0}, {0, 5, 0}, true));     // cell (0, 0, 0)
    utils::queueVoxelAdd(scene, ground, box({17, 5, 17}, {17, 5, 17}, true)); // cell (1, 0, 1)
    utils::updateScene(scene);
    CHECK(utils::getComponentVoxelCount(scene, ground) == before + 1);
    const projv::SceneGrid& grid = scene.grids[size_t(scene.components[ground].gridIndex)];
    CHECK(grid.cellToChunk[0] == projv::CELL_NOT_LOADED);

    TempDir out("scene_loading_refuse_out");
    CHECK_FALSE(utils::saveComposeToDisk(scene, INVALID_COMPONENT_HANDLE, out.path.string()));
    CHECK_FALSE(std::filesystem::exists(out.path / "compose.json"));

    blocks.loadAll(scene);
    CHECK(utils::saveComposeToDisk(scene, INVALID_COMPONENT_HANDLE, out.path.string()));
}

TEST_CASE("scene loading: a deleted component's blocks are forgotten") {
    TempDir dir("scene_loading_delete");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));

    ComponentHandle crate = named(scene, "crate");
    utils::BlockId id = blockOf(blocks, crate);
    REQUIRE(blocks.load(scene, id));
    utils::deleteComponent(scene, crate);
    // Its row may be reused by anything now; unloading must not touch it.
    ComponentHandle other = utils::addComponent(scene, projv::ComponentKind::Chunk, "other", INVALID_COMPONENT_HANDLE, 16, 0.25f);
    utils::queueVoxelAdd(scene, other, box({0, 0, 0}, {1, 1, 1}, true));
    utils::updateScene(scene);
    blocks.unload(scene, id);
    CHECK(utils::getComponentVoxelCount(scene, other) == 8);
    CHECK_FALSE(blocks.load(scene, id));
    CHECK(blocks.bounds(scene, id).min == blocks.bounds(scene, id).max);
}

TEST_CASE("scene loading: a partly loaded component is not duplicated") {
    TempDir dir("scene_loading_duplicate");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));
    ComponentHandle ground = named(scene, "ground");
    REQUIRE(blocks.load(scene, blockOf(blocks, ground, ivec3(1, 0, 1))));
    CHECK(utils::duplicateComponent(scene, ground) == INVALID_COMPONENT_HANDLE);
    CHECK(utils::duplicateComponent(scene, named(scene, "props")) == INVALID_COMPONENT_HANDLE);
    blocks.loadAll(scene);
    CHECK(utils::duplicateComponent(scene, ground) != INVALID_COMPONENT_HANDLE);
}

// ---- The loader: the rule, budgets, the worker, kept blocks spilled to files -------------------

namespace {
    // A flat floor of 8 x 1 x 8 cells, 8 m each, from the world origin: 64 blocks over 64 m.
    void writeFloor(const std::filesystem::path& folder) {
        projv::Scene scene;
        ComponentHandle floor = utils::addComponent(scene, projv::ComponentKind::Chunk, "floor", INVALID_COMPONENT_HANDLE, 16, 0.5f);
        utils::queueVoxelAdd(scene, floor, box({0, 0, 0}, {127, 0, 127}, true));
        utils::updateScene(scene);
        REQUIRE(scene.grids[size_t(scene.components[floor].gridIndex)].dims == ivec3(8, 1, 8));
        REQUIRE(utils::saveComposeToDisk(scene, INVALID_COMPONENT_HANDLE, folder.string()));
    }

    // Every block loaded exactly when `expect` says it should be.
    template <typename Expect>
    void checkLoaded(const projv::Scene& scene, const utils::SceneLoader& loader, Expect expect) {
        for (utils::BlockId id = 0; id < loader.blocks().size(); id++) {
            utils::WorldBox b = loader.blocks().bounds(scene, id);
            INFO("block " << id << " at " << b.min.x << ", " << b.min.z);
            CHECK(loader.blocks().loaded(id) == expect(b));
        }
    }

    utils::LoaderConfig unthreaded() {
        utils::LoaderConfig config;
        config.threaded = false;
        return config;
    }
}

TEST_CASE("loader: by default everything loads, a budget at a time, and matches the eager loader") {
    TempDir dir("loader_default");
    writeFloor(dir.path);
    utils::LoaderConfig config = unthreaded();
    config.maxLoadsPerUpdate = 5;
    utils::SceneLoader loader(config);
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));

    loader.update(scene);
    CHECK(loader.stats().loaded == 5);
    CHECK(loader.stats().wanted == 64);
    loader.settle(scene);
    CHECK(loader.stats().loaded == 64);

    projv::Scene eager = utils::loadComposeFromDisk(dir.path.string());
    CHECK(utils::residentVoxelBytes(scene) == utils::residentVoxelBytes(eager));
    CHECK(utils::getComponentVoxelCount(scene, named(scene, "floor")) == 128 * 128);
}

TEST_CASE("loader: loadNear loads what is near the viewer, nearest first, and follows it") {
    TempDir dir("loader_near");
    writeFloor(dir.path);
    utils::LoaderConfig config = unthreaded();
    config.maxLoadsPerUpdate = 3;
    utils::SceneLoader loader(config);
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));
    loader.setRule(utils::loadNear(6.0f, 14.0f));

    vec3 at(4.0f, 0.25f, 4.0f);   // over the middle of the corner cell
    loader.setViewers({{at}});
    loader.update(scene);
    // The three nearest: the cell underneath first, then two of its neighbours.
    REQUIRE(loader.stats().loaded == 3);
    CHECK(loader.blocks().loaded(0));
    loader.settle(scene);
    checkLoaded(scene, loader, [&](const utils::WorldBox& b) { return utils::distanceToBox(b, at) <= 14.0f; });
    for (utils::BlockId id = 0; id < loader.blocks().size(); id++) {
        float d = utils::distanceToBox(loader.blocks().bounds(scene, id), at);
        if (d <= 6.0f) CHECK(loader.presence(id) == utils::Presence::Active);
        else if (d <= 14.0f) CHECK(loader.presence(id) == utils::Presence::Kept);
    }
    size_t nearCorner = loader.stats().loaded;
    CHECK(nearCorner < 64);

    at = vec3(60.0f, 0.25f, 60.0f);   // the far corner
    loader.setViewers({{at}});
    loader.settle(scene);
    checkLoaded(scene, loader, [&](const utils::WorldBox& b) { return utils::distanceToBox(b, at) <= 14.0f; });
    CHECK(loader.stats().loaded == nearCorner);
    CHECK(utils::residentVoxelBytes(scene) > 0);

    loader.setViewers({});   // no viewer: nothing is near anything
    loader.settle(scene);
    CHECK(loader.stats().loaded == 0);
    CHECK(utils::residentVoxelBytes(scene) == 0);
}

TEST_CASE("loader: a block on the edge does not flicker") {
    TempDir dir("loader_margin");
    writeFloor(dir.path);
    utils::LoaderConfig config = unthreaded();
    config.viewerMoveRecheck = 0.1f;   // every step below is asked about at once
    utils::SceneLoader loader(config);
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));
    loader.setRule(utils::loadNear(0.0f, 10.0f, 0.1f));

    // Block 0 is the cell at the origin, x in [0, 8]. Walk away from it along -x.
    REQUIRE(loader.blocks().source(0).entry.gridX == 0);
    REQUIRE(loader.blocks().source(0).entry.gridZ == 0);
    auto standAt = [&](float distance) {
        loader.setViewers({{vec3(-distance, 0.25f, 4.0f)}});
        loader.settle(scene);
        return loader.blocks().loaded(0);
    };
    CHECK(standAt(9.5f));
    CHECK(standAt(10.5f));    // past the radius, within the margin: stays
    CHECK(standAt(9.9f));
    CHECK(standAt(10.9f));
    CHECK_FALSE(standAt(11.2f));
    CHECK_FALSE(standAt(10.5f));   // coming back, the margin does not apply: not yet
    CHECK(standAt(9.9f));
}

TEST_CASE("loader: with a hint the rule is never asked about blocks beyond it") {
    TempDir dir("loader_hint");
    writeFloor(dir.path);
    utils::SceneLoader loader(unthreaded());
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));
    vec3 at(4.0f, 0.25f, 4.0f);
    float farthest = 0.0f;
    std::set<utils::BlockId> asked;
    loader.setRule([&](const utils::LoadCandidate& c, std::span<const utils::Viewer> viewers) {
        farthest = std::max(farthest, utils::distanceToBox(c.bounds, viewers[0].position));
        asked.insert(c.id);
        return utils::Presence::Active;
    }, utils::LoadHint{12.0f});
    loader.setViewers({{at}});
    for (int i = 0; i < 100; i++) loader.update(scene);
    CHECK(farthest <= 12.0f);
    CHECK(asked.size() == loader.stats().loaded);
    CHECK(asked.size() < 16);
    // Asked again now and then, not every update: 100 updates, recheck every 30.
    CHECK(loader.stats().ruleCalls < asked.size() * 8);
}

TEST_CASE("loader: without a hint each block is asked again within recheckUpdates") {
    TempDir dir("loader_recheck");
    writeFloor(dir.path);
    utils::LoaderConfig config = unthreaded();
    config.recheckUpdates = 10;
    utils::SceneLoader loader(config);
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));
    bool wanted = true;
    loader.setRule([&](const utils::LoadCandidate&, std::span<const utils::Viewer>) {
        return wanted ? utils::Presence::Active : utils::Presence::Absent;
    });
    loader.settle(scene);
    REQUIRE(loader.stats().loaded == 64);
    uint64_t calls = loader.stats().ruleCalls;
    wanted = false;
    for (int i = 0; i < 10; i++) loader.update(scene);
    CHECK(loader.stats().ruleCalls - calls == 70);   // a slice of 7 a time: every block, six twice
    CHECK(loader.stats().loaded == 0);
}

TEST_CASE("loader: reads on the worker thread give what reads in update give") {
    TempDir dir("loader_threaded");
    writeFloor(dir.path);
    projv::Scene eager = utils::loadComposeFromDisk(dir.path.string());

    utils::SceneLoader loader;   // threaded by default
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));
    loader.settle(scene);
    CHECK(loader.stats().loaded == 64);
    CHECK(loader.stats().pendingReads == 0);
    CHECK(utils::residentVoxelBytes(scene) == utils::residentVoxelBytes(eager));
    const projv::SceneGrid& ge = eager.grids[0];
    const projv::SceneGrid& gl = scene.grids[0];
    for (size_t i = 0; i < ge.cellToChunk.size(); i++)
        CHECK(utils::blobTiles(blobOf(eager, ge.cellToChunk[i])).texels == utils::blobTiles(blobOf(scene, gl.cellToChunk[i])).texels);

    // Reads pending when the rule changes its mind land and are dropped.
    utils::SceneLoader second;
    projv::Scene other;
    REQUIRE(second.open(other, dir.path.string()));
    second.update(other);
    CHECK(second.stats().pendingReads > 0);
    second.setRule(utils::loadInside({vec3(1000.0f), vec3(1001.0f)}));
    second.settle(other);
    CHECK(second.stats().loaded == 0);
    CHECK(second.stats().pendingReads == 0);
    CHECK(utils::residentVoxelBytes(other) == 0);
}

TEST_CASE("loader: edited blocks spill to files past the limit, and come back") {
    TempDir dir("loader_spill");
    TempDir spill("loader_spill_files");
    writeFloor(dir.path);
    utils::LoaderConfig config = unthreaded();
    config.keptMemoryBytes = 0;   // every kept block to a file
    config.spillFolder = (spill.path / "kept").string();
    projv::Scene scene;
    {
        utils::SceneLoader loader(config);
        REQUIRE(loader.open(scene, dir.path.string()));
        loader.setRule(utils::loadNear(4.0f, 4.0f));
        loader.setViewers({{vec3(4.0f, 0.25f, 4.0f)}});
        loader.settle(scene);
        ComponentHandle floor = named(scene, "floor");
        utils::queueVoxelAdd(scene, floor, box({2, 1, 2}, {5, 4, 5}, true));   // a post on the corner cell
        utils::updateScene(scene);
        CHECK(utils::getComponentVoxelCount(scene, floor) == 16 * 16 * loader.stats().loaded + 64);

        loader.setViewers({{vec3(60.0f, 0.25f, 60.0f)}});
        loader.settle(scene);
        CHECK(loader.stats().kept == 1);
        CHECK(loader.stats().spilled == 1);
        CHECK(loader.blocks().keptBytes() == 0);
        CHECK(std::distance(std::filesystem::directory_iterator(config.spillFolder), {}) == 1);

        loader.setViewers({{vec3(4.0f, 0.25f, 4.0f)}});
        loader.settle(scene);
        CHECK(loader.stats().kept == 0);
        CHECK(std::distance(std::filesystem::directory_iterator(config.spillFolder), {}) == 0);
        CHECK(utils::getComponentVoxelCount(scene, floor) == 16 * 16 * loader.stats().loaded + 64);

        loader.setViewers({{vec3(60.0f, 0.25f, 60.0f)}});
        loader.settle(scene);
        CHECK(loader.stats().spilled == 1);
    }
    // The loader is gone, and its files with it.
    CHECK_FALSE(std::filesystem::exists(config.spillFolder));
}

TEST_CASE("loader: a cell an edit makes is a block, kept when it unloads") {
    TempDir dir("loader_adopt");
    writeFloor(dir.path);
    utils::SceneLoader loader(unthreaded());
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));
    loader.settle(scene);
    ComponentHandle floor = named(scene, "floor");

    // Below the grid's low corner: the grid grows down, and every cell index moves.
    utils::queueVoxelAdd(scene, floor, box({3, -6, 3}, {3, -3, 3}, true));
    utils::updateScene(scene);
    REQUIRE(scene.grids[0].originCellCoord.y == -1);
    const uint32_t voxels = utils::getComponentVoxelCount(scene, floor);
    CHECK(voxels == 128 * 128 + 4);

    loader.update(scene);
    CHECK(loader.stats().blocks == 65);
    CHECK(loader.blocks().edited(scene, 64));

    loader.setRule(utils::loadInside({vec3(1000.0f), vec3(1001.0f)}));
    loader.settle(scene);
    CHECK(loader.stats().loaded == 0);
    CHECK(loader.stats().kept == 1);   // only the new cell: the rest are on disk as they were
    CHECK(utils::getComponentVoxelCount(scene, floor) == 0);

    loader.setRule(utils::loadEverything());
    loader.settle(scene);
    CHECK(utils::getComponentVoxelCount(scene, floor) == voxels);
    CHECK(loader.stats().kept == 0);
}

// ---- Coarse blocks (docs/plans/scene-optimization.md D1-D7) ----

TEST_CASE("coarse blocks: a coarse load is the downsample of the full block, drawn only") {
    TempDir dir("coarse_equal");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));
    ComponentHandle ground = named(scene, "ground"), crate = named(scene, "crate");
    const utils::BlockId cell = blockOf(blocks, ground, ivec3(1, 0, 1)), crateBlock = blockOf(blocks, crate);

    // Full detail first, for the reference.
    REQUIRE(blocks.load(scene, cell));
    REQUIRE(blocks.load(scene, crateBlock));
    const utils::TileTable cellFull = utils::blobTiles(blobOf(scene, blocks.chunk(cell)));
    const utils::TileTable crateFull = utils::blobTiles(blobOf(scene, blocks.chunk(crateBlock)));
    const projv::ChunkHeader fineHeader = scene.chunks[blocks.chunk(cell)].header;
    blocks.unload(scene, cell);
    blocks.unload(scene, crateBlock);

    // Coarse, read from disk. Level 2 of a 16^3 block is clamped to 1 (4^3).
    CHECK(blocks.clampLod(cell, 2) == 1);
    REQUIRE(blocks.needsCoarseRead(scene, cell, 1));
    REQUIRE(blocks.loadAt(scene, cell, 2));
    REQUIRE(blocks.loadAt(scene, crateBlock, 1));
    CHECK_FALSE(blocks.loaded(cell));
    CHECK(blocks.loadedLod(cell) == 1);
    const projv::Chunk& coarse = scene.chunks[blocks.coarseChunk(cell)];
    CHECK(coarse.loadLod == 1);
    CHECK(coarse.header.resolution == 4);
    CHECK(coarse.header.scale == doctest::Approx(fineHeader.scale));
    CHECK(coarse.header.voxelScale == doctest::Approx(fineHeader.voxelScale * 4.0f));
    CHECK(glm::distance(coarse.header.position, fineHeader.position) < 1e-4f);
    const utils::TileTable expect = utils::downsampleTileTable(cellFull, 1);
    CHECK(utils::blobTiles(blobOf(scene, blocks.coarseChunk(cell))).texels == expect.texels);
    CHECK(utils::blobTiles(blobOf(scene, blocks.coarseChunk(cell))).materials == expect.materials);
    CHECK(utils::blobTiles(blobOf(scene, blocks.coarseChunk(crateBlock))).texels == utils::downsampleTileTable(crateFull, 1).texels);

    // Listed where only the renderer looks: the cell and the component read as not loaded.
    const projv::SceneGrid& grid = scene.grids[size_t(scene.components[ground].gridIndex)];
    CHECK(std::count(grid.cellToChunk.begin(), grid.cellToChunk.end(), projv::CELL_NOT_LOADED) == 9);
    CHECK(std::count(grid.coarseCells.begin(), grid.coarseCells.end(), int32_t(blocks.coarseChunk(cell))) == 1);
    CHECK(scene.components[crate].chunkHandle == INVALID_CHUNK_HANDLE);
    CHECK(scene.coarseChunks == std::vector<projv::ChunkHandle>{blocks.coarseChunk(crateBlock)});
    CHECK(utils::getComponentVoxelCount(scene, ground) == 0);

    // The copy of the crate shares its coarse blob (D7); full detail replaces the coarse copy.
    const utils::BlockId copyBlock = blockOf(blocks, named(scene, "crate copy"));
    CHECK_FALSE(blocks.needsCoarseRead(scene, copyBlock, 1));
    REQUIRE(blocks.loadAt(scene, copyBlock, 1));
    CHECK(scene.chunks[blocks.coarseChunk(copyBlock)].geometryPoolIndex == scene.chunks[blocks.coarseChunk(crateBlock)].geometryPoolIndex);
    REQUIRE(blocks.loadAt(scene, cell, 0));
    CHECK(blocks.loadedLod(cell) == 0);
    CHECK(blocks.coarseChunk(cell) == INVALID_CHUNK_HANDLE);
    CHECK(std::count(grid.coarseCells.begin(), grid.coarseCells.end(), -1) == int(grid.coarseCells.size()));

    // Everything coarse unloaded: nothing resident but the full cell.
    blocks.unloadCoarse(scene, crateBlock);
    blocks.unloadCoarse(scene, copyBlock);
    CHECK(scene.coarseChunks.empty());
    blocks.unload(scene, cell);
    CHECK(utils::residentVoxelBytes(scene) == 0);
}

TEST_CASE("coarse blocks: an edit shows coarse, from the loaded block and from the kept copy") {
    TempDir dir("coarse_edit");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));
    ComponentHandle ground = named(scene, "ground");
    const utils::BlockId cell = blockOf(blocks, ground, ivec3(1, 0, 1));
    REQUIRE(blocks.load(scene, cell));
    utils::queueVoxelAdd(scene, ground, box({16, 8, 16}, {19, 11, 19}, true, 0x0FF003FFu));   // a 4^3 brick in the air
    utils::updateScene(scene);
    const utils::TileTable edited = utils::blobTiles(blobOf(scene, blocks.chunk(cell)));
    const utils::TileTable expect = utils::downsampleTileTable(edited, 1);
    CHECK(utils::tileTableVoxel(expect, ivec3(0, 2, 0)));   // the brick, one coarse voxel

    // From the block as loaded: no read.
    CHECK_FALSE(blocks.needsCoarseRead(scene, cell, 1));
    REQUIRE(blocks.installCoarse(scene, cell, 1, nullptr));
    CHECK(utils::blobTiles(blobOf(scene, blocks.coarseChunk(cell))).texels == expect.texels);

    // Full detail unloaded: kept, being edited. Coarse again, from the kept copy.
    blocks.unload(scene, cell);
    blocks.unloadCoarse(scene, cell);
    REQUIRE(blocks.keptBlocks() == 1);
    REQUIRE(blocks.loadAt(scene, cell, 1));
    CHECK(utils::blobTiles(blobOf(scene, blocks.coarseChunk(cell))).texels == expect.texels);
    CHECK(blocks.keptBlocks() == 1);   // still kept: the coarse copy only read it

    // And spilled to a file, the same.
    blocks.unloadCoarse(scene, cell);
    blocks.setKeptLimit(0);
    REQUIRE(blocks.spilledBlocks() == 1);
    REQUIRE(blocks.loadAt(scene, cell, 1));
    CHECK(utils::blobTiles(blobOf(scene, blocks.coarseChunk(cell))).texels == expect.texels);
}

TEST_CASE("coarse blocks: an edit to a block drawn coarse is dropped, and a save is refused") {
    TempDir dir("coarse_drop");
    writeScene(dir.path);
    projv::Scene scene;
    utils::SceneBlocks blocks;
    REQUIRE(blocks.open(scene, dir.path.string()));
    ComponentHandle ground = named(scene, "ground"), crate = named(scene, "crate");
    const utils::BlockId cell = blockOf(blocks, ground, ivec3(0, 0, 0)), crateBlock = blockOf(blocks, crate);
    REQUIRE(blocks.loadAt(scene, cell, 1));
    REQUIRE(blocks.loadAt(scene, crateBlock, 1));
    const uint64_t cellStamp = blobOf(scene, blocks.coarseChunk(cell)).contentStamp;
    const uint64_t crateStamp = blobOf(scene, blocks.coarseChunk(crateBlock)).contentStamp;

    utils::queueVoxelAdd(scene, ground, box({0, 5, 0}, {0, 5, 0}, true));
    utils::queueVoxelAdd(scene, crate, box({0, 0, 0}, {0, 0, 0}, true));
    utils::updateScene(scene);
    const projv::SceneGrid& grid = scene.grids[size_t(scene.components[ground].gridIndex)];
    CHECK(grid.cellToChunk[0] == projv::CELL_NOT_LOADED);
    CHECK(scene.components[crate].chunkHandle == INVALID_CHUNK_HANDLE);
    CHECK(blobOf(scene, blocks.coarseChunk(cell)).contentStamp == cellStamp);
    CHECK(blobOf(scene, blocks.coarseChunk(crateBlock)).contentStamp == crateStamp);

    TempDir out("coarse_drop_out");
    CHECK_FALSE(utils::saveComposeToDisk(scene, INVALID_COMPONENT_HANDLE, out.path.string()));
}

TEST_CASE("loader: loadByDistance draws far blocks coarse, swaps levels in place, and does not flicker") {
    TempDir dir("loader_bands");
    writeFloor(dir.path);
    utils::LoaderConfig config = unthreaded();
    config.viewerMoveRecheck = 0.1f;
    utils::SceneLoader loader(config);
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));
    const utils::DetailBand bands[] = {{10.0f, 0, utils::Presence::Active}, {30.0f, 1}};
    loader.setRule(utils::loadByDistance(bands, 0.1f));

    // From the floor's corner: the near cells full detail, the rest coarse, nothing farther.
    loader.setViewers({{vec3(-1.0f, 0.25f, -1.0f)}});
    loader.settle(scene);
    const utils::SceneBlocks& blocks = loader.blocks();
    size_t full = 0, coarse = 0, absent = 0;
    for (utils::BlockId id = 0; id < blocks.size(); id++) {
        const float d = utils::distanceToBox(blocks.bounds(scene, id), vec3(-1.0f, 0.25f, -1.0f));
        INFO("block " << id << " at " << d << " m");
        const uint8_t lod = blocks.loadedLod(id);
        if (d <= 10.0f) CHECK(lod == 0);
        else if (d <= 30.0f) CHECK(lod == 1);
        else CHECK(lod == utils::SceneBlocks::NOT_LOADED);
        full += lod == 0;
        coarse += lod == 1;
        absent += lod == utils::SceneBlocks::NOT_LOADED;
    }
    CHECK(full > 0);
    CHECK(coarse > 0);
    CHECK(absent > 0);
    CHECK(loader.stats().coarse == coarse);
    CHECK(scene.grids[0].coarseCells.size() == scene.grids[0].cellToChunk.size());

    // Block 0 (x in [0, 8], z in [0, 8]) across the 10 m edge, walking along -x: a margin on each side.
    REQUIRE(blocks.source(0).entry.gridX == 0);
    REQUIRE(blocks.source(0).entry.gridZ == 0);
    auto standAt = [&](float distance) {
        loader.setViewers({{vec3(-distance, 0.25f, 4.0f)}});
        loader.settle(scene);
        return blocks.loadedLod(0);
    };
    CHECK(standAt(9.5f) == 0);
    CHECK(standAt(10.5f) == 0);   // past the edge, within the margin: stays full
    CHECK(standAt(9.9f) == 0);
    CHECK(standAt(10.9f) == 0);
    CHECK(standAt(11.2f) == 1);   // out: coarse, and the full block gone
    CHECK(blocks.coarseChunk(0) != INVALID_CHUNK_HANDLE);
    CHECK_FALSE(blocks.loaded(0));
    CHECK(standAt(10.5f) == 1);   // coming back, the margin keeps it coarse
    CHECK(standAt(9.9f) == 0);    // in: full, and the coarse copy gone
    CHECK(blocks.coarseChunk(0) == INVALID_CHUNK_HANDLE);
    CHECK(standAt(32.5f) == 1);   // the outer edge has its margin too
    CHECK(standAt(33.5f) == utils::SceneBlocks::NOT_LOADED);
    // Out of every band: nothing resident, coarse or not.
    CHECK(utils::residentVoxelBytes(scene) == 0);
    CHECK(loader.stats().coarse == 0);
    CHECK(std::count(scene.grids[0].coarseCells.begin(), scene.grids[0].coarseCells.end(), -1) ==
          int(scene.grids[0].coarseCells.size()));
}

TEST_CASE("loader: coarse reads on the worker give what reads in update give") {
    TempDir dir("loader_bands_worker");
    writeFloor(dir.path);
    const utils::DetailBand bands[] = {{6.0f, 0, utils::Presence::Active}, {100.0f, 1}};
    projv::Scene a, b;
    utils::SceneLoader threaded, inUpdate(unthreaded());
    REQUIRE(threaded.open(a, dir.path.string()));
    REQUIRE(inUpdate.open(b, dir.path.string()));
    for (utils::SceneLoader* l : {&threaded, &inUpdate}) {
        l->setRule(utils::loadByDistance(bands));
        l->setViewers({{vec3(4.0f, 0.25f, 4.0f)}});
    }
    threaded.settle(a);
    inUpdate.settle(b);
    for (utils::BlockId id = 0; id < threaded.blocks().size(); id++) {
        REQUIRE(threaded.blocks().loadedLod(id) == inUpdate.blocks().loadedLod(id));
        const projv::ChunkHandle ca = threaded.blocks().loaded(id) ? threaded.blocks().chunk(id) : threaded.blocks().coarseChunk(id);
        const projv::ChunkHandle cb = inUpdate.blocks().loaded(id) ? inUpdate.blocks().chunk(id) : inUpdate.blocks().coarseChunk(id);
        REQUIRE(ca != INVALID_CHUNK_HANDLE);
        CHECK(utils::blobTiles(blobOf(a, ca)).texels == utils::blobTiles(blobOf(b, cb)).texels);
    }
    CHECK(threaded.stats().coarse > 0);
}

namespace {
    // A floor of 4x1x4 blocks of 64^3, four voxels thick, of noisy palette slots (a palette holds 256
    // colours, so they are given as slots): a material byte a voxel, and two coarser levels.
    void writeColouredFloor(const std::filesystem::path& folder) {
        projv::Scene scene;
        ComponentHandle floor = utils::addComponent(scene, projv::ComponentKind::Chunk, "floor", INVALID_COMPONENT_HANDLE, 64, 0.25f);
        std::vector<projv::PendingVoxelOp> ops;
        for (int z = 0; z < 256; z++)
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 256; x++) {
                    uint32_t h = uint32_t(x) * 73856093u ^ uint32_t(y) * 19349663u ^ uint32_t(z) * 83492791u;
                    h ^= h >> 13;
                    h *= 0x5bd1e995u;
                    ops.push_back({true, ivec3(x, y, z), 0u, uint8_t(1 + (h ^ (h >> 15)) % 200)});
                }
        utils::queueVoxelAdd(scene, floor, ops);
        utils::updateScene(scene);
        REQUIRE(scene.grids[size_t(scene.components[floor].gridIndex)].dims == ivec3(4, 1, 4));
        REQUIRE(utils::saveComposeToDisk(scene, INVALID_COMPONENT_HANDLE, folder.string()));
    }
}

TEST_CASE("loader: past the detail budget far blocks coarsen first, never Active ones, and refine when the viewer leaves") {
    TempDir dir("loader_budget");
    writeColouredFloor(dir.path);
    utils::LoaderConfig config = unthreaded();
    config.viewerMoveRecheck = 0.1f;
    utils::SceneLoader loader(config);
    projv::Scene scene;
    REQUIRE(loader.open(scene, dir.path.string()));
    const utils::DetailBand bands[] = {{10.0f, 0, utils::Presence::Active}, {40.0f, 0}};
    loader.setRule(utils::loadByDistance(bands));
    const vec3 corner(1.0f, 0.5f, 1.0f);
    loader.setViewers({{corner}});

    // No budget: everything within 40 m at full detail.
    loader.settle(scene);
    const utils::SceneBlocks& blocks = loader.blocks();
    const uint64_t full = loader.stats().plannedBytes;
    CHECK(loader.stats().budgetCoarsened == 0);
    CHECK(full == utils::residentVoxelBytes(scene));   // the estimate is what is resident
    size_t wanted = loader.stats().wanted;
    REQUIRE(wanted > 6);

    // Half of that: under the high mark, by coarsening the farthest Kept blocks first.
    const uint64_t budget = full / 2;
    loader.setDetailBudget(budget);
    loader.settle(scene);
    const utils::LoaderStats s = loader.stats();
    INFO("full " << full << " budget " << budget << " planned " << s.plannedBytes << " resident " << utils::residentVoxelBytes(scene));
    CHECK(s.plannedBytes <= uint64_t(budget * 0.8));
    CHECK(utils::residentVoxelBytes(scene) <= uint64_t(budget * 0.9));
    CHECK(s.budgetCoarsened > 0);
    CHECK(s.wanted == wanted);   // coarser, not dropped
    float finestCoarse = 1e9f, farthestFull = 0.0f;
    for (utils::BlockId id = 0; id < blocks.size(); id++) {
        if (loader.presence(id) == utils::Presence::Absent) continue;
        const float d = utils::distanceToBox(blocks.bounds(scene, id), corner);
        INFO("block " << id << " at " << d << " m, lod " << int(blocks.loadedLod(id)));
        CHECK(blocks.loadedLod(id) == loader.lod(id));
        if (loader.presence(id) == utils::Presence::Active) CHECK(blocks.loadedLod(id) == 0);
        else if (blocks.loadedLod(id) == 0) farthestFull = std::max(farthestFull, d);
        else finestCoarse = std::min(finestCoarse, d);
    }
    CHECK(farthestFull <= finestCoarse);   // far first

    // Settled: more updates change nothing.
    std::vector<uint8_t> before;
    for (utils::BlockId id = 0; id < blocks.size(); id++) before.push_back(blocks.loadedLod(id));
    for (int i = 0; i < 40; i++) loader.update(scene);
    for (utils::BlockId id = 0; id < blocks.size(); id++) CHECK(blocks.loadedLod(id) == before[id]);

    // The viewer leaves along -x: two blocks are wanted, and they fit -- back to full detail.
    loader.setViewers({{vec3(-38.0f, 0.5f, 8.0f)}});
    loader.settle(scene);
    CHECK(loader.stats().wanted == 2);
    CHECK(loader.stats().budgetCoarsened == 0);
    for (utils::BlockId id = 0; id < blocks.size(); id++)
        if (loader.presence(id) != utils::Presence::Absent) CHECK(blocks.loadedLod(id) == 0);

    // A budget smaller than the Active blocks alone: the Kept ones go as coarse as they can, the
    // Active ones stay.
    loader.setViewers({{corner}});
    loader.setDetailBudget(1);
    loader.settle(scene);
    for (utils::BlockId id = 0; id < blocks.size(); id++) {
        if (loader.presence(id) == utils::Presence::Active) CHECK(blocks.loadedLod(id) == 0);
        else if (loader.presence(id) == utils::Presence::Kept) CHECK(blocks.loadedLod(id) == 2);
    }
}

namespace {
    // A generated world of 4x2x4 blocks of 64^3 at 0.25 m: a floor two voxels thick in the bottom row of
    // cells (whatever the level), its slot the level + 1, so a test can see which level it was made at.
    // The top row is listed and makes nothing. Counts its calls per level.
    struct Floors {
        std::atomic<int> calls[8] = {};
        utils::GeneratedGrid grid() {
            utils::GeneratedGrid g;
            g.name = "floors";
            g.origin = vec3(-8.0f, 0.0f, -8.0f);
            g.dims = ivec3(4, 2, 4);
            g.resolution = 64;
            g.voxelScale = 0.25f;
            g.generate = [this](const projv::utils::SceneBlockSource& s, uint8_t lod) {
                calls[lod]++;
                projv::DataBlock data;
                const uint32_t res = projv::resolutionAtLOD(s.resolution, lod);
                projv::utils::TileTableBuilder builder(res);
                if (s.entry.gridY == 0) {
                    projv::utils::TileBlockCells cells{};
                    for (int z = 0; z < 16; z++)
                        for (int x = 0; x < 16; x++)
                            for (int y = 0; y < 2; y++) cells[size_t(x + 16 * (y + 16 * z))] = uint16_t(lod + 2);
                    const int blocks = int(std::max(res / 16, 1u));
                    for (int bz = 0; bz < blocks; bz++)
                        for (int bx = 0; bx < blocks; bx++) builder.add({bx, 0, bz}, cells);
                }
                data.tiles = builder.finish();
                data.tiles.resolution = res;
                return data;
            };
            return g;
        }
    };
}

TEST_CASE("generated world: blocks are made at the level they are drawn at, on worker threads") {
    Floors floors;
    projv::Scene scene;
    utils::LoaderConfig config;
    config.workerThreads = 4;
    config.viewerMoveRecheck = 0.1f;
    utils::SceneLoader loader(config);
    const ComponentHandle comp = loader.openGenerated(scene, floors.grid());
    REQUIRE(comp != INVALID_COMPONENT_HANDLE);
    REQUIRE(scene.components[comp].kind == projv::ComponentKind::Grid);
    CHECK(loader.blocks().size() == 32);
    CHECK(utils::residentVoxelBytes(scene) == 0);
    const projv::SceneGrid& grid = scene.grids[size_t(scene.components[comp].gridIndex)];
    CHECK(grid.cellSize == doctest::Approx(16.0f));
    CHECK(std::count(grid.cellToChunk.begin(), grid.cellToChunk.end(), projv::CELL_NOT_LOADED) == 32);

    // Full detail near the corner, a level coarser beyond.
    const utils::DetailBand bands[] = {{12.0f, 0, utils::Presence::Active}, {200.0f, 1}};
    loader.setRule(utils::loadByDistance(bands));
    const vec3 corner(-8.0f, 1.0f, -8.0f);
    loader.setViewers({{corner}});
    loader.settle(scene);
    const utils::SceneBlocks& blocks = loader.blocks();
    size_t full = 0, coarse = 0;
    for (utils::BlockId id = 0; id < blocks.size(); id++) {
        const uint8_t lod = blocks.loadedLod(id);
        REQUIRE(lod != utils::SceneBlocks::NOT_LOADED);
        const projv::ChunkHandle c = lod == 0 ? blocks.chunk(id) : blocks.coarseChunk(id);
        const utils::TileTable& t = utils::blobTiles(blobOf(scene, c));
        CHECK(t.resolution == projv::resolutionAtLOD(64, lod));
        if (blocks.source(id).entry.gridY == 0) {
            REQUIRE_FALSE(t.materials.empty());
            CHECK(t.materials[0] == lod + 1);   // made at its level, not downsampled
            CHECK(blocks.voxelBytesAt(scene, id, lod) > 0);
        } else {
            CHECK(t.texels.empty());   // made nothing: an empty block, not a failed one
        }
        full += lod == 0;
        coarse += lod == 1;
    }
    CHECK(full > 0);
    CHECK(coarse > 0);
    CHECK(floors.calls[0] == int(full));
    CHECK(floors.calls[1] == int(coarse));

    // Walking away: the near blocks are made again coarse (a call each), not downsampled from the full
    // ones; their size is known before they are, from what was made at that level.
    for (utils::BlockId id = 0; id < blocks.size(); id++)
        if (blocks.loadedLod(id) == 0 && blocks.source(id).entry.gridY == 0)
            CHECK(blocks.voxelBytesAt(scene, id, 1) > 0);
    loader.setViewers({{vec3(100.0f, 1.0f, 100.0f)}});
    loader.settle(scene);
    for (utils::BlockId id = 0; id < blocks.size(); id++) CHECK(blocks.loadedLod(id) == 1);
    CHECK(floors.calls[1] == 32);

    // And back: made again at full detail.
    loader.setViewers({{corner}});
    loader.settle(scene);
    CHECK(floors.calls[0] == int(2 * full));
}

TEST_CASE("loader: held until uploaded, a block keeps what it draws until its new level is on the GPU") {
    Floors floors;
    projv::Scene scene;
    utils::LoaderConfig config = unthreaded();
    config.viewerMoveRecheck = 0.1f;
    config.holdUntilUploaded = true;
    utils::SceneLoader loader(config);
    const ComponentHandle comp = loader.openGenerated(scene, floors.grid());
    REQUIRE(comp != INVALID_COMPONENT_HANDLE);
    const utils::DetailBand bands[] = {{12.0f, 0, utils::Presence::Active}, {40.0f, 1}, {200.0f, 2}};
    loader.setRule(utils::loadByDistance(bands));
    const utils::SceneBlocks& blocks = loader.blocks();
    const projv::SceneGrid& grid = scene.grids[size_t(scene.components[comp].gridIndex)];

    // The block at the grid's bottom corner (x and z in [-8, 8]), seen from `distance` m along -x.
    utils::BlockId id = 0;
    while (id < blocks.size() && !(blocks.source(id).entry.gridX == 0 && blocks.source(id).entry.gridY == 0 &&
                                   blocks.source(id).entry.gridZ == 0))
        id++;
    REQUIRE(id < blocks.size());
    auto standAt = [&](float distance) {
        loader.setViewers({{vec3(-8.0f - distance, 1.0f, 0.0f)}});
        loader.settle(scene);
    };
    // What flushSceneUpdates does to the scene: every blob uploaded.
    auto upload = [&] {
        for (projv::GeometryBlob& b : scene.geometryPool)
            if (b.refCount > 0) b.dirty = false;
        loader.update(scene);
    };
    auto listed = [&](projv::ChunkHandle h) {
        return std::find(grid.coarseCells.begin(), grid.coarseCells.end(), int32_t(h)) != grid.coarseCells.end();
    };

    standAt(5.0f);
    upload();
    REQUIRE(blocks.loadedLod(id) == 0);
    CHECK(blocks.coarseChunk(id) == INVALID_CHUNK_HANDLE);

    // Full detail to a level coarser: the coarse copy is staged, the full block still drawn...
    standAt(20.0f);
    CHECK(blocks.loadedLod(id) == 0);
    REQUIRE(blocks.stagedChunk(id) != INVALID_CHUNK_HANDLE);
    CHECK(blocks.stagedLod(id) == 1);
    CHECK_FALSE(listed(blocks.stagedChunk(id)));
    for (int i = 0; i < 5; i++) loader.update(scene);   // nothing uploaded: nothing changes
    CHECK(blocks.loadedLod(id) == 0);
    // ...until it is uploaded: then listed, and the full block gone.
    upload();
    CHECK(blocks.loadedLod(id) == 1);
    CHECK_FALSE(blocks.loaded(id));
    CHECK(blocks.stagedChunk(id) == INVALID_CHUNK_HANDLE);
    CHECK(listed(blocks.coarseChunk(id)));

    // One coarse level to the next: the first stays listed until the second is uploaded.
    standAt(60.0f);
    CHECK(blocks.loadedLod(id) == 1);
    CHECK(blocks.stagedLod(id) == 2);
    const projv::ChunkHandle first = blocks.coarseChunk(id);
    CHECK(listed(first));
    upload();
    CHECK(blocks.loadedLod(id) == 2);
    CHECK(listed(blocks.coarseChunk(id)));
    CHECK(floors.calls[2] >= 1);

    // Back to full detail: it loads beside the coarse copy, which stays until the full block is uploaded.
    standAt(5.0f);
    CHECK(blocks.loaded(id));
    CHECK(blocks.coarseChunk(id) != INVALID_CHUNK_HANDLE);
    upload();
    CHECK(blocks.loaded(id));
    CHECK(blocks.coarseChunk(id) == INVALID_CHUNK_HANDLE);

    // Out of every band: everything goes at once, staged or not.
    standAt(20.0f);
    REQUIRE(blocks.stagedChunk(id) != INVALID_CHUNK_HANDLE);
    standAt(500.0f);
    CHECK(blocks.loadedLod(id) == utils::SceneBlocks::NOT_LOADED);
    CHECK(blocks.stagedChunk(id) == INVALID_CHUNK_HANDLE);
    CHECK(utils::residentVoxelBytes(scene) == 0);
}
