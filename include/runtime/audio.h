#ifndef PROJECTV_RUNTIME_AUDIO_H
#define PROJECTV_RUNTIME_AUDIO_H

#include <optional>
#include <string>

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
    // `gain`, `offset`, `doppler` and `playing` are read every frame. The rest is read when it starts playing, and a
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
    };

    // The entity that hears, from its Transform: forward is its +z, up its +y. The first active one.
    struct AudioListener {
        bool active = true;
    };

    // A source's clip came to its end, or could not be played. Not sent for one that was stopped.
    struct AudioFinished { Entity entity; };
}

namespace projv::runtime {
    struct AudioConfig {
        audio::MixerConfig mixer;
        std::string folder;              // relative clip paths are from here; empty: the working directory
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

    // A clip by its file, read the first time it is asked for and kept: ask at a load, not at the first shot. None
    // (logged once) if it cannot be read.
    audio::ClipHandle audioClip(World& world, const std::string& file, const audio::ClipParams& params = {});
    // A bus by name, made into the master the first time.
    audio::BusHandle audioBus(World& world, const std::string& name);

    // Plays a clip at a point, and lets it go: an impact, a shot. None when it cannot be played or heard.
    audio::VoiceHandle playSound(World& world, const std::string& file, const audio::PlayParams& params = {});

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
