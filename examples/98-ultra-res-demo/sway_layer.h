#pragma once
// The plants that move (sway.h), in chunks of their own over every block drawn at full detail; the blocks themselves
// are made without them (World::plantsApart). Each group of plants (sway::Group) is drawn again on its own, whenever a
// worker is free: the groups nearest the camera that have waited longest first, each at the moment it was started. So
// nothing waits for anything else -- a group goes in the frame after it is done -- and the meadow moves as many
// things, each in its own rhythm, rather than all at once. Groups farther than `radius` are drawn once, still.
//
// ULTRA_SWAY=0 turns it all off (the plants back in the blocks, still); ULTRA_SWAY_RADIUS (1.5 m) and
// ULTRA_SWAY_THREADS set how much moves and on how many threads.
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "data_structures/scene.h"
#include "utils/blob_voxels.h"
#include "utils/material.h"
#include "utils/scene_loading.h"
#include "utils/scene_query.h"

#include "sway.h"

namespace ultra::sway {
    class Layer {
    public:
        struct Stats {
            size_t groups = 0, wanted = 0, shown = 0, moving = 0, chunks = 0;
            double updatesPerSecond = 0.0;   // groups drawn again, all of them
            double movingRate = 0.0;         // how often a moving group is drawn again, on average (a second)
            double meanAgeMs = 0.0;          // how old a moving group's pose is when it goes in, on average
            double voxelsPerSecond = 0.0, bytesPerSecond = 0.0;
        };

        Wind wind;
        float radius = 1.5f;   // groups whose middle is within this of the camera move
        float maxHz = 0.0f;    // the most a group is drawn again a second; 0: as often as the workers can
        // Groups further than this are drawn at 2 mm (an eighth of the voxels: they are small on the screen); 0 never.
        float coarseFrom = 0.75f;

        Layer(const World& world, unsigned threads, float groupCell = GROUP_CELL)
            : world_(world), groups_(makeGroups(world, groupCell)), state_(groups_.size()), caches_(groups_.size()) {
            wind.voxel = world.voxel;
            for (uint32_t i = 0; i < uint32_t(groups_.size()); i++) {
                const ivec3 c = groups_[i].cell;
                byCell_[cellKey(c)].push_back(i);
            }
            threads_ = std::max(1u, threads);
            for (unsigned i = 0; i < threads_; i++) workers_.emplace_back([this] { work(); });
        }
        ~Layer() {
            {
                std::lock_guard lock(mutex_);
                quit_ = true;
            }
            wake_.notify_all();
            for (std::thread& t : workers_) t.join();
        }

        size_t groupCount() const { return groups_.size(); }

        // Whether the blow's cone comes near group `g` (its middle within the cone's width and a group's half-size).
        bool blown(const Group& g) const {
            const Blow& b = wind.blow;
            const vec3 rel = g.centre - b.from;
            const float along = glm::dot(rel, b.dir);
            if (along < -0.2f || along > b.range + 0.2f) return false;
            const float r = b.radius + b.spread * std::max(along, 0.0f);
            return glm::length(rel - b.dir * along) < r + 0.5f * GROUP_CELL + 0.15f;
        }

        // Empties every chunk it has drawn (before it is replaced by another layer: the chunks stay in the scene).
        void release(projv::Scene& scene) {
            for (State& s : state_)
                for (size_t c = 0; c < s.components.size(); c++) {
                    const projv::ComponentHandle h = s.components[c];
                    if (h == projv::INVALID_COMPONENT_HANDLE || (c < s.empty.size() && s.empty[c])) continue;
                    projv::utils::replaceChunkTiles(scene, scene.components[h].chunkHandle, {}, CHUNK);
                    if (c < s.empty.size()) s.empty[c] = 1;
                }
        }

        // Each frame, before the scene's flush: what is done goes in, and free workers are given the groups most in
        // need of drawing again.
        void update(projv::Scene& scene, const projv::utils::SceneBlocks& blocks, projv::ComponentHandle paletteFrom, vec3 camera,
                    float time) {
            const auto now = std::chrono::steady_clock::now();
            // Wanted: the groups over the blocks drawn at full detail.
            for (State& s : state_) s.wanted = false;
            for (projv::utils::BlockId id = 0; id < blocks.size(); id++) {
                if (blocks.loadedLod(id) != 0) continue;
                const auto& e = blocks.source(id).entry;
                auto it = byCell_.find(cellKey(ivec3(e.gridX, e.gridY, e.gridZ)));
                if (it == byCell_.end()) continue;
                for (uint32_t g : it->second) state_[g].wanted = true;
            }

            // Done: in, at once.
            std::vector<Done> done;
            {
                std::lock_guard lock(mutex_);
                done.swap(done_);
            }
            for (Done& r : done) {
                State& s = state_[r.group];
                s.busy = false;
                inFlight_--;
                window_.updates++;
                if (!r.still) {
                    window_.moving++;
                    window_.ageMs += std::chrono::duration<double, std::milli>(now - r.started).count();
                }
                if (!s.wanted) continue;
                window_.voxels += r.voxels;
                for (const auto& t : r.tables) window_.bytes += t.texels.size() * 4 + t.materials.size();
                install(scene, paletteFrom, r.group, r.tables);
                s.shown = true;
                s.still = r.still;
            }

            // No longer wanted: emptied (the chunks kept, to be used again).
            for (uint32_t g = 0; g < uint32_t(groups_.size()); g++) {
                State& s = state_[g];
                if (!s.shown || s.wanted || s.busy) continue;
                for (size_t c = 0; c < s.components.size(); c++) {
                    const projv::ComponentHandle h = s.components[c];
                    if (h == projv::INVALID_COMPONENT_HANDLE || (c < s.empty.size() && s.empty[c])) continue;
                    projv::utils::replaceChunkTiles(scene, scene.components[h].chunkHandle, {}, CHUNK);
                    if (c < s.empty.size()) s.empty[c] = 1;
                }
                s.shown = false;
            }

            // Every group that needs drawing and is not out already goes in the queue, most in need first: not drawn yet
            // (nearest first); moving, by how long it has waited over how far it is; left moving outside the radius,
            // drawn still, last. The workers never wait for a frame: a group is out at most once, and back the frame
            // after it is done. The queue is made again each frame, so it follows the camera.
            {
                // What is still queued from last frame, not started, comes back to be ordered again.
                std::lock_guard lock(mutex_);
                for (const Job& j : queue_) {
                    state_[j.group].busy = false;
                    state_[j.group].started = j.before;
                    inFlight_--;
                }
                queue_.clear();
            }
            const size_t free = groups_.size();
            size_t moving = 0;
            if (free > 0) {
                std::vector<std::pair<float, uint32_t>> need;   // (score, group): highest first
                const bool blowing = wind.blow.blowing(time);
                for (uint32_t g = 0; g < uint32_t(groups_.size()); g++) {
                    State& s = state_[g];
                    if (!s.wanted) continue;
                    const float dist = glm::length(groups_[g].centre - camera);
                    const bool inReach = (wind.strength > 0.0f || blowing) && dist < radius;
                    moving += inReach;
                    if (s.busy) continue;
                    // In the blow (its middle near the cone's): first, three times over.
                    const float boost = blowing && blown(groups_[g]) ? 3.0f : 1.0f;
                    if (!s.shown) need.push_back({1e6f - dist, g});
                    else if (inReach && (maxHz <= 0.0f || time - s.started >= 1.0f / maxHz))
                        need.push_back({boost * float(time - s.started) / (0.3f + dist), g});
                    else if (!s.still) need.push_back({1e-3f / (1.0f + dist), g});
                }
                const size_t n = std::min(free, need.size());
                std::partial_sort(need.begin(), need.begin() + ptrdiff_t(n), need.end(), std::greater<>());
                std::vector<Job> jobs;
                for (size_t k = 0; k < n; k++) {
                    const uint32_t g = need[k].second;
                    State& s = state_[g];
                    const bool inReach = (wind.strength > 0.0f || wind.blow.blowing(time)) && glm::length(groups_[g].centre - camera) < radius;
                    // Its detail by how far it is, a little either way of coarseFrom kept as it was (no flicking to and fro).
                    const float dist = glm::length(groups_[g].centre - camera);
                    if (coarseFrom <= 0.0f) s.lod = 0;
                    else if (dist > coarseFrom + 0.05f) s.lod = 1;
                    else if (dist < coarseFrom - 0.05f) s.lod = 0;
                    jobs.push_back({g, !inReach, time, wind, now, s.started, s.lod});
                    s.busy = true;
                    s.started = time;
                    inFlight_++;
                }
                if (!jobs.empty()) {
                    {
                        std::lock_guard lock(mutex_);
                        for (Job& j : jobs) queue_.push_back(j);
                    }
                    wake_.notify_all();
                }
            } else {
                for (uint32_t g = 0; g < uint32_t(groups_.size()); g++)
                    moving += state_[g].wanted && wind.strength > 0.0f && glm::length(groups_[g].centre - camera) < radius;
            }

            // The stats, over the last second.
            const double windowS = std::chrono::duration<double>(now - window_.start).count();
            if (windowS >= 1.0) {
                stats_.updatesPerSecond = window_.updates / windowS;
                stats_.movingRate = moving ? window_.moving / windowS / double(moving) : 0.0;
                stats_.meanAgeMs = window_.moving ? window_.ageMs / double(window_.moving) : 0.0;
                stats_.voxelsPerSecond = double(window_.voxels) / windowS;
                stats_.bytesPerSecond = double(window_.bytes) / windowS;
                window_ = Window{};
                window_.start = now;
                stats_.groups = groups_.size();
                stats_.wanted = stats_.shown = stats_.chunks = 0;
                for (const State& s : state_) {
                    stats_.wanted += s.wanted;
                    stats_.shown += s.shown;
                    for (projv::ComponentHandle h : s.components) stats_.chunks += h != projv::INVALID_COMPONENT_HANDLE;
                }
            }
            stats_.moving = moving;
        }

        const Stats& stats() const { return stats_; }

    private:
        struct State {
            std::vector<projv::ComponentHandle> components;   // per chunk; INVALID until it first holds something
            std::vector<uint8_t> empty;                       // per chunk: what it holds now is nothing
            bool wanted = false, shown = false, busy = false, still = true;
            uint32_t lod = 0;   // the detail it is drawn at next (buildGroup)
            float started = -1e9f;   // the moment its last drawing was of
        };
        struct Job {
            uint32_t group;
            bool still;
            float time;
            Wind wind;
            std::chrono::steady_clock::time_point started;
            float before;   // the group's last moment, put back if the job is taken back unstarted
            uint32_t lod;
        };
        struct Done {
            uint32_t group;
            bool still;
            std::vector<projv::utils::TileTable> tables;
            uint64_t voxels;
            std::chrono::steady_clock::time_point started;
        };
        struct Window {
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            uint64_t updates = 0, moving = 0, voxels = 0, bytes = 0;
            double ageMs = 0.0;
        };

        static uint64_t cellKey(ivec3 c) { return uint64_t(uint32_t(c.x)) | uint64_t(uint32_t(c.y)) << 21 | uint64_t(uint32_t(c.z)) << 42; }

        void install(projv::Scene& scene, projv::ComponentHandle paletteFrom, uint32_t g, std::vector<projv::utils::TileTable>& tables) {
            State& s = state_[g];
            const Group& group = groups_[g];
            s.components.resize(tables.size(), projv::INVALID_COMPONENT_HANDLE);
            for (size_t c = 0; c < tables.size(); c++) {
                projv::ComponentHandle& h = s.components[c];
                if (h == projv::INVALID_COMPONENT_HANDLE) {
                    if (tables[c].texels.empty()) continue;   // never held anything: no chunk yet
                    const ivec3 chunk(int(c % size_t(group.chunks.x)), int((c / size_t(group.chunks.x)) % size_t(group.chunks.y)),
                                      int(c / (size_t(group.chunks.x) * size_t(group.chunks.y))));
                    h = makeComponent(scene, paletteFrom, group.origin + chunk * int(CHUNK));
                }
                // Empty and already empty: nothing to send (a group's box often spans a second chunk its plants rarely reach).
                const bool empty = tables[c].texels.empty();
                if (s.empty.size() <= c) s.empty.resize(group.chunkCount(), 0);
                if (empty && s.empty[c]) continue;
                s.empty[c] = empty;
                const uint32_t res = tables[c].resolution ? tables[c].resolution : CHUNK;
                projv::utils::replaceChunkTiles(scene, scene.components[h].chunkHandle, std::move(tables[c]), res);
            }
        }

        projv::ComponentHandle makeComponent(projv::Scene& scene, projv::ComponentHandle paletteFrom, ivec3 corner) {
            namespace u = projv::utils;
            // Made at addComponent's most (256) and given its 1024^3 table by replaceChunkTiles, as the loader's blocks are.
            const projv::ComponentHandle h = u::addComponent(scene, projv::ComponentKind::Chunk, "sway", projv::INVALID_COMPONENT_HANDLE,
                                                             std::min(CHUNK, 256u), world_.voxel);
            // The diorama's palette, slot for slot.
            const std::vector<projv::Material> palette = scene.components[paletteFrom].materialPalette;
            for (size_t slot = 0; slot < palette.size(); slot++) {
                const projv::Material& m = palette[slot];
                if (slot > 0) u::addMaterial(scene, h, "", m.packedColor);
                u::setMaterialProperties(scene, h, uint8_t(slot), m.packedColor, m.packedSurface, m.packedExtra);
            }
            // Its size is set when it is made (voxelScale x 256): a 1024^3 table in it is drawn at a quarter size unless the
            // chunk is told how big it is. setComponentTransform then works the drawn scale out from it.
            scene.chunks[scene.components[h].chunkHandle].nativeScale = world_.voxel * float(CHUNK);
            u::setComponentTransform(scene, h, world_.origin + vec3(corner) * world_.voxel, projv::core::quat(1.0f, 0.0f, 0.0f, 0.0f), 1.0f);
            return h;
        }

        void work() {
            for (;;) {
                Job job;
                {
                    std::unique_lock lock(mutex_);
                    wake_.wait(lock, [&] { return quit_ || !queue_.empty(); });
                    if (quit_) return;
                    job = queue_.front();
                    queue_.pop_front();
                }
                Done r{job.group, job.still, {}, 0, job.started};
                // The group's leaf cache is this worker's while the group is out (one job a group at a time).
                r.tables = buildGroup(world_, groups_[job.group], job.wind, job.time, job.still, &caches_[job.group][job.lod], &r.voxels,
                                      nullptr, job.lod);
                std::lock_guard lock(mutex_);
                done_.push_back(std::move(r));
            }
        }

        World world_;
        const std::vector<Group> groups_;   // never changed: the workers read it
        std::vector<State> state_;          // the main thread's
        std::vector<std::array<LeafCache, 2>> caches_;   // per group and lod: the worker's that has it
        std::unordered_map<uint64_t, std::vector<uint32_t>> byCell_;
        size_t inFlight_ = 0;
        unsigned threads_ = 1;
        Window window_;
        Stats stats_;

        std::vector<std::thread> workers_;
        std::mutex mutex_;
        std::condition_variable wake_;
        bool quit_ = false;
        std::deque<Job> queue_;
        std::vector<Done> done_;
    };
}
