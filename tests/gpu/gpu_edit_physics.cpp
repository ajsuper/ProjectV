// Physics collides with what a GPU stage wrote back (docs/plans/gpu-compute.md, E4's check): the CPU's
// "carve the floor from under a sleeping crate" (tests/unit/test_physics_edits.cpp), carved by a compute job
// instead; then a block filled under a dropped crate (FillEmpty), which lands on it. The blob is what physics
// reads, so a stage written back must reach it -- and wake what rests on the chunk -- as a CPU edit does.

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "core/application.h"
#include "data_structures/gpuData.h"
#include "data_structures/scene.h"
#include "graphics/compute.h"
#include "graphics/gpu/gpu.h"
#include "graphics/gpu_edit.h"
#include "graphics/gpu_interface.h"
#include "graphics/render_instance.h"
#include "runtime/physics.h"
#include "utils/blob_voxels.h"
#include "utils/editing.h"
#include "utils/tile_table.h"
#include "utils/scene_query.h"

namespace {
    using projv::ComponentHandle;
    using projv::Entity;
    using projv::INVALID_COMPONENT_HANDLE;
    using projv::core::ivec3;
    using projv::core::quat;
    using projv::core::vec3;
    namespace graphics = projv::graphics;
    namespace gpu = projv::gpu;
    namespace runtime = projv::runtime;
    namespace utils = projv::utils;
    constexpr double DT = 1.0 / 60.0;

    std::vector<projv::PendingVoxelOp> fill(ivec3 low, ivec3 high) {
        std::vector<projv::PendingVoxelOp> ops;
        for (int z = low.z; z <= high.z; z++)
            for (int y = low.y; y <= high.y; y++)
                for (int x = low.x; x <= high.x; x++) ops.push_back({true, ivec3(x, y, z), 0x3FFFFFFFu});
        return ops;
    }
}

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "edit";
    graphics::RenderInstance ri;
    if (!ri.initializeHeadless(64, 64)) return 2;
    int failures = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("%s: %s\n", ok ? "ok" : "FAIL", what.c_str());
        if (!ok) failures++;
    };

    projv::Application app;
    projv::Scene& scene = app.world.ctx().emplace<projv::Scene>();
    double now = 0.0;
    app.clock = [&] { return now; };
    runtime::installSceneBridge(app);
    runtime::installPhysics(app, {});
    app.runStartup();
    app.runFrame();

    // A 16 m floor of quarter-metre voxels, 1 m thick, its top at y = 0: one 64^3 chunk, static.
    const ComponentHandle floor = utils::addComponent(scene, projv::ComponentKind::Chunk, "floor", INVALID_COMPONENT_HANDLE, 64, 0.25f);
    utils::setComponentTransform(scene, floor, vec3(-8, -1, -8), quat(1, 0, 0, 0), 1.0f);
    utils::queueVoxelAdd(scene, floor, fill({0, 0, 0}, {63, 3, 63}));
    utils::updateScene(scene);
    app.world.emplace<projv::StaticCollider>(runtime::spawnComponent(app.world, floor));
    auto crateAt = [&](vec3 at) {
        const ComponentHandle h = utils::addComponent(scene, projv::ComponentKind::Chunk, "crate", INVALID_COMPONENT_HANDLE, 16, 0.25f);
        utils::setComponentTransform(scene, h, at, quat(1, 0, 0, 0), 1.0f);
        utils::queueVoxelAdd(scene, h, fill({0, 0, 0}, {3, 3, 3}));   // 1 m
        utils::updateScene(scene);
        const Entity e = runtime::spawnComponent(app.world, h, projv::LinkMode::Root, projv::OnUnlink::Destroy);
        app.world.emplace<projv::RigidBody>(e, projv::RigidBody{});
        return e;
    };

    projv::GPUData gpuData = graphics::createTexturesForScene(scene);
    graphics::GpuEditable edit;
    auto frames = [&](int n, const std::function<void()>& stages = {}) {
        for (int i = 0; i < n; i++) {
            graphics::flushSceneUpdates(scene, gpuData);
            if (i == 0 && stages) stages();
            if (edit.valid()) edit.finish(scene, gpuData);
            gpu::frame();
            now += DT;
            app.runFrame();
        }
    };

    const Entity sleeper = crateAt(vec3(-0.5f, 0.0f, -0.5f));   // at the centre
    frames(3 * 60);
    check(!runtime::bodyPose(app.world, sleeper).awake, "the crate sleeps on the floor");

    // An 8 m hole under it, carved by a compute job and written back: blocks (1..2, 0, 1..2) of the floor's 16^3
    // blocks, the even ones cleared whole, the odd ones their lower half (clear_classify, clear_cells) -- all of a
    // floor 4 voxels thick.
    edit = graphics::GpuEditable(scene, uint32_t(scene.components[floor].chunkHandle), {});
    graphics::ComputeJob clearClassify(dir + "/clear_classify.spv"), clearCells(dir + "/clear_cells.spv"),
        fillClassify(dir + "/fill_classify.spv");
    check(edit.valid() && clearClassify.valid() && clearCells.valid() && fillClassify.valid(), "the floor GPU-edited, the jobs loaded");
    frames(2 * 60, [&] { edit.editBlocks(clearClassify, ivec3(1, 0, 1), ivec3(2, 1, 2), clearCells); });
    check(edit.writeBacks() > 0, "the carve written back (" + std::to_string(edit.writeBacks()) + ")");
    const float fell = runtime::bodyPose(app.world, sleeper).position.y;
    check(fell < -3.0f, "the sleeping crate falls through the hole the GPU carved (y " + std::to_string(fell) + ")");

    // Block (1, 0, 1) filled (FillEmpty: fill_classify fills blocks whose coordinates sum to other than a multiple of
    // three), 4 m tall: its top at y = 3. A crate dropped over it lands there.
    fillClassify.uniform("fillSlot", {1.0f, 0.0f, 0.0f, 0.0f});
    frames(30, [&] { edit.editBlocks(fillClassify, ivec3(1, 0, 1), ivec3(1, 1, 1), clearCells); });
    const Entity dropped = crateAt(vec3(-2.5f, 6.0f, -2.5f));   // over block (1, 0, 1): x and z -4 to 0
    frames(3 * 60);
    const float landed = runtime::bodyPose(app.world, dropped).position.y;
    check(landed > 2.9f && landed < 3.2f, "a crate dropped over the block the GPU filled rests on it (y " + std::to_string(landed) + ", its top 3)");

    // The CPU's own edit to the GPU-edited floor (queueVoxelRemove, updateScene): handed to the GPU, applied to both
    // tables, written back -- the filled block cleared under the crate, which falls.
    std::vector<projv::PendingVoxelOp> hole;
    for (const projv::PendingVoxelOp& op : fill({16, 0, 16}, {31, 15, 31})) hole.push_back({false, op.position, 0});
    utils::queueVoxelRemove(scene, floor, hole);
    utils::updateScene(scene);
    const size_t handed = scene.geometryPool[size_t(scene.chunks[scene.components[floor].chunkHandle].geometryPoolIndex)].gpuPendingEdits.size();
    const uint32_t writtenBefore = edit.writeBacks();
    frames(2 * 60);
    const float fellAgain = runtime::bodyPose(app.world, dropped).position.y;
    const projv::GeometryBlob& floorBlob = scene.geometryPool[size_t(scene.chunks[scene.components[floor].chunkHandle].geometryPoolIndex)];
    int left = 0;
    for (const projv::PendingVoxelOp& op : hole) left += utils::tileTableVoxel(utils::blobTiles(floorBlob), op.position, nullptr) ? 1 : 0;
    check(left == 0 && floorBlob.gpuPendingEdits.empty(), "the blob, written back, holds the CPU's edit (" + std::to_string(left) + " voxels left)");
    check(handed == hole.size() && edit.writeBacks() > writtenBefore && fellAgain < -3.0f,
          "a CPU edit to the GPU-edited floor is applied on the GPU and written back: the crate falls (" + std::to_string(handed) +
              " edits handed over; y " + std::to_string(fellAgain) + ")");

    edit.destroy();
    clearClassify.destroy();
    clearCells.destroy();
    fillClassify.destroy();
    graphics::destroyGPUData(gpuData);
    std::printf("%s: %d\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
