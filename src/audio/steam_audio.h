#ifndef PROJV_AUDIO_STEAM_AUDIO_H
#define PROJV_AUDIO_STEAM_AUDIO_H

#include "phonon.h"

// Steam Audio's functions, found at run time in its shared library rather than linked: a program with no
// sound does not carry a 50 MB library, and one without the library beside it pans instead of not starting.
#define PROJV_PHONON_FUNCTIONS(X) \
    X(iplContextCreate)           \
    X(iplContextRelease)          \
    X(iplHRTFCreate)              \
    X(iplHRTFRelease)             \
    X(iplBinauralEffectCreate)    \
    X(iplBinauralEffectRelease)   \
    X(iplBinauralEffectReset)     \
    X(iplBinauralEffectApply)

namespace projv::audio {
    struct SteamAudio {
#define PROJV_PHONON_MEMBER(name) decltype(&::name) name = nullptr;
        PROJV_PHONON_FUNCTIONS(PROJV_PHONON_MEMBER)
#undef PROJV_PHONON_MEMBER
    };

    // Loaded once a process, from the program's own folder and then wherever the system looks. Null when it is
    // not there, or is not one this was built for (logged, the first time). Never unloaded.
    const SteamAudio* steamAudio();
}

#endif
