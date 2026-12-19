// The user layer's RmlUi interfaces (src/ui/user/): the Vulkan render interface, its headless stand-in, and
// the system interface. Not a public header: only src/ui/user/ includes RmlUi (D2).
#ifndef PROJV_UI_USER_INTERFACES_H
#define PROJV_UI_USER_INTERFACES_H

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <RmlUi/Core/RenderInterface.h>
#include <RmlUi/Core/SystemInterface.h>

#include "core/log.h"
#include "graphics/gpu/gpu.h"

struct GLFWwindow;

namespace projv::ui::user {

    // Headless (D11): keeps nothing on a GPU, counts what it is asked to draw.
    class RecordingRenderInterface : public Rml::RenderInterface {
    public:
        int drawCalls = 0;        // RenderGeometry calls since the last beginFrame
        int clipMaskCalls = 0;
        int textures = 0;         // alive

        void beginFrame() { drawCalls = 0; clipMaskCalls = 0; }

        Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex>, Rml::Span<const int>) override { return next++; }
        void RenderGeometry(Rml::CompiledGeometryHandle, Rml::Vector2f, Rml::TextureHandle) override { drawCalls++; }
        void ReleaseGeometry(Rml::CompiledGeometryHandle) override {}
        Rml::TextureHandle LoadTexture(Rml::Vector2i& dimensions, const Rml::String&) override {
            dimensions = {1, 1};
            textures++;
            return next++;
        }
        Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte>, Rml::Vector2i) override { textures++; return next++; }
        void ReleaseTexture(Rml::TextureHandle) override { textures--; }
        void EnableScissorRegion(bool) override {}
        void SetScissorRegion(Rml::Rectanglei) override {}
        void EnableClipMask(bool) override {}
        void RenderToClipMask(Rml::ClipMaskOperation, Rml::CompiledGeometryHandle, Rml::Vector2f) override { clipMaskCalls++; }
        void SetTransform(const Rml::Matrix4f*) override {}

    private:
        uintptr_t next = 1;
    };

    // RmlUi on the Vulkan backend (render_vulkan.cpp; docs/plans/vulkan-backend.md, V6, D5, D19, D20):
    // geometry, textures, scissor, clip masks (a stencil shared by the layers), transforms, layers, filters
    // and gradients, into images of its own, recorded when the frame is. All of it in the last view; the
    // base layer starts from the frame texture when there is one (D18), and endFrame writes it to the window.
    class VulkanRenderInterface : public Rml::RenderInterface {
    public:
        VulkanRenderInterface();
        ~VulkanRenderInterface() override;
        bool ready() const;

        void beginFrame(projv::gpu::ViewId firstView, projv::gpu::ViewId lastView, int width, int height, projv::gpu::Texture frame);
        void endFrame();

        Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) override;
        void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture) override;
        void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override;
        Rml::TextureHandle LoadTexture(Rml::Vector2i& dimensions, const Rml::String& source) override;
        Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i dimensions) override;
        void ReleaseTexture(Rml::TextureHandle texture) override;
        void EnableScissorRegion(bool enable) override;
        void SetScissorRegion(Rml::Rectanglei region) override;
        void EnableClipMask(bool enable) override;
        void RenderToClipMask(Rml::ClipMaskOperation operation, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation) override;
        void SetTransform(const Rml::Matrix4f* transform) override;
        Rml::LayerHandle PushLayer() override;
        void CompositeLayers(Rml::LayerHandle source, Rml::LayerHandle destination, Rml::BlendMode blendMode,
                             Rml::Span<const Rml::CompiledFilterHandle> filters) override;
        void PopLayer() override;
        Rml::TextureHandle SaveLayerAsTexture() override;
        Rml::CompiledFilterHandle SaveLayerAsMaskImage() override;
        Rml::CompiledFilterHandle CompileFilter(const Rml::String& name, const Rml::Dictionary& parameters) override;
        void ReleaseFilter(Rml::CompiledFilterHandle filter) override;
        Rml::CompiledShaderHandle CompileShader(const Rml::String& name, const Rml::Dictionary& parameters) override;
        void RenderShader(Rml::CompiledShaderHandle shader, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation,
                          Rml::TextureHandle texture) override;
        void ReleaseShader(Rml::CompiledShaderHandle shader) override;

        struct Impl;

    private:
        std::unique_ptr<Impl> impl;
    };
    using GpuRenderInterface = VulkanRenderInterface;

    // Time and logging from the engine; the clipboard from GLFW, when there is a window.
    class EngineSystemInterface : public Rml::SystemInterface {
    public:
        double seconds = 0.0;          // advanced by the layer, unscaled
        GLFWwindow* window = nullptr;

        double GetElapsedTime() override { return seconds; }
        bool LogMessage(Rml::Log::Type type, const Rml::String& message) override;
        void SetClipboardText(const Rml::String& text) override;
        void GetClipboardText(Rml::String& text) override;
    };
}

#endif
