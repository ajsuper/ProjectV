// projv_gpu_check: draws one renderer, headless, on a fixed scene from a fixed camera, and compares the
// frame with a committed reference (docs/plans/vulkan-backend.md, D13 and V3.4). `ctest --preset gpu`
// runs it for each renderer it knows; `--write` makes the reference instead (the references were made
// on bgfx while it lasted, and the Vulkan backend still matches them).
//
//   projv_gpu_check <basic|basic-scaled|basic-compute|compaction|fast|pt-reference|voxel> [--compare ref.tga] [--write ref.tga] [--out got.tga]
//
// Run from the folder the renderer is staged in (its resources.json names its shaders relative to it):
// the renderer gallery's build folder for fast and pt-reference, Voxel Mayhem's for voxel, tests/gpu for
// basic-compute and compaction (basic as compute passes, drawn with basic's uniforms and matched against its reference); basic
// is the library's own, and basic-scaled the same at half the render scale, rebuilt. It draws FRAMES frames: the first ones at RESIZE_FROM, the rest at FRAME_SIZE, so the renderer's
// relative targets are made, then resized (the camera counts as moved on the frame after, as a resize
// in a program restarts the histories). Exit 0: matches (or written); 1: differs; 2: could not draw.
//
// --pool checks the voxel pool as it fills and empties (docs/plans/vulkan-backend.md V4): its pages squeezed
// (PROJV_POOL_TEST_PAGE_TEXELS) so that each of POOL_EXTRAS chunks out of view takes a page of its own, the
// chunks are added after the first build and deleted a few frames later, and the frame must still match. On
// sparse banks the pool must have grown a page at a time and given those pages back; elsewhere, grown by copy.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "core/log.h"
#include "core/math.h"
#include "core/world.h"
#include "graphics/basic_renderer.h"
#include "graphics/camera.h"
#include "graphics/disk_io.h"
#include "graphics/engine_shaders.h"
#include "graphics/gpu/gpu.h"
#include "graphics/gpu_interface.h"
#include "graphics/manage_resources.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"
#include "imgdiff.h"
#include "set_environment.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_query.h"
#include "utils/voxel_management.h"
#include "voxel_renderer.h"

namespace {
    using projv::core::ivec2;
    using projv::core::vec2;
    using projv::core::vec3;
    using projv::core::vec4;

    constexpr ivec2 FRAME_SIZE{256, 144};
    constexpr ivec2 RESIZE_FROM{320, 180};
    constexpr int FRAMES = 12;
    constexpr int RESIZE_AT = 3;   // frames before it are drawn at RESIZE_FROM
    constexpr projv::gpu::ViewId READ_VIEW = 250;

    constexpr int RES = 64;
    constexpr float VOXEL = 0.25f;   // world units a voxel: the chunk is 16 across

    // A chunk of its own component at `position`, its voxels and materials from `fill`.
    template <typename Fill>
    projv::ComponentHandle addChunk(projv::Scene& scene, vec3 position, const std::string& name, Fill fill) {
        const projv::ComponentHandle handle = projv::ComponentHandle(scene.components.size());
        projv::ChunkHeader header;
        header.chunkID = uint32_t(scene.chunks.size() + 1);
        header.position = position;
        header.scale = RES * VOXEL;
        header.voxelScale = VOXEL;
        header.resolution = RES;
        header.rotation = projv::core::quat(1.0f, 0.0f, 0.0f, 0.0f);
        projv::Chunk chunk;
        chunk.header = header;
        chunk.requestedLOD = 0;
        chunk.alive = true;
        chunk.componentHandle = handle;
        chunk.headerDirty = true;
        scene.components.push_back(projv::ComponentRecord{projv::ComponentKind::Chunk, uint32_t(scene.chunks.size()), -1, name, false, {}, -1});
        projv::ComponentRecord& component = scene.components.back();
        auto bricks = projv::utils::createVoxelBrickMap(projv::utils::computeBrickDims(RES));
        fill(scene, component, *bricks);
        projv::utils::updateChunkFromBrickMap(chunk, *bricks);
        std::vector<uint8_t> materials;
        projv::utils::bakeMaterialsFromBrickMap(chunk.geometryData, materials, *bricks);
        const int32_t blob = projv::internChunkGeometry(scene, chunk, std::move(bricks));
        if (blob >= 0 && size_t(blob) < scene.geometryPool.size()) projv::utils::setBlobTreeMaterials(scene.geometryPool[blob], std::move(materials));
        scene.looseChunks.push_back(uint32_t(scene.chunks.size()));
        scene.looseChunkCount = uint32_t(scene.looseChunks.size());
        scene.chunks.push_back(std::move(chunk));
        return handle;
    }

    // A floor in two tones, a hollow sphere opened on the camera's side, a pillar and a block: direct
    // light, shadow, occlusion and a lit interior, each a few pixels wide at 256x144.
    void fillCheckScene(projv::Scene& scene, projv::ComponentRecord& component, projv::VoxelBrickMap& bricks) {
        const uint8_t light = projv::utils::internMaterial(scene, component, "light", projv::packColor({200, 196, 186}));
        const uint8_t dark = projv::utils::internMaterial(scene, component, "dark", projv::packColor({110, 112, 118}));
        const uint8_t red = projv::utils::internMaterial(scene, component, "red", projv::packColor({205, 70, 55}));
        const uint8_t blue = projv::utils::internMaterial(scene, component, "blue", projv::packColor({60, 110, 210}));
        const uint8_t white = projv::utils::internMaterial(scene, component, "white", projv::packColor({235, 235, 230}));

        for (int z = 0; z < RES; z++)
            for (int x = 0; x < RES; x++)
                for (int y = 0; y < 3; y++) projv::utils::brickMapSetVoxel(bricks, x, y, z, ((x / 8 + z / 8) & 1) ? light : dark);
        for (int z = 0; z < RES; z++)
            for (int y = 3; y < RES; y++)
                for (int x = 0; x < RES; x++) {
                    const float dx = float(x) - 34.0f, dy = float(y) - 17.0f, dz = float(z) - 36.0f;
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d < 14.0f && d > 12.0f && !(dz < -4.0f && dy > -2.0f && dx < 4.0f)) projv::utils::brickMapSetVoxel(bricks, x, y, z, white);
                    if (x >= 8 && x < 14 && z >= 44 && z < 50 && y < 34) projv::utils::brickMapSetVoxel(bricks, x, y, z, blue);
                    if (x >= 46 && x < 58 && z >= 8 && z < 20 && y < 11) projv::utils::brickMapSetVoxel(bricks, x, y, z, red);
                }
    }

    projv::Scene buildScene() {
        projv::Scene scene;
        addChunk(scene, vec3(0.0f), "internal/gpu_check", fillCheckScene);
        return scene;
    }

    // The pool check's chunks: far behind the camera, each a different speckle of two materials, so no two
    // share a blob and every brick has a leaf.
    constexpr int POOL_EXTRAS = 6;
    constexpr int POOL_ADD_AT = 1, POOL_DELETE_AT = 5, POOL_FRAMES = 80;   // the pool gives a page back after 60 empty flushes
    constexpr uint32_t POOL_PAGE_TEXELS = 12288;   // a chunk's materials (about 11,000 texels, padded) fill one
    void fillSpeckle(projv::Scene& scene, projv::ComponentRecord& component, projv::VoxelBrickMap& bricks, uint32_t seed) {
        const uint8_t a = projv::utils::internMaterial(scene, component, "a", projv::packColor({90, 160, 90}));
        const uint8_t b = projv::utils::internMaterial(scene, component, "b", projv::packColor({160, 90, 90}));
        for (int z = 0; z < RES; z++)
            for (int y = 0; y < RES; y++)
                for (int x = 0; x < RES; x++) {
                    uint32_t h = (uint32_t(x) * 73856093u) ^ (uint32_t(y) * 19349663u) ^ (uint32_t(z) * 83492791u) ^ (seed * 2654435761u);
                    h ^= h >> 13;
                    h *= 0x5bd1e995u;
                    h ^= h >> 15;
                    if (h & 1u) projv::utils::brickMapSetVoxel(bricks, x, y, z, (h & 2u) ? a : b);
                }
    }

    const vec3 EYE{17.5f, 7.0f, -3.0f};
    const vec3 AT{7.0f, 3.0f, 9.0f};
    const vec3 SUN = glm::normalize(vec3(0.45f, 0.75f, -0.5f));

    float halton(int index, int base) {
        float f = 1.0f, r = 0.0f;
        for (; index > 0; index /= base) {
            f /= float(base);
            r += f * float(index % base);
        }
        return r;
    }

    // The renderer gallery's uniforms for fast and pt-reference (examples/30-renderers/main.cpp), at their
    // defaults: the window, the frame, the sun, and each one's settings.
    void galleryUniforms(const std::string& name, const std::shared_ptr<projv::ConstructedRenderer>& r, int frame, bool moved,
                         int lastMoved, ivec2 size) {
        using projv::graphics::setUniformToValue;
        projv::CameraView camera;
        camera.position = EYE;
        camera.forward = glm::normalize(AT - EYE);
        projv::graphics::setCamera(*r, camera);
        setUniformToValue(r, "windowRes", vec2(size));
        setUniformToValue(r, "frameCount", vec4(float(frame), moved ? 1.0f : 0.0f, float(lastMoved), 0.0f));
        setUniformToValue(r, "texelSize", vec2(1.0f / float(size.x), 1.0f / float(size.y)));
        setUniformToValue(r, "sunDir", vec4(SUN, 0.0f));
        if (name == "fast") {
            setUniformToValue(r, "fastSettings", vec4(4.0f, 1.0f, 2.0f, 1.0f));
            const int phase = frame % 16 + 1;
            setUniformToValue(r, "jitterParams", vec4(halton(phase, 2) - 0.5f, halton(phase, 3) - 0.5f, 0.0f, 0.0f));
            setUniformToValue(r, "renderParams", vec4(0.0f));
            setUniformToValue(r, "fastTemporal", vec4(64.0f, moved ? 1.0f : 0.0f, 0.0f, 0.0f));
        } else {
            const int bounces = 2;   // restir_pt::PATH_BOUNCES
            setUniformToValue(r, "ptSettings", vec4(float(2 * (bounces + 1)), VOXEL * 0.05f, float(bounces), 0.0f));
        }
    }

    bool writeTga(const std::string& path, const std::vector<uint8_t>& rgba, ivec2 size) {
        std::FILE* file = std::fopen(path.c_str(), "wb");
        if (file == nullptr) return false;
        uint8_t header[18] = {};
        header[2] = 2;   // uncompressed true colour
        header[12] = uint8_t(size.x & 0xff);
        header[13] = uint8_t(size.x >> 8);
        header[14] = uint8_t(size.y & 0xff);
        header[15] = uint8_t(size.y >> 8);
        header[16] = 24;
        header[17] = 0x20;   // row 0 at the top
        std::fwrite(header, 1, sizeof(header), file);
        std::vector<uint8_t> bgr(size_t(size.x) * size.y * 3);
        for (size_t p = 0; p < size_t(size.x) * size.y; p++) {
            bgr[p * 3 + 0] = rgba[p * 4 + 2];
            bgr[p * 3 + 1] = rgba[p * 4 + 1];
            bgr[p * 3 + 2] = rgba[p * 4 + 0];
        }
        std::fwrite(bgr.data(), 1, bgr.size(), file);
        return std::fclose(file) == 0;
    }

    int usage() {
        std::fprintf(stderr, "usage: projv_gpu_check <basic|basic-scaled|basic-compute|compaction|fast|pt-reference|voxel> [--pool] [--compare ref.tga] [--write ref.tga] [--out got.tga]\n");
        return 2;
    }
}

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const std::string name = argv[1];
    std::string compare, write, out;
    bool pool = false;
    for (int i = 2; i < argc; i += 2) {
        const std::string flag = argv[i];
        if (flag == "--pool") {
            pool = true;
            i--;
            continue;
        }
        if (i + 1 >= argc) return usage();
        if (flag == "--compare") compare = argv[i + 1];
        else if (flag == "--write") write = argv[i + 1];
        else if (flag == "--out") out = argv[i + 1];
        else return usage();
    }
    if (name != "basic" && name != "basic-scaled" && name != "basic-compute" && name != "compaction" && name != "fast" && name != "pt-reference" && name != "voxel") return usage();
    if (pool) setEnvironment("PROJV_POOL_TEST_PAGE_TEXELS", std::to_string(POOL_PAGE_TEXELS).c_str());
    const int frames = pool ? POOL_FRAMES : FRAMES;

    projv::graphics::RenderInstance ri;
    if (!ri.initializeHeadless(FRAME_SIZE.x, FRAME_SIZE.y)) return 2;
    int result = 2;
    {
        projv::World world;
        projv::Scene& scene = world.ctx().emplace<projv::Scene>(buildScene());   // the voxel renderer's poses read it there
        projv::GPUData gpuData = projv::graphics::createTexturesForScene(scene);

        std::shared_ptr<projv::ConstructedRenderer> renderer;
        if (name == "basic" || name == "basic-scaled") {
            renderer = projv::graphics::createBasicRenderer(false, name == "basic-scaled" ? 0.5f : 1.0f);
            if (renderer) ri.setActiveRenderer(renderer);
        } else if (name == "voxel") {
            voxel_renderer::install(world, ri, std::filesystem::current_path());
            world.ctx().get<voxel_renderer::View>().finestVoxel = VOXEL;
            world.ctx().get<voxel_renderer::View>().hazeRadius = 40.0f;
            renderer = ri.getActiveRenderer();
        } else {
            ri.addRendererSpecification(1, projv::graphics::loadRendererSpecification("./renderers/" + name + "/"));
            renderer = projv::graphics::constructRendererSpecification(ri.getRendererSpecification(1),
                                                                       projv::graphics::loadEngineShader("vs_quad"));
            ri.setActiveRenderer(renderer);
        }
        if (!renderer || renderer->dependencyGraph.empty()) {
            projv::core::error("gpu_check: the {} renderer did not load (run from the folder it is staged in)", name);
        } else {
            projv::gpu::Texture colour, readback;
            projv::gpu::Target target;
            ivec2 size{0, 0};
            int lastMoved = 0;
            std::vector<projv::ComponentHandle> extras;
            projv::VoxelMemoryStats filled;
            bool poolOk = true;
            for (int frame = 0; frame < frames; frame++) {
                if (pool && frame == POOL_ADD_AT)
                    for (int i = 0; i < POOL_EXTRAS; i++)
                        extras.push_back(addChunk(scene, vec3(-200.0f - 20.0f * float(i), 0.0f, -200.0f), "internal/pool_" + std::to_string(i),
                                                  [i](projv::Scene& s, projv::ComponentRecord& c, projv::VoxelBrickMap& b) { fillSpeckle(s, c, b, uint32_t(i + 1)); }));
                if (pool && frame == POOL_DELETE_AT) {
                    filled = projv::graphics::voxelMemoryStats(gpuData);
                    for (projv::ComponentHandle h : extras) projv::utils::deleteComponent(scene, h);
                }
                const ivec2 want = frame < RESIZE_AT ? RESIZE_FROM : FRAME_SIZE;
                const bool resized = want != size;
                if (resized) {
                    projv::gpu::destroy(target);
                    colour = projv::gpu::createTexture({.width = want.x, .height = want.y, .format = projv::gpu::Format::RGBA8,
                                                        .flags = projv::gpu::RenderTarget | projv::gpu::SampleClamp});
                    target = projv::gpu::createTarget(std::span(&colour, 1), true);
                    size = want;
                    lastMoved = frame;
                }
                projv::graphics::flushSceneUpdates(scene, gpuData);
                if (name == "basic" || name == "basic-scaled" || name == "basic-compute" || name == "compaction") {
                    projv::CameraView camera;
                    camera.position = EYE;
                    camera.forward = glm::normalize(AT - EYE);
                    projv::graphics::setCamera(*renderer, camera);
                    projv::graphics::setBasicRendererUniforms(renderer);
                } else if (name == "voxel") {
                    // A resize restarts the TAA's history, as a camera move does: the camera is nudged for it.
                    voxel_renderer::upload(world, renderer, resized && frame > 0 ? EYE + vec3(0.001f) : EYE, glm::normalize(AT - EYE));
                } else {
                    galleryUniforms(name, renderer, frame, resized, lastMoved, size);
                }
                projv::graphics::updateUniforms(renderer->resources.uniformHandles, renderer->resources.uniformValues);
                const ivec2 targets = projv::graphics::renderTargetSize(size, renderer->renderScale);
                projv::graphics::resizeRenderTargets(renderer->resources.textures, renderer->resources.framebuffers, targets.x, targets.y);
                ri.setFrameOutput(target, {});
                projv::graphics::performRenderPasses(true, renderer, ri, size.x, size.y, projv::core::mat4(1.0f), projv::core::mat4(1.0f), &gpuData);
                ri.clearFrameOutput();
                projv::graphics::endFrame(ri, size);
            }

            readback = projv::gpu::createTexture({.width = FRAME_SIZE.x, .height = FRAME_SIZE.y, .format = projv::gpu::Format::RGBA8,
                                                  .flags = projv::gpu::ReadBack | projv::gpu::CopyDst});
            projv::gpu::copyTexture(READ_VIEW, readback, 0, 0, 0, colour);
            projv::gpu::touch(READ_VIEW);
            // D9: the readback is handed back a frame or two later, and nothing waits for it before then.
            const projv::gpu::Pending<projv::gpu::Image> read = projv::gpu::readback(readback);
            int framesToRead = 0;
            while (!read.ready() && !read.failed() && framesToRead < 8) {
                projv::gpu::frame();
                framesToRead++;
            }
            std::vector<uint8_t> pixels(size_t(FRAME_SIZE.x) * FRAME_SIZE.y * 4, 0);
            bool readOk = read.ready() && read.get()->texels.size() == pixels.size();
            if (readOk) pixels = read.get()->texels;
            else std::printf("FAIL readback: %s after %d frames\n", read.failed() ? "failed" : "not ready", framesToRead);
            projv::gpu::destroy(readback);
            projv::gpu::destroy(target);

            if (pool) {
                // Filled: a page or more for each chunk, given memory as they came (sparse) or grown by copy; emptied:
                // back to a page a bank, given back (sparse only: elsewhere a bank keeps what it grew to).
                const projv::VoxelMemoryStats emptied = projv::graphics::voxelMemoryStats(gpuData);
                const uint32_t pagesFilled = filled.pages[0] + filled.pages[1], pagesEmptied = emptied.pages[0] + emptied.pages[1];
                std::printf("pool (%s): %u pages filled, %u emptied; %u given memory, %u given back, %u grown by copy, %u repacks\n",
                            emptied.sparse ? "sparse" : "copied", pagesFilled, pagesEmptied, emptied.commits, emptied.releases,
                            emptied.grows, emptied.repacks);
                poolOk = pagesFilled >= uint32_t(POOL_EXTRAS) && emptied.repacks == 0 &&
                         (emptied.sparse ? emptied.grows == 0 && emptied.commits >= uint32_t(POOL_EXTRAS) && pagesEmptied == 2 &&
                                               emptied.releases == pagesFilled - 2
                                         : emptied.grows > 0);
                if (!poolOk) std::printf("FAIL pool: not as expected\n");
            }

            result = poolOk && readOk ? 0 : 1;
            if (!out.empty() && !writeTga(out, pixels, FRAME_SIZE)) projv::core::error("gpu_check: cannot write {}", out);
            if (!write.empty()) {
                if (writeTga(write, pixels, FRAME_SIZE)) projv::core::info("gpu_check: wrote {} ({})", write, projv::gpu::caps().rendererName);
                else result = 2;
            }
            if (!compare.empty()) {
                int w = 0, h = 0, channels = 0;
                uint8_t* ref = stbi_load(compare.c_str(), &w, &h, &channels, 4);
                if (ref == nullptr || w != FRAME_SIZE.x || h != FRAME_SIZE.y) {
                    projv::core::error("gpu_check: no {}x{} reference at {}", FRAME_SIZE.x, FRAME_SIZE.y, compare);
                    result = 2;
                } else {
                    const projv::imgdiff::Result r =
                        projv::imgdiff::compare(std::span(ref, size_t(w) * h * 4), pixels, size_t(w) * h, 4);
                    std::printf("%s %s: mean %.4f%%, over 2/255 %.4f%% of pixels, largest %d/255 (%s)\n", r.pass ? "pass" : "FAIL",
                                name.c_str(), r.meanAbsolute * 100.0, r.overFraction * 100.0, r.largest,
                                projv::gpu::caps().rendererName.c_str());
                    result = r.pass && poolOk && readOk ? 0 : 1;
                }
                if (ref != nullptr) stbi_image_free(ref);
            }
        }
        renderer.reset();
        ri.setActiveRenderer(nullptr);
        projv::graphics::destroyGPUData(gpuData);
    }
    ri.shutdown();
    return result;
}
