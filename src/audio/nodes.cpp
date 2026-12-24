#include "nodes.h"

#include <algorithm>
#include <cmath>

#include "core/log.h"

namespace projv::audio {
namespace {
    // Frames the HRTF runs unheard before it is faded to. Its filter starts with no past, so it hears a sound
    // already playing as one that begins at that sample: a click. Longer than the filter (about 5 ms).
    [[maybe_unused]] constexpr uint32_t WARM_UP = 1024;
    // Frames a voice is kept once it is closing: its fade, and the filter ringing out.
    constexpr uint32_t TAIL = 1024;

#ifdef PROJV_STEAM_AUDIO
    void IPLCALL steamLog(IPLLogLevel level, const char* message) {
        if (level == IPL_LOGLEVEL_ERROR) core::error("Steam Audio: {}", message);
        else if (level == IPL_LOGLEVEL_WARNING) core::warn("Steam Audio: {}", message);
    }
#endif

    template<typename Node>
    void processNode(ma_node* node, const float** framesIn, ma_uint32*, float** framesOut, ma_uint32* frameCountOut) {
        static_cast<Node*>(node)->process(framesIn ? framesIn[0] : nullptr, framesOut[0], *frameCountOut);
    }

    // Continuous: called with silence once what runs into it has ended, so a tail rings out.
    constexpr ma_uint32 NODE_FLAGS = MA_NODE_FLAG_CONTINUOUS_PROCESSING | MA_NODE_FLAG_ALLOW_NULL_INPUT;
    ma_node_vtable spatialVtable = {processNode<SpatialNode>, nullptr, 1, 1, NODE_FLAGS};
    ma_node_vtable busVtable = {processNode<BusNode>, nullptr, 1, 1, NODE_FLAGS};

    bool openNode(ma_engine& engine, ma_node_vtable& vtable, ma_uint32 channelsIn, ma_uint32 channelsOut, ma_node_base& base) {
        ma_node_config config = ma_node_config_init();
        config.vtable = &vtable;
        config.pInputChannels = &channelsIn;
        config.pOutputChannels = &channelsOut;
        return ma_node_init(ma_engine_get_node_graph(&engine), &config, nullptr, &base) == MA_SUCCESS;
    }
}

#ifdef PROJV_STEAM_AUDIO
    bool Hrtf::start(uint32_t sampleRate, uint32_t blockFrames) {
        ipl = steamAudio();
        if (!ipl) return false;
        IPLContextSettings contextSettings{};
        contextSettings.version = STEAMAUDIO_VERSION;
        contextSettings.logCallback = steamLog;
        contextSettings.simdLevel = IPL_SIMDLEVEL_AVX2;   // what the CPU has, up to this
        if (ipl->iplContextCreate(&contextSettings, &context) != IPL_STATUS_SUCCESS) return false;
        settings.samplingRate = IPLint32(sampleRate);
        settings.frameSize = IPLint32(blockFrames);
        IPLHRTFSettings hrtfSettings{};
        hrtfSettings.type = IPL_HRTFTYPE_DEFAULT;
        hrtfSettings.volume = 1.0f;
        return ipl->iplHRTFCreate(context, &settings, &hrtfSettings, &hrtf) == IPL_STATUS_SUCCESS;
    }

    Hrtf::~Hrtf() {
        if (hrtf) ipl->iplHRTFRelease(&hrtf);
        if (context) ipl->iplContextRelease(&context);
    }
#endif

    bool SpatialNode::open(ma_engine& engine, const Hearing& hearing, uint32_t blockFrames) {
        this->hearing = &hearing;
        this->blockFrames = blockFrames;
        input.resize(blockFrames);
        left.resize(blockFrames);
        right.resize(blockFrames);
#ifdef PROJV_STEAM_AUDIO
        if (hrtf) {
            IPLAudioSettings settings = hrtf->settings;
            IPLBinauralEffectSettings effectSettings{hrtf->hrtf};
            if (hrtf->ipl->iplBinauralEffectCreate(hrtf->context, &settings, &effectSettings, &effect) != IPL_STATUS_SUCCESS)
                effect = nullptr;   // this voice is panned
        }
#endif
        const float CROSSOVERS[2] = {500.0f, 4000.0f};
        for (int c = 0; c < 2; c++) follow[c] = 1.0f - std::exp(-6.2831853f * CROSSOVERS[c] / float(ma_engine_get_sample_rate(&engine)));
        opened = openNode(engine, spatialVtable, 1, CHANNELS, base);
        return opened;
    }

    SpatialNode::~SpatialNode() {
        if (opened) ma_node_uninit(&base, nullptr);   // the audio thread is out of it when this returns
#ifdef PROJV_STEAM_AUDIO
        if (effect) hrtf->ipl->iplBinauralEffectRelease(&effect);
#endif
    }

    // At most a block of frames: the graph is made to run in whole blocks.
    void SpatialNode::process(const float* in, float* out, uint32_t frames) {
        frames = std::min(frames, blockFrames);
        const float toRight = x.load(std::memory_order_relaxed), outside = blend.load(std::memory_order_relaxed);
        const bool  ending = closing.load(std::memory_order_relaxed);
        const float level = ending ? 0.0f : gain.load(std::memory_order_relaxed);
        const float bands[3] = {low.load(std::memory_order_relaxed), middle.load(std::memory_order_relaxed),
                                high.load(std::memory_order_relaxed)};
        const float send[3] = {ending ? 0.0f : sendLow.load(std::memory_order_relaxed), ending ? 0.0f : sendMiddle.load(std::memory_order_relaxed),
                               ending ? 0.0f : sendHigh.load(std::memory_order_relaxed)};
        // Equal power: the same loudness all the way across.
        const float side = toRight * outside;
        const float panLeft = std::sqrt(0.5f * (1.0f - side)), panRight = std::sqrt(0.5f * (1.0f + side));
        const float spread = hearing->width.load(std::memory_order_relaxed);
        bool hrtfNow = false;   // heard this block
#ifdef PROJV_STEAM_AUDIO
        const bool wanted = effect && hearing->hrtf.load(std::memory_order_relaxed);
        if (!started && wanted) warmed = WARM_UP;   // the sound does begin here
        if (wanted && warmed == 0) hrtf->ipl->iplBinauralEffectReset(effect);
        hrtfNow = wanted && warmed >= WARM_UP;
#endif
        if (!started) {
            started = true;
            wasHrtf = hrtfNow;
            lastGain = level;
            lastLeft = panLeft;
            lastRight = panRight;
            lastWidth = spread;
            std::copy(bands, bands + 3, lastBands);
            std::copy(send, send + 3, lastSend);
        }

        // The level moves across the block, so a step in it does not click. The rest of a short block is silence.
        const float step = 1.0f / float(frames ? frames : 1);
        for (uint32_t i = 0; i < frames; i++)
            input[i] = in ? in[i] * (lastGain + (level - lastGain) * step * float(i + 1)) : 0.0f;
        std::fill(input.begin() + frames, input.end(), 0.0f);

        // What goes round the room, in the same three bands: it went another way, not through the wall.
        const bool sends = send[0] + send[1] + send[2] + lastSend[0] + lastSend[1] + lastSend[2] > 0.0f;
        for (uint32_t i = 0; i < frames; i++) {
            out[3 * i + 2] = 0.0f;
            if (!sends || !in) continue;
            const float sound = in[i], t = step * float(i + 1);
            for (int c = 0; c < 2; c++) sendUnder[c] += (sound - sendUnder[c]) * follow[c];
            auto at = [&](int band) { return lastSend[band] + (send[band] - lastSend[band]) * t; };
            out[3 * i + 2] = sendUnder[0] * at(0) + (sendUnder[1] - sendUnder[0]) * at(1) + (sound - sendUnder[1]) * at(2);
        }
        std::copy(send, send + 3, lastSend);

        // Split in three, each at its own level. The parts add up to the sound again, so all of each is the
        // sound untouched, and coming from there or going back does not click.
        const bool whole = bands[0] == 1.0f && bands[1] == 1.0f && bands[2] == 1.0f && std::equal(bands, bands + 3, lastBands);
        for (uint32_t i = 0; i < frames; i++) {
            const float sound = input[i], t = step * float(i + 1);
            for (int c = 0; c < 2; c++) under[c] += (sound - under[c]) * follow[c];
            if (whole) continue;
            auto at = [&](int band) { return lastBands[band] + (bands[band] - lastBands[band]) * t; };
            input[i] = under[0] * at(0) + (under[1] - under[0]) * at(1) + (sound - under[1]) * at(2);
        }
        std::copy(bands, bands + 3, lastBands);

        // Turned on (and warmed up) or off, both are heard for one block, faded from one to the other.
        const bool fading = hrtfNow != wasHrtf;
        if (!hrtfNow || fading) {
            for (uint32_t i = 0; i < frames; i++) {
                const float t = step * float(i + 1);
                out[3 * i]     = input[i] * (lastLeft + (panLeft - lastLeft) * t);
                out[3 * i + 1] = input[i] * (lastRight + (panRight - lastRight) * t);
            }
        }
#ifdef PROJV_STEAM_AUDIO
        if (wanted || fading) {
            float* inChannels[1] = {input.data()};
            float* outChannels[2] = {left.data(), right.data()};
            IPLAudioBuffer inBuffer{1, IPLint32(blockFrames), inChannels};
            IPLAudioBuffer outBuffer{2, IPLint32(blockFrames), outChannels};
            IPLBinauralEffectParams params{};
            params.direction = {toRight, y.load(std::memory_order_relaxed), z.load(std::memory_order_relaxed)};
            params.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
            params.spatialBlend = outside;
            params.hrtf = hrtf->hrtf;
            hrtf->ipl->iplBinauralEffectApply(effect, &params, &inBuffer, &outBuffer);
            for (uint32_t i = 0; i < frames && (hrtfNow || fading); i++) {
                const float t = step * float(i + 1);
                const float share = !fading ? 1.0f : hrtfNow ? t : 1.0f - t;
                const float l = fading ? out[3 * i] * (1.0f - share) : 0.0f, r = fading ? out[3 * i + 1] * (1.0f - share) : 0.0f;
                // What the ears share, and what they do not, set apart by it.
                const float mid = 0.5f * (left[i] + right[i]);
                const float apart = 0.5f * (left[i] - right[i]) * (lastWidth + (spread - lastWidth) * t);
                out[3 * i]     = l + (mid + apart) * share;
                out[3 * i + 1] = r + (mid - apart) * share;
            }
        }
        warmed = wanted ? std::min(warmed + blockFrames, WARM_UP) : 0;
#endif
        wasHrtf = hrtfNow;
        lastGain = level;
        lastLeft = panLeft;
        lastRight = panRight;
        lastWidth = spread;
        // Silent from here but for the filter's tail.
        if (ending && (closedFrames += frames) >= TAIL) closed.store(true, std::memory_order_release);
    }

    void Limiter::process(float* io, uint32_t frames, uint32_t sampleRate) {
        const float letGo = 1.0f - std::exp(-1.0f / (0.12f * float(sampleRate)));   // back up over about 0.1 s
        for (uint32_t i = 0; i < frames; i++, at = (at + 1) % LOOK) {
            float* in = io + 2 * i;
            const float peak = std::max(std::fabs(in[0]), std::fabs(in[1]));
            needed[at] = peak > CEILING ? CEILING / peak : 1.0f;
            quiet = needed[at] < 1.0f ? 0 : std::min(quiet + 1, 2 * LOOK);
            if (quiet >= 2 * LOOK && now > 0.9999f) {
                now = 1.0f;
                held[at] = 1.0f;
                sum = LOOK;   // and what adding and taking away left over is gone
            } else {
                const float least = quiet >= LOOK ? 1.0f : *std::min_element(needed, needed + LOOK);
                now = least < now ? least : now + (least - now) * letGo;
                sum += double(now) - double(held[at]);
                held[at] = now;
            }
            const float gain = std::min(float(sum / LOOK), 1.0f);
            const uint32_t oldest = (at + 1) % LOOK;
            sound[2 * at] = in[0];
            sound[2 * at + 1] = in[1];
            in[0] = sound[2 * oldest] * gain;
            in[1] = sound[2 * oldest + 1] * gain;
        }
    }

    bool BusNode::open(ma_engine& engine) {
        sampleRate = ma_engine_get_sample_rate(&engine);
        if (room) reverb.open(sampleRate, 0);
        opened = openNode(engine, busVtable, CHANNELS, room ? 2 : CHANNELS, base);
        return opened;
    }

    BusNode::~BusNode() {
        if (opened) ma_node_uninit(&base, nullptr);
    }

    void BusNode::setPaused(bool on) {
        paused.store(on);
        if (!on) ma_node_set_state(&base, ma_node_state_started);
    }

    void BusNode::process(const float* in, float* out, uint32_t frames) {
        const bool  pausing = paused.load();
        const float to = pausing ? 0.0f : gain.load(std::memory_order_relaxed);
        if (!started) {
            started = true;
            lastGain = to;
        }
        const float step = 1.0f / float(frames ? frames : 1);
        for (uint32_t i = 0; i < frames; i++) {
            const float g = lastGain + (to - lastGain) * step * float(i + 1);
            const uint32_t channels = room ? 2 : CHANNELS;
            for (uint32_t c = 0; c < channels; c++) out[channels * i + c] = in ? in[CHANNELS * i + c] * g : 0.0f;
        }
        lastGain = to;
        if (room && in) reverb.process(in + 2, CHANNELS, out, frames, *room);
        if (limited) limiter.process(out, frames, sampleRate);
        if (pausing) {
            // Faded out: nothing upstream is read until it is started again. Unpaused since, it is not stopped.
            ma_node_set_state(&base, ma_node_state_stopped);
            if (!paused.load()) ma_node_set_state(&base, ma_node_state_started);
        }
    }
}
