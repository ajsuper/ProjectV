// RmlUi on the Vulkan backend (interfaces.h; docs/plans/ui.md D5, D18-D20; docs/plans/vulkan-backend.md V6).
//
// The same drawing as render_bgfx.cpp, step for step (which follows RmlUi's GL3 backend): window-sized
// layers, multisampled where the GPU can, sharing one stencil for the clip mask; the base layer starting
// from the frame texture when there is one; filters through four postprocess targets; the base layer written
// to the window at the end, replacing it or blended over it. Colours are premultiplied throughout.
//
// What bgfx did for it, it does itself: the layers and postprocess targets are images of its own, and
// everything RmlUi asks for is kept as a list of commands, recorded when the frame is, before the user view's
// rendering (a beforeRendering callback): a rendering each time the target changes, a barrier before each
// (conservative: every stage, as V1.5's were; the UI is a handful of passes), a layer resolved only when it is
// next sampled, as bgfx resolved it. The base layer reaches the window inside the user view's own rendering.
// The backend's textures (RmlUi's images, the frame texture, layers saved as textures) are ordered through
// vk::useTexture. Pipelines are made as the commands are, so a command recorded after the interface is gone
// needs nothing of it.
#include "interfaces.h"
#include "render_common.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "../../graphics/gpu/vk_backend.h"
#include "core/log.h"
#include "graphics/engine_shaders.h"

namespace projv::ui::user {
    using namespace render;
    namespace vkb = gpu::vk;

    namespace {
        enum Program { Geometry, Pass, Matrix, Mask, Blur, Shadow, Gradient, ProgramCount };
        // How a draw writes colour: as is; premultiplied over; premultiplied over, colour only (the UI over the
        // window); not at all (the clip mask).
        enum class Write : uint8_t { Replace, Premultiplied, PremultipliedColour, None };
        enum class Stencil : uint8_t { Off, Equal, Set, IncrementEqual };
        // What a draw goes into: a layer (multisampled, with the stencil), a postprocess target, the window.
        enum class Kind : uint8_t { Layer, Post, Window };

        constexpr VkFormat COLOUR = VK_FORMAT_R8G8B8A8_UNORM;
        constexpr uint32_t SAMPLER_CLAMP = gpu::SampleClamp;

        Rml::TextureHandle toRml(gpu::Texture t) { return Rml::TextureHandle(t.id) + 1; }
        gpu::Texture fromRml(Rml::TextureHandle h) { return gpu::Texture{uint32_t(h - 1)}; }

        bool deviceAlive() { return vkb::state().device != VK_NULL_HANDLE; }

        // An image of the renderer's own. Its layout is where the recorded commands left it; freed once the
        // frames that may use it are done.
        struct Image {
            VkImage image = VK_NULL_HANDLE;
            VmaAllocation allocation = nullptr;
            VkImageView view = VK_NULL_HANDLE;
            VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
            int width = 0, height = 0;

            Image() = default;
            Image(const Image&) = delete;
            Image& operator=(const Image&) = delete;
            ~Image() {
                if (image == VK_NULL_HANDLE) return;
                vkb::deferDestroy([image = image, allocation = allocation, view = view] {
                    if (!deviceAlive()) return;
                    vkDestroyImageView(vkb::state().device, view, nullptr);
                    vmaDestroyImage(vkb::state().allocator, image, allocation);
                });
            }
        };
        using ImageRef = std::shared_ptr<Image>;

        ImageRef makeImage(int width, int height, VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                           VkImageAspectFlags aspect, const char* what) {
            vkb::State& st = vkb::state();
            auto out = std::make_shared<Image>();
            VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            info.imageType = VK_IMAGE_TYPE_2D;
            info.format = format;
            info.extent = {uint32_t(width), uint32_t(height), 1};
            info.mipLevels = 1;
            info.arrayLayers = 1;
            info.samples = samples;
            info.tiling = VK_IMAGE_TILING_OPTIMAL;
            info.usage = usage;
            info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VmaAllocationCreateInfo alloc{};
            alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            if (!vkb::check(vmaCreateImage(st.allocator, &info, &alloc, &out->image, &out->allocation, nullptr), what)) return nullptr;
            VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            view.image = out->image;
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format = format;
            view.subresourceRange = {aspect, 0, 1, 0, 1};
            vkb::check(vkCreateImageView(st.device, &view, nullptr, &out->view), what);
            out->aspect = aspect;
            out->width = width;
            out->height = height;
            return out;
        }

        // Every earlier command before every later one, and the image into `to`.
        void barrier(std::vector<VkImageMemoryBarrier2>& out, Image& image, VkImageLayout to) {
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = image.layout;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image.image;
            b.subresourceRange = {image.aspect, 0, 1, 0, 1};
            out.push_back(b);
            image.layout = to;
        }
        void flush(VkCommandBuffer cmd, std::vector<VkImageMemoryBarrier2>& barriers) {
            if (barriers.empty()) return;
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.imageMemoryBarrierCount = uint32_t(barriers.size());
            dep.pImageMemoryBarriers = barriers.data();
            vkCmdPipelineBarrier2(cmd, &dep);
            barriers.clear();
        }

        // Where the recorded commands stand.
        struct Recording {
            VkCommandBuffer cmd = VK_NULL_HANDLE;
            bool rendering = false;
            void end() {
                if (rendering) vkCmdEndRendering(cmd);
                rendering = false;
            }
        };
        using Command = std::function<void(Recording&)>;

        // What a draw samples: one of the backend's textures, or an image of the renderer's.
        struct Source {
            gpu::Texture texture;
            ImageRef image;
        };

        struct Draw {
            VkPipeline pipeline = VK_NULL_HANDLE;
            VkPipelineLayout layout = VK_NULL_HANDLE;
            int width = 0, height = 0;   // the viewport
            VkRect2D scissor{};
            uint8_t reference = 0;
            VkBuffer vertices = VK_NULL_HANDLE, indices = VK_NULL_HANDLE;
            VkDeviceSize vertexOffset = 0, indexOffset = 0;
            uint32_t indexCount = 0;
            VkBuffer blocks = VK_NULL_HANDLE;
            VkDeviceSize vertexBlock = 0, fragmentBlock = 0;
            uint32_t vertexBytes = 0, fragmentBytes = 0;
            Source texture, mask;
        };

        VkDescriptorImageInfo imageInfo(const Source& s) {
            if (s.image) return {vkb::sampler(SAMPLER_CLAMP), s.image->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            vkb::TextureVk* t = vkb::texture(s.texture);
            if (t == nullptr) return {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            return {vkb::sampler(t->flags), t->view2D, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        }

        void record(VkCommandBuffer cmd, const Draw& d) {
            const VkDescriptorImageInfo images[2] = {imageInfo(d.texture), imageInfo(d.mask)};
            if (images[0].imageView == VK_NULL_HANDLE || images[1].imageView == VK_NULL_HANDLE) return;   // a texture gone
            const VkDescriptorBufferInfo blocks[2] = {{d.blocks, d.vertexBlock, d.vertexBytes}, {d.blocks, d.fragmentBlock, d.fragmentBytes}};
            VkWriteDescriptorSet writes[4];
            uint32_t count = 0;
            for (uint32_t b = 0; b < 2; b++) {
                if (blocks[b].range == 0) continue;
                writes[count] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                writes[count].dstBinding = b == 0 ? vkb::VERTEX_UBO_BINDING : vkb::FRAGMENT_UBO_BINDING;
                writes[count].descriptorCount = 1;
                writes[count].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                writes[count].pBufferInfo = &blocks[b];
                count++;
            }
            for (uint32_t s = 0; s < 2; s++) {
                writes[count] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                writes[count].dstBinding = vkb::TEXTURE_BINDING + s;
                writes[count].descriptorCount = 1;
                writes[count].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[count].pImageInfo = &images[s];
                count++;
            }
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.pipeline);
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.layout, 0, count, writes);
            // Flipped, as the backend's (and bgfx's): clip-space y up, row 0 at the top.
            const VkViewport viewport{0.0f, float(d.height), float(d.width), -float(d.height), 0.0f, 1.0f};
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &d.scissor);
            vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, d.reference);
            vkCmdBindVertexBuffers(cmd, 0, 1, &d.vertices, &d.vertexOffset);
            vkCmdBindIndexBuffer(cmd, d.indices, d.indexOffset, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexed(cmd, d.indexCount, 1, 0, 0, 0);
        }
    }

    struct VulkanRenderInterface::Impl {
        struct Mesh {
            vkb::Buffer buffer;   // the vertices, then the indices
            VkDeviceSize indexOffset = 0;
            uint32_t indexCount = 0;
        };
        // A target: its colour (multisampled for a layer, where the GPU can) and, multisampled, what it resolves to.
        struct Target {
            ImageRef colour, resolved;
            bool unresolved = false;   // drawn into since it was last resolved
            const ImageRef& sampled() const { return resolved ? resolved : colour; }
        };
        struct Rect { int x = 0, y = 0, w = 0, h = 0; };
        // What the open pass samples: ordered before it starts.
        struct Inputs {
            std::vector<gpu::Texture> textures;
            std::vector<ImageRef> images;
        };

        bool ready = false;
        gpu::Shader vertexShader;
        std::array<gpu::Shader, ProgramCount> fragmentShaders{};
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
        std::unordered_map<uint64_t, VkPipeline> pipelines;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        VkFormat stencilFormat = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags stencilAspect = 0;
        VkDeviceSize blockAlignment = 256;
        gpu::Texture white;

        // Uniform values as set, kept until set again (as bgfx keeps them), by name.
        std::unordered_map<std::string, std::vector<float>> values;

        std::unordered_map<uintptr_t, Mesh> meshes;
        uintptr_t nextMesh = 1;
        std::vector<Target> layers;   // [0] the base
        int layerTop = 0;
        Target postprocess[4];        // primary, secondary, tertiary, blend mask
        ImageRef stencil;             // shared by every layer
        int targetsWidth = 0, targetsHeight = 0;

        // This frame's.
        std::array<vkb::Buffer, vkb::FRAMES> stream{};   // transient vertices and uniform blocks, a buffer a frame in flight
        std::array<VkDeviceSize, vkb::FRAMES> streamUsed{};
        std::vector<Command> commands;
        std::shared_ptr<Inputs> inputs;
        const Image* current = nullptr;   // what the open pass draws into
        int currentWidth = 0, viewWidth = 0, viewHeight = 0;
        Kind currentKind = Kind::Layer;
        gpu::ViewId view = 0;
        int width = 0, height = 0;
        bool startedFromFrame = false;
        float transform[16];
        bool scissorOn = false;
        Rect scissor;
        bool clipMaskOn = false;
        uint8_t clipValue = 0;

        Impl();
        ~Impl();
        bool init();

        // ---- Pipelines -------------------------------------------------------------------------------
        VkPipeline pipeline(Program program, Write write, Stencil stencil, Kind kind) {
            const VkFormat format = kind == Kind::Window ? vkb::windowFormat() : COLOUR;
            const uint64_t key = uint64_t(program) | uint64_t(write) << 4 | uint64_t(stencil) << 8 | uint64_t(kind) << 12 |
                                 uint64_t(format) << 16;
            if (auto it = pipelines.find(key); it != pipelines.end()) return it->second;
            vkb::State& st = vkb::state();
            const vkb::ShaderVk& vs = st.shaders[vertexShader.id];
            const vkb::ShaderVk& fs = st.shaders[fragmentShaders[program].id];

            VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                         {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs.module;
            stages[0].pName = "main";
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = fs.module;
            stages[1].pName = "main";

            // Rml::Vertex: position, premultiplied colour bytes, UV; at the locations projv_glslc gives
            // POSITION (0), COLOR0 (4) and TEXCOORD0 (10).
            const VkVertexInputBindingDescription binding{0, sizeof(Rml::Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
            std::vector<VkVertexInputAttributeDescription> attributes;
            for (const vkb::ShaderVk::Attribute& a : vs.attributes) {
                if (a.location == 0) attributes.push_back({0, 0, VK_FORMAT_R32G32_SFLOAT, 0});
                else if (a.location == 4) attributes.push_back({4, 0, VK_FORMAT_R8G8B8A8_UNORM, 8});
                else if (a.location == 10) attributes.push_back({10, 0, VK_FORMAT_R32G32_SFLOAT, 12});
            }
            VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            input.vertexBindingDescriptionCount = 1;
            input.pVertexBindingDescriptions = &binding;
            input.vertexAttributeDescriptionCount = uint32_t(attributes.size());
            input.pVertexAttributeDescriptions = attributes.data();
            VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            viewport.viewportCount = 1;
            viewport.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE;
            raster.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            multisample.rasterizationSamples = kind == Kind::Layer ? samples : VK_SAMPLE_COUNT_1_BIT;

            VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            depth.stencilTestEnable = stencil != Stencil::Off;
            VkStencilOpState face{};
            face.failOp = face.depthFailOp = VK_STENCIL_OP_KEEP;
            face.compareMask = face.writeMask = 0xff;
            switch (stencil) {
                case Stencil::Off: face.compareOp = VK_COMPARE_OP_ALWAYS; face.passOp = VK_STENCIL_OP_KEEP; break;
                case Stencil::Equal: face.compareOp = VK_COMPARE_OP_EQUAL; face.passOp = VK_STENCIL_OP_KEEP; break;
                case Stencil::Set: face.compareOp = VK_COMPARE_OP_ALWAYS; face.passOp = VK_STENCIL_OP_REPLACE; break;
                // bgfx's INCR, which wraps.
                case Stencil::IncrementEqual: face.compareOp = VK_COMPARE_OP_EQUAL; face.passOp = VK_STENCIL_OP_INCREMENT_AND_WRAP; break;
            }
            depth.front = depth.back = face;

            VkPipelineColorBlendAttachmentState blend{};
            const VkColorComponentFlags rgb = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
            blend.colorWriteMask = write == Write::None ? 0 : write == Write::PremultipliedColour ? rgb : rgb | VK_COLOR_COMPONENT_A_BIT;
            if (write == Write::Premultiplied || write == Write::PremultipliedColour) {
                blend.blendEnable = VK_TRUE;
                blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blend.colorBlendOp = blend.alphaBlendOp = VK_BLEND_OP_ADD;
            }
            VkPipelineColorBlendStateCreateInfo colourBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            colourBlend.attachmentCount = 1;
            colourBlend.pAttachments = &blend;
            const VkDynamicState dynamic[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
            VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dynamicState.dynamicStateCount = 3;
            dynamicState.pDynamicStates = dynamic;

            VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachmentFormats = &format;
            if (kind == Kind::Layer) {
                rendering.stencilAttachmentFormat = stencilFormat;
                if (stencilAspect & VK_IMAGE_ASPECT_DEPTH_BIT) rendering.depthAttachmentFormat = stencilFormat;
            }

            VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            info.pNext = &rendering;
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &input;
            info.pInputAssemblyState = &assembly;
            info.pViewportState = &viewport;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depth;
            info.pColorBlendState = &colourBlend;
            info.pDynamicState = &dynamicState;
            info.layout = pipelineLayout;
            VkPipeline out = VK_NULL_HANDLE;
            vkb::check(vkCreateGraphicsPipelines(st.device, VK_NULL_HANDLE, 1, &info, nullptr, &out), "ui: vkCreateGraphicsPipelines");
            pipelines.emplace(key, out);
            return out;
        }

        // ---- Uniform blocks and transient vertices ----------------------------------------------------
        VkDeviceSize reserve(VkDeviceSize bytes, VkDeviceSize alignment, VkBuffer& buffer) {
            const uint32_t f = vkb::state().frameIndex;
            const VkDeviceSize at = vkb::reserve(stream[f], streamUsed[f], bytes, alignment,
                                                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
            buffer = stream[f].buffer;
            return at;
        }
        uint8_t* streamAt(VkDeviceSize at) { return stream[vkb::state().frameIndex].mapped + at; }

        void setUniform(const char* name, const float* value, size_t floats) { values[name].assign(value, value + floats); }

        // The blocks of a draw with `program` and the model-view-projection `mvp`, into the stream.
        void writeBlocks(Draw& d, Program program, const glm::mat4& mvp, const glm::mat4& model, const glm::mat4& projection) {
            vkb::State& st = vkb::state();
            const vkb::ShaderVk& vs = st.shaders[vertexShader.id];
            const vkb::ShaderVk& fs = st.shaders[fragmentShaders[program].id];
            auto block = [&](const vkb::ShaderVk& s, VkDeviceSize& offset, uint32_t& bytes, bool vertex) {
                bytes = s.blockSize;
                if (bytes == 0) return;
                offset = reserve(bytes, blockAlignment, d.blocks);
                uint8_t* out = streamAt(offset);
                std::memset(out, 0, bytes);
                for (const vkb::ShaderUniform& u : s.uniforms) {
                    const size_t room = bytes - std::min<size_t>(u.regIndex, bytes);
                    if (vertex && u.predefined >= 0) {
                        // u_modelViewProj, u_model, u_proj and u_viewProj as bgfx would set them; others identity.
                        const glm::mat4 m = u.predefined == 10 ? mvp : u.predefined == 8 ? model
                                          : (u.predefined == 4 || u.predefined == 6) ? projection : glm::mat4(1.0f);
                        std::memcpy(out + u.regIndex, glm::value_ptr(m), std::min<size_t>(u.type == 4 ? 64 : 16, room));
                        continue;
                    }
                    auto it = values.find(u.name);
                    if (it == values.end()) continue;
                    const size_t want = size_t(std::max<uint8_t>(u.num, 1)) * (u.type == 4 ? 64 : 16);
                    std::memcpy(out + u.regIndex, it->second.data(), std::min({want, room, it->second.size() * sizeof(float)}));
                }
            };
            block(vs, d.vertexBlock, d.vertexBytes, true);
            block(fs, d.fragmentBlock, d.fragmentBytes, false);
        }

        // ---- Targets and passes -------------------------------------------------------------------------
        void releaseTargets() {
            layers.clear();
            for (Target& t : postprocess) t = Target{};
            stencil.reset();
        }

        Target& layer(int index) {
            while (int(layers.size()) <= index) layers.emplace_back();
            Target& t = layers[size_t(index)];
            if (!t.colour) {
                if (!stencil)
                    stencil = makeImage(width, height, stencilFormat, samples, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                        stencilAspect, "ui: the layers' stencil");
                const bool msaa = samples != VK_SAMPLE_COUNT_1_BIT;
                t.colour = makeImage(width, height, COLOUR, samples,
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (msaa ? 0 : VK_IMAGE_USAGE_SAMPLED_BIT),
                                     VK_IMAGE_ASPECT_COLOR_BIT, "ui: a layer");
                if (msaa)
                    t.resolved = makeImage(width, height, COLOUR, VK_SAMPLE_COUNT_1_BIT,
                                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                           VK_IMAGE_ASPECT_COLOR_BIT, "ui: a layer's resolve");
            }
            return t;
        }

        Target& post(int index) {
            Target& t = postprocess[index];
            if (!t.colour)
                t.colour = makeImage(width, height, COLOUR, VK_SAMPLE_COUNT_1_BIT,
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                     VK_IMAGE_ASPECT_COLOR_BIT, "ui: a postprocess target");
            return t;
        }
        bool isLayer(const Target& t) const {
            return std::any_of(layers.begin(), layers.end(), [&](const Target& l) { return l.colour == t.colour; });
        }
        const Target& top() const { return layers[size_t(layerTop)]; }
        Rect region() const { return scissorOn ? scissor : Rect{0, 0, width, height}; }

        // A pass into `t` over (0, 0, w, h): ends the one before. A layer's draws go through the shared stencil.
        bool open(Target& t, int w, int h, bool clearColour = false, bool clearStencil = false) {
            if (!t.colour) return false;
            const bool layered = isLayer(t);
            if (layered) t.unresolved = true;
            current = t.colour.get();
            currentWidth = w;
            currentKind = layered ? Kind::Layer : Kind::Post;
            viewWidth = w;
            viewHeight = h;
            inputs = std::make_shared<Inputs>();
            commands.push_back([colour = t.colour, depth = layered ? stencil : nullptr, in = inputs, w, h, clearColour,
                                clearStencil](Recording& r) {
                r.end();
                for (gpu::Texture texture : in->textures) vkb::useTexture(r.cmd, texture, vkb::TextureUse::Sampled);
                std::vector<VkImageMemoryBarrier2> barriers;
                for (const ImageRef& image : in->images)
                    if (image->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) barrier(barriers, *image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                barrier(barriers, *colour, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                if (depth) barrier(barriers, *depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                flush(r.cmd, barriers);

                VkRenderingAttachmentInfo c{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                c.imageView = colour->view;
                c.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                c.loadOp = clearColour ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                c.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                VkRenderingAttachmentInfo s{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                VkRenderingAttachmentInfo z{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
                info.renderArea = {{0, 0}, {uint32_t(w), uint32_t(h)}};
                info.layerCount = 1;
                info.colorAttachmentCount = 1;
                info.pColorAttachments = &c;
                if (depth) {
                    s.imageView = depth->view;
                    s.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    s.loadOp = clearStencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                    s.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                    info.pStencilAttachment = &s;
                    if (depth->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {   // the depth is never used
                        z.imageView = depth->view;
                        z.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                        z.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                        z.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                        info.pDepthAttachment = &z;
                    }
                }
                vkCmdBeginRendering(r.cmd, &info);
                r.rendering = true;
            });
            return true;
        }

        bool target(Target& t) {
            if (current == t.colour.get() && currentWidth == width) return true;
            return open(t, width, height);
        }

        // A multisampled layer's samples averaged into what is sampled of it, if drawn into since.
        void resolve(Target& t) {
            if (!t.resolved || !t.unresolved) return;
            t.unresolved = false;
            current = nullptr;
            commands.push_back([colour = t.colour, resolved = t.resolved](Recording& r) {
                r.end();
                std::vector<VkImageMemoryBarrier2> barriers;
                barrier(barriers, *colour, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                barrier(barriers, *resolved, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                flush(r.cmd, barriers);
                VkRenderingAttachmentInfo c{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                c.imageView = colour->view;
                c.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                c.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                c.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                c.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
                c.resolveImageView = resolved->view;
                c.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
                info.renderArea = {{0, 0}, {uint32_t(colour->width), uint32_t(colour->height)}};
                info.layerCount = 1;
                info.colorAttachmentCount = 1;
                info.pColorAttachments = &c;
                vkCmdBeginRendering(r.cmd, &info);
                vkCmdEndRendering(r.cmd);
            });
        }

        // ---- Draws ----------------------------------------------------------------------------------------
        void sample(const Source& s) {
            if (!inputs) return;
            if (s.image) inputs->images.push_back(s.image);
            else inputs->textures.push_back(s.texture);
        }

        VkRect2D scissorRect(const Rect* clip) const {
            if (clip && clip->w > 0 && clip->h > 0) return {{clip->x, clip->y}, {uint32_t(clip->w), uint32_t(clip->h)}};
            return {{0, 0}, {uint32_t(viewWidth), uint32_t(viewHeight)}};
        }

        // Fills in what every draw has, and queues it in the open pass.
        void queue(Draw& d, Program program, Write write, Stencil stencilMode, uint8_t reference, const glm::mat4& model) {
            d.pipeline = pipeline(program, write, currentKind == Kind::Layer ? stencilMode : Stencil::Off, currentKind);
            d.layout = pipelineLayout;
            d.width = viewWidth;
            d.height = viewHeight;
            d.reference = reference;
            const glm::mat4 projection = glm::ortho(0.0f, float(viewWidth), float(viewHeight), 0.0f, -1.0f, 1.0f);
            writeBlocks(d, program, projection * model, model, projection);
            if (!d.mask.image && !d.mask.texture.valid()) d.mask.texture = white;
            sample(d.texture);
            sample(d.mask);
            commands.push_back([d](Recording& r) {
                if (r.rendering) record(r.cmd, d);
            });
        }

        void submit(const Mesh& m, Rml::Vector2f translation, gpu::Texture texture, Write write, Stencil stencilMode,
                    uint8_t reference, Program program) {
            glm::mat4 model = glm::make_mat4(transform);
            model = glm::translate(model, glm::vec3(translation.x, translation.y, 0.0f));
            Draw d;
            d.vertices = d.indices = m.buffer.buffer;
            d.indexOffset = m.indexOffset;
            d.indexCount = m.indexCount;
            d.scissor = scissorRect(scissorOn ? &scissor : nullptr);
            d.texture.texture = texture.valid() ? texture : white;
            queue(d, program, write, stencilMode, reference, model);
        }

        // A quad over the open pass's [0,w]x[0,h], sampling `source` from uv0 to uv1.
        void quad(Source source, int w, int h, float u0, float v0, float u1, float v1, Program program, Write write,
                  const Rect* clip, Stencil stencilMode = Stencil::Off, uint8_t reference = 0, Source mask = {}) {
            Draw d;
            const VkDeviceSize at = reserve(4 * sizeof(Rml::Vertex) + 6 * sizeof(int), 16, d.vertices);
            d.indices = d.vertices;
            Rml::Vertex* v = reinterpret_cast<Rml::Vertex*>(streamAt(at));
            const Rml::ColourbPremultiplied solid(255, 255, 255, 255);
            v[0] = Rml::Vertex{{0.0f, 0.0f}, solid, {u0, v0}};
            v[1] = Rml::Vertex{{float(w), 0.0f}, solid, {u1, v0}};
            v[2] = Rml::Vertex{{float(w), float(h)}, solid, {u1, v1}};
            v[3] = Rml::Vertex{{0.0f, float(h)}, solid, {u0, v1}};
            const int indices[6] = {0, 1, 2, 0, 2, 3};
            std::memcpy(streamAt(at) + 4 * sizeof(Rml::Vertex), indices, sizeof(indices));
            d.vertexOffset = at;
            d.indexOffset = at + 4 * sizeof(Rml::Vertex);
            d.indexCount = 6;
            d.scissor = scissorRect(clip);
            if (!source.image && !source.texture.valid()) source.texture = white;
            d.texture = std::move(source);
            d.mask = std::move(mask);
            queue(d, program, write, stencilMode, reference, glm::mat4(1.0f));
        }

        void colour(float r, float g, float b, float a) {
            const float c[4] = {r, g, b, a};
            setUniform("u_rmluiColour", c, 4);
        }

        // Drawn, not blitted: `from` may be a multisampled layer; what is sampled of it is resolved first.
        void copy(Target& from, Target& to) {
            resolve(from);
            const ImageRef source = from.sampled();
            if (!open(to, width, height)) return;
            colour(1, 1, 1, 1);
            quad({{}, source}, width, height, 0, 0, 1, 1, Pass, Write::Replace, nullptr);
        }

        // The clip mask's stencil set to `value` over the whole layer.
        void fullscreen(uint8_t value) {
            Draw d;
            const VkDeviceSize at = reserve(4 * sizeof(Rml::Vertex) + 6 * sizeof(int), 16, d.vertices);
            d.indices = d.vertices;
            Rml::Vertex* v = reinterpret_cast<Rml::Vertex*>(streamAt(at));
            const float w = float(width), h = float(height);
            const Rml::Vector2f corners[4] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
            for (int i = 0; i < 4; i++) v[i] = Rml::Vertex{corners[i], Rml::ColourbPremultiplied(255, 255, 255, 255), {0, 0}};
            const int indices[6] = {0, 1, 2, 0, 2, 3};
            std::memcpy(streamAt(at) + 4 * sizeof(Rml::Vertex), indices, sizeof(indices));
            d.vertexOffset = at;
            d.indexOffset = at + 4 * sizeof(Rml::Vertex);
            d.indexCount = 6;
            d.scissor = scissorRect(nullptr);
            d.texture.texture = white;
            queue(d, Geometry, Write::None, Stencil::Set, value, glm::mat4(1.0f));
        }

        void renderBlur(float desiredSigma, Target& sd, Target& temp, Rect window);
        void renderFilters(Rml::Span<const Rml::CompiledFilterHandle> handles);

        gpu::Texture createTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i dimensions, uint32_t sampler) {
            if (dimensions.x <= 0 || dimensions.y <= 0 || source.size() < size_t(dimensions.x) * dimensions.y * 4) return {};
            gpu::TextureDesc desc;
            desc.width = dimensions.x;
            desc.height = dimensions.y;
            desc.format = gpu::Format::RGBA8;
            desc.flags = gpu::SampleClamp | sampler;
            return gpu::createTexture(desc, std::span<const uint8_t>(source.data(), size_t(dimensions.x) * dimensions.y * 4));
        }
    };

    VulkanRenderInterface::Impl::Impl() { std::memcpy(transform, glm::value_ptr(glm::mat4(1.0f)), sizeof(transform)); }

    bool VulkanRenderInterface::Impl::init() {
        vkb::State& st = vkb::state();
        if (st.device == VK_NULL_HANDLE) {
            core::error("ui: no Vulkan device: the user layer will not draw");
            return false;
        }
        vertexShader = graphics::loadEngineShader("vs_rmlui");
        if (!vertexShader.valid()) {
            core::error("ui: no RmlUi shaders: the user layer will not draw");
            return false;
        }
        for (int i = 0; i < ProgramCount; i++) {
            fragmentShaders[size_t(i)] = graphics::loadEngineShader(FRAGMENT_SHADERS[i]);
            if (!fragmentShaders[size_t(i)].valid()) {
                core::error("ui: no engine shader '{}': the user layer will not draw", FRAGMENT_SHADERS[i]);
                return false;
            }
        }

        // The stencil: D24S8 where the GPU draws into it, else D32S8, else stencil alone.
        for (VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_S8_UINT}) {
            VkFormatProperties p{};
            vkGetPhysicalDeviceFormatProperties(st.physical, f, &p);
            if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
                stencilFormat = f;
                stencilAspect = f == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                break;
            }
        }
        if (stencilFormat == VK_FORMAT_UNDEFINED) {
            core::error("ui: no stencil format to draw into: the user layer will not draw");
            return false;
        }
        // Four samples where the GPU draws colour and the stencil so (RmlUi's rounded geometry and clip masks
        // have hard edges, which its own backends smooth the same way), as the bgfx renderer.
        const VkPhysicalDeviceLimits& limits = st.properties.limits;
        VkSampleCountFlags counts = limits.framebufferColorSampleCounts & limits.framebufferStencilSampleCounts;
        if (stencilAspect & VK_IMAGE_ASPECT_DEPTH_BIT) counts &= limits.framebufferDepthSampleCounts;
        samples = (counts & VK_SAMPLE_COUNT_4_BIT) ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT;
        blockAlignment = std::max<VkDeviceSize>(limits.minUniformBufferOffsetAlignment, 16);

        // The binding model the shaders are compiled to (V2.4): the uniform blocks at 0 and 1, stage s's
        // sampler at 2 + s; pushed each draw.
        VkDescriptorSetLayoutBinding bindings[4] = {};
        bindings[0] = {vkb::VERTEX_UBO_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        bindings[1] = {vkb::FRAGMENT_UBO_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        bindings[2] = {vkb::TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        bindings[3] = {vkb::TEXTURE_BINDING + 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        set.bindingCount = 4;
        set.pBindings = bindings;
        if (!vkb::check(vkCreateDescriptorSetLayout(st.device, &set, nullptr, &setLayout), "ui: vkCreateDescriptorSetLayout"))
            return false;
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &setLayout;
        if (!vkb::check(vkCreatePipelineLayout(st.device, &layout, nullptr, &pipelineLayout), "ui: vkCreatePipelineLayout"))
            return false;

        const uint32_t whitePixel = 0xffffffffu;
        gpu::TextureDesc desc;
        desc.format = gpu::Format::RGBA8;
        white = gpu::createTexture(desc, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&whitePixel), 4));
        return white.valid();
    }

    VulkanRenderInterface::Impl::~Impl() {
        for (auto& [id, m] : meshes) {
            vkb::Buffer b = m.buffer;
            vkb::deferDestroy([b]() mutable {
                if (deviceAlive()) vkb::destroyBuffer(b);
            });
        }
        meshes.clear();
        releaseTargets();
        for (vkb::Buffer& b : stream) {
            vkb::Buffer old = b;
            vkb::deferDestroy([old]() mutable {
                if (deviceAlive()) vkb::destroyBuffer(old);
            });
        }
        // Pipelines and layouts outlast any command still to be recorded with them.
        std::vector<VkPipeline> made;
        for (auto& [key, p] : pipelines) made.push_back(p);
        vkb::deferDestroy([made, setLayout = setLayout, pipelineLayout = pipelineLayout] {
            if (!deviceAlive()) return;
            VkDevice device = vkb::state().device;
            for (VkPipeline p : made) vkDestroyPipeline(device, p, nullptr);
            if (pipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
            if (setLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
        });
        if (deviceAlive()) {
            gpu::destroy(white);
            gpu::destroy(vertexShader);
            for (gpu::Shader s : fragmentShaders) gpu::destroy(s);
        }
    }

    // RmlUi's GL3 RenderBlur, as render_bgfx.cpp: halve down to a sigma of at most 3, blur vertically then
    // horizontally with seven taps clamped to the region, then scale back up into the region.
    void VulkanRenderInterface::Impl::renderBlur(float desiredSigma, Target& sd, Target& temp, Rect window) {
        int passLevel = 0;
        float sigma = 0.0f;
        sigmaToParameters(desiredSigma, passLevel, sigma);

        int x0 = window.x, y0 = window.y, x1 = window.x + window.w, y1 = window.y + window.h;
        const float uvScaleX = (width % 2 == 1) ? (1.0f - 1.0f / float(width)) : 1.0f;
        const float uvScaleY = (height % 2 == 1) ? (1.0f - 1.0f / float(height)) : 1.0f;
        for (int i = 0; i < passLevel; i++) {
            x0 = (x0 + 1) / 2;
            y0 = (y0 + 1) / 2;
            x1 = std::max(x1 / 2, x0);
            y1 = std::max(y1 / 2, y0);
            const bool fromSource = i % 2 == 0;
            Target& from = fromSource ? sd : temp;
            Target& to = fromSource ? temp : sd;
            const ImageRef source = from.colour;
            if (!open(to, width / 2, height / 2)) return;
            colour(1, 1, 1, 1);
            const Rect clip{x0, y0, x1 - x0, y1 - y0};
            quad({{}, source}, width / 2, height / 2, 0, 0, uvScaleX, uvScaleY, Pass, Write::Replace, &clip);
        }
        const Rect area{x0, y0, x1 - x0, y1 - y0};
        if (passLevel % 2 == 0) {   // the image must end up in temp
            if (!open(temp, width, height)) return;
            colour(1, 1, 1, 1);
            quad({{}, sd.colour}, width, height, 0, 0, 1, 1, Pass, Write::Replace, &area);
        }

        float weights[BLUR_WEIGHTS];
        blurWeights(sigma, weights);
        const float limits[4] = {(float(x0) + 0.5f) / float(width), (float(y0) + 0.5f) / float(height),
                                 (float(x1) - 0.5f) / float(width), (float(y1) - 0.5f) / float(height)};

        // Vertical, temp to sd.
        if (!open(sd, width, height)) return;
        const float vertical[4] = {0.0f, 1.0f / float(height), 0.0f, 0.0f};
        setUniform("u_rmluiWeights", weights, 4);
        setUniform("u_rmluiLimits", limits, 4);
        setUniform("u_rmluiTexel", vertical, 4);
        quad({{}, temp.colour}, width, height, 0, 0, 1, 1, Blur, Write::Replace, &area);

        // Horizontal, sd to temp, inside a cleared one-pixel border (so the upscale does not pull in stale texels).
        if (!open(temp, width, height)) return;
        colour(0, 0, 0, 0);
        const Rect border{std::max(x0 - 1, 0), std::max(y0 - 1, 0), std::min(x1 + 1, width) - std::max(x0 - 1, 0),
                          std::min(y1 + 1, height) - std::max(y0 - 1, 0)};
        quad({white, nullptr}, width, height, 0, 0, 1, 1, Pass, Write::Replace, &border);
        const float horizontal[4] = {1.0f / float(width), 0.0f, 0.0f, 0.0f};
        setUniform("u_rmluiWeights", weights, 4);
        setUniform("u_rmluiLimits", limits, 4);
        setUniform("u_rmluiTexel", horizontal, 4);
        quad({{}, sd.colour}, width, height, 0, 0, 1, 1, Blur, Write::Replace, &area);

        // Up, temp's reduced image to the window region of sd, bilinear.
        if (!open(sd, width, height)) return;
        colour(1, 1, 1, 1);
        const float scale = 1.0f / float(1 << passLevel);
        quad({{}, temp.colour}, width, height, 0, 0, scale, scale, Pass, Write::Replace, &window);
    }

    void VulkanRenderInterface::Impl::renderFilters(Rml::Span<const Rml::CompiledFilterHandle> handles) {
        for (Rml::CompiledFilterHandle handle : handles) {
            const Filter& f = filterOf(handle);
            const Rect clip = region();
            const Rect* scissored = scissorOn ? &clip : nullptr;
            switch (f.type) {
                case FilterType::Passthrough: {
                    const ImageRef source = post(0).colour;
                    if (!open(post(1), width, height)) return;
                    colour(f.blendFactor, f.blendFactor, f.blendFactor, f.blendFactor);
                    quad({{}, source}, width, height, 0, 0, 1, 1, Pass, Write::Replace, scissored);
                    std::swap(postprocess[0], postprocess[1]);
                    break;
                }
                case FilterType::Blur:
                    renderBlur(f.sigma, post(0), post(1), clip);
                    break;
                case FilterType::DropShadow: {
                    // The shadow (the image's alpha in the shadow's colour, moved by its offset) into secondary,
                    // blurred, then the image over it.
                    const ImageRef source = post(0).colour;
                    if (!open(post(1), width, height)) return;
                    const Rml::Colourf c = toFloat(f.colour);
                    colour(c.red, c.green, c.blue, c.alpha);
                    const float limits[4] = {(float(clip.x) + 0.5f) / float(width), (float(clip.y) + 0.5f) / float(height),
                                             (float(clip.x + clip.w) - 0.5f) / float(width),
                                             (float(clip.y + clip.h) - 0.5f) / float(height)};
                    setUniform("u_rmluiLimits", limits, 4);
                    const float du = -f.offset.x / float(width), dv = -f.offset.y / float(height);
                    quad({{}, source}, width, height, du, dv, 1.0f + du, 1.0f + dv, Shadow, Write::Replace, scissored);
                    if (f.sigma >= 0.5f) renderBlur(f.sigma, post(1), post(2), clip);
                    if (!open(post(1), width, height)) return;
                    colour(1, 1, 1, 1);
                    quad({{}, post(0).colour}, width, height, 0, 0, 1, 1, Pass, Write::Premultiplied, scissored);
                    std::swap(postprocess[0], postprocess[1]);
                    break;
                }
                case FilterType::ColorMatrix: {
                    const ImageRef source = post(0).colour;
                    if (!open(post(1), width, height)) return;
                    setUniform("u_rmluiMatrix", f.matrix.data(), 16);
                    quad({{}, source}, width, height, 0, 0, 1, 1, Matrix, Write::Replace, scissored);
                    std::swap(postprocess[0], postprocess[1]);
                    break;
                }
                case FilterType::MaskImage: {
                    const ImageRef source = post(0).colour, mask = post(3).colour;
                    if (!open(post(1), width, height)) return;
                    quad({{}, source}, width, height, 0, 0, 1, 1, Mask, Write::Replace, scissored, Stencil::Off, 0, {{}, mask});
                    std::swap(postprocess[0], postprocess[1]);
                    break;
                }
                case FilterType::Invalid:
                    break;
            }
        }
    }

    // ---- The interface -----------------------------------------------------------------------------------

    VulkanRenderInterface::VulkanRenderInterface() : impl(std::make_unique<Impl>()) { impl->ready = impl->init(); }
    VulkanRenderInterface::~VulkanRenderInterface() = default;
    bool VulkanRenderInterface::ready() const { return impl->ready; }

    void VulkanRenderInterface::beginFrame(gpu::ViewId, gpu::ViewId lastView, int w, int h, gpu::Texture frameTexture) {
        Impl& s = *impl;
        if (w != s.targetsWidth || h != s.targetsHeight) {
            s.releaseTargets();
            s.targetsWidth = w;
            s.targetsHeight = h;
        }
        s.view = lastView;   // one view does it all: no view is spent on a change of target
        s.width = w;
        s.height = h;
        s.layerTop = 0;
        s.scissorOn = false;
        s.clipMaskOn = false;
        s.clipValue = 0;
        s.current = nullptr;
        s.commands.clear();
        s.inputs.reset();
        s.streamUsed[vkb::state().frameIndex] = 0;   // the frame in flight this slot held is done
        std::memcpy(s.transform, glm::value_ptr(glm::mat4(1.0f)), sizeof(s.transform));

        // The base layer: the scene, when there is a frame texture (D18), else nothing.
        Impl::Target& base = s.layer(0);
        s.startedFromFrame = frameTexture.valid();
        if (s.startedFromFrame) {
            if (s.open(base, w, h, false, true)) {
                s.colour(1, 1, 1, 1);
                s.quad({frameTexture, nullptr}, w, h, 0, 0, 1, 1, Pass, Write::Replace, nullptr);
            }
        } else {
            s.open(base, w, h, true, true);
        }
    }

    void VulkanRenderInterface::endFrame() {
        Impl& s = *impl;
        // The base layer, resolved and made readable, then (inside the view's rendering) to the window: all of
        // it (the scene came from it), or the UI over what is there.
        Impl::Target& base = s.layer(0);
        s.resolve(base);
        const ImageRef source = base.sampled();
        s.commands.push_back([source](Recording& r) {
            r.end();
            std::vector<VkImageMemoryBarrier2> barriers;
            barrier(barriers, *source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            flush(r.cmd, barriers);
        });
        vkb::Callback outside;
        outside.beforeRendering = true;
        outside.record = [commands = std::make_shared<std::vector<Command>>(std::move(s.commands))](VkCommandBuffer cmd) {
            Recording r{cmd};
            for (const Command& c : *commands) c(r);
            r.end();
        };
        s.commands.clear();
        vkb::addCallback(s.view, std::move(outside));

        // The window's draw, recorded inside the view's rendering (the commands queued by quad() are not).
        s.current = nullptr;
        s.currentKind = Kind::Window;
        s.viewWidth = s.width;
        s.viewHeight = s.height;
        s.inputs.reset();
        s.colour(1, 1, 1, 1);
        s.quad({{}, source}, s.width, s.height, 0, 0, 1, 1, Pass, s.startedFromFrame ? Write::Replace : Write::PremultipliedColour, nullptr);
        Command window = std::move(s.commands.back());
        s.commands.clear();
        vkb::Callback inside;
        inside.record = [window = std::move(window)](VkCommandBuffer cmd) {
            Recording r{cmd, true};   // the view's own rendering, open
            window(r);
        };
        vkb::addCallback(s.view, std::move(inside));
        gpu::setView(s.view, gpu::Target{}, {s.width, s.height});
        gpu::setViewClear(s.view, false);
        gpu::setViewName(s.view, "user ui");
    }

    Rml::CompiledGeometryHandle VulkanRenderInterface::CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) {
        if (vertices.empty() || indices.empty()) return 0;
        const VkDeviceSize vertexBytes = vertices.size() * sizeof(Rml::Vertex);
        const VkDeviceSize indexBytes = indices.size() * sizeof(int);
        const VkDeviceSize indexOffset = (vertexBytes + 3) / 4 * 4;
        Impl::Mesh m;
        // Host-visible: UI geometry is small, and RmlUi compiles it once.
        m.buffer = vkb::createBuffer(indexOffset + indexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, true);
        if (m.buffer.buffer == VK_NULL_HANDLE) return 0;
        std::memcpy(m.buffer.mapped, vertices.data(), vertexBytes);
        std::memcpy(m.buffer.mapped + indexOffset, indices.data(), indexBytes);
        vmaFlushAllocation(vkb::state().allocator, m.buffer.allocation, 0, VK_WHOLE_SIZE);
        m.indexOffset = indexOffset;
        m.indexCount = uint32_t(indices.size());
        const uintptr_t id = impl->nextMesh++;
        impl->meshes.emplace(id, m);
        return id;
    }

    void VulkanRenderInterface::RenderGeometry(Rml::CompiledGeometryHandle handle, Rml::Vector2f translation, Rml::TextureHandle texture) {
        Impl& s = *impl;
        auto it = s.meshes.find(handle);
        if (it == s.meshes.end() || !s.target(s.layers[size_t(s.layerTop)])) return;
        s.submit(it->second, translation, texture ? fromRml(texture) : s.white, Write::Premultiplied,
                 s.clipMaskOn ? Stencil::Equal : Stencil::Off, s.clipValue, Geometry);
    }

    void VulkanRenderInterface::ReleaseGeometry(Rml::CompiledGeometryHandle handle) {
        auto it = impl->meshes.find(handle);
        if (it == impl->meshes.end()) return;
        vkb::Buffer b = it->second.buffer;
        vkb::deferDestroy([b]() mutable {
            if (deviceAlive()) vkb::destroyBuffer(b);
        });
        impl->meshes.erase(it);
    }

    Rml::TextureHandle VulkanRenderInterface::LoadTexture(Rml::Vector2i& dimensions, const Rml::String& source) {
        std::vector<Rml::byte> pixels;
        bool pixel = false;
        if (!loadImage(source, dimensions, pixels, pixel)) return 0;
        const gpu::Texture t = impl->createTexture(pixels, dimensions, pixel ? uint32_t(gpu::SamplePoint) : 0u);
        return t.valid() ? toRml(t) : 0;
    }

    Rml::TextureHandle VulkanRenderInterface::GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i dimensions) {
        const gpu::Texture t = impl->createTexture(source, dimensions, 0);
        return t.valid() ? toRml(t) : 0;
    }

    void VulkanRenderInterface::ReleaseTexture(Rml::TextureHandle texture) {
        if (texture) gpu::destroy(fromRml(texture));
    }

    void VulkanRenderInterface::EnableScissorRegion(bool enable) { impl->scissorOn = enable; }

    void VulkanRenderInterface::SetScissorRegion(Rml::Rectanglei r) {
        Impl& s = *impl;
        const int x = std::clamp(r.Left(), 0, s.width), y = std::clamp(r.Top(), 0, s.height);
        s.scissor = {x, y, std::clamp(r.Left() + r.Width(), 0, s.width) - x, std::clamp(r.Top() + r.Height(), 0, s.height) - y};
    }

    void VulkanRenderInterface::EnableClipMask(bool enable) { impl->clipMaskOn = enable; }

    // The clip mask is the layers' shared stencil, as RmlUi's GL3 backend keeps it: inside the mask the stencil
    // equals clipValue. Set and SetInverse rewrite all of it; Intersect raises the value where the new geometry
    // falls inside the old mask.
    void VulkanRenderInterface::RenderToClipMask(Rml::ClipMaskOperation operation, Rml::CompiledGeometryHandle handle,
                                                 Rml::Vector2f translation) {
        Impl& s = *impl;
        auto it = s.meshes.find(handle);
        if (it == s.meshes.end() || !s.target(s.layers[size_t(s.layerTop)])) return;
        const bool wasScissored = s.scissorOn;
        s.scissorOn = false;   // the mask is the whole of the geometry
        switch (operation) {
            case Rml::ClipMaskOperation::Set:
                s.fullscreen(0);
                s.clipValue = 1;
                s.submit(it->second, translation, s.white, Write::None, Stencil::Set, 1, Geometry);
                break;
            case Rml::ClipMaskOperation::SetInverse:
                s.fullscreen(1);
                s.clipValue = 1;
                s.submit(it->second, translation, s.white, Write::None, Stencil::Set, 0, Geometry);
                break;
            case Rml::ClipMaskOperation::Intersect:
                s.submit(it->second, translation, s.white, Write::None, Stencil::IncrementEqual, s.clipValue, Geometry);
                s.clipValue++;
                break;
        }
        s.scissorOn = wasScissored;
    }

    void VulkanRenderInterface::SetTransform(const Rml::Matrix4f* matrix) {
        if (matrix) std::memcpy(impl->transform, matrix->data(), sizeof(impl->transform));
        else std::memcpy(impl->transform, glm::value_ptr(glm::mat4(1.0f)), sizeof(impl->transform));
    }

    Rml::LayerHandle VulkanRenderInterface::PushLayer() {
        Impl& s = *impl;
        s.layerTop++;
        s.open(s.layer(s.layerTop), s.width, s.height, true, false);   // its colour only: the stencil is shared
        return Rml::LayerHandle(s.layerTop);
    }

    void VulkanRenderInterface::PopLayer() {
        if (impl->layerTop > 0) impl->layerTop--;
    }

    void VulkanRenderInterface::CompositeLayers(Rml::LayerHandle source, Rml::LayerHandle destination, Rml::BlendMode mode,
                                                Rml::Span<const Rml::CompiledFilterHandle> filters) {
        Impl& s = *impl;
        s.copy(s.layer(int(source)), s.post(0));
        s.renderFilters(filters);
        const ImageRef filtered = s.post(0).colour;
        if (!s.target(s.layer(int(destination)))) return;
        s.colour(1, 1, 1, 1);
        const Impl::Rect clip = s.region();
        // Through the clip mask when one is on: a backdrop is composited back through the element's rounded
        // border this way (RmlUi's GL3 backend leaves its stencil test on for this draw).
        s.quad({{}, filtered}, s.width, s.height, 0, 0, 1, 1, Pass, mode == Rml::BlendMode::Replace ? Write::Replace : Write::Premultiplied,
               s.scissorOn ? &clip : nullptr, s.clipMaskOn ? Stencil::Equal : Stencil::Off, s.clipValue);
    }

    Rml::TextureHandle VulkanRenderInterface::SaveLayerAsTexture() {
        Impl& s = *impl;
        const Impl::Rect bounds = s.region();
        if (bounds.w <= 0 || bounds.h <= 0) return 0;
        gpu::TextureDesc desc;
        desc.width = bounds.w;
        desc.height = bounds.h;
        desc.format = gpu::Format::RGBA8;
        desc.flags = gpu::CopyDst | gpu::SampleClamp;
        const gpu::Texture texture = gpu::createTexture(desc);
        if (!texture.valid()) return 0;
        // Resolved into a postprocess target first (a layer is multisampled), then copied out of it.
        s.copy(s.layers[size_t(s.layerTop)], s.post(0));
        s.current = nullptr;
        s.commands.push_back([from = s.post(0).colour, texture, bounds](Recording& r) {
            r.end();
            std::vector<VkImageMemoryBarrier2> barriers;
            barrier(barriers, *from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            flush(r.cmd, barriers);
            vkb::useTexture(r.cmd, texture, vkb::TextureUse::CopyDst);
            vkb::TextureVk* t = vkb::texture(texture);
            if (t == nullptr) return;
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffset = {bounds.x, bounds.y, 0};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {uint32_t(bounds.w), uint32_t(bounds.h), 1};
            vkCmdCopyImage(r.cmd, from->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &region);
        });
        return toRml(texture);
    }

    Rml::CompiledFilterHandle VulkanRenderInterface::SaveLayerAsMaskImage() {
        impl->copy(impl->layers[size_t(impl->layerTop)], impl->post(3));
        return maskImageFilter();
    }

    Rml::CompiledFilterHandle VulkanRenderInterface::CompileFilter(const Rml::String& name, const Rml::Dictionary& parameters) {
        return compileFilter(name, parameters);
    }
    void VulkanRenderInterface::ReleaseFilter(Rml::CompiledFilterHandle filter) { releaseFilter(filter); }

    Rml::CompiledShaderHandle VulkanRenderInterface::CompileShader(const Rml::String& name, const Rml::Dictionary& parameters) {
        return compileShader(name, parameters);
    }

    void VulkanRenderInterface::RenderShader(Rml::CompiledShaderHandle handle, Rml::CompiledGeometryHandle geometry,
                                             Rml::Vector2f translation, Rml::TextureHandle) {
        Impl& s = *impl;
        auto it = s.meshes.find(geometry);
        if (!handle || it == s.meshes.end() || !s.target(s.layers[size_t(s.layerTop)])) return;
        const Shader& shader = shaderOf(handle);
        float colours[MAX_STOPS * 4] = {};
        float positions[MAX_STOPS] = {};
        for (size_t i = 0; i < shader.colours.size(); i++) {
            colours[i * 4 + 0] = shader.colours[i].red;
            colours[i * 4 + 1] = shader.colours[i].green;
            colours[i * 4 + 2] = shader.colours[i].blue;
            colours[i * 4 + 3] = shader.colours[i].alpha;
            positions[i] = shader.positions[i];
        }
        const float gradient[4] = {float(int(shader.function)), float(shader.colours.size()), 0.0f, 0.0f};
        const float pv[4] = {shader.p.x, shader.p.y, shader.v.x, shader.v.y};
        s.setUniform("u_rmluiGradient", gradient, 4);
        s.setUniform("u_rmluiGradientPV", pv, 4);
        s.setUniform("u_rmluiStopColours", colours, MAX_STOPS * 4);
        s.setUniform("u_rmluiStopPositions", positions, MAX_STOPS);
        s.submit(it->second, translation, s.white, Write::Premultiplied, s.clipMaskOn ? Stencil::Equal : Stencil::Off, s.clipValue,
                 Gradient);
    }

    void VulkanRenderInterface::ReleaseShader(Rml::CompiledShaderHandle handle) { releaseShader(handle); }
}
