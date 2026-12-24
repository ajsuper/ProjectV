#pragma once

#include <cstdint>
#include <vector>

#include "sound_rays.h"

// The echo of the place the listener is in (runtime/audio.cpp): rays from the listener bounce from voxel to voxel,
// and each place they land is asked how much of each source reaches it. What light does in a path tracer, for sound:
// the energy that comes back is the true one for matt walls, not a guess from the room's size.
namespace projv::runtime {
    // A place a ray landed, and what sound arriving there counts for at the listener.
    struct SoundEcho {
        core::vec3 at{0.0f}, normal{0.0f};
        core::vec3 weight{0.0f};
    };

    // A job's chunks, found by where they are.
    class SoundSpace {
    public:
        void build(std::vector<SoundVolume> volumes);
        // The first voxel from `from` toward `to`: how far along (0 to 1), its face and its material's.
        struct Hit { float t = 1.0f; core::vec3 normal{0.0f}; core::vec3 absorption{1.0f}; };
        bool cast(core::vec3 from, core::vec3 to, const std::vector<ComponentHandle>& skip, Hit& hit) const;
        // The share of the energy that gets through all that is between.
        core::vec3 through(core::vec3 from, core::vec3 to, const std::vector<ComponentHandle>& skip) const;
        // Asks fn(volume) of those the segment comes near, nearest cells first; stops when it returns false.
        template <typename Fn> void along(core::vec3 from, core::vec3 to, Fn&& fn) const;

        std::vector<SoundVolume> volumes;

    private:
        core::vec3  low{0.0f};
        float       cell = 1.0f;
        core::ivec3 dims{0};
        std::vector<std::vector<uint32_t>> cells;
    };

    struct ReflectionJob {
        core::vec3 ears{0.0f};
        std::vector<ComponentHandle> own;   // the listener's; sorted
        int        rays = 1, bounces = 1;
        float      reach = 1.0f, speedOfSound = 343.0f;
        uint32_t   seed = 0;
        std::vector<SoundVolume> volumes;
        std::vector<SoundPath>   paths;
    };
    // What it found; and what is needed to ask it about a sound that starts before the next (echoOf).
    struct Reflections {
        core::vec3 decay{0.0f};   // seconds to fall 60 dB
        float      delay = 0.0f;  // seconds from hearing a sound beside you to its first echo
        std::vector<SoundHeard> heard;   // bands: amplitude, as Mixer::setSend has it
        std::vector<SoundEcho>  echoes;
        SoundSpace space;
    };

    // The chunks within reach of the listener. Main thread, as gatherSoundVolumes.
    void gatherReflectionVolumes(const Scene& scene, const OcclusionConfig& materials, ReflectionJob& job);
    Reflections traceReflections(ReflectionJob&& job);
    // How loud the echo of a sound at `at` is, asking at most `rays` of the places.
    core::vec3 echoOf(const Reflections& room, core::vec3 at, const std::vector<ComponentHandle>& own, int rays);
}
