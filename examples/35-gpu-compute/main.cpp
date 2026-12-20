// ProjectV GPU Compute
//
// Voxels animated on the GPU: a compute job reshapes a 512^3 chunk (--size) every frame, and the voxel pool takes its
// work straight from the GPU -- no CPU edit, no upload. The compute path in code (graphics::ComputeJob), not a
// renderer folder's: the basic renderer draws the chunk as it draws any other. Plan: docs/plans/gpu-compute.md.
//
//   1. a chunk with a dense table: every 4^3 brick of its box a leaf     graphics::makeGpuVoxels
//   2. a job writing those leaves (shaders/animate.comp)                  graphics::ComputeJob, run each frame
//   3. the leaves copied into the pool, on the GPU, before the views       graphics::publishGpuVoxels
//
// The chunk's box is reserved up front: the job changes which of its voxels are solid, and each brick's
// colour, but never grows past it. What the CPU holds is the first frame's shape (a save, physics).
//
// Controls: Space pauses the animation; W/S move in and out; Esc quits.
//   --headless-check   no window: runs the job, reads the pool back, and checks it against the CPU's shape
//
// Each second it logs the job's GPU time and the voxel bytes uploaded (none, once it runs).

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "core/application.h"
#include "core/log.h"
#include "core/math.h"
#include "core/paths.h"
#include "data_structures/gpuData.h"
#include "graphics/basic_renderer.h"
#include "graphics/compute.h"
#include "graphics/gpu_interface.h"
#include "graphics/gpu_voxels.h"
#include "graphics/input.h"
#include "graphics/render_instance.h"
#include "graphics/scene_gpu.h"
#include "ui/ui.h"
#include "utils/material.h"
#include "utils/voxel_management.h"

namespace {
    using projv::core::ivec3;
    using projv::core::vec3;
    namespace graphics = projv::graphics;
    namespace gpu = projv::gpu;

    // The box, in voxels a side (--size: a multiple of 16, whole blocks, at most 896): 512, 134 million voxels, by default.
    int g_size = 512;
    ivec3 bricks() { return ivec3(g_size / 4); }
    // The chunk: the smallest power of four that holds the box.
    int resolution() {
        int r = 64;
        while (r < g_size) r *= 4;
        return r;
    }
    constexpr float VOXEL_SCALE = 1.0f / 16.0f;   // world units a voxel: 512 voxels are 32 units
    float boxWorld() { return float(g_size) * VOXEL_SCALE; }

    // shaders/shape.sc in C++, for the first frame's shape and for --headless-check.
    float smoothMin(float a, float b, float k) {
        const float h = std::clamp(0.5f + 0.5f * (b - a) / k, 0.0f, 1.0f);
        return b + (a - b) * h - k * h * (1.0f - h);
    }
    // `p` in voxels of the box; the shape is drawn in a 128^3 frame scaled to the box (shape.sc).
    float shape(vec3 p, float t) {
        p *= 128.0f / float(g_size);
        const vec3 q = p - vec3(64.0f);
        const float wobble = 5.0f * std::sin(0.15f * q.x + 2.0f * t) * std::sin(0.13f * q.y - 1.5f * t) * std::sin(0.17f * q.z + t);
        float d = glm::length(q) - (34.0f + wobble);
        for (int k = 0; k < 3; k++) {
            const float a = 0.8f * t + float(k) * 2.0944f;
            const vec3 c(44.0f * std::cos(a), 18.0f * std::sin(1.3f * t + float(k)), 44.0f * std::sin(a));
            d = smoothMin(d, glm::length(q - c) - 11.0f, 10.0f);
        }
        return d;
    }

    // One loose chunk with a palette of eight colours (a gradient, sunset to sea), its voxels the shape at t = 0.
    // Returns the palette slots in gradient order: the materials the job's offsets index.
    std::vector<uint8_t> buildScene(projv::Scene& scene) {
        projv::ChunkHeader header;
        header.chunkID = 1;
        header.position = vec3(-0.5f * boxWorld(), 0.0f, -0.5f * boxWorld());
        header.scale = float(resolution()) * VOXEL_SCALE;
        header.voxelScale = VOXEL_SCALE;
        header.resolution = uint32_t(resolution());
        projv::Chunk chunk;
        chunk.header = header;
        chunk.alive = true;
        chunk.componentHandle = 0;
        scene.components.push_back(projv::ComponentRecord{projv::ComponentKind::Chunk, 0, -1, "internal/gpu_compute", false, {}, -1});
        projv::ComponentRecord& component = scene.components[0];
        const projv::Color colours[8] = {{250, 200, 80}, {245, 140, 60}, {225, 80, 80}, {180, 60, 130},
                                         {110, 70, 170}, {60, 100, 200}, {40, 160, 190}, {80, 210, 150}};
        std::vector<uint8_t> slots;
        for (int i = 0; i < 8; i++)
            slots.push_back(projv::utils::internMaterial(scene, component, "band " + std::to_string(i), projv::packColor(colours[i])));
        // A blob to start from (one voxel): makeGpuVoxels replaces its voxels with the dense table.
        auto brickMap = projv::utils::createVoxelBrickMap(projv::utils::computeBrickDims(resolution()));
        projv::utils::brickMapSetVoxel(*brickMap, 0, 0, 0, slots[0]);
        projv::utils::updateChunkFromBrickMap(chunk, *brickMap);
        projv::internChunkGeometry(scene, chunk, std::move(brickMap));
        scene.chunks.push_back(std::move(chunk));
        scene.looseChunks.push_back(0);
        scene.looseChunkCount = 1;
        return slots;
    }

    struct Demo {
        graphics::ComputeJob animate;
        graphics::GpuVoxels voxels;
        float time = 0.0f;
        bool paused = false;
        float distance = 1.75f * boxWorld();
        float orbit = 0.0f;
        // The log.
        double logAge = 0.0, jobMs = 0.0;
        int logFrames = 0, published = 0;
        int64_t uploaded = 0;
    };

    // The job and the copy, queued for this frame (both run before its views).
    void runJob(Demo& demo, const projv::GPUData* gpuData) {
        demo.animate.buffer(0, demo.voxels.leaves)
            .uniform("animParams", {demo.time, float(bricks().x), float(bricks().y), float(bricks().z)})
            .uniform("animScale", {128.0f / float(g_size), 0.0f, 0.0f, 0.0f})
            .run(bricks());
        if (gpuData != nullptr && graphics::publishGpuVoxels(*gpuData, demo.voxels)) demo.published++;
    }

    void startup(projv::Application& app) {
        const std::filesystem::path here = projv::core::executableDirectory();
        auto& window = app.world.ctx().emplace<graphics::RenderInstance>();
        window.initialize(1280, 720, "ProjectV GPU Compute");
        graphics::installPlatform(app, window);
        projv::ui::installUi(app, window);
        auto& scene = app.world.ctx().emplace<projv::Scene>();
        Demo& demo = app.world.ctx().emplace<Demo>();
        const std::vector<uint8_t> slots = buildScene(scene);
        demo.voxels = graphics::makeGpuVoxels(scene, 0, bricks(), slots);   // empty: the job's first frame fills it
        demo.animate = graphics::ComputeJob((here / "shaders" / "animate.spv").string());
        if (!demo.voxels.valid() || !demo.animate.valid()) {
            projv::core::error("gpu_compute: the chunk or its job did not load");
            app.closeRequested = true;
            return;
        }
        gpu::setViewName(gpu::COMPUTE_BEFORE, "gpu voxels");
        gpu::setProfiling(true);
        graphics::installBasicRenderer(app, window);
        graphics::installSceneGpu(app);
    }

    void update(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        const auto& input = app.world.ctx().get<projv::Input>();
        if (input.pressed(projv::Key::Escape)) app.closeRequested = true;
        if (input.pressed(projv::Key::Space)) demo.paused = !demo.paused;
        const float dt = app.time().unscaledDelta;
        if (!demo.paused) demo.time += dt;
        if (input.down(projv::Key::W)) demo.distance = std::max(0.4f * boxWorld(), demo.distance - 0.5f * boxWorld() * dt);
        if (input.down(projv::Key::S)) demo.distance = std::min(5.0f * boxWorld(), demo.distance + 0.5f * boxWorld() * dt);
        // The camera circles the box, a little above it.
        demo.orbit += 0.15f * dt;
        const float a = demo.orbit;
        auto& view = app.world.ctx().get<projv::CameraView>();
        const vec3 centre(0.0f, 0.5f * boxWorld(), 0.0f);
        view.position = centre + vec3(std::cos(a) * demo.distance, demo.distance * 0.35f, std::sin(a) * demo.distance);
        view.forward = glm::normalize(centre - view.position);

        // Last frame the GPU finished: the job's time, and what was uploaded.
        const gpu::FrameStats& stats = gpu::frameStats();
        for (const gpu::PassTime& p : stats.passes)
            if (p.view == gpu::COMPUTE_BEFORE) demo.jobMs += p.gpuMs;
        demo.uploaded += stats.counts.uploadBytes;
        demo.logFrames++;
        demo.logAge += dt;
        if (demo.logAge >= 1.0) {
            projv::core::info("gpu_compute: {} frames, the job and its copy {:.3f} ms a frame on the GPU, {} bytes uploaded, "
                              "{} copies into the pool", demo.logFrames, demo.jobMs / demo.logFrames, demo.uploaded, demo.published);
            demo.logAge = demo.jobMs = 0.0;
            demo.logFrames = demo.published = 0;
            demo.uploaded = 0;
        }
    }

    void render(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        runJob(demo, app.world.ctx().find<projv::GPUData>());
    }

    void shutdown(projv::Application& app) {
        Demo& demo = app.world.ctx().get<Demo>();
        demo.animate.destroy();
        graphics::destroy(demo.voxels);
    }

    // --headless-check: the job's leaves against the CPU's shape, and the pool against the leaves.
    int headlessCheck() {
        const std::filesystem::path here = projv::core::executableDirectory();
        graphics::RenderInstance ri;
        if (!ri.initializeHeadless(64, 64)) return 2;
        int failures = 0;
        auto check = [&](bool ok, const std::string& what) {
            std::printf("%s: %s\n", ok ? "ok" : "FAIL", what.c_str());
            if (!ok) failures++;
        };
        projv::Scene scene;
        const std::vector<uint8_t> slots = buildScene(scene);
        Demo demo;
        demo.voxels = graphics::makeGpuVoxels(scene, 0, bricks(), slots);   // empty: the job's first frame fills it
        demo.animate = graphics::ComputeJob((here / "shaders" / "animate.spv").string());
        graphics::ComputeJob verify((here / "shaders" / "verify.spv").string());
        check(demo.voxels.valid() && demo.animate.valid() && verify.valid(), "the chunk and the jobs load");
        if (failures) return 1;
        projv::GPUData gpuData = graphics::createTexturesForScene(scene);
        for (int i = 0; i < 3; i++) gpu::frame();   // the table into the pool
        const projv::GPUBlobRange& range = gpuData.blobRanges[size_t(demo.voxels.blob)];
        check(range.uploaded && range.uploadedLOD == 0, "the dense table is in the pool, at full detail");

        // The scene's own uploads each flush (its small tables: the cell map is sent every time), without the job...
        for (int frame = 0; frame < 2; frame++) {
            graphics::flushSceneUpdates(scene, gpuData);
            gpu::frame();
        }
        const int64_t baseline = gpu::frameStats().counts.uploadBytes;
        // ... and with it: the voxels add nothing.
        demo.time = 2.5f;
        int64_t extra = 0;
        double jobMs = 0.0;
        gpu::setViewName(gpu::COMPUTE_BEFORE, "gpu voxels");
        gpu::setProfiling(true);
        gpu::StorageBuffer got = gpu::createStorageBuffer(size_t(demo.voxels.leafCount) * 16, "verify");
        for (int frame = 0; frame < 4; frame++) {
            graphics::flushSceneUpdates(scene, gpuData);
            runJob(demo, &gpuData);
            gpu::frame();
            if (frame > 0) extra += gpu::frameStats().counts.uploadBytes - baseline;   // frame 0 zeroes `got`
            for (const gpu::PassTime& p : gpu::frameStats().passes)
                if (p.view == gpu::COMPUTE_BEFORE) jobMs = p.gpuMs;
        }
        std::printf("the job and its copy into the pool: %.3f ms on the GPU (%u bricks, %u voxels)\n", jobMs,
                    demo.voxels.leafCount, demo.voxels.leafCount * 64);
        check(demo.published == 4, "the leaves were copied into the pool every frame");
        check(extra == 0, "the job uploaded nothing beyond the scene's own " + std::to_string(baseline) +
                              " bytes a frame: " + std::to_string(extra) + " more");
        // The pool's leaves, read where the renderer reads them, and the job's own.
        const uint32_t start = range.geomTexelOffset + range.geomLeafStart;
        verify.buffer(0, got).scene(&gpuData)
            .uniform("verifyRange", {float(start >> 16), float(start & 0xFFFFu), float(demo.voxels.leafCount), 0.0f})
            .run({int(demo.voxels.leafCount), 1, 1}, graphics::ComputeWhen::AfterViews);
        const auto inPool = gpu::readback(got, 0, size_t(demo.voxels.leafCount) * 16);
        const auto written = gpu::readback(demo.voxels.leaves, 0, size_t(demo.voxels.leafCount) * 16);
        for (int i = 0; i < 10 && !(inPool.ready() && written.ready()); i++) gpu::frame();
        check(inPool.ready() && written.ready(), "both read back");
        if (inPool.ready() && written.ready()) {
            check(*inPool.get() == *written.get(), "the pool holds exactly the leaves the job wrote");
            // The job's voxels against the CPU's shape at the same time (float rounding moves a few at the surface).
            const std::vector<uint8_t>& bytes = *written.get();
            int64_t solid = 0, differ = 0;
            const ivec3 box = bricks();
            for (int z = 0; z < box.z * 4; z++)
                for (int y = 0; y < box.y * 4; y++)
                    for (int x = 0; x < box.x * 4; x++) {
                        const ivec3 v(x, y, z), brick = v / 4, l = v % 4;
                        uint32_t leaf[4];
                        std::memcpy(leaf, bytes.data() + size_t(projv::utils::denseTileLeafIndex(brick, box)) * 16, 16);
                        const uint32_t zo = uint32_t(projv::utils::computeLocalZOrder(l) & 63u);
                        const uint64_t mask = (uint64_t(leaf[0]) << 32) | leaf[1];
                        const bool gpuSolid = (mask >> (63u - zo)) & 1u;
                        const bool cpuSolid = shape(vec3(v) + 0.5f, demo.time) < 0.0f;
                        solid += cpuSolid;
                        differ += gpuSolid != cpuSolid;
                    }
            check(solid > int64_t(g_size) * g_size * g_size / 20 && differ * 1000 < solid,
                  "the job's shape is the CPU's: " + std::to_string(differ) + " of " + std::to_string(solid) + " voxels differ");
            uint32_t first[4];
            std::memcpy(first, bytes.data(), 16);
            check((first[2] & 3u) == 3u, "a leaf is a uniform leaf");
        }
        gpu::destroy(got);
        verify.destroy();
        demo.animate.destroy();
        graphics::destroy(demo.voxels);
        graphics::destroyGPUData(gpuData);
        gpu::frame();
        std::printf(failures == 0 ? "PASS\n" : "FAIL: %d\n", failures);
        return failures == 0 ? 0 : 1;
    }
}

int main(int argc, char** argv) {
    bool headless = false;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--headless-check") == 0) headless = true;
        else if (std::strcmp(argv[i], "--size") == 0 && i + 1 < argc) g_size = std::atoi(argv[++i]);
    }
    // A chunk's table must fit one page of the voxel pool (2^24 texels), with the room the pool keeps beside a blob
    // to grow into: 896^3 (11 million bricks) does; 960^3 does not.
    if (g_size < 16 || g_size % 16 != 0 || g_size > 896) {
        std::fprintf(stderr, "gpu_compute: --size takes a multiple of 16, 16 to 896\n");
        return 2;
    }
    if (headless) return headlessCheck();
    projv::ui::setCommandLine(argc, argv);
    projv::Application app;
    app.addSystem(projv::Stage::Startup, "startup", startup);
    app.addSystem(projv::Stage::Update, "gpu compute", update);
    app.addSystem(projv::Stage::Render, "gpu voxels", render, {.before = "basic renderer"});
    app.addSystem(projv::Stage::Shutdown, "shutdown", shutdown);
    app.run();
    return 0;
}
