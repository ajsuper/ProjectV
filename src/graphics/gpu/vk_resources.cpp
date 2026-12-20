// The Vulkan backend's resources (docs/plans/vulkan-backend.md, V1): images, targets, shaders (SPIR-V from
// projv_glslc, reflected), programs and their pipelines, uniforms, and freeing what the GPU is done with.
#include "vk_backend.h"

#include <spirv_reflect.h>

#include <algorithm>
#include <cstring>

#include "core/log.h"

namespace projv::gpu::vk {
    namespace {
        struct FormatInfo {
            Format format;
            VkFormat vk;
            uint8_t component;   // 0 float, 1 int, 2 uint: what a shader samples it as
        };
        constexpr FormatInfo FORMATS[] = {
            {Format::Unknown, VK_FORMAT_UNDEFINED, 0},
            {Format::R1, VK_FORMAT_UNDEFINED, 0},
            {Format::R8, VK_FORMAT_R8_UNORM, 0},             {Format::R8I, VK_FORMAT_R8_SINT, 1},
            {Format::R8U, VK_FORMAT_R8_UINT, 2},             {Format::R16I, VK_FORMAT_R16_SINT, 1},
            {Format::R16U, VK_FORMAT_R16_UINT, 2},           {Format::R16F, VK_FORMAT_R16_SFLOAT, 0},
            {Format::R32I, VK_FORMAT_R32_SINT, 1},           {Format::R32U, VK_FORMAT_R32_UINT, 2},
            {Format::R32F, VK_FORMAT_R32_SFLOAT, 0},
            {Format::RG8, VK_FORMAT_R8G8_UNORM, 0},          {Format::RG8I, VK_FORMAT_R8G8_SINT, 1},
            {Format::RG8U, VK_FORMAT_R8G8_UINT, 2},          {Format::RG16I, VK_FORMAT_R16G16_SINT, 1},
            {Format::RG16U, VK_FORMAT_R16G16_UINT, 2},       {Format::RG16F, VK_FORMAT_R16G16_SFLOAT, 0},
            {Format::RG32I, VK_FORMAT_R32G32_SINT, 1},       {Format::RG32U, VK_FORMAT_R32G32_UINT, 2},
            {Format::RG32F, VK_FORMAT_R32G32_SFLOAT, 0},
            {Format::RGB8I, VK_FORMAT_R8G8B8_SINT, 1},       {Format::RGB8U, VK_FORMAT_R8G8B8_UINT, 2},
            {Format::RGB10A2, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 0},
            {Format::RG11B10F, VK_FORMAT_B10G11R11_UFLOAT_PACK32, 0},
            {Format::RGBA8, VK_FORMAT_R8G8B8A8_UNORM, 0},    {Format::BGRA8, VK_FORMAT_B8G8R8A8_UNORM, 0},
            {Format::RGBA8I, VK_FORMAT_R8G8B8A8_SINT, 1},    {Format::RGBA8U, VK_FORMAT_R8G8B8A8_UINT, 2},
            {Format::RGBA16, VK_FORMAT_R16G16B16A16_UNORM, 0}, {Format::RGBA16I, VK_FORMAT_R16G16B16A16_SINT, 1},
            {Format::RGBA16U, VK_FORMAT_R16G16B16A16_UINT, 2}, {Format::RGBA16F, VK_FORMAT_R16G16B16A16_SFLOAT, 0},
            {Format::RGBA32I, VK_FORMAT_R32G32B32A32_SINT, 1}, {Format::RGBA32U, VK_FORMAT_R32G32B32A32_UINT, 2},
            {Format::RGBA32F, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
            {Format::D24S8, VK_FORMAT_D24_UNORM_S8_UINT, 0}, {Format::D32F, VK_FORMAT_D32_SFLOAT, 0},
        };
        static_assert(std::size(FORMATS) == size_t(Format::Count), "FORMATS must list every Format, in order");

        // bgfx's predefined uniforms (V1.2), filled per draw.
        constexpr const char* PREDEFINED[] = {"u_viewRect", "u_viewTexel", "u_view", "u_invView", "u_proj", "u_invProj",
                                              "u_viewProj", "u_invViewProj", "u_model", "u_modelView", "u_modelViewProj",
                                              "u_alphaRef4"};

        template <typename T>
        uint32_t allocate(std::vector<T>& pool, std::vector<uint32_t>& freeList) {
            if (!freeList.empty()) {
                const uint32_t id = freeList.back();
                freeList.pop_back();
                pool[id] = T{};
                return id;
            }
            pool.emplace_back();
            return uint32_t(pool.size() - 1);
        }

        template <typename T>
        T* lookup(std::vector<T>& pool, uint32_t id) {
            return id < pool.size() && pool[id].alive ? &pool[id] : nullptr;
        }

        VkImageView makeView(VkImage image, VkFormat format, VkImageAspectFlags aspect, VkImageViewType type, uint16_t layers,
                             bool opaque = false) {
            VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            info.image = image;
            info.viewType = type;
            info.format = format;
            if (opaque) info.components.a = VK_COMPONENT_SWIZZLE_ONE;
            info.subresourceRange = {aspect, 0, 1, 0, type == VK_IMAGE_VIEW_TYPE_2D ? 1u : uint32_t(layers)};
            VkImageView view = VK_NULL_HANDLE;
            check(vkCreateImageView(state().device, &info, nullptr, &view), "vkCreateImageView");
            return view;
        }
    }

    VkFormat toVk(Format format) { return size_t(format) < std::size(FORMATS) ? FORMATS[size_t(format)].vk : VK_FORMAT_UNDEFINED; }

    TextureVk* texture(Texture handle) { return lookup(state().textures, handle.id); }
    StorageBufferVk* storageBuffer(StorageBuffer handle) { return lookup(state().storageBuffers, handle.id); }

    VkImageView opaqueView(Texture handle) {
        TextureVk* t = texture(handle);
        if (t == nullptr) return VK_NULL_HANDLE;
        if (t->viewOpaque == VK_NULL_HANDLE)
            t->viewOpaque = makeView(t->image, t->vkFormat, t->aspect, VK_IMAGE_VIEW_TYPE_2D, 1, true);
        return t->viewOpaque;
    }

    VkSampler sampler(uint32_t flags) {
        const uint32_t key = ((flags & SamplePoint) ? 1u : 0u) | ((flags & SampleClampU) ? 2u : 0u) |
                             ((flags & SampleClampV) ? 4u : 0u) | ((flags & SampleClampW) ? 8u : 0u);
        State& st = state();
        if (st.samplers[key] != VK_NULL_HANDLE) return st.samplers[key];
        VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        info.magFilter = info.minFilter = (key & 1) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = (key & 2) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.addressModeV = (key & 4) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.addressModeW = (key & 8) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.maxLod = VK_LOD_CLAMP_NONE;
        check(vkCreateSampler(st.device, &info, nullptr, &st.samplers[key]), "vkCreateSampler");
        return st.samplers[key];
    }

    Buffer createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible, bool readback) {
        Buffer out;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size;
        info.usage = usage;
        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO;
        if (hostVisible)
            alloc.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                                                        : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
        VmaAllocationInfo result{};
        if (!check(vmaCreateBuffer(state().allocator, &info, &alloc, &out.buffer, &out.allocation, &result), "vmaCreateBuffer"))
            return {};
        out.mapped = static_cast<uint8_t*>(result.pMappedData);
        out.size = size;
        return out;
    }

    void destroyBuffer(Buffer& buffer) {
        if (buffer.buffer != VK_NULL_HANDLE) vmaDestroyBuffer(state().allocator, buffer.buffer, buffer.allocation);
        buffer = {};
    }

    VkDeviceSize reserve(Buffer& buffer, VkDeviceSize& used, VkDeviceSize bytes, VkDeviceSize alignment,
                         VkBufferUsageFlags usage, bool readback) {
        VkDeviceSize at = (used + alignment - 1) / alignment * alignment;
        if (buffer.buffer == VK_NULL_HANDLE || at + bytes > buffer.size) {
            // Grown, not shared: what this frame already put in the old buffer stays there, so the old
            // one is kept until the frame is done, and everything after goes in the new one.
            if (buffer.buffer != VK_NULL_HANDLE && used > 0)
                core::warn("vulkan: a frame's {} buffer outgrew {} MB", readback ? "readback" : "upload", buffer.size >> 20);
            const VkDeviceSize size = std::max<VkDeviceSize>({VkDeviceSize(4) << 20, bytes, buffer.size * 2});
            if (buffer.buffer != VK_NULL_HANDLE) {
                Buffer old = buffer;
                if (used > 0) deferDestroy([old]() mutable { destroyBuffer(old); });
                else destroyBuffer(old);
            }
            buffer = createBuffer(size, usage, true, readback);
            at = 0;
        }
        used = at + bytes;
        return at;
    }

    void deferDestroy(std::function<void()> fn) {
        State& st = state();
        if (!st.running) {
            fn();
            return;
        }
        st.frames[st.frameIndex].destroys.push_back(std::move(fn));
    }

    void destroyNow(TextureVk& t) {
        State& st = state();
        for (VkImageView v : {t.view2D, t.viewArray, t.viewOpaque})
            if (v != VK_NULL_HANDLE) vkDestroyImageView(st.device, v, nullptr);
        if (t.sparse) {
            if (t.image != VK_NULL_HANDLE) vkDestroyImage(st.device, t.image, nullptr);
            for (VmaAllocation a : t.layerMemory)
                if (a != nullptr) vmaFreeMemory(st.allocator, a);
        } else if (t.image != VK_NULL_HANDLE && !t.external) {
            vmaDestroyImage(st.allocator, t.image, t.allocation);
        }
        t = TextureVk{};
    }

    // A sparse image (V4): the image alone, its layers bound one at a time (commitLayers). False, logged, where the
    // device cannot make it.
    static bool createSparseImage(TextureVk& t, const VkImageCreateInfo& info) {
        State& st = state();
        if (!st.caps.sparseTextures) {
            core::error("vulkan: this device has no sparse textures (caps().sparseTextures)");
            return false;
        }
        uint32_t n = 0;
        vkGetPhysicalDeviceSparseImageFormatProperties(st.physical, info.format, info.imageType, info.samples, info.usage,
                                                       info.tiling, &n, nullptr);
        if (n == 0) {
            core::error("vulkan: no sparse residency for {} textures on this device", formatName(t.format));
            return false;
        }
        if (!check(vkCreateImage(st.device, &info, nullptr, &t.image), "vkCreateImage (sparse)")) return false;
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(st.device, t.image, &req);
        uint32_t count = 0;
        vkGetImageSparseMemoryRequirements(st.device, t.image, &count, nullptr);
        std::vector<VkSparseImageMemoryRequirements> sparse(count);
        vkGetImageSparseMemoryRequirements(st.device, t.image, &count, sparse.data());
        const VkSparseImageMemoryRequirements* colour = nullptr;
        bool metadata = false;
        for (const VkSparseImageMemoryRequirements& r : sparse) {
            if (r.formatProperties.aspectMask & VK_IMAGE_ASPECT_METADATA_BIT) metadata = true;
            if (r.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) colour = &r;
        }
        // Whole layers bound one by one: level 0 must be outside the mip tail, and nothing bound beside them.
        if (colour == nullptr || metadata || colour->imageMipTailFirstLod == 0) {
            core::error("vulkan: a sparse {}x{} {} texture cannot be bound a layer at a time here", info.extent.width,
                        info.extent.height, formatName(t.format));
            vkDestroyImage(st.device, t.image, nullptr);
            t.image = VK_NULL_HANDLE;
            return false;
        }
        const VkExtent3D g = colour->formatProperties.imageGranularity;
        t.sparse = true;
        t.sparseAlignment = req.alignment;
        t.memoryTypeBits = req.memoryTypeBits;
        t.layerBytes = VkDeviceSize((info.extent.width + g.width - 1) / g.width) * ((info.extent.height + g.height - 1) / g.height) *
                       req.alignment;
        t.layerMemory.assign(info.arrayLayers, nullptr);
        return true;
    }

    bool bindSparse(VkSemaphore signal) {
        State& st = state();
        // Releases asked for in an earlier frame: every frame that could read the layer is done (the CPU took its
        // last reference before asking, and the frame before this one has finished). The memory is freed once
        // this frame is, which waits on the unbind.
        std::erase_if(st.sparseReleases, [&](const State::SparseRelease& r) {
            if (r.requested >= st.frameNumber) return false;
            TextureVk* t = texture(r.texture);
            if (t == nullptr || !t->sparse || r.layer >= t->layerMemory.size() || t->layerMemory[r.layer] == nullptr) return true;
            VmaAllocation memory = t->layerMemory[r.layer];
            t->layerMemory[r.layer] = nullptr;
            t->bytes -= int64_t(t->layerBytes);
            st.sparseBinds.push_back({r.texture, r.layer, nullptr});
            deferDestroy([memory]() { vmaFreeMemory(state().allocator, memory); });
            return true;
        });
        if (st.sparseBinds.empty()) return false;
        std::stable_sort(st.sparseBinds.begin(), st.sparseBinds.end(),
                         [](const State::SparseBind& a, const State::SparseBind& b) { return a.texture.id < b.texture.id; });
        std::vector<VkSparseImageMemoryBind> binds;
        binds.reserve(st.sparseBinds.size());
        std::vector<VkSparseImageMemoryBindInfo> images;
        for (size_t i = 0; i < st.sparseBinds.size();) {
            const Texture tex = st.sparseBinds[i].texture;
            const size_t first = binds.size();
            TextureVk* t = texture(tex);
            for (; i < st.sparseBinds.size() && st.sparseBinds[i].texture == tex; i++) {
                if (t == nullptr) continue;
                VkSparseImageMemoryBind b{};
                b.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, st.sparseBinds[i].layer};
                b.extent = {uint32_t(t->width), uint32_t(t->height), 1};
                if (st.sparseBinds[i].memory != nullptr) {
                    VmaAllocationInfo info;
                    vmaGetAllocationInfo(st.allocator, st.sparseBinds[i].memory, &info);
                    b.memory = info.deviceMemory;
                    b.memoryOffset = info.offset;
                }
                binds.push_back(b);
            }
            if (t != nullptr && binds.size() > first)
                images.push_back({t->image, uint32_t(binds.size() - first), binds.data() + first});
        }
        st.sparseBinds.clear();
        if (images.empty()) return false;
        VkBindSparseInfo info{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
        info.imageBindCount = uint32_t(images.size());
        info.pImageBinds = images.data();
        info.signalSemaphoreCount = 1;
        info.pSignalSemaphores = &signal;
        return check(vkQueueBindSparse(st.queue, 1, &info, VK_NULL_HANDLE), "vkQueueBindSparse");
    }

    void destroyProgramNow(ProgramVk& p) {
        State& st = state();
        for (auto& [key, pipeline] : p.pipelines) vkDestroyPipeline(st.device, pipeline, nullptr);
        if (p.computePipeline != VK_NULL_HANDLE) vkDestroyPipeline(st.device, p.computePipeline, nullptr);
        if (p.layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(st.device, p.layout, nullptr);
        if (p.setLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(st.device, p.setLayout, nullptr);
        p = ProgramVk{};
    }

    // The quad, the samplers' placeholders: what the device needs before anything draws.
    void createResources() {
        State& st = state();
        struct QuadVertex {
            float x, y, z, u, v;
        };
        // Two triangles over the view; UV (0,0) at the top left (the viewport is flipped, as bgfx's is).
        const QuadVertex quad[] = {{-1, 1, 0, 0, 0}, {1, 1, 0, 1, 0}, {-1, -1, 0, 0, 1}, {1, -1, 0, 1, 1}};
        const uint16_t indices[] = {0, 2, 1, 1, 2, 3};
        // Then 16 bytes of zeros at QUAD_ZEROS: what a shader reads for an attribute the quad has not got.
        static_assert(sizeof(quad) == QUAD_INDICES && QUAD_INDICES + sizeof(indices) <= QUAD_ZEROS);
        st.quad = createBuffer(QUAD_ZEROS + 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, true);
        std::memset(st.quad.mapped, 0, QUAD_ZEROS + 16);
        std::memcpy(st.quad.mapped, quad, sizeof(quad));
        std::memcpy(st.quad.mapped + QUAD_INDICES, indices, sizeof(indices));

        const Format formats[3] = {Format::RGBA8, Format::RGBA32I, Format::RGBA32U};
        for (int c = 0; c < 3; c++)
            for (int arrayed = 0; arrayed < 2; arrayed++) {
                const std::vector<uint8_t> zero(size_t(bytesPerTexel(formats[c])) * (arrayed ? 2 : 1), 0);
                st.placeholders[c][arrayed] =
                    createTexture({.width = 1, .height = 1, .layers = uint16_t(arrayed ? 2 : 1), .format = formats[c]}, zero);
            }
    }

    void destroyResources() {
        State& st = state();
        st.doomedTextures.clear();   // alive still: destroyed below with the rest
        for (ProgramVk& p : st.programs)
            if (p.alive) destroyProgramNow(p);
        for (ShaderVk& s : st.shaders)
            if (s.alive) vkDestroyShaderModule(st.device, s.module, nullptr);
        for (TextureVk& t : st.textures)
            if (t.alive) destroyNow(t);
        for (StorageBufferVk& b : st.storageBuffers)
            if (b.alive) destroyBuffer(b.memory);
        destroyRayResources();
        for (VkSampler& s : st.samplers)
            if (s != VK_NULL_HANDLE) vkDestroySampler(st.device, s, nullptr);
        destroyBuffer(st.quad);
    }
}

namespace projv::gpu {
    using namespace vk;

    // ---- Textures -----------------------------------------------------------------------------------
    Texture createTexture(const TextureDesc& desc, std::span<const uint8_t> initial) {
        State& st = state();
        const VkFormat format = toVk(desc.format);
        if (format == VK_FORMAT_UNDEFINED || desc.width <= 0 || desc.height <= 0) {
            core::error("vulkan: cannot make a {}x{} {} texture", desc.width, desc.height, formatName(desc.format));
            return {};
        }
        const bool depth = desc.format == Format::D24S8 || desc.format == Format::D32F;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {uint32_t(desc.width), uint32_t(desc.height), 1};
        info.mipLevels = 1;
        info.arrayLayers = std::max<uint16_t>(desc.layers, 1);
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (desc.flags & RenderTarget)
            info.usage |= depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (desc.flags & Storage) {
            if (depth || !formatStorable(desc.format)) {
                core::error("vulkan: a {} texture cannot be written by a compute shader on this device", formatName(desc.format));
                return {};
            }
            info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

        const uint32_t id = allocate(st.textures, st.freeTextures);
        TextureVk& t = st.textures[id];
        t.format = desc.format;
        VmaAllocationInfo result{};
        if (desc.flags & Sparse) {
            info.flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
            if (depth || desc.mips || !createSparseImage(t, info)) {
                t = TextureVk{};
                st.freeTextures.push_back(id);
                return {};
            }
        } else if (vmaCreateImage(st.allocator, &info, &alloc, &t.image, &t.allocation, &result) != VK_SUCCESS) {
            // Logged, not asserted (known-latent #32, #33 were bgfx not checking this).
            core::error("vulkan: no memory for a {}x{}x{} {} texture", desc.width, desc.height, info.arrayLayers,
                        formatName(desc.format));
            st.freeTextures.push_back(id);
            return {};
        }
        t.alive = true;
        t.vkFormat = format;
        t.aspect = depth ? (desc.format == Format::D24S8 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_DEPTH_BIT)
                         : VK_IMAGE_ASPECT_COLOR_BIT;
        t.format = desc.format;
        t.width = desc.width;
        t.height = desc.height;
        t.layers = uint16_t(info.arrayLayers);
        t.flags = desc.flags;
        t.bytes = t.sparse ? 0 : int64_t(result.size);
        t.view2D = makeView(t.image, format, t.aspect, VK_IMAGE_VIEW_TYPE_2D, 1);
        t.viewArray = makeView(t.image, format, t.aspect, VK_IMAGE_VIEW_TYPE_2D_ARRAY, t.layers);
        const Texture handle{id};
        if (!initial.empty()) {
            const size_t layerBytes = size_t(desc.width) * desc.height * bytesPerTexel(desc.format);
            for (uint16_t layer = 0; layer < t.layers && size_t(layer + 1) * layerBytes <= initial.size(); layer++)
                updateTexture(handle, layer, 0, 0, desc.width, desc.height, initial.subspan(size_t(layer) * layerBytes, layerBytes));
        } else if (desc.flags & RenderTarget) {
            // A target starts at zero, on every device (V3.3): a renderer's first frame reads its histories.
            st.clears.push_back(handle);
        }
        return handle;
    }

    Texture vk::wrapImage(VkImage image, Format format, int width, int height, VkImageLayout layout) {
        State& st = state();
        const VkFormat vkFormat = toVk(format);
        if (image == VK_NULL_HANDLE || vkFormat == VK_FORMAT_UNDEFINED || width <= 0 || height <= 0) return {};
        const uint32_t id = allocate(st.textures, st.freeTextures);
        TextureVk& t = st.textures[id];
        t.alive = true;
        t.external = true;
        t.image = image;
        t.vkFormat = vkFormat;
        t.format = format;
        t.width = width;
        t.height = height;
        t.flags = RenderTarget | SampleClamp;
        t.layout = layout;
        t.view2D = makeView(image, vkFormat, t.aspect, VK_IMAGE_VIEW_TYPE_2D, 1);
        t.viewArray = makeView(image, vkFormat, t.aspect, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1);
        return Texture{id};
    }

    void vk::forgetImage(Texture handle) {
        State& st = state();
        TextureVk* t = texture(handle);
        if (t == nullptr || !t->external) return;
        std::erase(st.doomedTextures, handle);
        destroyNow(*t);
        st.freeTextures.push_back(handle.id);
    }

    void vk::leaveInLayout(Texture handle, VkImageLayout layout) {
        if (texture(handle) != nullptr) state().finalLayouts.emplace_back(handle, layout);
    }

    void updateTexture(Texture handle, uint16_t layer, int x, int y, int width, int height, std::span<const uint8_t> data,
                       uint32_t pitch) {
        State& st = state();
        TextureVk* t = texture(handle);
        if (t == nullptr || data.empty() || width <= 0 || height <= 0) return;
        const uint32_t texel = bytesPerTexel(t->format);
        if (texel == 0 || layer >= t->layers || x < 0 || y < 0 || x + width > t->width || y + height > t->height) {
            core::error("vulkan: an update outside texture {} ({}x{}x{})", handle.id, t->width, t->height, t->layers);
            return;
        }
        if (t->sparse && t->layerMemory[layer] == nullptr) {
            core::error("vulkan: an update to layer {} of sparse texture {}, which has no memory", layer, handle.id);
            return;
        }
        const uint32_t rowBytes = pitch != 0 ? pitch : uint32_t(width) * texel;
        const size_t need = size_t(rowBytes) * (height - 1) + size_t(width) * texel;
        if (data.size() < need) {
            core::error("vulkan: an update to texture {} has {} bytes of the {} it needs", handle.id, data.size(), need);
            return;
        }
        Frame& f = st.frames[st.frameIndex];
        const VkDeviceSize at = reserve(f.staging, f.stagingUsed, need, std::max<VkDeviceSize>(texel, 4),
                                        VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::memcpy(f.staging.mapped + at, data.data(), need);
        Upload u;
        u.texture = handle;
        u.layer = layer;
        u.x = x;
        u.y = y;
        u.width = width;
        u.height = height;
        u.offset = at;
        u.rowTexels = pitch != 0 ? pitch / texel : 0;
        u.buffer = f.staging.buffer;
        st.uploads.push_back(u);
    }

    bool commitLayers(Texture handle, uint16_t first, uint16_t count, bool resident) {
        State& st = state();
        TextureVk* t = texture(handle);
        if (t == nullptr || !t->sparse || uint32_t(first) + count > t->layers) return false;
        auto pendingRelease = [&](uint32_t layer) {
            return std::find_if(st.sparseReleases.begin(), st.sparseReleases.end(), [&](const State::SparseRelease& r) {
                return r.texture == handle && r.layer == layer;
            });
        };
        if (!resident) {
            for (uint32_t l = first; l < uint32_t(first) + count; l++)
                if (t->layerMemory[l] != nullptr && pendingRelease(l) == st.sparseReleases.end())
                    st.sparseReleases.push_back({handle, l, st.frameNumber});
            return true;
        }
        std::vector<uint32_t> made;
        for (uint32_t l = first; l < uint32_t(first) + count; l++) {
            if (t->layerMemory[l] != nullptr) {
                // Still bound: a release not yet made is called off.
                if (auto it = pendingRelease(l); it != st.sparseReleases.end()) st.sparseReleases.erase(it);
                continue;
            }
            const VkMemoryRequirements req{t->layerBytes, t->sparseAlignment, t->memoryTypeBits};
            VmaAllocationCreateInfo create{};
            // Its own allocation, so taking it back frees it; within the budget the driver reports, so a layer the
            // GPU has no room for fails here rather than spilling into system memory.
            create.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT | VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
            create.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            VmaAllocation memory = nullptr;
            if (vmaAllocateMemory(st.allocator, &req, &create, &memory, nullptr) != VK_SUCCESS) {
                for (uint32_t m : made) {
                    std::erase_if(st.sparseBinds, [&](const State::SparseBind& b) { return b.texture == handle && b.layer == m; });
                    vmaFreeMemory(st.allocator, t->layerMemory[m]);
                    t->layerMemory[m] = nullptr;
                    t->bytes -= int64_t(t->layerBytes);
                }
                return false;
            }
            t->layerMemory[l] = memory;
            t->bytes += int64_t(t->layerBytes);
            st.sparseBinds.push_back({handle, l, memory});
            made.push_back(l);
        }
        return true;
    }

    void copyTexture(ViewId view, Texture dst, uint16_t dstLayer, int dstX, int dstY, Texture src, uint16_t srcLayer, int srcX,
                     int srcY, int width, int height, uint16_t layers) {
        if (view >= VIEWS) return;
        state().views[view].copies.push_back({dst, src, dstLayer, srcLayer, layers, dstX, dstY, srcX, srcY, width, height});
    }

    void copyBufferToTexture(ViewId view, StorageBuffer src, size_t srcOffset, Texture dst, uint16_t layer, int x, int y, int width,
                             int height) {
        if (view >= VIEW_SLOTS || width <= 0 || height <= 0) return;
        const StorageBufferVk* b = storageBuffer(src);
        const TextureVk* t = texture(dst);
        if (b == nullptr || t == nullptr) return;
        const VkDeviceSize bytes = VkDeviceSize(width) * height * bytesPerTexel(t->format);
        if (layer >= t->layers || x < 0 || y < 0 || x + width > t->width || y + height > t->height || srcOffset % 4 != 0 ||
            srcOffset + bytes > b->memory.size || !(t->flags & CopyDst)) {
            core::error("vulkan: a buffer copy of {}x{} at ({}, {}, {}) into {} does not fit, or it is not CopyDst: not run", width,
                        height, x, y, layer, t->name);
            return;
        }
        state().views[view].bufferCopies.push_back({src, VkDeviceSize(srcOffset), dst, layer, x, y, width, height});
    }

    Pending<std::vector<uint8_t>> readback(StorageBuffer handle, size_t offset, size_t bytes) {
        State& st = state();
        auto out = std::make_shared<Pending<std::vector<uint8_t>>::Shared>();
        const StorageBufferVk* b = storageBuffer(handle);
        if (b == nullptr || bytes == 0 || offset % 4 != 0 || bytes % 4 != 0 || offset + bytes > b->memory.size) {
            if (b != nullptr) core::error("vulkan: readback of {} bytes at {} from a {} byte buffer: refused", bytes, offset, b->memory.size);
            out->status = Pending<std::vector<uint8_t>>::Status::Failed;
            return Pending<std::vector<uint8_t>>(out);
        }
        out->value.resize(bytes);
        BufferReadback r;
        r.buffer = handle;
        r.offset = offset;
        r.bytes = bytes;
        r.out = out;
        // Copied after this frame's views (COMPUTE_AFTER's jobs included), handed back once its fence has passed.
        st.frames[st.frameIndex].bufferReadbacks.push_back(r);
        return Pending<std::vector<uint8_t>>(out);
    }

    std::array<uint32_t, 3> groupSize(Program program) {
        State& st = state();
        if (program.id >= st.programs.size() || !st.programs[program.id].alive || !st.programs[program.id].compute) return {0, 0, 0};
        const ShaderVk& cs = st.shaders[st.programs[program.id].fragment.id];
        return {cs.groupSize[0], cs.groupSize[1], cs.groupSize[2]};
    }

    Pending<Image> readback(Texture handle) {
        State& st = state();
        auto out = std::make_shared<Pending<Image>::Shared>();
        TextureVk* t = texture(handle);
        if (t == nullptr) {
            out->status = Pending<Image>::Status::Failed;
            return Pending<Image>(out);
        }
        out->value.width = t->width;
        out->value.height = t->height;
        out->value.format = t->format;
        out->value.texels.resize(size_t(t->width) * t->height * bytesPerTexel(t->format));
        Readback r;
        r.texture = handle;
        r.out = out;
        r.bytes = out->value.texels.size();
        // Copied after this frame's views, handed back once its fence has passed (D9).
        st.frames[st.frameIndex].readbacks.push_back(r);
        return Pending<Image>(out);
    }

    void setName(Texture handle, std::string_view name) {
        if (TextureVk* t = texture(handle)) {
            t->name = name;
            if (state().validation) {
                VkDebugUtilsObjectNameInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
                info.objectType = VK_OBJECT_TYPE_IMAGE;
                info.objectHandle = uint64_t(t->image);
                info.pObjectName = t->name.c_str();
                vkSetDebugUtilsObjectNameEXT(state().device, &info);
            }
        }
    }

    // ---- Targets ------------------------------------------------------------------------------------
    Target createTarget(std::span<const Texture> colour, bool ownsTextures) {
        State& st = state();
        if (colour.empty() || colour.size() > 8) return {};
        for (Texture t : colour)
            if (texture(t) == nullptr) return {};
        const uint32_t id = allocate(st.targets, st.freeTargets);
        st.targets[id].alive = true;
        st.targets[id].colour.assign(colour.begin(), colour.end());
        st.targets[id].ownsTextures = ownsTextures;
        return {id};
    }

    Texture targetTexture(Target target, uint8_t index) {
        TargetVk* t = lookup(state().targets, target.id);
        return t != nullptr && index < t->colour.size() ? t->colour[index] : Texture{};
    }

    // ---- Shaders, programs, uniforms ----------------------------------------------------------------
    Shader createShader(std::span<const uint8_t> bytes, std::string_view name) {
        State& st = state();
        const std::string label = name.empty() ? std::string("a shader") : std::string(name);
        // SPIR-V from projv_glslc (V2): its interface read from the module itself.
        uint32_t magic = 0;
        if (bytes.size() >= 4) std::memcpy(&magic, bytes.data(), 4);
        if (magic != 0x07230203u || bytes.size() % 4 != 0) {
            core::error("vulkan: {} is not SPIR-V (the Vulkan backend reads the .spv projv_glslc writes)", label);
            return {};
        }
        std::vector<uint32_t> words(bytes.size() / 4);
        std::memcpy(words.data(), bytes.data(), bytes.size());
        SpvReflectShaderModule reflected;
        if (spvReflectCreateShaderModule(bytes.size(), words.data(), &reflected) != SPV_REFLECT_RESULT_SUCCESS) {
            core::error("vulkan: {} could not be reflected", label);
            return {};
        }
        ShaderVk s;
        s.name = name;
        s.fragment = reflected.shader_stage == SPV_REFLECT_SHADER_STAGE_FRAGMENT_BIT;
        s.compute = reflected.shader_stage == SPV_REFLECT_SHADER_STAGE_COMPUTE_BIT;
        bool ok = s.fragment || s.compute || reflected.shader_stage == SPV_REFLECT_SHADER_STAGE_VERTEX_BIT;
        if (s.compute && reflected.entry_point_count > 0) {
            const SpvReflectEntryPoint& e = reflected.entry_points[0];
            s.groupSize[0] = std::max(1u, e.local_size.x);
            s.groupSize[1] = std::max(1u, e.local_size.y);
            s.groupSize[2] = std::max(1u, e.local_size.z);
        }

        uint32_t n = 0;
        spvReflectEnumerateDescriptorBindings(&reflected, &n, nullptr);
        std::vector<SpvReflectDescriptorBinding*> bindings(n);
        spvReflectEnumerateDescriptorBindings(&reflected, &n, bindings.data());
        for (const SpvReflectDescriptorBinding* b : bindings) {
            if (b->set != 0) ok = false;
            if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
                b->binding == (s.fragment || s.compute ? FRAGMENT_UBO_BINDING : VERTEX_UBO_BINDING)) {
                s.blockSize = uint16_t(b->block.padded_size);
                for (uint32_t m = 0; m < b->block.member_count; m++) {
                    const SpvReflectBlockVariable& v = b->block.members[m];
                    if (v.flags & SPV_REFLECT_VARIABLE_FLAGS_UNUSED) continue;   // what the shader never reads
                    ShaderUniform u;
                    u.name = v.name != nullptr ? v.name : "";
                    u.type = v.numeric.matrix.column_count == 4 ? 4 : v.numeric.matrix.column_count == 3 ? 3 : 2;
                    u.num = uint8_t(v.array.dims_count > 0 ? v.array.dims[0] : 1);
                    u.regIndex = uint16_t(v.offset);
                    for (size_t p = 0; p < std::size(PREDEFINED); p++)
                        if (u.name == PREDEFINED[p]) u.predefined = int(p);
                    s.uniforms.push_back(u);
                }
            } else if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
                       b->binding >= TEXTURE_BINDING && b->binding < TEXTURE_BINDING + STAGES && b->count <= 1) {
                ShaderUniform u;
                u.name = b->name != nullptr ? b->name : "";
                u.type = 0;
                u.regIndex = uint16_t(b->binding);
                const SpvReflectTypeDescription* t = b->type_description;
                u.texComponent = !(t->type_flags & SPV_REFLECT_TYPE_FLAG_INT) ? 0
                               : t->traits.numeric.scalar.signedness != 0 ? 1 : 2;
                u.texDimension = b->image.arrayed ? 0x03 : 0x02;
                if (b->image.dim != SpvDim2D) ok = false;
                s.samplers.push_back(u);
            } else if (s.compute && b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
                       b->binding >= IMAGE_BINDING && b->binding < IMAGE_BINDING + IMAGES && b->count <= 1 &&
                       b->image.dim == SpvDim2D && !b->image.arrayed) {
                ShaderUniform u;
                u.name = b->name != nullptr ? b->name : "";
                u.regIndex = uint16_t(b->binding);
                s.images.push_back(u);
            } else if (s.compute && b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
                       b->binding >= BUFFER_BINDING && b->binding < BUFFER_BINDING + BUFFERS && b->count <= 1) {
                ShaderUniform u;
                u.name = b->name != nullptr ? b->name : "";
                u.regIndex = uint16_t(b->binding);
                // Read-only when every member is (glslang decorates a readonly block's members).
                bool readOnly = (b->decoration_flags & SPV_REFLECT_DECORATION_NON_WRITABLE) != 0 ||
                                (b->block.decoration_flags & SPV_REFLECT_DECORATION_NON_WRITABLE) != 0;
                if (!readOnly && b->block.member_count > 0) {
                    readOnly = true;
                    for (uint32_t m = 0; m < b->block.member_count; m++)
                        if (!(b->block.members[m].decoration_flags & SPV_REFLECT_DECORATION_NON_WRITABLE)) readOnly = false;
                }
                u.readOnly = readOnly;
                s.buffers.push_back(u);
            } else if (b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR &&
                       b->binding == RAY_SCENE_BINDING && b->count <= 1 && st.caps.rayQuery) {
                s.rayScene = true;   // ray queries (vk_rays.cpp, a prototype)
            } else {
                core::error("vulkan: {} declares {} at set {} binding {}, outside the backend's binding model", label,
                            b->name != nullptr ? b->name : "a resource", b->set, b->binding);
                ok = false;
            }
        }
        if (!s.fragment && !s.compute) {
            spvReflectEnumerateInputVariables(&reflected, &n, nullptr);
            std::vector<SpvReflectInterfaceVariable*> inputs(n);
            spvReflectEnumerateInputVariables(&reflected, &n, inputs.data());
            for (const SpvReflectInterfaceVariable* v : inputs) {
                if (v->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN) continue;
                const std::string_view input = v->name != nullptr ? v->name : "";
                s.attributes.push_back({v->location, input == "a_position" ? 0 : input == "a_texcoord0" ? 1 : -1});
            }
        }
        spvReflectDestroyShaderModule(&reflected);
        if (!ok) {
            core::error("vulkan: {} is not a vertex, fragment or compute shader in the backend's binding model", label);
            return {};
        }

        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = bytes.size();
        info.pCode = words.data();
        if (!check(vkCreateShaderModule(st.device, &info, nullptr, &s.module), "vkCreateShaderModule")) return {};
        s.alive = true;
        const uint32_t id = allocate(st.shaders, st.freeShaders);
        st.shaders[id] = std::move(s);
        return {id};
    }

    Program createProgram(Shader vertex, Shader fragment, bool destroyShaders) {
        State& st = state();
        ShaderVk* vs = lookup(st.shaders, vertex.id);
        ShaderVk* fs = lookup(st.shaders, fragment.id);
        if (vs != nullptr && vs->released) vs = nullptr;
        if (fs != nullptr && fs->released) fs = nullptr;
        if (vs == nullptr || fs == nullptr || vs->fragment || vs->compute || !fs->fragment) {
            if (destroyShaders) {
                destroy(vertex);
                destroy(fragment);
            }
            return {};
        }
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        if (vs->blockSize > 0)
            bindings.push_back({VERTEX_UBO_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr});
        if (fs->blockSize > 0)
            bindings.push_back({FRAGMENT_UBO_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
        for (const ShaderVk* s : {vs, fs})
            for (const ShaderUniform& u : s->samplers) {
                const VkShaderStageFlags stage = s->fragment ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
                bool merged = false;
                for (VkDescriptorSetLayoutBinding& b : bindings)
                    if (b.binding == u.regIndex) {
                        b.stageFlags |= stage;
                        merged = true;
                    }
                if (merged) continue;
                bindings.push_back({u.regIndex, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stage, nullptr});
            }
        if (vs->rayScene || fs->rayScene)
            bindings.push_back({RAY_SCENE_BINDING, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1,
                                VkShaderStageFlags((vs->rayScene ? VK_SHADER_STAGE_VERTEX_BIT : 0) |
                                                   (fs->rayScene ? VK_SHADER_STAGE_FRAGMENT_BIT : 0)), nullptr});
        ProgramVk p;
        VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        setInfo.bindingCount = uint32_t(bindings.size());
        setInfo.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(st.device, &setInfo, nullptr, &p.setLayout), "vkCreateDescriptorSetLayout");
        VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &p.setLayout;
        check(vkCreatePipelineLayout(st.device, &layoutInfo, nullptr, &p.layout), "vkCreatePipelineLayout");
        p.alive = true;
        vs->programs++;
        fs->programs++;
        p.vertex = vertex;
        p.fragment = fragment;
        p.destroyShaders = destroyShaders;
        const uint32_t id = allocate(st.programs, st.freePrograms);
        st.programs[id] = std::move(p);
        return {id};
    }

    Program createComputeProgram(Shader compute, bool destroyShader) {
        State& st = state();
        ShaderVk* cs = lookup(st.shaders, compute.id);
        if (cs != nullptr && cs->released) cs = nullptr;
        if (cs == nullptr || !cs->compute) {
            if (cs != nullptr) core::error("vulkan: {} is not a compute shader", cs->name);
            if (destroyShader) destroy(compute);
            return {};
        }
        const VkShaderStageFlags stage = VK_SHADER_STAGE_COMPUTE_BIT;
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        if (cs->blockSize > 0) bindings.push_back({FRAGMENT_UBO_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, stage, nullptr});
        for (const ShaderUniform& u : cs->samplers)
            bindings.push_back({u.regIndex, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stage, nullptr});
        for (const ShaderUniform& u : cs->images)
            bindings.push_back({u.regIndex, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, stage, nullptr});
        for (const ShaderUniform& u : cs->buffers)
            bindings.push_back({u.regIndex, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stage, nullptr});
        if (cs->rayScene) bindings.push_back({RAY_SCENE_BINDING, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, stage, nullptr});
        ProgramVk p;
        VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        setInfo.bindingCount = uint32_t(bindings.size());
        setInfo.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(st.device, &setInfo, nullptr, &p.setLayout), "vkCreateDescriptorSetLayout");
        VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &p.setLayout;
        check(vkCreatePipelineLayout(st.device, &layoutInfo, nullptr, &p.layout), "vkCreatePipelineLayout");
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = cs->module;
        info.stage.pName = "main";
        info.layout = p.layout;
        // Made now, not at first use as a draw's are: a compute pipeline depends on nothing a view sets.
        if (!check(vkCreateComputePipelines(st.device, VK_NULL_HANDLE, 1, &info, nullptr, &p.computePipeline),
                   "vkCreateComputePipelines")) {
            destroyProgramNow(p);
            if (destroyShader) destroy(compute);
            return {};
        }
        p.alive = true;
        p.compute = true;
        cs->programs++;
        p.vertex = p.fragment = compute;
        p.destroyShaders = destroyShader;
        const uint32_t id = allocate(st.programs, st.freePrograms);
        st.programs[id] = std::move(p);
        return {id};
    }

    StorageBuffer createStorageBuffer(size_t bytes, std::string_view name) {
        State& st = state();
        if (bytes == 0) return {};
        const VkDeviceSize size = (VkDeviceSize(bytes) + 3) / 4 * 4;
        VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (st.caps.rayQuery)   // a job may write boxes a bottom level is built from (createRayBoxes(StorageBuffer, ...))
            usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        Buffer memory = createBuffer(size, usage, false);
        if (memory.buffer == VK_NULL_HANDLE) {
            core::error("vulkan: no memory for a {} byte storage buffer", bytes);
            return {};
        }
        const uint32_t id = allocate(st.storageBuffers, st.freeStorageBuffers);
        StorageBufferVk& b = st.storageBuffers[id];
        b = StorageBufferVk{};
        b.alive = true;
        b.memory = memory;
        b.name = name;
        // Zeroed before anything reads it: a write of zeros at the frame's start.
        const std::vector<uint8_t> zeros(size_t(size), 0);
        updateStorageBuffer({id}, 0, zeros);
        return {id};
    }

    size_t storageBufferSize(StorageBuffer handle) {
        const StorageBufferVk* b = lookup(state().storageBuffers, handle.id);
        return b != nullptr && b->alive ? size_t(b->memory.size) : 0;
    }

    void updateStorageBuffer(StorageBuffer handle, size_t offset, std::span<const uint8_t> data) {
        State& st = state();
        const StorageBufferVk* b = lookup(st.storageBuffers, handle.id);
        if (b == nullptr || !b->alive || data.empty()) return;
        if (offset % 4 != 0 || data.size() % 4 != 0 || offset + data.size() > b->memory.size) {
            core::error("vulkan: a write of {} bytes at {} to storage buffer {} ({} bytes; offsets and sizes are whole uints)",
                        data.size(), offset, b->name, b->memory.size);
            return;
        }
        Frame& f = st.frames[st.frameIndex];
        const VkDeviceSize at = reserve(f.staging, f.stagingUsed, data.size(), 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::memcpy(f.staging.mapped + at, data.data(), data.size());
        st.bufferWrites.push_back({handle, f.staging.buffer, at, VkDeviceSize(offset), VkDeviceSize(data.size())});
    }

    bool formatStorable(Format format) {
        const VkFormat vk = toVk(format);
        if (vk == VK_FORMAT_UNDEFINED) return false;
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(state().physical, vk, &properties);
        return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    }

    std::vector<UniformInfo> shaderUniforms(Shader shader) {
        std::vector<UniformInfo> out;
        const ShaderVk* s = lookup(state().shaders, shader.id);
        if (s == nullptr || s->released) return out;
        for (const ShaderUniform& u : s->samplers) out.push_back({u.name, UniformType::Sampler, 1});
        for (const ShaderUniform& u : s->uniforms) {
            if (u.predefined >= 0) continue;
            out.push_back({u.name, u.type == 3 ? UniformType::Mat3 : u.type == 4 ? UniformType::Mat4 : UniformType::Vec4,
                           uint16_t(std::max<uint8_t>(u.num, 1))});
        }
        return out;
    }

    Uniform createUniform(std::string_view name, UniformType type, uint16_t count) {
        State& st = state();
        const std::string key(name);
        if (auto it = st.uniformByName.find(key); it != st.uniformByName.end()) {
            UniformVk& u = st.uniforms[it->second];
            u.refs++;
            if (count > u.count) {
                u.count = count;
                u.value.resize(size_t(count) * (type == UniformType::Mat4 ? 16 : type == UniformType::Mat3 ? 9 : 4), 0.0f);
            }
            return {it->second};
        }
        const uint32_t id = allocate(st.uniforms, st.freeUniforms);
        UniformVk& u = st.uniforms[id];
        u.alive = true;
        u.name = key;
        u.type = type;
        u.count = std::max<uint16_t>(count, 1);
        u.refs = 1;
        u.value.assign(size_t(u.count) * (type == UniformType::Mat4 ? 16 : type == UniformType::Mat3 ? 9 : 4), 0.0f);
        st.uniformByName[key] = id;
        return {id};
    }

    UniformInfo uniformInfo(Uniform uniform) {
        const UniformVk* u = lookup(state().uniforms, uniform.id);
        return u != nullptr ? UniformInfo{u->name, u->type, u->count} : UniformInfo{};
    }

    void setUniform(Uniform uniform, const void* value, uint16_t count) {
        UniformVk* u = lookup(state().uniforms, uniform.id);
        if (u == nullptr || value == nullptr || u->type == UniformType::Sampler) return;
        const size_t floats = u->type == UniformType::Mat4 ? 16 : u->type == UniformType::Mat3 ? 9 : 4;
        const size_t n = std::min<size_t>(count, u->count) * floats;
        std::memcpy(u->value.data(), value, n * sizeof(float));
    }

    // ---- Destruction --------------------------------------------------------------------------------
    void destroy(Texture handle) {
        State& st = state();
        TextureVk* t = texture(handle);
        if (t == nullptr) return;
        for (auto& onDestroyed : st.textureDestroyed) onDestroyed(handle);
        // As bgfx: what the frame being built has recorded with it still happens -- the uploads, a copy out of it
        // (the voxel pool grows a bank by copying the old one and destroying it in the same frame), the draws.
        // The handle dies when the frame is submitted (retireTextures).
        if (std::find(st.doomedTextures.begin(), st.doomedTextures.end(), handle) == st.doomedTextures.end())
            st.doomedTextures.push_back(handle);
        if (!st.running) retireTextures();
    }

    void vk::retireTextures() {
        State& st = state();
        for (Texture handle : st.doomedTextures) {
            TextureVk* t = texture(handle);
            if (t == nullptr) continue;
            TextureVk doomed = *t;
            *t = TextureVk{};   // the handle is dead now; its id is free once the GPU is done with the image
            const uint32_t id = handle.id;
            deferDestroy([doomed, id]() mutable {
                destroyNow(doomed);
                state().freeTextures.push_back(id);
            });
        }
        st.doomedTextures.clear();
    }

    void destroy(Target handle) {
        State& st = state();
        TargetVk* t = lookup(st.targets, handle.id);
        if (t == nullptr) return;
        if (t->ownsTextures)
            for (Texture c : t->colour) destroy(c);
        *t = TargetVk{};
        st.freeTargets.push_back(handle.id);
    }

    // A shader stays while a program uses it: programs make their pipelines when first drawn.
    static void releaseShader(uint32_t id) {
        State& st = state();
        ShaderVk* s = lookup(st.shaders, id);
        if (s == nullptr || !s->released || s->programs > 0) return;
        const VkShaderModule module = s->module;
        *s = ShaderVk{};
        deferDestroy([module, id] {
            vkDestroyShaderModule(state().device, module, nullptr);
            state().freeShaders.push_back(id);
        });
    }

    void destroy(Shader handle) {
        ShaderVk* s = lookup(state().shaders, handle.id);
        if (s == nullptr || s->released) return;
        s->released = true;
        releaseShader(handle.id);
    }

    void destroy(Program handle) {
        State& st = state();
        ProgramVk* p = lookup(st.programs, handle.id);
        if (p == nullptr) return;
        // A compute program holds its one shader once, though it is both of the fields.
        const std::vector<Shader> held = p->compute ? std::vector<Shader>{p->fragment} : std::vector<Shader>{p->vertex, p->fragment};
        for (Shader shader : held) {
            if (ShaderVk* s = lookup(st.shaders, shader.id)) {
                s->programs--;
                if (p->destroyShaders) s->released = true;
            }
            releaseShader(shader.id);
        }
        ProgramVk doomed = std::move(*p);
        *p = ProgramVk{};
        const uint32_t id = handle.id;
        deferDestroy([doomed = std::move(doomed), id]() mutable {
            destroyProgramNow(doomed);
            state().freePrograms.push_back(id);
        });
    }

    void destroy(StorageBuffer handle) {
        State& st = state();
        StorageBufferVk* b = lookup(st.storageBuffers, handle.id);
        if (b == nullptr || !b->alive) return;
        Buffer memory = b->memory;
        *b = StorageBufferVk{};
        const uint32_t id = handle.id;
        std::erase_if(st.bufferWrites, [id](const State::BufferWrite& w) { return w.buffer.id == id; });
        deferDestroy([memory, id]() mutable {
            destroyBuffer(memory);
            state().freeStorageBuffers.push_back(id);
        });
    }

    void destroy(Uniform handle) {
        State& st = state();
        UniformVk* u = lookup(st.uniforms, handle.id);
        if (u == nullptr || --u->refs > 0) return;
        st.uniformByName.erase(u->name);
        *u = UniformVk{};
        st.freeUniforms.push_back(handle.id);
    }
}
