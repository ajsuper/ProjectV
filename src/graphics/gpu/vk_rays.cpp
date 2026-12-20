// Ray queries on the Vulkan backend (docs/plans/ray-queries.md): on where the device has them (caps().rayQuery),
// unless PROJV_RAY_QUERY=0. Bottom levels are boxes (procedural AABBs: the shader decides each
// candidate's hit), a top level their instances. Both are built on the GPU at the start of the frame that made or
// updated them, after its uploads, and read by shaders as an accelerationStructureEXT at RAY_SCENE_BINDING.
//
// What they cost in memory is kept down three ways: a bottom level's boxes are freed once it is built, builds run
// in batches under a scratch budget, and every bottom level is compacted when its compacted size comes back (a
// frame in flight later), the top levels naming it rebuilt then, since its address changes.
#include "vk_backend.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "core/log.h"

namespace projv::gpu::vk {
    namespace {
        struct RayBoxesVk {
            bool alive = false;
            uint32_t generation = 0;        // counts the ids' reuse: a compaction asked for an earlier one is dropped
            Buffer boxes;                   // VkAabbPositionsKHR each, host-written; freed once built
            Buffer storage;                 // the acceleration structure's memory
            VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
            VkDeviceAddress address = 0;
            uint32_t count = 0;
            std::vector<uint32_t> groups;   // boxes per geometry (one geometry of `count` when not grouped)
            bool built = false;
            bool compacted = false;
            // Written by the GPU (createRayBoxes(StorageBuffer, ...)): its boxes are `source`'s, never freed or
            // compacted, and built after the frame's compute jobs before the views (recordDeviceRayBuilds), the first
            // frame and each frame refreshRayBoxes asks.
            bool device = false;
            StorageBuffer source;
            bool refresh = false;
        };
        struct RaySceneVk {
            bool alive = false;
            std::vector<RayInstance> list;            // as given; the bottom levels' addresses resolved at the build
            std::array<Buffer, FRAMES> instances{};   // a frame in flight's instances, written at its build
            uint32_t capacity = 0;                    // instances the structure and buffers were made for
            Buffer storage;
            VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
            bool dirty = false;                       // to be built this frame
            bool built = false;
        };
        // A frame in flight's compaction queries: which bottom levels asked, in query order.
        struct Asked {
            VkQueryPool pool = VK_NULL_HANDLE;
            uint32_t capacity = 0;
            std::vector<std::pair<uint32_t, uint32_t>> levels;   // id, generation
        };
        struct Rays {
            std::vector<RayBoxesVk> boxes;
            std::vector<RaySceneVk> scenes;
            std::vector<uint32_t> freeBoxes, freeScenes;
            Buffer scratch;
            std::array<Asked, FRAMES> asked;
            uint64_t builtBytes = 0, compactedBytes = 0;   // before and after, all told (the log's)
        };
        Rays& rays() {
            static Rays r;
            return r;
        }

        constexpr VkDeviceSize SCRATCH_BUDGET = VkDeviceSize(64) << 20;   // a batch's builds share this much

        bool rebuildAll() {
            // PROJV_RAY_REBUILD_ALL=1 (a measure, ray-queries.md Q4): every bottom level rebuilt every frame, its
            // boxes kept for it and never compacted.
            static const bool on = [] {
                const char* e = std::getenv("PROJV_RAY_REBUILD_ALL");
                return e != nullptr && std::strcmp(e, "1") == 0;
            }();
            return on;
        }

        VkDeviceAddress addressOf(VkBuffer buffer) {
            VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            info.buffer = buffer;
            return vkGetBufferDeviceAddress(state().device, &info);
        }
        VkDeviceAddress addressOf(VkAccelerationStructureKHR structure) {
            VkAccelerationStructureDeviceAddressInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
            info.accelerationStructure = structure;
            return vkGetAccelerationStructureDeviceAddressKHR(state().device, &info);
        }

        constexpr VkBufferUsageFlags BUILD_INPUT = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                                   VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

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
                                                              const VkAccelerationStructureGeometryKHR* geometry, uint32_t count) {
            VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
            info.type = type;
            info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
            if (type == VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR && !rebuildAll())
                info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
            info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
            info.geometryCount = count;
            info.pGeometries = geometry;
            return info;
        }
        // `counts`: the most primitives of each of the info's geometries.
        VkAccelerationStructureBuildSizesInfoKHR sizesOf(const VkAccelerationStructureBuildGeometryInfoKHR& info, const uint32_t* counts) {
            VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
            vkGetAccelerationStructureBuildSizesKHR(state().device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts, &sizes);
            return sizes;
        }
        bool makeStructure(VkAccelerationStructureTypeKHR type, VkDeviceSize bytes, Buffer& storage, VkAccelerationStructureKHR& out) {
            storage = createBuffer(bytes, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false);
            if (storage.buffer == VK_NULL_HANDLE) return false;
            VkAccelerationStructureCreateInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
            info.buffer = storage.buffer;
            info.size = bytes;
            info.type = type;
            if (check(vkCreateAccelerationStructureKHR(state().device, &info, nullptr, &out), "vkCreateAccelerationStructureKHR")) return true;
            destroyBuffer(storage);
            return false;
        }
        void dropStructure(Buffer storage, VkAccelerationStructureKHR structure) {
            deferDestroy([storage, structure]() mutable {
                if (structure != VK_NULL_HANDLE) vkDestroyAccelerationStructureKHR(state().device, structure, nullptr);
                destroyBuffer(storage);
            });
        }
        void dropBuffer(Buffer& buffer) {
            if (buffer.buffer == VK_NULL_HANDLE) return;
            Buffer old = buffer;
            buffer = {};
            deferDestroy([old]() mutable { destroyBuffer(old); });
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
        constexpr VkAccessFlags2 AS_READ = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        constexpr VkAccessFlags2 AS_WRITE = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        void buildToBuild(VkCommandBuffer cmd) { memoryBarrier(cmd, BUILD, AS_WRITE, BUILD, AS_READ | AS_WRITE); }

        // A scratch buffer of at least `bytes` (plus its alignment), kept between frames.
        bool scratchFor(VkDeviceSize bytes) {
            Rays& r = rays();
            const VkDeviceSize need = bytes + state().scratchAlignment;
            if (r.scratch.size >= need) return true;
            dropBuffer(r.scratch);
            r.scratch = createBuffer(std::max(need, VkDeviceSize(1) << 20),
                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false);
            if (r.scratch.buffer != VK_NULL_HANDLE) return true;
            core::error("vulkan: no memory for the ray queries' build scratch ({} bytes)", bytes);
            return false;
        }

        // The compacted sizes this frame slot asked for last time round (its work is done: its fence was waited
        // for), and each bottom level copied into a structure of that size. True when any was.
        bool compact(VkCommandBuffer cmd) {
            State& st = state();
            Rays& r = rays();
            Asked& asked = r.asked[st.frameIndex];
            if (asked.levels.empty()) return false;
            std::vector<VkDeviceSize> sizes(asked.levels.size(), 0);
            const VkResult got = vkGetQueryPoolResults(st.device, asked.pool, 0, uint32_t(sizes.size()), sizes.size() * sizeof(VkDeviceSize),
                                                       sizes.data(), sizeof(VkDeviceSize), VK_QUERY_RESULT_64_BIT);
            bool any = false;
            if (got == VK_SUCCESS) {
                for (size_t i = 0; i < asked.levels.size(); i++) {
                    const auto [id, generation] = asked.levels[i];
                    if (id >= r.boxes.size()) continue;
                    RayBoxesVk& b = r.boxes[id];
                    if (!b.alive || b.generation != generation || b.compacted || sizes[i] == 0 || sizes[i] >= b.storage.size) continue;
                    Buffer storage;
                    VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
                    if (!makeStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizes[i], storage, structure)) continue;
                    if (!any) memoryBarrier(cmd, SHADERS | BUILD, AS_READ | AS_WRITE, BUILD, AS_READ | AS_WRITE);
                    VkCopyAccelerationStructureInfoKHR copy{VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
                    copy.src = b.structure;
                    copy.dst = structure;
                    copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
                    vkCmdCopyAccelerationStructureKHR(cmd, &copy);
                    r.builtBytes += b.storage.size;
                    r.compactedBytes += sizes[i];
                    dropStructure(b.storage, b.structure);
                    b.storage = storage;
                    b.structure = structure;
                    b.address = addressOf(structure);
                    b.compacted = true;
                    any = true;
                }
            }
            asked.levels.clear();
            if (any) buildToBuild(cmd);
            return any;
        }

        // The compacted sizes of `built`, asked for in this frame slot (read when it comes round again).
        void askCompactedSizes(VkCommandBuffer cmd, const std::vector<uint32_t>& built) {
            State& st = state();
            Rays& r = rays();
            if (built.empty() || rebuildAll()) return;
            Asked& asked = r.asked[st.frameIndex];
            if (asked.capacity < built.size()) {
                if (asked.pool != VK_NULL_HANDLE) {
                    VkQueryPool old = asked.pool;
                    deferDestroy([old] { vkDestroyQueryPool(state().device, old, nullptr); });
                }
                asked.capacity = std::max<uint32_t>(uint32_t(built.size()), asked.capacity * 2);
                VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                info.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
                info.queryCount = asked.capacity;
                if (!check(vkCreateQueryPool(st.device, &info, nullptr, &asked.pool), "vkCreateQueryPool (ray compaction)")) {
                    asked.pool = VK_NULL_HANDLE;
                    asked.capacity = 0;
                    return;
                }
            }
            std::vector<VkAccelerationStructureKHR> structures;
            for (uint32_t id : built) {
                structures.push_back(r.boxes[id].structure);
                asked.levels.push_back({id, r.boxes[id].generation});
            }
            vkCmdResetQueryPool(cmd, asked.pool, 0, uint32_t(structures.size()));
            vkCmdWriteAccelerationStructuresPropertiesKHR(cmd, uint32_t(structures.size()), structures.data(),
                                                          VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, asked.pool, 0);
        }
    }

    VkAccelerationStructureKHR rayScene(RayScene handle) {
        Rays& r = rays();
        if (handle.id >= r.scenes.size() || !r.scenes[handle.id].alive || !r.scenes[handle.id].built) return VK_NULL_HANDLE;
        return r.scenes[handle.id].structure;
    }

    namespace {
        // A GPU-written bottom level to build this frame, after the compute jobs before the views.
        bool deviceDue(const RayBoxesVk& b) { return b.alive && b.device && (!b.built || b.refresh); }
        // Whether a top level names one: it is built after it, in the same place.
        bool namesDeviceDue(const RaySceneVk& s) {
            const Rays& r = rays();
            for (const RayInstance& in : s.list)
                if (in.boxes.id < r.boxes.size() && deviceDue(r.boxes[in.boxes.id])) return true;
            return false;
        }
        VkDeviceAddress boxesAddress(const RayBoxesVk& b) {
            if (!b.device) return addressOf(b.boxes.buffer);
            const StorageBufferVk* source = storageBuffer(b.source);
            return source != nullptr ? addressOf(source->memory.buffer) : 0;
        }

        // Bottom levels, in batches that share the scratch budget (a build bigger than it, alone). Returns those
        // built; false when the scratch could not be had.
        bool buildBottomLevels(VkCommandBuffer cmd, const std::vector<uint32_t>& boxes, std::vector<uint32_t>& built) {
            State& st = state();
            Rays& r = rays();
            size_t next = 0;
            while (next < boxes.size()) {
                std::vector<std::vector<VkAccelerationStructureGeometryKHR>> geometries;
                std::vector<std::vector<VkAccelerationStructureBuildRangeInfoKHR>> ranges;
                std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
                std::vector<VkDeviceSize> offsets;
                VkDeviceSize scratchBytes = 0;
                for (; next < boxes.size(); next++) {
                    RayBoxesVk& b = r.boxes[boxes[next]];
                    const VkDeviceAddress address = boxesAddress(b);
                    if (address == 0) continue;
                    std::vector<VkAccelerationStructureGeometryKHR> g(b.groups.size(), boxGeometry(address));
                    VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, g.data(),
                                                                                uint32_t(g.size()));
                    if (b.device) info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;   // remade often
                    const VkDeviceSize need = alignUp(sizesOf(info, b.groups.data()).buildScratchSize, st.scratchAlignment);
                    if (!infos.empty() && scratchBytes + need > SCRATCH_BUDGET) break;
                    std::vector<VkAccelerationStructureBuildRangeInfoKHR> range;
                    uint32_t first = 0;
                    for (uint32_t n : b.groups) {
                        range.push_back({n, first * uint32_t(sizeof(VkAabbPositionsKHR)), 0, 0});
                        first += n;
                    }
                    info.dstAccelerationStructure = b.structure;
                    offsets.push_back(scratchBytes);
                    scratchBytes += need;
                    geometries.push_back(std::move(g));
                    ranges.push_back(std::move(range));
                    infos.push_back(info);
                    built.push_back(boxes[next]);
                }
                if (!scratchFor(scratchBytes)) return false;
                const VkDeviceAddress scratch = alignUp(addressOf(r.scratch.buffer), st.scratchAlignment);
                std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> rangePointers;
                for (size_t i = 0; i < infos.size(); i++) {
                    infos[i].pGeometries = geometries[i].data();   // moved into the vector: point at where it is now
                    infos[i].scratchData.deviceAddress = scratch + offsets[i];
                    rangePointers.push_back(ranges[i].data());
                }
                if (!infos.empty()) vkCmdBuildAccelerationStructuresKHR(cmd, uint32_t(infos.size()), infos.data(), rangePointers.data());
                buildToBuild(cmd);   // the next batch reuses the scratch; the top levels read these
            }
            return true;
        }

        // Top levels: each frame slot's instance array written now, with the bottom levels' addresses as they are.
        bool buildTopLevels(VkCommandBuffer cmd, const std::vector<RaySceneVk*>& scenes) {
            if (scenes.empty()) return true;
            State& st = state();
            Rays& r = rays();
            std::vector<VkAccelerationStructureGeometryKHR> geometries(scenes.size());
            std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges(scenes.size());
            std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
            std::vector<VkDeviceSize> offsets;
            VkDeviceSize scratchBytes = 0;
            for (size_t j = 0; j < scenes.size(); j++) {
                RaySceneVk& s = *scenes[j];
                uint8_t* out = s.instances[st.frameIndex].mapped;
                uint32_t written = 0;
                for (const RayInstance& in : s.list) {
                    if (in.boxes.id >= r.boxes.size() || !r.boxes[in.boxes.id].alive || written >= s.capacity) continue;
                    if (r.boxes[in.boxes.id].device && !r.boxes[in.boxes.id].built) continue;   // not yet: next frame
                    VkAccelerationStructureInstanceKHR v{};
                    std::memcpy(&v.transform, in.transform, sizeof(v.transform));
                    v.instanceCustomIndex = in.customIndex & 0xFFFFFFu;
                    v.mask = 0xFF;
                    v.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
                    v.accelerationStructureReference = r.boxes[in.boxes.id].address;
                    std::memcpy(out + written * sizeof(v), &v, sizeof(v));
                    written++;
                }
                geometries[j] = instanceGeometry(addressOf(s.instances[st.frameIndex].buffer));
                VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &geometries[j], 1);
                info.dstAccelerationStructure = s.structure;
                offsets.push_back(scratchBytes);
                scratchBytes = alignUp(scratchBytes + sizesOf(info, &s.capacity).buildScratchSize, st.scratchAlignment);
                infos.push_back(info);
                ranges[j] = {written, 0, 0, 0};
            }
            if (!scratchFor(scratchBytes)) return false;
            const VkDeviceAddress scratch = alignUp(addressOf(r.scratch.buffer), st.scratchAlignment);
            std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> rangePointers;
            for (size_t i = 0; i < infos.size(); i++) {
                infos[i].scratchData.deviceAddress = scratch + offsets[i];
                rangePointers.push_back(&ranges[i]);
            }
            vkCmdBuildAccelerationStructuresKHR(cmd, uint32_t(infos.size()), infos.data(), rangePointers.data());
            for (RaySceneVk* s : scenes) {
                s->dirty = false;
                s->built = true;
            }
            return true;
        }
    }

    void recordRayBuilds(VkCommandBuffer cmd) {
        State& st = state();
        if (!st.caps.rayQuery) return;
        Rays& r = rays();
        const bool compactedAny = compact(cmd);
        if (compactedAny)   // their addresses moved: every top level is rebuilt with them
            for (RaySceneVk& s : r.scenes)
                if (s.alive && s.capacity > 0) s.dirty = true;

        std::vector<uint32_t> boxes;
        for (uint32_t id = 0; id < r.boxes.size(); id++)
            if (r.boxes[id].alive && !r.boxes[id].device && (!r.boxes[id].built || rebuildAll())) boxes.push_back(id);
        // A top level naming a GPU-written bottom level built this frame waits for it (recordDeviceRayBuilds).
        std::vector<RaySceneVk*> scenes;
        for (RaySceneVk& s : r.scenes)
            if (s.alive && s.dirty && s.capacity > 0 && !namesDeviceDue(s)) scenes.push_back(&s);
        if (boxes.empty() && scenes.empty()) return;

        if (!compactedAny)   // after everything that read the structures (last frame's shaders) or wrote the scratch
            memoryBarrier(cmd, SHADERS | BUILD, AS_READ | AS_WRITE, BUILD, AS_READ | AS_WRITE);

        std::vector<uint32_t> built;
        if (!buildBottomLevels(cmd, boxes, built)) return;
        askCompactedSizes(cmd, built);
        if (!buildTopLevels(cmd, scenes)) return;
        memoryBarrier(cmd, BUILD, AS_WRITE, SHADERS, AS_READ);

        // Built: their boxes are not needed again.
        for (uint32_t id : built) {
            RayBoxesVk& b = r.boxes[id];
            b.built = true;
            if (!rebuildAll()) dropBuffer(b.boxes);
        }

        // What the structures hold: the first time, when they have doubled, and as compaction finishes.
        static VkDeviceSize told = 0;
        VkDeviceSize structures = 0;
        size_t levels = 0, boxCount = 0, compactedLevels = 0;
        for (const RayBoxesVk& b : r.boxes)
            if (b.alive) {
                levels++;
                boxCount += b.count;
                structures += b.storage.size;
                compactedLevels += b.compacted ? 1 : 0;
            }
        for (const RaySceneVk& sc : r.scenes)
            if (sc.alive) structures += sc.storage.size + sc.instances[0].size * st.framesInFlight;
        if (structures > 2 * told || (compactedAny && compactedLevels == levels)) {
            told = structures;
            core::info("vulkan: ray queries: {} bottom levels ({} compacted), {} boxes: {:.1f} MB of structures, {:.1f} MB of scratch"
                       " (compacted levels: {:.1f} MB from {:.1f} MB)",
                       levels, compactedLevels, boxCount, double(structures) / 1048576.0, double(r.scratch.size) / 1048576.0,
                       double(r.compactedBytes) / 1048576.0, double(r.builtBytes) / 1048576.0);
        }
    }

    void recordDeviceRayBuilds(VkCommandBuffer cmd) {
        State& st = state();
        if (!st.caps.rayQuery) return;
        Rays& r = rays();
        std::vector<uint32_t> boxes;
        for (uint32_t id = 0; id < r.boxes.size(); id++)
            if (deviceDue(r.boxes[id])) boxes.push_back(id);
        std::vector<RaySceneVk*> scenes;
        for (RaySceneVk& s : r.scenes)
            if (s.alive && s.capacity > 0 && (s.dirty || namesDeviceDue(s))) scenes.push_back(&s);
        if (boxes.empty() && scenes.empty()) return;
        // After the compute jobs that wrote the boxes, and everything that read the structures.
        memoryBarrier(cmd, SHADERS | BUILD, VK_ACCESS_2_SHADER_WRITE_BIT | AS_READ | AS_WRITE, BUILD,
                      VK_ACCESS_2_SHADER_READ_BIT | AS_READ | AS_WRITE);
        std::vector<uint32_t> built;
        if (!buildBottomLevels(cmd, boxes, built)) return;
        for (uint32_t id : built) {
            r.boxes[id].built = true;
            r.boxes[id].refresh = false;
        }
        if (!buildTopLevels(cmd, scenes)) return;
        memoryBarrier(cmd, BUILD, AS_WRITE, SHADERS, AS_READ);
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
        for (Asked& a : r.asked)
            if (a.pool != VK_NULL_HANDLE) vkDestroyQueryPool(st.device, a.pool, nullptr);
        destroyBuffer(r.scratch);
        r = Rays{};
    }
}

namespace projv::gpu {
    using namespace vk;

    RayBoxes createRayBoxes(std::span<const RayBox> boxes, std::span<const uint32_t> groups) {
        State& st = state();
        if (!st.caps.rayQuery || boxes.empty()) return {};
        Rays& r = rays();
        RayBoxesVk b;
        b.count = uint32_t(boxes.size());
        uint64_t grouped = 0;
        for (uint32_t n : groups) grouped += n;
        if (!groups.empty() && grouped != boxes.size()) {
            core::error("vulkan: ray boxes in groups of {} boxes all told, given {}", grouped, boxes.size());
            return {};
        }
        b.groups.assign(groups.begin(), groups.end());
        if (b.groups.empty()) b.groups.push_back(b.count);
        b.boxes = createBuffer(sizeof(VkAabbPositionsKHR) * boxes.size(), BUILD_INPUT, true);
        if (b.boxes.buffer == VK_NULL_HANDLE) return {};
        for (size_t i = 0; i < boxes.size(); i++) {
            const VkAabbPositionsKHR a{boxes[i].minimum.x, boxes[i].minimum.y, boxes[i].minimum.z,
                                       boxes[i].maximum.x, boxes[i].maximum.y, boxes[i].maximum.z};
            std::memcpy(b.boxes.mapped + i * sizeof(a), &a, sizeof(a));
        }
        const std::vector<VkAccelerationStructureGeometryKHR> geometry(b.groups.size(), boxGeometry(addressOf(b.boxes.buffer)));
        const VkAccelerationStructureBuildGeometryInfoKHR info =
            buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, geometry.data(), uint32_t(geometry.size()));
        if (!makeStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizesOf(info, b.groups.data()).accelerationStructureSize,
                           b.storage, b.structure)) {
            destroyBuffer(b.boxes);
            return {};
        }
        b.address = addressOf(b.structure);
        b.alive = true;
        uint32_t id;
        if (!r.freeBoxes.empty()) {
            id = r.freeBoxes.back();
            r.freeBoxes.pop_back();
        } else {
            id = uint32_t(r.boxes.size());
            r.boxes.emplace_back();
        }
        b.generation = r.boxes[id].generation + 1;
        r.boxes[id] = std::move(b);
        return {id};
    }

    RayBoxes createRayBoxes(StorageBuffer source, uint32_t count) {
        State& st = state();
        if (!st.caps.rayQuery || count == 0 || storageBuffer(source) == nullptr) return {};
        if (storageBufferSize(source) < size_t(count) * sizeof(VkAabbPositionsKHR)) {
            core::error("vulkan: ray boxes: {} boxes in a buffer of {} bytes", count, storageBufferSize(source));
            return {};
        }
        Rays& r = rays();
        RayBoxesVk b;
        b.count = count;
        b.groups.push_back(count);
        b.device = true;
        b.source = source;
        const VkAccelerationStructureGeometryKHR geometry = boxGeometry(0);
        VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &geometry, 1);
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
        if (!makeStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizesOf(info, &count).accelerationStructureSize, b.storage,
                           b.structure))
            return {};
        b.address = addressOf(b.structure);
        b.alive = true;
        uint32_t id;
        if (!r.freeBoxes.empty()) {
            id = r.freeBoxes.back();
            r.freeBoxes.pop_back();
        } else {
            id = uint32_t(r.boxes.size());
            r.boxes.emplace_back();
        }
        b.generation = r.boxes[id].generation + 1;
        r.boxes[id] = std::move(b);
        return {id};
    }

    void refreshRayBoxes(RayBoxes handle) {
        Rays& r = rays();
        if (handle.id < r.boxes.size() && r.boxes[handle.id].alive && r.boxes[handle.id].device) r.boxes[handle.id].refresh = true;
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
        Rays& r = rays();
        if (handle.id >= r.scenes.size() || !r.scenes[handle.id].alive) return;
        RaySceneVk& s = r.scenes[handle.id];
        const uint32_t count = uint32_t(instances.size());
        // Made for more than it holds, so a scene that grows by a few is not remade each frame.
        if (count > s.capacity || s.structure == VK_NULL_HANDLE) {
            const uint32_t capacity = std::max<uint32_t>({count + count / 2, 16u, s.capacity});
            dropStructure(s.storage, s.structure);
            for (Buffer& b : s.instances) dropBuffer(b);
            s.storage = {};
            s.structure = VK_NULL_HANDLE;
            s.built = false;
            s.capacity = 0;
            for (Buffer& b : s.instances) b = createBuffer(sizeof(VkAccelerationStructureInstanceKHR) * capacity, BUILD_INPUT, true);
            VkAccelerationStructureGeometryKHR geometry = instanceGeometry(addressOf(s.instances[0].buffer));
            const VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &geometry, 1);
            if (!makeStructure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, sizesOf(info, &capacity).accelerationStructureSize,
                               s.storage, s.structure)) {
                core::error("vulkan: no memory for a ray scene of {} instances", capacity);
                return;
            }
            s.capacity = capacity;
        }
        s.list.assign(instances.begin(), instances.end());
        s.dirty = true;
    }

    void setRayScene(RayScene scene) { state().pendingRayScene = scene; }

    bool rayScenesRead() {
        State& st = state();
        for (const ProgramVk& p : st.programs) {
            if (!p.alive) continue;
            const ShaderVk* vs = p.vertex.id < st.shaders.size() ? &st.shaders[p.vertex.id] : nullptr;
            const ShaderVk* fs = p.fragment.id < st.shaders.size() ? &st.shaders[p.fragment.id] : nullptr;
            if ((vs != nullptr && vs->rayScene) || (fs != nullptr && fs->rayScene)) return true;
        }
        return false;
    }

    void destroy(RayBoxes handle) {
        Rays& r = rays();
        if (handle.id >= r.boxes.size() || !r.boxes[handle.id].alive) return;
        RayBoxesVk& b = r.boxes[handle.id];
        dropStructure(b.storage, b.structure);
        dropBuffer(b.boxes);
        const uint32_t generation = b.generation;
        b = RayBoxesVk{};
        b.generation = generation;
        // A top level naming it must not be read again as it is: each is rebuilt without it at the next frame.
        for (RaySceneVk& s : r.scenes)
            if (s.alive && s.capacity > 0) s.dirty = true;
        const uint32_t id = handle.id;
        deferDestroy([id] { rays().freeBoxes.push_back(id); });
    }

    void destroy(RayScene handle) {
        Rays& r = rays();
        if (handle.id >= r.scenes.size() || !r.scenes[handle.id].alive) return;
        RaySceneVk& s = r.scenes[handle.id];
        dropStructure(s.storage, s.structure);
        for (Buffer& b : s.instances) dropBuffer(b);
        s = RaySceneVk{};
        const uint32_t id = handle.id;
        deferDestroy([id] { rays().freeScenes.push_back(id); });
    }
}
