#include "audio/mixer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nodes.h"

#include "core/log.h"

namespace projv::audio {
namespace {
    using Clock = std::chrono::steady_clock;
    constexpr auto LOOK_AGAIN = std::chrono::seconds(3);   // for a device, while there is none
    constexpr auto STALLED = std::chrono::seconds(1);      // a device that has asked for nothing this long has gone

    // What pulls the mix: the default device, or with none, miniaudio's null one, which only keeps time.
    class Output {
    public:
        // Null if it cannot be opened. Not started: two outputs must never pull one engine at once.
        static std::unique_ptr<Output> open(ma_engine& engine, const MixerConfig& config, bool real) {
            auto output = std::make_unique<Output>();
            output->engine = &engine;
            output->real = real;
            const ma_backend nothing = ma_backend_null;
            if (!real) {
                if (ma_context_init(&nothing, 1, nullptr, &output->context) != MA_SUCCESS) return nullptr;
                output->contextOpen = true;
            }
            ma_device_config deviceConfig = ma_device_config_init(ma_device_type_playback);
            deviceConfig.playback.format = ma_format_f32;
            deviceConfig.playback.channels = 2;
            deviceConfig.sampleRate = config.sampleRate;
            deviceConfig.periodSizeInFrames = config.blockFrames;
            deviceConfig.dataCallback = fill;
            deviceConfig.notificationCallback = notice;
            deviceConfig.pUserData = output.get();
            output->deviceOpen = ma_device_init(real ? nullptr : &output->context, &deviceConfig, &output->device) == MA_SUCCESS;
            // Asked for the machine's device, miniaudio tries its null one last: that is having none.
            if (!output->deviceOpen || (real && output->device.pContext->backend == ma_backend_null)) return nullptr;
            return output;
        }
        Output() = default;
        Output(const Output&) = delete;
        Output& operator=(const Output&) = delete;
        ~Output() {
            if (deviceOpen) {
                // Stopped first: closing alone waits for the device's thread without waking it, for ever when a
                // PulseAudio stream has gone.
                ma_device_stop(&device);
                ma_device_uninit(&device);
            }
            if (contextOpen) ma_context_uninit(&context);
        }

        bool start() {
            lastAsked = Clock::now().time_since_epoch().count();
            return ma_device_start(&device) == MA_SUCCESS;
        }
        // It pulls the mix no more once this returns, so another may.
        void letGo() {
            std::lock_guard lock(pulling);
            engine = nullptr;
        }
        bool isReal() const { return real; }
        // Told so, or not: a PulseAudio stream can go without a word.
        bool isLost() const {
            return lost || Clock::now().time_since_epoch() - Clock::duration(lastAsked.load()) > STALLED;
        }
        std::string name() const {
            return std::string(device.playback.name) + " through " + ma_get_backend_name(device.pContext->backend);
        }

    private:
        static void fill(ma_device* device, void* out, const void*, ma_uint32 frames) {
            Output& output = *static_cast<Output*>(device->pUserData);
            output.lastAsked = Clock::now().time_since_epoch().count();
            std::lock_guard lock(output.pulling);
            if (output.engine) ma_engine_read_pcm_frames(output.engine, out, frames, nullptr);
            else std::fill_n(static_cast<float*>(out), frames * 2, 0.0f);
        }
        // Nothing here stops a device but closing it, so one that stops has gone.
        static void notice(const ma_device_notification* notification) {
            if (notification->type == ma_device_notification_type_stopped)
                static_cast<Output*>(notification->pDevice->pUserData)->lost = true;
        }

        std::mutex pulling;   // held for each block; contended only by letGo
        ma_engine* engine = nullptr;
        ma_context context{};
        ma_device  device{};
        bool       real = false, contextOpen = false, deviceOpen = false;
        std::atomic<bool> lost{false};
        std::atomic<Clock::rep> lastAsked{0};
    };

    struct Clip {
        std::shared_ptr<const std::vector<float>> samples;   // null: streamed from `path`
        std::string path;
    };

    struct Voice {
        std::shared_ptr<const std::vector<float>> samples;
        ma_audio_buffer_ref source{};
        SpatialNode         spatial;
        ma_sound            sound{};
        core::vec3          position{0.0f}, bands{1.0f}, send{0.0f};
        float               gain = 1.0f, referenceDistance = 1.0f;
        uint32_t            bus = 0;
        int                 priority = 0;
        bool                hasSource = false, hasSound = false;

        Voice() = default;
        Voice(const Voice&) = delete;
        Voice& operator=(const Voice&) = delete;
        ~Voice() {
            if (hasSound) ma_sound_uninit(&sound);
            if (hasSource) ma_audio_buffer_ref_uninit(&source);
        }
    };

    // A handle is its slot (from 1, the low 12 bits) and how many voices that slot has had.
    constexpr uint32_t SLOT_BITS = 12, SLOT_MASK = (1u << SLOT_BITS) - 1;

    class MiniaudioMixer final : public Mixer {
    public:
        ~MiniaudioMixer() override {
            if (search.valid()) search.wait();
            output.reset();   // nothing mixes from here
            if (retiring.valid()) retiring.wait();
            closing.clear();
            slots.clear();
            buses.clear();
            if (engineOpen) ma_engine_uninit(&engine);
            if (resourcesOpen) ma_resource_manager_uninit(&resources);
        }

        bool start(const MixerConfig& c) {
            config = c;
            if (config.sampleRate < 8000 || config.sampleRate > 384000 || config.blockFrames < 16 || config.blockFrames > 8192 ||
                config.voices < 1 || config.voices > SLOT_MASK) {
                core::error("audio: cannot mix {} voices, {} frames at a time, at {} Hz", config.voices, config.blockFrames,
                            config.sampleRate);
                return false;
            }
            // What reads streamed clips, on a thread of its own.
            ma_resource_manager_config resourceConfig = ma_resource_manager_config_init();
            resourceConfig.decodedFormat = ma_format_f32;
            resourceConfig.decodedChannels = 1;
            resourceConfig.decodedSampleRate = config.sampleRate;
            if (ma_result result = ma_resource_manager_init(&resourceConfig, &resources); result != MA_SUCCESS) {
                core::error("audio: the file reader did not start: {}", ma_result_description(result));
                return false;
            }
            resourcesOpen = true;
            // The engine has no device of its own: given one it takes the device's block size over ours,
            // and Steam Audio needs one that never changes. It buffers whatever the device asks for.
            ma_engine_config engineConfig = ma_engine_config_init();
            engineConfig.pResourceManager = &resources;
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
            hearing.hrtf = config.hrtf && hasHrtf();
            slots.resize(config.voices);

            auto master = std::make_unique<BusNode>();
            master->room = &room;
            master->limited = config.limiter;
            if (!master->open(engine) || ma_node_attach_output_bus(&master->base, 0, ma_engine_get_endpoint(&engine), 0) != MA_SUCCESS) {
                core::error("audio: the master bus did not start");
                return false;
            }
            buses.push_back(std::move(master));
            if (config.device) openOutput();
            return true;
        }

        bool hasDevice() const override { return output && output->isReal(); }

        void update() override {
            reap();
            if (!config.device) return;
            if (search.valid()) {
                if (search.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
                nextSearch = Clock::now() + LOOK_AGAIN;
                if (auto found = search.get()) {
                    retire(std::move(output));
                    output = std::move(found);
                    if (output->start()) core::info("audio: {}", output->name());
                    else openSilent();
                }
            } else if (hasDevice() && output->isLost()) {
                core::warn("audio: the sound device has gone; looking for another");
                retire(std::move(output));
                openSilent();
                nextSearch = Clock::now();
            } else if (!hasDevice() && Clock::now() >= nextSearch) {
                // Off the main thread: asking for a device can take tens of milliseconds.
                search = std::async(std::launch::async, [this] { return Output::open(engine, config, true); });
            }
        }

        ClipHandle loadClip(const std::string& path, const ClipParams& params) override {
            ma_decoder_config decoderConfig = ma_decoder_config_init(ma_format_f32, 1, config.sampleRate);
            ma_result result;
            if (params.stream) {
                ma_decoder decoder;   // opened to know now that it can be
                result = ma_decoder_init_file(path.c_str(), &decoderConfig, &decoder);
                if (result == MA_SUCCESS) {
                    ma_decoder_uninit(&decoder);
                    clips[++lastClip] = {nullptr, path};
                    return {lastClip};
                }
            } else {
                ma_uint64 frames = 0;
                void* data = nullptr;
                result = ma_decode_file(path.c_str(), &decoderConfig, &frames, &data);
                if (result == MA_SUCCESS) {
                    ClipHandle clip = addClip({static_cast<const float*>(data), size_t(frames)});
                    ma_free(data, nullptr);
                    return clip;
                }
            }
            core::error("audio: cannot read {}: {}", path, ma_result_description(result));
            return {};
        }

        ClipHandle addClip(std::span<const float> samples) override {
            if (samples.empty()) {
                core::error("audio: a clip with no samples");
                return {};
            }
            clips[++lastClip] = {std::make_shared<const std::vector<float>>(samples.begin(), samples.end()), {}};
            return {lastClip};
        }

        void removeClip(ClipHandle clip) override { clips.erase(clip.id); }

        VoiceHandle play(ClipHandle clip, const PlayParams& params) override {
            reap();
            auto found = clips.find(clip.id);
            if (found == clips.end()) return {};
            auto voice = std::make_unique<Voice>();
            voice->samples = found->second.samples;
            voice->position = params.position;
            voice->gain = std::isfinite(params.gain) ? std::max(params.gain, 0.0f) : 0.0f;
            voice->bands = bandsOf(params.bands);
            voice->send = sendOf(params.send);
            voice->referenceDistance = std::max(params.referenceDistance, 0.01f);
            voice->priority = params.priority;
            voice->bus = params.bus.id < buses.size() ? params.bus.id : 0;
            place(*voice);

            auto slot = std::find_if(slots.begin(), slots.end(), [](const Slot& s) { return !s.voice; });
            if (slot == slots.end()) {
                slot = std::min_element(slots.begin(), slots.end(),
                                        [this](const Slot& a, const Slot& b) { return worth(*a.voice) < worth(*b.voice); });
                if (!(worth(*slot->voice) < worth(*voice))) return {};
            }
            if (!connect(*voice, found->second.path, params)) {
                core::error("audio: a voice could not be started");
                return {};
            }
            close(*slot);
            slot->voice = std::move(voice);
            slot->generation = (slot->generation + 1) & (~0u >> SLOT_BITS);
            return {(slot->generation << SLOT_BITS) | (uint32_t(slot - slots.begin()) + 1)};
        }

        void stop(VoiceHandle voice) override {
            if (find(voice)) close(slots[(voice.id & SLOT_MASK) - 1]);
        }

        void setGain(VoiceHandle handle, float gain) override {
            if (Voice* voice = find(handle); voice && std::isfinite(gain)) {
                voice->gain = std::max(gain, 0.0f);
                place(*voice);
            }
        }

        void setPosition(VoiceHandle handle, core::vec3 position) override {
            if (Voice* voice = find(handle)) {
                voice->position = position;
                place(*voice);
            }
        }

        void setBands(VoiceHandle handle, core::vec3 bands) override {
            if (Voice* voice = find(handle)) {
                voice->bands = bandsOf(bands);
                place(*voice);
            }
        }

        void setSend(VoiceHandle handle, core::vec3 send) override {
            if (Voice* voice = find(handle)) {
                voice->send = sendOf(send);
                place(*voice);
            }
        }

        void setRoom(const RoomParams& params) override {
            auto usable = [](float x) { return std::isfinite(x) ? std::max(x, 0.0f) : 0.0f; };
            room.low = usable(params.decay.x);
            room.middle = usable(params.decay.y);
            room.high = usable(params.decay.z);
            room.delay = usable(params.delay);
        }

        void setPitch(VoiceHandle handle, float pitch) override {
            if (Voice* voice = find(handle); voice && std::isfinite(pitch))
                ma_sound_set_pitch(&voice->sound, pitchOf(pitch));
        }

        bool playing(VoiceHandle handle) const override {
            const Voice* voice = find(handle);
            return voice && !ma_sound_at_end(&voice->sound);
        }

        uint32_t voiceCount() const override {
            return uint32_t(std::count_if(slots.begin(), slots.end(),
                                          [](const Slot& s) { return s.voice && !ma_sound_at_end(&s.voice->sound); }));
        }

        BusHandle addBus(BusHandle parent) override {
            auto bus = std::make_unique<BusNode>();
            bus->parent = parent.id < buses.size() ? parent.id : 0;
            if (!bus->open(engine) || ma_node_attach_output_bus(&bus->base, 0, &buses[bus->parent]->base, 0) != MA_SUCCESS) {
                core::error("audio: a bus could not be made; its voices play on the master");
                return {};
            }
            buses.push_back(std::move(bus));
            return {uint32_t(buses.size() - 1)};
        }

        void setBusGain(BusHandle bus, float gain) override {
            if (bus.id < buses.size() && std::isfinite(gain)) buses[bus.id]->gain = std::max(gain, 0.0f);
        }

        void setBusPaused(BusHandle bus, bool paused) override {
            if (bus.id < buses.size()) buses[bus.id]->setPaused(paused);
        }

        void setListener(core::vec3 position, core::vec3 forward, core::vec3 up) override {
            const core::vec3 side = glm::cross(forward, up);
            if (!(glm::length(side) > 1e-6f)) return;   // parallel, zero or not a number: keep the last
            listenerPosition = position;
            listenerForward = glm::normalize(forward);
            listenerRight = glm::normalize(side);
            listenerUp = glm::cross(listenerRight, listenerForward);
            for (Slot& slot : slots)
                if (slot.voice) place(*slot.voice);
        }

        bool hasHrtf() const override {
#ifdef PROJV_STEAM_AUDIO
            return steam != nullptr;
#else
            return false;
#endif
        }
        void setHrtf(bool on) override { hearing.hrtf = on && hasHrtf(); }
        bool hrtf() const override { return hearing.hrtf; }
        void setWidth(float width) override {
            if (std::isfinite(width)) hearing.width = glm::clamp(width, 0.0f, 4.0f);
        }
        float width() const override { return hearing.width; }

        bool render(std::span<float> interleaved) override {
            if (config.device) return false;
            return ma_engine_read_pcm_frames(&engine, interleaved.data(), interleaved.size() / 2, nullptr) == MA_SUCCESS;
        }

    private:
        struct Slot {
            std::unique_ptr<Voice> voice;
            uint32_t generation = 0;
        };

        static float pitchOf(float pitch) { return std::isfinite(pitch) ? glm::clamp(pitch, 1.0f / 16.0f, 16.0f) : 1.0f; }
        static core::vec3 sendOf(core::vec3 send) {
            for (int i = 0; i < 3; i++) send[i] = std::isfinite(send[i]) ? std::max(send[i], 0.0f) : 0.0f;
            return send;
        }
        // Not a number: nothing heard.
        static core::vec3 bandsOf(core::vec3 bands) {
            for (int i = 0; i < 3; i++) bands[i] = bands[i] > 0.0f ? std::min(bands[i], 1.0f) : 0.0f;
            return bands;
        }

        Voice* find(VoiceHandle handle) const {
            const uint32_t slot = handle.id & SLOT_MASK;
            if (slot == 0 || slot > slots.size() || slots[slot - 1].generation != handle.id >> SLOT_BITS) return nullptr;
            return slots[slot - 1].voice.get();
        }

        // What a voice is kept by when there are too many: its priority, then how loud it is where the listener is.
        std::pair<int, float> worth(const Voice& voice) const {
            float loudness = voice.spatial.gain * std::max({voice.bands.x, voice.bands.y, voice.bands.z});
            for (uint32_t bus = voice.bus;; bus = buses[bus]->parent) {
                loudness *= buses[bus]->gain;
                if (bus == 0) break;
            }
            return {voice.priority, loudness};
        }

        bool busPaused(uint32_t bus) const {
            for (;; bus = buses[bus]->parent) {
                if (buses[bus]->paused) return true;
                if (bus == 0) return false;
            }
        }

        // Empties a slot. The voice fades out and rings out before it is let go.
        void close(Slot& slot) {
            if (!slot.voice) return;
            slot.voice->spatial.closing = true;
            closing.push_back(std::move(slot.voice));
        }

        void reap() {
            for (Slot& slot : slots)
                if (slot.voice && ma_sound_at_end(&slot.voice->sound)) close(slot);
            // On a paused bus nothing runs, so nothing is heard either.
            std::erase_if(closing, [this](const auto& voice) { return voice->spatial.closed || busPaused(voice->bus); });
            // Nobody pulling the mix: do not keep them for ever.
            if (closing.size() > config.voices) closing.erase(closing.begin(), closing.end() - config.voices);
        }

        void openOutput() {
            output = Output::open(engine, config, true);
            if (output && output->start()) {
                core::info("audio: {}", output->name());
                return;
            }
            core::warn("audio: no sound device; running silent");
            openSilent();
        }

        // Closes an output off the main thread: one that has gone can take a while to.
        void retire(std::unique_ptr<Output> old) {
            if (!old) return;
            old->letGo();
            if (retiring.valid()) retiring.wait();
            retiring = std::async(std::launch::async, [old = std::move(old)]() mutable { old.reset(); });
        }

        void openSilent() {
            nextSearch = Clock::now() + LOOK_AGAIN;
            retire(std::move(output));
            output = Output::open(engine, config, false);
            if (!output || !output->start()) core::error("audio: nothing to keep time with; clips will not end");
        }

        bool connect(Voice& voice, const std::string& path, const PlayParams& params) {
#ifdef PROJV_STEAM_AUDIO
            voice.spatial.hrtf = steam.get();
#endif
            if (!voice.spatial.open(engine, hearing, config.blockFrames)) return false;

            ma_sound_config soundConfig = ma_sound_config_init_2(&engine);
            soundConfig.channelsOut = 1;
            soundConfig.flags = MA_SOUND_FLAG_NO_SPATIALIZATION | MA_SOUND_FLAG_NO_DEFAULT_ATTACHMENT;
            if (!params.pitched) soundConfig.flags |= MA_SOUND_FLAG_NO_PITCH;
            if (params.loop) soundConfig.flags |= MA_SOUND_FLAG_LOOPING;
            if (voice.samples) {
                if (ma_audio_buffer_ref_init(ma_format_f32, 1, voice.samples->data(), voice.samples->size(), &voice.source) != MA_SUCCESS)
                    return false;
                voice.source.sampleRate = config.sampleRate;
                voice.hasSource = true;
                soundConfig.pDataSource = &voice.source;
            } else {
                soundConfig.pFilePath = path.c_str();
                soundConfig.flags |= MA_SOUND_FLAG_STREAM;
            }
            if (ma_sound_init_ex(&engine, &soundConfig, &voice.sound) != MA_SUCCESS) return false;
            voice.hasSound = true;
            if (params.pitched) ma_sound_set_pitch(&voice.sound, pitchOf(params.pitch));
            if (params.delay > 0.0f && std::isfinite(params.delay))
                ma_sound_set_start_time_in_pcm_frames(&voice.sound,
                    ma_engine_get_time_in_pcm_frames(&engine) + ma_uint64(double(params.delay) * config.sampleRate + 0.5));

            return ma_node_attach_output_bus(&voice.sound, 0, &voice.spatial.base, 0) == MA_SUCCESS &&
                   ma_node_attach_output_bus(&voice.spatial.base, 0, &buses[voice.bus]->base, 0) == MA_SUCCESS &&
                   ma_sound_start(&voice.sound) == MA_SUCCESS;
        }

        // Where the listener hears the voice, for its next block.
        void place(Voice& voice) {
            const core::vec3 offset = voice.position - listenerPosition;
            const float distance = glm::length(offset);
            SpatialNode& node = voice.spatial;
            node.low.store(voice.bands.x, std::memory_order_relaxed);
            node.middle.store(voice.bands.y, std::memory_order_relaxed);
            node.high.store(voice.bands.z, std::memory_order_relaxed);
            const core::vec3 send = voice.send * voice.gain * voice.referenceDistance;
            node.sendLow.store(send.x, std::memory_order_relaxed);
            node.sendMiddle.store(send.y, std::memory_order_relaxed);
            node.sendHigh.store(send.z, std::memory_order_relaxed);
            if (!std::isfinite(distance)) return;
            if (distance > 1e-4f) {
                const core::vec3 direction = offset / distance;
                node.x.store(glm::clamp(glm::dot(direction, listenerRight), -1.0f, 1.0f), std::memory_order_relaxed);
                node.y.store(glm::dot(direction, listenerUp), std::memory_order_relaxed);
                node.z.store(-glm::dot(direction, listenerForward), std::memory_order_relaxed);
            }
            node.blend.store(std::min(distance / HEAD_RADIUS, 1.0f), std::memory_order_relaxed);
            node.gain.store(voice.gain * voice.referenceDistance / std::max(distance, voice.referenceDistance), std::memory_order_relaxed);
        }

        MixerConfig         config;
        ma_resource_manager resources{};
        ma_engine           engine{};
        bool                resourcesOpen = false, engineOpen = false;
        std::unique_ptr<Output>              output;
        std::future<std::unique_ptr<Output>> search;   // for a device, while there is none
        std::future<void>                    retiring;
        Clock::time_point                    nextSearch{};
        Hearing hearing;
        Room    room;
#ifdef PROJV_STEAM_AUDIO
        std::unique_ptr<Hrtf> steam;   // outlives the voices (cleared by the destructor)
#endif
        std::unordered_map<uint32_t, Clip> clips;
        uint32_t lastClip = 0;
        std::vector<Slot> slots;
        std::vector<std::unique_ptr<Voice>>   closing;
        std::vector<std::unique_ptr<BusNode>> buses;   // the master first; never removed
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
