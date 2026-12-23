// A song going round your head, to judge the HRTF by ear. Wear headphones.
// Configure with -DPROJV_BUILD_MANUAL_TESTS=ON, build --target audio_circle, run from build/examples/audio_circle.
//
//     ./audio_circle              the same circle three ways: as measured, wider, and wider in a room
//     ./audio_circle --all        then panned, and over the head
//     ./audio_circle --leg 3 --seconds 30   only that one, for that long
//     ./audio_circle other.ogg    another song
//     ./audio_circle --wav f.wav  the same, written to a file instead of played
#include "audio/mixer.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace projv;

namespace {
    constexpr float TURN = 8.0f;   // seconds once round

    struct Leg {
        const char* say;
        bool        hrtf;
        bool        overhead;   // ear to ear over the head; else a level circle, clockwise from ahead
        float       width;
        bool        room;       // with the song's first reflections off six walls
    };
    constexpr Leg LEGS[] = {
        {"1. as before: ahead, right, behind, left, ahead", true, false, 1.0f, false},
        {"2. wider", true, false, 2.0f, false},
        {"3. wider, in a room", true, false, 2.0f, true},
        {"4. panned", false, false, 1.0f, false},
        {"5. wider, in a room: up over your head, behind, underneath", true, true, 2.0f, true},
    };

    // A room with the listener off its middle, so no two walls answer at once.
    constexpr float WALLS[6][2] = {{0, 4.0f}, {0, -3.2f}, {1, 1.6f}, {1, -1.5f}, {2, 4.7f}, {2, -3.7f}};   // axis, where
    constexpr float REFLECTED = 0.55f;

    // Where the song seems to come from by way of a wall: its mirror image behind it.
    core::vec3 mirrored(core::vec3 p, int wall) {
        const int axis = int(WALLS[wall][0]);
        p[axis] = 2.0f * WALLS[wall][1] - p[axis];
        return p;
    }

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
    bool everything = false;
    int only = 0;
    float seconds = TURN;   // a leg
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--wav") && i + 1 < argc) wav = argv[++i];
        else if (!std::strcmp(argv[i], "--all")) everything = true;
        else if (!std::strcmp(argv[i], "--leg") && i + 1 < argc) only = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = float(std::atof(argv[++i]));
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
    std::vector<float> mix, block(config.blockFrames * 2);
    const int legs = everything || only ? 5 : 3;
    for (int l = 0; l < legs; l++) {
        if (only && only != l + 1) continue;
        const Leg& leg = LEGS[l];
        std::printf("%s\n", leg.say);
        std::fflush(stdout);
        mixer->setHrtf(leg.hrtf);
        mixer->setWidth(leg.width);
        // Each way from the same bar of the song. An image's delay is the one it has with the song ahead.
        audio::VoiceHandle voice = mixer->play(clip, {.position = at(leg, 0.0f), .gain = 1.2f, .loop = true});
        std::vector<audio::VoiceHandle> images;
        for (int w = 0; leg.room && w < 6; w++) {
            const core::vec3 image = mirrored(at(leg, 0.0f), w);
            images.push_back(mixer->play(clip, {.position = image, .gain = 1.2f * REFLECTED, .loop = true,
                                                .delay = (glm::length(image) - 2.0f) / 343.0f}));
        }
        auto move = [&](float t) {
            mixer->setPosition(voice, at(leg, t));
            for (size_t w = 0; w < images.size(); w++) mixer->setPosition(images[w], mirrored(at(leg, t), int(w)));
        };
        if (config.device) {
            const auto start = std::chrono::steady_clock::now();
            for (float t = 0.0f; t < seconds; t = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count()) {
                move(t);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        } else {
            const uint32_t frames = uint32_t(seconds * float(config.sampleRate));
            for (uint32_t done = 0; done < frames; done += config.blockFrames) {
                move(float(done) / float(config.sampleRate));
                mixer->render(block);
                mix.insert(mix.end(), block.begin(), block.end());
            }
        }
        mixer->stop(voice);
        for (audio::VoiceHandle image : images) mixer->stop(image);
    }
    if (!wav.empty() && !writeWav(wav, mix, config.sampleRate)) return 1;
    return 0;
}
