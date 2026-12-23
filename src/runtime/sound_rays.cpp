#include "sound_rays.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

#include "utils/blob_voxels.h"
#include "utils/tile_collision.h"

namespace projv::runtime {
    namespace {
        float distanceToSegment(core::vec3 point, core::vec3 a, core::vec3 b) {
            const core::vec3 along = b - a;
            const float length2 = glm::dot(along, along);
            const float t = length2 > 0.0f ? glm::clamp(glm::dot(point - a, along) / length2, 0.0f, 1.0f) : 0.0f;
            return glm::distance(point, a + along * t);
        }

        std::shared_ptr<const std::vector<core::vec3>> lossOf(const Scene& scene, ComponentHandle component,
                                                              const OcclusionConfig& config) {
            auto loss = std::make_shared<std::vector<core::vec3>>(256, config.otherwise.lossPerMetre);
            if (size_t(component) >= scene.components.size()) return loss;
            const auto& palette = scene.components[component].materialPalette;
            for (size_t slot = 0; slot < palette.size() && slot < loss->size(); slot++) {
                auto found = config.materials.find(palette[slot].physics);
                if (found != config.materials.end()) (*loss)[slot] = found->second.lossPerMetre;
            }
            return loss;
        }
    }

    void gatherSoundVolumes(const Scene& scene, const OcclusionConfig& config, const SoundPath& path, SoundJob& job) {
        auto add = [&](ChunkHandle handle, ComponentHandle component) {
            if (size_t(handle) >= scene.chunks.size()) return;
            const Chunk& chunk = scene.chunks[handle];
            if (!chunk.alive || chunk.header.scale <= 0.0f || chunk.geometryPoolIndex < 0 ||
                size_t(chunk.geometryPoolIndex) >= scene.geometryPool.size())
                return;
            const float half = chunk.header.scale * 0.5f;
            const core::vec3 middle = chunk.header.position + chunk.header.rotation * core::vec3(half);
            if (distanceToSegment(middle, job.ears, path.at) > half * 1.7321f + path.radius) return;
            SoundVolume volume;
            volume.tiles = utils::shareBlobTiles(scene.geometryPool[chunk.geometryPoolIndex]);
            if (!volume.tiles || volume.tiles->texels.empty() || volume.tiles->resolution == 0) return;
            // Two sources behind one wall share it.
            for (const SoundVolume& other : job.volumes)
                if (other.tiles == volume.tiles && other.corner == chunk.header.position && other.component == component) return;
            volume.layout = utils::tileTableLayout(*volume.tiles);
            volume.corner = chunk.header.position;
            volume.middle = middle;
            volume.reach = half * 1.7321f;
            volume.toLocal = glm::transpose(glm::mat3_cast(chunk.header.rotation));
            volume.voxel = chunk.header.scale / float(volume.tiles->resolution);
            volume.component = component;
            for (const SoundVolume& other : job.volumes)
                if (other.component == component) { volume.loss = other.loss; break; }
            if (!volume.loss) volume.loss = lossOf(scene, component, config);
            job.volumes.push_back(std::move(volume));
        };

        for (ChunkHandle handle : scene.looseChunks)
            if (size_t(handle) < scene.chunks.size()) add(handle, scene.chunks[handle].componentHandle);

        // A grid's cells near the path, walked along it: a grid can be a whole world.
        std::unordered_set<int64_t> seen;
        for (const SceneGrid& grid : scene.grids) {
            if (!grid.rendered || !(grid.cellSize > 0.0f) || grid.cellToChunk.empty()) continue;
            const core::mat3 toGrid = glm::transpose(glm::mat3_cast(grid.rotation));
            const core::vec3 a = toGrid * (job.ears - grid.origin) / grid.cellSize, b = toGrid * (path.at - grid.origin) / grid.cellSize;
            // Only the part of the path within the grid, padded.
            const float pad = path.radius / grid.cellSize + 1.0f;
            float t0 = 0.0f, t1 = 1.0f;
            for (int axis = 0; axis < 3; axis++) {
                const float low = -pad, high = float(grid.dims[axis]) + pad, d = b[axis] - a[axis];
                if (std::abs(d) < 1e-6f) {
                    if (a[axis] < low || a[axis] > high) t1 = -1.0f;
                    continue;
                }
                const float in = (low - a[axis]) / d, out = (high - a[axis]) / d;
                t0 = std::max(t0, std::min(in, out));
                t1 = std::min(t1, std::max(in, out));
            }
            if (t0 > t1) continue;
            seen.clear();
            const int steps = int(std::ceil(glm::distance(a, b) * (t1 - t0))) + 1, reach = int(std::ceil(pad));
            for (int i = 0; i <= steps; i++) {
                const core::ivec3 cell(glm::floor(a + (b - a) * (t0 + (t1 - t0) * float(i) / float(steps))));
                const core::ivec3 low = glm::max(cell - reach, core::ivec3(0)), high = glm::min(cell + reach, grid.dims - 1);
                for (int z = low.z; z <= high.z; z++)
                    for (int y = low.y; y <= high.y; y++)
                        for (int x = low.x; x <= high.x; x++) {
                            const int64_t index = x + int64_t(grid.dims.x) * (y + int64_t(grid.dims.y) * z);
                            if (size_t(index) < grid.cellToChunk.size() && seen.insert(index).second)
                                add(grid.cellToChunk[size_t(index)], grid.componentHandle);
                        }
            }
        }
    }

    SoundResult traceSound(const SoundJob& job) {
        SoundResult result;
        const int rays = std::max(job.rays, 1);
        std::vector<const SoundVolume*> inWay;
        for (const SoundPath& path : job.paths) {
            const core::vec3 toward = path.at - job.ears;
            const float distance = glm::length(toward);
            core::vec3 sum(0.0f);
            // The chunks this path comes near, of all the job's.
            inWay.clear();
            for (const SoundVolume& volume : job.volumes)
                if (distanceToSegment(volume.middle, job.ears, path.at) <= volume.reach + path.radius &&
                    !std::binary_search(path.own.begin(), path.own.end(), volume.component))
                    inWay.push_back(&volume);
            // Ends spread over a disc about the source, facing the listener, evenly and always the same way.
            const core::vec3 ahead = distance > 1e-4f ? toward / distance : core::vec3(0.0f, 0.0f, 1.0f);
            const core::vec3 side = glm::normalize(glm::cross(ahead, std::abs(ahead.y) < 0.9f ? core::vec3(0, 1, 0) : core::vec3(1, 0, 0)));
            const core::vec3 over = glm::cross(side, ahead);
            for (int i = 0; i < rays; i++) {
                const float out = rays == 1 ? 0.0f : path.radius * std::sqrt((float(i) + 0.5f) / float(rays));
                const float turn = float(i) * 2.3999632f;
                const core::vec3 end = path.at + (side * std::cos(turn) + over * std::sin(turn)) * out;
                const core::vec3 ray = end - job.ears;
                const float length = glm::length(ray);
                core::vec3 decibels(0.0f);
                for (const SoundVolume* one : inWay) {
                    const SoundVolume& volume = *one;
                    if (distanceToSegment(volume.middle, job.ears, end) > volume.reach) continue;
                    utils::tileRaySpans(*volume.tiles, volume.layout, volume.toLocal * (job.ears - volume.corner) / volume.voxel,
                                        volume.toLocal * ray / volume.voxel, 1.0f, [&](uint8_t slot, float t0, float t1) {
                        decibels += (*volume.loss)[slot] * ((t1 - t0) * length);
                    });
                }
                const core::vec3 through = glm::pow(core::vec3(10.0f), decibels / -20.0f);
                sum += through;
                result.rays.push_back({path.entity, job.ears, end, through});
            }
            result.heard.push_back({path.entity, path.voice, sum / float(rays)});
        }
        return result;
    }

    SoundTracer::SoundTracer() : thread([this] { run(); }) {}
    SoundTracer::~SoundTracer() {
        {
            std::lock_guard lock(mutex);
            quit = true;
        }
        wake.notify_one();
        thread.join();
    }
    bool SoundTracer::idle() {
        std::lock_guard lock(mutex);
        return !busy && !result;
    }
    void SoundTracer::start(SoundJob next) {
        {
            std::lock_guard lock(mutex);
            job = std::move(next);
            busy = true;
        }
        wake.notify_one();
    }
    std::optional<SoundResult> SoundTracer::take() {
        std::lock_guard lock(mutex);
        return std::exchange(result, std::nullopt);
    }
    void SoundTracer::run() {
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [this] { return quit || job; });
            if (quit) return;
            SoundJob now = std::move(*job);
            job.reset();
            lock.unlock();
            SoundResult traced = traceSound(now);
            traced.held = std::move(now.volumes);
            lock.lock();
            result = std::move(traced);
            busy = false;
        }
    }
}
