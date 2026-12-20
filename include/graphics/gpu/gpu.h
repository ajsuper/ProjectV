#pragma once
// The GPU as the framework and its programs see it (docs/plans/vulkan-backend.md, D2): typed handles,
// the framework's own formats, and the calls the engine makes. The backend implements it -- Vulkan
// (src/graphics/gpu/), which replaced bgfx (docs/plans/vulkan-backend.md) -- and only the backend includes its
// API. Nothing here names one.
//
// A frame is passes in order. A pass is a ViewId: its place in the frame, the target it writes, and what
// is drawn into it. Views run in ascending order (the renderer's passes from 0, the frame copy, then the
// overlays: graphics/render_instance.h, ui/ui.h).
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/math.h"

struct GLFWwindow;

namespace projv::gpu {
    // A handle names an object the backend made. It is a value: copy it freely; it says nothing about
    // whether the object still exists once destroyed. Default-constructed it is invalid, as is `{}`.
    template <typename Tag>
    struct Handle {
        static constexpr uint32_t INVALID = 0xffffffffu;
        uint32_t id = INVALID;
        constexpr bool valid() const { return id != INVALID; }
        friend constexpr bool operator==(Handle a, Handle b) { return a.id == b.id; }
        friend constexpr bool operator!=(Handle a, Handle b) { return a.id != b.id; }
    };
    using Texture = Handle<struct TextureTag>;
    using Target  = Handle<struct TargetTag>;    // colour attachments drawn into together (MRT); invalid: the window
    using Shader  = Handle<struct ShaderTag>;
    using Program = Handle<struct ProgramTag>;
    using Uniform = Handle<struct UniformTag>;   // a uniform or a sampler, by the name a shader declares it with
    using StorageBuffer = Handle<struct StorageBufferTag>;   // memory a compute shader reads and writes (PJV_BUFFER)
    using RayBoxes = Handle<struct RayBoxesTag>;   // a bottom-level acceleration structure: boxes (ray queries)
    using RayScene = Handle<struct RaySceneTag>;   // a top-level one: instances of RayBoxes, bound to shaders

    template <typename Tag> constexpr bool isValid(Handle<Tag> h) { return h.valid(); }

    // A pass's place in the frame: 0..255, run in ascending order.
    using ViewId = uint16_t;
    // Two views past the 256 that only take dispatches (docs/plans/gpu-compute.md, G2): compute jobs run before
    // every view, and after every view (before readbacks), each ordered after what came before it.
    inline constexpr ViewId COMPUTE_BEFORE = 256;
    inline constexpr ViewId COMPUTE_AFTER = 257;

    // ---- Formats ------------------------------------------------------------------------------------
    enum class Format : uint8_t {
        Unknown,
        R1, R8, R8I, R8U, R16I, R16U, R16F, R32I, R32U, R32F,
        RG8, RG8I, RG8U, RG16I, RG16U, RG16F, RG32I, RG32U, RG32F,
        RGB8I, RGB8U, RGB10A2, RG11B10F,
        RGBA8, BGRA8, RGBA8I, RGBA8U, RGBA16, RGBA16I, RGBA16U, RGBA16F, RGBA32I, RGBA32U, RGBA32F,
        D24S8, D32F,
        Count
    };
    // Bytes a texel, 0 for formats smaller than a byte (R1).
    uint32_t bytesPerTexel(Format format);
    std::string_view formatName(Format format);

    // ---- Textures -----------------------------------------------------------------------------------
    // What a texture is for, and how it is sampled when bound without flags of its own (setTexture).
    enum TextureFlags : uint32_t {
        TextureNone      = 0,
        RenderTarget     = 1u << 0,   // drawn into (a Target's attachment)
        ReadBack         = 1u << 1,   // read back to the CPU (readback)
        CopyDst          = 1u << 2,   // copied into (copyTexture)
        SamplePoint      = 1u << 3,   // nearest, not linear
        SampleClampU     = 1u << 4,
        SampleClampV     = 1u << 5,
        SampleClampW     = 1u << 6,
        SampleClamp      = SampleClampU | SampleClampV,
        Sparse           = 1u << 7,   // its layers have no memory until committed (commitLayers; caps().sparseTextures)
        Storage          = 1u << 8,   // written by a compute shader (setImage; formatStorable says which formats can)
    };

    struct TextureDesc {
        int width = 1, height = 1;
        uint16_t layers = 1;          // > 1: a 2D array
        bool mips = false;
        Format format = Format::RGBA8;
        uint32_t flags = TextureNone;
    };

    // `initial` (optional) is the whole texture's texels, copied. A texture made with initial data and
    // without CopyDst may be immutable: update it only if it was made without.
    Texture createTexture(const TextureDesc& desc, std::span<const uint8_t> initial = {});
    // Gives layers [first, first + count) of a Sparse texture memory (`resident`), or takes it back. A layer is
    // updated and sampled only while it has memory; what it held is gone once taken back. Memory is given at
    // once, before anything the frame records reads it; taken back after the GPU is done with the frames that
    // may have read it. False when the GPU has no memory for them (then none is given), or the texture is not
    // Sparse.
    bool commitLayers(Texture texture, uint16_t first, uint16_t count, bool resident);
    // Copies `data` (rows of `pitch` bytes; 0: tightly packed) into the rectangle of one layer.
    void updateTexture(Texture texture, uint16_t layer, int x, int y, int width, int height,
                       std::span<const uint8_t> data, uint32_t pitch = 0);
    // A GPU copy of a rectangle of `layers` layers (`width`/`height` 0: the whole source), ordered in
    // `view`. The destination is made CopyDst. caps().textureCopy says if it works.
    void copyTexture(ViewId view, Texture dst, uint16_t dstLayer, int dstX, int dstY, Texture src,
                     uint16_t srcLayer = 0, int srcX = 0, int srcY = 0, int width = 0, int height = 0,
                     uint16_t layers = 1);
    // ---- Reading back (D9) --------------------------------------------------------------------------
    struct Image {
        int width = 0, height = 0;
        Format format = Format::RGBA8;
        std::vector<uint8_t> texels;   // row 0 first, rows tightly packed
    };
    // What the GPU hands back some frames after it was asked for, without anything waiting for it. A
    // value: copies share the one result. It changes only inside frame(), so it is read on the thread
    // that calls frame().
    template <typename T>
    class Pending {
    public:
        enum class Status : uint8_t { Waiting, Ready, Failed };
        struct Shared {
            Status status = Status::Waiting;
            T value{};
        };
        Pending() = default;
        explicit Pending(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}
        bool valid() const { return shared_ != nullptr; }   // asked for, and not reset
        bool ready() const { return shared_ != nullptr && shared_->status == Status::Ready; }
        bool failed() const { return shared_ != nullptr && shared_->status == Status::Failed; }
        // The value once ready(); null before, and if it failed.
        const T* get() const { return ready() ? &shared_->value : nullptr; }
        void reset() { shared_.reset(); }
    private:
        std::shared_ptr<Shared> shared_;
    };
    // Reads layer 0 of `texture` (made with ReadBack) as it is once this frame's views have run. Ready a
    // frame or two later; it fails if the texture is gone before the frame is recorded.
    Pending<Image> readback(Texture texture);
    // Copies `buffer`'s bytes from `srcOffset` (tightly packed rows) into `width` x `height` texels of `texture`
    // (made CopyDst) at (x, y) in `layer`, after `view`'s dispatches: what a compute job wrote, into a texture.
    void copyBufferToTexture(ViewId view, StorageBuffer buffer, size_t srcOffset, Texture texture, uint16_t layer, int x, int y,
                             int width, int height);
    // Reads `bytes` at `offset` of `buffer` (both multiples of 4) as it is once this frame's views and
    // COMPUTE_AFTER's jobs have run. Ready a frame or two later; fails if the buffer is gone first.
    Pending<std::vector<uint8_t>> readback(StorageBuffer buffer, size_t offset, size_t bytes);
    void setName(Texture texture, std::string_view name);

    // ---- Targets ------------------------------------------------------------------------------------
    // `ownsTextures`: destroying the target destroys them.
    Target createTarget(std::span<const Texture> colour, bool ownsTextures = false);
    // The target's attachment at `index` (invalid: none there).
    Texture targetTexture(Target target, uint8_t index = 0);
    // Whether a texture of `format` can be made Storage, and so written by a compute shader.
    bool formatStorable(Format format);

    // ---- Shaders and programs -----------------------------------------------------------------------
    // `bytes` is a compiled shader as the build makes them (projv_compile_shaders); copied.
    Shader createShader(std::span<const uint8_t> bytes, std::string_view name = {});
    Program createProgram(Shader vertex, Shader fragment, bool destroyShaders = false);
    // A compute program (a shader compiled `--type c`; docs/plans/compute-passes.md). Invalid if `compute`
    // is not one.
    Program createComputeProgram(Shader compute, bool destroyShader = false);

    enum class UniformType : uint8_t { Sampler, Vec4, Mat3, Mat4 };
    struct UniformInfo {
        std::string name;
        UniformType type = UniformType::Vec4;
        uint16_t count = 1;
    };
    // The uniforms and samplers a compiled shader declares.
    std::vector<UniformInfo> shaderUniforms(Shader shader);

    // One per name: creating a name twice returns the same uniform, counted; destroy each.
    Uniform createUniform(std::string_view name, UniformType type, uint16_t count = 1);
    UniformInfo uniformInfo(Uniform uniform);
    // Sets it for every draw after this one until set again (`count` elements of its type).
    void setUniform(Uniform uniform, const void* value, uint16_t count = 1);

    // ---- Storage buffers (docs/plans/compute-passes.md, C2) ---------------------------------------------
    // `bytes` of GPU memory, zeroed, that compute shaders read and write, and an indirect dispatch reads its
    // group counts from. Invalid when there is no memory for it.
    StorageBuffer createStorageBuffer(size_t bytes, std::string_view name = {});
    size_t storageBufferSize(StorageBuffer buffer);
    // Writes `data` at `offset` at the start of this frame, before its views (a counter reset each frame).
    void updateStorageBuffer(StorageBuffer buffer, size_t offset, std::span<const uint8_t> data);

    // ---- Ray queries (docs/plans/ray-queries.md, a prototype; caps().rayQuery) --------------------------
    // Acceleration structures for GL_EXT_ray_query: boxes the hardware finds a ray's candidates among (a shader
    // decides each candidate's hit). Built on the GPU at the start of the frame they are made or updated in.
    struct RayBox {
        core::vec3 minimum{0.0f}, maximum{0.0f};
    };
    struct RayInstance {
        float transform[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};   // local to world, 3x4, row-major
        uint32_t customIndex = 0;   // what the shader reads back (24 bits)
        RayBoxes boxes;
    };
    // `groups`, when given: the boxes are that many geometries, of those counts in order (0 allowed), which a shader
    // tells apart by rayQueryGetIntersectionGeometryIndexEXT (the primitive index counting from 0 in each).
    RayBoxes createRayBoxes(std::span<const RayBox> boxes, std::span<const uint32_t> groups = {});
    // Boxes a compute job writes: the first `count` of `source` (6 floats each: minimum, maximum; an inactive one a
    // NaN minimum), one geometry. Built after the frame's compute jobs before the views -- the frame it is made in,
    // then each frame refreshRayBoxes asks -- with the top levels naming it. `source` must outlive it.
    RayBoxes createRayBoxes(StorageBuffer source, uint32_t count);
    void refreshRayBoxes(RayBoxes boxes);
    RayScene createRayScene();
    // Its instances from this frame on (rebuilt at the frame's start).
    void updateRayScene(RayScene scene, std::span<const RayInstance> instances);
    // Binds `scene` for the next draw or dispatch, at the binding a shader's accelerationStructureEXT takes (34).
    void setRayScene(RayScene scene);
    // Whether a live program reads a ray scene: the engine builds the scene's only while one does.
    bool rayScenesRead();

    // ---- Destruction --------------------------------------------------------------------------------
    // Freed once the GPU is done with them. Invalid handles are ignored.
    void destroy(Texture texture);
    void destroy(Target target);
    void destroy(Shader shader);
    void destroy(Program program);
    void destroy(Uniform uniform);
    void destroy(StorageBuffer buffer);
    void destroy(RayBoxes boxes);
    void destroy(RayScene scene);

    // ---- Passes -------------------------------------------------------------------------------------
    // Where `view` draws: `target` (invalid: the window) over (0, 0, size). Clears nothing.
    void setView(ViewId view, Target target, core::ivec2 size);
    void setViewName(ViewId view, std::string_view name);
    // Clears the view's colour to `rgba` (0xRRGGBBAA) before it draws; `on` false: no clear.
    void setViewClear(ViewId view, bool on, uint32_t rgba = 0x000000ff);
    // Runs the view this frame though nothing is drawn in it (its clear, a copy ordered in it).
    void touch(ViewId view);

    // Binds `texture` to sampler `stage` for the next draw; `flags` (TextureFlags' Sample*) override the
    // texture's own; `~0u`: its own.
    void setTexture(uint8_t stage, Uniform sampler, Texture texture, uint32_t flags = ~0u);

    enum class Blend : uint8_t {
        None,           // written as is
        Alpha,          // src.a over dst
        Premultiplied,  // src + dst * (1 - src.a)
    };
    // Draws a quad over the view with `program`, its vertex shader given the quad's position and UV
    // (0,0 at the top left). Uses the textures and uniforms set since the last draw.
    void drawFullscreen(ViewId view, Program program, Blend blend = Blend::None);

    // Binds `texture` (made Storage) as storage image `slot` (0..7, the shader's PJV_OUTPUT slot) for the
    // next dispatch.
    void setImage(uint8_t slot, Texture texture);
    // Runs `program` (createComputeProgram) in groupsX x groupsY x groupsZ workgroups, in `view`, before the view's draws,
    // with the textures, images and uniforms set since the last draw or dispatch.
    void dispatch(ViewId view, Program program, uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ = 1);
    // Binds `buffer` as storage buffer `slot` (0..7, the shader's PJV_BUFFER slot) for the next dispatch.
    void setStorageBuffer(uint8_t slot, StorageBuffer buffer);
    // A compute program's workgroup size (the shader's local_size; pjv_compat.glsl's PJV_GROUP_SIZE_*); zeros
    // for anything else.
    std::array<uint32_t, 3> groupSize(Program program);
    // As dispatch, its group counts the three uints at `offset` in `args`, written by an earlier dispatch.
    void dispatchIndirect(ViewId view, Program program, StorageBuffer args, size_t offset = 0);

    // ---- The frame ----------------------------------------------------------------------------------
    struct Caps {
        std::string rendererName;
        std::string shaderProfile;       // what shaders are compiled to: "spirv" (engine_shaders.h)
        uint32_t maxTextureSize = 0;
        uint32_t maxTextureLayers = 0;
        bool originBottomLeft = false;   // a render target's row 0 is its bottom (texture UVs flip)
        bool textureCopy = false;        // copyTexture works
        bool textureReadBack = false;    // readback works
        bool sparseTextures = false;     // Sparse textures work (2D arrays, a layer at a time)
        bool rayQuery = false;           // ray queries are on (a device with them, PROJV_RAY_QUERY not 0): RayBoxes, RayScene
        uint64_t sparseAddressBytes = 0; // what the device's Sparse textures may span in all, memory or not
    };
    const Caps& caps();

    // The window's next frame, saved as `path` + ".tga" once drawn (on Vulkan, written off the main
    // thread; shutdownDevice() waits for the writes).
    void requestScreenshot(std::string_view path);

    struct PassTime {
        ViewId view = 0;
        std::string name;
        double gpuMs = 0.0;
    };
    // The last frame the GPU finished. CPU times are always there; GPU times only while profiling.
    struct FrameStats {
        double cpuFrameMs = 0.0;      // main thread, frame to frame
        double cpuSubmitMs = 0.0;     // the backend's submit
        double waitRenderMs = 0.0;    // the main thread waiting for the backend
        double waitSubmitMs = 0.0;    // the backend waiting for the main thread
        bool gpuTimed = false;
        uint32_t gpuFrame = 0;        // which frame the GPU times are of
        double gpuMs = 0.0;
        double uploadGpuMs = 0.0;     // the frame's texture uploads, before its passes
        std::vector<PassTime> passes; // those drawn, in view order
        core::ivec2 backBuffer{0, 0};
        int64_t gpuMemoryUsed = 0;    // bytes; 0 when the backend cannot tell
        int64_t gpuMemoryMax = 0;
        // What the backend holds and did, for the dev layer.
        struct Counts {
            uint32_t draws = 0, computes = 0, copies = 0;
            uint32_t barriers = 0;                         // image barriers issued
            int64_t uploadBytes = 0;                       // texture bytes uploaded this frame
            uint32_t textures = 0, targets = 0, programs = 0, uniforms = 0;
            int64_t textureMemory = 0, targetMemory = 0;   // bytes
            uint32_t gpuLatency = 0;                       // frames the GPU ran behind, at most
        } counts;
    };
    const FrameStats& frameStats();
    // Per-pass GPU timing (timestamps around each view). Off by default.
    void setProfiling(bool on);
    bool profiling();

    // ---- The device (RenderInstance owns it) ----------------------------------------------------------
    struct DeviceDesc {
        GLFWwindow* window = nullptr;
        core::ivec2 size{1, 1};
        bool vsync = false;
        uint16_t vendorId = 0;   // 0: the backend picks
        uint16_t deviceId = 0;
    };
    bool initDevice(const DeviceDesc& desc);
    void shutdownDevice();
    // The window's size or vsync changed.
    void resetBackBuffer(core::ivec2 size, bool vsync);
    // Submits the frame; returns its number.
    uint32_t frame();
}
