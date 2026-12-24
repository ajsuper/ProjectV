#include "runtime/impact_sounds.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <optional>
#include <random>

#include "core/log.h"
#include "runtime/physics.h"
#include "utils/blob_voxels.h"
#include "utils/component_space.h"

namespace projv::runtime {
    namespace {
        constexpr float CLEAR = 0.25f;   // metres off a surface, which would muffle what is nearer (AudioSource::radius)

        enum class Kind : uint8_t { Hit, Break, Step };
        const std::vector<std::string>& clipsOf(const MaterialSound& sound, Kind kind) {
            return kind == Kind::Hit ? sound.hits : kind == Kind::Break ? sound.breaks : sound.steps;
        }

        struct Heard {
            const MaterialSound* sound = nullptr;
            Kind       kind = Kind::Hit;
            core::vec3 at{0.0f};
            float      energy = 0.0f, strongest = 0.0f, mass = 0.0f;   // of all merged; of the one it is played as
            float      gain = 0.0f;   // a step's, which has no energy
            Entity     from = NullEntity;   // does not muffle it
        };
        struct Recent {
            const MaterialSound* sound;
            Kind       kind;
            core::vec3 at;
            float      energy;
            double     until;
        };
        // On an entity with Footsteps: how far it has come since the last.
        struct Walked {
            float metres = 0.0f, inAir = 0.0f;   // seconds, the second
            core::vec3 from{0.0f};               // its feet, a step ago
        };
        // In world.ctx().
        struct ImpactSounds {
            ImpactSoundConfig config;
            std::vector<Heard> pending;    // since the last frame
            std::vector<Recent> recent;
            std::map<const std::vector<std::string>*, size_t> last;   // the clip each list played last
            std::minstd_rand random{1};    // the sound's own: nothing here reaches the simulation
            ImpactSoundStats stats;
            Events::Connection onBroken = 0;
        };

        ImpactSounds* stateOf(World& world) { return world.ctx().find<ImpactSounds>(); }

        // The palette entry of the solid voxel nearest `at`, within a voxel or so: a hit is reported between surfaces.
        const Material* struckVoxel(const World& world, Entity entity, core::vec3 at) {
            const Scene* scene = world.ctx().find<Scene>();
            const ComponentHandle component = voxelComponentOf(world, entity);
            if (!scene || component == INVALID_COMPONENT_HANDLE) return nullptr;
            const utils::ComponentSpace space = utils::componentSpace(*scene, component);
            const core::ivec3 middle = utils::worldToComponentVoxel(space, at);
            float closest = 1e30f;
            int found = -1;
            for (int z = -1; z <= 1; z++)
                for (int y = -1; y <= 1; y++)
                    for (int x = -1; x <= 1; x++) {
                        const core::ivec3 voxel = middle + core::ivec3(x, y, z);
                        const float distance = glm::distance(utils::componentVoxelToWorld(space, voxel), at);
                        uint8_t slot = 0;
                        if (distance < closest && utils::componentVoxel(*scene, space, voxel, &slot)) {
                            closest = distance;
                            found = slot;
                        }
                    }
            const auto& palette = scene->components[component].materialPalette;
            return found >= 0 && size_t(found) < palette.size() ? &palette[size_t(found)] : nullptr;
        }

        // What a piece is made of: one voxel's, since its palette has every entry of what it came from.
        std::string firstVoxelMaterial(const Scene& scene, ComponentHandle component) {
            const ComponentRecord& record = scene.components[component];
            size_t chunk = record.chunkHandle;
            if (record.kind == ComponentKind::Grid) {
                if (record.gridIndex < 0 || size_t(record.gridIndex) >= scene.grids.size()) return {};
                const auto& cells = scene.grids[size_t(record.gridIndex)].cellToChunk;
                auto held = std::find_if(cells.begin(), cells.end(), [](int32_t cell) { return cell >= 0; });
                if (held == cells.end()) return {};
                chunk = size_t(*held);
            }
            if (chunk >= scene.chunks.size()) return {};
            const int32_t blob = scene.chunks[chunk].geometryPoolIndex;
            if (blob < 0 || size_t(blob) >= scene.geometryPool.size()) return {};
            const std::vector<uint8_t>& slots = utils::blobMaterials(scene.geometryPool[size_t(blob)]);
            if (slots.empty() || slots[0] >= record.materialPalette.size()) return {};
            return record.materialPalette[slots[0]].physics;
        }

        // The material round a hole that left only dust: a solid voxel beside one of the dust's.
        std::string holeMaterial(const Scene& scene, const utils::ComponentSpace& space, const std::vector<core::ivec3>& dust) {
            const auto& palette = scene.components[space.component].materialPalette;
            for (const core::ivec3& voxel : dust)
                for (int axis = 0; axis < 3; axis++)
                    for (int side : {-1, 1}) {
                        core::ivec3 beside = voxel;
                        beside[axis] += side;
                        uint8_t slot = 0;
                        if (utils::componentVoxel(scene, space, beside, &slot) && slot < palette.size() && !palette[slot].physics.empty())
                            return palette[slot].physics;
                    }
            return {};
        }

        std::string bodyMaterial(const World& world, Entity entity) {
            if (const RigidBody* body = world.try_get<RigidBody>(entity)) return body->material;
            if (const StaticCollider* fixed = world.try_get<StaticCollider>(entity)) return fixed->material;
            return {};
        }

        const MaterialSound* soundOf(const ImpactSoundConfig& config, const std::string& material, Kind kind) {
            auto found = config.materials.find(material);
            const MaterialSound& sound = found != config.materials.end() ? found->second : config.otherwise;
            return clipsOf(sound, kind).empty() ? nullptr : &sound;
        }

        void add(ImpactSounds& state, const Heard& heard) {
            if (!heard.sound || (heard.kind != Kind::Step && !(heard.energy >= state.config.quietEnergy))) return;
            state.stats.heard++;
            for (Heard& other : state.pending) {
                if (other.sound != heard.sound || other.kind != heard.kind ||
                    glm::distance(other.at, heard.at) > state.config.mergeDistance)
                    continue;
                other.energy += heard.energy;
                other.gain = std::max(other.gain, heard.gain);
                if (heard.strongest > other.strongest) {
                    other.at = heard.at;
                    other.strongest = heard.strongest;
                    other.mass = heard.mass;
                    other.from = heard.from;
                }
                return;
            }
            state.pending.push_back(heard);
        }

        void walk(World& world, ImpactSounds& state, float dt) {
            for (auto [entity, steps] : world.view<Footsteps>().each()) {
                if (!world.all_of<PhysicsCharacter>(entity)) continue;
                const CharacterState character = characterState(world, entity);
                if (!world.all_of<Walked>(entity)) world.emplace<Walked>(entity).from = character.position;
                Walked& walked = world.get<Walked>(entity);
                // Where it got to: its velocity is what it was asked for, at a wall too.
                core::vec3 went = character.position - walked.from;
                walked.from = character.position;
                if (!character.onGround) {
                    walked.inAir += dt;
                    continue;
                }
                const auto ground = castRay(world, character.position + core::vec3(0.0f, 0.3f, 0.0f), {0.0f, -1.0f, 0.0f}, 0.8f, 0xffffffffu, entity);
                if (ground) went -= bodyPose(world, ground->entity).linearVelocity * dt;
                went.y = 0.0f;
                const bool landed = walked.inAir > 0.15f;   // longer than a step down a stair
                walked.inAir = 0.0f;
                const float metres = glm::length(went);
                const bool walking = metres > 0.1f * dt && metres < 1.0f;   // further in a step is a teleport
                walked.metres = walking && !landed ? walked.metres + metres : 0.0f;   // stood still: from the start
                const float half = 0.5f * std::max(steps.stride, 0.05f);
                if (!landed && walked.metres < half) continue;
                if (!landed) walked.metres -= 2.0f * half;

                const float gain = landed ? steps.landing : steps.gain;
                if (!ground || !(gain > 0.0f)) continue;
                std::string material;
                const Scene* scene = world.ctx().find<Scene>();
                if (scene && ground->onVoxel && size_t(ground->component) < scene->components.size()) {
                    const auto& palette = scene->components[ground->component].materialPalette;
                    if (ground->materialSlot < palette.size()) material = palette[ground->materialSlot].physics;
                }
                if (material.empty()) material = bodyMaterial(world, ground->entity);
                Heard heard;
                heard.kind = Kind::Step;
                heard.sound = soundOf(state.config, material, Kind::Step);
                heard.at = character.position + core::vec3(0.0f, CLEAR, 0.0f);
                heard.gain = gain;
                add(state, heard);
            }
        }

        // After each step, while what was struck is still whole: a break the hit makes is the next step's.
        void listen(Application& app) {
            World& world = app.world;
            ImpactSounds& state = *stateOf(world);
            for (const BodyImpact& hit : impacts(world)) {
                if (hit.energy < state.config.quietEnergy) continue;
                Heard heard;
                // Heard from what struck, a little clear of what it struck: from the point between them, each would muffle it.
                const RigidBody* struck = world.valid(hit.b) ? world.try_get<RigidBody>(hit.b) : nullptr;
                const RigidBody* striker = world.valid(hit.a) ? world.try_get<RigidBody>(hit.a) : nullptr;
                const bool ofB = struck && struck->motion == MotionType::Dynamic && !(striker && striker->motion == MotionType::Dynamic);
                heard.from = ofB ? hit.b : hit.a;
                heard.at = hit.point + hit.normal * (ofB ? CLEAR : -CLEAR);
                heard.energy = heard.strongest = hit.energy;
                heard.mass = hit.speed > 0.0f ? 2.0f * hit.energy / (hit.speed * hit.speed) : 0.0f;   // the pair's reduced mass
                const MaterialSound* first = nullptr;
                for (Entity side : {hit.a, hit.b}) {
                    if (!world.valid(side)) continue;
                    const Material* voxel = struckVoxel(world, side, hit.point);
                    heard.sound = soundOf(state.config, voxel && !voxel->physics.empty() ? voxel->physics : bodyMaterial(world, side), Kind::Hit);
                    if (heard.sound == first) continue;   // wood on wood is one knock
                    first = heard.sound;
                    add(state, heard);
                }
            }
            walk(world, state, app.time().fixedDelta);
        }

        // Inside the step that broke it, and only read.
        void hearBreak(World& world, const BodyBroken& event) {
            // What an edit cuts loose, or falls for want of support, is heard when it lands.
            if (event.cause == BreakCause::Edit || event.cause == BreakCause::Support) return;
            ImpactSounds& state = *stateOf(world);
            const Scene* scene = world.ctx().find<Scene>();
            Entity piece = NullEntity;
            for (const auto* pieces : {&event.pieces, &event.debris})
                for (Entity e : *pieces)
                    if (piece == NullEntity && world.valid(e)) piece = e;
            const ComponentHandle made = voxelComponentOf(world, piece != NullEntity ? piece : event.entity);
            if (!scene || made == INVALID_COMPONENT_HANDLE || size_t(made) >= scene->components.size()) return;
            const utils::ComponentSpace space = utils::componentSpace(*scene, made);

            std::string material = piece != NullEntity ? firstVoxelMaterial(*scene, made)
                                   : space.valid       ? holeMaterial(*scene, space, event.dust)
                                                       : std::string();
            if (material.empty() && world.valid(event.entity)) material = bodyMaterial(world, event.entity);

            size_t voxels = event.dust.size();
            for (const auto* lists : {&event.pieceVoxels, &event.debrisVoxels})
                for (const auto& list : *lists) voxels += list.size();
            for (const auto& list : event.pieceBlocks)
                for (const utils::VoxelBlock& block : list) voxels += block.count;
            const float volume = float(voxels) * space.voxelSize * space.voxelSize * space.voxelSize;

            Heard heard;
            heard.sound = soundOf(state.config, material, Kind::Break);
            heard.kind = Kind::Break;
            // Replicated breaks do not say where: the first piece is there.
            const Transform* place = piece != NullEntity ? world.try_get<Transform>(piece) : nullptr;
            heard.at = event.cause == BreakCause::Replicated && place ? place->position : event.at;
            heard.energy = event.energy;
            if (const auto physics = physicsMaterial(world, material)) {
                if (physics->strength > 0.0f && volume > 0.0f) heard.energy = physics->strength * volume;
                heard.mass = physics->density * volume;
            }
            heard.strongest = heard.energy;
            add(state, heard);
        }

        void playHeard(Application& app) {
            World& world = app.world;
            ImpactSounds& state = *stateOf(world);
            const ImpactSoundConfig& config = state.config;
            const double now = app.time().elapsed;
            std::erase_if(state.recent, [&](const Recent& r) { return r.until <= now; });
            std::erase_if(state.pending, [&](const Heard& heard) {
                return std::any_of(state.recent.begin(), state.recent.end(), [&](const Recent& r) {
                    return r.sound == heard.sound && r.kind == heard.kind && heard.energy <= 4.0f * r.energy &&
                           glm::distance(r.at, heard.at) <= config.mergeDistance;
                });
            });
            const core::vec3 ears = listenerPosition(world);
            auto gainOf = [&](const Heard& heard) {
                if (heard.kind == Kind::Step) return heard.sound->gain * heard.gain;
                return heard.sound->gain * std::min(std::sqrt(heard.energy / std::max(config.loudEnergy, 1e-6f)), 1.0f);
            };
            auto loudness = [&](const Heard& heard) {
                return gainOf(heard) / std::max(glm::distance(heard.at, ears), std::max(config.referenceDistance, 0.01f));
            };
            std::stable_sort(state.pending.begin(), state.pending.end(),
                             [&](const Heard& a, const Heard& b) { return loudness(a) > loudness(b); });
            if (state.pending.size() > size_t(std::max(config.perFrame, 0))) state.pending.resize(size_t(std::max(config.perFrame, 0)));

            std::uniform_real_distribution<float> either(-1.0f, 1.0f);
            for (const Heard& heard : state.pending) {
                const std::vector<std::string>& clips = clipsOf(*heard.sound, heard.kind);
                size_t pick = state.random() % clips.size();
                auto [last, isFirst] = state.last.try_emplace(&clips, pick);
                if (!isFirst && pick == last->second) pick = (pick + 1) % clips.size();
                last->second = pick;

                audio::PlayParams params;
                params.position = heard.at;
                const float gain = gainOf(heard);
                params.gain = gain * (1.0f + config.volumeVariation * either(state.random));
                if (heard.kind == Kind::Hit && heard.sound->gain > 0.0f) {
                    const float soft = std::clamp(config.softTone, 0.0f, 1.0f);
                    const float tone = soft + (1.0f - soft) * gain / heard.sound->gain;   // of how hard it was
                    params.bands = {1.0f, std::sqrt(tone), tone};
                }
                params.referenceDistance = config.referenceDistance;
                params.bus = audioBus(world, config.bus);
                params.priority = config.priority;
                params.pitched = true;
                // Of one shape and stuff, what is twice as long is an octave lower, and eight times as heavy.
                const float range = std::max(config.pitchRange, 1.0f);
                if (config.recordedMass > 0.0f && heard.mass > 0.0f)
                    params.pitch = std::clamp(std::cbrt(config.recordedMass / heard.mass), 1.0f / range, range);
                params.pitch *= 1.0f + config.pitchVariation * either(state.random);
                if (playSound(world, clips[pick], params, heard.from)) state.stats.played++;
                state.recent.push_back({heard.sound, heard.kind, heard.at, heard.energy, now + config.interval});
            }
            state.pending.clear();
        }
    }

    bool installImpactSounds(Application& app, const ImpactSoundConfig& config) {
        World& world = app.world;
        if (app.hasModule("impact sounds")) return true;
        if (!app.hasModule("audio")) {
            core::error("impact sounds: installAudio first");
            return false;
        }
        registerComponent<Footsteps>(world);
        ImpactSounds& state = world.ctx().emplace<ImpactSounds>();
        state.config = config;
        auto read = [&](const MaterialSound& sound) {
            for (const auto* clips : {&sound.hits, &sound.breaks, &sound.steps})
                for (const std::string& clip : *clips) audioClip(world, clip);
        };
        read(state.config.otherwise);
        for (const auto& [name, sound] : state.config.materials) read(sound);
        state.onBroken = app.events().on<BodyBroken>([&world](const BodyBroken& event) { hearBreak(world, event); });
        app.addSystem(Stage::FixedUpdate, "impact sounds: listen", listen, {.before = "", .after = "physics", .group = "impact sounds"});
        app.addSystem(Stage::PostUpdate, "impact sounds", playHeard, {.before = "audio", .after = "", .group = "impact sounds"});
        app.addModule("impact sounds", [](Application& a) {
            a.removeSystems("impact sounds");
            a.events().disconnect(stateOf(a.world)->onBroken);
            a.world.clear<Walked>();
            a.world.ctx().erase<ImpactSounds>();
        });
        return true;
    }

    void uninstallImpactSounds(Application& app) { app.removeModule("impact sounds"); }

    ImpactSoundConfig* impactSounds(World& world) {
        ImpactSounds* state = stateOf(world);
        return state ? &state->config : nullptr;
    }

    ImpactSoundStats impactSoundStats(const World& world) {
        const ImpactSounds* state = world.ctx().find<ImpactSounds>();
        return state ? state->stats : ImpactSoundStats{};
    }

    bool loadMaterialSounds(const std::string& path, OcclusionConfig* occlusion, ImpactSoundConfig* impacts) {
        std::ifstream file(path);
        const nlohmann::json json = file ? nlohmann::json::parse(file, nullptr, false) : nlohmann::json();
        if (!json.is_object() || !json.contains("materials") || !json["materials"].is_array()) {
            core::error("audio: '{}' is not a material library that can be read", path);
            return false;
        }
        for (const nlohmann::json& entry : json["materials"]) {
            if (!entry.is_object() || !entry.contains("sound")) continue;
            try {
                const std::string name = entry.at("name").get<std::string>();
                const nlohmann::json& sound = entry.at("sound");
                std::optional<AcousticMaterial> acoustic;
                if (sound.contains("lossPerMetre")) {
                    acoustic.emplace();
                    for (int i = 0; i < 3; i++) acoustic->lossPerMetre[i] = sound["lossPerMetre"].at(size_t(i)).get<float>();
                }
                if (sound.contains("absorption")) {
                    if (!acoustic) acoustic.emplace();
                    for (int i = 0; i < 3; i++) acoustic->absorption[i] = sound["absorption"].at(size_t(i)).get<float>();
                }
                MaterialSound clips;
                clips.hits = sound.value("hits", clips.hits);
                clips.breaks = sound.value("breaks", clips.breaks);
                clips.steps = sound.value("steps", clips.steps);
                clips.gain = sound.value("gain", clips.gain);
                if (occlusion && acoustic) occlusion->materials[name] = *acoustic;
                if (impacts && !(clips.hits.empty() && clips.breaks.empty() && clips.steps.empty())) impacts->materials[name] = std::move(clips);
            } catch (const nlohmann::json::exception& e) {
                core::error("audio: '{}': a material's sound is wrong ({}); the rest are not loaded", path, e.what());
                return false;
            }
        }
        return true;
    }
}
