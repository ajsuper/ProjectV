// Dear ImGui on the Vulkan backend (ui/dev.h; docs/plans/vulkan-backend.md, V1.7): ImGui's own
// imgui_impl_vulkan, with dynamic rendering and volk, recorded inside the dev view when the frame is
// recorded. ImGui's atlases go through the backend's ImTextureData support; an engine texture is a
// descriptor set ImGui's backend makes for its image view, cached per ImGui context.
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "ui/dev.h"
#include "../../graphics/gpu/vk_backend.h"
#include "core/log.h"

#include "backends/imgui_impl_vulkan.h"

namespace projv::ui::dev {
    namespace {
        struct Context {
            gpu::ViewId view = 0;
            struct Entry {
                VkImage image = VK_NULL_HANDLE;   // which image the id named, in case the id was reused
                VkDescriptorSet set = VK_NULL_HANDLE, opaque = VK_NULL_HANDLE;
            };
            std::unordered_map<uint32_t, Entry> textures;
        };
        std::unordered_map<ImGuiContext*, Context>& contexts() {
            static std::unordered_map<ImGuiContext*, Context> c;
            return c;
        }
        std::vector<gpu::Texture>& sampledThisFrame() {
            static std::vector<gpu::Texture> s;
            return s;
        }
        bool hookInstalled = false;

        // Sets of a destroyed texture go once the frames that may draw them are done, with their context.
        void forget(ImGuiContext* context, Context::Entry entry) {
            gpu::vk::deferDestroy([context, entry] {
                if (!contexts().contains(context)) return;
                ImGuiContext* previous = ImGui::GetCurrentContext();
                ImGui::SetCurrentContext(context);
                for (VkDescriptorSet s : {entry.set, entry.opaque})
                    if (s != VK_NULL_HANDLE) ImGui_ImplVulkan_RemoveTexture(s);
                ImGui::SetCurrentContext(previous);
            });
        }

        ImTextureID descriptor(gpu::Texture handle, bool opaque) {
            ImGuiContext* context = ImGui::GetCurrentContext();
            auto found = contexts().find(context);
            gpu::vk::TextureVk* t = gpu::vk::texture(handle);
            if (found == contexts().end() || t == nullptr) return ImTextureID_Invalid;
            Context::Entry& e = found->second.textures[handle.id];
            if (e.image != t->image) {
                if (e.image != VK_NULL_HANDLE) forget(context, e);
                e = {t->image, VK_NULL_HANDLE, VK_NULL_HANDLE};
            }
            VkDescriptorSet& set = opaque ? e.opaque : e.set;
            if (set == VK_NULL_HANDLE)
                set = ImGui_ImplVulkan_AddTexture(opaque ? gpu::vk::opaqueView(handle) : t->view2D,
                                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            sampledThisFrame().push_back(handle);
            return ImTextureID(set);
        }
    }

    ImTextureID textureID(gpu::Texture handle) { return descriptor(handle, false); }

    void opaqueImage(gpu::Texture handle, ImVec2 size, ImVec2 uv0, ImVec2 uv1) {
        // A view whose alpha reads as one: the usual blend then draws the colour as it is.
        ImGui::Image(ImTextureRef(descriptor(handle, true)), size, uv0, uv1);
    }

    bool initRenderer(gpu::ViewId view) {
        gpu::vk::State& st = gpu::vk::state();
        if (st.device == VK_NULL_HANDLE) {
            core::error("ImGui backend: no Vulkan device");
            return false;
        }
        IM_ASSERT(ImGui::GetIO().BackendRendererUserData == nullptr && "An ImGui renderer backend is already installed.");

        // Kept: the backend holds on to the pointer for pipelines it makes again.
        static VkFormat format;
        format = gpu::vk::windowFormat();
        ImGui_ImplVulkan_InitInfo info{};
        info.ApiVersion = VK_API_VERSION_1_3;
        info.Instance = st.instance;
        info.PhysicalDevice = st.physical;
        info.Device = st.device;
        info.QueueFamily = st.queueFamily;
        info.Queue = st.queue;
        info.DescriptorPoolSize = 1024;   // ImGui's atlases and every engine texture shown
        info.MinImageCount = 2;
        // Its vertex buffers rotate by ImageCount: as many as the frames in flight, so none is rewritten while in use.
        info.ImageCount = std::max<uint32_t>({gpu::vk::windowImageCount(), gpu::vk::state().framesInFlight, 2});
        info.UseDynamicRendering = true;
        info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
        info.PipelineInfoMain.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
        info.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
        info.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &format;
        info.CheckVkResultFn = [](VkResult r) {
            if (r != VK_SUCCESS) core::error("ImGui backend: Vulkan call failed ({})", int(r));
        };
        if (!ImGui_ImplVulkan_Init(&info)) {
            core::error("ImGui backend: imgui_impl_vulkan did not start");
            return false;
        }
        contexts()[ImGui::GetCurrentContext()].view = view;
        if (!hookInstalled) {
            // An engine texture destroyed: its sets in every context go with it.
            st.textureDestroyed.push_back([](gpu::Texture handle) {
                for (auto& [context, c] : contexts()) {
                    auto it = c.textures.find(handle.id);
                    if (it == c.textures.end()) continue;
                    forget(context, it->second);
                    c.textures.erase(it);
                }
            });
            hookInstalled = true;
        }
        return true;
    }

    void shutdownRenderer() {
        ImGuiContext* context = ImGui::GetCurrentContext();
        auto found = contexts().find(context);
        if (found == contexts().end()) return;
        gpu::vk::State& st = gpu::vk::state();
        if (st.device != VK_NULL_HANDLE) vkDeviceWaitIdle(st.device);
        for (auto& [id, e] : found->second.textures)
            for (VkDescriptorSet s : {e.set, e.opaque})
                if (s != VK_NULL_HANDLE) ImGui_ImplVulkan_RemoveTexture(s);
        contexts().erase(found);
        ImGui_ImplVulkan_Shutdown();
    }

    void renderDrawData(ImDrawData* drawData) {
        ImGuiContext* context = ImGui::GetCurrentContext();
        auto found = contexts().find(context);
        if (found == contexts().end() || drawData == nullptr) return;
        // ImGui's own textures now, before the frame is recorded: the backend uploads them with a submit
        // of its own.
        if (drawData->Textures != nullptr)
            for (ImTextureData* texture : *drawData->Textures)
                if (texture->Status != ImTextureStatus_OK) ImGui_ImplVulkan_UpdateTexture(texture);
        if (drawData->DisplaySize.x <= 0.0f || drawData->DisplaySize.y <= 0.0f) return;
        gpu::vk::Callback callback;
        callback.sampled = std::move(sampledThisFrame());
        sampledThisFrame().clear();
        // Recorded when the frame is: the draw data lives until this context's next frame starts, which is
        // after gpu::frame().
        callback.record = [context, drawData](VkCommandBuffer cmd) {
            if (!contexts().contains(context)) return;
            ImGuiContext* previous = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(context);
            ImGui_ImplVulkan_RenderDrawData(drawData, cmd);
            ImGui::SetCurrentContext(previous);
        };
        gpu::touch(found->second.view);
        gpu::vk::addCallback(found->second.view, std::move(callback));
    }
}
