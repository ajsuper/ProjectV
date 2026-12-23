#include "audio/mixer.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "miniaudio.h"
#ifdef PROJV_STEAM_AUDIO
#include "steam_audio.h"
#endif

#include "core/log.h"

namespace projv::audio {
namespace {
    // Closer than this a sound has no direction: it goes from all around the head to its own side.
    constexpr float HEAD_RADIUS = 0.25f;
#ifdef PROJV_STEAM_AUDIO
    // Frames the HRTF runs unheard before it is faded to. Its filter starts with no past, so it hears a sound
    // already playing as one that begins at that sample: a click. Longer than the filter (about 5 ms).
    constexpr uint32_t WARM_UP = 1024;
#endif

#ifdef PROJV_STEAM_AUDIO
    void IPLCALL steamLog(IPLLogLevel level, const char* message) {
        if (level == IPL_LOGLEVEL_ERROR) core::error("Steam Audio: {}", message);
        else if (level == IPL_LOGLEVEL_WARNING) core::warn("Steam Audio: {}", message);
    }

    // One per mixer; the audio thread reads it through its voices' effects.
    struct Hrtf {
        const SteamAudio* ipl = nullptr;
        IPLContext       context = nullptr;
        IPLHRTF          hrtf = nullptr;
        IPLAudioSettings settings{};

        bool start(uint32_t sampleRate, uint32_t blockFrames) {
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
        ~Hrtf() {
            if (hrtf) ipl->iplHRTFRelease(&hrtf);
            if (context) ipl->iplContextRelease(&context);
        }
    };
#endif

    // The spatializer: a node of miniaudio's graph, one channel in and two out. The main thread writes
    // the atomics; the audio thread reads them once a block. A block that sees half of a move is one
    // block of a direction between the two.
    struct SpatialNode {
        ma_node_base base{};   // first: miniaudio's node is this address
        uint32_t     blockFrames = 0;
        std::atomic<float> x{0.0f}, y{0.0f}, z{-1.0f};   // unit, the listener's: right, up, back
        std::atomic<float> gain{1.0f};
        std::atomic<float> blend{1.0f};                  // 0 in the head, 1 outside it
        const std::atomic<bool>*  useHrtf = nullptr;
        const std::atomic<float>* width = nullptr;

        // The audio thread's.
        bool  started = false;
        bool  wasHrtf = false;   // what was heard last block
        float lastGain = 0.0f, lastLeft = 0.0f, lastRight = 0.0f, lastWidth = 1.0f;
        std::vector<float> input, left, right;
#ifdef PROJV_STEAM_AUDIO
        Hrtf*             hrtf = nullptr;
        IPLBinauralEffect effect = nullptr;
        uint32_t          warmed = 0;   // frames run since it was turned on
#endif
    };

    void processSpatial(ma_node* node, const float** framesIn, ma_uint32*, float** framesOut, ma_uint32* frameCountOut) {
        SpatialNode& n = *static_cast<SpatialNode*>(node);
        const uint32_t frames = std::min<uint32_t>(*frameCountOut, n.blockFrames);
        *frameCountOut = frames;
        float* out = framesOut[0];

        const float x = n.x.load(std::memory_order_relaxed), blend = n.blend.load(std::memory_order_relaxed);
        const float gain = n.gain.load(std::memory_order_relaxed);
        // Equal power: the same loudness all the way across.
        const float side = x * blend;
        const float left = std::sqrt(0.5f * (1.0f - side)), right = std::sqrt(0.5f * (1.0f + side));
        const float width = n.width->load(std::memory_order_relaxed);
        bool hrtfNow = false;   // heard this block
#ifdef PROJV_STEAM_AUDIO
        const bool wanted = n.effect && n.useHrtf->load(std::memory_order_relaxed);
        if (!n.started && wanted) n.warmed = WARM_UP;   // the sound does begin here
        if (wanted && n.warmed == 0) n.hrtf->ipl->iplBinauralEffectReset(n.effect);
        hrtfNow = wanted && n.warmed >= WARM_UP;
#endif
        if (!n.started) {
            n.started = true;
            n.wasHrtf = hrtfNow;
            n.lastGain = gain;
            n.lastLeft = left;
            n.lastRight = right;
            n.lastWidth = width;
        }

        // The gain moves across the block, so a step in it does not click. The rest of a short block is silence.
        const float step = 1.0f / float(frames ? frames : 1);
        for (uint32_t i = 0; i < frames; i++)
            n.input[i] = framesIn && framesIn[0] ? framesIn[0][i] * (n.lastGain + (gain - n.lastGain) * step * float(i + 1)) : 0.0f;
        std::fill(n.input.begin() + frames, n.input.end(), 0.0f);

        // Turned on (and warmed up) or off, both are heard for one block, faded from one to the other.
        const bool fading = hrtfNow != n.wasHrtf;
        if (!hrtfNow || fading) {
            for (uint32_t i = 0; i < frames; i++) {
                const float t = step * float(i + 1);
                out[2 * i]     = n.input[i] * (n.lastLeft + (left - n.lastLeft) * t);
                out[2 * i + 1] = n.input[i] * (n.lastRight + (right - n.lastRight) * t);
            }
        }
#ifdef PROJV_STEAM_AUDIO
        if (wanted || fading) {
            float* inChannels[1] = {n.input.data()};
            float* outChannels[2] = {n.left.data(), n.right.data()};
            IPLAudioBuffer inBuffer{1, IPLint32(n.blockFrames), inChannels};
            IPLAudioBuffer outBuffer{2, IPLint32(n.blockFrames), outChannels};
            IPLBinauralEffectParams params{};
            params.direction = {x, n.y.load(std::memory_order_relaxed), n.z.load(std::memory_order_relaxed)};
            params.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
            params.spatialBlend = blend;
            params.hrtf = n.hrtf->hrtf;
            n.hrtf->ipl->iplBinauralEffectApply(n.effect, &params, &inBuffer, &outBuffer);
            for (uint32_t i = 0; i < frames && (hrtfNow || fading); i++) {
                const float t = step * float(i + 1);
                const float in = !fading ? 1.0f : hrtfNow ? t : 1.0f - t;
                const float l = fading ? out[2 * i] * (1.0f - in) : 0.0f, r = fading ? out[2 * i + 1] * (1.0f - in) : 0.0f;
                // What the ears share, and what they do not, spread by the width.
                const float mid = 0.5f * (n.left[i] + n.right[i]);
                const float apart = 0.5f * (n.left[i] - n.right[i]) * (n.lastWidth + (width - n.lastWidth) * t);
                out[2 * i]     = l + (mid + apart) * in;
                out[2 * i + 1] = r + (mid - apart) * in;
            }
        }
        n.warmed = wanted ? std::min(n.warmed + n.blockFrames, WARM_UP) : 0;
#endif
        n.wasHrtf = hrtfNow;
        n.lastGain = gain;
        n.lastLeft = left;
        n.lastRight = right;
        n.lastWidth = width;
    }

    // Continuous: called with silence once the sound has ended, so the HRTF's tail rings out.
    ma_node_vtable spatialVtable = {processSpatial, nullptr, 1, 1,
                                    MA_NODE_FLAG_CONTINUOUS_PROCESSING | MA_NODE_FLAG_ALLOW_NULL_INPUT};

    struct Voice {
        std::shared_ptr<const std::vector<float>> samples;
        ma_audio_buffer_ref source{};
        ma_sound            sound{};
        SpatialNode         spatial;
        core::vec3          position{0.0f};
        float               gain = 1.0f, referenceDistance = 1.0f;
        bool                hasSource = false, hasSound = false, hasNode = false;

        ~Voice() {
            // The graph lets go of each before it returns: the audio thread is out of it.
            if (hasSound) ma_sound_uninit(&sound);
            if (hasNode) ma_node_uninit(&spatial.base, nullptr);
            if (hasSource) ma_audio_buffer_ref_uninit(&source);
#ifdef PROJV_STEAM_AUDIO
            if (spatial.effect) spatial.hrtf->ipl->iplBinauralEffectRelease(&spatial.effect);
#endif
        }
    };

    class MiniaudioMixer final : public Mixer {
    public:
        ~MiniaudioMixer() override {
            if (deviceOpen) ma_device_uninit(&device);   // the audio thread stops here
            voices.clear();
            if (engineOpen) ma_engine_uninit(&engine);
        }

        bool start(const MixerConfig& c) {
            config = c;
            if (config.sampleRate < 8000 || config.sampleRate > 384000 || config.blockFrames < 16 || config.blockFrames > 8192) {
                core::error("audio: cannot mix {} frames at a time at {} Hz", config.blockFrames, config.sampleRate);
                return false;
            }
            // The engine has no device of its own: given one it takes the device's block size over ours,
            // and Steam Audio needs one that never changes. It buffers whatever the device asks for.
            ma_engine_config engineConfig = ma_engine_config_init();
            engineConfig.noDevice = MA_TRUE;
            engineConfig.channels = 2;
            engineConfig.sampleRate = config.sampleRate;
            engineConfig.periodSizeInFrames = config.blockFrames;
            if (ma_result result = ma_engine_init(&engineConfig, &engine); result != MA_SUCCESS) {
                core::error("audio: the mixer did not start: {}", ma_result_description(result));
                return false;
            }
            engineOpen = true;
#ifdef PROJV_STEAM_AUDIO
            steam = std::make_unique<Hrtf>();
            if (!steam->start(config.sampleRate, config.blockFrames)) {
                if (steam->ipl) core::warn("audio: Steam Audio did not start; voices are panned");   // else said already
                steam.reset();
            }
#endif
            hrtfOn = config.hrtf && hasHrtf();
            if (config.device) openDevice();
            return true;
        }

        bool hasDevice() const override { return deviceOpen; }

        ClipHandle loadClip(const std::string& path) override {
            ma_decoder_config decoderConfig = ma_decoder_config_init(ma_format_f32, 1, config.sampleRate);
            ma_uint64 frames = 0;
            void* data = nullptr;
            if (ma_result result = ma_decode_file(path.c_str(), &decoderConfig, &frames, &data); result != MA_SUCCESS) {
                core::error("audio: cannot read {}: {}", path, ma_result_description(result));
                return {};
            }
            ClipHandle clip = addClip({static_cast<const float*>(data), size_t(frames)});
            ma_free(data, nullptr);
            return clip;
        }

        ClipHandle addClip(std::span<const float> samples) override {
            if (samples.empty()) {
                core::error("audio: a clip with no samples");
                return {};
            }
            ClipHandle clip{++lastClip};
            clips[clip.id] = std::make_shared<const std::vector<float>>(samples.begin(), samples.end());
            return clip;
        }

        VoiceHandle play(ClipHandle clip, const PlayParams& params) override {
            reap();
            auto found = clips.find(clip.id);
            if (found == clips.end()) return {};
            auto voice = std::make_unique<Voice>();
            voice->samples = found->second;
            voice->position = params.position;
            voice->gain = std::max(params.gain, 0.0f);
            voice->referenceDistance = std::max(params.referenceDistance, 0.01f);
            if (!connect(*voice, params.loop, params.delay)) {
                core::error("audio: a voice could not be started");
                return {};
            }
            VoiceHandle handle{++lastVoice};
            voices[handle.id] = std::move(voice);
            return handle;
        }

        void stop(VoiceHandle voice) override { voices.erase(voice.id); }

        void setPosition(VoiceHandle voice, core::vec3 position) override {
            if (auto found = voices.find(voice.id); found != voices.end()) {
                found->second->position = position;
                place(*found->second);
            }
        }

        bool playing(VoiceHandle voice) const override {
            auto found = voices.find(voice.id);
            return found != voices.end() && !ma_sound_at_end(&found->second->sound);
        }

        void setListener(core::vec3 position, core::vec3 forward, core::vec3 up) override {
            const core::vec3 side = glm::cross(forward, up);
            if (!(glm::length(side) > 1e-6f)) return;   // parallel, zero or not a number: keep the last
            listenerPosition = position;
            listenerForward = glm::normalize(forward);
            listenerRight = glm::normalize(side);
            listenerUp = glm::cross(listenerRight, listenerForward);
            for (auto& [id, voice] : voices) place(*voice);
        }

        bool hasHrtf() const override {
#ifdef PROJV_STEAM_AUDIO
            return steam != nullptr;
#else
            return false;
#endif
        }
        void setHrtf(bool on) override { hrtfOn = on && hasHrtf(); }
        bool hrtf() const override { return hrtfOn; }
        void setWidth(float width) override {
            if (std::isfinite(width)) earWidth = glm::clamp(width, 0.0f, 4.0f);
        }
        float width() const override { return earWidth; }

        bool render(std::span<float> interleaved) override {
            if (config.device) return false;
            return ma_engine_read_pcm_frames(&engine, interleaved.data(), interleaved.size() / 2, nullptr) == MA_SUCCESS;
        }

    private:
        static void fillDevice(ma_device* device, void* out, const void*, ma_uint32 frames) {
            ma_engine_read_pcm_frames(static_cast<ma_engine*>(device->pUserData), out, frames, nullptr);
        }

        void openDevice() {
            ma_device_config deviceConfig = ma_device_config_init(ma_device_type_playback);
            deviceConfig.playback.format = ma_format_f32;
            deviceConfig.playback.channels = 2;
            deviceConfig.sampleRate = config.sampleRate;
            deviceConfig.periodSizeInFrames = config.blockFrames;
            deviceConfig.dataCallback = fillDevice;
            deviceConfig.pUserData = &engine;
            ma_result result = ma_device_init(nullptr, &deviceConfig, &device);
            if (result == MA_SUCCESS) {
                deviceOpen = true;
                result = ma_device_start(&device);
                if (result != MA_SUCCESS) {
                    ma_device_uninit(&device);
                    deviceOpen = false;
                }
            }
            if (deviceOpen) core::info("audio: {} through {}", device.playback.name, ma_get_backend_name(device.pContext->backend));
            else core::warn("audio: no sound device ({}); running silent", ma_result_description(result));
        }

        bool connect(Voice& voice, bool loop, float delay) {
            SpatialNode& node = voice.spatial;
            node.blockFrames = config.blockFrames;
            node.useHrtf = &hrtfOn;
            node.width = &earWidth;
            node.input.resize(config.blockFrames);
            node.left.resize(config.blockFrames);
            node.right.resize(config.blockFrames);
#ifdef PROJV_STEAM_AUDIO
            if (steam) {
                node.hrtf = steam.get();
                IPLBinauralEffectSettings effectSettings{steam->hrtf};
                if (steam->ipl->iplBinauralEffectCreate(steam->context, &steam->settings, &effectSettings, &node.effect) != IPL_STATUS_SUCCESS)
                    node.effect = nullptr;   // this voice is panned
            }
#endif
            place(voice);

            const ma_uint32 channelsIn = 1, channelsOut = 2;
            ma_node_config nodeConfig = ma_node_config_init();
            nodeConfig.vtable = &spatialVtable;
            nodeConfig.pInputChannels = &channelsIn;
            nodeConfig.pOutputChannels = &channelsOut;
            if (ma_node_init(ma_engine_get_node_graph(&engine), &nodeConfig, nullptr, &node.base) != MA_SUCCESS) return false;
            voice.hasNode = true;

            if (ma_audio_buffer_ref_init(ma_format_f32, 1, voice.samples->data(), voice.samples->size(), &voice.source) != MA_SUCCESS)
                return false;
            voice.source.sampleRate = config.sampleRate;
            voice.hasSource = true;

            ma_sound_config soundConfig = ma_sound_config_init_2(&engine);
            soundConfig.pDataSource = &voice.source;
            soundConfig.channelsOut = 1;
            soundConfig.flags = MA_SOUND_FLAG_NO_SPATIALIZATION | MA_SOUND_FLAG_NO_PITCH | MA_SOUND_FLAG_NO_DEFAULT_ATTACHMENT;
            if (ma_sound_init_ex(&engine, &soundConfig, &voice.sound) != MA_SUCCESS) return false;
            voice.hasSound = true;
            ma_sound_set_looping(&voice.sound, loop);
            if (delay > 0.0f && std::isfinite(delay))
                ma_sound_set_start_time_in_pcm_frames(&voice.sound,
                    ma_engine_get_time_in_pcm_frames(&engine) + ma_uint64(double(delay) * config.sampleRate + 0.5));

            return ma_node_attach_output_bus(&voice.sound, 0, &node.base, 0) == MA_SUCCESS &&
                   ma_node_attach_output_bus(&node.base, 0, ma_engine_get_endpoint(&engine), 0) == MA_SUCCESS &&
                   ma_sound_start(&voice.sound) == MA_SUCCESS;
        }

        // Where the listener hears the voice, for its next block.
        void place(Voice& voice) {
            const core::vec3 offset = voice.position - listenerPosition;
            const float distance = glm::length(offset);
            if (!std::isfinite(distance)) return;
            SpatialNode& node = voice.spatial;
            if (distance > 1e-4f) {
                const core::vec3 direction = offset / distance;
                node.x.store(glm::clamp(glm::dot(direction, listenerRight), -1.0f, 1.0f), std::memory_order_relaxed);
                node.y.store(glm::dot(direction, listenerUp), std::memory_order_relaxed);
                node.z.store(-glm::dot(direction, listenerForward), std::memory_order_relaxed);
            }
            node.blend.store(std::min(distance / HEAD_RADIUS, 1.0f), std::memory_order_relaxed);
            node.gain.store(voice.gain * voice.referenceDistance / std::max(distance, voice.referenceDistance), std::memory_order_relaxed);
        }

        // Voices that have ended.
        void reap() {
            std::erase_if(voices, [](const auto& entry) { return ma_sound_at_end(&entry.second->sound); });
        }

        MixerConfig config;
        ma_engine   engine{};
        ma_device   device{};
        bool        engineOpen = false, deviceOpen = false;
        std::atomic<bool>  hrtfOn{false};
        std::atomic<float> earWidth{1.0f};
#ifdef PROJV_STEAM_AUDIO
        std::unique_ptr<Hrtf> steam;   // outlives the voices (cleared by the destructor)
#endif
        std::unordered_map<uint32_t, std::shared_ptr<const std::vector<float>>> clips;
        std::unordered_map<uint32_t, std::unique_ptr<Voice>> voices;
        uint32_t lastClip = 0, lastVoice = 0;
        core::vec3 listenerPosition{0.0f}, listenerForward{0.0f, 0.0f, -1.0f}, listenerRight{1.0f, 0.0f, 0.0f},
                   listenerUp{0.0f, 1.0f, 0.0f};
    };
}

    std::unique_ptr<Mixer> Mixer::create(const MixerConfig& config) {
        auto mixer = std::make_unique<MiniaudioMixer>();
        if (!mixer->start(config)) return nullptr;
        return mixer;
    }
}
