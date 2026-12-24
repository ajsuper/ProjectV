#ifndef PROJV_AUDIO_NODES_H
#define PROJV_AUDIO_NODES_H

#include <atomic>
#include <cstdint>
#include <vector>

#include "miniaudio.h"
#include "reverb.h"
#ifdef PROJV_STEAM_AUDIO
#include "steam_audio.h"
#endif

// The mixer's two nodes in miniaudio's graph: each voice's spatializer, and the buses they run into. The main
// thread writes the atomics; the audio thread reads them once a block and moves across the block to what they
// say, so no change clicks.
namespace projv::audio {
    // Closer than this a sound has no direction: it goes from all around the head to its own side.
    constexpr float HEAD_RADIUS = 0.25f;

#ifdef PROJV_STEAM_AUDIO
    // One per mixer; the audio thread reads it through its voices' effects.
    struct Hrtf {
        const SteamAudio* ipl = nullptr;
        IPLContext        context = nullptr;
        IPLHRTF           hrtf = nullptr;
        IPLAudioSettings  settings{};

        bool start(uint32_t sampleRate, uint32_t blockFrames);
        ~Hrtf();
    };
#endif

    // How every voice of a mixer is heard.
    struct Hearing {
        std::atomic<bool>  hrtf{false};
        std::atomic<float> width{1.0f};
    };

    // Between nodes: left, right, and what is sent to the room (Reverb), which the master turns into the first two.
    constexpr uint32_t CHANNELS = 3;

    // One channel in, CHANNELS out. A block that sees half of a move is one block of a direction between the two.
    struct SpatialNode {
        ma_node_base base{};   // first: miniaudio's node is this address
        std::atomic<float> x{0.0f}, y{0.0f}, z{-1.0f};   // unit, the listener's: right, up, back
        std::atomic<float> gain{1.0f};
        std::atomic<float> low{1.0f}, middle{1.0f}, high{1.0f};   // how much of each is heard
        std::atomic<float> sendLow{0.0f}, sendMiddle{0.0f}, sendHigh{0.0f};   // to the room: not less by distance
        std::atomic<float> blend{1.0f};                  // 0 in the head, 1 outside it
        std::atomic<bool>  closing{false};               // fade out, and then:
        std::atomic<bool>  closed{false};                // nothing more to hear

        bool open(ma_engine& engine, const Hearing& hearing, uint32_t blockFrames);
        SpatialNode() = default;
        SpatialNode(const SpatialNode&) = delete;
        SpatialNode& operator=(const SpatialNode&) = delete;
        ~SpatialNode();
#ifdef PROJV_STEAM_AUDIO
        const Hrtf* hrtf = nullptr;   // set before open(), or panned
#endif
        void process(const float* in, float* out, uint32_t frames);   // the audio thread's

    private:
        const Hearing* hearing = nullptr;
        uint32_t blockFrames = 0;
        bool     opened = false;
        // The audio thread's.
        bool     started = false;
        bool     wasHrtf = false;   // what was heard last block
        float    lastBands[3] = {1.0f, 1.0f, 1.0f};
        float    under[2] = {0.0f, 0.0f};    // what is below each crossover, now
        float    follow[2] = {0.0f, 0.0f};   // how fast each follows the sound
        float    lastSend[3] = {}, sendUnder[2] = {};
        float    lastGain = 0.0f, lastLeft = 0.0f, lastRight = 0.0f, lastWidth = 1.0f;
        uint32_t closedFrames = 0;
        std::vector<float> input, left, right;
#ifdef PROJV_STEAM_AUDIO
        IPLBinauralEffect effect = nullptr;
        uint32_t          warmed = 0;   // frames run since it was turned on
#endif
    };

    // Holds two channels under full scale by turning them down for a moment, instead of the flat tops of clipping. It
    // sees a peak LOOK frames before it is heard, so it is down in time. Under the ceiling the sound is untouched,
    // LOOK - 1 frames late (1.3 ms at 48 kHz).
    struct Limiter {
        static constexpr uint32_t LOOK = 64;
        static constexpr float CEILING = 0.966f;   // -0.3 dB
        void process(float* interleaved, uint32_t frames, uint32_t sampleRate);

    private:
        float    sound[2 * LOOK] = {};
        float    needed[LOOK], held[LOOK];   // the gain each frame asks for; that, held and let go of slowly
        double   sum = LOOK;
        float    now = 1.0f;
        uint32_t at = 0, quiet = 2 * LOOK;   // frames since one asked for less than all
    public:
        Limiter() { for (uint32_t i = 0; i < LOOK; i++) needed[i] = held[i] = 1.0f; }
    };

    // CHANNELS in and out, or two out of the master. Paused, it fades out and then stops reading what runs into it.
    struct BusNode {
        ma_node_base base{};
        std::atomic<float> gain{1.0f};
        std::atomic<bool>  paused{false};
        uint32_t parent = 0;
        // Set before open().
        const Room* room = nullptr;   // the master's: its echo is made here
        bool     limited = false;

        bool open(ma_engine& engine);
        void setPaused(bool on);
        BusNode() = default;
        BusNode(const BusNode&) = delete;
        BusNode& operator=(const BusNode&) = delete;
        ~BusNode();
        void process(const float* in, float* out, uint32_t frames);

    private:
        bool  opened = false;
        float lastGain = 1.0f;
        bool  started = false;
        uint32_t sampleRate = 48000;
        Limiter  limiter;
        Reverb   reverb;
    };
}

#endif
