// projv_gpu_compute: compute jobs outside a renderer (docs/plans/gpu-compute.md, C1). Two graphics::ComputeJobs,
// one before the views (each value scaled, groups of 64) and one after (the values summed, groups of 32x2);
// the shaders' own workgroup sizes read back; the buffers read back to the CPU and checked. Runs twice, so
// the second frame also checks the jobs see the first's writes.
#include <cstdio>
#include <cstring>
#include <numeric>
#include <vector>

#include "graphics/compute.h"
#include "graphics/gpu/gpu.h"
#include "graphics/render_instance.h"

namespace {
    namespace gpu = projv::gpu;
    using projv::graphics::ComputeJob;
    using projv::graphics::ComputeWhen;
    constexpr uint32_t COUNT = 1000;

    template <typename T>
    const T* waitFor(const gpu::Pending<T>& p) {
        for (int i = 0; i < 8 && !p.ready() && !p.failed(); i++) gpu::frame();
        return p.get();
    }
}

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "compute";
    projv::graphics::RenderInstance ri;
    if (!ri.initializeHeadless(64, 64)) return 2;
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("%s: %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) failures++;
    };

    ComputeJob scale(dir + "/scale.spv"), sum(dir + "/sum.spv");
    check(scale.valid() && sum.valid(), "the jobs load");
    if (!scale.valid() || !sum.valid()) return 1;
    const auto gs = scale.groupSize(), gm = sum.groupSize();
    check(gs[0] == 64 && gs[1] == 1 && gs[2] == 1, "scale.comp's workgroup is 64x1x1, read from its SPIR-V");
    check(gm[0] == 32 && gm[1] == 2 && gm[2] == 1, "sum.comp's workgroup is 32x2x1");

    std::vector<uint32_t> start(COUNT);
    std::iota(start.begin(), start.end(), 1u);
    const gpu::StorageBuffer values = gpu::createStorageBuffer(COUNT * 4, "values");
    const gpu::StorageBuffer total = gpu::createStorageBuffer(16, "total");
    gpu::updateStorageBuffer(values, 0, {reinterpret_cast<const uint8_t*>(start.data()), start.size() * 4});
    scale.buffer(0, values).uniform("computeScale", {3.0f, float(COUNT), 0.0f, 0.0f});
    sum.buffer(0, values).buffer(1, total).uniform("computeCount", {float(COUNT), 0.0f, 0.0f, 0.0f});

    uint64_t expectedValues = std::accumulate(start.begin(), start.end(), uint64_t(0));
    for (int pass = 1; pass <= 2; pass++) {
        const uint32_t zero[4] = {0, 0, 0, 0};
        gpu::updateStorageBuffer(total, 0, {reinterpret_cast<const uint8_t*>(zero), 16});
        // Queued after-first, to check the frame runs them in its own order, not the order asked.
        sum.runGroups({(COUNT + 63) / 64, 1, 1}, ComputeWhen::AfterViews);
        scale.run({int(COUNT), 1, 1}, ComputeWhen::BeforeViews);
        const auto readTotal = gpu::readback(total, 0, 4);
        const auto readValues = gpu::readback(values, 0, COUNT * 4);
        gpu::frame();
        expectedValues *= 3;
        const std::vector<uint8_t>* t = waitFor(readTotal);
        const std::vector<uint8_t>* v = waitFor(readValues);
        uint32_t got = 0;
        if (t != nullptr && t->size() == 4) std::memcpy(&got, t->data(), 4);
        char what[128];
        std::snprintf(what, sizeof what, "pass %d: the sum after the views is %u (expected %u)", pass, got, uint32_t(expectedValues));
        check(got == uint32_t(expectedValues), what);
        bool each = v != nullptr && v->size() == COUNT * 4;
        uint32_t factor = pass == 1 ? 3 : 9;
        for (uint32_t i = 0; each && i < COUNT; i++) {
            uint32_t x;
            std::memcpy(&x, v->data() + i * 4, 4);
            each = x == start[i] * factor;
        }
        std::snprintf(what, sizeof what, "pass %d: every value read back is %u times its start", pass, factor);
        check(each, what);
    }
    check(gpu::readback(total, 2, 4).failed(), "a readback off a 4-byte boundary is refused");

    gpu::destroy(values);
    gpu::destroy(total);
    scale.destroy();
    sum.destroy();
    gpu::frame();
    std::printf(failures == 0 ? "PASS\n" : "FAIL: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
