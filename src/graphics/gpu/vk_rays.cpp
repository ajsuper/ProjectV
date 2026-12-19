// Ray queries on the Vulkan backend (docs/plans/ray-queries.md): a prototype, on only with PROJV_RAY_QUERY=1 on a
// device that has them (caps().rayQuery). Bottom levels are boxes (procedural AABBs: the shader decides each
// candidate's hit), a top level their instances. Both are built on the GPU at the start of the frame that made or
// updated them, after its uploads, and read by shaders as an accelerationStructureEXT at RAY_SCENE_BINDING.
#include "vk_backend.h"

#include <algorithm>
#include <cstring>

#include "core/log.h"

namespace projv::gpu::vk {
    namespace {
        struct RayBoxesVk {
            bool alive = false;
            Buffer boxes;      // VkAabbPositionsKHR each, host-written
            Buffer storage;    // the acceleration structure's memory
            VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
            VkDeviceAddress address = 0;
            uint32_t count = 0;
            bool built = false;
        };
        struct RaySceneVk {
            bool alive = false;
            std::array<Buffer, FRAMES> instances{};   // a frame in flight's instances, host-written
            uint32_t capacity = 0;                    // instances the structure and buffers were made for
            Buffer storage;
            VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
            uint32_t count = 0;
            bool dirty = false;                       // to be built this frame, from instances[frameIndex]
            bool built = false;
        };
        struct Rays {
            std::vector<RayBoxesVk> boxes;
            std::vector<RaySceneVk> scenes;
            std::vector<uint32_t> freeBoxes, freeScenes;
            Buffer scratch;
        };
        Rays& rays() {
            static Rays r;
            return r;
        }

        VkDeviceAddress addressOf(VkBuffer buffer) {
            VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            info.buffer = buffer;
            return vkGetBufferDeviceAddress(state().device, &info);
        }

        constexpr VkBufferUsageFlags BUILD_INPUT = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                                   VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

        // The geometry of a bottom level over `boxes`, or of a top level over the instances at `instances`.
        VkAccelerationStructureGeometryKHR boxGeometry(VkDeviceAddress boxes) {
            VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
            g.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
            g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            g.geometry.aabbs = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR};
            g.geometry.aabbs.data.deviceAddress = boxes;
            g.geometry.aabbs.stride = sizeof(VkAabbPositionsKHR);
            return g;
        }
        VkAccelerationStructureGeometryKHR instanceGeometry(VkDeviceAddress instances) {
            VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
            g.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            g.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
            g.geometry.instances.data.deviceAddress = instances;
            return g;
        }
        VkAccelerationStructureBuildGeometryInfoKHR buildInfo(VkAccelerationStructureTypeKHR type,
                                                              const VkAccelerationStructureGeometryKHR* geometry) {
            VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
            info.type = type;
            info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
            info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
            info.geometryCount = 1;
            info.pGeometries = geometry;
            return info;
        }
        VkAccelerationStructureBuildSizesInfoKHR sizesOf(const VkAccelerationStructureBuildGeometryInfoKHR& info, uint32_t count) {
            VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
            vkGetAccelerationStructureBuildSizesKHR(state().device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &count, &sizes);
            return sizes;
        }
        bool makeStructure(VkAccelerationStructureTypeKHR type, VkDeviceSize bytes, Buffer& storage, VkAccelerationStructureKHR& out) {
            storage = createBuffer(bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false);
            if (storage.buffer == VK_NULL_HANDLE) return false;
            VkAccelerationStructureCreateInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
            info.buffer = storage.buffer;
            info.size = bytes;
            info.type = type;
            return check(vkCreateAccelerationStructureKHR(state().device, &info, nullptr, &out), "vkCreateAccelerationStructureKHR");
        }
        void dropStructure(Buffer storage, VkAccelerationStructureKHR structure) {
            deferDestroy([storage, structure]() mutable {
                if (structure != VK_NULL_HANDLE) vkDestroyAccelerationStructureKHR(state().device, structure, nullptr);
                destroyBuffer(storage);
            });
        }
        VkDeviceSize alignUp(VkDeviceSize v, VkDeviceSize a) { return (v + a - 1) / a * a; }

        void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 srcStages, VkAccessFlags2 srcAccess,
                           VkPipelineStageFlags2 dstStages, VkAccessFlags2 dstAccess) {
            VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            b.srcStageMask = srcStages;
            b.srcAccessMask = srcAccess;
            b.dstStageMask = dstStages;
            b.dstAccessMask = dstAccess;
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.memoryBarrierCount = 1;
            dep.pMemoryBarriers = &b;
            vkCmdPipelineBarrier2(cmd, &dep);
        }
        constexpr VkPipelineStageFlags2 SHADERS = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr VkPipelineStageFlags2 BUILD = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    }

    VkAccelerationStructureKHR rayScene(RayScene handle) {
        Rays& r = rays();
        if (handle.id >= r.scenes.size() || !r.scenes[handle.id].alive || !r.scenes[handle.id].built) return VK_NULL_HANDLE;
        return r.scenes[handle.id].structure;
    }

    void recordRayBuilds(VkCommandBuffer cmd) {
        State& st = state();
        if (!st.caps.rayQuery) return;
        Rays& r = rays();
        std::vector<RayBoxesVk*> boxes;
        for (RayBoxesVk& b : r.boxes)
            if (b.alive && !b.built) boxes.push_back(&b);
        std::vector<RaySceneVk*> scenes;
        for (RaySceneVk& s : r.scenes)
            if (s.alive && s.dirty) scenes.push_back(&s);
        if (boxes.empty() && scenes.empty()) return;

        // One scratch buffer, a slice a build (they run together), grown when it is short.
        std::vector<VkAccelerationStructureGeometryKHR> geometries(boxes.size() + scenes.size());
        std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges(geometries.size());
        VkDeviceSize scratchBytes = 0;
        std::vector<VkDeviceSize> offsets;
        for (size_t i = 0; i < boxes.size(); i++) {
            geometries[i] = boxGeometry(addressOf(boxes[i]->boxes.buffer));
            VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &geometries[i]);
            info.dstAccelerationStructure = boxes[i]->structure;
            offsets.push_back(scratchBytes);
            scratchBytes = alignUp(scratchBytes + sizesOf(info, boxes[i]->count).buildScratchSize, st.scratchAlignment);
            infos.push_back(info);
            ranges[i] = {boxes[i]->count, 0, 0, 0};
        }
        for (size_t j = 0; j < scenes.size(); j++) {
            const size_t i = boxes.size() + j;
            geometries[i] = instanceGeometry(addressOf(scenes[j]->instances[st.frameIndex].buffer));
            VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &geometries[i]);
            info.dstAccelerationStructure = scenes[j]->structure;
            offsets.push_back(scratchBytes);
            scratchBytes = alignUp(scratchBytes + sizesOf(info, scenes[j]->capacity).buildScratchSize, st.scratchAlignment);
            infos.push_back(info);
            ranges[i] = {scenes[j]->count, 0, 0, 0};
        }
        if (r.scratch.size < scratchBytes + st.scratchAlignment) {
            if (r.scratch.buffer != VK_NULL_HANDLE) {
                Buffer old = r.scratch;
                deferDestroy([old]() mutable { destroyBuffer(old); });
            }
            r.scratch = createBuffer(std::max<VkDeviceSize>(scratchBytes + st.scratchAlignment, VkDeviceSize(1) << 20),
                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false);
            if (r.scratch.buffer == VK_NULL_HANDLE) {
                core::error("vulkan: no memory for the ray queries' build scratch ({} bytes)", scratchBytes);
                return;
            }
        }
        const VkDeviceAddress scratch = alignUp(addressOf(r.scratch.buffer), st.scratchAlignment);
        for (size_t i = 0; i < infos.size(); i++) infos[i].scratchData.deviceAddress = scratch + offsets[i];

        // After everything that read the structures (last frame's shaders) or wrote the scratch (last frame's
        // builds); the bottom levels before the top levels that name them; the shaders after.
        memoryBarrier(cmd, SHADERS | BUILD, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR,
                      BUILD, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
        auto build = [&](size_t first, size_t count) {
            if (count == 0) return;
            std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> rangePointers;
            for (size_t i = first; i < first + count; i++) rangePointers.push_back(&ranges[i]);
            vkCmdBuildAccelerationStructuresKHR(cmd, uint32_t(count), infos.data() + first, rangePointers.data());
        };
        build(0, boxes.size());
        if (!boxes.empty() && !scenes.empty())
            memoryBarrier(cmd, BUILD, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, BUILD,
                          VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
        build(boxes.size(), scenes.size());
        memoryBarrier(cmd, BUILD, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, SHADERS,
                      VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
        for (RayBoxesVk* b : boxes) b->built = true;
        for (RaySceneVk* s : scenes) {
            s->dirty = false;
            s->built = true;
        }
    }

    void destroyRayResources() {
        Rays& r = rays();
        State& st = state();
        for (RayBoxesVk& b : r.boxes)
            if (b.alive) {
                vkDestroyAccelerationStructureKHR(st.device, b.structure, nullptr);
                destroyBuffer(b.storage);
                destroyBuffer(b.boxes);
            }
        for (RaySceneVk& s : r.scenes)
            if (s.alive) {
                vkDestroyAccelerationStructureKHR(st.device, s.structure, nullptr);
                destroyBuffer(s.storage);
                for (Buffer& b : s.instances) destroyBuffer(b);
            }
        destroyBuffer(r.scratch);
        r = Rays{};
    }
}

namespace projv::gpu {
    using namespace vk;

    RayBoxes createRayBoxes(std::span<const RayBox> boxes) {
        State& st = state();
        if (!st.caps.rayQuery || boxes.empty()) return {};
        Rays& r = rays();
        RayBoxesVk b;
        b.count = uint32_t(boxes.size());
        b.boxes = createBuffer(sizeof(VkAabbPositionsKHR) * boxes.size(), BUILD_INPUT, true);
        if (b.boxes.buffer == VK_NULL_HANDLE) return {};
        for (size_t i = 0; i < boxes.size(); i++) {
            const VkAabbPositionsKHR a{boxes[i].minimum.x, boxes[i].minimum.y, boxes[i].minimum.z,
                                       boxes[i].maximum.x, boxes[i].maximum.y, boxes[i].maximum.z};
            std::memcpy(b.boxes.mapped + i * sizeof(a), &a, sizeof(a));
        }
        VkAccelerationStructureGeometryKHR geometry = boxGeometry(addressOf(b.boxes.buffer));
        const VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &geometry);
        if (!makeStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizesOf(info, b.count).accelerationStructureSize, b.storage,
                           b.structure)) {
            destroyBuffer(b.boxes);
            destroyBuffer(b.storage);
            return {};
        }
        VkAccelerationStructureDeviceAddressInfoKHR address{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        address.accelerationStructure = b.structure;
        b.address = vkGetAccelerationStructureDeviceAddressKHR(st.device, &address);
        b.alive = true;
        uint32_t id;
        if (!r.freeBoxes.empty()) {
            id = r.freeBoxes.back();
            r.freeBoxes.pop_back();
        } else {
            id = uint32_t(r.boxes.size());
            r.boxes.emplace_back();
        }
        r.boxes[id] = b;
        return {id};
    }

    RayScene createRayScene() {
        if (!state().caps.rayQuery) return {};
        Rays& r = rays();
        uint32_t id;
        if (!r.freeScenes.empty()) {
            id = r.freeScenes.back();
            r.freeScenes.pop_back();
        } else {
            id = uint32_t(r.scenes.size());
            r.scenes.emplace_back();
        }
        r.scenes[id] = RaySceneVk{};
        r.scenes[id].alive = true;
        return {id};
    }

    void updateRayScene(RayScene handle, std::span<const RayInstance> instances) {
        State& st = state();
        Rays& r = rays();
        if (handle.id >= r.scenes.size() || !r.scenes[handle.id].alive) return;
        RaySceneVk& s = r.scenes[handle.id];
        const uint32_t count = uint32_t(instances.size());
        // Made for more than it holds, so a scene that grows by a few is not remade each frame.
        if (count > s.capacity || s.structure == VK_NULL_HANDLE) {
            const uint32_t capacity = std::max<uint32_t>({count + count / 2, 16u, s.capacity});
            dropStructure(s.storage, s.structure);
            for (Buffer& b : s.instances) {
                Buffer old = b;
                deferDestroy([old]() mutable { destroyBuffer(old); });
                b = {};
            }
            s.storage = {};
            s.structure = VK_NULL_HANDLE;
            s.built = false;
            for (Buffer& b : s.instances) b = createBuffer(sizeof(VkAccelerationStructureInstanceKHR) * capacity, BUILD_INPUT, true);
            VkAccelerationStructureGeometryKHR geometry = instanceGeometry(addressOf(s.instances[0].buffer));
            const VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &geometry);
            if (!makeStructure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, sizesOf(info, capacity).accelerationStructureSize,
                               s.storage, s.structure)) {
                core::error("vulkan: no memory for a ray scene of {} instances", capacity);
                s.capacity = 0;
                return;
            }
            s.capacity = capacity;
        }
        uint8_t* out = s.instances[st.frameIndex].mapped;
        uint32_t written = 0;
        for (const RayInstance& in : instances) {
            if (in.boxes.id >= r.boxes.size() || !r.boxes[in.boxes.id].alive) continue;
            VkAccelerationStructureInstanceKHR v{};
            std::memcpy(&v.transform, in.transform, sizeof(v.transform));
            v.instanceCustomIndex = in.customIndex & 0xFFFFFFu;
            v.mask = 0xFF;
            v.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
            v.accelerationStructureReference = r.boxes[in.boxes.id].address;
            std::memcpy(out + written * sizeof(v), &v, sizeof(v));
            written++;
        }
        s.count = written;
        s.dirty = true;
    }

    void setRayScene(RayScene scene) { state().pendingRayScene = scene; }

    void destroy(RayBoxes handle) {
        Rays& r = rays();
        if (handle.id >= r.boxes.size() || !r.boxes[handle.id].alive) return;
        RayBoxesVk b = r.boxes[handle.id];
        r.boxes[handle.id] = RayBoxesVk{};
        dropStructure(b.storage, b.structure);
        const uint32_t id = handle.id;
        deferDestroy([b, id]() mutable {
            destroyBuffer(b.boxes);
            rays().freeBoxes.push_back(id);
        });
    }

    void destroy(RayScene handle) {
        Rays& r = rays();
        if (handle.id >= r.scenes.size() || !r.scenes[handle.id].alive) return;
        RaySceneVk s = r.scenes[handle.id];
        r.scenes[handle.id] = RaySceneVk{};
        dropStructure(s.storage, s.structure);
        const uint32_t id = handle.id;
        deferDestroy([s, id]() mutable {
            for (Buffer& b : s.instances) destroyBuffer(b);
            rays().freeScenes.push_back(id);
        });
    }
}
