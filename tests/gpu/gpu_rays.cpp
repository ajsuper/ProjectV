// projv_gpu_rays: the ray-query check (docs/plans/ray-queries.md, Q1). Builds two bottom levels of boxes and a
// top level of three instances of them through gpu::, casts a ray a texel at them in a compute shader
// (rays/rays.comp), reads the hits back and compares them with the same rays cast on the CPU. Then takes an
// instance out of the scene and checks it is gone from the next frames' hits.
//
// Ray queries are on where the device has them (PROJV_RAY_QUERY=1 asks, to be sure). A device without them skips (77).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "core/log.h"
#include "graphics/gpu/gpu.h"
#include "graphics/render_instance.h"
#include "set_environment.h"

namespace {
    namespace gpu = projv::gpu;
    using projv::core::vec3;

    constexpr int GRID_SIZE = 64;
    constexpr gpu::ViewId VIEW = 10;
    constexpr int SKIP = 77;

    struct Box {
        vec3 minimum, maximum;
    };
    // The first bottom level's boxes, then the second's: as rays.comp has them.
    const Box BOXES[3] = {{vec3(0, 0, 0), vec3(1, 1, 1)}, {vec3(2, 0, 0), vec3(3, 1, 2)}, {vec3(0, 0, 0), vec3(1, 1, 1)}};

    struct Placed {
        int level;       // 0: boxes 0 and 1; 1: box 2
        vec3 offset;
        float scale;
    };
    const Placed PLACED[3] = {{0, vec3(0, 0, 0), 1.0f}, {1, vec3(4, 4, 0), 2.0f}, {0, vec3(0, 3, 3), 1.0f}};

    struct Hit {
        uint32_t instance = 0;   // its place in the instance list + 1; 0: none
        uint32_t box = 0;
        float t = 0.0f;
    };

    // The nearest box a texel's ray reaches, of the instances `live` names.
    Hit expected(int x, int y, const bool live[3]) {
        const vec3 origin(-2.0f + (float(x) + 0.5f) * (10.0f / 64.0f), -2.0f + (float(y) + 0.5f) * (10.0f / 64.0f), 10.0f);
        Hit best;
        float nearest = 1e30f;
        uint32_t position = 0;   // an instance's id is its place in the list: taking one out renumbers those after it
        for (int i = 0; i < 3; i++) {
            if (!live[i]) continue;
            position++;
            const Placed& p = PLACED[i];
            const int first = p.level == 0 ? 0 : 2, last = p.level == 0 ? 1 : 2;
            for (int b = first; b <= last; b++) {
                const vec3 lo = BOXES[b].minimum * p.scale + p.offset, hi = BOXES[b].maximum * p.scale + p.offset;
                if (origin.x < lo.x || origin.x > hi.x || origin.y < lo.y || origin.y > hi.y) continue;
                const float t = origin.z - hi.z;   // straight down -z
                if (t >= 0.0f && t < nearest) {
                    nearest = t;
                    best = {position, uint32_t(b), t};
                }
            }
        }
        return best;
    }

    std::vector<uint8_t> readFile(const char* path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
}

int main(int argc, char** argv) {
    if (!std::getenv("PROJV_RAY_QUERY")) setEnvironment("PROJV_RAY_QUERY", "1");
    const char* shaderPath = argc > 1 ? argv[1] : "rays.spv";
    projv::graphics::RenderInstance ri;
    if (!ri.initializeHeadless(GRID_SIZE, GRID_SIZE)) return 2;
    if (!gpu::caps().rayQuery) {
        std::printf("SKIP: this device has no ray queries\n");
        return SKIP;
    }
    const std::vector<uint8_t> spirv = readFile(shaderPath);
    const gpu::Program program = gpu::createComputeProgram(gpu::createShader(spirv, "rays.comp"), true);
    if (!program.valid()) {
        std::printf("FAIL: %s did not load\n", shaderPath);
        return 1;
    }

    gpu::RayBox first[2], second[1];
    for (int b = 0; b < 2; b++) first[b] = {BOXES[b].minimum, BOXES[b].maximum};
    second[0] = {BOXES[2].minimum, BOXES[2].maximum};
    const gpu::RayBoxes levels[2] = {gpu::createRayBoxes(first), gpu::createRayBoxes(second)};
    const gpu::RayScene scene = gpu::createRayScene();
    auto instances = [&](const bool live[3]) {
        std::vector<gpu::RayInstance> out;
        for (int i = 0; i < 3; i++) {
            if (!live[i]) continue;
            const Placed& p = PLACED[i];
            gpu::RayInstance in;
            const float m[12] = {p.scale, 0, 0, p.offset.x, 0, p.scale, 0, p.offset.y, 0, 0, p.scale, p.offset.z};
            std::memcpy(in.transform, m, sizeof(m));
            in.customIndex = uint32_t(p.level + 1);
            in.boxes = levels[p.level];
            out.push_back(in);
        }
        return out;
    };
    const gpu::Texture hits = gpu::createTexture({.width = GRID_SIZE, .height = GRID_SIZE, .format = gpu::Format::RGBA32U, .flags = gpu::Storage});
    const gpu::Texture copy = gpu::createTexture({.width = GRID_SIZE, .height = GRID_SIZE, .format = gpu::Format::RGBA32U,
                                                  .flags = gpu::ReadBack | gpu::CopyDst});

    int failures = 0;
    const bool all[3] = {true, true, true}, twoGone[3] = {true, false, true};
    for (const bool* live : {all, twoGone}) {
        const std::vector<gpu::RayInstance> placed = instances(live);
        gpu::updateRayScene(scene, placed);
        for (int frame = 0; frame < 3; frame++) {
            gpu::setRayScene(scene);
            gpu::setImage(0, hits);
            gpu::dispatch(VIEW, program, GRID_SIZE / 8, GRID_SIZE / 8);
            if (frame == 2) gpu::copyTexture(VIEW, copy, 0, 0, 0, hits);
            gpu::touch(VIEW);
            gpu::frame();
        }
        const gpu::Pending<gpu::Image> read = gpu::readback(copy);
        for (int i = 0; i < 8 && !read.ready() && !read.failed(); i++) gpu::frame();
        if (!read.ready() || read.get()->texels.size() != size_t(GRID_SIZE) * GRID_SIZE * 16) {
            std::printf("FAIL: the hits were not read back\n");
            return 1;
        }
        const std::vector<uint8_t>& texels = read.get()->texels;
        int hitCount = 0, wrong = 0;
        for (int y = 0; y < GRID_SIZE; y++)
            for (int x = 0; x < GRID_SIZE; x++) {
                uint32_t got[4];
                std::memcpy(got, texels.data() + (size_t(y) * GRID_SIZE + x) * 16, 16);
                float t;
                std::memcpy(&t, &got[2], 4);
                const Hit want = expected(x, y, live);
                const bool same = got[0] == want.instance && (want.instance == 0 || (got[1] == want.box && std::fabs(t - want.t) < 1e-4f));
                if (want.instance != 0) hitCount++;
                if (!same && wrong++ < 5)
                    std::printf("  texel %d,%d: got instance %u box %u t %.5f, expected %u %u %.5f\n", x, y, got[0], got[1], t,
                                want.instance, want.box, want.t);
            }
        std::printf("%s: %d of %d texels hit, %d wrong\n", live == all ? "three instances" : "the second taken out", hitCount,
                    GRID_SIZE * GRID_SIZE, wrong);
        failures += wrong;
    }

    gpu::destroy(copy);
    gpu::destroy(hits);
    gpu::destroy(scene);
    for (gpu::RayBoxes l : levels) gpu::destroy(l);
    gpu::destroy(program);
    std::printf(failures == 0 ? "PASS\n" : "FAIL\n");
    return failures == 0 ? 0 : 1;
}
