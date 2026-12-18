// projv_gpu_check: draws one renderer, headless, on a fixed scene from a fixed camera, and compares the
// frame with a committed reference (docs/plans/vulkan-backend.md, D13 and V3.4). `ctest --preset gpu`
// runs it for each renderer it knows; `--write` makes the reference instead, from whichever backend
// the build has (the references are the bgfx backend's while it lasts).
//
//   projv_gpu_check <basic|fast|pt-reference|voxel> [--compare ref.tga] [--write ref.tga] [--out got.tga]
//
// Run from the folder the renderer is staged in (its resources.json names its shaders relative to it):
// the renderer gallery's build folder for fast and pt-reference, Voxel Mayhem's for voxel; basic is the
// library's own. It draws FRAMES frames: the first ones at RESIZE_FROM, the rest at SIZE, so the renderer's
// relative targets are made, then resized (the camera counts as moved on the frame after, as a resize
// in a program restarts the histories). Exit 0: matches (or written); 1: differs; 2: could not draw.
#include <cmath>
#include <cstdio>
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
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/voxel_management.h"
#include "voxel_renderer.h"

namespace {
    using projv::core::ivec2;
    using projv::core::vec2;
    using projv::core::vec3;
    using projv::core::vec4;

    constexpr ivec2 SIZE{256, 144};
    constexpr ivec2 RESIZE_FROM{320, 180};
    constexpr int FRAMES = 12;
    constexpr int RESIZE_AT = 3;   // frames before it are drawn at RESIZE_FROM
    constexpr projv::gpu::ViewId READ_VIEW = 250;

    constexpr int RES = 64;
    constexpr float VOXEL = 0.25f;   // world units a voxel: the chunk is 16 across

    // A floor in two tones, a hollow sphere opened on the camera's side, a pillar and a block: direct
    // light, shadow, occlusion and a lit interior, each a few pixels wide at 256x144.
    projv::Scene buildScene() {
        projv::Scene scene;
        projv::ChunkHeader header;
        header.chunkID = 1;
        header.position = vec3(0.0f);
        header.scale = RES * VOXEL;
        header.voxelScale = VOXEL;
        header.resolution = RES;
        header.rotation = projv::core::quat(1.0f, 0.0f, 0.0f, 0.0f);
        projv::Chunk chunk;
        chunk.header = header;
        chunk.requestedLOD = 0;
        chunk.alive = true;
        chunk.componentHandle = 0;
        scene.components.push_back(projv::ComponentRecord{projv::ComponentKind::Chunk, 0, -1, "internal/gpu_check", false, {}, -1});
        projv::ComponentRecord& component = scene.components[0];
        const uint8_t light = projv::utils::internMaterial(scene, component, "light", projv::packColor({200, 196, 186}));
        const uint8_t dark = projv::utils::internMaterial(scene, component, "dark", projv::packColor({110, 112, 118}));
        const uint8_t red = projv::utils::internMaterial(scene, component, "red", projv::packColor({205, 70, 55}));
        const uint8_t blue = projv::utils::internMaterial(scene, component, "blue", projv::packColor({60, 110, 210}));
        const uint8_t white = projv::utils::internMaterial(scene, component, "white", projv::packColor({235, 235, 230}));

        auto bricks = projv::utils::createVoxelBrickMap(projv::utils::computeBrickDims(RES));
        for (int z = 0; z < RES; z++)
            for (int x = 0; x < RES; x++)
                for (int y = 0; y < 3; y++) projv::utils::brickMapSetVoxel(*bricks, x, y, z, ((x / 8 + z / 8) & 1) ? light : dark);
        for (int z = 0; z < RES; z++)
            for (int y = 3; y < RES; y++)
                for (int x = 0; x < RES; x++) {
                    const float dx = float(x) - 34.0f, dy = float(y) - 17.0f, dz = float(z) - 36.0f;
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d < 14.0f && d > 12.0f && !(dz < -4.0f && dy > -2.0f && dx < 4.0f)) projv::utils::brickMapSetVoxel(*bricks, x, y, z, white);
                    if (x >= 8 && x < 14 && z >= 44 && z < 50 && y < 34) projv::utils::brickMapSetVoxel(*bricks, x, y, z, blue);
                    if (x >= 46 && x < 58 && z >= 8 && z < 20 && y < 11) projv::utils::brickMapSetVoxel(*bricks, x, y, z, red);
                }
        projv::utils::updateChunkFromBrickMap(chunk, *bricks);
        std::vector<uint8_t> materials;
        projv::utils::bakeMaterialsFromBrickMap(chunk.geometryData, materials, *bricks);
        const int32_t blob = projv::internChunkGeometry(scene, chunk, std::move(bricks));
        if (blob >= 0 && size_t(blob) < scene.geometryPool.size()) projv::utils::setBlobTreeMaterials(scene.geometryPool[blob], std::move(materials));
        scene.chunks.push_back(std::move(chunk));
        scene.looseChunks.push_back(0);
        scene.looseChunkCount = 1;
        return scene;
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
        std::fprintf(stderr, "usage: projv_gpu_check <basic|fast|pt-reference|voxel> [--compare ref.tga] [--write ref.tga] [--out got.tga]\n");
        return 2;
    }
}

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const std::string name = argv[1];
    std::string compare, write, out;
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string flag = argv[i];
        if (flag == "--compare") compare = argv[i + 1];
        else if (flag == "--write") write = argv[i + 1];
        else if (flag == "--out") out = argv[i + 1];
        else return usage();
    }
    if (name != "basic" && name != "fast" && name != "pt-reference" && name != "voxel") return usage();

    projv::graphics::RenderInstance ri;
    if (!ri.initializeHeadless(SIZE.x, SIZE.y)) return 2;
    int result = 2;
    {
        projv::World world;
        projv::Scene& scene = world.ctx().emplace<projv::Scene>(buildScene());   // the voxel renderer's poses read it there
        projv::GPUData gpuData = projv::graphics::createTexturesForScene(scene);

        std::shared_ptr<projv::ConstructedRenderer> renderer;
        if (name == "basic") {
            renderer = projv::graphics::createBasicRenderer();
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
            for (int frame = 0; frame < FRAMES; frame++) {
                const ivec2 want = frame < RESIZE_AT ? RESIZE_FROM : SIZE;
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
                if (name == "basic") {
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

            readback = projv::gpu::createTexture({.width = SIZE.x, .height = SIZE.y, .format = projv::gpu::Format::RGBA8,
                                                  .flags = projv::gpu::ReadBack | projv::gpu::CopyDst});
            projv::gpu::copyTexture(READ_VIEW, readback, 0, 0, 0, colour);
            projv::gpu::touch(READ_VIEW);
            std::vector<uint8_t> pixels(size_t(SIZE.x) * SIZE.y * 4, 0);
            const uint32_t ready = projv::gpu::readTexture(readback, pixels.data());
            for (uint32_t now = projv::gpu::frame(); now < ready + 2; now = projv::gpu::frame()) {}
            projv::gpu::destroy(readback);
            projv::gpu::destroy(target);

            result = 0;
            if (!out.empty() && !writeTga(out, pixels, SIZE)) projv::core::error("gpu_check: cannot write {}", out);
            if (!write.empty()) {
                if (writeTga(write, pixels, SIZE)) projv::core::info("gpu_check: wrote {} ({})", write, projv::gpu::caps().rendererName);
                else result = 2;
            }
            if (!compare.empty()) {
                int w = 0, h = 0, channels = 0;
                uint8_t* ref = stbi_load(compare.c_str(), &w, &h, &channels, 4);
                if (ref == nullptr || w != SIZE.x || h != SIZE.y) {
                    projv::core::error("gpu_check: no {}x{} reference at {}", SIZE.x, SIZE.y, compare);
                    result = 2;
                } else {
                    const projv::imgdiff::Result r =
                        projv::imgdiff::compare(std::span(ref, size_t(w) * h * 4), pixels, size_t(w) * h, 4);
                    std::printf("%s %s: mean %.4f%%, over 2/255 %.4f%% of pixels, largest %d/255 (%s)\n", r.pass ? "pass" : "FAIL",
                                name.c_str(), r.meanAbsolute * 100.0, r.overFraction * 100.0, r.largest,
                                projv::gpu::caps().rendererName.c_str());
                    result = r.pass ? 0 : 1;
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
