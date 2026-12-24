#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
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
    render(*mixer, 512);   // its fade, and what was already mixed
    CHECK(level(render(*mixer, 4096), 0) == 0.0);
}

TEST_CASE("audio: with every voice taken, the least worth hearing gives way") {
    audio::MixerConfig config;
    config.device = false;
    config.voices = 3;
    auto mixer = audio::Mixer::create(config);
    audio::ClipHandle clip = mixer->addClip(noise(RATE));
    auto playAt = [&](float distance, int priority) {
        return mixer->play(clip, {.position = {0.0f, 0.0f, -distance}, .loop = true, .priority = priority});
    };
    audio::VoiceHandle music = playAt(50.0f, 1), close = playAt(2.0f, 0), distant = playAt(20.0f, 0);
    CHECK(mixer->voiceCount() == 3);
    CHECK_FALSE(playAt(30.0f, 0));   // quieter than any it could replace: the music is worth more
    CHECK(mixer->playing(distant));
    audio::VoiceHandle nearer = playAt(5.0f, 0);
    CHECK(nearer);
    CHECK_FALSE(mixer->playing(distant));
    CHECK(mixer->playing(music));
    CHECK(mixer->playing(close));
    mixer->setListener({0.0f, 0.0f, -40.0f}, {0.0f, 0.0f, -1.0f});   // now 38 m from `close`, 35 m from `nearer`
    CHECK(playAt(45.0f, 0));
    CHECK_FALSE(mixer->playing(close));
    CHECK(mixer->playing(nearer));
    CHECK(mixer->voiceCount() == 3);
    // The slot is someone else's: the old handle reaches nobody.
    mixer->stop(distant);
    mixer->stop(close);
    CHECK(mixer->voiceCount() == 3);
}

TEST_CASE("audio: voices that end give their places back") {
    audio::MixerConfig config;
    config.device = false;
    config.voices = 4;
    auto mixer = audio::Mixer::create(config);
    audio::ClipHandle clip = mixer->addClip(noise(1000));
    for (int round = 0; round < 50; round++) {
        for (int i = 0; i < 4; i++) CHECK(mixer->play(clip));
        CHECK_FALSE(mixer->play(clip));
        render(*mixer, 2048);
        mixer->update();
        CHECK(mixer->voiceCount() == 0);
    }
}

TEST_CASE("audio: a bus sets the volume of what plays on it, and of the buses into it") {
    auto loudness = [](float master, float effects, float inner) {
        auto mixer = silent(false);
        audio::BusHandle outer = mixer->addBus(), nested = mixer->addBus(outer);
        mixer->setBusGain({}, master);
        mixer->setBusGain(outer, effects);
        mixer->setBusGain(nested, inner);
        mixer->play(mixer->addClip(noise(RATE)), {.position = {0.0f, 0.0f, -1.0f}, .bus = nested});
        return level(render(*mixer, 4096), 0);
    };
    const double full = loudness(1.0f, 1.0f, 1.0f);
    CHECK(full > 0.0);
    CHECK(loudness(0.5f, 1.0f, 1.0f) == doctest::Approx(full / 2.0));
    CHECK(loudness(0.5f, 0.5f, 0.5f) == doctest::Approx(full / 8.0));
    CHECK(loudness(1.0f, 0.0f, 1.0f) == 0.0);
}

TEST_CASE("audio: a paused bus holds its voices where they are, and the rest play on") {
    auto mixer = silent(false);
    std::vector<float> ramp(RATE);   // a sample says when it was
    for (size_t i = 0; i < ramp.size(); i++) ramp[i] = float(i) / float(RATE);
    audio::BusHandle game = mixer->addBus();
    audio::VoiceHandle voice = mixer->play(mixer->addClip(ramp), {.position = {0.0f, 0.0f, -1.0f}, .bus = game});
    auto before = render(*mixer, 2560);
    mixer->setBusPaused(game, true);
    render(*mixer, 256);   // fades out
    CHECK(level(render(*mixer, 100 * 256), 0) == 0.0);   // whole blocks: nothing mixed is left over
    CHECK(mixer->playing(voice));
    audio::VoiceHandle menu = mixer->play(mixer->addClip(noise(RATE)), {.position = {0.0f, 0.0f, -1.0f}});
    CHECK(level(render(*mixer, 2560), 0) > 0.0);
    mixer->stop(menu);
    render(*mixer, 512);
    mixer->setBusPaused(game, false);
    auto after = render(*mixer, 2560);
    // One block faded out and one faded in, then on as if nothing had been.
    CHECK(after[2 * 1000] - before[2 * 2000] == doctest::Approx((2560 + 256 + 1000 - 2000) / double(RATE) * std::sqrt(0.5)).epsilon(0.001));
    mixer->setBusPaused(game, true);
    mixer->setBusPaused(game, false);   // before the mix has noticed
    render(*mixer, 512);
    CHECK(level(render(*mixer, 2560), 0) > 0.0);
}

TEST_CASE("audio: a streamed clip is the clip") {
    const std::string path = std::string(PROJV_AUDIO_ASSETS) + "/chill_lofi.ogg";
    auto heard = [&](bool stream) {
        auto mixer = silent(false);
        audio::ClipHandle song = mixer->loadClip(path, {.stream = stream});
        REQUIRE(song);
        mixer->play(song, {.position = {0.0f, 0.0f, -1.0f}, .loop = true});
        return render(*mixer, RATE);   // within what is read before it starts
    };
    auto whole = heard(false), streamed = heard(true);
    double worst = 0.0;
    for (size_t i = 0; i < whole.size(); i++) worst = std::max(worst, double(std::abs(whole[i] - streamed[i])));
    CHECK(level(whole, 0) > 0.0);
    CHECK(worst < 1e-3);
    auto mixer = silent(false);
    CHECK_FALSE(mixer->loadClip("no/such/file.ogg", {.stream = true}));
}

TEST_CASE("audio: played for real, a clip ends in its own time, device or none") {
    auto mixer = audio::Mixer::create();   // the machine's device; on one without, only the clock
    REQUIRE(mixer);
    std::vector<float> none(16);
    CHECK_FALSE(mixer->render(none));   // the device's to pull
    audio::VoiceHandle voice = mixer->play(mixer->addClip(noise(4800)), {.gain = 0.0f});   // unheard
    CHECK(mixer->playing(voice));
    for (int i = 0; i < 300 && mixer->playing(voice); i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        mixer->update();
    }
    CHECK_FALSE(mixer->playing(voice));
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

TEST_CASE("audio: too much at once is turned down, not clipped, and nothing else is touched") {
    auto mixed = [](bool limiter, int voices) {
        audio::MixerConfig config;
        config.sampleRate = RATE;
        config.device = false;
        config.hrtf = false;
        config.limiter = limiter;
        auto mixer = audio::Mixer::create(config);
        REQUIRE(mixer);
        std::vector<float> tone(RATE);
        for (size_t i = 0; i < tone.size(); i++) tone[i] = 0.5f * std::sin(6.2831853f * 200.0f * float(i) / float(RATE));
        const auto clip = mixer->addClip(tone);
        for (int i = 0; i < voices; i++) mixer->play(clip, {.position = {0.0f, 0.0f, -1.0f}});
        return render(*mixer, RATE / 2);
    };
    auto peak = [](const std::vector<float>& x) {
        float most = 0.0f;
        for (float s : x) most = std::max(most, std::fabs(s));
        return most;
    };
    CHECK(peak(mixed(false, 8)) > 1.0f);
    const auto loud = mixed(true, 8);
    CHECK(peak(loud) <= 0.967f);
    CHECK(peak(loud) > 0.9f);
    // Still the tone: a flat top would not be level's 1 / sqrt(2) of the peak.
    CHECK(level(loud, 0) / peak(loud) == doctest::Approx(0.7071).epsilon(0.03));

    const auto as = mixed(false, 1), late = mixed(true, 1);   // 63 frames later, and the same to the bit
    bool same = true;
    for (size_t i = 0; i + 126 < as.size(); i++) same = same && as[i] == late[i + 126];
    CHECK(same);
}

TEST_CASE("audio: a room gives back what is sent to it, falling as fast as it is told") {
    // One click sent round a room, and nothing of it straight.
    auto echo = [](core::vec3 decay, core::vec3 send, float delay = 0.0f, bool paused = false) {
        auto mixer = silent(false);
        REQUIRE(mixer);
        mixer->setRoom({.decay = decay, .delay = delay});
        std::vector<float> burst = noise(RATE / 100);
        burst.resize(RATE / 2, 0.0f);
        const auto bus = mixer->addBus();
        mixer->play(mixer->addClip(burst), {.position = {0.0f, 0.0f, -1.0f}, .bus = bus, .bands = core::vec3(0.0f), .send = send});
        if (paused) mixer->setBusPaused(bus, true);
        return render(*mixer, 3 * RATE);
    };
    auto energy = [](const std::vector<float>& x, double from, double to) {
        double sum = 0.0;
        for (size_t i = 2 * size_t(from * RATE); i < 2 * size_t(to * RATE); i++) sum += double(x[i]) * x[i];
        return sum;
    };
    double sent = 0.0;
    for (float s : noise(RATE / 100)) sent += double(s) * s;

    for (float seconds : {0.3f, 1.0f, 2.5f}) {
        CAPTURE(seconds);
        const auto x = echo(core::vec3(seconds), core::vec3(1.0f));
        CHECK(energy(x, 0.0, 3.0) / sent == doctest::Approx(1.0).epsilon(0.2));
        // Four tenths of the decay later, 24 dB of the 60.
        const double a = energy(x, 0.1 * seconds, 0.3 * seconds), b = energy(x, 0.5 * seconds, 0.7 * seconds);
        CHECK(10.0 * std::log10(a / b) == doctest::Approx(24.0).epsilon(0.12));
        // Both ears as much, and not the same.
        double l = 0.0, r = 0.0, both = 0.0;
        for (size_t i = 0; i < x.size(); i += 2) { l += double(x[i]) * x[i]; r += double(x[i + 1]) * x[i + 1]; both += double(x[i]) * x[i + 1]; }
        CHECK(l / r == doctest::Approx(1.0).epsilon(0.25));
        CHECK(std::abs(both) / std::sqrt(l * r) < 0.25);
    }
    // Treble that dies first; half as loud a send, a quarter of the energy; a later start.
    const auto dull = echo({2.0f, 1.5f, 0.3f}, core::vec3(1.0f));
    auto treble = [&](double from, double to) {
        double bent = 0.0;
        for (size_t i = 2 * size_t(from * RATE) + 4; i < 2 * size_t(to * RATE); i++) {
            const double bend = double(dull[i]) - 2.0 * dull[i - 2] + dull[i - 4];
            bent += bend * bend;
        }
        return bent / energy(dull, from, to);
    };
    CHECK(treble(0.6, 0.9) < 0.2 * treble(0.0, 0.1));
    const double whole = energy(echo(core::vec3(1.0f), core::vec3(1.0f)), 0.0, 3.0);
    CHECK(energy(echo(core::vec3(1.0f), core::vec3(0.5f)), 0.0, 3.0) == doctest::Approx(0.25 * whole).epsilon(0.01));
    CHECK(energy(echo(core::vec3(1.0f), core::vec3(1.0f), 0.1f), 0.0, 0.09) < 0.02 * whole);
    CHECK(energy(echo(core::vec3(1.0f), core::vec3(1.0f), 0.1f), 0.0, 3.0) == doctest::Approx(whole).epsilon(0.1));
    // No room, nothing sent, or its bus paused: silence, all of it.
    CHECK(energy(echo(core::vec3(0.0f), core::vec3(1.0f)), 0.0, 3.0) == 0.0);
    CHECK(energy(echo(core::vec3(1.0f), core::vec3(0.0f)), 0.0, 3.0) == 0.0);
    // It cannot run away, however long, whichever band is the longest.
    for (core::vec3 decay : {core::vec3(30.0f), core::vec3(30.0f, 0.1f, 30.0f), core::vec3(0.1f, 30.0f, 0.1f), core::vec3(1e9f)}) {
        const auto x = echo(decay, core::vec3(1.0f));
        CHECK(energy(x, 2.0, 3.0) <= energy(x, 0.5, 1.5));
    }
}

TEST_CASE("audio: a WAV file is read, its channels mixed to one, at the mixer's rate") {
    const auto path = std::filesystem::temp_directory_path() /
        ("projv_test_audio_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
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
    CHECK_FALSE(audio::Mixer::create({.voices = 0, .device = false}));
    auto mixer = silent();
    CHECK_FALSE(mixer->loadClip("no/such/file.ogg"));
    CHECK_FALSE(mixer->addClip({}));
    CHECK_FALSE(mixer->play({}));
    mixer->stop({});
    mixer->setPosition({7}, core::vec3(0.0f));
    mixer->setBusGain({99}, 0.0f);
    mixer->setBusPaused({99}, true);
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

TEST_CASE("audio: a voice's bands take from its low, middle and high, and all of each is the sound untouched") {
    auto heard = [](float hertz, core::vec3 bands) {
        std::vector<float> tone(RATE);
        for (size_t i = 0; i < tone.size(); i++) tone[i] = 0.5f * std::sin(6.2831853f * hertz * float(i) / float(RATE));
        auto mixer = silent(false);
        mixer->play(mixer->addClip(tone), {.position = {0.0f, 0.0f, -1.0f}, .bands = bands});
        return level(render(*mixer, RATE / 2), 0);
    };
    const core::vec3 all(1.0f), muffled(1.0f, 0.1f, 0.0f);
    CHECK(heard(60.0f, muffled) > 0.9 * heard(60.0f, all));
    CHECK(heard(1500.0f, muffled) < 0.5 * heard(1500.0f, all));
    CHECK(heard(12000.0f, muffled) < 0.15 * heard(12000.0f, all));
    CHECK(heard(1000.0f, core::vec3(0.0f)) == 0.0);

    // Changed as it plays, it does not click: no step bigger than the tone's own.
    std::vector<float> tone(RATE);
    for (size_t i = 0; i < tone.size(); i++) tone[i] = 0.5f * std::sin(6.2831853f * 200.0f * float(i) / float(RATE));
    auto mixer = silent(false);
    audio::VoiceHandle voice = mixer->play(mixer->addClip(tone), {.position = {0.0f, 0.0f, -1.0f}});
    double worst = 0.0;
    float last = 0.0f;
    for (int i = 0; i < 40; i++) {
        mixer->setBands(voice, i % 2 ? core::vec3(0.0f) : all);
        auto out = render(*mixer, 256);
        for (size_t s = 0; s < out.size(); s += 2) {
            if (i > 0) worst = std::max(worst, double(std::abs(out[s] - last)));
            last = out[s];
        }
    }
    CHECK(worst < 0.02);
}
