#include "xr/xr.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>

#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <bgfx/bgfx.h>
#include <bgfx/platform.h>

#include "../graphics/bgfx/bgfx_backend.h"
#include <glm/gtc/quaternion.hpp>

#include "core/application.h"
#include "core/log.h"
#include "data_structures/constructedRenderer.h"
#include "data_structures/gpuData.h"
#include "data_structures/scene.h"
#include "graphics/camera.h"
#include "graphics/engine_shaders.h"
#include "graphics/gpu_interface.h"
#include "graphics/manage_resources.h"
#include "graphics/perform_renderer.h"
#include "graphics/render_instance.h"

namespace projv::xr {
    namespace {
        // One eye's image: the runtime's swapchain, the bgfx texture its renderer draws into, and the
        // Vulkan commands that copy one into the other.
        struct Eye {
            XrSwapchain swapchain = XR_NULL_HANDLE;
            int32_t width = 0, height = 0;
            std::vector<VkImage> images;
            bgfx::TextureHandle texture = BGFX_INVALID_HANDLE;        // the swapchain's size: what is copied to it
            bgfx::FrameBufferHandle framebuffer = BGFX_INVALID_HANDLE;
            bgfx::TextureHandle source = BGFX_INVALID_HANDLE;         // what the eye's renderer draws: the output
            bgfx::FrameBufferHandle sourceFramebuffer = BGFX_INVALID_HANDLE;   // pass unwarps and sharpens it
            int32_t sourceWidth = 0, sourceHeight = 0;
            VkCommandBuffer commands = VK_NULL_HANDLE;
            VkFence fence = VK_NULL_HANDLE;
        };

        // Everything OpenXR, and the Vulkan objects the runtime created for bgfx. Held by shared_ptr
        // in world.ctx() (RuntimeHolder) and in the systems, so nothing moves it.
        struct Runtime {
            Options options;
            XrInstance instance = XR_NULL_HANDLE;
            XrSystemId system = XR_NULL_SYSTEM_ID;
            PFN_xrCreateVulkanInstanceKHR createVulkanInstance = nullptr;
            PFN_xrCreateVulkanDeviceKHR createVulkanDevice = nullptr;
            PFN_xrGetVulkanGraphicsDevice2KHR getVulkanGraphicsDevice = nullptr;
            bool refreshRateExtension = false;   // XR_FB_display_refresh_rate enabled

            // As the bgfx hooks saw them created.
            VkInstance vkInstance = VK_NULL_HANDLE;
            VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
            VkDevice device = VK_NULL_HANDLE;
            uint32_t queueFamily = 0;
            VkQueue queue = VK_NULL_HANDLE;

            XrSession session = XR_NULL_HANDLE;
            XrSpace stage = XR_NULL_HANDLE;     // the play space: STAGE, or LOCAL dropped to the floor
            XrSpace view = XR_NULL_HANDLE;      // the head
            XrSessionState state = XR_SESSION_STATE_UNKNOWN;
            bool running = false;
            bool frameBegun = false;
            XrFrameState frameState{XR_TYPE_FRAME_STATE};
            std::array<XrView, 2> views{XrView{XR_TYPE_VIEW}, XrView{XR_TYPE_VIEW}};

            XrActionSet actionSet = XR_NULL_HANDLE;
            XrAction gripPose = XR_NULL_HANDLE, aimPose = XR_NULL_HANDLE, trigger = XR_NULL_HANDLE,
                     squeeze = XR_NULL_HANDLE, thumbstick = XR_NULL_HANDLE, thumbstickClick = XR_NULL_HANDLE,
                     primary = XR_NULL_HANDLE, secondary = XR_NULL_HANDLE, haptic = XR_NULL_HANDLE;
            std::array<XrPath, 2> handPath{};
            std::array<XrSpace, 2> gripSpace{}, aimSpace{};

            VkFormat format = VK_FORMAT_UNDEFINED;
            bool rawCopy = true;   // the eye texture and the swapchain hold the same bytes: copy, not blit
            std::array<Eye, 2> eyes;
            VkCommandPool commandPool = VK_NULL_HANDLE;

            // The output pass (xr_output.frag): each eye's image to its swapchain texture.
            bgfx::ProgramHandle outputProgram = BGFX_INVALID_HANDLE;
            bgfx::UniformHandle outputSampler = BGFX_INVALID_HANDLE;
            bgfx::UniformHandle outputParams = BGFX_INVALID_HANDLE;
            bgfx::UniformHandle outputFrustum = BGFX_INVALID_HANDLE;

            std::array<std::shared_ptr<ConstructedRenderer>, 2> renderers;
            EyeSetup setup;
            core::ivec2 windowSize{0, 0};

            // Debugging without looking through the headset (both environment variables):
            //   PROJV_XR_ALWAYS_RENDER=1  draw and submit even when the runtime says nobody is looking
            //   PROJV_XR_CAPTURE=<dir>     on SIGUSR1, write the next frame's eyes there (xr_left.ppm, xr_right.ppm);
            //                              PROJV_XR_CAPTURE_TEXTURES=<id,...> adds those renderer textures (RGBA16F)
            bool alwaysRender = false;
            // PROJV_XR_SIMULATE=1: no OpenXR at all. bgfx's Vulkan is created directly, two eyes the Quest 3's
            // size and shape are drawn every frame exactly as for a headset (the copy and the capture included)
            // and nothing is submitted: the headset's rendering, testable and timed with no headset. Not paced,
            // so a frame takes what it costs. PROJV_XR_SIMULATE_SWAY=1 turns the head slowly from side to side.
            bool simulated = false;
            bool sway = false;
            std::string captureDirectory;
            bool textureBgra = false;   // the eye textures' channel order

            Runtime() = default;
            Runtime(const Runtime&) = delete;
            Runtime& operator=(const Runtime&) = delete;
            ~Runtime();
            void destroySession();
        };

        std::atomic<bool> g_captureRequested{false};   // set by SIGUSR1: a signal handler can reach nothing else
#ifdef SIGUSR1
        void onCaptureSignal(int) { g_captureRequested = true; }
#endif

        // Writes an eye's bgfx texture (as copyEye left it: in the layout bgfx tracks) to a binary PPM.
        float halfToFloat(uint16_t h) {
            const uint32_t sign = uint32_t(h >> 15) << 31, exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ff;
            uint32_t bits;
            if (exponent == 0) bits = sign;   // zeros and denormals: near enough for a look
            else if (exponent == 31) bits = sign | 0x7f800000u | (mantissa << 13);
            else bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
            float f;
            std::memcpy(&f, &bits, 4);
            return f;
        }

        // Writes a texture to a binary PPM: 8-bit RGBA as it is, RGBA16F tone-mapped (x / (1 + x)).
        void captureImage(Runtime& rt, bgfx::TextureHandle texture, int32_t width, int32_t height, bool half, const std::string& path) {
            const auto image = VkImage(bgfx::getNativeTexture(texture));
            const auto layout = VkImageLayout(bgfx::getNativeTextureLayout(texture));
            if (image == VK_NULL_HANDLE || layout == VK_IMAGE_LAYOUT_UNDEFINED) return;
            struct { int32_t width, height; } eye{width, height};
            const VkDeviceSize size = VkDeviceSize(eye.width) * VkDeviceSize(eye.height) * (half ? 8 : 4);
            VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bufferInfo.size = size;
            bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VkBuffer buffer = VK_NULL_HANDLE;
            vkCreateBuffer(rt.device, &bufferInfo, nullptr, &buffer);
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(rt.device, buffer, &req);
            VkPhysicalDeviceMemoryProperties memory;
            vkGetPhysicalDeviceMemoryProperties(rt.physicalDevice, &memory);
            const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            uint32_t type = 0;
            for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
                if ((req.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) { type = i; break; }
            VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            allocInfo.allocationSize = req.size;
            allocInfo.memoryTypeIndex = type;
            VkDeviceMemory bufferMemory = VK_NULL_HANDLE;
            vkAllocateMemory(rt.device, &allocInfo, nullptr, &bufferMemory);
            vkBindBufferMemory(rt.device, buffer, bufferMemory, 0);

            VkCommandBufferAllocateInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cmdInfo.commandPool = rt.commandPool;
            cmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cmdInfo.commandBufferCount = 1;
            VkCommandBuffer cmd = VK_NULL_HANDLE;
            vkAllocateCommandBuffers(rt.device, &cmdInfo, &cmd);
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &begin);
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.oldLayout = layout;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {uint32_t(eye.width), uint32_t(eye.height), 1};
            vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
            std::swap(b.oldLayout, b.newLayout);
            b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &cmd;
            vkQueueSubmit(rt.queue, 1, &submit, VK_NULL_HANDLE);
            vkQueueWaitIdle(rt.queue);

            const uint8_t* pixels = nullptr;
            vkMapMemory(rt.device, bufferMemory, 0, size, 0, (void**)&pixels);
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fprintf(f, "P6\n%d %d\n255\n", eye.width, eye.height);
                std::vector<uint8_t> row(size_t(eye.width) * 3);
                for (int32_t y = 0; y < eye.height; ++y) {
                    if (half) {
                        const uint16_t* src = reinterpret_cast<const uint16_t*>(pixels) + size_t(y) * size_t(eye.width) * 4;
                        for (int32_t x = 0; x < eye.width; ++x)
                            for (int c = 0; c < 3; ++c) {
                                const float v = std::max(halfToFloat(src[4 * x + c]), 0.0f);
                                row[3 * x + c] = uint8_t(255.0f * std::pow(v / (1.0f + v), 1.0f / 2.2f));
                            }
                    } else {
                        const uint8_t* src = pixels + size_t(y) * size_t(eye.width) * 4;
                        for (int32_t x = 0; x < eye.width; ++x) {
                            row[3 * x + 0] = src[4 * x + (rt.textureBgra ? 2 : 0)];
                            row[3 * x + 1] = src[4 * x + 1];
                            row[3 * x + 2] = src[4 * x + (rt.textureBgra ? 0 : 2)];
                        }
                    }
                    std::fwrite(row.data(), 1, row.size(), f);
                }
                std::fclose(f);
                core::info("xr: wrote {}", path);
            }
            vkUnmapMemory(rt.device, bufferMemory);
            vkFreeCommandBuffers(rt.device, rt.commandPool, 1, &cmd);
            vkDestroyBuffer(rt.device, buffer, nullptr);
            vkFreeMemory(rt.device, bufferMemory, nullptr);
        }

        struct RuntimeHolder {
            std::shared_ptr<Runtime> runtime;
        };

        bool check(XrInstance instance, XrResult result, const char* what) {
            if (XR_SUCCEEDED(result)) return true;
            char name[XR_MAX_RESULT_STRING_SIZE] = "";
            if (instance != XR_NULL_HANDLE) xrResultToString(instance, result, name);
            core::error("xr: {} failed: {}", what, name[0] ? name : std::to_string(int(result)).c_str());
            return false;
        }

        template <typename Fn>
        Fn load(XrInstance instance, const char* name) {
            PFN_xrVoidFunction fn = nullptr;
            if (!check(instance, xrGetInstanceProcAddr(instance, name, &fn), name)) return nullptr;
            return reinterpret_cast<Fn>(fn);
        }

        XrPath toPath(XrInstance instance, const char* text) {
            XrPath path = XR_NULL_PATH;
            check(instance, xrStringToPath(instance, text, &path), text);
            return path;
        }

        core::vec3 toVec3(const XrVector3f& v) { return {v.x, v.y, v.z}; }
        core::quat toQuat(const XrQuaternionf& q) { return {q.w, q.x, q.y, q.z}; }

        void Runtime::destroySession() {
            // Called twice on the way out: by the "xr shutdown" system, then by ~Runtime once the platform
            // module has shut bgfx down and destroyed the device -- so wait on it only with work of ours left.
            bool vulkanLeft = commandPool != VK_NULL_HANDLE;
            for (const Eye& eye : eyes) vulkanLeft = vulkanLeft || eye.fence != VK_NULL_HANDLE;
            if (device != VK_NULL_HANDLE && vulkanLeft) vkDeviceWaitIdle(device);
            for (Eye& eye : eyes) {
                if (eye.fence) vkDestroyFence(device, eye.fence, nullptr);
                if (bgfx::isValid(eye.framebuffer)) bgfx::destroy(eye.framebuffer);
                if (bgfx::isValid(eye.texture)) bgfx::destroy(eye.texture);
                if (bgfx::isValid(eye.sourceFramebuffer)) bgfx::destroy(eye.sourceFramebuffer);
                if (bgfx::isValid(eye.source)) bgfx::destroy(eye.source);
                if (eye.swapchain) xrDestroySwapchain(eye.swapchain);
                eye = Eye{};
            }
            if (commandPool) vkDestroyCommandPool(device, commandPool, nullptr);
            commandPool = VK_NULL_HANDLE;
            for (int h = 0; h < 2; ++h) {
                if (gripSpace[h]) xrDestroySpace(gripSpace[h]);
                if (aimSpace[h]) xrDestroySpace(aimSpace[h]);
                gripSpace[h] = aimSpace[h] = XR_NULL_HANDLE;
            }
            if (actionSet) xrDestroyActionSet(actionSet);
            if (view) xrDestroySpace(view);
            if (stage) xrDestroySpace(stage);
            if (session) xrDestroySession(session);
            actionSet = XR_NULL_HANDLE;
            view = stage = XR_NULL_HANDLE;
            session = XR_NULL_HANDLE;
            running = frameBegun = false;
        }

        Runtime::~Runtime() {
            destroySession();
            // The VkInstance and VkDevice are bgfx's: it destroys them. The XrInstance is ours.
            if (instance) xrDestroyInstance(instance);
        }

        // --- The bgfx hooks: the runtime creates bgfx's VkInstance and VkDevice ----------------------

        int32_t createInstanceHook(void* userData, void* getInstanceProcAddr, const void* createInfo,
                                   const void* allocator, void* instanceOut) {
            Runtime& runtime = *static_cast<Runtime*>(userData);
            if (runtime.simulated) {
                auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(getInstanceProcAddr);
                auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
                VkInstance* out = static_cast<VkInstance*>(instanceOut);
                const VkResult result = create(static_cast<const VkInstanceCreateInfo*>(createInfo),
                                               static_cast<const VkAllocationCallbacks*>(allocator), out);
                if (result == VK_SUCCESS) runtime.vkInstance = *out;
                return result;
            }
            XrVulkanInstanceCreateInfoKHR info{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
            info.systemId = runtime.system;
            info.pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(getInstanceProcAddr);
            info.vulkanCreateInfo = static_cast<const VkInstanceCreateInfo*>(createInfo);
            info.vulkanAllocator = static_cast<const VkAllocationCallbacks*>(allocator);
            VkResult result = VK_ERROR_INITIALIZATION_FAILED;
            VkInstance* out = static_cast<VkInstance*>(instanceOut);
            if (!check(runtime.instance, runtime.createVulkanInstance(runtime.instance, &info, out, &result),
                       "xrCreateVulkanInstanceKHR"))
                return VK_ERROR_INITIALIZATION_FAILED;
            if (result == VK_SUCCESS) runtime.vkInstance = *out;
            return result;
        }

        int32_t createDeviceHook(void* userData, void* getInstanceProcAddr, void* physicalDevice, const void* createInfo,
                                 const void* allocator, void* deviceOut) {
            Runtime& runtime = *static_cast<Runtime*>(userData);
            if (runtime.simulated) {
                auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(getInstanceProcAddr);
                auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(runtime.vkInstance, "vkCreateDevice"));
                const auto* deviceInfo = static_cast<const VkDeviceCreateInfo*>(createInfo);
                VkDevice* out = static_cast<VkDevice*>(deviceOut);
                const VkResult result = create(static_cast<VkPhysicalDevice>(physicalDevice), deviceInfo,
                                               static_cast<const VkAllocationCallbacks*>(allocator), out);
                if (result == VK_SUCCESS) {
                    runtime.device = *out;
                    runtime.physicalDevice = static_cast<VkPhysicalDevice>(physicalDevice);
                    runtime.queueFamily = deviceInfo->pQueueCreateInfos[0].queueFamilyIndex;
                }
                return result;
            }
            // The runtime names the GPU; bgfx chose by the vendor and device ids prepareXr gave it.
            XrVulkanGraphicsDeviceGetInfoKHR get{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
            get.systemId = runtime.system;
            get.vulkanInstance = runtime.vkInstance;
            VkPhysicalDevice wanted = VK_NULL_HANDLE;
            if (!check(runtime.instance, runtime.getVulkanGraphicsDevice(runtime.instance, &get, &wanted),
                       "xrGetVulkanGraphicsDevice2KHR"))
                return VK_ERROR_INITIALIZATION_FAILED;
            if (wanted != static_cast<VkPhysicalDevice>(physicalDevice)) {
                core::error("xr: bgfx chose a different GPU from the one the headset is wired to");
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            const auto* deviceInfo = static_cast<const VkDeviceCreateInfo*>(createInfo);
            XrVulkanDeviceCreateInfoKHR info{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
            info.systemId = runtime.system;
            info.pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(getInstanceProcAddr);
            info.vulkanPhysicalDevice = wanted;
            info.vulkanCreateInfo = deviceInfo;
            info.vulkanAllocator = static_cast<const VkAllocationCallbacks*>(allocator);
            VkResult result = VK_ERROR_INITIALIZATION_FAILED;
            VkDevice* out = static_cast<VkDevice*>(deviceOut);
            if (!check(runtime.instance, runtime.createVulkanDevice(runtime.instance, &info, out, &result),
                       "xrCreateVulkanDeviceKHR"))
                return VK_ERROR_INITIALIZATION_FAILED;
            if (result == VK_SUCCESS) {
                runtime.device = *out;
                runtime.physicalDevice = wanted;
                runtime.queueFamily = deviceInfo->pQueueCreateInfos[0].queueFamilyIndex;
            }
            return result;
        }

        // The headset's GPU, found before bgfx starts: a throwaway VkInstance through the runtime.
        bool findHeadsetGpu(Runtime& runtime, uint16_t& vendorId, uint16_t& deviceId) {
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.apiVersion = VK_API_VERSION_1_1;
            VkInstanceCreateInfo vkInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            vkInfo.pApplicationInfo = &app;
            XrVulkanInstanceCreateInfoKHR info{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
            info.systemId = runtime.system;
            info.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
            info.vulkanCreateInfo = &vkInfo;
            VkInstance probe = VK_NULL_HANDLE;
            VkResult result = VK_ERROR_INITIALIZATION_FAILED;
            if (!check(runtime.instance, runtime.createVulkanInstance(runtime.instance, &info, &probe, &result),
                       "xrCreateVulkanInstanceKHR") || result != VK_SUCCESS) {
                core::error("xr: could not create a Vulkan instance through the runtime ({})", int(result));
                return false;
            }
            XrVulkanGraphicsDeviceGetInfoKHR get{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
            get.systemId = runtime.system;
            get.vulkanInstance = probe;
            VkPhysicalDevice gpu = VK_NULL_HANDLE;
            const bool found = check(runtime.instance, runtime.getVulkanGraphicsDevice(runtime.instance, &get, &gpu),
                                     "xrGetVulkanGraphicsDevice2KHR");
            if (found) {
                VkPhysicalDeviceProperties properties;
                vkGetPhysicalDeviceProperties(gpu, &properties);
                vendorId = uint16_t(properties.vendorID);
                deviceId = uint16_t(properties.deviceID);
                core::info("xr: the headset renders on {}", properties.deviceName);
            }
            vkDestroyInstance(probe, nullptr);
            return found;
        }

        // --- Session ----------------------------------------------------------------------------

        bool createActions(Runtime& rt) {
            XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
            std::strcpy(setInfo.actionSetName, "projv");
            std::strcpy(setInfo.localizedActionSetName, "ProjectV");
            if (!check(rt.instance, xrCreateActionSet(rt.instance, &setInfo, &rt.actionSet), "xrCreateActionSet")) return false;
            rt.handPath = {toPath(rt.instance, "/user/hand/left"), toPath(rt.instance, "/user/hand/right")};

            auto action = [&](XrAction& out, const char* name, const char* label, XrActionType type) {
                XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
                std::strcpy(info.actionName, name);
                std::strcpy(info.localizedActionName, label);
                info.actionType = type;
                info.countSubactionPaths = 2;
                info.subactionPaths = rt.handPath.data();
                return check(rt.instance, xrCreateAction(rt.actionSet, &info, &out), name);
            };
            bool ok = action(rt.gripPose, "grip_pose", "Grip pose", XR_ACTION_TYPE_POSE_INPUT) &&
                      action(rt.aimPose, "aim_pose", "Aim pose", XR_ACTION_TYPE_POSE_INPUT) &&
                      action(rt.trigger, "trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT) &&
                      action(rt.squeeze, "squeeze", "Grip", XR_ACTION_TYPE_FLOAT_INPUT) &&
                      action(rt.thumbstick, "thumbstick", "Thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT) &&
                      action(rt.thumbstickClick, "thumbstick_click", "Thumbstick click", XR_ACTION_TYPE_BOOLEAN_INPUT) &&
                      action(rt.primary, "primary", "A / X", XR_ACTION_TYPE_BOOLEAN_INPUT) &&
                      action(rt.secondary, "secondary", "B / Y", XR_ACTION_TYPE_BOOLEAN_INPUT) &&
                      action(rt.haptic, "haptic", "Haptics", XR_ACTION_TYPE_VIBRATION_OUTPUT);
            if (!ok) return false;

            auto suggest = [&](const char* profile, std::vector<std::pair<XrAction, const char*>> binds) {
                std::vector<XrActionSuggestedBinding> bindings;
                for (auto& [act, path] : binds) bindings.push_back({act, toPath(rt.instance, path)});
                XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
                suggested.interactionProfile = toPath(rt.instance, profile);
                suggested.countSuggestedBindings = uint32_t(bindings.size());
                suggested.suggestedBindings = bindings.data();
                return check(rt.instance, xrSuggestInteractionProfileBindings(rt.instance, &suggested), profile);
            };
            // Quest's Touch controllers (the runtime maps Quest 3's Touch Plus onto these).
            ok = suggest("/interaction_profiles/oculus/touch_controller", {
                {rt.gripPose, "/user/hand/left/input/grip/pose"},        {rt.gripPose, "/user/hand/right/input/grip/pose"},
                {rt.aimPose, "/user/hand/left/input/aim/pose"},          {rt.aimPose, "/user/hand/right/input/aim/pose"},
                {rt.trigger, "/user/hand/left/input/trigger/value"},     {rt.trigger, "/user/hand/right/input/trigger/value"},
                {rt.squeeze, "/user/hand/left/input/squeeze/value"},     {rt.squeeze, "/user/hand/right/input/squeeze/value"},
                {rt.thumbstick, "/user/hand/left/input/thumbstick"},     {rt.thumbstick, "/user/hand/right/input/thumbstick"},
                {rt.thumbstickClick, "/user/hand/left/input/thumbstick/click"},
                {rt.thumbstickClick, "/user/hand/right/input/thumbstick/click"},
                {rt.primary, "/user/hand/left/input/x/click"},           {rt.primary, "/user/hand/right/input/a/click"},
                {rt.secondary, "/user/hand/left/input/y/click"},         {rt.secondary, "/user/hand/right/input/b/click"},
                {rt.haptic, "/user/hand/left/output/haptic"},            {rt.haptic, "/user/hand/right/output/haptic"},
            });
            // The profile every runtime has, should the Touch one be refused.
            ok = suggest("/interaction_profiles/khr/simple_controller", {
                {rt.gripPose, "/user/hand/left/input/grip/pose"},        {rt.gripPose, "/user/hand/right/input/grip/pose"},
                {rt.aimPose, "/user/hand/left/input/aim/pose"},          {rt.aimPose, "/user/hand/right/input/aim/pose"},
                {rt.trigger, "/user/hand/left/input/select/click"},      {rt.trigger, "/user/hand/right/input/select/click"},
                {rt.primary, "/user/hand/left/input/menu/click"},        {rt.primary, "/user/hand/right/input/menu/click"},
                {rt.haptic, "/user/hand/left/output/haptic"},            {rt.haptic, "/user/hand/right/output/haptic"},
            }) || ok;
            if (!ok) return false;

            for (int h = 0; h < 2; ++h) {
                XrActionSpaceCreateInfo info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
                info.subactionPath = rt.handPath[h];
                info.poseInActionSpace.orientation.w = 1.0f;
                info.action = rt.gripPose;
                if (!check(rt.instance, xrCreateActionSpace(rt.session, &info, &rt.gripSpace[h]), "grip space")) return false;
                info.action = rt.aimPose;
                if (!check(rt.instance, xrCreateActionSpace(rt.session, &info, &rt.aimSpace[h]), "aim space")) return false;
            }
            XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
            attach.countActionSets = 1;
            attach.actionSets = &rt.actionSet;
            return check(rt.instance, xrAttachSessionActionSets(rt.session, &attach), "xrAttachSessionActionSets");
        }

        bool createSpaces(Runtime& rt) {
            uint32_t count = 0;
            xrEnumerateReferenceSpaces(rt.session, 0, &count, nullptr);
            std::vector<XrReferenceSpaceType> types(count);
            xrEnumerateReferenceSpaces(rt.session, count, &count, types.data());
            const bool hasStage = std::find(types.begin(), types.end(), XR_REFERENCE_SPACE_TYPE_STAGE) != types.end();

            // STAGE's origin is the floor at the play area's centre. Without one, LOCAL is where the
            // head started: drop it 1.6 m to put the floor about underfoot.
            XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
            info.poseInReferenceSpace.orientation.w = 1.0f;
            info.referenceSpaceType = hasStage ? XR_REFERENCE_SPACE_TYPE_STAGE : XR_REFERENCE_SPACE_TYPE_LOCAL;
            if (!hasStage) info.poseInReferenceSpace.position.y = -1.6f;
            if (!check(rt.instance, xrCreateReferenceSpace(rt.session, &info, &rt.stage), "play space")) return false;
            if (!hasStage) core::warn("xr: the runtime has no STAGE space; the floor is guessed 1.6 m below the head");

            info = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
            info.poseInReferenceSpace.orientation.w = 1.0f;
            info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
            return check(rt.instance, xrCreateReferenceSpace(rt.session, &info, &rt.view), "view space");
        }

        // The command pool the eyes' copies (and the capture) record into.
        bool createCopyPool(Runtime& rt) {
            VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            poolInfo.queueFamilyIndex = rt.queueFamily;
            if (vkCreateCommandPool(rt.device, &poolInfo, nullptr, &rt.commandPool) != VK_SUCCESS) {
                core::error("xr: vkCreateCommandPool failed");
                return false;
            }
            return true;
        }

        // An eye's bgfx texture (its renderer's output) at the eye's size, and its copy's command buffer.
        bool createEyeTarget(Runtime& rt, int e, bgfx::TextureFormat::Enum textureFormat) {
            Eye& eye = rt.eyes[e];
            eye.texture = bgfx::createTexture2D(uint16_t(eye.width), uint16_t(eye.height), false, 1, textureFormat,
                                                BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
            eye.framebuffer = bgfx::createFrameBuffer(1, &eye.texture, false);
            bgfx::setName(eye.texture, e == 0 ? "xr left eye" : "xr right eye");
            // Foveated, the renderer's image is smaller: its centre as dense as the swapchain's, its edges sparser.
            // Quest 3's tangents (about -1.25..1.0 across, 1.0..-1.2 down) set how much.
            const float k = std::max(rt.options.foveation, 0.0f);
            auto shrink = [k](float a, float b) {
                return k > 0.0f ? (std::atan(k * b) - std::atan(k * a)) / (k * (b - a)) : 1.0f;
            };
            eye.sourceWidth = std::max(16, int32_t(std::lround(float(eye.width) * shrink(-1.25f, 1.0f))));
            eye.sourceHeight = std::max(16, int32_t(std::lround(float(eye.height) * shrink(-1.2f, 1.0f))));
            eye.source = bgfx::createTexture2D(uint16_t(eye.sourceWidth), uint16_t(eye.sourceHeight), false, 1, textureFormat,
                                               BGFX_TEXTURE_RT | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
            eye.sourceFramebuffer = bgfx::createFrameBuffer(1, &eye.source, false);
            bgfx::setName(eye.source, e == 0 ? "xr left eye (renderer)" : "xr right eye (renderer)");
            VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            allocInfo.commandPool = rt.commandPool;
            allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocInfo.commandBufferCount = 1;
            VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            if (vkAllocateCommandBuffers(rt.device, &allocInfo, &eye.commands) != VK_SUCCESS ||
                vkCreateFence(rt.device, &fenceInfo, nullptr, &eye.fence) != VK_SUCCESS) {
                core::error("xr: could not create the eye copy's command buffer");
                return false;
            }
            return true;
        }

        // The simulated headset's eyes: Quest 3's recommended image (3096x3243) at the resolution scale.
        bool createSimulatedEyes(Runtime& rt) {
            if (!createCopyPool(rt)) return false;
            const float scale = std::clamp(rt.options.resolutionScale, 0.1f, 2.0f);
            for (int e = 0; e < 2; ++e) {
                rt.eyes[e].width = int32_t(std::lround(3096 * scale));
                rt.eyes[e].height = int32_t(std::lround(3243 * scale));
                if (!createEyeTarget(rt, e, bgfx::TextureFormat::RGBA8)) return false;
            }
            core::info("xr: simulated headset, each eye {}x{} ({} of Quest 3's 3096x3243)", rt.eyes[0].width,
                       rt.eyes[0].height, scale);
            if (rt.options.foveation > 0.0f)
                core::info("xr: foveated {}: each eye drawn at {}x{}", rt.options.foveation, rt.eyes[0].sourceWidth, rt.eyes[0].sourceHeight);
            return true;
        }

        bool createEyes(Runtime& rt) {
            uint32_t count = 0;
            xrEnumerateViewConfigurationViews(rt.instance, rt.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count, nullptr);
            std::vector<XrViewConfigurationView> configs(count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
            xrEnumerateViewConfigurationViews(rt.instance, rt.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count, &count,
                                              configs.data());
            if (count != 2) {
                core::error("xr: the headset has {} views, not two", count);
                return false;
            }

            // The renderers write display-ready (sRGB-encoded) bytes into RGBA8. An sRGB swapchain of the
            // same channel order takes those bytes as they are, and the runtime decodes them right.
            xrEnumerateSwapchainFormats(rt.session, 0, &count, nullptr);
            std::vector<int64_t> formats(count);
            xrEnumerateSwapchainFormats(rt.session, count, &count, formats.data());
            auto offered = [&](VkFormat f) { return std::find(formats.begin(), formats.end(), int64_t(f)) != formats.end(); };
            bgfx::TextureFormat::Enum textureFormat = bgfx::TextureFormat::RGBA8;
            if (offered(VK_FORMAT_R8G8B8A8_SRGB)) {
                rt.format = VK_FORMAT_R8G8B8A8_SRGB;
            } else if (offered(VK_FORMAT_B8G8R8A8_SRGB)) {
                rt.format = VK_FORMAT_B8G8R8A8_SRGB;
                textureFormat = bgfx::TextureFormat::BGRA8;
                rt.textureBgra = true;
            } else if (offered(VK_FORMAT_R8G8B8A8_UNORM)) {
                rt.format = VK_FORMAT_R8G8B8A8_UNORM;
                core::warn("xr: no sRGB swapchain; the headset may show the image too dark or too bright");
            } else {
                rt.format = formats.empty() ? VK_FORMAT_UNDEFINED : VkFormat(formats.front());
                rt.rawCopy = false;
                core::warn("xr: no 8-bit RGBA swapchain; blitting into format {}", int(rt.format));
            }

            if (!createCopyPool(rt)) return false;
            const float scale = std::clamp(rt.options.resolutionScale, 0.1f, 2.0f);
            for (int e = 0; e < 2; ++e) {
                Eye& eye = rt.eyes[e];
                eye.width = std::clamp(int32_t(std::lround(configs[e].recommendedImageRectWidth * scale)), 16,
                                       int32_t(configs[e].maxImageRectWidth));
                eye.height = std::clamp(int32_t(std::lround(configs[e].recommendedImageRectHeight * scale)), 16,
                                        int32_t(configs[e].maxImageRectHeight));
                XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
                info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
                info.format = rt.format;
                info.sampleCount = 1;
                info.width = uint32_t(eye.width);
                info.height = uint32_t(eye.height);
                info.faceCount = 1;
                info.arraySize = 1;
                info.mipCount = 1;
                if (!check(rt.instance, xrCreateSwapchain(rt.session, &info, &eye.swapchain), "xrCreateSwapchain")) return false;
                xrEnumerateSwapchainImages(eye.swapchain, 0, &count, nullptr);
                std::vector<XrSwapchainImageVulkan2KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
                xrEnumerateSwapchainImages(eye.swapchain, count, &count,
                                           reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
                for (auto& image : images) eye.images.push_back(image.image);
                if (!createEyeTarget(rt, e, textureFormat)) return false;
            }
            core::info("xr: each eye {}x{} ({} of the runtime's {}x{})", rt.eyes[0].width, rt.eyes[0].height, scale,
                       configs[0].recommendedImageRectWidth, configs[0].recommendedImageRectHeight);
            if (rt.options.foveation > 0.0f)
                core::info("xr: foveated {}: each eye drawn at {}x{}", rt.options.foveation, rt.eyes[0].sourceWidth, rt.eyes[0].sourceHeight);
            return true;
        }

        // The refresh rate Options asked for, or the nearest the display offers.
        void requestRefreshRate(Runtime& rt) {
            auto enumerate = load<PFN_xrEnumerateDisplayRefreshRatesFB>(rt.instance, "xrEnumerateDisplayRefreshRatesFB");
            auto request = load<PFN_xrRequestDisplayRefreshRateFB>(rt.instance, "xrRequestDisplayRefreshRateFB");
            if (!enumerate || !request) return;
            uint32_t count = 0;
            enumerate(rt.session, 0, &count, nullptr);
            std::vector<float> rates(count);
            enumerate(rt.session, count, &count, rates.data());
            if (rates.empty()) return;
            const float wanted = rt.options.displayRefreshRate;
            const float nearest = *std::min_element(rates.begin(), rates.end(), [wanted](float a, float b) {
                return std::abs(a - wanted) < std::abs(b - wanted);
            });
            if (check(rt.instance, request(rt.session, nearest), "xrRequestDisplayRefreshRateFB"))
                core::info("xr: display at {} Hz ({} ms a frame, both eyes)", nearest, 1000.0f / nearest);
        }

        // --- Each frame -------------------------------------------------------------------------

        void pollEvents(Runtime& rt, Application& app) {
            XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
            while (xrPollEvent(rt.instance, &event) == XR_SUCCESS) {
                if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                    core::warn("xr: the runtime is going away; closing");
                    app.closeRequested = true;
                } else if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                    rt.state = reinterpret_cast<XrEventDataSessionStateChanged&>(event).state;
                    if (rt.state == XR_SESSION_STATE_READY) {
                        XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                        begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                        rt.running = check(rt.instance, xrBeginSession(rt.session, &begin), "xrBeginSession");
                        if (rt.running) core::info("xr: session running");
                    } else if (rt.state == XR_SESSION_STATE_STOPPING) {
                        check(rt.instance, xrEndSession(rt.session), "xrEndSession");
                        rt.running = false;
                        core::info("xr: session stopped");
                    } else if (rt.state == XR_SESSION_STATE_EXITING || rt.state == XR_SESSION_STATE_LOSS_PENDING) {
                        app.closeRequested = true;
                    }
                }
                event = {XR_TYPE_EVENT_DATA_BUFFER};
            }
        }

        bool locate(Runtime& rt, XrSpace space, XrSpaceLocation& location) {
            location = {XR_TYPE_SPACE_LOCATION};
            const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
            return XR_SUCCEEDED(xrLocateSpace(space, rt.stage, rt.frameState.predictedDisplayTime, &location)) &&
                   (location.locationFlags & valid) == valid;
        }

        float floatState(Runtime& rt, XrAction action, XrPath hand) {
            XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
            info.action = action;
            info.subactionPath = hand;
            XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
            return XR_SUCCEEDED(xrGetActionStateFloat(rt.session, &info, &state)) && state.isActive ? state.currentState : 0.0f;
        }

        bool boolState(Runtime& rt, XrAction action, XrPath hand) {
            XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
            info.action = action;
            info.subactionPath = hand;
            XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
            return XR_SUCCEEDED(xrGetActionStateBoolean(rt.session, &info, &state)) && state.isActive && state.currentState;
        }

        core::vec2 vec2State(Runtime& rt, XrAction action, XrPath hand) {
            XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
            info.action = action;
            info.subactionPath = hand;
            XrActionStateVector2f state{XR_TYPE_ACTION_STATE_VECTOR2F};
            if (XR_FAILED(xrGetActionStateVector2f(rt.session, &info, &state)) || !state.isActive) return core::vec2(0.0f);
            return {state.currentState.x, state.currentState.y};
        }

        // Play space -> world: rotate by the rig's yaw, scale, then move to its position.
        void toWorld(const Rig& rig, const XrPosef& pose, core::vec3& position, core::quat& orientation) {
            const core::quat yaw = glm::angleAxis(rig.yaw, core::vec3(0.0f, 1.0f, 0.0f));
            position = rig.position + yaw * (toVec3(pose.position) * rig.worldUnitsPerMetre);
            orientation = yaw * toQuat(pose.orientation);
        }

        // Each eye's CameraView from rt.views, in the world through the rig.
        void placeEyes(Runtime& rt, Headset& headset) {
            for (int e = 0; e < 2; ++e) {
                const XrView& v = rt.views[e];
                core::vec3 position;
                core::quat orientation;
                toWorld(headset.rig, v.pose, position, orientation);
                CameraView& eye = headset.eyes[e];
                eye.position = position;
                eye.forward = orientation * core::vec3(0.0f, 0.0f, -1.0f);
                eye.up = orientation * core::vec3(0.0f, 1.0f, 0.0f);
                eye.frustum = core::vec4(std::tan(v.fov.angleLeft), std::tan(v.fov.angleRight),
                                         std::tan(v.fov.angleUp), std::tan(v.fov.angleDown));
                eye.verticalFovDegrees = glm::degrees(v.fov.angleUp - v.fov.angleDown);
                eye.orthographicHeight = 0.0f;
                eye.nearPlane = rt.options.nearPlane;
                eye.farPlane = rt.options.farPlane;
                eye.jitter = core::vec2(0.0f);
                eye.foveation = std::max(rt.options.foveation, 0.0f);
            }
        }

        // The simulated headset's frame (PROJV_XR_SIMULATE): a standing head at the play space's centre looking
        // along -z (turning slowly with sway), the eyes 64 mm apart, each with Quest 3's off-centre field of view
        // (wider toward the temple). No controllers.
        void beginSimulatedFrame(Runtime& rt, Headset& headset) {
            headset.sessionRunning = true;
            headset.focused = false;
            headset.tracked = true;
            rt.frameBegun = true;
            rt.frameState.shouldRender = XR_TRUE;
            static const auto start = std::chrono::steady_clock::now();
            const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
            // PROJV_XR_SIMULATE_LOOK=<yaw>,<pitch>: where the head looks, in degrees (yaw to the left, pitch up).
            static const core::vec2 look = [] {
                core::vec2 v(0.0f);
                if (const char* s = std::getenv("PROJV_XR_SIMULATE_LOOK")) std::sscanf(s, "%f,%f", &v.x, &v.y);
                return glm::radians(v);
            }();
            const float yaw = look.x + (rt.sway ? 0.35f * std::sin(t * 0.6f) : 0.0f);
            const core::quat q = glm::angleAxis(yaw, core::vec3(0.0f, 1.0f, 0.0f)) * glm::angleAxis(look.y, core::vec3(1.0f, 0.0f, 0.0f));
            const XrQuaternionf turn{q.x, q.y, q.z, q.w};
            for (int e = 0; e < 2; ++e) {
                const float side = e == 0 ? -0.032f : 0.032f;
                const core::vec3 offset = q * core::vec3(side, 0.0f, 0.0f);
                rt.views[e].pose = {turn, {offset.x, 1.6f + offset.y, offset.z}};
                rt.views[e].fov = e == 0 ? XrFovf{-0.9599f, 0.7854f, 0.8727f, -0.9599f}
                                         : XrFovf{-0.7854f, 0.9599f, 0.8727f, -0.9599f};
            }
            placeEyes(rt, headset);
            const XrPosef head{turn, {0.0f, 1.6f, 0.0f}};
            toWorld(headset.rig, head, headset.headPosition, headset.headOrientation);
            for (Hand& hand : headset.hands) hand = Hand{};
        }

        // "xr frame", PreUpdate: wait for the runtime's next frame and fill Headset for it.
        void beginFrame(Runtime& rt, Application& app) {
            Headset& headset = app.world.ctx().get<Headset>();
            if (rt.simulated) {
                beginSimulatedFrame(rt, headset);
                return;
            }
            pollEvents(rt, app);
            headset.sessionRunning = rt.running;
            headset.focused = rt.state == XR_SESSION_STATE_FOCUSED;
            if (!rt.running) return;

            XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
            rt.frameState = {XR_TYPE_FRAME_STATE};
            if (!check(rt.instance, xrWaitFrame(rt.session, &wait, &rt.frameState), "xrWaitFrame")) return;
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            if (!check(rt.instance, xrBeginFrame(rt.session, &begin), "xrBeginFrame")) return;
            rt.frameBegun = true;
            headset.displaySeconds = double(rt.frameState.predictedDisplayTime) * 1e-9;

            XrViewLocateInfo viewInfo{XR_TYPE_VIEW_LOCATE_INFO};
            viewInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            viewInfo.displayTime = rt.frameState.predictedDisplayTime;
            viewInfo.space = rt.stage;
            XrViewState viewState{XR_TYPE_VIEW_STATE};
            uint32_t count = 0;
            rt.views = {XrView{XR_TYPE_VIEW}, XrView{XR_TYPE_VIEW}};
            const XrViewStateFlags valid = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
            headset.tracked = XR_SUCCEEDED(xrLocateViews(rt.session, &viewInfo, &viewState, 2, &count, rt.views.data())) &&
                              count == 2 && (viewState.viewStateFlags & valid) == valid;
            if (!headset.tracked && rt.alwaysRender) {
                // Debugging with the headset off a head: a standing head at the play space's centre, looking
                // along -z, the eyes 64 mm apart, the field of view the runtime gave (or 45 degrees each way).
                for (int e = 0; e < 2; ++e) {
                    XrView& v = rt.views[e];
                    v.pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {e == 0 ? -0.032f : 0.032f, 1.6f, 0.0f}};
                    if (v.fov.angleRight - v.fov.angleLeft < 0.1f) v.fov = {-0.785f, 0.785f, 0.785f, -0.785f};
                }
                headset.tracked = true;
            }
            if (headset.tracked) {
                placeEyes(rt, headset);
                XrSpaceLocation head;
                if (locate(rt, rt.view, head)) toWorld(headset.rig, head.pose, headset.headPosition, headset.headOrientation);
            }

            if (headset.focused) {
                XrActiveActionSet active{rt.actionSet, XR_NULL_PATH};
                XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
                sync.countActiveActionSets = 1;
                sync.activeActionSets = &active;
                xrSyncActions(rt.session, &sync);
            }
            for (int h = 0; h < 2; ++h) {
                Hand& hand = headset.hands[h];
                XrSpaceLocation grip, aim;
                hand.tracked = locate(rt, rt.gripSpace[h], grip) && locate(rt, rt.aimSpace[h], aim);
                if (hand.tracked) {
                    toWorld(headset.rig, grip.pose, hand.gripPosition, hand.gripOrientation);
                    toWorld(headset.rig, aim.pose, hand.aimPosition, hand.aimOrientation);
                }
                const XrPath path = rt.handPath[h];
                const bool input = headset.focused;
                hand.trigger = input ? floatState(rt, rt.trigger, path) : 0.0f;
                hand.squeeze = input ? floatState(rt, rt.squeeze, path) : 0.0f;
                hand.thumbstick = input ? vec2State(rt, rt.thumbstick, path) : core::vec2(0.0f);
                hand.thumbstickClick = input && boolState(rt, rt.thumbstickClick, path);
                hand.primaryButton = input && boolState(rt, rt.primary, path);
                hand.secondaryButton = input && boolState(rt, rt.secondary, path);
            }
        }

        // Copies an eye's bgfx texture into its swapchain image, on bgfx's queue after bgfx's frame.
        // Returns false (nothing acquired) when the texture is not on the GPU yet.
        bool copyEye(Runtime& rt, int e) {
            Eye& eye = rt.eyes[e];
            const auto source = VkImage(bgfx::getNativeTexture(eye.texture));
            const auto sourceLayout = VkImageLayout(bgfx::getNativeTextureLayout(eye.texture));
            if (source == VK_NULL_HANDLE || sourceLayout == VK_IMAGE_LAYOUT_UNDEFINED) return false;
            if (rt.simulated) return true;   // no swapchain: nothing to copy into

            uint32_t index = 0;
            XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            if (!check(rt.instance, xrAcquireSwapchainImage(eye.swapchain, &acquire, &index), "xrAcquireSwapchainImage"))
                return false;
            XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wait.timeout = XR_INFINITE_DURATION;
            check(rt.instance, xrWaitSwapchainImage(eye.swapchain, &wait), "xrWaitSwapchainImage");
            const VkImage target = eye.images[index];

            vkWaitForFences(rt.device, 1, &eye.fence, VK_TRUE, UINT64_MAX);
            vkResetFences(rt.device, 1, &eye.fence);
            vkResetCommandBuffer(eye.commands, 0);
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(eye.commands, &begin);

            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            auto barrier = [&](VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess,
                               VkAccessFlags dstAccess) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.srcAccessMask = srcAccess;
                b.dstAccessMask = dstAccess;
                b.oldLayout = from;
                b.newLayout = to;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = image;
                b.subresourceRange = range;
                return b;
            };
            // Before: whatever bgfx last did to its texture (it is on this queue, earlier), and the
            // swapchain image's old contents are not needed.
            VkImageMemoryBarrier before[2] = {
                barrier(source, sourceLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
                        VK_ACCESS_TRANSFER_READ_BIT),
                barrier(target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                        VK_ACCESS_TRANSFER_WRITE_BIT),
            };
            vkCmdPipelineBarrier(eye.commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 2, before);
            if (rt.rawCopy) {
                VkImageCopy region{};
                region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.dstSubresource = region.srcSubresource;
                region.extent = {uint32_t(eye.width), uint32_t(eye.height), 1};
                vkCmdCopyImage(eye.commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            } else {
                VkImageBlit region{};
                region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.dstSubresource = region.srcSubresource;
                region.srcOffsets[1] = {eye.width, eye.height, 1};
                region.dstOffsets[1] = {eye.width, eye.height, 1};
                vkCmdBlitImage(eye.commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
            }
            // After: bgfx's texture back in the layout bgfx tracks it in; the swapchain image where
            // OpenXR wants it on release.
            VkImageMemoryBarrier after[2] = {
                barrier(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sourceLayout, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
                barrier(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT),
            };
            vkCmdPipelineBarrier(eye.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                                 nullptr, 0, nullptr, 2, after);
            vkEndCommandBuffer(eye.commands);

            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &eye.commands;
            vkQueueSubmit(rt.queue, 1, &submit, eye.fence);

            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            check(rt.instance, xrReleaseSwapchainImage(eye.swapchain, &release), "xrReleaseSwapchainImage");
            return true;
        }

        // The view the output pass draws in: after every renderer pass (they are views 0..62 from their first, film's
        // ~40), before the window's copy (FRAME_COPY_VIEW, 63).
        constexpr bgfx::ViewId OUTPUT_VIEW = 62;

        // An eye's renderer image to its swapchain-sized texture: unwarped (F1) and sharpened (xr_output.frag).
        void submitOutput(Runtime& rt, int e, const CameraView& view, graphics::RenderInstance& renderInstance) {
            const Eye& eye = rt.eyes[e];
            bgfx::setViewName(OUTPUT_VIEW, "xr output");
            bgfx::setViewFrameBuffer(OUTPUT_VIEW, eye.framebuffer);
            bgfx::setViewRect(OUTPUT_VIEW, 0, 0, uint16_t(eye.width), uint16_t(eye.height));
            bgfx::setViewClear(OUTPUT_VIEW, BGFX_CLEAR_NONE);
            bgfx::setViewTransform(OUTPUT_VIEW, nullptr, nullptr);
            const float params[4] = {std::clamp(rt.options.sharpen, 0.0f, 1.0f), view.foveation, 1.0f / float(eye.sourceWidth),
                                     1.0f / float(eye.sourceHeight)};
            const float frustum[4] = {view.frustum.x, view.frustum.y, view.frustum.z, view.frustum.w};
            bgfx::setUniform(rt.outputParams, params);
            bgfx::setUniform(rt.outputFrustum, frustum);
            bgfx::setTexture(0, rt.outputSampler, eye.source);
            gpu::bgfxb::setFullscreenQuad();
            bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A);
            bgfx::submit(OUTPUT_VIEW, rt.outputProgram);
        }

        // "xr render", Render: each eye in its own bgfx frame, copied into the headset; the window
        // mirrors the left eye. Then the frame goes to the runtime.
        void renderFrame(Runtime& rt, Application& app, graphics::RenderInstance& renderInstance) {
            if (renderInstance.pollEventsInRender) {
                glfwPollEvents();
                renderInstance.shouldClose = glfwWindowShouldClose(renderInstance.window) != 0;
            }
            core::ivec2 window;
            glfwGetWindowSize(renderInstance.window, &window.x, &window.y);
            if (window != rt.windowSize && window.x > 0 && window.y > 0) {
                gpu::resetBackBuffer(window, renderInstance.vsync);
                rt.windowSize = window;
            }

            if (!rt.frameBegun) {
                // No session (the headset is off, or the runtime shows something else): keep the window
                // and its UI going, without spinning.
                graphics::endFrame(renderInstance, window);
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                return;
            }
            rt.frameBegun = false;

            Headset& headset = app.world.ctx().get<Headset>();
            auto& context = app.world.ctx();
            GPUData* gpuData = context.find<GPUData>();
            bool submitted = false;
            if ((rt.frameState.shouldRender || rt.alwaysRender) && headset.tracked && gpuData) {
                const bool capture = !rt.captureDirectory.empty() && g_captureRequested.exchange(false);
                // The scene gpu module flushes, before this system (and must not be bypassed while it
                // replaces the data).
                if (!app.hasModule("scene gpu"))
                    if (Scene* scene = context.find<Scene>()) graphics::flushSceneUpdates(*scene, *gpuData);
                submitted = true;
                for (int i = 0; i < 2; ++i) {
                    const int e = i;
                    const std::shared_ptr<ConstructedRenderer>& renderer = rt.renderers[e];
                    const Eye& eye = rt.eyes[e];
                    if (rt.setup) rt.setup(app, e, renderer);
                    graphics::setCamera(*renderer, headset.eyes[e]);
                    graphics::updateUniforms(renderer->resources.uniformHandles, renderer->resources.uniformValues);
                    const core::ivec2 targets = graphics::renderTargetSize(core::ivec2(eye.sourceWidth, eye.sourceHeight), renderer->renderScale);
                    graphics::resizeRenderTargets(renderer->resources.textures, renderer->resources.framebuffers, targets.x, targets.y);
                    // The window is touched in the last eye's frame only -- the left eye mirrored, and the overlays --
                    // so it is presented once a headset frame, not twice.
                    const bool last = i == 1;
                    renderInstance.setFrameOutput(gpu::bgfxb::fromBgfx(eye.sourceFramebuffer),
                                                  last ? gpu::bgfxb::fromBgfx(rt.eyes[0].texture) : gpu::Texture{});
                    graphics::performRenderPasses(true, renderer, renderInstance, eye.sourceWidth, eye.sourceHeight, core::mat4(1.0f),
                                                  core::mat4(1.0f), gpuData);
                    submitOutput(rt, e, headset.eyes[e], renderInstance);
                    if (last) graphics::endFrame(renderInstance, window);   // bgfx::frame: this eye, on this thread
                    else gpu::frame();
                    renderInstance.clearFrameOutput();
                    submitted = copyEye(rt, e) && submitted;
                    if (capture) {
                        captureImage(rt, eye.texture, eye.width, eye.height, false,
                                     rt.captureDirectory + (e == 0 ? "/xr_left.ppm" : "/xr_right.ppm"));
                        // PROJV_XR_CAPTURE_TEXTURES=108,83: those renderer textures too (RGBA16F), xr_eye<e>_tex<id>.ppm.
                        if (const char* ids = std::getenv("PROJV_XR_CAPTURE_TEXTURES")) {
                            for (const char* p = ids; *p;) {
                                const uint32_t id = uint32_t(std::strtoul(p, const_cast<char**>(&p), 10));
                                if (*p == ',') ++p;
                                auto& textures = renderer->resources.textures;
                                if (!textures.textureHandles.count(id)) continue;
                                const core::ivec2 res = textures.textureResolutions.at(id);
                                captureImage(rt, gpu::bgfxb::toBgfx(textures.textureHandles.at(id)), res.x, res.y, true,
                                             rt.captureDirectory + "/xr_eye" + std::to_string(e) + "_tex" + std::to_string(id) + ".ppm");
                            }
                        }
                    }
                }
            } else {
                graphics::endFrame(renderInstance, window);
            }

            if (rt.simulated) return;   // nothing to submit to
            std::array<XrCompositionLayerProjectionView, 2> views{};
            XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer)};
            XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
            end.displayTime = rt.frameState.predictedDisplayTime;
            end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            if (submitted) {
                for (int e = 0; e < 2; ++e) {
                    views[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
                    views[e].pose = rt.views[e].pose;
                    views[e].fov = rt.views[e].fov;
                    views[e].subImage.swapchain = rt.eyes[e].swapchain;
                    views[e].subImage.imageRect = {{0, 0}, {rt.eyes[e].width, rt.eyes[e].height}};
                }
                layer.space = rt.stage;
                layer.viewCount = 2;
                layer.views = views.data();
                end.layerCount = 1;
                end.layers = layers;
            }
            check(rt.instance, xrEndFrame(rt.session, &end), "xrEndFrame");
        }
    }

    bool prepareXr(Application& app, graphics::RenderInstance& renderInstance, const Options& options) {
        auto runtime = std::make_shared<Runtime>();
        Runtime& rt = *runtime;
        rt.options = options;

        if (const char* v = std::getenv("PROJV_XR_SIMULATE"); v && v[0] == '1') {
            // No OpenXR: the hooks create bgfx's Vulkan directly, bgfx picks the GPU, and installXr draws two
            // Quest 3 eyes every frame for nobody.
            rt.simulated = true;
            if (const char* w = std::getenv("PROJV_XR_SIMULATE_SWAY")) rt.sway = w[0] == '1';
            core::info("xr: simulating a headset (PROJV_XR_SIMULATE)");
            bgfx::renderFrame();
            bgfx::VulkanHooks hooks{};
            hooks.userData = runtime.get();
            hooks.createInstance = createInstanceHook;
            hooks.createDevice = createDeviceHook;
            bgfx::setVulkanHooks(&hooks);
            bgfx::setWindowNeverWaits(true);   // the window mirrors the headset: it never holds a frame to the monitor
            app.world.ctx().insert_or_assign(RuntimeHolder{runtime});
            return true;
        }

        uint32_t count = 0;
        if (XR_FAILED(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr))) {
            core::error("xr: no OpenXR runtime (is WiVRn, Monado or SteamVR installed and active?)");
            return false;
        }
        std::vector<XrExtensionProperties> extensions(count, {XR_TYPE_EXTENSION_PROPERTIES});
        xrEnumerateInstanceExtensionProperties(nullptr, count, &count, extensions.data());
        const bool vulkan2 = std::any_of(extensions.begin(), extensions.end(), [](const XrExtensionProperties& e) {
            return std::strcmp(e.extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) == 0;
        });
        if (!vulkan2) {
            core::error("xr: the OpenXR runtime has no {}", XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
            return false;
        }

        // The refresh rate, when the program asks for one and the runtime can change it.
        rt.refreshRateExtension = options.displayRefreshRate > 0.0f &&
            std::any_of(extensions.begin(), extensions.end(), [](const XrExtensionProperties& e) {
                return std::strcmp(e.extensionName, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME) == 0;
            });
        if (options.displayRefreshRate > 0.0f && !rt.refreshRateExtension)
            core::warn("xr: the runtime cannot change the refresh rate; the headset keeps its own");
        std::vector<const char*> enabled = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
        if (rt.refreshRateExtension) enabled.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
        XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strncpy(info.applicationInfo.applicationName, options.applicationName.c_str(), XR_MAX_APPLICATION_NAME_SIZE - 1);
        std::strncpy(info.applicationInfo.engineName, "ProjectV", XR_MAX_ENGINE_NAME_SIZE - 1);
        info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        info.enabledExtensionCount = uint32_t(enabled.size());
        info.enabledExtensionNames = enabled.data();
        if (!check(XR_NULL_HANDLE, xrCreateInstance(&info, &rt.instance), "xrCreateInstance")) return false;

        XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
        xrGetInstanceProperties(rt.instance, &properties);
        XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
        systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        const XrResult system = xrGetSystem(rt.instance, &systemInfo, &rt.system);
        if (system == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
            core::error("xr: {} sees no headset: connect it first", properties.runtimeName);
            return false;
        }
        if (!check(rt.instance, system, "xrGetSystem")) return false;
        XrSystemProperties systemProperties{XR_TYPE_SYSTEM_PROPERTIES};
        xrGetSystemProperties(rt.instance, rt.system, &systemProperties);
        core::info("xr: {} through {}", systemProperties.systemName, properties.runtimeName);

        auto requirements = load<PFN_xrGetVulkanGraphicsRequirements2KHR>(rt.instance, "xrGetVulkanGraphicsRequirements2KHR");
        rt.createVulkanInstance = load<PFN_xrCreateVulkanInstanceKHR>(rt.instance, "xrCreateVulkanInstanceKHR");
        rt.createVulkanDevice = load<PFN_xrCreateVulkanDeviceKHR>(rt.instance, "xrCreateVulkanDeviceKHR");
        rt.getVulkanGraphicsDevice = load<PFN_xrGetVulkanGraphicsDevice2KHR>(rt.instance, "xrGetVulkanGraphicsDevice2KHR");
        if (!requirements || !rt.createVulkanInstance || !rt.createVulkanDevice || !rt.getVulkanGraphicsDevice) return false;
        XrGraphicsRequirementsVulkan2KHR required{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
        if (!check(rt.instance, requirements(rt.instance, rt.system, &required), "xrGetVulkanGraphicsRequirements2KHR"))
            return false;

        uint16_t vendorId = BGFX_PCI_ID_NONE, deviceId = 0;
        if (!findHeadsetGpu(rt, vendorId, deviceId)) return false;

        // bgfx renders on this thread from here on (renderFrame before init), so the runtime and bgfx
        // never use the queue at once; and the runtime creates its instance and device.
        bgfx::renderFrame();
        bgfx::VulkanHooks hooks{};
        hooks.userData = runtime.get();
        hooks.createInstance = createInstanceHook;
        hooks.createDevice = createDeviceHook;
        bgfx::setVulkanHooks(&hooks);
        bgfx::setWindowNeverWaits(true);   // the window mirrors the headset: it never holds a frame to the monitor
        renderInstance.gpuVendorId = vendorId;
        renderInstance.gpuDeviceId = deviceId;

        app.world.ctx().insert_or_assign(RuntimeHolder{runtime});
        return true;
    }

    bool installXr(Application& app, graphics::RenderInstance& renderInstance,
                   std::array<std::shared_ptr<ConstructedRenderer>, 2> renderers, EyeSetup setup) {
        bgfx::setVulkanHooks(nullptr);   // bgfx is up: the hooks have done their work
        RuntimeHolder* holder = app.world.ctx().find<RuntimeHolder>();
        if (!holder || !holder->runtime) {
            core::error("xr: installXr without a successful prepareXr");
            return false;
        }
        std::shared_ptr<Runtime> runtime = holder->runtime;
        Runtime& rt = *runtime;
        if (rt.device == VK_NULL_HANDLE) {
            core::error("xr: bgfx did not create its device through the runtime (is it on Vulkan, and was "
                        "prepareXr called before RenderInstance::initialize?)");
            return false;
        }
        if (!renderers[0] || !renderers[1] || renderers[0] == renderers[1]) {
            core::error("xr: installXr needs two distinct renderers, one per eye");
            return false;
        }
        vkGetDeviceQueue(rt.device, rt.queueFamily, 0, &rt.queue);

        if (rt.simulated) {
            if (!createSimulatedEyes(rt)) {
                rt.destroySession();
                return false;
            }
            rt.running = true;
            rt.alwaysRender = true;
        }
        XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
        binding.instance = rt.vkInstance;
        binding.physicalDevice = rt.physicalDevice;
        binding.device = rt.device;
        binding.queueFamilyIndex = rt.queueFamily;
        binding.queueIndex = 0;
        XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
        sessionInfo.next = &binding;
        sessionInfo.systemId = rt.system;
        if (!rt.simulated &&
            (!check(rt.instance, xrCreateSession(rt.instance, &sessionInfo, &rt.session), "xrCreateSession") ||
             !createSpaces(rt) || !createActions(rt) || !createEyes(rt))) {
            rt.destroySession();
            return false;
        }
        rt.renderers = renderers;
        rt.setup = std::move(setup);
        if (const char* v = std::getenv("PROJV_XR_ALWAYS_RENDER")) rt.alwaysRender = v[0] == '1';
        if (const char* v = std::getenv("PROJV_XR_CAPTURE")) {
            rt.captureDirectory = v;
#ifdef SIGUSR1
            std::signal(SIGUSR1, onCaptureSignal);
            core::info("xr: SIGUSR1 writes the eyes to {}", rt.captureDirectory);
#else
            core::warn("xr: PROJV_XR_CAPTURE needs SIGUSR1, which this platform does not have: no captures");
#endif
        }
        if (rt.refreshRateExtension) requestRefreshRate(rt);

        rt.outputProgram = gpu::bgfxb::toBgfx(gpu::createProgram(graphics::loadEngineShader("vs_quad"), graphics::loadEngineShader("xr_output"), true));
        rt.outputSampler = bgfx::createUniform("s_xrSource", bgfx::UniformType::Sampler);
        rt.outputParams = bgfx::createUniform("u_xrOutput", bgfx::UniformType::Vec4);
        rt.outputFrustum = bgfx::createUniform("u_xrFrustum", bgfx::UniformType::Vec4);
        if (!bgfx::isValid(rt.outputProgram)) {
            core::error("xr: no xr_output shader in the library");
            rt.destroySession();
            return false;
        }

        // The window is a mirror: it must never hold up the headset's frame.
        renderInstance.setVsync(false);

        Headset& headset = app.world.ctx().insert_or_assign(Headset{});
        headset.eyeResolution = core::ivec2(rt.eyes[0].sourceWidth, rt.eyes[0].sourceHeight);   // what the renderers draw

        app.addSystem(Stage::PreUpdate, "xr frame", [runtime](Application& a) { beginFrame(*runtime, a); },
                      {.after = "platform"});
        app.addSystem(Stage::Render, "xr render", [runtime, &renderInstance](Application& a) {
            renderFrame(*runtime, a, renderInstance);
        }, {.before = "", .after = "scene gpu", .group = ""});
        app.addSystem(Stage::Shutdown, "xr shutdown", [runtime](Application&) { runtime->destroySession(); });
        return true;
    }

    void vibrate(Application& app, HandSide side, float amplitude, float seconds) {
        RuntimeHolder* holder = app.world.ctx().find<RuntimeHolder>();
        if (!holder || !holder->runtime || !holder->runtime->session || holder->runtime->state != XR_SESSION_STATE_FOCUSED)
            return;
        Runtime& rt = *holder->runtime;
        XrHapticVibration vibration{XR_TYPE_HAPTIC_VIBRATION};
        vibration.amplitude = std::clamp(amplitude, 0.0f, 1.0f);
        vibration.duration = XrDuration(double(seconds) * 1e9);
        vibration.frequency = XR_FREQUENCY_UNSPECIFIED;
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = rt.haptic;
        info.subactionPath = rt.handPath[size_t(side)];
        xrApplyHapticFeedback(rt.session, &info, reinterpret_cast<XrHapticBaseHeader*>(&vibration));
    }
}
