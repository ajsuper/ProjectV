#include "runtime/audio.h"

#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <utility>

#include "core/log.h"
#include "data_structures/camera_view.h"
#include "runtime/scene_bridge.h"
#include "utils/scene_query.h"

namespace projv::runtime {
    namespace {
        // The module's own state, in world.ctx().
        struct AudioState {
            std::unique_ptr<audio::Mixer> mixer;
            AudioConfig config;
            std::map<std::pair<std::string, bool>, audio::ClipHandle> clips;   // by file and streamed; none: unreadable
            std::map<std::string, audio::BusHandle> buses;
        };

        // On an AudioSource's entity while its sound plays.
        struct AudioPlaying {
            audio::VoiceHandle voice;
            std::string clip;
            float distance = -1.0f;   // to the listener last frame; below 0: not known
            float speed = 0.0f;       // away from the listener, smoothed
            bool  pitched = false;
        };

        AudioState* stateOf(World& world) { return world.ctx().find<AudioState>(); }

        void onSilenced(World& world, Entity entity) {
            if (AudioState* state = stateOf(world)) state->mixer->stop(world.get<AudioPlaying>(entity).voice);
        }

        // Where the entity is: a part's Transform is in its asset's space, and the Scene knows where that is.
        core::mat4 placeOf(World& world, Entity entity, const Transform& transform) {
            const VoxelComponent* link = world.try_get<VoxelComponent>(entity);
            const Scene* scene = world.ctx().find<Scene>();
            if (link && link->mode == LinkMode::Part && scene && utils::isComponentAlive(*scene, link->ref()))
                return utils::getComponentWorldMatrix(*scene, link->handle);
            return glm::translate(core::mat4(1.0f), transform.position) * glm::mat4_cast(transform.rotation) *
                   glm::scale(core::mat4(1.0f), core::vec3(transform.scale));
        }

        core::vec3 placeListener(World& world, audio::Mixer& mixer) {
            for (auto [entity, listener, transform] : world.view<AudioListener, Transform>().each()) {
                if (!listener.active) continue;
                const core::mat4 place = placeOf(world, entity, transform);
                mixer.setListener(core::vec3(place[3]), core::vec3(place[2]), core::vec3(place[1]));
                return core::vec3(place[3]);
            }
            const CameraView* view = world.ctx().find<CameraView>();
            if (!view) return core::vec3(0.0f);
            core::vec3 up = view->up;
            if (up == core::vec3(0.0f)) {   // as the renderer has it (CameraView)
                const bool vertical = std::abs(view->forward.y) > 0.999f * glm::length(view->forward);
                up = vertical ? core::vec3(0.0f, 0.0f, 1.0f) : core::vec3(0.0f, 1.0f, 0.0f);
            }
            mixer.setListener(view->position, view->forward, up);
            return view->position;
        }

        // Sound from what is coming nearer arrives bunched up. How fast is from where it was a frame ago, smoothed:
        // frames are uneven. A jump is not a speed.
        float dopplerPitch(AudioPlaying& playing, float distance, float amount, float delta, float speedOfSound) {
            if (delta > 0.0f) {
                const float speed = playing.distance < 0.0f ? 0.0f : (distance - playing.distance) / delta;
                if (std::abs(speed) < speedOfSound) playing.speed += (speed - playing.speed) * (1.0f - std::exp(-delta / 0.05f));
                playing.distance = distance;
            }
            return speedOfSound / std::max(speedOfSound + playing.speed * amount, speedOfSound * 0.25f);
        }

        void hear(Application& app) {
            World& world = app.world;
            AudioState& state = *stateOf(world);
            audio::Mixer& mixer = *state.mixer;
            mixer.update();
            const core::vec3 ears = placeListener(world, mixer);

            for (Entity entity : world.view<AudioPlaying>()) {
                const AudioSource* source = world.try_get<AudioSource>(entity);
                if (!source || !source->playing || source->clip != world.get<AudioPlaying>(entity).clip ||
                    !world.all_of<Transform>(entity))
                    world.remove<AudioPlaying>(entity);
            }

            for (auto [entity, source, transform] : world.view<AudioSource, Transform>().each()) {
                if (!source.playing) continue;
                const core::vec3 position(placeOf(world, entity, transform) * core::vec4(source.offset, 1.0f));
                AudioPlaying* playing = world.try_get<AudioPlaying>(entity);
                if (!playing || !mixer.playing(playing->voice)) {
                    // Not started, or over -- or its voice went to another, and a looped one asks for it back.
                    const audio::ClipHandle clip = audioClip(world, source.clip, {.stream = source.stream});
                    audio::VoiceHandle voice;
                    if (clip && (!playing || source.loop)) {
                        audio::PlayParams params;
                        params.position = position;
                        params.gain = source.gain;
                        params.loop = source.loop;
                        params.referenceDistance = source.referenceDistance;
                        params.bus = audioBus(world, source.bus);
                        params.priority = source.priority;
                        params.pitched = source.doppler != 0.0f;
                        voice = mixer.play(clip, params);
                    }
                    if (!voice) {
                        world.remove<AudioPlaying>(entity);
                        if (clip && source.loop) continue;   // no room for it now: asked again next frame
                        source.playing = false;
                        app.events().send(AudioFinished{entity});
                        continue;
                    }
                    playing = &world.emplace_or_replace<AudioPlaying>(entity, voice, source.clip);
                    playing->pitched = source.doppler != 0.0f;
                }
                mixer.setPosition(playing->voice, position);
                mixer.setGain(playing->voice, source.gain);
                if (playing->pitched)
                    mixer.setPitch(playing->voice, dopplerPitch(*playing, glm::distance(position, ears), source.doppler,
                                                                app.time().delta, state.config.speedOfSound));
            }
        }
    }

    bool installAudio(Application& app, const AudioConfig& config) {
        World& world = app.world;
        if (app.hasModule("audio")) return true;
        auto mixer = audio::Mixer::create(config.mixer);
        if (!mixer) return false;
        AudioState& state = world.ctx().emplace<AudioState>();
        state.mixer = std::move(mixer);
        state.config = config;
        if (!(state.config.speedOfSound > 0.0f)) state.config.speedOfSound = AudioConfig{}.speedOfSound;
        registerComponent<AudioSource>(world);
        registerComponent<AudioListener>(world);
        world.on_destroy<AudioPlaying>().connect<&onSilenced>();

        app.addSystem(Stage::PostUpdate, "audio", hear, {.before = "", .after = "scene bridge", .group = "audio"});
        app.addModule("audio", [](Application& a) {
            a.removeSystems("audio");
            a.world.clear<AudioPlaying>();
            a.world.on_destroy<AudioPlaying>().disconnect<&onSilenced>();
            a.world.ctx().erase<AudioState>();
        });
        return true;
    }

    void uninstallAudio(Application& app) { app.removeModule("audio"); }

    audio::Mixer* audioMixer(World& world) {
        AudioState* state = stateOf(world);
        return state ? state->mixer.get() : nullptr;
    }

    audio::ClipHandle audioClip(World& world, const std::string& file, const audio::ClipParams& params) {
        AudioState* state = stateOf(world);
        if (!state) return {};
        auto [found, isNew] = state->clips.try_emplace({file, params.stream});
        // An absolute `file` replaces the folder.
        if (isNew) found->second = state->mixer->loadClip((std::filesystem::path(state->config.folder) / file).string(), params);
        return found->second;
    }

    audio::BusHandle audioBus(World& world, const std::string& name) {
        AudioState* state = stateOf(world);
        if (!state || name.empty()) return {};
        auto [found, isNew] = state->buses.try_emplace(name);
        if (isNew) found->second = state->mixer->addBus();
        return found->second;
    }

    audio::VoiceHandle playSound(World& world, const std::string& file, const audio::PlayParams& params) {
        AudioState* state = stateOf(world);
        if (!state) return {};
        const audio::ClipHandle clip = audioClip(world, file);
        return clip ? state->mixer->play(clip, params) : audio::VoiceHandle{};
    }

    nlohmann::json ComponentTraits<AudioSource>::save(const AudioSource& s) {
        return {{"clip", s.clip}, {"gain", s.gain}, {"referenceDistance", s.referenceDistance}, {"loop", s.loop},
                {"stream", s.stream}, {"playing", s.playing}, {"priority", s.priority}, {"bus", s.bus},
                {"offset", {s.offset.x, s.offset.y, s.offset.z}}, {"doppler", s.doppler}};
    }

    std::optional<AudioSource> ComponentTraits<AudioSource>::load(const nlohmann::json& json, uint32_t) {
        AudioSource s;
        s.clip = json.at("clip").get<std::string>();
        s.gain = json.value("gain", s.gain);
        s.referenceDistance = json.value("referenceDistance", s.referenceDistance);
        s.loop = json.value("loop", s.loop);
        s.stream = json.value("stream", s.stream);
        s.playing = json.value("playing", s.playing);
        s.priority = json.value("priority", s.priority);
        s.bus = json.value("bus", s.bus);
        s.doppler = json.value("doppler", s.doppler);
        if (json.contains("offset"))
            for (int i = 0; i < 3; i++) s.offset[i] = json["offset"].at(size_t(i)).get<float>();
        return s;
    }
}
