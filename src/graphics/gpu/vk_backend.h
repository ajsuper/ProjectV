#pragma once
// The Vulkan backend's state (docs/plans/vulkan-backend.md, V1). Internal: included by src/graphics/gpu/
// and by the backend halves of the layers that record their own commands (the ImGui renderer). The
// only headers in the engine that include Vulkan, through volk.
#include <volk.h>
#include <vk_mem_alloc.h>

#include <array>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "graphics/gpu/gpu.h"

namespace projv::gpu::vk {
    constexpr uint32_t FRAMES = 4;          // the most frames in flight (D7): st.framesInFlight of them are used
    constexpr uint32_t VIEWS = 256;
    // And two slots past them for compute jobs (gpu::COMPUTE_BEFORE, COMPUTE_AFTER), run first and last.
    constexpr uint32_t VIEW_SLOTS = VIEWS + 2;
    constexpr uint32_t STAGES = 16;         // texture stages, as bgfx's binding model has them (V1.2)

    // The binding model (V1.2, V2.4): one set, pushed each draw (V3.2); the uniform blocks, then stage s's
    // combined image sampler.
    constexpr uint32_t VERTEX_UBO_BINDING = 0, FRAGMENT_UBO_BINDING = 1;
    constexpr uint32_t TEXTURE_BINDING = 2;   // stage s's combined image sampler: TEXTURE_BINDING + s
    // A compute shader's (docs/plans/compute-passes.md): its uniform block at FRAGMENT_UBO_BINDING, then storage
    // image i at IMAGE_BINDING + i (pjv_compat.glsl's PJV_OUTPUT).
    constexpr uint32_t IMAGES = 8;
    constexpr uint32_t IMAGE_BINDING = TEXTURE_BINDING + STAGES;
    // Storage buffer i at BUFFER_BINDING + i (pjv_compat.glsl's PJV_BUFFER; C2).
    constexpr uint32_t BUFFERS = 8;
    constexpr uint32_t BUFFER_BINDING = IMAGE_BINDING + IMAGES;
    // The ray scene's (ray queries, a prototype): one top-level acceleration structure.
    constexpr uint32_t RAY_SCENE_BINDING = BUFFER_BINDING + BUFFERS;
    // The fullscreen quad's buffer: four vertices (position, UV), six indices, then zeros.
    constexpr uint32_t QUAD_INDICES = 80, QUAD_ZEROS = 96;

    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = nullptr;
        uint8_t* mapped = nullptr;
        VkDeviceSize size = 0;
    };

    struct TextureVk {
        bool alive = false;
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation allocation = nullptr;
        VkImageView view2D = VK_NULL_HANDLE;      // layer 0 as a 2D image
        VkImageView viewArray = VK_NULL_HANDLE;   // every layer as a 2D array
        VkImageView viewOpaque = VK_NULL_HANDLE;  // layer 0 with alpha read as one (made when asked)
        VkFormat vkFormat = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        Format format = Format::Unknown;
        int width = 0, height = 0;
        uint16_t layers = 1;
        uint32_t flags = 0;
        // Where the image stands in the frame being recorded (V3.1): its layout, the stages and accesses of
        // its last write, and the stages that have read it since (each already ordered after that write).
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkPipelineStageFlags2 writeStages = 0;
        VkAccessFlags2 writeAccess = 0;
        VkPipelineStageFlags2 readStages = 0;
        int64_t bytes = 0;
        std::string name;
        bool external = false;   // an image someone else made (wrapImage): its views are ours, the image is not
        // A Sparse texture's (V4): each layer's memory (null: none), what a layer takes, and what it may be.
        bool sparse = false;
        std::vector<VmaAllocation> layerMemory;
        VkDeviceSize layerBytes = 0, sparseAlignment = 0;
        uint32_t memoryTypeBits = 0;
    };

    // A storage buffer (C2), and what last touched it, for the barriers (as a texture's, without a layout).
    struct StorageBufferVk {
        bool alive = false;
        Buffer memory;
        std::string name;
        VkPipelineStageFlags2 writeStages = 0, readStages = 0;
        VkAccessFlags2 writeAccess = 0;
    };

    struct TargetVk {
        bool alive = false;
        std::vector<Texture> colour;
        bool ownsTextures = false;
    };

    // A uniform or sampler a shader reads, from its SPIR-V (SPIRV-Reflect, V2.5).
    struct ShaderUniform {
        std::string name;
        uint8_t type = 0;          // 0 sampler, 2 vec4, 3 mat3, 4 mat4 (bgfx's numbering, kept)
        uint8_t num = 1;
        uint16_t regIndex = 0;     // bytes into the block; for a sampler, its binding (2 + stage)
        uint8_t texComponent = 0;  // a sampler's: 0 float, 1 int, 2 uint
        uint8_t texDimension = 0;  // a sampler's: 0x02 2D, 0x03 2D array
        int predefined = -1;       // which of bgfx's predefined uniforms, or -1
        bool readOnly = false;     // a storage buffer's: declared readonly
    };

    struct ShaderVk {
        bool alive = false;
        bool released = false;   // destroyed by its owner, kept while a program still uses it
        int programs = 0;
        bool fragment = false;
        bool compute = false;   // its block is at FRAGMENT_UBO_BINDING, as a fragment shader's
        VkShaderModule module = VK_NULL_HANDLE;
        std::vector<ShaderUniform> uniforms;   // values and predefined ones; samplers below
        std::vector<ShaderUniform> samplers;
        std::vector<ShaderUniform> images;   // a compute shader's storage images; regIndex the binding
        std::vector<ShaderUniform> buffers;  // ... and its storage buffers
        bool rayScene = false;               // it reads an acceleration structure at RAY_SCENE_BINDING
        struct Attribute {
            uint32_t location = 0;
            int quad = -1;   // what the fullscreen quad gives it: 0 the position, 1 the UV, -1 zeros
        };
        std::vector<Attribute> attributes;   // a vertex shader's inputs
        uint16_t blockSize = 0;
        uint32_t groupSize[3] = {1, 1, 1};   // a compute shader's workgroup (local_size)
        std::string name;
    };

    struct PipelineKey {
        std::array<VkFormat, 8> formats{};
        uint8_t count = 0;
        Blend blend = Blend::None;
        bool operator==(const PipelineKey&) const = default;
    };
    struct PipelineKeyHash {
        size_t operator()(const PipelineKey& k) const {
            size_t h = size_t(k.blend) * 31 + k.count;
            for (uint8_t i = 0; i < k.count; i++) h = h * 131 + size_t(k.formats[i]);
            return h;
        }
    };

    struct ProgramVk {
        bool alive = false;
        Shader vertex, fragment;   // a compute program's shader is both (the samplers are found once)
        bool compute = false;
        VkPipeline computePipeline = VK_NULL_HANDLE;
        bool destroyShaders = false;
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;   // pushed each draw (V3.2)
        VkPipelineLayout layout = VK_NULL_HANDLE;
        std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHash> pipelines;
    };

    struct UniformVk {
        bool alive = false;
        std::string name;
        UniformType type = UniformType::Vec4;
        uint16_t count = 1;
        int refs = 0;
        std::vector<float> value;   // as set: 4, 9 or 16 floats an element
    };

    // What a draw binds at one stage.
    struct Binding {
        Texture texture;
        uint32_t flags = ~0u;
    };

    // Everything a pass does in a frame, in submission order (V1.4).
    struct Draw {
        Program program;
        Blend blend = Blend::None;
        std::array<Binding, STAGES> stages{};
        VkBuffer blocks = VK_NULL_HANDLE;                   // the frame's uniform buffer, as it was then
        VkDeviceSize vertexBlock = 0, fragmentBlock = 0;
        // A dispatch's (compute programs only): its storage images, and the groups it runs.
        std::array<Texture, IMAGES> images{};
        std::array<StorageBuffer, BUFFERS> buffers{};
        uint32_t groups[3] = {0, 0, 0};
        StorageBuffer indirect;            // valid: the group counts are read from it, at indirectOffset
        RayScene rayScene;                 // its ray scene, where its shaders read one
        VkDeviceSize indirectOffset = 0;
    };
    struct Copy {
        Texture dst, src;
        uint16_t dstLayer = 0, srcLayer = 0, layers = 1;
        int dstX = 0, dstY = 0, srcX = 0, srcY = 0, width = 0, height = 0;
    };
    // A storage buffer's bytes into a texture's texels (gpu::copyBufferToTexture), after the view's dispatches.
    struct BufferCopy {
        StorageBuffer src;
        VkDeviceSize srcOffset = 0;
        Texture dst;
        uint16_t layer = 0;
        int x = 0, y = 0, width = 0, height = 0;
    };
    // Recorded inside the view's rendering, after its draws (the ImGui renderer); or, `beforeRendering`,
    // outside it, after the view's copies and before its barriers (the RmlUi renderer, which draws into
    // images of its own and orders them itself, through useTexture for the backend's).
    struct Callback {
        std::function<void(VkCommandBuffer)> record;
        std::vector<Texture> sampled;   // made shader-readable first (inside the rendering only)
        bool beforeRendering = false;
    };

    struct View {
        // Kept across frames, as bgfx keeps them.
        Target target;
        core::ivec2 size{0, 0};
        bool clear = false;
        uint32_t clearRgba = 0x000000ff;
        std::string name;
        // This frame's.
        bool touched = false;
        std::vector<Draw> draws;
        std::vector<Draw> dispatches;   // run after the copies and callbacks, before the draws
        std::vector<Copy> copies;
        std::vector<BufferCopy> bufferCopies;
        std::vector<Callback> callbacks;
    };

    struct Upload {
        Texture texture;
        uint16_t layer = 0, layers = 1;
        int x = 0, y = 0, width = 0, height = 0;
        VkBuffer buffer = VK_NULL_HANDLE;   // the frame's staging buffer it is in
        VkDeviceSize offset = 0;
        uint32_t rowTexels = 0;             // 0: tightly packed
    };
    struct Readback {
        Texture texture;
        std::shared_ptr<Pending<Image>::Shared> out;   // its texels sized when asked for
        const uint8_t* mapped = nullptr;   // set at frame(): where in the readback buffer it lands
        VkDeviceSize offset = 0;
        VkDeviceSize bytes = 0;
    };
    struct BufferReadback {
        StorageBuffer buffer;
        VkDeviceSize offset = 0, bytes = 0;
        std::shared_ptr<Pending<std::vector<uint8_t>>::Shared> out;
        const uint8_t* mapped = nullptr;   // set at frame(): where in the readback buffer it lands
    };
    struct Screenshot {
        std::string path;
        const uint8_t* mapped = nullptr;
        int width = 0, height = 0;
    };

    // One frame in flight's resources.
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        VkSemaphore bound = VK_NULL_HANDLE;   // its sparse binds are done (waited on by its commands)
        Buffer staging;           // uploads
        VkDeviceSize stagingUsed = 0;
        Buffer uniforms;          // uniform blocks
        VkDeviceSize uniformsUsed = 0;
        Buffer readback;          // readbacks and screenshots
        VkDeviceSize readbackUsed = 0;
        std::vector<Readback> readbacks;
        std::vector<BufferReadback> bufferReadbacks;
        std::vector<Screenshot> screenshots;
        std::vector<std::function<void()>> destroys;   // run once this frame's fence has passed
        VkQueryPool timestamps = VK_NULL_HANDLE;
        std::vector<std::pair<ViewId, uint32_t>> timedViews;   // view, first query
        uint32_t number = 0;      // which frame() it was
        bool submitted = false;
    };

    struct State {
        bool running = false;
        bool validation = false;
        bool vsync = false;
        bool profiling = false;
        Caps caps;

        VkInstance instance = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties properties{};
        VkDevice device = VK_NULL_HANDLE;
        uint32_t queueFamily = 0;
        VkQueue queue = VK_NULL_HANDLE;
        VmaAllocator allocator = nullptr;
        bool memoryBudget = false;
        VkDeviceSize scratchAlignment = 1;   // ray queries' build scratch (vk_rays.cpp)

        // The window (none: headless).
        GLFWwindow* window = nullptr;
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        VkFormat swapchainFormat = VK_FORMAT_UNDEFINED;
        bool swapchainFailing = false;   // the last vkCreateSwapchainKHR failed (logged once)
        VkExtent2D swapchainExtent{0, 0};
        std::vector<VkImage> swapchainImages;
        std::vector<VkImageView> swapchainViews;
        std::vector<VkImageLayout> swapchainLayouts;
        std::vector<VkSemaphore> presented;   // one per swapchain image: rendering done, present may go
        core::ivec2 windowSize{1, 1};
        bool swapchainDirty = false;
        uint32_t imageIndex = 0;
        bool imageAcquired = false;

        std::array<Frame, FRAMES> frames;
        uint32_t frameIndex = 0;    // which of `frames` is being built
        uint32_t frameNumber = 0;   // frame() calls so far

        std::vector<TextureVk> textures;
        std::vector<TargetVk> targets;
        std::vector<ShaderVk> shaders;
        std::vector<ProgramVk> programs;
        std::vector<UniformVk> uniforms;
        std::unordered_map<std::string, uint32_t> uniformByName;
        std::vector<uint32_t> freeTextures, freeTargets, freeShaders, freePrograms, freeUniforms;

        std::array<View, VIEW_SLOTS> views;
        std::array<Binding, STAGES> pending{};   // setTexture since the last draw
        std::array<Texture, IMAGES> pendingImages{};   // setImage since the last dispatch
        std::array<StorageBuffer, BUFFERS> pendingBuffers{};   // setStorageBuffer since the last dispatch
        RayScene pendingRayScene;                              // setRayScene since the last draw or dispatch
        std::vector<StorageBufferVk> storageBuffers;
        std::vector<uint32_t> freeStorageBuffers;
        struct BufferWrite {
            StorageBuffer buffer;
            VkBuffer staging = VK_NULL_HANDLE;
            VkDeviceSize from = 0, to = 0, bytes = 0;
        };
        std::vector<BufferWrite> bufferWrites;   // this frame's, after its texture uploads
        std::vector<Upload> uploads;             // this frame's, before its passes
        // Sparse memory (V4): binds and unbinds, made before the frame's commands run; and layers to take
        // memory from once no frame in flight may read them (requested in an earlier frame than this one).
        struct SparseBind {
            Texture texture;
            uint32_t layer = 0;
            VmaAllocation memory = nullptr;   // null: unbind
        };
        std::vector<SparseBind> sparseBinds;
        struct SparseRelease {
            Texture texture;
            uint32_t layer = 0;
            uint32_t requested = 0;          // the frame number it was asked in
        };
        std::vector<SparseRelease> sparseReleases;
        std::vector<Texture> doomedTextures;   // destroyed while the frame was built: gone once it is submitted
    std::vector<Texture> clears;             // render targets made since the last frame: cleared to zero first

        Buffer quad;                              // the fullscreen quad's vertices, then its indices
        std::array<VkSampler, 16> samplers{};     // by SamplePoint and SampleClamp* bits
        // Bound where a shader samples a stage nothing was set on: by component (float, int, uint)
        // and by 2D or array.
        std::array<std::array<Texture, 2>, 3> placeholders{};

        float timestampPeriod = 1.0f;
        FrameStats stats;
        std::vector<std::string> screenshotRequests;
        std::vector<std::future<void>> screenshotWrites;   // files being written off the main thread
        std::vector<std::function<void(Texture)>> textureDestroyed;   // the ImGui renderer's caches

        double lastFrameStart = 0.0;

        // OpenXR's (src/xr/, V6).
        struct DeviceHooks {
            // Set, each replaces the backend's own step: the runtime creates the instance and the device (adding
            // what it needs to what the backend asks for), and names the GPU the headset is wired to.
            std::function<VkResult(const VkInstanceCreateInfo&, VkInstance&)> createInstance;
            std::function<VkPhysicalDevice(VkInstance)> physicalDevice;
            std::function<VkResult(VkPhysicalDevice, const VkDeviceCreateInfo&, VkDevice&)> createDevice;
        } hooks;
        bool windowNeverWaits = false;   // a frame with no free window image is not drawn to the window
        uint32_t framesInFlight = 2;     // two displayed frames; a headset's, drawn an eye a frame, four
        std::vector<std::pair<Texture, VkImageLayout>> finalLayouts;   // this frame's, after everything else
    };

    State& state();
    bool check(VkResult result, const char* what);

    // Ray queries (vk_rays.cpp, a prototype).
    void recordRayBuilds(VkCommandBuffer cmd);   // this frame's builds, at its start
    void recordDeviceRayBuilds(VkCommandBuffer cmd);   // GPU-written boxes', after the compute jobs before the views
    VkAccelerationStructureKHR rayScene(RayScene handle);   // built, or null
    void destroyRayResources();

    // Resources (vk_resources.cpp).
    TextureVk* texture(Texture handle);
    StorageBufferVk* storageBuffer(StorageBuffer handle);
    VkImageView opaqueView(Texture handle);
    VkSampler sampler(uint32_t sampleFlags);
    void destroyNow(TextureVk& texture);
    void destroyProgramNow(ProgramVk& program);
    VkFormat toVk(Format format);
    // This frame's sparse binds, with the releases now safe (vk_resources.cpp). True when anything was bound:
    // the frame's commands then wait on `signal`.
    bool bindSparse(VkSemaphore signal);
    // The textures destroyed while the frame was built, once it has recorded everything that uses them.
    void retireTextures();
    Buffer createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible, bool readback = false);
    void destroyBuffer(Buffer& buffer);
    // Space in a frame's growing host buffer; grows it (the old one retired with the frame) when full.
    VkDeviceSize reserve(Buffer& buffer, VkDeviceSize& used, VkDeviceSize bytes, VkDeviceSize alignment,
                         VkBufferUsageFlags usage, bool readback = false);
    // Run `fn` once the frame being built has finished on the GPU.
    void deferDestroy(std::function<void()> fn);


    // Recording (vk_frame.cpp): adds `callback` to `view`'s work this frame.
    void addCallback(ViewId view, Callback callback);
    // ---- OpenXR's (src/xr/; docs/plans/vulkan-backend.md V6) ------------------------------------------------
    // Before initDevice: who creates the instance and device, and picks the GPU.
    void setDeviceHooks(State::DeviceHooks hooks);
    // Frames in flight, 1 to FRAMES, before initDevice. A headset draws each eye in a frame of its own, so it asks
    // for four: two displayed frames, as a window has. With two, each eye's frame would wait for the other's.
    void setFramesInFlight(uint32_t frames);
    // A window that mirrors a headset never waits for a free image of its own (without vsync): a frame with none
    // free is not drawn to it or presented, so the window cannot hold up the headset's frame.
    void setWindowNeverWaits(bool neverWaits);
    // An image someone else made (an OpenXR swapchain's), as a texture to draw into and sample: viewed as `format`
    // (`image` made with that format, or mutable to it), in `layout` now. Destroying the texture destroys only
    // what the backend made for it; it is never cleared.
    Texture wrapImage(VkImage image, Format format, int width, int height, VkImageLayout layout);
    // A wrapped texture whose image is about to go (an OpenXR swapchain destroyed): what the backend made for it
    // is destroyed now, and the handle with it. The device must be idle.
    void forgetImage(Texture texture);
    // The texture is in `layout` once this frame's commands are done, whatever they last did with it (an OpenXR
    // swapchain image is released as a colour attachment).
    void leaveInLayout(Texture texture, VkImageLayout layout);

    // From a beforeRendering callback, outside any rendering: orders `texture` after what the frame did with
    // it so far, for what comes next (V3.1's tracking, one texture at a time).
    enum class TextureUse : uint8_t { Sampled, CopySrc, CopyDst };
    void useTexture(VkCommandBuffer cmd, Texture texture, TextureUse use);
    // The window's format, and the number of its images (the ImGui renderer's pipeline).
    VkFormat windowFormat();
    uint32_t windowImageCount();
}
