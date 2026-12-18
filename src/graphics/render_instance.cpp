#include "graphics/render_instance.h"
#include "graphics/engine_shaders.h"
#include "core/log.h"

#include <algorithm>
#include <chrono>

namespace projv::graphics {
    void RenderInstance::setActiveRenderer(const std::shared_ptr<ConstructedRenderer>& constructedRendererToUse) {
        this->constructedRenderer = constructedRendererToUse;
    }

    std::shared_ptr<ConstructedRenderer> RenderInstance::getActiveRenderer() {
        return this->constructedRenderer;
    }

    RenderInstance::OverlayId RenderInstance::addOverlay(int order, Overlay overlay) {
        // After every overlay of the same order or lower: equal orders run in the order added.
        auto at = std::find_if(overlays.begin(), overlays.end(),
                               [order](const OverlayEntry& o) { return o.order > order; });
        const OverlayId id = ++lastOverlay;
        overlays.insert(at, {order, id, std::move(overlay)});
        return id;
    }

    bool RenderInstance::removeOverlay(OverlayId id) {
        auto at = std::find_if(overlays.begin(), overlays.end(), [id](const OverlayEntry& o) { return o.id == id; });
        if (at == overlays.end()) return false;
        overlays.erase(at);
        return true;
    }

    void RenderInstance::drawOverlays(core::ivec2 backBufferSize) {
        for (auto& overlay : overlays) overlay.draw(backBufferSize);
    }

    gpu::Target RenderInstance::windowTarget(core::ivec2 size) {
        if (gpu::isValid(outputTarget)) return outputTarget;   // a headset eye (xr/)
        if (!frameWanted || size.x <= 0 || size.y <= 0) return {};
        if (!gpu::isValid(frameTarget) || frameSize != size) {
            if (gpu::isValid(frameTarget)) gpu::destroy(frameTarget);   // destroys its texture too
            frameColour = gpu::createTexture({.width = size.x, .height = size.y, .format = gpu::Format::RGBA8,
                                              .flags = gpu::RenderTarget | gpu::SampleClamp});
            frameTarget = gpu::createTarget(std::span(&frameColour, 1), true);
            frameSize = size;
        }
        redirected = true;
        return frameTarget;
    }

    void RenderInstance::finishFrame(core::ivec2 size) {
        // The window shows the external output's mirror while one is set, else a redirected frame.
        const gpu::Texture source = gpu::isValid(outputMirror) ? outputMirror : redirected ? frameColour : gpu::Texture{};
        if (!consumed && gpu::isValid(source)) {
            if (!gpu::isValid(frameCopy)) {
                gpu::Shader vs = loadEngineShader("vs_quad");
                gpu::Shader fs = loadEngineShader("frame_copy");
                if (gpu::isValid(vs) && gpu::isValid(fs)) frameCopy = gpu::createProgram(vs, fs, true);
                frameSampler = gpu::createUniform("s_frame", gpu::UniformType::Sampler);
            }
            if (gpu::isValid(frameCopy)) {
                gpu::setViewName(FRAME_COPY_VIEW, "frame copy");
                gpu::setView(FRAME_COPY_VIEW, {}, size);
                gpu::setTexture(0, frameSampler, source);
                gpu::drawFullscreen(FRAME_COPY_VIEW, frameCopy);
            }
        }
        redirected = false;
        consumed = false;
    }

    void RenderInstance::releaseFrameTexture() {
        gpu::destroy(frameTarget);
        gpu::destroy(frameCopy);
        gpu::destroy(frameSampler);
        frameTarget = {};
        frameColour = {};
        frameCopy = {};
        frameSampler = {};
        frameWanted = redirected = consumed = false;
    }

    void RenderInstance::addRendererSpecification(uint32_t rendererID, const RendererSpecification &rendererSpecification) {
        this->renderers[rendererID] = rendererSpecification;
    }

    void RenderInstance::removeRendererSpecification(uint32_t rendererID) {
        this->renderers.erase(rendererID);
    }

    RendererSpecification &RenderInstance::getRendererSpecification(uint32_t rendererID) {
        return this->renderers.at(rendererID);
    }

    void RenderInstance::shutdown() {
        if (!running) return;
        running = false;
        constructedRenderer.reset();
        gpu::shutdownDevice();
        if (window) glfwDestroyWindow(window);
        window = nullptr;
        glfwTerminate();
    }

    void RenderInstance::initialize(int width, int height, std::string name) {
#if defined(__linux__)
    #if defined(PROJV_USE_X11)
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
    #else
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WAYLAND);
    #endif
#endif
        glfwInit();
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_RESIZABLE, resizable ? GLFW_TRUE : GLFW_FALSE);
        window = glfwCreateWindow(width, height, name.c_str(), NULL, NULL);
        running = gpu::initDevice({.window = window, .size = {width, height}, .vsync = vsync,
                                   .vendorId = gpuVendorId, .deviceId = gpuDeviceId});
    }

    bool RenderInstance::initializeHeadless(int width, int height) {
        window = nullptr;
        headlessSize = core::ivec2(std::max(width, 1), std::max(height, 1));
        running = gpu::initDevice({.window = nullptr, .size = headlessSize, .vsync = false,
                                   .vendorId = gpuVendorId, .deviceId = gpuDeviceId});
        return running;
    }

    void RenderInstance::setVsync(bool on) {
        if (on == vsync) return;
        vsync = on;
        if (window == nullptr) return;
        int width = 0, height = 0;
        glfwGetWindowSize(this->window, &width, &height);
        gpu::resetBackBuffer({width, height}, vsync);
    }

    core::ivec2 RenderInstance::getWindowResolution() {
        if (window == nullptr) return headlessSize;
        int width;
        int height;
        glfwGetWindowSize(this->window, &width, &height);
        return core::ivec2(width, height);
    }
}
