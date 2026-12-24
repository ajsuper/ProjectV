#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "core/math.h"
#include "data_structures/scene.h"
#include "runtime/audio.h"
#include "utils/tile_table.h"

// What walls let through (runtime/audio.cpp): rays from the listener to about each source, through the voxels
// between. The tracing reads only what the job holds, so a worker may do it while the Scene is edited: a chunk's
// table is shared (utils::shareBlobTiles), and an edit made meanwhile is made to a copy.
namespace projv::runtime {
    // One chunk that may be in the way.
    struct SoundVolume {
        std::shared_ptr<const utils::TileTable> tiles;
        utils::TileLayout layout;
        core::vec3      corner{0.0f}, middle{0.0f};
        float           reach = 0.0f;    // from the middle to a corner
        core::mat3      toLocal{1.0f};   // from the world's axes to the chunk's
        float           voxel = 1.0f;    // metres
        ComponentHandle component = INVALID_COMPONENT_HANDLE;
        std::shared_ptr<const std::vector<core::vec3>> loss;   // decibels a metre, by palette slot
    };

    struct SoundPath {
        Entity             entity = NullEntity;
        audio::VoiceHandle voice;
        core::vec3         at{0.0f};
        float              radius = 0.0f;
        std::vector<ComponentHandle> own;   // the source's voxels, which are not in its way; sorted
    };

    struct SoundJob {
        core::vec3 ears{0.0f};
        int        rays = 1;
        std::vector<SoundVolume> volumes;
        std::vector<SoundPath>   paths;
    };

    struct SoundHeard {
        Entity             entity = NullEntity;
        audio::VoiceHandle voice;
        core::vec3         bands{1.0f};
    };
    struct SoundResult {
        std::vector<SoundHeard> heard;
        std::vector<SoundRay>   rays;
        // The job's tables, given back: only the main thread may let go of one, since an edit there asks whether
        // anyone else holds it (its use_count, which orders nothing between threads).
        std::vector<SoundVolume> held;
    };

    // Adds the scene's chunks near `path` to the job: what is drawn, and what is loaded. Main thread.
    void gatherSoundVolumes(const Scene& scene, const OcclusionConfig& config, const SoundPath& path, SoundJob& job);
    SoundResult traceSound(const SoundJob& job);

    // One thread, one job at a time.
    class SoundTracer {
    public:
        SoundTracer();
        ~SoundTracer();
        bool idle();                          // and its last result taken
        void start(SoundJob job);             // only when idle
        std::optional<SoundResult> take();    // the result, once it is there

    private:
        void run();
        std::mutex mutex;
        std::condition_variable wake;
        std::optional<SoundJob> job;
        std::optional<SoundResult> result;
        bool busy = false, quit = false;
        std::thread thread;   // last: it uses the rest
    };
}
