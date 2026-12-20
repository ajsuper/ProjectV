#ifndef PROJV_GRAPHICS_COMPUTE_H
#define PROJV_GRAPHICS_COMPUTE_H

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/math.h"
#include "graphics/gpu/gpu.h"

// GPU work in code, outside a renderer folder (docs/plans/gpu-compute.md, G1): a compute shader, what it reads
// and writes, run before or after the frame's views. The versatile path; a renderer's own GPU work, which
// should travel with the renderer, is a compute pass in its folder instead.
//
//     projv::graphics::ComputeJob step("shaders/step.spv");      // its .rt.spv where the GPU has RT cores
//     step.buffer(0, particles).uniform("stepParams", {dt, count, 0, 0});
//     step.run({count, 1, 1});                                   // each frame: count invocations
//     auto sum = projv::gpu::readback(particles, 0, 16);         // ready a frame or two later
//
// Bindings are kept from run to run until changed (unlike gpu::, where they last one dispatch). The shader
// sets its own workgroup (PJV_GROUP_SIZE_X before pjv_compat.glsl; 8x8 when it says nothing); run() takes a
// count of invocations and works out the groups.
namespace projv {
    struct GPUData;
}

namespace projv::graphics {
    enum class ComputeWhen : uint8_t {
        BeforeViews,   // before every view this frame: what the renderer then draws sees its writes
        AfterViews,    // after every view, before readbacks: reads what the frame drew
    };

    class ComputeJob {
    public:
        ComputeJob() = default;
        // Loads `spvPath` (graphics::loadShader: the RT variant where the device has ray queries).
        explicit ComputeJob(const std::string& spvPath);
        // From a compute shader already loaded (graphics::loadEngineShader: the engine's own); takes it.
        explicit ComputeJob(gpu::Shader computeShader);
        ~ComputeJob();
        ComputeJob(ComputeJob&& other) noexcept;
        ComputeJob& operator=(ComputeJob&& other) noexcept;
        ComputeJob(const ComputeJob&) = delete;
        ComputeJob& operator=(const ComputeJob&) = delete;

        bool valid() const { return program_.valid(); }
        std::array<uint32_t, 3> groupSize() const;
        gpu::Program program() const { return program_; }

        // Storage buffer `slot` (the shader's PJV_BUFFER(slot)), 0..7.
        ComputeJob& buffer(uint8_t slot, gpu::StorageBuffer buffer);
        // Storage image `slot` (PJV_OUTPUT(slot, ...)), a texture made Storage, 0..7.
        ComputeJob& image(uint8_t slot, gpu::Texture texture);
        // A sampled texture at stage `stage` (SAMPLER2D(name, stage)), 0..8: 9-15 are the scene's (scene()).
        ComputeJob& texture(uint8_t stage, gpu::Texture texture);
        // A uniform the shader declares (`uniform vec4 name;`), set at each run. Mat4s and arrays: `values`.
        ComputeJob& uniform(std::string_view name, const core::vec4& value);
        ComputeJob& uniform(std::string_view name, gpu::UniformType type, std::span<const float> values, uint16_t count = 1);
        // The scene's data, for a shader that includes pjv_scene.sc (stages 9-15, and its ray scene).
        ComputeJob& scene(const GPUData* gpuData);

        // Queues the job this frame over `invocations` (rounded up to whole groups).
        void run(core::ivec3 invocations, ComputeWhen when = ComputeWhen::BeforeViews);
        // ... in `groups` workgroups.
        void runGroups(core::ivec3 groups, ComputeWhen when = ComputeWhen::BeforeViews);
        // ... its group counts the three uints at `offset` in `args`, written by an earlier dispatch.
        void runIndirect(gpu::StorageBuffer args, size_t offset = 0, ComputeWhen when = ComputeWhen::BeforeViews);

        // Frees the program and the uniforms it made (the destructor does). Buffers and textures are the caller's.
        void destroy();

    private:
        void bind();
        struct UniformValue {
            gpu::Uniform handle;
            uint16_t count = 1;
            std::vector<float> values;
        };
        gpu::Program program_;
        std::array<gpu::StorageBuffer, 8> buffers_{};
        std::array<gpu::Texture, 8> images_{};
        std::array<gpu::Texture, 9> textures_{};
        std::vector<UniformValue> uniforms_;
        const GPUData* scene_ = nullptr;
    };
}

#endif
