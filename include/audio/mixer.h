#ifndef PROJV_AUDIO_MIXER_H
#define PROJV_AUDIO_MIXER_H

#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "core/math.h"

// Sound in space (docs/plans/audio.md): clips played at points in the world, heard by one listener.
//
//     auto mixer = audio::Mixer::create();
//     audio::ClipHandle song = mixer->loadClip("song.ogg");
//     audio::VoiceHandle voice = mixer->play(song, {.position = speaker, .loop = true});
//     ...each frame:
//     mixer->setListener(camera.position, camera.forward);
//
// With Steam Audio (PROJV_STEAM_AUDIO, and its library beside the program), a voice is heard through an HRTF: how a head and its ears
// change a sound by where it comes from, so over headphones it is above, below or behind. Without it, or
// with setHrtf(false), voices are panned left and right.
//
// No EnTT, no runtime, and only src/audio/ includes miniaudio or Steam Audio (the `layering` test).
// Every call is the main thread's; the device mixes on its own.
namespace projv::audio {
    struct MixerConfig {
        uint32_t sampleRate = 48000;
        // Frames mixed at a time. A voice's position is applied once a block (256 at 48 kHz: 5.3 ms).
        uint32_t blockFrames = 256;
        // Play through the default device. False: nothing plays, and the program pulls the mix with
        // render() -- a test, or a program with an output of its own.
        bool     device = true;
        bool     hrtf = true;   // where it was built in
    };

    // Clips and voices, numbered by the mixer that made them. 0 is none.
    struct ClipHandle  { uint32_t id = 0; explicit operator bool() const { return id != 0; } };
    struct VoiceHandle { uint32_t id = 0; explicit operator bool() const { return id != 0; } };

    struct PlayParams {
        core::vec3 position{0.0f};
        float      gain = 1.0f;
        bool       loop = false;
        // Metres: full volume up to here, then falling as one over the distance.
        float      referenceDistance = 1.0f;
        // Seconds before it starts: sound on its way from far off, or off a wall.
        float      delay = 0.0f;
    };

    class Mixer {
    public:
        // Never null for a usable config. With no sound device, logs it and runs silent: every call still works,
        // and hasDevice() is false. Null (logged) when the config cannot be used.
        static std::unique_ptr<Mixer> create(const MixerConfig& config = {});
        virtual ~Mixer() = default;

        virtual bool hasDevice() const = 0;

        // WAV, FLAC, MP3 or Ogg Vorbis, decoded whole, to one channel: a voice is a point in space. None
        // (logged) if it cannot be read.
        virtual ClipHandle loadClip(const std::string& path) = 0;
        // One channel at the mixer's sample rate.
        virtual ClipHandle addClip(std::span<const float> samples) = 0;

        virtual VoiceHandle play(ClipHandle clip, const PlayParams& params = {}) = 0;
        // Nothing, for a voice that has ended.
        virtual void stop(VoiceHandle voice) = 0;
        virtual void setPosition(VoiceHandle voice, core::vec3 position) = 0;
        virtual bool playing(VoiceHandle voice) const = 0;

        // `forward` and `up` need not be perpendicular or unit length; they must not be parallel.
        virtual void setListener(core::vec3 position, core::vec3 forward, core::vec3 up = core::vec3(0.0f, 1.0f, 0.0f)) = 0;

        // HRTF or panning, for every voice, faded over a block (turning it on takes about 20 ms). hasHrtf: whether it was built in, found and started.
        virtual bool hasHrtf() const = 0;
        virtual void setHrtf(bool on) = 0;
        virtual bool hrtf() const = 0;
        // How far apart the HRTF sets the ears: 1 is the measured head, more exaggerates what differs between them
        // (0 to 4), for headphones that sound narrow. What is straight ahead or behind hardly changes.
        virtual void setWidth(float width) = 0;
        virtual float width() const = 0;

        // The next `interleaved.size() / 2` frames of the mix, left and right. Only for a mixer made
        // without a device (false otherwise, and nothing is written).
        virtual bool render(std::span<float> interleaved) = 0;
    };
}

#endif
