#ifndef PROJECTV_IMPACT_SOUNDS_H
#define PROJECTV_IMPACT_SOUNDS_H

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/application.h"
#include "runtime/audio.h"

// What physics does, heard: a hit (runtime::impacts), a break (BodyBroken) and a step (Footsteps) play a clip of the
// material struck.
//
//     runtime::ImpactSoundConfig sounds;
//     sounds.materials["wood"] = {.hits = {"knock1.ogg", "knock2.ogg"}, .breaks = {"snap.ogg"}};
//     runtime::installImpactSounds(app, sounds);   // after installPhysics and installAudio
//
// A system over both modules, not part of either: a program that wants other rules leaves it out and writes its own
// from the same calls. It reads the simulation and never feeds it.
//
// A collapse is hundreds of hits a second. Hits of one material near one another in a frame are one, as loud as all of
// them; the same place is not heard again at once; and only the loudest few of a frame are played.
namespace projv::runtime {
    struct MaterialSound {
        std::vector<std::string> hits, breaks, steps;   // files, as AudioSource::clip; one of them is played, not the last again
        float gain = 1.0f;
    };

    // On an entity with a CharacterController: each stride it walks is heard, of the ground under it, and each landing.
    // Only what it walks itself: not what a platform carries it, nor pushing at a wall. Volumes are of the clip as recorded.
    struct Footsteps {
        float stride = 1.5f;     // metres from one step to the next; the first comes after half
        float gain = 0.5f;
        float landing = 1.0f;    // after a moment in the air; 0: silent
    };

    struct ImpactSoundConfig {
        // By physics material: the struck voxel's (Material::physics), or else its body's. Both sides of a hit sound.
        std::map<std::string, MaterialSound> materials;
        MaterialSound otherwise;         // any other; silent as it is
        // Joules. Loudness goes as the square root of the energy: full at `loudEnergy`, nothing under `quietEnergy`.
        // A break's energy is what breaking that much of its material takes (its strength), when it has one.
        float quietEnergy = 0.05f, loudEnergy = 500.0f;
        // Kilograms: what weighs this sounds as recorded, lighter higher and heavier lower, as things of one shape do, up
        // to `pitchRange` times either way: past a few semitones a recording sounds played at the wrong speed. 0: all as
        // recorded.
        float recordedMass = 0.0f;
        float pitchRange = 1.2f;
        // Each a little different, either way, so that no two are the same sound.
        float pitchVariation = 0.04f, volumeVariation = 0.15f;
        // How much of its middle and treble the softest hit keeps: a soft knock is duller, not only quieter. 1: all.
        float softTone = 0.35f;
        float mergeDistance = 0.75f;     // metres
        float interval = 0.08f;          // seconds before the same place sounds again, unless much louder
        int   perFrame = 8;
        std::string bus;                 // audioBus
        int   priority = -1;             // below what a program plays itself
        float referenceDistance = 2.0f;
    };

    // False (logged) without audio. Physics may come later. The clips are read now. The module "impact sounds";
    // uninstallAudio takes it out too. Idempotent.
    bool installImpactSounds(Application& app, const ImpactSoundConfig& config = {});
    void uninstallImpactSounds(Application& app);
    // Its settings, to change while it runs (a material taken out of the map only between frames); null when not installed.
    ImpactSoundConfig* impactSounds(World& world);
    // How many it has played, and how many hits, breaks and steps they were.
    struct ImpactSoundStats { uint64_t played = 0, heard = 0; };
    ImpactSoundStats impactSoundStats(const World& world);

    // The sound of materials, from the file that has the rest of what they are (loadPhysicsMaterials): an entry's
    //     "sound": { "lossPerMetre": [35, 80, 160], "absorption": [0.1, 0.1, 0.1], "hits": ["knock.ogg"], "breaks": ["snap.ogg"],
    //                "steps": ["creak.ogg"], "gain": 1.0 }
    // goes into `occlusion` and `impacts`, either of which may be null. Entries without one are left alone. False
    // (logged) if the file cannot be read or an entry is wrong; those before it stay.
    bool loadMaterialSounds(const std::string& path, OcclusionConfig* occlusion, ImpactSoundConfig* impacts);

    template<> struct ComponentTraits<Footsteps> {
        static constexpr const char* key = "audio.footsteps";
        static constexpr uint32_t version = 1;
        static nlohmann::json save(const Footsteps& steps) {
            return nlohmann::json{{"stride", steps.stride}, {"gain", steps.gain}, {"landing", steps.landing}};
        }
        static std::optional<Footsteps> load(const nlohmann::json& json, uint32_t) {
            const Footsteps d;
            return Footsteps{json.value("stride", d.stride), json.value("gain", d.gain), json.value("landing", d.landing)};
        }
    };
}

#endif
