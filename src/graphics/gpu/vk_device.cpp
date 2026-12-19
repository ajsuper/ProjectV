// The Vulkan backend's device, window and frame statistics (docs/plans/vulkan-backend.md, V1): the
// instance and its validation (D12), the device (D1), the swapchain on GLFW, and what frameStats reports.
#include "vk_backend.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "core/log.h"

// After volk: GLFW declares glfwCreateWindowSurface when Vulkan's types are there.
#define GLFW_INCLUDE_NONE
#include "GLFW/glfw3.h"

namespace projv::gpu::vk {
    State& state() {
        static State s;
        return s;
    }

    bool check(VkResult result, const char* what) {
        if (result == VK_SUCCESS) return true;
        core::error("vulkan: {} failed ({})", what, int(result));
        return false;
    }

    namespace {
        double nowMs() {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        // D12: PROJV_VK_VALIDATION=0|1|sync; the build's default otherwise.
        int validationLevel() {
            if (const char* v = std::getenv("PROJV_VK_VALIDATION")) {
                if (std::strcmp(v, "sync") == 0) return 2;
                return std::atoi(v) != 0 ? 1 : 0;
            }
#if defined(PROJV_VK_VALIDATION_DEFAULT)
            return 1;
#else
            return 0;
#endif
        }

        VKAPI_ATTR VkBool32 VKAPI_CALL onValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                   VkDebugUtilsMessageTypeFlagsEXT,
                                                   const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
            if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
                core::error("vulkan validation: {}", data->pMessage);
            else
                core::warn("vulkan validation: {}", data->pMessage);
            return VK_FALSE;
        }

        bool hasLayer(const char* name) {
            uint32_t n = 0;
            vkEnumerateInstanceLayerProperties(&n, nullptr);
            std::vector<VkLayerProperties> layers(n);
            vkEnumerateInstanceLayerProperties(&n, layers.data());
            for (const VkLayerProperties& l : layers)
                if (std::strcmp(l.layerName, name) == 0) return true;
            return false;
        }

        bool hasDeviceExtension(VkPhysicalDevice device, const char* name) {
            uint32_t n = 0;
            vkEnumerateDeviceExtensionProperties(device, nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> exts(n);
            vkEnumerateDeviceExtensionProperties(device, nullptr, &n, exts.data());
            for (const VkExtensionProperties& e : exts)
                if (std::strcmp(e.extensionName, name) == 0) return true;
            return false;
        }

        bool createInstance(bool withWindow) {
            State& st = state();
            std::vector<const char*> extensions;
            if (withWindow) {
                uint32_t n = 0;
                const char** glfwExts = glfwGetRequiredInstanceExtensions(&n);
                if (glfwExts == nullptr) {
                    core::error("vulkan: GLFW finds no Vulkan surface support");
                    return false;
                }
                extensions.assign(glfwExts, glfwExts + n);
            }
            const int level = validationLevel();
            std::vector<const char*> layers;
            if (level > 0) {
                if (hasLayer("VK_LAYER_KHRONOS_validation")) {
                    layers.push_back("VK_LAYER_KHRONOS_validation");
                    extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                    st.validation = true;
                } else {
                    core::warn("vulkan: validation asked for, but VK_LAYER_KHRONOS_validation is not installed");
                }
            }

            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.pApplicationName = "ProjectV";
            app.pEngineName = "ProjectV";
            app.apiVersion = VK_API_VERSION_1_3;

            const VkValidationFeatureEnableEXT syncValidation = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
            VkValidationFeaturesEXT features{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
            features.enabledValidationFeatureCount = 1;
            features.pEnabledValidationFeatures = &syncValidation;

            VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            info.pApplicationInfo = &app;
            info.enabledExtensionCount = uint32_t(extensions.size());
            info.ppEnabledExtensionNames = extensions.data();
            info.enabledLayerCount = uint32_t(layers.size());
            info.ppEnabledLayerNames = layers.data();
            if (st.validation && level == 2) info.pNext = &features;
            if (st.hooks.createInstance) {
                if (!check(st.hooks.createInstance(info, st.instance), "creating the Vulkan instance through the hook")) return false;
            } else if (!check(vkCreateInstance(&info, nullptr, &st.instance), "vkCreateInstance")) {
                return false;
            }
            volkLoadInstance(st.instance);

            if (st.validation) {
                VkDebugUtilsMessengerCreateInfoEXT m{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
                m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
                m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
                m.pfnUserCallback = onValidation;
                vkCreateDebugUtilsMessengerEXT(st.instance, &m, nullptr, &st.messenger);
                core::info("vulkan: validation on{}", level == 2 ? ", synchronization too" : "");
            }
            return true;
        }

        // The device: the one asked for by ids, then PROJV_VK_DEVICE (an index or part of a name), then
        // the first discrete GPU, then the first that works.
        bool pickDevice(const DeviceDesc& desc) {
            State& st = state();
            uint32_t n = 0;
            vkEnumeratePhysicalDevices(st.instance, &n, nullptr);
            std::vector<VkPhysicalDevice> devices(n);
            vkEnumeratePhysicalDevices(st.instance, &n, devices.data());

            struct Candidate {
                VkPhysicalDevice device;
                VkPhysicalDeviceProperties props;
                uint32_t family;
            };
            std::vector<Candidate> usable;
            for (VkPhysicalDevice d : devices) {
                VkPhysicalDeviceProperties props;
                vkGetPhysicalDeviceProperties(d, &props);
                if (props.apiVersion < VK_API_VERSION_1_3) continue;
                VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
                VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
                vkGetPhysicalDeviceFeatures2(d, &f);
                if (!f13.dynamicRendering || !f13.synchronization2 || !f13.shaderDemoteToHelperInvocation) continue;
                if (st.surface != VK_NULL_HANDLE && !hasDeviceExtension(d, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
                // Push descriptors (V3.2): a draw's two uniform blocks and every stage's sampler.
                if (!hasDeviceExtension(d, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) continue;
                VkPhysicalDevicePushDescriptorPropertiesKHR push{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
                VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &push};
                vkGetPhysicalDeviceProperties2(d, &props2);
                if (push.maxPushDescriptors < TEXTURE_BINDING + STAGES) continue;
                uint32_t qn = 0;
                vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr);
                std::vector<VkQueueFamilyProperties> families(qn);
                vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, families.data());
                for (uint32_t q = 0; q < qn; q++) {
                    if (!(families[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
                    if (st.surface != VK_NULL_HANDLE) {
                        VkBool32 present = VK_FALSE;
                        vkGetPhysicalDeviceSurfaceSupportKHR(d, q, st.surface, &present);
                        if (!present) continue;
                    }
                    usable.push_back({d, props, q});
                    break;
                }
            }
            if (usable.empty()) {
                core::error("vulkan: no device with Vulkan 1.3, dynamic rendering, synchronization2, demote to helper invocation and {} push descriptors{}",
                            TEXTURE_BINDING + STAGES, st.surface != VK_NULL_HANDLE ? " that can present to the window" : "");
                return false;
            }

            const Candidate* chosen = nullptr;
            if (st.hooks.physicalDevice) {
                // The GPU the headset is wired to, or none.
                const VkPhysicalDevice wanted = st.hooks.physicalDevice(st.instance);
                for (const Candidate& c : usable)
                    if (c.device == wanted) chosen = &c;
                if (chosen == nullptr) {
                    core::error("vulkan: the GPU the headset needs is not one the backend can use (Vulkan 1.3, dynamic rendering, "
                                "synchronization2, push descriptors{})", st.surface != VK_NULL_HANDLE ? ", presenting to the window" : "");
                    return false;
                }
            }
            if (chosen == nullptr && desc.vendorId != 0)
                for (const Candidate& c : usable)
                    if (c.props.vendorID == desc.vendorId && (desc.deviceId == 0 || c.props.deviceID == desc.deviceId)) chosen = &c;
            if (chosen == nullptr)
                if (const char* want = std::getenv("PROJV_VK_DEVICE")) {
                    char* end = nullptr;
                    const long index = std::strtol(want, &end, 10);
                    if (end != want && *end == '\0' && index >= 0 && size_t(index) < usable.size()) chosen = &usable[size_t(index)];
                    for (const Candidate& c : usable)
                        if (chosen == nullptr && std::strstr(c.props.deviceName, want) != nullptr) chosen = &c;
                    if (chosen == nullptr) core::warn("vulkan: PROJV_VK_DEVICE={} matches no device", want);
                }
            if (chosen == nullptr)
                for (const Candidate& c : usable)
                    if (chosen == nullptr && c.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) chosen = &c;
            if (chosen == nullptr) chosen = &usable.front();

            st.physical = chosen->device;
            // Sparse residency (D10), where the device and its queue have it: the voxel pool's banks bind their
            // pages as they fill. PROJV_VK_SPARSE=0 leaves it off, to run the pool's fallback (growth by copy).
            {
                VkPhysicalDeviceFeatures f;
                vkGetPhysicalDeviceFeatures(chosen->device, &f);
                uint32_t qn = 0;
                vkGetPhysicalDeviceQueueFamilyProperties(chosen->device, &qn, nullptr);
                std::vector<VkQueueFamilyProperties> families(qn);
                vkGetPhysicalDeviceQueueFamilyProperties(chosen->device, &qn, families.data());
                const char* env = std::getenv("PROJV_VK_SPARSE");
                st.caps.sparseTextures = f.sparseBinding && f.sparseResidencyImage2D &&
                                         (families[chosen->family].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) &&
                                         !(env != nullptr && std::strcmp(env, "0") == 0);
                st.caps.sparseAddressBytes = st.caps.sparseTextures ? chosen->props.limits.sparseAddressSpaceSize : 0;
            }
            st.properties = chosen->props;
            st.queueFamily = chosen->family;
            for (size_t i = 0; i < usable.size(); i++)
                core::info("vulkan: device {}: {}{}", i, usable[i].props.deviceName, &usable[i] == chosen ? " (chosen)" : "");
            return true;
        }

        bool createDevice() {
            State& st = state();
            const float priority = 1.0f;
            VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            queue.queueFamilyIndex = st.queueFamily;
            queue.queueCount = 1;
            queue.pQueuePriorities = &priority;

            std::vector<const char*> extensions;
            if (st.surface != VK_NULL_HANDLE) extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
            extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
            st.memoryBudget = hasDeviceExtension(st.physical, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
            if (st.memoryBudget) extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
            // Ray queries (docs/plans/ray-queries.md): on where the device has them, unless PROJV_RAY_QUERY=0 (the
            // software walk everywhere, as on a device without them). Off, nothing below changes: no buffer device
            // addresses, no extensions.
            VkPhysicalDeviceAccelerationStructureFeaturesKHR accelFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
            VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
            {
                const char* asked = std::getenv("PROJV_RAY_QUERY");
                const bool offered = hasDeviceExtension(st.physical, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                                     hasDeviceExtension(st.physical, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
                                     hasDeviceExtension(st.physical, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
                st.caps.rayQuery = offered && !(asked != nullptr && std::strcmp(asked, "0") == 0);
                if (asked != nullptr && std::strcmp(asked, "1") == 0 && !offered)
                    core::warn("vulkan: PROJV_RAY_QUERY=1, and {} has no ray queries: the scene is traced in software",
                               st.properties.deviceName);
                if (st.caps.rayQuery) {
                    extensions.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
                    extensions.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
                    extensions.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
                    accelFeatures.accelerationStructure = VK_TRUE;
                    rayQueryFeatures.rayQuery = VK_TRUE;
                    accelFeatures.pNext = &rayQueryFeatures;
                    VkPhysicalDeviceAccelerationStructurePropertiesKHR accelProps{
                        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
                    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &accelProps};
                    vkGetPhysicalDeviceProperties2(st.physical, &props);
                    st.scratchAlignment = std::max<VkDeviceSize>(accelProps.minAccelerationStructureScratchOffsetAlignment, 1);
                    core::info("vulkan: ray queries on");
                }
            }

            VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            f13.dynamicRendering = VK_TRUE;
            f13.synchronization2 = VK_TRUE;
            f13.shaderDemoteToHelperInvocation = VK_TRUE;   // `discard` in SPIR-V 1.6 (projv_glslc)
            if (st.caps.rayQuery) f13.pNext = &accelFeatures;
            VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
            f12.timelineSemaphore = VK_TRUE;
            f12.hostQueryReset = VK_TRUE;
            f12.bufferDeviceAddress = st.caps.rayQuery;
            VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
            features.features.sparseBinding = st.caps.sparseTextures;
            features.features.sparseResidencyImage2D = st.caps.sparseTextures;

            VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features};
            info.queueCreateInfoCount = 1;
            info.pQueueCreateInfos = &queue;
            info.enabledExtensionCount = uint32_t(extensions.size());
            info.ppEnabledExtensionNames = extensions.data();
            if (st.hooks.createDevice) {
                if (!check(st.hooks.createDevice(st.physical, info, st.device), "creating the Vulkan device through the hook")) return false;
            } else if (!check(vkCreateDevice(st.physical, &info, nullptr, &st.device), "vkCreateDevice")) {
                return false;
            }
            volkLoadDevice(st.device);
            vkGetDeviceQueue(st.device, st.queueFamily, 0, &st.queue);

            VmaVulkanFunctions functions{};
            functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
            functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
            VmaAllocatorCreateInfo allocator{};
            allocator.flags = (st.memoryBudget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0) |
                              (st.caps.rayQuery ? VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT : 0);
            allocator.physicalDevice = st.physical;
            allocator.device = st.device;
            allocator.instance = st.instance;
            allocator.vulkanApiVersion = VK_API_VERSION_1_3;
            allocator.pVulkanFunctions = &functions;
            return check(vmaCreateAllocator(&allocator, &st.allocator), "vmaCreateAllocator");
        }

        void destroySwapchainViews() {
            State& st = state();
            for (VkImageView v : st.swapchainViews) vkDestroyImageView(st.device, v, nullptr);
            for (VkSemaphore s : st.presented) vkDestroySemaphore(st.device, s, nullptr);
            st.swapchainViews.clear();
            st.presented.clear();
            st.swapchainImages.clear();
            st.swapchainLayouts.clear();
        }
    }

    // The swapchain at the window's size, made again when that or vsync changes. Waits for the device.
    bool createSwapchain() {
        State& st = state();
        if (st.surface == VK_NULL_HANDLE) return true;
        vkDeviceWaitIdle(st.device);

        VkSurfaceCapabilitiesKHR caps;
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(st.physical, st.surface, &caps);
        VkExtent2D extent = caps.currentExtent;
        if (extent.width == 0xffffffffu) {
            extent.width = std::clamp(uint32_t(std::max(st.windowSize.x, 1)), caps.minImageExtent.width, caps.maxImageExtent.width);
            extent.height = std::clamp(uint32_t(std::max(st.windowSize.y, 1)), caps.minImageExtent.height, caps.maxImageExtent.height);
        }
        if (extent.width == 0 || extent.height == 0) return false;   // minimised: try again later

        uint32_t n = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(st.physical, st.surface, &n, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(n);
        vkGetPhysicalDeviceSurfaceFormatsKHR(st.physical, st.surface, &n, formats.data());
        if (formats.empty()) {
            // Seen when the display connection is gone (a compositor that refused the device's buffers).
            core::error("vulkan: the window's surface lists no formats; the display connection may be lost");
            return false;
        }
        VkSurfaceFormatKHR format = formats.front();
        // Not an sRGB format: the renderers write display values, as they did into bgfx's back buffer.
        bool found = false;
        for (VkFormat want : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM})
            for (const VkSurfaceFormatKHR& f : formats)
                if (!found && f.format == want && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                    format = f;
                    found = true;
                }

        vkGetPhysicalDeviceSurfacePresentModesKHR(st.physical, st.surface, &n, nullptr);
        std::vector<VkPresentModeKHR> modes(n);
        vkGetPhysicalDeviceSurfacePresentModesKHR(st.physical, st.surface, &n, modes.data());
        auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
        if (!st.vsync) mode = has(VK_PRESENT_MODE_MAILBOX_KHR) ? VK_PRESENT_MODE_MAILBOX_KHR
                            : has(VK_PRESENT_MODE_IMMEDIATE_KHR) ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;

        uint32_t images = caps.minImageCount + 1;
        if (caps.maxImageCount > 0) images = std::min(images, caps.maxImageCount);

        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = st.surface;
        info.minImageCount = images;
        info.imageFormat = format.format;
        info.imageColorSpace = format.colorSpace;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = caps.currentTransform;
        info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                                  : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        info.presentMode = mode;
        info.clipped = VK_TRUE;
        info.oldSwapchain = st.swapchain;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        if (const VkResult r = vkCreateSwapchainKHR(st.device, &info, nullptr, &swapchain); r != VK_SUCCESS) {
            // Tried again each frame; said once until it works.
            if (!st.swapchainFailing) check(r, "vkCreateSwapchainKHR (tried again each frame; said once)");
            st.swapchainFailing = true;
            return false;
        }
        st.swapchainFailing = false;
        if (st.swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(st.device, st.swapchain, nullptr);
        destroySwapchainViews();
        st.swapchain = swapchain;
        st.swapchainFormat = format.format;
        st.swapchainExtent = extent;

        vkGetSwapchainImagesKHR(st.device, st.swapchain, &n, nullptr);
        st.swapchainImages.resize(n);
        vkGetSwapchainImagesKHR(st.device, st.swapchain, &n, st.swapchainImages.data());
        st.swapchainLayouts.assign(n, VK_IMAGE_LAYOUT_UNDEFINED);
        for (VkImage image : st.swapchainImages) {
            VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            v.image = image;
            v.viewType = VK_IMAGE_VIEW_TYPE_2D;
            v.format = st.swapchainFormat;
            v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView view = VK_NULL_HANDLE;
            vkCreateImageView(st.device, &v, nullptr, &view);
            st.swapchainViews.push_back(view);
            VkSemaphoreCreateInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VkSemaphore semaphore = VK_NULL_HANDLE;
            vkCreateSemaphore(st.device, &s, nullptr, &semaphore);
            st.presented.push_back(semaphore);
        }
        st.swapchainDirty = false;
        core::info("vulkan: swapchain {}x{}, {} images, {}", extent.width, extent.height, n,
                   mode == VK_PRESENT_MODE_FIFO_KHR ? "vsync" : mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "immediate");
        return true;
    }

    void setDeviceHooks(State::DeviceHooks hooks) { state().hooks = std::move(hooks); }
    void setWindowNeverWaits(bool neverWaits) { state().windowNeverWaits = neverWaits; }
    void setFramesInFlight(uint32_t frames) {
        State& st = state();
        if (!st.running) st.framesInFlight = std::clamp<uint32_t>(frames, 1, FRAMES);
    }

    VkFormat windowFormat() { return state().surface != VK_NULL_HANDLE ? state().swapchainFormat : VK_FORMAT_R8G8B8A8_UNORM; }
    uint32_t windowImageCount() { return std::max<uint32_t>(uint32_t(state().swapchainImages.size()), 2); }

    void createFrameResources();     // vk_frame.cpp
    void destroyFrameResources();
    void createResources();          // vk_resources.cpp
    void destroyResources();
}

namespace projv::gpu {
    using namespace vk;

    const Caps& caps() { return state().caps; }

    const FrameStats& frameStats() {
        State& st = state();
        FrameStats& out = st.stats;
        out.backBuffer = st.surface != VK_NULL_HANDLE ? core::ivec2(int(st.swapchainExtent.width), int(st.swapchainExtent.height))
                                                      : st.windowSize;
        if (st.allocator != nullptr) {
            VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
            vmaGetHeapBudgets(st.allocator, budgets);
            const VkPhysicalDeviceMemoryProperties* memory = nullptr;
            vmaGetMemoryProperties(st.allocator, &memory);
            int64_t used = 0, max = 0;
            for (uint32_t h = 0; h < memory->memoryHeapCount; h++) {
                if (!(memory->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
                used += int64_t(budgets[h].usage);
                max += int64_t(budgets[h].budget);
            }
            out.gpuMemoryUsed = used;
            out.gpuMemoryMax = max;
        }
        uint32_t textures = 0, targets = 0, programs = 0, uniforms = 0;
        int64_t textureMemory = 0, targetMemory = 0;
        for (const TextureVk& t : st.textures) {
            if (!t.alive) continue;
            textures++;
            (t.flags & RenderTarget ? targetMemory : textureMemory) += t.bytes;
        }
        for (const TargetVk& t : st.targets) targets += t.alive;
        for (const ProgramVk& p : st.programs) programs += p.alive;
        for (const UniformVk& u : st.uniforms) uniforms += u.alive;
        out.counts.textures = textures;
        out.counts.targets = targets;
        out.counts.programs = programs;
        out.counts.uniforms = uniforms;
        out.counts.textureMemory = textureMemory;
        out.counts.targetMemory = targetMemory;
        out.counts.gpuLatency = st.framesInFlight;
        return out;
    }

    void setProfiling(bool on) { state().profiling = on; }
    bool profiling() { return state().profiling; }

    bool initDevice(const DeviceDesc& desc) {
        State& st = state();
        if (st.running) return true;
        const double start = nowMs();
        if (!check(volkInitialize(), "loading the Vulkan loader (volkInitialize)")) return false;
        st.window = desc.window;
        st.windowSize = {std::max(desc.size.x, 1), std::max(desc.size.y, 1)};
        st.vsync = desc.vsync;
        if (!createInstance(st.window != nullptr)) return false;
        if (st.window != nullptr &&
            !check(glfwCreateWindowSurface(st.instance, st.window, nullptr, &st.surface), "glfwCreateWindowSurface"))
            return false;
        if (!pickDevice(desc) || !createDevice()) return false;

        st.timestampPeriod = st.properties.limits.timestampPeriod;
        st.caps.rendererName = std::string("Vulkan (") + st.properties.deviceName + ")";
        st.caps.shaderProfile = "spirv";
        st.caps.maxTextureSize = st.properties.limits.maxImageDimension2D;
        st.caps.maxTextureLayers = st.properties.limits.maxImageArrayLayers;
        st.caps.originBottomLeft = false;
        st.caps.textureCopy = true;
        st.caps.textureReadBack = true;

        createFrameResources();
        createResources();
        if (st.surface != VK_NULL_HANDLE && !createSwapchain()) return false;
        st.running = true;
        core::info("vulkan: {} ready in {:.0f} ms{}", st.properties.deviceName, nowMs() - start,
                   st.surface == VK_NULL_HANDLE ? " (headless)" : "");
        return true;
    }

    void shutdownDevice() {
        State& st = state();
        if (st.device != VK_NULL_HANDLE) vkDeviceWaitIdle(st.device);
        // D14: everything made, in reverse; then the device, the surface and the instance.
        if (st.device != VK_NULL_HANDLE) {
            destroyResources();
            destroyFrameResources();
            for (std::future<void>& w : st.screenshotWrites) w.wait();   // the last frames' screenshots
            st.screenshotWrites.clear();
            destroySwapchainViews();
            if (st.swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(st.device, st.swapchain, nullptr);
            if (st.allocator != nullptr) vmaDestroyAllocator(st.allocator);
            vkDestroyDevice(st.device, nullptr);
        }
        if (st.surface != VK_NULL_HANDLE) vkDestroySurfaceKHR(st.instance, st.surface, nullptr);
        if (st.messenger != VK_NULL_HANDLE) vkDestroyDebugUtilsMessengerEXT(st.instance, st.messenger, nullptr);
        if (st.instance != VK_NULL_HANDLE) vkDestroyInstance(st.instance, nullptr);
        st = State{};
    }

    void resetBackBuffer(core::ivec2 size, bool vsync) {
        State& st = state();
        const core::ivec2 clamped{std::max(size.x, 1), std::max(size.y, 1)};
        if (clamped == st.windowSize && vsync == st.vsync) return;
        st.windowSize = clamped;
        st.vsync = vsync;
        st.swapchainDirty = true;
    }
}
