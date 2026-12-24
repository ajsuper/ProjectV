#include "sound_reflections.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

#include "utils/blob_voxels.h"
#include "utils/tile_collision.h"

namespace projv::runtime {
    namespace {
        constexpr float PI = 3.14159265f;

        // Its own numbers: a job's answer is the same wherever it runs.
        struct Dice {
            uint32_t state;
            float operator()() {
                state = state * 747796405u + 2891336453u;
                uint32_t word = ((state >> ((state >> 28) + 4)) ^ state) * 277803737u;
                return float(((word >> 22) ^ word) >> 8) / 16777216.0f;
            }
        };

        core::vec3 scattered(core::vec3 normal, Dice& dice) {   // as likely as the cosine: off a matt wall
            const float turn = 2.0f * PI * dice(), up = 1.0f - 2.0f * dice();
            const float out = std::sqrt(std::max(1.0f - up * up, 0.0f));
            const core::vec3 way = normal + core::vec3(out * std::cos(turn), out * std::sin(turn), up);
            const float length = glm::length(way);
            return length > 1e-3f ? way / length : normal;
        }

        // Where a segment is within a box, 0 to 1.
        bool crosses(core::vec3 from, core::vec3 along, core::vec3 low, core::vec3 high, float& t0, float& t1) {
            t0 = 0.0f;
            t1 = 1.0f;
            for (int axis = 0; axis < 3; axis++) {
                if (std::abs(along[axis]) < 1e-9f) {
                    if (from[axis] < low[axis] || from[axis] > high[axis]) return false;
                    continue;
                }
                const float a = (low[axis] - from[axis]) / along[axis], b = (high[axis] - from[axis]) / along[axis];
                t0 = std::max(t0, std::min(a, b));
                t1 = std::min(t1, std::max(a, b));
            }
            return t0 <= t1;
        }

        std::shared_ptr<const SoundMaterials> materialsOf(const Scene& scene, ComponentHandle component, const OcclusionConfig& config) {
            auto made = std::make_shared<SoundMaterials>();
            made->loss.assign(256, config.otherwise.lossPerMetre);
            made->absorption.assign(256, config.otherwise.absorption);
            if (size_t(component) < scene.components.size()) {
                const auto& palette = scene.components[component].materialPalette;
                for (size_t slot = 0; slot < palette.size() && slot < 256; slot++)
                    if (auto found = config.materials.find(palette[slot].physics); found != config.materials.end()) {
                        made->loss[slot] = found->second.lossPerMetre;
                        made->absorption[slot] = found->second.absorption;
                    }
            }
            for (core::vec3& a : made->absorption) a = glm::clamp(a, core::vec3(0.0f), core::vec3(1.0f));
            return made;
        }
    }

    void SoundSpace::build(std::vector<SoundVolume> all) {
        volumes = std::move(all);
        cells.clear();
        dims = core::ivec3(0);
        if (volumes.empty()) return;
        core::vec3 high(-std::numeric_limits<float>::infinity());
        low = -high;
        float size = 0.0f;
        for (const SoundVolume& v : volumes) {
            low = glm::min(low, v.middle - v.reach);
            high = glm::max(high, v.middle + v.reach);
            size += 2.0f * v.reach / 1.7321f / float(volumes.size());
        }
        const core::vec3 extent = high - low;
        cell = std::max({size, std::max({extent.x, extent.y, extent.z}) / 48.0f, 1e-3f});
        dims = core::ivec3(glm::floor(extent / cell)) + 1;
        cells.resize(size_t(dims.x) * size_t(dims.y) * size_t(dims.z));
        for (uint32_t i = 0; i < volumes.size(); i++) {
            // The box about it as it is turned.
            const SoundVolume& v = volumes[i];
            const float half = v.reach / 1.7321f;
            core::vec3 about(0.0f);
            for (int axis = 0; axis < 3; axis++)
                for (int own = 0; own < 3; own++) about[axis] += std::abs(v.toLocal[axis][own]) * half;
            const core::ivec3 a = glm::clamp(core::ivec3(glm::floor((v.middle - about - low) / cell)), core::ivec3(0), dims - 1);
            const core::ivec3 b = glm::clamp(core::ivec3(glm::floor((v.middle + about - low) / cell)), core::ivec3(0), dims - 1);
            for (int z = a.z; z <= b.z; z++)
                for (int y = a.y; y <= b.y; y++)
                    for (int x = a.x; x <= b.x; x++) cells[size_t(x + dims.x * (y + dims.y * z))].push_back(i);
        }
    }

    template <typename Fn>
    void SoundSpace::along(core::vec3 from, core::vec3 to, Fn&& fn) const {
        if (cells.empty()) return;
        const core::vec3 way = to - from;
        float t, last;
        if (!crosses(from, way, low, low + core::vec3(dims) * cell, t, last)) return;
        core::ivec3 at = glm::clamp(core::ivec3(glm::floor((from + way * t - low) / cell)), core::ivec3(0), dims - 1);
        core::vec3 next(std::numeric_limits<float>::infinity()), step = next;
        for (int axis = 0; axis < 3; axis++)
            if (std::abs(way[axis]) > 1e-9f) {
                step[axis] = cell / std::abs(way[axis]);
                next[axis] = (low[axis] + float(at[axis] + (way[axis] > 0.0f)) * cell - from[axis]) / way[axis];
            }
        for (;;) {
            const float leaves = std::min({next.x, next.y, next.z});
            if (!fn(cells[size_t(at.x + dims.x * (at.y + dims.y * at.z))], leaves) || leaves >= last) return;
            const int axis = next.x <= next.y && next.x <= next.z ? 0 : next.y <= next.z ? 1 : 2;
            at[axis] += way[axis] > 0.0f ? 1 : -1;
            if (at[axis] < 0 || at[axis] >= dims[axis]) return;
            next[axis] += step[axis];
        }
    }

    bool SoundSpace::cast(core::vec3 from, core::vec3 to, const std::vector<ComponentHandle>& skip, Hit& hit) const {
        const core::vec3 way = to - from;
        bool found = false;
        hit.t = 1.0f;
        along(from, to, [&](const std::vector<uint32_t>& here, float leaves) {
            for (uint32_t index : here) {
                const SoundVolume& v = volumes[index];
                if (std::binary_search(skip.begin(), skip.end(), v.component)) continue;
                const core::vec3 o = v.toLocal * (from - v.corner) / v.voxel, d = v.toLocal * way / v.voxel;
                float in, out;
                if (!crosses(o, d, core::vec3(0.0f), core::vec3(float(v.tiles->resolution)), in, out) || in >= hit.t) continue;
                utils::TileRayHit voxel;
                if (!utils::tileTableRaycast(*v.tiles, v.layout, o, d, hit.t, voxel) || voxel.t >= hit.t) continue;
                found = true;
                hit.t = voxel.t;
                hit.normal = glm::transpose(v.toLocal) * core::vec3(voxel.normal);
                uint8_t slot = 0;
                utils::tileTableVoxel(*v.tiles, voxel.voxel, &slot);
                hit.absorption = v.materials->absorption[slot];
            }
            return hit.t > leaves;   // nothing further on is nearer
        });
        return found;
    }

    core::vec3 SoundSpace::through(core::vec3 from, core::vec3 to, const std::vector<ComponentHandle>& skip) const {
        const core::vec3 way = to - from;
        const float length = glm::length(way);
        core::vec3 decibels(0.0f);
        // A volume is in every cell it touches: counted in the first.
        thread_local std::vector<uint32_t> done;
        done.clear();
        along(from, to, [&](const std::vector<uint32_t>& here, float) {
            for (uint32_t index : here) {
                const SoundVolume& v = volumes[index];
                if (std::find(done.begin(), done.end(), index) != done.end()) continue;
                done.push_back(index);
                if (std::binary_search(skip.begin(), skip.end(), v.component)) continue;
                const core::vec3 o = v.toLocal * (from - v.corner) / v.voxel, d = v.toLocal * way / v.voxel;
                float in, out;
                if (!crosses(o, d, core::vec3(0.0f), core::vec3(float(v.tiles->resolution)), in, out)) continue;
                utils::tileRaySpans(*v.tiles, v.layout, o, d, 1.0f, [&](uint8_t slot, float t0, float t1) {
                    decibels += v.materials->loss[slot] * ((t1 - t0) * length);
                });
            }
            return decibels.x < 60.0f || decibels.y < 60.0f || decibels.z < 60.0f;
        });
        return glm::pow(core::vec3(10.0f), decibels / -10.0f);
    }

    namespace {
        // The energy one place's share of a source at `at` brings to the listener.
        core::vec3 broughtBy(const SoundSpace& space, const SoundEcho& echo, core::vec3 at, const std::vector<ComponentHandle>& own) {
            const core::vec3 toward = at - echo.at;
            const float squared = glm::dot(toward, toward), distance = std::sqrt(squared);
            if (!(distance > 1e-4f)) return core::vec3(0.0f);
            const float facing = glm::dot(toward, echo.normal) / distance;
            if (facing <= 0.0f) return core::vec3(0.0f);
            // A source is not a point: within a quarter of a metre it is no louder.
            return echo.weight * (facing / std::max(squared, 0.0625f)) * space.through(echo.at, at, own);
        }
    }

    void gatherReflectionVolumes(const Scene& scene, const OcclusionConfig& config, ReflectionJob& job) {
        std::unordered_map<ComponentHandle, std::shared_ptr<const SoundMaterials>> materials;
        auto add = [&](ChunkHandle handle, ComponentHandle component) {
            if (size_t(handle) >= scene.chunks.size()) return;
            const Chunk& chunk = scene.chunks[handle];
            if (!chunk.alive || chunk.header.scale <= 0.0f || chunk.geometryPoolIndex < 0 ||
                size_t(chunk.geometryPoolIndex) >= scene.geometryPool.size())
                return;
            SoundVolume volume;
            const float half = chunk.header.scale * 0.5f;
            volume.reach = half * 1.7321f;
            volume.middle = chunk.header.position + chunk.header.rotation * core::vec3(half);
            if (glm::distance(volume.middle, job.ears) > job.reach + volume.reach) return;
            volume.tiles = utils::shareBlobTiles(scene.geometryPool[chunk.geometryPoolIndex]);
            if (!volume.tiles || volume.tiles->texels.empty() || volume.tiles->resolution == 0) return;
            volume.layout = utils::tileTableLayout(*volume.tiles);
            volume.corner = chunk.header.position;
            volume.toLocal = glm::transpose(glm::mat3_cast(chunk.header.rotation));
            volume.voxel = chunk.header.scale / float(volume.tiles->resolution);
            volume.component = component;
            auto& made = materials[component];
            if (!made) made = materialsOf(scene, component, config);
            volume.materials = made;
            job.volumes.push_back(std::move(volume));
        };
        for (ChunkHandle handle : scene.looseChunks)
            if (size_t(handle) < scene.chunks.size()) add(handle, scene.chunks[handle].componentHandle);
        for (const SceneGrid& grid : scene.grids) {
            if (!grid.rendered || !(grid.cellSize > 0.0f) || grid.cellToChunk.empty()) continue;
            const core::vec3 at = glm::transpose(glm::mat3_cast(grid.rotation)) * (job.ears - grid.origin) / grid.cellSize;
            const float cells = job.reach / grid.cellSize;
            const core::ivec3 low = glm::max(core::ivec3(glm::floor(at - cells)), core::ivec3(0));
            const core::ivec3 high = glm::min(core::ivec3(glm::floor(at + cells)), grid.dims - 1);
            for (int z = low.z; z <= high.z; z++)
                for (int y = low.y; y <= high.y; y++)
                    for (int x = low.x; x <= high.x; x++) {
                        const size_t index = size_t(x) + size_t(grid.dims.x) * (size_t(y) + size_t(grid.dims.y) * size_t(z));
                        if (index < grid.cellToChunk.size() && grid.cellToChunk[index] >= 0) add(ChunkHandle(grid.cellToChunk[index]), grid.componentHandle);
                    }
        }
    }

    Reflections traceReflections(ReflectionJob&& job) {
        Reflections found;
        found.space.build(std::move(job.volumes));
        const int rays = std::max(job.rays, 1), bounces = std::max(job.bounces, 1);
        Dice dice{job.seed * 2654435769u + 1u};
        // Evenly about the listener, turned another way each time.
        const float turned = 2.0f * PI * dice(), shifted = dice();
        core::vec3 lasting(0.0f), left(0.0f);   // metres times the energy still going, and what is at the end
        float first = 0.0f;
        int landed = 0;
        std::vector<size_t> ends;   // the last places of rays still going
        for (int i = 0; i < rays; i++) {
            const float up = 1.0f - 2.0f * (float(i) + shifted) / float(rays), out = std::sqrt(std::max(1.0f - up * up, 0.0f));
            const float turn = turned + float(i) * 2.3999632f;
            core::vec3 from = job.ears, way(out * std::cos(turn), up, out * std::sin(turn));
            core::vec3 energy(1.0f);
            for (int bounce = 0; bounce < bounces; bounce++) {
                SoundSpace::Hit hit;
                if (!found.space.cast(from, from + way * job.reach, job.own, hit) || hit.normal == core::vec3(0.0f)) {
                    energy = core::vec3(0.0f);   // away, or the listener is in a wall
                    break;
                }
                const float metres = hit.t * job.reach;
                lasting += energy * metres;
                if (bounce == 0) {
                    first += metres;
                    landed++;
                }
                from = from + way * metres + hit.normal * 1e-3f;
                energy *= core::vec3(1.0f) - hit.absorption;
                if (std::max({energy.x, energy.y, energy.z}) < 1e-4f) {
                    energy = core::vec3(0.0f);
                    break;
                }
                // 4 pi of directions shared among the rays; what lands goes out over a half sphere (pi).
                found.echoes.push_back({from, hit.normal, energy * (4.0f / float(rays))});
                way = scattered(hit.normal, dice);
            }
            left += energy;
            if (energy != core::vec3(0.0f)) ends.push_back(found.echoes.size() - 1);
        }
        // Those would go on, each bounce keeping what one has on the whole: all of the rest, from where they are.
        core::vec3 rest(1.0f);
        for (int b = 0; b < 3; b++) rest[b] = 1.0f / (1.0f - std::min(std::pow(left[b] / float(rays), 1.0f / float(bounces)), 0.995f));
        for (size_t end : ends) found.echoes[end].weight *= rest;
        // Falling evenly, the energy left at the end lasts as long again as it did from the start.
        for (int b = 0; b < 3; b++) {
            const float share = 1.0f - left[b] / float(rays);
            const float metres = share > 1e-3f ? lasting[b] / float(rays) / share : 1e6f;
            found.decay[b] = std::min(13.8155f * metres / job.speedOfSound, 30.0f);
        }
        if (landed) found.delay = 2.0f * first / float(landed) / job.speedOfSound;

        for (const SoundPath& path : job.paths) {
            core::vec3 energy(0.0f);
            for (const SoundEcho& echo : found.echoes) energy += broughtBy(found.space, echo, path.at, path.own);
            found.heard.push_back({path.entity, path.voice, glm::sqrt(energy)});
        }
        return found;
    }

    core::vec3 echoOf(const Reflections& room, core::vec3 at, const std::vector<ComponentHandle>& own, int rays) {
        if (room.echoes.empty() || rays < 1) return core::vec3(0.0f);
        const size_t step = std::max((room.echoes.size() + size_t(rays) - 1) / size_t(rays), size_t(1));
        core::vec3 energy(0.0f);
        size_t asked = 0;
        for (size_t i = 0; i < room.echoes.size(); i += step, asked++) energy += broughtBy(room.space, room.echoes[i], at, own);
        return glm::sqrt(energy * (float(room.echoes.size()) / float(asked)));
    }
}
