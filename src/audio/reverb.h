#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

// The room's echo: what sounds have sent on their way round it, coming back from everywhere at once. Sixteen delays
// that feed each other, so echoes soon run together, each losing low, middle and high at the room's own rate.
// What comes out has the energy of what went in, whatever the decay: how loud a room is, is the sender's to say.
namespace projv::audio {
    // The main thread writes, the audio thread reads once a block.
    struct Room {
        std::atomic<float> low{0.0f}, middle{0.0f}, high{0.0f};   // seconds to fall 60 dB; all 0: none
        std::atomic<float> delay{0.0f};                           // seconds before the first of it
    };

    // The audio thread's.
    class Reverb {
    public:
        void open(uint32_t sampleRate, uint32_t blockFrames);
        // Adds to `out` (two channels) the echo of `in`, one float every `stride`.
        void process(const float* in, uint32_t stride, float* out, uint32_t frames, const Room& room);

    private:
        static constexpr int LINES = 16, ALLPASSES = 3;
        struct Ring {
            std::vector<float> samples;
            uint32_t at = 0;
        };
        void clear();

        float    rate = 48000.0f;
        float    follow[2] = {};                    // the crossovers, as SpatialNode's
        Ring     before;                            // the delay before the first
        uint32_t tap = 0, nextTap = 0, fade = 0;    // where it is read; fading to the next when that is another
        Ring     allpass[ALLPASSES], line[LINES];
        float    lineLow[LINES] = {}, lineHigh[LINES] = {};
        float    inLow = 0.0f, inMiddle = 0.0f;
        float    lastIn[3] = {};
        bool     on = false;
        uint64_t silent = 0;                        // frames since anything came in
    };
}
