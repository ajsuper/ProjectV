// The Vulkan backend's frame (docs/plans/vulkan-backend.md, V1, V3): views recorded through the frame and
// run in order at frame() (V1.4); before each, one batch of barriers derived from what it reads and writes
// (V3.1); each draw's bindings pushed (V3.2); two frames in flight (D7), timestamps per view while
// profiling, readbacks and screenshots that never wait (V1.6).
#include "vk_backend.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <unordered_map>

#include "core/log.h"

namespace projv::gpu::vk {
    bool createSwapchain();   // vk_device.cpp

    namespace {
        double nowMs() {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        uint32_t callbackBarriers = 0;   // issued by useTexture this frame

        // Two a view, then the frame's start and end and the end of its uploads.
        constexpr uint32_t FRAME_START = 2 * VIEW_SLOTS, FRAME_END = FRAME_START + 1, UPLOADS_END = FRAME_START + 2;
        constexpr uint32_t QUERIES = FRAME_START + 3;

        // What a command does with an image (V3.1): the layout it needs, the stages and accesses it uses, and
        // whether it writes. Sampling is the one read in a shader; drawing into an attachment loads, blends
        // and stores, so it reads and writes.
        struct Use {
            VkImageLayout layout;
            VkPipelineStageFlags2 stages;
            VkAccessFlags2 access;
            bool write;
        };
        constexpr Use SAMPLED{VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, false};
        constexpr Use ATTACHMENT{VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, true};
        // A compute pass's (docs/plans/compute-passes.md): sampled in the compute stage, and written as a storage
        // image (GENERAL; written whole, so a write after a write or read is ordered, as an attachment's).
        constexpr Use SAMPLED_COMPUTE{VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, false};
        constexpr Use STORAGE{VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, true};
        // A storage buffer's (C2), as an image's without the layout.
        struct BufferUse {
            VkPipelineStageFlags2 stages;
            VkAccessFlags2 access;
            bool write;
        };
        constexpr BufferUse BUFFER_READ{VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, false};
        constexpr BufferUse BUFFER_WRITE{VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                         VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, true};
        constexpr BufferUse BUFFER_INDIRECT{VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, false};
        constexpr BufferUse BUFFER_COPY_DST{VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true};
        constexpr BufferUse BUFFER_COPY_SRC{VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, false};
        constexpr Use COPY_SRC{VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, false};
        constexpr Use COPY_DST{VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true};
        constexpr Use CLEAR_DST{VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true};

        // The barriers a pass needs before it starts, gathered from each use of each image and issued as one
        // vkCmdPipelineBarrier2 (D5). An image is ordered after its last write (a read after write, or a
        // write after write), after its reads since (a write after read: execution only), and moved to the
        // layout the use needs. Reads in the layout they already have, by stages already ordered, need nothing.
        class Barriers {
        public:
            void need(TextureVk& t, const Use& use) {
                const bool relayout = t.layout != use.layout;
                VkPipelineStageFlags2 src = 0;
                VkAccessFlags2 srcAccess = 0;
                if (relayout || use.write) {
                    src = t.writeStages | t.readStages;
                    srcAccess = t.writeAccess;
                } else if (t.writeStages != 0 && (t.readStages & use.stages) != use.stages) {
                    src = t.writeStages;
                    srcAccess = t.writeAccess;
                }
                if (relayout || src != 0) {
                    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                    b.srcStageMask = src != 0 ? src : VK_PIPELINE_STAGE_2_NONE;
                    b.srcAccessMask = srcAccess;
                    b.dstStageMask = use.stages;
                    b.dstAccessMask = use.access;
                    b.oldLayout = t.layout;
                    b.newLayout = use.layout;
                    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.image = t.image;
                    b.subresourceRange = {t.aspect, 0, 1, 0, t.layers};
                    list_.push_back(b);
                }
                if (use.write) {
                    t.writeStages = use.stages;
                    t.writeAccess = use.access;
                    t.readStages = 0;
                } else if (relayout) {
                    // The layout change is the last write; this barrier ordered it before these stages.
                    t.writeStages = 0;
                    t.writeAccess = 0;
                    t.readStages = use.stages;
                } else {
                    t.readStages |= use.stages;
                }
                t.layout = use.layout;
            }
            // The same for a storage buffer: after its last write, and a write after its reads since.
            void need(StorageBufferVk& b, const BufferUse& use) {
                VkPipelineStageFlags2 src = 0;
                VkAccessFlags2 srcAccess = 0;
                if (use.write) {
                    src = b.writeStages | b.readStages;
                    srcAccess = b.writeAccess;
                } else if (b.writeStages != 0 && (b.readStages & use.stages) != use.stages) {
                    src = b.writeStages;
                    srcAccess = b.writeAccess;
                }
                if (src != 0) {
                    VkBufferMemoryBarrier2 m{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
                    m.srcStageMask = src;
                    m.srcAccessMask = srcAccess;
                    m.dstStageMask = use.stages;
                    m.dstAccessMask = use.access;
                    m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    m.buffer = b.memory.buffer;
                    m.offset = 0;
                    m.size = VK_WHOLE_SIZE;
                    buffers_.push_back(m);
                }
                if (use.write) {
                    b.writeStages = use.stages;
                    b.writeAccess = use.access;
                    b.readStages = 0;
                } else {
                    b.readStages |= use.stages;
                }
            }
            // Issues what was gathered, if anything.
            void flush(VkCommandBuffer cmd) {
                if (list_.empty() && buffers_.empty()) return;
                VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                dep.imageMemoryBarrierCount = uint32_t(list_.size());
                dep.pImageMemoryBarriers = list_.data();
                dep.bufferMemoryBarrierCount = uint32_t(buffers_.size());
                dep.pBufferMemoryBarriers = buffers_.data();
                vkCmdPipelineBarrier2(cmd, &dep);
                issued_ += uint32_t(list_.size() + buffers_.size());
                list_.clear();
                buffers_.clear();
            }
            uint32_t issued() const { return issued_; }

        private:
            std::vector<VkImageMemoryBarrier2> list_;
            std::vector<VkBufferMemoryBarrier2> buffers_;
            uint32_t issued_ = 0;
        };

        // 0xRRGGBBAA as the attachment's clear value.
        VkClearValue clearValue(uint32_t rgba, Format format) {
            VkClearValue v{};
            const uint32_t c[4] = {rgba >> 24, (rgba >> 16) & 0xff, (rgba >> 8) & 0xff, rgba & 0xff};
            const bool integer = format == Format::R8I || format == Format::R8U || format == Format::R16I || format == Format::R16U ||
                                 format == Format::R32I || format == Format::R32U || format == Format::RG8I || format == Format::RG8U ||
                                 format == Format::RG16I || format == Format::RG16U || format == Format::RG32I ||
                                 format == Format::RG32U || format == Format::RGB8I || format == Format::RGB8U ||
                                 format == Format::RGBA8I || format == Format::RGBA8U || format == Format::RGBA16I ||
                                 format == Format::RGBA16U || format == Format::RGBA32I || format == Format::RGBA32U;
            for (int i = 0; i < 4; i++) {
                if (integer) v.color.uint32[i] = c[i];
                else v.color.float32[i] = float(c[i]) / 255.0f;
            }
            return v;
        }

        VkPipeline pipeline(ProgramVk& p, const PipelineKey& key) {
            if (auto it = p.pipelines.find(key); it != p.pipelines.end()) return it->second;
            State& st = state();
            const ShaderVk& vs = st.shaders[p.vertex.id];
            const ShaderVk& fs = st.shaders[p.fragment.id];

            VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                         {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs.module;
            stages[0].pName = "main";
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = fs.module;
            stages[1].pName = "main";

            // The quad: position then UV, 20 bytes a vertex, at the locations the shader gave them. Any other
            // input (vs_quad's a_color0) reads zeros from a second binding that does not advance.
            const VkVertexInputBindingDescription bindings[2] = {{0, 20, VK_VERTEX_INPUT_RATE_VERTEX},
                                                                 {1, 0, VK_VERTEX_INPUT_RATE_VERTEX}};
            std::vector<VkVertexInputAttributeDescription> attributes;
            for (const ShaderVk::Attribute& a : vs.attributes) {
                if (a.quad == 0) attributes.push_back({a.location, 0, VK_FORMAT_R32G32B32_SFLOAT, 0});
                else if (a.quad == 1) attributes.push_back({a.location, 0, VK_FORMAT_R32G32_SFLOAT, 12});
                else attributes.push_back({a.location, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0});
            }
            VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            vertexInput.vertexBindingDescriptionCount = 2;
            vertexInput.pVertexBindingDescriptions = bindings;
            vertexInput.vertexAttributeDescriptionCount = uint32_t(attributes.size());
            vertexInput.pVertexAttributeDescriptions = attributes.data();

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
            multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};

            std::array<VkPipelineColorBlendAttachmentState, 8> blends{};
            for (uint8_t i = 0; i < key.count; i++) {
                VkPipelineColorBlendAttachmentState& b = blends[i];
                b.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                if (key.blend != Blend::None) {
                    b.blendEnable = VK_TRUE;
                    b.srcColorBlendFactor = key.blend == Blend::Alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
                    b.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    b.colorBlendOp = VK_BLEND_OP_ADD;
                    // bgfx's BLEND_FUNC sets alpha with the same factors as colour.
                    b.srcAlphaBlendFactor = b.srcColorBlendFactor;
                    b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    b.alphaBlendOp = VK_BLEND_OP_ADD;
                }
            }
            VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            blend.attachmentCount = key.count;
            blend.pAttachments = blends.data();
            const VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dynamic.dynamicStateCount = 2;
            dynamic.pDynamicStates = dynamics;

            VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            rendering.colorAttachmentCount = key.count;
            rendering.pColorAttachmentFormats = key.formats.data();

            VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
            info.stageCount = 2;
            info.pStages = stages;
            info.pVertexInputState = &vertexInput;
            info.pInputAssemblyState = &assembly;
            info.pViewportState = &viewport;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = &depth;
            info.pColorBlendState = &blend;
            info.pDynamicState = &dynamic;
            info.layout = p.layout;
            VkPipeline out = VK_NULL_HANDLE;
            if (!check(vkCreateGraphicsPipelines(st.device, VK_NULL_HANDLE, 1, &info, nullptr, &out), "vkCreateGraphicsPipelines"))
                core::error("vulkan: no pipeline for {} + {}", vs.name, fs.name);
            p.pipelines[key] = out;
            return out;
        }

        // The ray scene's descriptor write (ray queries, vk_rays.cpp); `rays` holds the structure and outlives the write.
        VkWriteDescriptorSet rayWrite(VkWriteDescriptorSetAccelerationStructureKHR& rays, const VkAccelerationStructureKHR& structure) {
            rays.accelerationStructureCount = 1;
            rays.pAccelerationStructures = &structure;
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &rays};
            w.dstBinding = RAY_SCENE_BINDING;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            return w;
        }

        // The sampler declarations of both stages, once each, with the binding they use.
        template <typename F>
        void forEachSampler(const ProgramVk& p, F&& f) {
            State& st = state();
            uint32_t seen = 0;
            for (Shader s : {p.vertex, p.fragment}) {
                const ShaderVk& shader = st.shaders[s.id];
                for (const ShaderUniform& u : shader.samplers) {
                    const uint32_t stage = uint32_t(u.regIndex) - TEXTURE_BINDING;
                    if (stage >= STAGES || (seen & (1u << stage))) continue;
                    seen |= 1u << stage;
                    f(stage, u);
                }
            }
        }

        // Which texture a draw samples at a stage: the one bound, or a placeholder of the right kind.
        Texture sampledTexture(const Draw& d, uint32_t stage, const ShaderUniform& u) {
            const Texture bound = d.stages[stage].texture;
            if (texture(bound) != nullptr) return bound;
            const int component = u.texComponent == 1 ? 1 : u.texComponent == 2 ? 2 : 0;
            return state().placeholders[component][u.texDimension == 0x03 ? 1 : 0];
        }

        // A uniform block's bytes, as the draw sees them: the named values as set now, the predefined ones
        // for a fullscreen quad over the view.
        void writeBlock(uint8_t* out, const ShaderVk& s, core::ivec2 size) {
            State& st = state();
            std::memset(out, 0, s.blockSize);
            static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            for (const ShaderUniform& u : s.uniforms) {
                uint8_t* at = out + u.regIndex;
                const size_t room = s.blockSize - std::min<size_t>(u.regIndex, s.blockSize);
                if (u.predefined >= 0) {
                    float v[16] = {};
                    if (u.predefined == 0) {   // u_viewRect
                        v[2] = float(size.x);
                        v[3] = float(size.y);
                    } else if (u.predefined == 1) {   // u_viewTexel
                        v[0] = size.x > 0 ? 1.0f / float(size.x) : 0.0f;
                        v[1] = size.y > 0 ? 1.0f / float(size.y) : 0.0f;
                    } else if (u.predefined == 11) {   // u_alphaRef4
                    } else {
                        std::memcpy(v, identity, sizeof(identity));
                    }
                    std::memcpy(at, v, std::min<size_t>(u.type == 4 ? 64 : 16, room));
                    continue;
                }
                auto it = st.uniformByName.find(u.name);
                if (it == st.uniformByName.end()) continue;
                const UniformVk& value = st.uniforms[it->second];
                const size_t n = std::min<size_t>(std::max<uint8_t>(u.num, 1), value.count);
                if (u.type == 3) {   // mat3: three vec4 columns each
                    for (size_t e = 0; e < n; e++)
                        for (int c = 0; c < 3; c++)
                            if ((e * 3 + c) * 16 + 12 <= room)
                                std::memcpy(at + (e * 3 + c) * 16, &value.value[e * 9 + c * 3], 12);
                } else {
                    const size_t bytes = n * (u.type == 4 ? 64 : 16);
                    std::memcpy(at, value.value.data(), std::min({bytes, room, value.value.size() * sizeof(float)}));
                }
            }
        }

        void writeTga(const std::string& path, const uint8_t* bgra, int width, int height, bool rgba) {
            std::FILE* file = std::fopen((path + ".tga").c_str(), "wb");
            if (file == nullptr) {
                core::error("vulkan: cannot write the screenshot {}.tga", path);
                return;
            }
            uint8_t header[18] = {};
            header[2] = 2;   // uncompressed true colour
            header[12] = uint8_t(width & 0xff);
            header[13] = uint8_t(width >> 8);
            header[14] = uint8_t(height & 0xff);
            header[15] = uint8_t(height >> 8);
            header[16] = 32;
            header[17] = 0x28;   // eight alpha bits, row 0 at the top
            std::fwrite(header, 1, sizeof(header), file);
            std::vector<uint8_t> row(size_t(width) * 4);
            for (int y = 0; y < height; y++) {
                std::memcpy(row.data(), bgra + size_t(y) * width * 4, row.size());
                if (rgba)
                    for (size_t x = 0; x < row.size(); x += 4) std::swap(row[x], row[x + 2]);
                std::fwrite(row.data(), 1, row.size(), file);
            }
            std::fclose(file);
            core::info("vulkan: saved {}.tga", path);
        }

        // Frame `f` is done on the GPU: hand back what it read, its times, and free what it held.
        void finish(Frame& f) {
            State& st = state();
            for (const Readback& r : f.readbacks) {
                // Not recorded (the texture went first, or the device ended before the frame): failed.
                if (f.submitted && r.mapped != nullptr) {
                    std::memcpy(r.out->value.texels.data(), r.mapped, r.bytes);
                    r.out->status = Pending<Image>::Status::Ready;
                } else {
                    r.out->status = Pending<Image>::Status::Failed;
                }
            }
            f.readbacks.clear();
            for (const BufferReadback& r : f.bufferReadbacks) {
                if (f.submitted && r.mapped != nullptr) {
                    std::memcpy(r.out->value.data(), r.mapped, r.bytes);
                    r.out->status = Pending<std::vector<uint8_t>>::Status::Ready;
                } else {
                    r.out->status = Pending<std::vector<uint8_t>>::Status::Failed;
                }
            }
            f.bufferReadbacks.clear();
            // A screenshot is a file of up to tens of MB: written on a thread of its own, so the frame that
            // hands it back does not stall on the disk. A few at a time, so a recording cannot outrun it.
            for (const Screenshot& s : f.screenshots) {
                if (!f.submitted) continue;
                while (st.screenshotWrites.size() >= 4) {
                    st.screenshotWrites.front().wait();
                    st.screenshotWrites.erase(st.screenshotWrites.begin());
                }
                std::vector<uint8_t> pixels(s.mapped, s.mapped + size_t(s.width) * s.height * 4);
                st.screenshotWrites.push_back(std::async(std::launch::async,
                    [path = s.path, pixels = std::move(pixels), width = s.width, height = s.height,
                     rgba = st.swapchainFormat == VK_FORMAT_R8G8B8A8_UNORM] { writeTga(path, pixels.data(), width, height, rgba); }));
            }
            f.screenshots.clear();
            std::erase_if(st.screenshotWrites, [](std::future<void>& w) {
                return w.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            });

            if (!f.timedViews.empty()) {
                // Only the queries written: one reset and never written reads as not ready, failing the whole read.
                std::vector<uint64_t> ticks(QUERIES, 0);
                const uint32_t used = f.timedViews.back().second + 2;
                if (vkGetQueryPoolResults(st.device, f.timestamps, 0, used, used * sizeof(uint64_t), ticks.data(),
                                          sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
                    vkGetQueryPoolResults(st.device, f.timestamps, FRAME_START, 3, 3 * sizeof(uint64_t), ticks.data() + FRAME_START,
                                          sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    const double toMs = double(st.timestampPeriod) / 1e6;
                    FrameStats& stats = st.stats;
                    stats.passes.clear();
                    for (const auto& [view, query] : f.timedViews)
                        stats.passes.push_back({view, st.views[view].name, double(ticks[query + 1] - ticks[query]) * toMs});
                    stats.gpuMs = double(ticks[FRAME_END] - ticks[FRAME_START]) * toMs;
                    stats.uploadGpuMs = double(ticks[UPLOADS_END] - ticks[FRAME_START]) * toMs;
                    stats.gpuFrame = f.number;
                    stats.gpuTimed = true;
                }
                f.timedViews.clear();
            }

            for (auto& fn : f.destroys) fn();
            f.destroys.clear();
            f.stagingUsed = f.uniformsUsed = f.readbackUsed = 0;
            f.submitted = false;
        }

        void recordDraw(VkCommandBuffer cmd, const Draw& d, const PipelineKey& key) {
            State& st = state();
            ProgramVk& p = st.programs[d.program.id];
            const VkPipeline pipe = pipeline(p, key);
            if (pipe == VK_NULL_HANDLE) return;

            std::vector<VkWriteDescriptorSet> writes;
            std::vector<VkDescriptorBufferInfo> buffers;
            std::vector<VkDescriptorImageInfo> images;
            buffers.reserve(2);
            images.reserve(2 * STAGES);
            const ShaderVk& vs = st.shaders[p.vertex.id];
            const ShaderVk& fs = st.shaders[p.fragment.id];
            auto block = [&](uint32_t binding, VkDeviceSize offset, uint16_t bytes) {
                buffers.push_back({d.blocks, offset, bytes});
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstBinding = binding;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                w.pBufferInfo = &buffers.back();
                writes.push_back(w);
            };
            if (vs.blockSize > 0) block(VERTEX_UBO_BINDING, d.vertexBlock, vs.blockSize);
            if (fs.blockSize > 0) block(FRAGMENT_UBO_BINDING, d.fragmentBlock, fs.blockSize);
            forEachSampler(p, [&](uint32_t stage, const ShaderUniform& u) {
                TextureVk& t = st.textures[sampledTexture(d, stage, u).id];
                const uint32_t flags = d.stages[stage].flags != ~0u ? d.stages[stage].flags : t.flags;
                images.push_back({sampler(flags), u.texDimension == 0x03 ? t.viewArray : t.view2D,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstBinding = u.regIndex;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w.pImageInfo = &images.back();
                writes.push_back(w);
            });
            VkWriteDescriptorSetAccelerationStructureKHR rays{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
            VkAccelerationStructureKHR rayStructure = VK_NULL_HANDLE;
            if (vs.rayScene || fs.rayScene) {
                rayStructure = rayScene(d.rayScene);
                if (rayStructure == VK_NULL_HANDLE) return;   // no ray scene built: not drawn
                writes.push_back(rayWrite(rays, rayStructure));
            }
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            if (!writes.empty())
                vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout, 0, uint32_t(writes.size()), writes.data());
            const VkBuffer buffers2[2] = {st.quad.buffer, st.quad.buffer};
            const VkDeviceSize offsets[2] = {0, QUAD_ZEROS};
            vkCmdBindVertexBuffers(cmd, 0, 2, buffers2, offsets);
            vkCmdBindIndexBuffer(cmd, st.quad.buffer, QUAD_INDICES, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(cmd, 6, 1, 0, 0, 0);
        }
    }

    void addCallback(ViewId view, Callback callback) {
        if (view < VIEWS) state().views[view].callbacks.push_back(std::move(callback));
    }

    void useTexture(VkCommandBuffer cmd, Texture handle, TextureUse use) {
        TextureVk* t = texture(handle);
        if (t == nullptr) return;
        Barriers barriers;
        barriers.need(*t, use == TextureUse::Sampled ? SAMPLED : use == TextureUse::CopySrc ? COPY_SRC : COPY_DST);
        barriers.flush(cmd);
        callbackBarriers += barriers.issued();
    }

    void createFrameResources() {
        State& st = state();
        for (Frame& f : st.frames) {
            VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            pool.queueFamilyIndex = st.queueFamily;
            vkCreateCommandPool(st.device, &pool, nullptr, &f.pool);
            VkCommandBufferAllocateInfo cmd{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cmd.commandPool = f.pool;
            cmd.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cmd.commandBufferCount = 1;
            vkAllocateCommandBuffers(st.device, &cmd, &f.cmd);
            VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            vkCreateFence(st.device, &fence, nullptr, &f.fence);
            VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vkCreateSemaphore(st.device, &semaphore, nullptr, &f.acquired);
            vkCreateSemaphore(st.device, &semaphore, nullptr, &f.bound);
            VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            query.queryType = VK_QUERY_TYPE_TIMESTAMP;
            query.queryCount = QUERIES;
            vkCreateQueryPool(st.device, &query, nullptr, &f.timestamps);
        }
    }

    void destroyFrameResources() {
        State& st = state();
        for (Frame& f : st.frames) {
            finish(f);
            destroyBuffer(f.staging);
            destroyBuffer(f.uniforms);
            destroyBuffer(f.readback);
            if (f.timestamps != VK_NULL_HANDLE) vkDestroyQueryPool(st.device, f.timestamps, nullptr);
            if (f.acquired != VK_NULL_HANDLE) vkDestroySemaphore(st.device, f.acquired, nullptr);
            if (f.bound != VK_NULL_HANDLE) vkDestroySemaphore(st.device, f.bound, nullptr);
            if (f.fence != VK_NULL_HANDLE) vkDestroyFence(st.device, f.fence, nullptr);
            if (f.pool != VK_NULL_HANDLE) vkDestroyCommandPool(st.device, f.pool, nullptr);
            f = Frame{};
        }
    }
}

namespace projv::gpu {
    using namespace vk;

    void setView(ViewId view, Target target, core::ivec2 size) {
        if (view >= VIEWS) return;
        state().views[view].target = target;
        state().views[view].size = size;
    }

    void setViewName(ViewId view, std::string_view name) {
        if (view < VIEW_SLOTS) state().views[view].name = name;
    }

    void setViewClear(ViewId view, bool on, uint32_t rgba) {
        if (view >= VIEWS) return;
        state().views[view].clear = on;
        state().views[view].clearRgba = rgba;
    }

    void touch(ViewId view) {
        if (view < VIEWS) state().views[view].touched = true;
    }

    // A dispatch's bindings, as a draw's are made (V3.2): the block, the samplers, the storage images.
    namespace {
        void recordDispatch(VkCommandBuffer cmd, const Draw& d) {
            State& st = state();
            ProgramVk& p = st.programs[d.program.id];
            const ShaderVk& cs = st.shaders[p.fragment.id];
            std::vector<VkWriteDescriptorSet> writes;
            VkDescriptorBufferInfo block{d.blocks, d.fragmentBlock, cs.blockSize};
            std::vector<VkDescriptorImageInfo> images;
            images.reserve(STAGES + IMAGES);
            if (cs.blockSize > 0) {
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstBinding = FRAGMENT_UBO_BINDING;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                w.pBufferInfo = &block;
                writes.push_back(w);
            }
            forEachSampler(p, [&](uint32_t stage, const ShaderUniform& u) {
                TextureVk& t = st.textures[sampledTexture(d, stage, u).id];
                const uint32_t flags = d.stages[stage].flags != ~0u ? d.stages[stage].flags : t.flags;
                images.push_back({sampler(flags), u.texDimension == 0x03 ? t.viewArray : t.view2D,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstBinding = u.regIndex;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w.pImageInfo = &images.back();
                writes.push_back(w);
            });
            for (const ShaderUniform& u : cs.images) {
                const TextureVk* t = texture(d.images[u.regIndex - IMAGE_BINDING]);
                if (t == nullptr) return;   // checked at dispatch(); gone since
                images.push_back({VK_NULL_HANDLE, t->view2D, VK_IMAGE_LAYOUT_GENERAL});
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstBinding = u.regIndex;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                w.pImageInfo = &images.back();
                writes.push_back(w);
            }
            std::vector<VkDescriptorBufferInfo> buffers;
            buffers.reserve(BUFFERS);
            for (const ShaderUniform& u : cs.buffers) {
                const StorageBufferVk* b = storageBuffer(d.buffers[u.regIndex - BUFFER_BINDING]);
                if (b == nullptr) return;
                buffers.push_back({b->memory.buffer, 0, VK_WHOLE_SIZE});
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstBinding = u.regIndex;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                w.pBufferInfo = &buffers.back();
                writes.push_back(w);
            }
            VkWriteDescriptorSetAccelerationStructureKHR rays{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
            VkAccelerationStructureKHR rayStructure = VK_NULL_HANDLE;
            if (cs.rayScene) {
                rayStructure = rayScene(d.rayScene);
                if (rayStructure == VK_NULL_HANDLE) return;   // no ray scene built: not run
                writes.push_back(rayWrite(rays, rayStructure));
            }
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.computePipeline);
            if (!writes.empty())
                vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, uint32_t(writes.size()), writes.data());
            if (const StorageBufferVk* args = storageBuffer(d.indirect))
                vkCmdDispatchIndirect(cmd, args->memory.buffer, d.indirectOffset);
            else
                vkCmdDispatch(cmd, d.groups[0], d.groups[1], d.groups[2]);
        }
    }

    void setImage(uint8_t slot, Texture texture) {
        if (slot < IMAGES) state().pendingImages[slot] = texture;
    }

    void setStorageBuffer(uint8_t slot, StorageBuffer buffer) {
        if (slot < BUFFERS) state().pendingBuffers[slot] = buffer;
    }

    namespace {
        // A dispatch, direct (`args` invalid) or indirect, with what was bound since the last one.
        void enqueueDispatch(ViewId view, Program program, const uint32_t groups[3], StorageBuffer args, VkDeviceSize argsOffset) {
        State& st = state();
        const std::array<Binding, STAGES> stages = st.pending;
        const std::array<Texture, IMAGES> images = st.pendingImages;
        const std::array<StorageBuffer, BUFFERS> buffers = st.pendingBuffers;
        st.pending = {};
        st.pendingImages = {};
        st.pendingBuffers = {};
        const RayScene rays = st.pendingRayScene;
        st.pendingRayScene = {};
        if (view >= VIEW_SLOTS || program.id >= st.programs.size() || !st.programs[program.id].alive) return;
        const ProgramVk& p = st.programs[program.id];
        if (!p.compute) {
            core::error("vulkan: dispatch with a program that is not a compute program");
            return;
        }
        const StorageBufferVk* indirect = storageBuffer(args);
        if (args.valid() && (indirect == nullptr || argsOffset % 4 != 0 || argsOffset + 12 > indirect->memory.size)) {
            core::error("vulkan: an indirect dispatch whose group counts are not in its buffer: not run");
            return;
        }
        if (!args.valid() && (groups[0] == 0 || groups[1] == 0 || groups[2] == 0)) return;
        const ShaderVk& cs = st.shaders[p.fragment.id];
        for (const ShaderUniform& u : cs.buffers)
            if (storageBuffer(buffers[u.regIndex - BUFFER_BINDING]) == nullptr) {
                static int told = 0;
                if (told++ < 8)
                    core::error("vulkan: {} uses buffer {} ({}), and no storage buffer is bound there: not run", cs.name,
                                u.regIndex - BUFFER_BINDING, u.name);
                return;
            }
        for (const ShaderUniform& u : cs.images) {
            const TextureVk* t = texture(images[u.regIndex - IMAGE_BINDING]);
            if (t == nullptr || !(t->flags & Storage)) {
                static int told = 0;
                if (told++ < 8)
                    core::error("vulkan: {} writes image {} ({}), and no Storage texture is bound there: not run", cs.name,
                                u.regIndex - IMAGE_BINDING, u.name);
                return;
            }
        }
        View& v = st.views[view];
        Frame& f = st.frames[st.frameIndex];
        Draw d;
        d.program = program;
        d.stages = stages;
        d.images = images;
        d.buffers = buffers;
        d.groups[0] = groups[0];
        d.groups[1] = groups[1];
        d.groups[2] = groups[2];
        d.indirect = args;
        d.indirectOffset = argsOffset;
        d.rayScene = rays;
        if (cs.blockSize > 0) {
            const VkDeviceSize align = std::max<VkDeviceSize>(st.properties.limits.minUniformBufferOffsetAlignment, 16);
            const VkDeviceSize at = reserve(f.uniforms, f.uniformsUsed, cs.blockSize, align, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
            writeBlock(f.uniforms.mapped + at, cs, v.size);
            d.fragmentBlock = at;
            d.blocks = f.uniforms.buffer;
        }
        v.dispatches.push_back(d);
        }
    }

    void dispatch(ViewId view, Program program, uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ) {
        const uint32_t groups[3] = {groupsX, groupsY, groupsZ};
        enqueueDispatch(view, program, groups, {}, 0);
    }

    void dispatchIndirect(ViewId view, Program program, StorageBuffer args, size_t offset) {
        const uint32_t groups[3] = {0, 0, 0};
        if (!args.valid()) return;
        enqueueDispatch(view, program, groups, args, VkDeviceSize(offset));
    }

    void setTexture(uint8_t stage, Uniform, Texture texture, uint32_t flags) {
        if (stage < STAGES) state().pending[stage] = {texture, flags};
    }

    void drawFullscreen(ViewId view, Program program, Blend blend) {
        State& st = state();
        const std::array<Binding, STAGES> stages = st.pending;
        st.pending = {};   // bgfx's rule: bindings last one draw, uniform values until set again
        st.pendingImages = {};
        st.pendingBuffers = {};
        const RayScene rays = st.pendingRayScene;
        st.pendingRayScene = {};
        if (view >= VIEWS || program.id >= st.programs.size() || !st.programs[program.id].alive) return;
        View& v = st.views[view];
        const ProgramVk& p = st.programs[program.id];
        Frame& f = st.frames[st.frameIndex];
        Draw d;
        d.program = program;
        d.blend = blend;
        d.stages = stages;
        d.rayScene = rays;
        const VkDeviceSize align = std::max<VkDeviceSize>(st.properties.limits.minUniformBufferOffsetAlignment, 16);
        for (Shader s : {p.vertex, p.fragment}) {
            const ShaderVk& shader = st.shaders[s.id];
            if (shader.blockSize == 0) continue;
            const VkDeviceSize at = reserve(f.uniforms, f.uniformsUsed, shader.blockSize, align, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
            writeBlock(f.uniforms.mapped + at, shader, v.size);
            (shader.fragment ? d.fragmentBlock : d.vertexBlock) = at;
            d.blocks = f.uniforms.buffer;
        }
        v.draws.push_back(d);
    }

    void requestScreenshot(std::string_view path) { state().screenshotRequests.emplace_back(path); }

    uint32_t frame() {
        State& st = state();

        const double start = nowMs();
        if (st.lastFrameStart > 0.0) st.stats.cpuFrameMs = start - st.lastFrameStart;
        st.lastFrameStart = start;
        Frame& f = st.frames[st.frameIndex];

        // The window's image for this frame.
        st.imageAcquired = false;
        if (st.surface != VK_NULL_HANDLE) {
            if (st.swapchainDirty || st.swapchain == VK_NULL_HANDLE) createSwapchain();
            if (st.swapchain != VK_NULL_HANDLE) {
                // A mirror (windowNeverWaits) takes an image only if one is free now.
                const uint64_t timeout = st.windowNeverWaits && !st.vsync ? 0 : UINT64_MAX;
                const VkResult r = vkAcquireNextImageKHR(st.device, st.swapchain, timeout, f.acquired, VK_NULL_HANDLE, &st.imageIndex);
                if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) st.imageAcquired = true;
                if (r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR) st.swapchainDirty = true;
                else if (r != VK_SUCCESS && r != VK_NOT_READY && r != VK_TIMEOUT) check(r, "vkAcquireNextImageKHR");
            }
        }

        VkCommandBuffer cmd = f.cmd;
        vkResetCommandPool(st.device, f.pool, 0);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &begin);
        const bool timed = st.profiling && st.properties.limits.timestampComputeAndGraphics;
        if (timed) {
            vkCmdResetQueryPool(cmd, f.timestamps, 0, QUERIES);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, f.timestamps, FRAME_START);
        }

        // Uploads, before every pass: one batch of barriers for every texture they write, then the copies. Two
        // to one texture are ordered only where they overlap (a later one must win), so the scene's many
        // small writes to one bank run together.
        Barriers barriers;
        // New render targets, cleared to zero before anything reads them (V3.3).
        for (Texture c : st.clears)
            if (TextureVk* t = texture(c)) barriers.need(*t, CLEAR_DST);
        barriers.flush(cmd);
        for (Texture c : st.clears) {
            TextureVk* t = texture(c);
            if (t == nullptr) continue;
            const VkImageSubresourceRange range{t->aspect, 0, 1, 0, t->layers};
            if (t->aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
                const VkClearColorValue zero{};
                vkCmdClearColorImage(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
            } else {
                const VkClearDepthStencilValue zero{};
                vkCmdClearDepthStencilImage(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
            }
        }
        st.clears.clear();
        {
            std::unordered_map<uint32_t, std::vector<const Upload*>> written;
            for (const Upload& u : st.uploads)
                if (TextureVk* t = texture(u.texture); t != nullptr && written.emplace(u.texture.id, std::vector<const Upload*>{}).second)
                    barriers.need(*t, COPY_DST);
            barriers.flush(cmd);
            for (const Upload& u : st.uploads) {
                TextureVk* t = texture(u.texture);
                if (t == nullptr) continue;
                std::vector<const Upload*>& before = written[u.texture.id];
                for (const Upload* o : before)
                    if (o->layer == u.layer && o->x < u.x + u.width && u.x < o->x + o->width && o->y < u.y + u.height &&
                        u.y < o->y + o->height) {
                        barriers.need(*t, COPY_DST);
                        barriers.flush(cmd);
                        before.clear();
                        break;
                    }
                before.push_back(&u);
                VkBufferImageCopy region{};
                region.bufferOffset = u.offset;
                region.bufferRowLength = u.rowTexels;
                region.imageSubresource = {t->aspect, 0, u.layer, 1};
                region.imageOffset = {u.x, u.y, 0};
                region.imageExtent = {uint32_t(u.width), uint32_t(u.height), 1};
                vkCmdCopyBufferToImage(cmd, u.buffer, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            }
        }
        uint64_t uploadBytes = 0;
        for (const Upload& u : st.uploads)
            if (const TextureVk* t = texture(u.texture)) uploadBytes += uint64_t(u.width) * u.height * bytesPerTexel(t->format);
        st.stats.counts.uploadBytes = int64_t(uploadBytes);
        st.uploads.clear();
        // Storage buffers' writes (C2), each after what last used the buffer.
        for (const State::BufferWrite& w : st.bufferWrites) {
            StorageBufferVk* b = storageBuffer(w.buffer);
            if (b == nullptr) continue;
            barriers.need(*b, BUFFER_COPY_DST);
            barriers.flush(cmd);
            const VkBufferCopy region{w.from, w.to, w.bytes};
            vkCmdCopyBuffer(cmd, w.staging, b->memory.buffer, 1, &region);
        }
        st.bufferWrites.clear();
        recordRayBuilds(cmd);   // acceleration structures made or changed this frame (ray queries)
        if (timed) vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, f.timestamps, UPLOADS_END);

        uint32_t draws = 0, copies = 0, computes = 0, query = 0;
        VkImageLayout noWindow = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageLayout& windowLayout = st.imageAcquired ? st.swapchainLayouts[st.imageIndex] : noWindow;
        bool windowDrawn = false;
        auto windowBarrier = [&](VkImageLayout to) {
            if (!st.imageAcquired || windowLayout == to) return;
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = windowLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ? VK_IMAGE_LAYOUT_UNDEFINED : windowLayout;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = st.swapchainImages[st.imageIndex];
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.imageMemoryBarrierCount = 1;
            dep.pImageMemoryBarriers = &b;
            vkCmdPipelineBarrier2(cmd, &dep);
            windowLayout = to;
        };

        // The views in order, between the compute jobs asked to run before them and after them.
        for (uint32_t slot = 0; slot < VIEW_SLOTS; slot++) {
            const uint32_t vi = slot == 0 ? COMPUTE_BEFORE : slot == VIEW_SLOTS - 1 ? COMPUTE_AFTER : slot - 1;
            if (slot == 1) recordDeviceRayBuilds(cmd);   // boxes the compute jobs before the views wrote
            View& v = st.views[vi];
            const bool before = std::any_of(v.callbacks.begin(), v.callbacks.end(), [](const Callback& c) { return c.beforeRendering; });
            const bool inside = std::any_of(v.callbacks.begin(), v.callbacks.end(), [](const Callback& c) { return !c.beforeRendering; });
            const bool renders = !v.draws.empty() || inside || (v.touched && v.clear);
            if (!renders && !before && v.copies.empty() && v.dispatches.empty() && v.bufferCopies.empty()) {
                v.touched = false;
                continue;
            }
            if (timed && query + 2 <= FRAME_START) {
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, f.timestamps, query);
                f.timedViews.push_back({ViewId(vi), query});
            }

            // Copies run before the view's draws, as bgfx's blits do.
            for (const Copy& c : v.copies) {
                TextureVk* dst = texture(c.dst);
                TextureVk* src = texture(c.src);
                if (dst == nullptr || src == nullptr || c.srcLayer >= src->layers || c.dstLayer >= dst->layers) continue;
                if (src == dst) continue;   // one layout at a time: a copy within an image is not offered
                barriers.need(*src, COPY_SRC);
                barriers.need(*dst, COPY_DST);
                barriers.flush(cmd);
                const int w = std::min(c.width > 0 ? c.width : src->width - c.srcX, dst->width - c.dstX);
                const int h = std::min(c.height > 0 ? c.height : src->height - c.srcY, dst->height - c.dstY);
                const uint32_t layers = std::min<uint32_t>({c.layers, uint32_t(src->layers - c.srcLayer), uint32_t(dst->layers - c.dstLayer)});
                if (w <= 0 || h <= 0 || layers == 0) continue;
                VkImageCopy region{};
                region.srcSubresource = {src->aspect, 0, c.srcLayer, layers};
                region.srcOffset = {c.srcX, c.srcY, 0};
                region.dstSubresource = {dst->aspect, 0, c.dstLayer, layers};
                region.dstOffset = {c.dstX, c.dstY, 0};
                region.extent = {uint32_t(w), uint32_t(h), 1};
                vkCmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               &region);
                copies++;
            }
            // Work of its own outside the rendering (the RmlUi renderer's layers), then the view's draws.
            for (const Callback& c : v.callbacks)
                if (c.beforeRendering) c.record(cmd);
            // Its dispatches, each ordered after what came before (a dispatch may read what the last wrote).
            for (const Draw& d : v.dispatches) {
                ProgramVk& p = st.programs[d.program.id];
                if (!p.alive) continue;
                const ShaderVk& cs = st.shaders[p.fragment.id];
                bool ok = true;
                for (const ShaderUniform& u : cs.images)
                    if (texture(d.images[u.regIndex - IMAGE_BINDING]) == nullptr) ok = false;
                for (const ShaderUniform& u : cs.buffers)
                    if (storageBuffer(d.buffers[u.regIndex - BUFFER_BINDING]) == nullptr) ok = false;
                if (d.indirect.valid() && storageBuffer(d.indirect) == nullptr) ok = false;
                if (!ok) continue;
                for (const ShaderUniform& u : cs.buffers)
                    barriers.need(*storageBuffer(d.buffers[u.regIndex - BUFFER_BINDING]), u.readOnly ? BUFFER_READ : BUFFER_WRITE);
                if (d.indirect.valid()) barriers.need(*storageBuffer(d.indirect), BUFFER_INDIRECT);
                forEachSampler(p, [&](uint32_t stage, const ShaderUniform& u) {
                    barriers.need(st.textures[sampledTexture(d, stage, u).id], SAMPLED_COMPUTE);
                });
                for (const ShaderUniform& u : cs.images) {
                    const Texture image = d.images[u.regIndex - IMAGE_BINDING];
                    for (uint32_t stage = 0; stage < STAGES; stage++)
                        if (d.stages[stage].texture.id == image.id && texture(d.stages[stage].texture) != nullptr) {
                            static int told = 0;
                            if (told++ < 8) core::warn("vulkan: view {} ({}) samples texture {} and writes it", vi, v.name, image.id);
                        }
                    barriers.need(*texture(image), STORAGE);
                }
                barriers.flush(cmd);
                recordDispatch(cmd, d);
                computes++;
            }
            // Buffers into textures, after the dispatches that wrote them (a compute job's voxels into the pool).
            for (const BufferCopy& c : v.bufferCopies) {
                StorageBufferVk* b = storageBuffer(c.src);
                TextureVk* t = texture(c.dst);
                if (b == nullptr || t == nullptr) continue;
                barriers.need(*b, BUFFER_COPY_SRC);
                barriers.need(*t, COPY_DST);
                barriers.flush(cmd);
                VkBufferImageCopy region{};
                region.bufferOffset = c.srcOffset;
                region.imageSubresource = {t->aspect, 0, c.layer, 1};
                region.imageOffset = {c.x, c.y, 0};
                region.imageExtent = {uint32_t(c.width), uint32_t(c.height), 1};
                vkCmdCopyBufferToImage(cmd, b->memory.buffer, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                copies++;
            }

            if (renders) {
                // Where it draws.
                PipelineKey key;
                std::vector<VkRenderingAttachmentInfo> attachments;
                VkExtent2D extent{0, 0};
                bool ok = true;
                const TargetVk* target = v.target.valid() && v.target.id < st.targets.size() && st.targets[v.target.id].alive
                                             ? &st.targets[v.target.id] : nullptr;
                // What its draws sample, and (below) what it draws into: one batch of barriers before it starts.
                std::vector<uint32_t> sampledHere;
                for (const Draw& d : v.draws) {
                    if (!st.programs[d.program.id].alive) continue;
                    forEachSampler(st.programs[d.program.id], [&](uint32_t stage, const ShaderUniform& u) {
                        sampledHere.push_back(sampledTexture(d, stage, u).id);
                        barriers.need(st.textures[sampledTexture(d, stage, u).id], SAMPLED);
                    });
                }
                for (const Callback& c : v.callbacks)
                    if (!c.beforeRendering)
                        for (Texture t : c.sampled)
                        if (TextureVk* tv = texture(t)) barriers.need(*tv, SAMPLED);

                if (target != nullptr) {
                    for (Texture c : target->colour) {
                        TextureVk* t = texture(c);
                        if (t == nullptr) {
                            ok = false;
                            break;
                        }
                        // Sampling what the pass draws into is undefined in Vulkan (and in bgfx): said, a few times.
                        if (std::find(sampledHere.begin(), sampledHere.end(), c.id) != sampledHere.end()) {
                            static int told = 0;
                            if (told++ < 8) core::warn("vulkan: view {} ({}) samples texture {} and draws into it", vi, v.name, c.id);
                        }
                        barriers.need(*t, ATTACHMENT);
                        VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                        a.imageView = t->view2D;
                        a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                        a.loadOp = v.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                        a.clearValue = clearValue(v.clearRgba, t->format);
                        attachments.push_back(a);
                        key.formats[key.count++] = t->vkFormat;
                        extent = extent.width == 0 ? VkExtent2D{uint32_t(t->width), uint32_t(t->height)}
                                                   : VkExtent2D{std::min(extent.width, uint32_t(t->width)),
                                                                std::min(extent.height, uint32_t(t->height))};
                    }
                } else if (st.imageAcquired) {
                    windowBarrier(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                    a.imageView = st.swapchainViews[st.imageIndex];
                    a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    a.loadOp = v.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                    a.clearValue = clearValue(v.clearRgba, Format::BGRA8);
                    attachments.push_back(a);
                    key.formats[key.count++] = st.swapchainFormat;
                    extent = st.swapchainExtent;
                    windowDrawn = true;
                } else {
                    ok = false;   // the window, with none this frame (headless, or minimised)
                }

                barriers.flush(cmd);
                if (ok && extent.width > 0 && extent.height > 0) {
                    const VkExtent2D area{v.size.x > 0 ? std::min(extent.width, uint32_t(v.size.x)) : extent.width,
                                          v.size.y > 0 ? std::min(extent.height, uint32_t(v.size.y)) : extent.height};
                    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
                    info.renderArea = {{0, 0}, area};
                    info.layerCount = 1;
                    info.colorAttachmentCount = uint32_t(attachments.size());
                    info.pColorAttachments = attachments.data();
                    vkCmdBeginRendering(cmd, &info);
                    // Flipped, as bgfx's is: clip-space y up, row 0 at the top.
                    const VkViewport viewport{0.0f, float(area.height), float(area.width), -float(area.height), 0.0f, 1.0f};
                    const VkRect2D scissor{{0, 0}, area};
                    for (const Draw& d : v.draws) {
                        if (!st.programs[d.program.id].alive) continue;
                        vkCmdSetViewport(cmd, 0, 1, &viewport);
                        vkCmdSetScissor(cmd, 0, 1, &scissor);
                        key.blend = d.blend;
                        recordDraw(cmd, d, key);
                        draws++;
                    }
                    for (const Callback& c : v.callbacks)
                        if (!c.beforeRendering) c.record(cmd);
                    vkCmdEndRendering(cmd);
                }
            }
            if (timed && !f.timedViews.empty() && f.timedViews.back().first == vi) {
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, f.timestamps, query + 1);
                query += 2;
            }
            v.touched = false;
            v.draws.clear();
            v.dispatches.clear();
            v.copies.clear();
            v.bufferCopies.clear();
            v.callbacks.clear();
        }

        // Readbacks, after every pass.
        for (Readback& r : f.readbacks)
            if (TextureVk* t = texture(r.texture)) barriers.need(*t, COPY_SRC);
        for (BufferReadback& r : f.bufferReadbacks)
            if (StorageBufferVk* b = storageBuffer(r.buffer)) barriers.need(*b, BUFFER_COPY_SRC);
        barriers.flush(cmd);
        for (BufferReadback& r : f.bufferReadbacks) {
            const StorageBufferVk* b = storageBuffer(r.buffer);
            if (b == nullptr || r.offset + r.bytes > b->memory.size) continue;   // gone
            const VkDeviceSize at = reserve(f.readback, f.readbackUsed, r.bytes, 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
            r.mapped = f.readback.mapped + at;
            const VkBufferCopy region{r.offset, at, r.bytes};
            vkCmdCopyBuffer(cmd, b->memory.buffer, f.readback.buffer, 1, &region);
        }
        for (Readback& r : f.readbacks) {
            TextureVk* t = texture(r.texture);
            if (t == nullptr || VkDeviceSize(t->width) * t->height * bytesPerTexel(t->format) != r.bytes) continue;   // gone, or remade
            const VkDeviceSize at = reserve(f.readback, f.readbackUsed, r.bytes, 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
            r.mapped = f.readback.mapped + at;
            VkBufferImageCopy region{};
            region.bufferOffset = at;
            region.imageSubresource = {t->aspect, 0, 0, 1};
            region.imageExtent = {uint32_t(t->width), uint32_t(t->height), 1};
            vkCmdCopyImageToBuffer(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.readback.buffer, 1, &region);
        }
        // Textures handed back in a layout of the frame's choosing (an OpenXR swapchain image, released after
        // this frame is submitted): after everything, readbacks included.
        for (const auto& [handle, layout] : st.finalLayouts)
            if (TextureVk* t = texture(handle))
                barriers.need(*t, layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                      ? ATTACHMENT
                                      : Use{layout, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, true});
        barriers.flush(cmd);
        st.finalLayouts.clear();

        if (st.imageAcquired) {
            if (!windowDrawn) {   // nothing drew in the window: black, not whatever the image held
                windowBarrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
                const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(cmd, st.swapchainImages[st.imageIndex], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
            }
            for (const std::string& path : st.screenshotRequests) {
                windowBarrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const VkDeviceSize bytes = VkDeviceSize(st.swapchainExtent.width) * st.swapchainExtent.height * 4;
                const VkDeviceSize at = reserve(f.readback, f.readbackUsed, bytes, 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
                VkBufferImageCopy region{};
                region.bufferOffset = at;
                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.imageExtent = {st.swapchainExtent.width, st.swapchainExtent.height, 1};
                vkCmdCopyImageToBuffer(cmd, st.swapchainImages[st.imageIndex], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.readback.buffer, 1,
                                       &region);
                f.screenshots.push_back({path, f.readback.mapped + at, int(st.swapchainExtent.width), int(st.swapchainExtent.height)});
            }
            windowBarrier(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        }
        for (const std::string& path : st.screenshotRequests)
            if (!st.imageAcquired) core::warn("vulkan: no window image this frame, so no screenshot {}", path);
        st.screenshotRequests.clear();
        if (timed) vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, f.timestamps, FRAME_END);
        vkEndCommandBuffer(cmd);

        // Sparse memory bound this frame (V4), before any of its commands run.
        std::array<VkSemaphoreSubmitInfo, 2> waits{};
        uint32_t waitCount = 0;
        if (st.imageAcquired) {
            waits[waitCount] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            waits[waitCount].semaphore = f.acquired;
            waits[waitCount++].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        }
        if (bindSparse(f.bound)) {
            waits[waitCount] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            waits[waitCount].semaphore = f.bound;
            waits[waitCount++].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        }
        VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        signal.semaphore = st.imageAcquired ? st.presented[st.imageIndex] : VK_NULL_HANDLE;
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkCommandBufferSubmitInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cmdInfo.commandBuffer = cmd;
        VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        retireTextures();
        submit.waitSemaphoreInfoCount = waitCount;
        submit.pWaitSemaphoreInfos = waits.data();
        submit.commandBufferInfoCount = 1;
        submit.pCommandBufferInfos = &cmdInfo;
        submit.signalSemaphoreInfoCount = st.imageAcquired ? 1 : 0;
        submit.pSignalSemaphoreInfos = &signal;
        vkResetFences(st.device, 1, &f.fence);
        check(vkQueueSubmit2(st.queue, 1, &submit, f.fence), "vkQueueSubmit2");
        if (st.imageAcquired) {
            VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            present.waitSemaphoreCount = 1;
            present.pWaitSemaphores = &st.presented[st.imageIndex];
            present.swapchainCount = 1;
            present.pSwapchains = &st.swapchain;
            present.pImageIndices = &st.imageIndex;
            const VkResult r = vkQueuePresentKHR(st.queue, &present);
            if (r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR) st.swapchainDirty = true;
            else if (r != VK_SUCCESS) check(r, "vkQueuePresentKHR");
        }
        f.number = st.frameNumber;
        f.submitted = true;
        st.stats.counts.draws = draws;
        st.stats.counts.computes = computes;
        st.stats.counts.copies = copies;
        st.stats.counts.barriers = barriers.issued() + callbackBarriers;
        callbackBarriers = 0;
        st.stats.cpuSubmitMs = nowMs() - start;

        // The next frame's slot: wait for the GPU to finish what it last held (D7), then free it.
        st.frameNumber++;
        st.frameIndex = (st.frameIndex + 1) % st.framesInFlight;
        Frame& next = st.frames[st.frameIndex];
        const double waitStart = nowMs();
        vkWaitForFences(st.device, 1, &next.fence, VK_TRUE, UINT64_MAX);
        st.stats.waitRenderMs = nowMs() - waitStart;
        if (next.submitted) finish(next);
        return st.frameNumber;
    }
}
