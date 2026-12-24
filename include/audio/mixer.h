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
//     mixer->update();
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
        // Voices heard at once (up to 4095). One more takes the place of the least worth hearing: see play().
        uint32_t voices = 64;
        // Play through the default device. False: nothing plays, and the program pulls the mix with
        // render() -- a test, or a program with an output of its own.
        bool     device = true;
        bool     hrtf = true;   // where it was built in
        // Turns the whole mix down for a moment when it is too loud to be played, which would crackle. Nothing
        // under that is changed.
        bool     limiter = true;
    };

    // Clips and voices, numbered by the mixer that made them. 0 is none.
    struct ClipHandle  { uint32_t id = 0; explicit operator bool() const { return id != 0; } };
    struct VoiceHandle { uint32_t id = 0; explicit operator bool() const { return id != 0; } };
    // A volume and a pause that voices share -- effects, music, a menu's. The default is the master, which every
    // other bus runs into.
    struct BusHandle   { uint32_t id = 0; };

    struct ClipParams {
        // Read from the file as it plays, a couple of seconds ahead, instead of decoded whole: music, ambience.
        // Each voice of it reads the file for itself. A render() faster than real time can run ahead of the
        // reading, and hears silence there.
        bool stream = false;
    };

    struct PlayParams {
        core::vec3 position{0.0f};
        float      gain = 1.0f;
        bool       loop = false;
        // Metres: full volume up to here, then falling as one over the distance.
        float      referenceDistance = 1.0f;
        // Seconds before it starts: sound on its way from far off, or off a wall.
        float      delay = 0.0f;
        BusHandle  bus = {};
        int        priority = 0;   // higher keeps its voice when there are too many
        // setPitch works on it: Doppler, an engine's revs. Costs the voice a resampler, so it is asked for.
        bool       pitched = false;
        float      pitch = 1.0f;   // what it starts at, when `pitched`
        core::vec3 bands{1.0f};    // setBands
        core::vec3 send{0.0f};     // setSend
    };

    // The room the listener is in, as its echo: how long that takes to fall 60 dB, for low, middle and high (as
    // setBands has them; up to 30 s, all 0 for no room), and how long before the first of it.
    struct RoomParams {
        core::vec3 decay{0.0f};
        float      delay = 0.0f;   // seconds, up to a quarter
    };

    class Mixer {
    public:
        // Never null for a usable config. With no sound device, logs it and runs silent, in real time: every call
        // still works, clips still end, and hasDevice() is false. Null (logged) when the config cannot be used.
        static std::unique_ptr<Mixer> create(const MixerConfig& config = {});
        virtual ~Mixer() = default;

        // False with none, until update() finds one.
        virtual bool hasDevice() const = 0;

        // Once a frame. Frees voices that have ended, and moves to another device when the one playing has gone
        // (a headset switched off), looking again every few seconds while there is none.
        virtual void update() = 0;

        // WAV, FLAC, MP3 or Ogg Vorbis, to one channel: a voice is a point in space. None
        // (logged) if it cannot be read.
        virtual ClipHandle loadClip(const std::string& path, const ClipParams& params = {}) = 0;
        // One channel at the mixer's sample rate.
        virtual ClipHandle addClip(std::span<const float> samples) = 0;
        // Voices playing it play on; the handle is no good after.
        virtual void removeClip(ClipHandle clip) = 0;

        // None for a clip there is not, or when every voice is taken by one of higher priority, or of the same
        // and as loud where the listener is. Otherwise the least of them is faded out and ends.
        virtual VoiceHandle play(ClipHandle clip, const PlayParams& params = {}) = 0;
        // Nothing, for a voice that has ended.
        virtual void stop(VoiceHandle voice) = 0;
        virtual void setGain(VoiceHandle voice, float gain) = 0;
        virtual void setPosition(VoiceHandle voice, core::vec3 position) = 0;
        // How fast it plays, and so how high: 2 an octave up (1/16 to 16). Only a voice started with `pitched`.
        virtual void setPitch(VoiceHandle voice, float pitch) = 0;
        // How much of its low (below 500 Hz), middle and high (above 4 kHz) is heard, 0 to 1, over its gain: what a
        // wall lets through. Faded, as the gain is.
        virtual void setBands(VoiceHandle voice, core::vec3 bands) = 0;
        // How much of its low, middle and high comes round the room to the listener, all of the echo together: 1 is as
        // loud as it is straight from a metre off (with a referenceDistance of 1). Over its gain, but neither its
        // distance nor its bands: it came another way. Faded. Nothing without a room.
        virtual void setSend(VoiceHandle voice, core::vec3 send) = 0;
        // One, for every voice: what they send runs together.
        virtual void setRoom(const RoomParams& room) = 0;
        virtual bool playing(VoiceHandle voice) const = 0;
        virtual uint32_t voiceCount() const = 0;   // playing now

        // Into `parent`: its volume and pause are over this one's.
        virtual BusHandle addBus(BusHandle parent = {}) = 0;
        virtual void setBusGain(BusHandle bus, float gain) = 0;
        // Paused, its voices stop where they are, and go on from there. A voice still waiting out its delay is not
        // held back.
        virtual void setBusPaused(BusHandle bus, bool paused) = 0;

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
