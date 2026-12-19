// graphics/gpu/gpu.h on bgfx (docs/plans/vulkan-backend.md, D11): the reference backend while the Vulkan
// one is built, removed at V7. Every call is bgfx's, on the main thread; bgfx runs its own render thread.
#include "bgfx_backend.h"

#include <bgfx/platform.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <unordered_map>

#include "core/log.h"

// The native window handle bgfx draws into. Here and not in a header: glfw3native.h brings in the
// platform's window headers (<windows.h>, X11, Wayland), and their macros.
#include "GLFW/glfw3.h"
#if defined(_WIN32)
    #define GLFW_EXPOSE_NATIVE_WIN32
#elif defined(__APPLE__)
    #define GLFW_EXPOSE_NATIVE_COCOA
#elif defined(__linux__)
    #if defined(PROJV_USE_X11)
        #define GLFW_EXPOSE_NATIVE_X11
    #else
        #define GLFW_EXPOSE_NATIVE_WAYLAND
    #endif
#else
    #error "Unsupported platform for GLFW native access"
#endif
#include "GLFW/glfw3native.h"

namespace projv::gpu {
    namespace {
        constexpr std::array<std::pair<Format, bgfx::TextureFormat::Enum>, size_t(Format::Count)> FORMATS{{
            {Format::Unknown, bgfx::TextureFormat::Unknown},
            {Format::R1, bgfx::TextureFormat::R1},         {Format::R8, bgfx::TextureFormat::R8},
            {Format::R8I, bgfx::TextureFormat::R8I},       {Format::R8U, bgfx::TextureFormat::R8U},
            {Format::R16I, bgfx::TextureFormat::R16I},     {Format::R16U, bgfx::TextureFormat::R16U},
            {Format::R16F, bgfx::TextureFormat::R16F},     {Format::R32I, bgfx::TextureFormat::R32I},
            {Format::R32U, bgfx::TextureFormat::R32U},     {Format::R32F, bgfx::TextureFormat::R32F},
            {Format::RG8, bgfx::TextureFormat::RG8},       {Format::RG8I, bgfx::TextureFormat::RG8I},
            {Format::RG8U, bgfx::TextureFormat::RG8U},     {Format::RG16I, bgfx::TextureFormat::RG16I},
            {Format::RG16U, bgfx::TextureFormat::RG16U},   {Format::RG16F, bgfx::TextureFormat::RG16F},
            {Format::RG32I, bgfx::TextureFormat::RG32I},   {Format::RG32U, bgfx::TextureFormat::RG32U},
            {Format::RG32F, bgfx::TextureFormat::RG32F},   {Format::RGB8I, bgfx::TextureFormat::RGB8I},
            {Format::RGB8U, bgfx::TextureFormat::RGB8U},   {Format::RGB10A2, bgfx::TextureFormat::RGB10A2},
            {Format::RG11B10F, bgfx::TextureFormat::RG11B10F},
            {Format::RGBA8, bgfx::TextureFormat::RGBA8},   {Format::BGRA8, bgfx::TextureFormat::BGRA8},
            {Format::RGBA8I, bgfx::TextureFormat::RGBA8I}, {Format::RGBA8U, bgfx::TextureFormat::RGBA8U},
            {Format::RGBA16, bgfx::TextureFormat::RGBA16}, {Format::RGBA16I, bgfx::TextureFormat::RGBA16I},
            {Format::RGBA16U, bgfx::TextureFormat::RGBA16U}, {Format::RGBA16F, bgfx::TextureFormat::RGBA16F},
            {Format::RGBA32I, bgfx::TextureFormat::RGBA32I}, {Format::RGBA32U, bgfx::TextureFormat::RGBA32U},
            {Format::RGBA32F, bgfx::TextureFormat::RGBA32F},
            {Format::D24S8, bgfx::TextureFormat::D24S8},   {Format::D32F, bgfx::TextureFormat::D32F},
        }};
        static_assert(FORMATS.back().first == Format::D32F, "FORMATS must list every Format, in order");

        struct State {
            bool running = false;
            bool vsync = false;
            bool profiling = false;
            Caps caps;
            bgfx::VertexBufferHandle quadVertices = BGFX_INVALID_HANDLE;
            bgfx::IndexBufferHandle quadIndices = BGFX_INVALID_HANDLE;
            FrameStats stats;
            uint32_t frameNumber = 0;
            uint32_t statsFrame = ~0u;
            std::unordered_map<uint32_t, TextureDesc> readable;   // ReadBack textures, for readback's size
            struct Reading {
                std::shared_ptr<Pending<Image>::Shared> out;
                uint32_t frame = 0;   // frame() at or after which bgfx has written it
            };
            std::vector<Reading> readings;
        };
        State& state() {
            static State s;
            return s;
        }

        struct QuadVertex {
            float x, y, z;
            float u, v;
        };
        // Two triangles over the view; UV (0,0) at the top left.
        const QuadVertex QUAD[] = {
            {-1.0f, 1.0f, 0.0f, 0.0f, 0.0f},
            {1.0f, 1.0f, 0.0f, 1.0f, 0.0f},
            {-1.0f, -1.0f, 0.0f, 0.0f, 1.0f},
            {1.0f, -1.0f, 0.0f, 1.0f, 1.0f},
        };
        const uint16_t QUAD_INDICES[] = {0, 2, 1, 1, 2, 3};

        double toMs(int64_t ticks, int64_t frequency) { return frequency > 0 ? double(ticks) * 1000.0 / double(frequency) : 0.0; }
    }

    namespace bgfxb {
        bgfx::TextureFormat::Enum toBgfx(Format format) {
            return size_t(format) < FORMATS.size() ? FORMATS[size_t(format)].second : bgfx::TextureFormat::Unknown;
        }
        Format fromBgfx(bgfx::TextureFormat::Enum format) {
            for (const auto& [ours, theirs] : FORMATS)
                if (theirs == format) return ours;
            return Format::Unknown;
        }
        uint32_t samplerFlags(uint32_t flags) {
            uint32_t out = 0;
            if (flags & SamplePoint) out |= BGFX_SAMPLER_POINT;
            if (flags & SampleClampU) out |= BGFX_SAMPLER_U_CLAMP;
            if (flags & SampleClampV) out |= BGFX_SAMPLER_V_CLAMP;
            if (flags & SampleClampW) out |= BGFX_SAMPLER_W_CLAMP;
            return out;
        }
        uint64_t textureFlags(uint32_t flags) {
            uint64_t out = samplerFlags(flags);
            if (flags & RenderTarget) out |= BGFX_TEXTURE_RT;
            if (flags & ReadBack) out |= BGFX_TEXTURE_READ_BACK;
            if (flags & CopyDst) out |= BGFX_TEXTURE_BLIT_DST;
            return out;
        }
        void setFullscreenQuad() {
            bgfx::setVertexBuffer(0, state().quadVertices);
            bgfx::setIndexBuffer(state().quadIndices);
        }
    }
    using namespace bgfxb;

    // ---- Textures -----------------------------------------------------------------------------------
    Texture createTexture(const TextureDesc& desc, std::span<const uint8_t> initial) {
        const bgfx::Memory* mem = initial.empty() ? nullptr : bgfx::copy(initial.data(), uint32_t(initial.size()));
        const Texture texture = fromBgfx(bgfx::createTexture2D(uint16_t(desc.width), uint16_t(desc.height), desc.mips, desc.layers,
                                                               toBgfx(desc.format), textureFlags(desc.flags), mem));
        if (texture.valid() && (desc.flags & ReadBack) != 0) state().readable[texture.id] = desc;
        else state().readable.erase(texture.id);   // an id a destroyed target's texture had
        return texture;
    }

    bool commitLayers(Texture, uint16_t, uint16_t, bool) { return false; }   // no Sparse textures on bgfx

    void updateTexture(Texture texture, uint16_t layer, int x, int y, int width, int height, std::span<const uint8_t> data,
                       uint32_t pitch) {
        if (!texture.valid() || data.empty()) return;
        bgfx::updateTexture2D(toBgfx(texture), layer, 0, uint16_t(x), uint16_t(y), uint16_t(width), uint16_t(height),
                              bgfx::copy(data.data(), uint32_t(data.size())), pitch == 0 ? UINT16_MAX : uint16_t(pitch));
    }

    void copyTexture(ViewId view, Texture dst, uint16_t dstLayer, int dstX, int dstY, Texture src, uint16_t srcLayer,
                     int srcX, int srcY, int width, int height, uint16_t layers) {
        bgfx::blit(view, toBgfx(dst), 0, uint16_t(dstX), uint16_t(dstY), dstLayer, toBgfx(src), 0, uint16_t(srcX),
                   uint16_t(srcY), srcLayer, width > 0 ? uint16_t(width) : UINT16_MAX,
                   height > 0 ? uint16_t(height) : UINT16_MAX, layers);
    }

    Pending<Image> readback(Texture texture) {
        State& st = state();
        auto out = std::make_shared<Pending<Image>::Shared>();
        auto it = st.readable.find(texture.id);
        if (!texture.valid() || it == st.readable.end()) {
            out->status = Pending<Image>::Status::Failed;
            return Pending<Image>(out);
        }
        const TextureDesc& desc = it->second;
        out->value.width = desc.width;
        out->value.height = desc.height;
        out->value.format = desc.format;
        out->value.texels.resize(size_t(desc.width) * desc.height * bytesPerTexel(desc.format));
        // bgfx writes the texels on its render thread at the frame it names; the buffer outlives that.
        st.readings.push_back({out, bgfx::readTexture(toBgfx(texture), out->value.texels.data())});
        return Pending<Image>(out);
    }

    void setName(Texture texture, std::string_view name) {
        if (texture.valid()) bgfx::setName(toBgfx(texture), name.data(), int32_t(name.size()));
    }

    // ---- Targets ------------------------------------------------------------------------------------
    Target createTarget(std::span<const Texture> colour, bool ownsTextures) {
        std::vector<bgfx::TextureHandle> handles;
        for (Texture t : colour) handles.push_back(toBgfx(t));
        return fromBgfx(bgfx::createFrameBuffer(uint8_t(handles.size()), handles.data(), ownsTextures));
    }

    Texture targetTexture(Target target, uint8_t index) {
        return target.valid() ? fromBgfx(bgfx::getTexture(toBgfx(target), index)) : Texture{};
    }

    // ---- Shaders, programs, uniforms ----------------------------------------------------------------
    Shader createShader(std::span<const uint8_t> bytes, std::string_view name) {
        if (bytes.empty()) return {};
        bgfx::ShaderHandle h = bgfx::createShader(bgfx::copy(bytes.data(), uint32_t(bytes.size())));
        if (bgfx::isValid(h) && !name.empty()) bgfx::setName(h, name.data(), int32_t(name.size()));
        return fromBgfx(h);
    }

    Program createProgram(Shader vertex, Shader fragment, bool destroyShaders) {
        return fromBgfx(bgfx::createProgram(toBgfx(vertex), toBgfx(fragment), destroyShaders));
    }

    namespace {
        UniformType fromBgfx(bgfx::UniformType::Enum type) {
            switch (type) {
                case bgfx::UniformType::Sampler: return UniformType::Sampler;
                case bgfx::UniformType::Mat3: return UniformType::Mat3;
                case bgfx::UniformType::Mat4: return UniformType::Mat4;
                default: return UniformType::Vec4;
            }
        }
        bgfx::UniformType::Enum toBgfx(UniformType type) {
            switch (type) {
                case UniformType::Sampler: return bgfx::UniformType::Sampler;
                case UniformType::Mat3: return bgfx::UniformType::Mat3;
                case UniformType::Mat4: return bgfx::UniformType::Mat4;
                default: return bgfx::UniformType::Vec4;
            }
        }
    }

    std::vector<UniformInfo> shaderUniforms(Shader shader) {
        std::vector<UniformInfo> out;
        if (!shader.valid()) return out;
        bgfx::UniformHandle handles[256];
        const uint16_t n = std::min<uint16_t>(bgfx::getShaderUniforms(bgfxb::toBgfx(shader), handles, 256), 256);
        for (uint16_t i = 0; i < n; i++) out.push_back(uniformInfo(bgfxb::fromBgfx(handles[i])));
        return out;
    }

    Uniform createUniform(std::string_view name, UniformType type, uint16_t count) {
        return bgfxb::fromBgfx(bgfx::createUniform(std::string(name).c_str(), toBgfx(type), count));
    }

    UniformInfo uniformInfo(Uniform uniform) {
        UniformInfo out;
        if (!uniform.valid()) return out;
        bgfx::UniformInfo info{};
        bgfx::getUniformInfo(bgfxb::toBgfx(uniform), info);
        out.name = info.name;
        out.type = fromBgfx(info.type);
        out.count = info.num;
        return out;
    }

    void setUniform(Uniform uniform, const void* value, uint16_t count) {
        if (uniform.valid()) bgfx::setUniform(bgfxb::toBgfx(uniform), value, count);
    }

    // ---- Destruction --------------------------------------------------------------------------------
    void destroy(Texture h) {
        if (!h.valid()) return;
        state().readable.erase(h.id);
        bgfx::destroy(bgfxb::toBgfx(h));
    }
    void destroy(Target h)  { if (h.valid()) bgfx::destroy(bgfxb::toBgfx(h)); }
    void destroy(Shader h)  { if (h.valid()) bgfx::destroy(bgfxb::toBgfx(h)); }
    void destroy(Program h) { if (h.valid()) bgfx::destroy(bgfxb::toBgfx(h)); }
    void destroy(Uniform h) { if (h.valid()) bgfx::destroy(bgfxb::toBgfx(h)); }

    // ---- Passes -------------------------------------------------------------------------------------
    void setView(ViewId view, Target target, core::ivec2 size) {
        bgfx::setViewFrameBuffer(view, bgfxb::toBgfx(target));
        bgfx::setViewRect(view, 0, 0, uint16_t(std::max(size.x, 0)), uint16_t(std::max(size.y, 0)));
        bgfx::setViewTransform(view, nullptr, nullptr);
    }

    void setViewName(ViewId view, std::string_view name) {
        bgfx::setViewName(view, name.data(), int32_t(name.size()));
    }

    void setViewClear(ViewId view, bool on, uint32_t rgba) {
        bgfx::setViewClear(view, on ? BGFX_CLEAR_COLOR : BGFX_CLEAR_NONE, rgba, 1.0f, 0);
    }

    void touch(ViewId view) { bgfx::touch(view); }

    void setTexture(uint8_t stage, Uniform sampler, Texture texture, uint32_t flags) {
        bgfx::setTexture(stage, bgfxb::toBgfx(sampler), bgfxb::toBgfx(texture),
                         flags == ~0u ? UINT32_MAX : samplerFlags(flags));
    }

    void drawFullscreen(ViewId view, Program program, Blend blend) {
        uint64_t s = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
        if (blend == Blend::Alpha) s |= BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_SRC_ALPHA, BGFX_STATE_BLEND_INV_SRC_ALPHA);
        if (blend == Blend::Premultiplied) s |= BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_INV_SRC_ALPHA);
        setFullscreenQuad();
        bgfx::setState(s);
        bgfx::submit(view, bgfxb::toBgfx(program));
    }

    // ---- The frame ----------------------------------------------------------------------------------
    const Caps& caps() { return state().caps; }

    void requestScreenshot(std::string_view path) {
        bgfx::requestScreenShot(BGFX_INVALID_HANDLE, std::string(path).c_str());
    }

    const FrameStats& frameStats() {
        State& st = state();
        if (!st.running || st.statsFrame == st.frameNumber) return st.stats;
        st.statsFrame = st.frameNumber;
        const bgfx::Stats* s = bgfx::getStats();
        if (s == nullptr) return st.stats;
        FrameStats& out = st.stats;
        out.cpuFrameMs = toMs(s->cpuTimeFrame, s->cpuTimerFreq);
        out.cpuSubmitMs = toMs(s->cpuTimeEnd - s->cpuTimeBegin, s->cpuTimerFreq);
        out.waitRenderMs = toMs(s->waitRender, s->cpuTimerFreq);
        out.waitSubmitMs = toMs(s->waitSubmit, s->cpuTimerFreq);
        out.gpuTimed = s->gpuTimerFreq > 0 && s->numViews > 0;
        out.gpuFrame = s->gpuFrameNum;
        out.gpuMs = out.gpuTimed ? std::max(toMs(s->gpuTimeEnd - s->gpuTimeBegin, s->gpuTimerFreq), 0.0) : 0.0;
        out.passes.clear();
        if (out.gpuTimed) {
            for (uint16_t v = 0; v < s->numViews; v++) {
                const bgfx::ViewStats& vs = s->viewStats[v];
                out.passes.push_back({vs.view, std::string(vs.name),
                                      std::max(toMs(vs.gpuTimeEnd - vs.gpuTimeBegin, s->gpuTimerFreq), 0.0)});
            }
        }
        out.backBuffer = {s->width, s->height};
        out.gpuMemoryUsed = s->gpuMemoryUsed;
        out.gpuMemoryMax = s->gpuMemoryMax;
        out.counts = {.draws = s->numDraw, .computes = s->numCompute, .copies = s->numBlit,
                      .textures = s->numTextures, .targets = s->numFrameBuffers, .programs = s->numPrograms,
                      .uniforms = s->numUniforms, .textureMemory = s->textureMemoryUsed,
                      .targetMemory = s->rtMemoryUsed, .gpuLatency = s->maxGpuLatency};
        return out;
    }

    void setProfiling(bool on) {
        state().profiling = on;
        bgfx::setDebug(on ? BGFX_DEBUG_PROFILER : BGFX_DEBUG_NONE);
    }

    bool profiling() { return state().profiling; }

    // ---- The device ---------------------------------------------------------------------------------
    bool initDevice(const DeviceDesc& desc) {
        State& st = state();
        GLFWwindow* window = desc.window;
        bgfx::PlatformData platformData;
        if (window == nullptr) {
            // Headless: bgfx's Vulkan renderer makes no swapchain without a native window (D13).
        } else {
#if defined(__APPLE__)
        platformData.nwh = glfwGetCocoaWindow(window);
        platformData.type = bgfx::NativeWindowHandleType::Default;
#elif defined(_WIN32)
        platformData.nwh = glfwGetWin32Window(window);
        platformData.type = bgfx::NativeWindowHandleType::Default;
#elif defined(__linux__)
    #if defined(PROJV_USE_X11)
        platformData.ndt = glfwGetX11Display();
        platformData.nwh = (void*)(uintptr_t)glfwGetX11Window(window);
        platformData.type = bgfx::NativeWindowHandleType::Default;
    #else
        platformData.ndt = glfwGetWaylandDisplay();
        platformData.nwh = glfwGetWaylandWindow(window);
        platformData.type = bgfx::NativeWindowHandleType::Wayland;
    #endif
#endif
        if (platformData.nwh == nullptr) core::error("ERROR: GLFW native window handle returned NULL.");
        }
        platformData.context = nullptr;
        bgfx::setPlatformData(platformData);

        bgfx::Init init;
#if defined(__APPLE__)
        init.type = bgfx::RendererType::Metal;
#else
        // The same SPIR-V shaders on Windows as on Linux (cmake/ProjectVShaders.cmake): one shader
        // backend, not a second one in HLSL.
        init.type = bgfx::RendererType::Vulkan;
#endif
        init.vendorId = desc.vendorId;
        init.deviceId = desc.deviceId;
        // Headless, bgfx takes no back buffer: 0x0 (bgfx::init refuses any other size then).
        init.resolution.width = window == nullptr ? 0u : uint32_t(std::max(desc.size.x, 1));
        init.resolution.height = window == nullptr ? 0u : uint32_t(std::max(desc.size.y, 1));
        init.resolution.reset = desc.vsync ? BGFX_RESET_VSYNC : BGFX_RESET_NONE;
        init.platformData = platformData;

        const auto start = std::chrono::steady_clock::now();
        if (!bgfx::init(init)) {
            core::error("bgfx: init failed");
            return false;
        }
        core::info("bgfx: {} initialised in {:.0f} ms", bgfx::getRendererName(bgfx::getRendererType()),
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        st.running = true;
        st.vsync = desc.vsync;

        const bgfx::Caps* c = bgfx::getCaps();
        st.caps.rendererName = bgfx::getRendererName(c->rendererType);
        st.caps.shaderProfile = c->rendererType == bgfx::RendererType::Metal ? "metal" : "spirv";
        st.caps.shaderExtension = ".bin";
        st.caps.maxTextureSize = c->limits.maxTextureSize;
        st.caps.maxTextureLayers = c->limits.maxTextureLayers;
        st.caps.originBottomLeft = c->originBottomLeft;
        st.caps.textureCopy = (c->supported & BGFX_CAPS_TEXTURE_BLIT) != 0;
        st.caps.textureReadBack = (c->supported & BGFX_CAPS_TEXTURE_READ_BACK) != 0;

        bgfx::VertexLayout layout;
        layout.begin()
            .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
            .end();
        st.quadVertices = bgfx::createVertexBuffer(bgfx::makeRef(QUAD, sizeof(QUAD)), layout);
        st.quadIndices = bgfx::createIndexBuffer(bgfx::makeRef(QUAD_INDICES, sizeof(QUAD_INDICES)));
        return true;
    }

    void shutdownDevice() {
        State& st = state();
        if (!st.running) return;
        if (bgfx::isValid(st.quadVertices)) bgfx::destroy(st.quadVertices);
        if (bgfx::isValid(st.quadIndices)) bgfx::destroy(st.quadIndices);
        st.quadVertices = BGFX_INVALID_HANDLE;
        st.quadIndices = BGFX_INVALID_HANDLE;
        bgfx::shutdown();
        for (State::Reading& r : st.readings) r.out->status = Pending<Image>::Status::Failed;
        st = State{};
    }

    void resetBackBuffer(core::ivec2 size, bool vsync) {
        state().vsync = vsync;
        bgfx::reset(uint32_t(std::max(size.x, 1)), uint32_t(std::max(size.y, 1)), vsync ? BGFX_RESET_VSYNC : BGFX_RESET_NONE,
                    bgfx::TextureFormat::Count);
    }

    uint32_t frame() {
        State& st = state();
        st.frameNumber = bgfx::frame();
        std::erase_if(st.readings, [&](const State::Reading& r) {
            if (st.frameNumber < r.frame) return false;
            r.out->status = Pending<Image>::Status::Ready;
            return true;
        });
        return st.frameNumber;
    }
}
