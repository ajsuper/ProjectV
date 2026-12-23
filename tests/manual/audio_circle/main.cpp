// A song going round your head, to judge the HRTF by ear. Wear headphones.
// Configure with -DPROJV_BUILD_MANUAL_TESTS=ON, build --target audio_circle, run from build/examples/audio_circle.
//
//     ./audio_circle              each leg in turn: HRTF, then the same circle panned, then overhead
//     ./audio_circle other.ogg    another song
//     ./audio_circle --wav f.wav  the same, written to a file instead of played
#include "audio/mixer.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace projv;

namespace {
    constexpr float TURN = 8.0f;   // seconds a leg

    struct Leg {
        const char* say;
        bool        hrtf;
        bool        overhead;   // ear to ear over the head; else a level circle, clockwise from ahead
    };
    constexpr Leg LEGS[] = {
        {"HRTF: ahead, right, behind, left, ahead", true, false},
        {"panned: the same circle", false, false},
        {"HRTF: ahead, up over your head, behind, underneath, ahead", true, true},
    };

    core::vec3 at(const Leg& leg, float t) {
        const float angle = 6.2831853f * t / TURN;
        return leg.overhead ? 2.0f * core::vec3(0.0f, std::sin(angle), -std::cos(angle))
                            : 2.0f * core::vec3(std::sin(angle), 0.0f, -std::cos(angle));
    }

    bool writeWav(const std::string& path, const std::vector<float>& stereo, uint32_t rate) {
        std::ofstream out(path, std::ios::binary);
        auto u32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
        auto u16 = [&](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
        const uint32_t bytes = uint32_t(stereo.size() * 4);
        out.write("RIFF", 4); u32(36 + bytes); out.write("WAVEfmt ", 8);
        u32(16); u16(3); u16(2); u32(rate); u32(rate * 8); u16(8); u16(32);   // 32-bit float, two channels
        out.write("data", 4); u32(bytes);
        out.write(reinterpret_cast<const char*>(stereo.data()), bytes);
        return bool(out);
    }
}

int main(int argc, char** argv) {
    std::string song = "chill_lofi.ogg", wav;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--wav") && i + 1 < argc) wav = argv[++i];
        else song = argv[i];
    }
    audio::MixerConfig config;
    config.device = wav.empty();
    auto mixer = audio::Mixer::create(config);
    if (!mixer) return 1;
    if (config.device && !mixer->hasDevice()) return 1;
    if (!mixer->hasHrtf()) std::printf("built without Steam Audio: every leg is panned\n");
    audio::ClipHandle clip = mixer->loadClip(song);
    if (!clip) return 1;
    mixer->setListener(core::vec3(0.0f), core::vec3(0.0f, 0.0f, -1.0f));
    audio::VoiceHandle voice = mixer->play(clip, {.position = at(LEGS[0], 0.0f), .gain = 1.2f, .loop = true});

    std::vector<float> all, block(config.blockFrames * 2);
    for (const Leg& leg : LEGS) {
        std::printf("%s\n", leg.say);
        std::fflush(stdout);
        mixer->setHrtf(leg.hrtf);
        if (config.device) {
            const auto start = std::chrono::steady_clock::now();
            for (float t = 0.0f; t < TURN; t = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count()) {
                mixer->setPosition(voice, at(leg, t));
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        } else {
            const uint32_t frames = uint32_t(TURN * float(config.sampleRate));
            for (uint32_t done = 0; done < frames; done += config.blockFrames) {
                mixer->setPosition(voice, at(leg, float(done) / float(config.sampleRate)));
                mixer->render(block);
                all.insert(all.end(), block.begin(), block.end());
            }
        }
    }
    if (!wav.empty() && !writeWav(wav, all, config.sampleRate)) return 1;
    return 0;
}
