#ifndef PROJECTV_RUNTIME_AUDIO_H
#define PROJECTV_RUNTIME_AUDIO_H

#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "audio/mixer.h"
#include "core/application.h"
#include "core/world.h"
#include "runtime/entities.h"

// Sound in the world: entities that make it, and the one that hears it, over audio::Mixer.
//
//     runtime::installAudio(app);
//     app.world.emplace<AudioSource>(speaker, AudioSource{.clip = "song.ogg", .loop = true});
//     runtime::playSound(app.world, "clank.wav", {.position = where});
//
// Each frame, late in PostUpdate, every source is heard from where its entity is, by the AudioListener or, with none,
// the CameraView in world.ctx(). Audio only reads the simulation: nothing here feeds a step.
//
// Built with PROJV_BUILD_AUDIO (PROJV_AUDIO defined). Main thread only. Plan: docs/plans/audio.md.
namespace projv {
    // A sound an entity with a Transform makes, saved in entities.json as "audio.source".
    //
    // `gain`, `offset`, `doppler`, `occluded`, `radius` and `playing` are read every frame. The rest is read when it starts playing, and a
    // change of `clip` starts it again.
    struct AudioSource {
        std::string clip;                  // the file; AudioConfig::folder says from where
        float       gain = 1.0f;
        float       referenceDistance = 1.0f;   // metres: full volume within it, then one over the distance
        bool        loop = false;
        bool        stream = false;        // read as it plays (audio::ClipParams::stream): music
        // Set it to start or stop. A clip that is not looped sets it false at its end.
        bool        playing = true;
        int         priority = 0;          // audio::PlayParams::priority
        std::string bus = {};              // runtime::audioBus; empty: the master
        core::vec3  offset{0.0f};          // where on the entity, in its own space
        // How much its pitch follows how fast it nears or leaves the listener: 0 not at all, 1 as in air.
        float       doppler = 0.0f;
        // With occlusion on (runtime::OcclusionConfig): whether walls muffle it, and how big it is, metres. The bigger,
        // the more gradually it comes round an edge.
        bool        occluded = true;
        float       radius = 0.25f;
    };

    // The entity that hears, from its Transform: forward is its +z, up its +y. The first active one.
    struct AudioListener {
        bool active = true;
    };

    // A source's clip came to its end, or could not be played. Not sent for one that was stopped.
    struct AudioFinished { Entity entity; };
}

namespace projv::runtime {
    // What a material takes from a sound going through it, in decibels a metre: low (below 500 Hz), middle, high
    // (above 4 kHz). Infinite: nothing gets through.
    struct AcousticMaterial {
        core::vec3 lossPerMetre{std::numeric_limits<float>::infinity()};
        // The share of the energy it does not give back, 0 to 1: brick a few hundredths, carpet a half, an open window 1.
        core::vec3 absorption{1.0f};
    };

    // Voxels between a source and the listener muffle it, by what they are and how thick. Rays from the listener to
    // points about the source are traced through the tile tables on a worker thread; a hole broken in a wall is heard
    // within a few frames. Only the way straight there: what comes back off walls is ReflectionConfig's.
    struct OcclusionConfig {
        bool  on = false;
        int   rays = 16;                 // a source, each trace
        float smoothing = 0.06f;         // seconds a change takes to be mostly heard
        // By the name a palette entry's `physics` gives (Material::physics). None is shipped: with none, a wall is silence.
        std::map<std::string, AcousticMaterial> materials;
        AcousticMaterial otherwise;      // voxels of any other
        bool  threaded = true;           // false: traced in the frame it is asked for (a test, one thread)
    };

    // The echo of the place the listener is in: a cave rings, a small room is close, a field gives back almost nothing.
    // Rays from the listener bounce from voxel to voxel on a worker thread of their own, and each place they land is
    // asked how much of each sound reaches it, so a song in the next room comes round by the doorway. One echo for all,
    // from everywhere at once: how long and how loud are traced, which way is not. The materials are OcclusionConfig's
    // (AcousticMaterial::absorption; none is shipped, and what has none gives nothing back), whether that is on or not.
    struct ReflectionConfig {
        bool  on = false;
        int   rays = 96, bounces = 16;   // each trace; what has bounced more often is worked out
        float reach = 40.0f;             // metres about the listener; nothing further gives anything back
        float interval = 0.05f;          // seconds from one trace to the next, at least
        float smoothing = 0.25f;         // seconds a change takes to be mostly heard
        float gain = 1.0f;               // 1: as loud as it is
        bool  threaded = true;
    };

    // A ray as last traced, for drawing: how much of low, middle and high got through.
    struct SoundRay {
        Entity     entity = NullEntity;   // the source
        core::vec3 from{0.0f}, to{0.0f};
        core::vec3 through{1.0f};
    };

    struct AudioConfig {
        audio::MixerConfig mixer;
        std::string folder;              // relative clip paths are from here; empty: the working directory
        OcclusionConfig occlusion;
        ReflectionConfig reflections;
        float       speedOfSound = 343.0f;   // metres a second, for AudioSource::doppler
    };

    // Makes the mixer, registers the components with entities.json, and adds the PostUpdate system "audio". False
    // (logged) if the mixer cannot be made; with no sound device it is made, and silent. Idempotent. The module
    // "audio".
    bool installAudio(Application& app, const AudioConfig& config = {});
    // Stops every sound. AudioSources stay, as data, and play again when it is installed again.
    void uninstallAudio(Application& app);

    // The mixer, for what is not here: HRTF and width, buses' volumes, voices of the program's own. Null when not
    // installed.
    audio::Mixer* audioMixer(World& world);

    // Where it is heard from, as of the last frame.
    core::vec3 listenerPosition(const World& world);

    // A clip by its file, read the first time it is asked for and kept: ask at a load, not at the first shot. None
    // (logged once) if it cannot be read.
    audio::ClipHandle audioClip(World& world, const std::string& file, const audio::ClipParams& params = {});
    // A bus by name, made into the master the first time.
    audio::BusHandle audioBus(World& world, const std::string& name);

    // Occlusion's settings, to change while it runs; null when not installed.
    OcclusionConfig* audioOcclusion(World& world);
    // The rays of the last trace. Empty with occlusion off.
    const std::vector<SoundRay>& soundRays(const World& world);

    // As audioOcclusion, for the echo; and the room as it is heard now (all 0 with it off).
    ReflectionConfig* audioReflections(World& world);
    audio::RoomParams soundRoom(const World& world);

    // Plays a clip at a point, and lets it go: an impact, a shot. With occlusion on, muffled by what is in the way as
    // it starts; `from`, what makes it, does not muffle it. None when it cannot be played or heard.
    audio::VoiceHandle playSound(World& world, const std::string& file, const audio::PlayParams& params = {}, Entity from = NullEntity);

    template<> struct ComponentTraits<AudioSource> {
        static constexpr const char* key = "audio.source";
        static constexpr uint32_t version = 1;
        static nlohmann::json save(const AudioSource& source);
        static std::optional<AudioSource> load(const nlohmann::json& json, uint32_t version);
    };
    template<> struct ComponentTraits<AudioListener> {
        static constexpr const char* key = "audio.listener";
        static constexpr uint32_t version = 1;
        static nlohmann::json save(const AudioListener& listener) { return nlohmann::json{{"active", listener.active}}; }
        static std::optional<AudioListener> load(const nlohmann::json& json, uint32_t) {
            return AudioListener{json.value("active", true)};
        }
    };
}

#endif
