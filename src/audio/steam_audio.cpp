#include "steam_audio.h"

#include <exception>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "core/log.h"
#include "core/paths.h"

namespace projv::audio {
namespace {
#ifdef _WIN32
    constexpr const char* LIBRARY = "phonon.dll";
    void* open(const std::filesystem::path& path) {
        // By full path, its own folder is searched for what it needs; by name, the usual places.
        return path.is_absolute() ? LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) : LoadLibraryW(path.c_str());
    }
    void* symbol(void* library, const char* name) {
        return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
    }
#else
#ifdef __APPLE__
    constexpr const char* LIBRARY = "libphonon.dylib";
#else
    constexpr const char* LIBRARY = "libphonon.so";
#endif
    void* open(const std::filesystem::path& path) { return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL); }
    void* symbol(void* library, const char* name) { return dlsym(library, name); }
#endif

    const SteamAudio* load() {
        void* library = nullptr;
        try {
            const std::filesystem::path beside = core::executableDirectory() / LIBRARY;
            if (std::filesystem::exists(beside)) library = open(beside);
        } catch (const std::exception&) {}   // no executable folder to look in
        if (!library) library = open(LIBRARY);
        if (!library) {
            core::warn("audio: {} is not beside the program; voices are panned, not spatialized", LIBRARY);
            return nullptr;
        }
        static SteamAudio functions;
#define PROJV_PHONON_LOAD(name)                                                                              \
        functions.name = reinterpret_cast<decltype(functions.name)>(symbol(library, #name));                 \
        if (!functions.name) {                                                                               \
            core::warn("audio: {} has no {}; voices are panned, not spatialized", LIBRARY, #name);           \
            return nullptr;                                                                                  \
        }
        PROJV_PHONON_FUNCTIONS(PROJV_PHONON_LOAD)
#undef PROJV_PHONON_LOAD
        return &functions;
    }
}

    const SteamAudio* steamAudio() {
        static const SteamAudio* loaded = load();
        return loaded;
    }
}
