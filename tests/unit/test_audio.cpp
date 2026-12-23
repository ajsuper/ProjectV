#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

#include "audio/mixer.h"

using namespace projv;

// The mixer pulled by hand, with no device: what each ear is sent (docs/plans/audio.md).
namespace {
    constexpr uint32_t RATE = 48000;

    std::unique_ptr<audio::Mixer> silent(bool hrtf = true) {
        audio::MixerConfig config;
        config.sampleRate = RATE;
        config.device = false;
        config.hrtf = hrtf;
        return audio::Mixer::create(config);
    }

    // White noise, the same every run.
    std::vector<float> noise(size_t frames) {
        std::vector<float> samples(frames);
        uint32_t state = 12345;
        for (float& s : samples) {
            state = state * 1664525u + 1013904223u;
            s = (float(state >> 8) / float(1u << 24) - 0.5f) * 0.5f;
        }
        return samples;
    }

    std::vector<float> render(audio::Mixer& mixer, size_t frames) {
        std::vector<float> out(frames * 2);
        REQUIRE(mixer.render(out));
        return out;
    }

    // Root mean square of one ear, over [first, last) frames.
    double level(const std::vector<float>& stereo, int ear, size_t first, size_t last) {
        double sum = 0.0;
        for (size_t i = first; i < last; i++) sum += double(stereo[2 * i + size_t(ear)]) * stereo[2 * i + size_t(ear)];
        return std::sqrt(sum / double(last - first));
    }
    double level(const std::vector<float>& stereo, int ear) { return level(stereo, ear, stereo.size() / 4, stereo.size() / 2); }

    std::vector<float> heardFrom(core::vec3 position, bool hrtf) {
        auto mixer = silent(hrtf);
        REQUIRE(mixer);
        mixer->setListener(core::vec3(0.0f), core::vec3(0.0f, 0.0f, -1.0f));
        mixer->play(mixer->addClip(noise(RATE)), {.position = position});
        return render(*mixer, RATE / 4);
    }

    // How many frames later the left ear hears it than the right: the lag the two agree best at.
    int leftDelay(const std::vector<float>& stereo) {
        int best = 0;
        double most = -1.0;
        const int frames = int(stereo.size() / 2);
        for (int lag = -60; lag <= 60; lag++) {
            double sum = 0.0;
            for (int i = 1000; i < frames - 100; i++) sum += double(stereo[size_t(2 * (i + lag))]) * stereo[size_t(2 * i + 1)];
            if (sum > most) { most = sum; best = lag; }
        }
        return best;
    }
}

TEST_CASE("audio: a panned voice is louder on its own side, and as loud ahead in both ears") {
    auto right = heardFrom({2.0f, 0.0f, 0.0f}, false);
    CHECK(level(right, 1) > 10.0 * level(right, 0));
    auto left = heardFrom({-2.0f, 0.0f, 0.0f}, false);
    CHECK(level(left, 0) > 10.0 * level(left, 1));
    auto ahead = heardFrom({0.0f, 0.0f, -2.0f}, false);
    CHECK(level(ahead, 0) == doctest::Approx(level(ahead, 1)));
    CHECK(level(ahead, 0) > 0.0);
}

TEST_CASE("audio: a voice falls as one over the distance past its reference distance") {
    auto loudnessAt = [](float distance) { return level(heardFrom({0.0f, 0.0f, -distance}, false), 0); };
    const double reference = loudnessAt(1.0f);
    CHECK(loudnessAt(0.5f) == doctest::Approx(reference));
    CHECK(loudnessAt(4.0f) == doctest::Approx(reference / 4.0).epsilon(0.001));
}

TEST_CASE("audio: the listener's own way decides the side") {
    auto mixer = silent(false);
    mixer->play(mixer->addClip(noise(RATE)), {.position = {0.0f, 0.0f, -2.0f}});
    mixer->setListener(core::vec3(0.0f), core::vec3(1.0f, 0.0f, 0.0f));   // facing +x, -z is on the left
    render(*mixer, 512);
    auto out = render(*mixer, 4096);
    CHECK(level(out, 0) > 10.0 * level(out, 1));
}

TEST_CASE("audio: a clip ends unless it loops, and stop ends it") {
    auto mixer = silent(false);
    audio::ClipHandle clip = mixer->addClip(noise(1000));
    audio::VoiceHandle once = mixer->play(clip);
    audio::VoiceHandle looped = mixer->play(clip, {.loop = true});
    CHECK(mixer->playing(once));
    render(*mixer, 4096);
    CHECK_FALSE(mixer->playing(once));
    CHECK(mixer->playing(looped));
    CHECK(level(render(*mixer, 4096), 0) > 0.0);
    mixer->stop(looped);
    CHECK_FALSE(mixer->playing(looped));
    render(*mixer, 512);   // what was already mixed
    CHECK(level(render(*mixer, 4096), 0) == 0.0);
}

TEST_CASE("audio: the mix is the same however it is pulled") {
    for (bool hrtf : {false, true}) {
        auto pulled = [&](size_t chunk) {
            auto mixer = silent(hrtf);
            mixer->play(mixer->addClip(noise(RATE)), {.position = {1.0f, 0.5f, -1.0f}});
            std::vector<float> all;
            while (all.size() < 2 * 6000) {
                auto part = render(*mixer, chunk);
                all.insert(all.end(), part.begin(), part.end());
            }
            all.resize(2 * 6000);
            return all;
        };
        CHECK(pulled(256) == pulled(100));
        CHECK(pulled(256) == pulled(1500));
    }
}

TEST_CASE("audio: a WAV file is read, its channels mixed to one, at the mixer's rate") {
    const auto path = std::filesystem::temp_directory_path() / "projv_test_audio.wav";
    {
        const uint32_t rate = RATE / 2, frames = 2400, bytes = frames * 4;   // 16-bit stereo: 0.5 and 0
        std::ofstream out(path, std::ios::binary);
        auto u32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
        auto u16 = [&](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
        out.write("RIFF", 4); u32(36 + bytes); out.write("WAVEfmt ", 8);
        u32(16); u16(1); u16(2); u32(rate); u32(rate * 4); u16(4); u16(16);
        out.write("data", 4); u32(bytes);
        for (uint32_t i = 0; i < frames; i++) { u16(16384); u16(0); }
    }
    auto mixer = silent(false);
    audio::ClipHandle clip = mixer->loadClip(path.string());
    std::filesystem::remove(path);
    REQUIRE(clip);
    mixer->play(clip, {.position = {0.0f, 0.0f, -1.0f}});
    auto out = render(*mixer, RATE / 5);
    // A quarter, at equal power in each ear; 0.1 s of it.
    CHECK(out[2 * 2400] == doctest::Approx(0.25 * std::sqrt(0.5)).epsilon(0.01));
    CHECK(std::abs(out[2 * 4600]) > 0.1f);
    CHECK(out[2 * 5200] == 0.0f);
}

TEST_CASE("audio: an Ogg Vorbis file is read, and Steam Audio is there when it was built in") {
    auto mixer = silent();
    audio::ClipHandle song = mixer->loadClip(std::string(PROJV_AUDIO_ASSETS) + "/chill_lofi.ogg");
    REQUIRE(song);
    mixer->play(song, {.position = {0.0f, 0.0f, -1.0f}});
    render(*mixer, RATE);
    CHECK(level(render(*mixer, RATE), 0) > 0.001);
#ifdef PROJV_TEST_STEAM_AUDIO
    CHECK(mixer->hasHrtf());   // not a quiet fall back to panning
#endif
}

TEST_CASE("audio: what cannot be used is refused, not crashed on") {
    CHECK_FALSE(audio::Mixer::create({.blockFrames = 0, .device = false}));
    auto mixer = silent();
    CHECK_FALSE(mixer->loadClip("no/such/file.ogg"));
    CHECK_FALSE(mixer->addClip({}));
    CHECK_FALSE(mixer->play({}));
    mixer->stop({});
    mixer->setPosition({7}, core::vec3(0.0f));
    mixer->setListener(core::vec3(0.0f), core::vec3(0.0f));   // no way to face
    audio::VoiceHandle voice = mixer->play(mixer->addClip(noise(1000)), {.position = core::vec3(0.0f), .loop = true});   // in the head
    auto out = render(*mixer, 4096);
    CHECK(std::isfinite(level(out, 0)));
    CHECK(level(out, 0) > 0.0);
    mixer->setPosition(voice, core::vec3(NAN));
    CHECK(std::isfinite(level(render(*mixer, 4096), 0)));
}

TEST_CASE("audio: through the HRTF, the side it is on hears it louder and sooner") {
    if (!silent()->hasHrtf()) return;   // built without Steam Audio
    auto right = heardFrom({2.0f, 0.0f, 0.0f}, true);
    CHECK(level(right, 1) > 1.5 * level(right, 0));
    // An ear's width of sound: 0.3 to 0.9 ms.
    CHECK(leftDelay(right) > 14);
    CHECK(leftDelay(right) < 45);
    auto left = heardFrom({-2.0f, 0.0f, 0.0f}, true);
    CHECK(level(left, 0) > 1.5 * level(left, 1));
    CHECK(leftDelay(left) < -14);
}

TEST_CASE("audio: through the HRTF, ahead, behind and above differ; panned, they do not") {
    auto difference = [](const std::vector<float>& a, const std::vector<float>& b) {
        std::vector<float> d(a.size());
        for (size_t i = 0; i < a.size(); i++) d[i] = a[i] - b[i];
        return level(d, 0) / level(a, 0);
    };
    CHECK(difference(heardFrom({0, 0, -2}, false), heardFrom({0, 0, 2}, false)) == 0.0);
    if (!silent()->hasHrtf()) return;
    CHECK(difference(heardFrom({0, 0, -2}, true), heardFrom({0, 0, 2}, true)) > 0.2);
    CHECK(difference(heardFrom({0, 0, -2}, true), heardFrom({0, 2, 0}, true)) > 0.2);
}

TEST_CASE("audio: a width sets the ears further apart, and leaves what is ahead") {
    if (!silent()->hasHrtf()) return;
    auto heard = [](core::vec3 position, float width) {
        auto mixer = silent();
        mixer->setWidth(width);
        mixer->play(mixer->addClip(noise(RATE)), {.position = position});
        return render(*mixer, RATE / 4);
    };
    auto apart = [](const std::vector<float>& s) {
        std::vector<float> d(s.size());
        for (size_t i = 0; i < s.size(); i += 2) d[i] = s[i] - s[i + 1];
        return level(d, 0);
    };
    const core::vec3 right{2, 0, 0}, ahead{0, 0, -2};
    CHECK(apart(heard(right, 2.0f)) == doctest::Approx(2.0 * apart(heard(right, 1.0f))).epsilon(0.001));
    CHECK(level(heard(ahead, 2.0f), 0) == doctest::Approx(level(heard(ahead, 1.0f), 0)).epsilon(0.15));
}

TEST_CASE("audio: a voice with a delay starts that much later") {
    for (bool hrtf : {false, true}) {
        auto mixer = silent(hrtf);
        mixer->play(mixer->addClip(noise(RATE)), {.position = {0.0f, 0.0f, -1.0f}, .delay = 0.05f});
        auto out = render(*mixer, 4800);
        CHECK(level(out, 0, 0, 2399) < 1e-6);   // the HRTF's arithmetic, 180 dB down
        CHECK(level(out, 0, 2600, 4800) > 0.01);
    }
}

TEST_CASE("audio: turning the HRTF on and off, and moving, does not click") {
    auto mixer = silent();
    // A low tone, so a jump between samples is a click and not the sound.
    std::vector<float> tone(4800);
    for (size_t i = 0; i < tone.size(); i++) tone[i] = 0.5f * std::sin(6.2831853f * 100.0f * float(i) / float(RATE));
    audio::VoiceHandle voice = mixer->play(mixer->addClip(tone), {.position = {1.0f, 0.0f, 0.0f}, .loop = true});
    render(*mixer, 4096);
    std::vector<float> all;
    for (int i = 0; i < 60; i++) {
        mixer->setHrtf(i / 10 % 2 == 1);
        mixer->setPosition(voice, {std::cos(float(i) * 0.1f), 0.0f, std::sin(float(i) * 0.1f)});
        auto part = render(*mixer, 256);
        all.insert(all.end(), part.begin(), part.end());
    }
    float jump = 0.0f;
    for (size_t i = 2; i < all.size(); i++) jump = std::max(jump, std::abs(all[i] - all[i - 2]));
    CHECK(jump < 0.03f);   // the tone's own steepest step is 0.007
}
