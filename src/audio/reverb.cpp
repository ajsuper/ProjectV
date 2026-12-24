#include "reverb.h"

#include <algorithm>
#include <cmath>

namespace projv::audio {
    namespace {
        // At 48 kHz, 12 to 51 ms, sharing no factor, so that they do not line up into a note.
        constexpr uint32_t LINE_FRAMES[16] = {563, 677, 797, 919, 1031, 1151, 1277, 1399, 1531, 1657, 1787, 1907, 2039, 2179, 2297, 2437};
        constexpr uint32_t ALLPASS_FRAMES[3] = {113, 241, 379};
        constexpr float    ALLPASS = 0.6f;
        // What comes in and goes out of each line; the two ears' have nothing in common, nor with a row of the mixing.
        constexpr float INTO[16]  = {1, -1, 1, 1, -1, 1, -1, -1, 1, 1, -1, 1, 1, -1, -1, -1};
        constexpr float LEFT[16]  = {1, 1, -1, 1, -1, -1, 1, -1, 1, -1, 1, 1, -1, 1, -1, -1};
        constexpr float RIGHT[16] = {1, -1, -1, -1, -1, 1, 1, 1, 1, 1, 1, -1, 1, 1, 1, -1};
        constexpr float LONGEST_DELAY = 0.25f;
        constexpr float SHORTEST = 0.05f, LONGEST = 30.0f;   // seconds of decay

        // Every line into every line, losing nothing (a Hadamard matrix).
        void mix(float* x) {
            for (int step = 1; step < 16; step *= 2)
                for (int i = 0; i < 16; i += 2 * step)
                    for (int j = i; j < i + step; j++) {
                        const float a = x[j], b = x[j + step];
                        x[j] = a + b;
                        x[j + step] = a - b;
                    }
            for (int i = 0; i < 16; i++) x[i] *= 0.25f;
        }
    }

    void Reverb::open(uint32_t sampleRate, uint32_t) {
        rate = float(sampleRate);
        const float CROSSOVERS[2] = {500.0f, 4000.0f};
        for (int c = 0; c < 2; c++) follow[c] = 1.0f - std::exp(-6.2831853f * CROSSOVERS[c] / rate);
        auto size = [&](uint32_t frames) { return std::max(size_t(float(frames) * rate / 48000.0f), size_t(1)); };
        before.samples.assign(size_t(LONGEST_DELAY * rate) + 2, 0.0f);
        for (int i = 0; i < ALLPASSES; i++) allpass[i].samples.assign(size(ALLPASS_FRAMES[i]), 0.0f);
        for (int i = 0; i < LINES; i++) line[i].samples.assign(size(LINE_FRAMES[i]), 0.0f);
    }

    void Reverb::clear() {
        std::fill(before.samples.begin(), before.samples.end(), 0.0f);
        for (Ring& ring : allpass) std::fill(ring.samples.begin(), ring.samples.end(), 0.0f);
        for (Ring& ring : line) std::fill(ring.samples.begin(), ring.samples.end(), 0.0f);
        std::fill(lineLow, lineLow + LINES, 0.0f);
        std::fill(lineHigh, lineHigh + LINES, 0.0f);
        inLow = inMiddle = 0.0f;
    }

    void Reverb::process(const float* in, uint32_t stride, float* out, uint32_t frames, const Room& room) {
        float decay[3] = {room.low.load(std::memory_order_relaxed), room.middle.load(std::memory_order_relaxed),
                          room.high.load(std::memory_order_relaxed)};
        const float longest = std::max({decay[0], decay[1], decay[2]});
        const bool wanted = longest > 0.0f;
        if (!wanted && !on) return;
        bool heard = false;
        for (uint32_t i = 0; i < frames && !heard; i++) heard = in[i * stride] != 0.0f;
        silent = heard ? 0 : silent + frames;
        if (double(silent) > double(rate) * (1.5 * std::min(longest, LONGEST) + 0.5)) {   // rung out
            if (on) clear();
            on = false;
            return;
        }
        if (!on && !heard) return;

        // What each line loses each time round, in each band. A line is shelves over its middle, so the most it can
        // give back is all three together: held under one, or it would grow.
        float mean = 0.0f;
        for (const Ring& ring : line) mean += float(ring.samples.size()) / LINES;
        float middle[LINES], low[LINES], high[LINES], to[3];
        for (float& d : decay) d = std::clamp(d, SHORTEST, LONGEST);
        for (int i = 0; i < LINES; i++) {
            const float exponent = -3.0f * float(line[i].samples.size()) / rate;
            middle[i] = std::pow(10.0f, exponent / decay[1]);
            low[i] = std::pow(10.0f, exponent / decay[0]) / middle[i];
            high[i] = std::pow(10.0f, exponent / decay[2]) / middle[i];
            const float most = middle[i] * std::max(low[i], 1.0f) * std::max(high[i], 1.0f);
            if (most > 0.9995f) middle[i] *= 0.9995f / most;
        }
        // As much out as in: what a line gives over all its rounds, undone. Both ears together.
        for (int b = 0; b < 3; b++) {
            const float round = std::pow(10.0f, -6.0f * mean / (rate * decay[b]));
            to[b] = wanted ? std::sqrt(0.5f * (1.0f - round) / round) : 0.0f;
        }

        const uint32_t wantedTap = uint32_t(std::clamp(room.delay.load(std::memory_order_relaxed) - float(LINE_FRAMES[0]) / 48000.0f, 0.0f, LONGEST_DELAY) * rate);
        const uint32_t FADE = 2048;
        if (!on) {
            tap = wantedTap;
            fade = 0;
        } else if (fade == 0 && std::max(wantedTap, tap) - std::min(wantedTap, tap) > uint32_t(0.001f * rate)) {
            nextTap = wantedTap;
            fade = FADE;
        }

        if (!on) std::copy(to, to + 3, lastIn);
        on = true;

        const float step = 1.0f / float(frames ? frames : 1);
        for (uint32_t f = 0; f < frames; f++) {
            const uint32_t held = uint32_t(before.samples.size());
            before.samples[before.at] = in[f * stride];
            auto past = [&](uint32_t late) { return before.samples[(before.at + held - late) % held]; };
            float x = past(tap);
            if (fade) {
                x += (past(nextTap) - x) * (1.0f - float(fade) / float(FADE));
                if (--fade == 0) tap = nextTap;
            }
            before.at = (before.at + 1) % held;

            // Each band as loud as its decay needs.
            const float t = step * float(f + 1);
            auto level = [&](int b) { return lastIn[b] + (to[b] - lastIn[b]) * t; };
            inLow += (x - inLow) * follow[0];
            inMiddle += (x - inMiddle) * follow[1];
            x = inLow * level(0) + (inMiddle - inLow) * level(1) + (x - inMiddle) * level(2);

            for (Ring& ring : allpass) {
                float& late = ring.samples[ring.at];
                const float into = x + ALLPASS * late;
                x = late - ALLPASS * into;
                late = into;
                ring.at = (ring.at + 1) % uint32_t(ring.samples.size());
            }

            float back[LINES];
            float left = 0.0f, right = 0.0f;
            for (int i = 0; i < LINES; i++) {
                const float v = line[i].samples[line[i].at];
                lineLow[i] += (v - lineLow[i]) * follow[0];
                const float shelved = v + (low[i] - 1.0f) * lineLow[i];
                lineHigh[i] += (shelved - lineHigh[i]) * follow[1];
                back[i] = middle[i] * (high[i] * shelved + (1.0f - high[i]) * lineHigh[i]);
                left += LEFT[i] * back[i];
                right += RIGHT[i] * back[i];
            }
            mix(back);
            for (int i = 0; i < LINES; i++) {
                line[i].samples[line[i].at] = back[i] + 0.25f * INTO[i] * x + 1e-18f;   // never so near nothing that it is slow
                if (++line[i].at == line[i].samples.size()) line[i].at = 0;
            }
            out[2 * f] += left;
            out[2 * f + 1] += right;
        }
        std::copy(to, to + 3, lastIn);
    }
}
