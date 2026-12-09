#ifndef PROJV_EXAMPLES_SHARED_SCENE_REBUILT_H
#define PROJV_EXAMPLES_SHARED_SCENE_REBUILT_H

// Whether the scene's GPU data in `world.ctx()` was rebuilt since `renderer` last asked: a new
// GPUData::generation (graphics/scene_gpu.h replaces it when a world closes or opens). The film and
// restir-pt drivers ask in upload and start every history over when it was -- accumulation, reservoirs,
// probes: what they hold describes a scene that is gone. False the first time a renderer asks (its
// own first frame restarts it), and with no world or GPUData.

#include <cstdint>
#include <map>

#include "core/world.h"
#include "data_structures/gpuData.h"

namespace projv_examples {
    inline bool sceneRebuilt(const void* renderer, projv::World* world) {
        if (!world) return false;
        const projv::GPUData* gpu = world->ctx().find<projv::GPUData>();
        if (!gpu) return false;
        static std::map<const void*, uint64_t> seen;   // by renderer: the gallery and a headset draw several
        auto [it, firstAsk] = seen.try_emplace(renderer, gpu->generation);
        if (firstAsk || it->second == gpu->generation) return false;
        it->second = gpu->generation;
        return true;
    }
}

#endif
