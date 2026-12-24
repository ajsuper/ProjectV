#include "runtime/audio.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <utility>

#include "core/log.h"
#include "data_structures/camera_view.h"
#include "runtime/scene_bridge.h"
#include "sound_rays.h"
#include "sound_reflections.h"
#include "utils/scene_query.h"

namespace projv::runtime {
    namespace {
        // The module's own state, in world.ctx().
        struct AudioState {
            std::unique_ptr<audio::Mixer> mixer;
            AudioConfig config;
            std::map<std::pair<std::string, bool>, audio::ClipHandle> clips;   // by file and streamed; none: unreadable
            std::map<std::string, audio::BusHandle> buses;
            core::vec3 ears{0.0f};
            std::vector<ComponentHandle> own;      // the listener's voxels, which are in no sound's way
            std::unique_ptr<SoundWorker<SoundJob, SoundResult>> tracer;   // from the first time it is wanted
            std::vector<SoundRay> rays;
            std::unique_ptr<SoundWorker<ReflectionJob, Reflections>> bouncer;
            Reflections room;              // as last traced
            audio::RoomParams heardRoom;   // easing to it
            float    untilRoom = 0.0f;       // seconds to the next trace
            uint32_t rooms = 0;            // traced so far
        };

        // On an AudioSource's entity while its sound plays.
        struct AudioPlaying {
            audio::VoiceHandle voice;
            std::string clip;
            core::vec3 at{0.0f};
            float distance = -1.0f;   // to the listener last frame; below 0: not known
            float speed = 0.0f;       // away from the listener, smoothed
            bool  pitched = false;
            core::vec3 bands{1.0f}, target{1.0f};   // what the walls let through: heard now, and as last traced
            core::vec3 send{0.0f}, sendTarget{0.0f};   // and what comes back off them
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

        // The entity's own voxels: its component and everything under it.
        void addOwn(const World& world, Entity entity, std::vector<ComponentHandle>& own) {
            const VoxelComponent* link = world.valid(entity) ? world.try_get<VoxelComponent>(entity) : nullptr;
            const Scene* scene = world.ctx().find<Scene>();
            if (!link || !scene || !utils::isComponentAlive(*scene, link->ref())) return;
            for (std::vector<ComponentHandle> next{link->handle}; !next.empty();) {
                const ComponentHandle handle = next.back();
                next.pop_back();
                own.push_back(handle);
                const auto& children = scene->components[handle].children;
                next.insert(next.end(), children.begin(), children.end());
            }
            std::sort(own.begin(), own.end());
        }

        SoundJob jobFor(const AudioState& state) {
            SoundJob job;
            job.ears = state.ears;
            job.rays = std::clamp(state.config.occlusion.rays, 1, 1024);
            return job;
        }

        SoundPath pathTo(const World& world, const AudioState& state, Entity entity, core::vec3 at, float radius) {
            SoundPath path;
            path.entity = entity;
            path.at = at;
            path.radius = std::max(radius, 0.0f);
            path.own = state.own;
            addOwn(world, entity, path.own);
            return path;
        }

        // What reaches the listener from one place, now: for a sound that is starting, so it does not start clear.
        core::vec3 traceNow(World& world, const AudioState& state, Entity entity, core::vec3 at, float radius) {
            const Scene* scene = world.ctx().find<Scene>();
            if (!scene) return core::vec3(1.0f);
            SoundJob job = jobFor(state);
            job.paths.push_back(pathTo(world, state, entity, at, radius));
            gatherSoundVolumes(*scene, state.config.occlusion, job.paths[0], job);
            return traceSound(job).heard[0].bands;
        }

        void applyTrace(World& world, AudioState& state, SoundResult&& traced) {
            for (const SoundHeard& heard : traced.heard) {
                AudioPlaying* playing = world.valid(heard.entity) ? world.try_get<AudioPlaying>(heard.entity) : nullptr;
                if (playing && playing->voice.id == heard.voice.id) playing->target = heard.bands;
            }
            state.rays = std::move(traced.rays);
        }

        // One trace, on the worker: its rays, and the tables, given back.
        SoundResult traceJob(SoundJob&& job) {
            SoundResult traced = traceSound(job);
            traced.held = std::move(job.volumes);
            return traced;
        }

        // The voxels between the listener and every source: last frame's answer taken, this frame's asked for.
        void traceSources(World& world, AudioState& state) {
            const OcclusionConfig& config = state.config.occlusion;
            const Scene* scene = world.ctx().find<Scene>();
            if (state.tracer)
                if (auto traced = state.tracer->take(); traced && config.on) applyTrace(world, state, std::move(*traced));
            if (!config.on || !scene) {
                state.rays.clear();
                return;
            }
            if (config.threaded && !state.tracer) state.tracer = std::make_unique<SoundWorker<SoundJob, SoundResult>>(traceJob);
            if (config.threaded && !state.tracer->idle()) return;
            SoundJob job = jobFor(state);
            for (auto [entity, source, transform, playing] : world.view<AudioSource, Transform, AudioPlaying>().each()) {
                if (!source.occluded) continue;
                SoundPath path = pathTo(world, state, entity, playing.at, source.radius);
                path.voice = playing.voice;
                gatherSoundVolumes(*scene, config, path, job);
                job.paths.push_back(std::move(path));
            }
            if (job.paths.empty()) state.rays.clear();
            else if (config.threaded) state.tracer->start(std::move(job));
            else applyTrace(world, state, traceSound(job));
        }

        void applyRoom(World& world, AudioState& state, Reflections&& traced) {
            for (const SoundHeard& heard : traced.heard) {
                AudioPlaying* playing = world.valid(heard.entity) ? world.try_get<AudioPlaying>(heard.entity) : nullptr;
                if (playing && playing->voice.id == heard.voice.id) playing->sendTarget = heard.bands * state.config.reflections.gain;
            }
            if (state.rooms++ == 0) state.heardRoom = {traced.decay, traced.delay};
            state.room = std::move(traced);
        }

        // What a sound at `at` sends round the room, by the last trace: for one that is starting.
        core::vec3 sendNow(const World& world, const AudioState& state, Entity entity, core::vec3 at) {
            if (!state.config.reflections.on) return core::vec3(0.0f);
            std::vector<ComponentHandle> own;
            addOwn(world, entity, own);
            return echoOf(state.room, at, own, 48) * state.config.reflections.gain;
        }

        void traceRoom(World& world, AudioState& state, const Time& time) {
            const ReflectionConfig& config = state.config.reflections;
            const Scene* scene = world.ctx().find<Scene>();
            if (state.bouncer)
                if (auto traced = state.bouncer->take(); traced && config.on) applyRoom(world, state, std::move(*traced));
            if (!config.on || !scene) {
                if (state.rooms) {
                    state.room = {};
                    state.heardRoom = {};
                    state.rooms = 0;
                    state.mixer->setRoom({});
                }
                return;
            }
            const float eased = 1.0f - std::exp(-time.unscaledDelta / std::max(config.smoothing, 1e-3f));
            state.heardRoom.decay += (state.room.decay - state.heardRoom.decay) * eased;
            state.heardRoom.delay += (state.room.delay - state.heardRoom.delay) * eased;
            state.mixer->setRoom(state.heardRoom);

            if (config.threaded && !state.bouncer) state.bouncer = std::make_unique<SoundWorker<ReflectionJob, Reflections>>(traceReflections);
            state.untilRoom -= time.unscaledDelta;
            if (state.untilRoom > 0.0f || (config.threaded && !state.bouncer->idle())) return;
            state.untilRoom = config.interval;
            ReflectionJob job;
            job.ears = state.ears;
            job.own = state.own;
            job.rays = std::clamp(config.rays, 1, 4096);
            job.bounces = std::clamp(config.bounces, 1, 256);
            job.reach = std::clamp(config.reach, 1.0f, 1000.0f);
            job.speedOfSound = state.config.speedOfSound;
            job.seed = state.rooms;
            for (auto [entity, source, playing] : world.view<AudioSource, AudioPlaying>().each()) {
                SoundPath path;
                path.entity = entity;
                path.voice = playing.voice;
                path.at = playing.at;
                addOwn(world, entity, path.own);
                job.paths.push_back(std::move(path));
            }
            gatherReflectionVolumes(*scene, state.config.occlusion, job);
            if (config.threaded) state.bouncer->start(std::move(job));
            else applyRoom(world, state, traceReflections(std::move(job)));
        }

        core::vec3 placeListener(World& world, AudioState& state) {
            audio::Mixer& mixer = *state.mixer;
            state.own.clear();
            for (auto [entity, listener, transform] : world.view<AudioListener, Transform>().each()) {
                if (!listener.active) continue;
                const core::mat4 place = placeOf(world, entity, transform);
                addOwn(world, entity, state.own);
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
            const core::vec3 ears = state.ears = placeListener(world, state);
            const bool occlusion = state.config.occlusion.on;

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
                    core::vec3 bands(1.0f);
                    if (clip && (!playing || source.loop)) {
                        audio::PlayParams params;
                        params.position = position;
                        params.gain = source.gain;
                        params.loop = source.loop;
                        params.referenceDistance = source.referenceDistance;
                        params.bus = audioBus(world, source.bus);
                        params.priority = source.priority;
                        params.pitched = source.doppler != 0.0f;
                        if (occlusion && source.occluded) bands = traceNow(world, state, entity, position, source.radius);
                        params.bands = bands;
                        params.send = sendNow(world, state, entity, position);
                        voice = mixer.play(clip, params);
                    }
                    if (!voice) {
                        world.remove<AudioPlaying>(entity);
                        if (clip && source.loop) continue;   // no room for it now: asked again next frame
                        source.playing = false;
                        app.events().send(AudioFinished{entity});
                        continue;
                    }
                    AudioPlaying started;
                    started.voice = voice;
                    started.clip = source.clip;
                    playing = &world.emplace_or_replace<AudioPlaying>(entity, std::move(started));
                    playing->pitched = source.doppler != 0.0f;
                    playing->bands = playing->target = bands;
                    playing->send = playing->sendTarget = sendNow(world, state, entity, position);
                }
                playing->at = position;
                if (!occlusion || !source.occluded) playing->target = core::vec3(1.0f);
                const float eased = 1.0f - std::exp(-app.time().unscaledDelta / std::max(state.config.occlusion.smoothing, 1e-3f));
                playing->bands += (playing->target - playing->bands) * eased;
                if (glm::distance(playing->bands, playing->target) < 1e-3f) playing->bands = playing->target;
                mixer.setBands(playing->voice, playing->bands);
                if (!state.config.reflections.on) playing->sendTarget = core::vec3(0.0f);
                playing->send += (playing->sendTarget - playing->send) *
                                 (1.0f - std::exp(-app.time().unscaledDelta / std::max(state.config.reflections.smoothing, 1e-3f)));
                mixer.setSend(playing->voice, playing->send);
                mixer.setPosition(playing->voice, position);
                mixer.setGain(playing->voice, source.gain);
                if (playing->pitched)
                    mixer.setPitch(playing->voice, dopplerPitch(*playing, glm::distance(position, ears), source.doppler,
                                                                app.time().delta, state.config.speedOfSound));
            }
            traceSources(world, state);
            traceRoom(world, state, app.time());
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
            a.removeModule("impact sounds");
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

    core::vec3 listenerPosition(const World& world) {
        const AudioState* state = world.ctx().find<AudioState>();
        return state ? state->ears : core::vec3(0.0f);
    }

    OcclusionConfig* audioOcclusion(World& world) {
        AudioState* state = stateOf(world);
        return state ? &state->config.occlusion : nullptr;
    }

    ReflectionConfig* audioReflections(World& world) {
        AudioState* state = stateOf(world);
        return state ? &state->config.reflections : nullptr;
    }

    audio::RoomParams soundRoom(const World& world) {
        const AudioState* state = world.ctx().find<AudioState>();
        return state ? state->heardRoom : audio::RoomParams{};
    }

    const std::vector<SoundRay>& soundRays(const World& world) {
        static const std::vector<SoundRay> none;
        const AudioState* state = world.ctx().find<AudioState>();
        return state ? state->rays : none;
    }

    audio::VoiceHandle playSound(World& world, const std::string& file, const audio::PlayParams& params, Entity from) {
        AudioState* state = stateOf(world);
        if (!state) return {};
        const audio::ClipHandle clip = audioClip(world, file);
        if (!clip) return {};
        audio::PlayParams heard = params;
        if (state->config.occlusion.on) heard.bands *= traceNow(world, *state, world.valid(from) ? from : NullEntity, params.position, AudioSource{}.radius);
        heard.send += sendNow(world, *state, from, params.position);
        return state->mixer->play(clip, heard);
    }

    nlohmann::json ComponentTraits<AudioSource>::save(const AudioSource& s) {
        return {{"clip", s.clip}, {"gain", s.gain}, {"referenceDistance", s.referenceDistance}, {"loop", s.loop},
                {"stream", s.stream}, {"playing", s.playing}, {"priority", s.priority}, {"bus", s.bus},
                {"offset", {s.offset.x, s.offset.y, s.offset.z}}, {"doppler", s.doppler},
                {"occluded", s.occluded}, {"radius", s.radius}};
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
        s.occluded = json.value("occluded", s.occluded);
        s.radius = json.value("radius", s.radius);
        if (json.contains("offset"))
            for (int i = 0; i < 3; i++) s.offset[i] = json["offset"].at(size_t(i)).get<float>();
        return s;
    }
}
