#include "graphics/compute.h"

#include <algorithm>

#include "core/log.h"
#include "data_structures/gpuData.h"
#include "graphics/disk_io.h"

namespace projv::graphics {
    ComputeJob::ComputeJob(const std::string& spvPath) {
        gpu::Shader shader = loadShader(spvPath);
        if (!shader.valid()) return;
        program_ = gpu::createComputeProgram(shader, true);
        if (!program_.valid()) core::error("ComputeJob: {} is not a compute shader", spvPath);
    }

    ComputeJob::ComputeJob(gpu::Shader computeShader) {
        if (!computeShader.valid()) return;
        program_ = gpu::createComputeProgram(computeShader, true);
        if (!program_.valid()) core::error("ComputeJob: not a compute shader");
    }

    ComputeJob::~ComputeJob() { destroy(); }

    ComputeJob::ComputeJob(ComputeJob&& other) noexcept { *this = std::move(other); }

    ComputeJob& ComputeJob::operator=(ComputeJob&& other) noexcept {
        if (this == &other) return *this;
        destroy();
        program_ = other.program_;
        buffers_ = other.buffers_;
        images_ = other.images_;
        textures_ = other.textures_;
        uniforms_ = std::move(other.uniforms_);
        scene_ = other.scene_;
        other.program_ = {};
        other.uniforms_.clear();
        other.scene_ = nullptr;
        return *this;
    }

    std::array<uint32_t, 3> ComputeJob::groupSize() const { return gpu::groupSize(program_); }

    ComputeJob& ComputeJob::buffer(uint8_t slot, gpu::StorageBuffer buffer) {
        if (slot < buffers_.size()) buffers_[slot] = buffer;
        return *this;
    }

    ComputeJob& ComputeJob::image(uint8_t slot, gpu::Texture texture) {
        if (slot < images_.size()) images_[slot] = texture;
        return *this;
    }

    ComputeJob& ComputeJob::texture(uint8_t stage, gpu::Texture texture) {
        if (stage < textures_.size()) textures_[stage] = texture;
        else core::error("ComputeJob: sampler stage {} is the scene's (9-15): use 0-8", stage);
        return *this;
    }

    ComputeJob& ComputeJob::uniform(std::string_view name, const core::vec4& value) {
        const float v[4] = {value.x, value.y, value.z, value.w};
        return uniform(name, gpu::UniformType::Vec4, v, 1);
    }

    ComputeJob& ComputeJob::uniform(std::string_view name, gpu::UniformType type, std::span<const float> values, uint16_t count) {
        for (UniformValue& u : uniforms_)
            if (gpu::uniformInfo(u.handle).name == name) {
                u.values.assign(values.begin(), values.end());
                u.count = count;
                return *this;
            }
        UniformValue u;
        u.handle = gpu::createUniform(name, type, count);
        u.count = count;
        u.values.assign(values.begin(), values.end());
        uniforms_.push_back(std::move(u));
        return *this;
    }

    ComputeJob& ComputeJob::scene(const GPUData* gpuData) {
        scene_ = gpuData;
        return *this;
    }

    void ComputeJob::bind() {
        for (uint8_t i = 0; i < buffers_.size(); i++)
            if (buffers_[i].valid()) gpu::setStorageBuffer(i, buffers_[i]);
        for (uint8_t i = 0; i < images_.size(); i++)
            if (images_[i].valid()) gpu::setImage(i, images_[i]);
        for (uint8_t i = 0; i < textures_.size(); i++)
            if (textures_[i].valid()) gpu::setTexture(i, {}, textures_[i]);
        if (scene_ != nullptr) {
            // The stages perform_renderer binds a pass's scene at (pjv_scene.sc's samplers).
            gpu::setTexture(14, {}, scene_->voxelBanks[GPU_POOL_GEOMETRY]);
            gpu::setTexture(9, {}, scene_->voxelBanks[GPU_POOL_MATERIALS]);
            gpu::setTexture(10, {}, scene_->materialPaletteTexture);
            gpu::setTexture(15, {}, scene_->headerTexture);
            gpu::setTexture(12, {}, scene_->gridInfoTexture);
            gpu::setTexture(13, {}, scene_->cellMapTexture);
            gpu::setTexture(11, {}, scene_->looseListTexture);
            if (scene_->rayScene.valid()) gpu::setRayScene(scene_->rayScene);
        }
        for (const UniformValue& u : uniforms_)
            if (!u.values.empty()) gpu::setUniform(u.handle, u.values.data(), u.count);
    }

    static gpu::ViewId slotOf(ComputeWhen when) {
        return when == ComputeWhen::BeforeViews ? gpu::COMPUTE_BEFORE : gpu::COMPUTE_AFTER;
    }

    void ComputeJob::run(core::ivec3 invocations, ComputeWhen when) {
        const std::array<uint32_t, 3> g = groupSize();
        if (g[0] == 0) return;
        core::ivec3 groups;
        for (int i = 0; i < 3; i++) groups[i] = (std::max(invocations[i], 0) + int(g[i]) - 1) / int(g[i]);
        runGroups(groups, when);
    }

    void ComputeJob::runGroups(core::ivec3 groups, ComputeWhen when) {
        if (!valid() || groups.x <= 0 || groups.y <= 0 || groups.z <= 0) return;
        bind();
        gpu::dispatch(slotOf(when), program_, uint32_t(groups.x), uint32_t(groups.y), uint32_t(groups.z));
    }

    void ComputeJob::runIndirect(gpu::StorageBuffer args, size_t offset, ComputeWhen when) {
        if (!valid()) return;
        bind();
        gpu::dispatchIndirect(slotOf(when), program_, args, offset);
    }

    void ComputeJob::destroy() {
        for (UniformValue& u : uniforms_) gpu::destroy(u.handle);
        uniforms_.clear();
        if (program_.valid()) gpu::destroy(program_);
        program_ = {};
    }
}
