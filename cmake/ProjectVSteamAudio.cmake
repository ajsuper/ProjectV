# Steam Audio (audio/, PROJV_STEAM_AUDIO; docs/plans/audio.md, D2): Valve's own build of it, pinned. The mixer loads
# the shared library at run time (src/audio/steam_audio.cpp), so nothing links it: this finds the headers
# (PROJV_PHONON_INCLUDE_DIR) and the file (PROJV_STEAM_AUDIO_LIBRARY) projv_stage_steam_audio puts beside a program. Its source build wants FlatBuffers, PFFFT, MySOFA and an exact, old ISPC; the
# release carries headers and one shared library a platform.
#
# The release is one 181 MB archive for every platform. It is fetched once a checkout, into
# external/steamaudio/<version>/ (ignored by git, shared by every build folder), and only this platform's files
# are kept. PROJV_STEAM_AUDIO_DIR names a copy already unpacked instead (the folder holding include/ and lib/).
set(PROJV_STEAM_AUDIO_VERSION 4.8.1)
set(PROJV_STEAM_AUDIO_SHA256 4a0aa5ec1176f38f0b0993a37c2259d9e86f27e22d5e24f83ec4c3cb9a1d5449)
set(PROJV_STEAM_AUDIO_DIR "" CACHE PATH "An unpacked Steam Audio release (include/, lib/); empty: fetched into external/")

if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
    set(phonon_platform windows-x64)
    set(PROJV_PHONON_LIBRARY phonon.dll)
elseif(APPLE)
    set(phonon_platform osx)
    set(PROJV_PHONON_LIBRARY libphonon.dylib)
elseif(CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set(phonon_platform linux-x64)
    set(PROJV_PHONON_LIBRARY libphonon.so)
else()
    message(FATAL_ERROR "PROJV_STEAM_AUDIO: no Steam Audio build for ${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_PROCESSOR}. "
                        "Configure with -DPROJV_STEAM_AUDIO=OFF (voices are then panned, not spatialized).")
endif()

if(PROJV_STEAM_AUDIO_DIR)
    set(phonon_dir "${PROJV_STEAM_AUDIO_DIR}")
else()
    set(phonon_dir "${CMAKE_CURRENT_SOURCE_DIR}/external/steamaudio/${PROJV_STEAM_AUDIO_VERSION}")
    if(NOT EXISTS "${phonon_dir}/lib/${phonon_platform}/${PROJV_PHONON_LIBRARY}")
        # Unpacked in the build folder, then moved: a stopped download or unpacking leaves nothing that looks whole.
        set(phonon_work "${CMAKE_CURRENT_BINARY_DIR}/steamaudio")
        file(REMOVE_RECURSE "${phonon_work}")
        message(STATUS "ProjectV: fetching Steam Audio ${PROJV_STEAM_AUDIO_VERSION} (181 MB, once a checkout)")
        file(DOWNLOAD
            "https://github.com/ValveSoftware/steam-audio/releases/download/v${PROJV_STEAM_AUDIO_VERSION}/steamaudio_${PROJV_STEAM_AUDIO_VERSION}.zip"
            "${phonon_work}/release.zip" STATUS phonon_status TLS_VERIFY ON)
        list(GET phonon_status 0 phonon_code)
        if(phonon_code EQUAL 0)
            file(SHA256 "${phonon_work}/release.zip" phonon_sha)
        endif()
        if(NOT phonon_code EQUAL 0 OR NOT phonon_sha STREQUAL PROJV_STEAM_AUDIO_SHA256)
            file(REMOVE_RECURSE "${phonon_work}")
            message(FATAL_ERROR "Steam Audio could not be fetched (${phonon_status}; SHA-256 '${phonon_sha}'). Try again, name an "
                                "unpacked release with -DPROJV_STEAM_AUDIO_DIR=..., or configure with -DPROJV_STEAM_AUDIO=OFF.")
        endif()
        file(ARCHIVE_EXTRACT INPUT "${phonon_work}/release.zip" DESTINATION "${phonon_work}"
             PATTERNS "steamaudio/include/*" "steamaudio/lib/${phonon_platform}/*" "steamaudio/THIRDPARTY.md")
        file(COPY "${phonon_work}/steamaudio/" DESTINATION "${phonon_dir}")
        file(REMOVE_RECURSE "${phonon_work}")
    endif()
endif()

set(PROJV_PHONON_INCLUDE_DIR "${phonon_dir}/include")
set(PROJV_STEAM_AUDIO_LIBRARY "${phonon_dir}/lib/${phonon_platform}/${PROJV_PHONON_LIBRARY}")
set(PROJV_PHONON_NOTICES "${phonon_dir}/THIRDPARTY.md")
foreach(file "${PROJV_STEAM_AUDIO_LIBRARY}" "${PROJV_PHONON_INCLUDE_DIR}/phonon.h" "${PROJV_PHONON_NOTICES}")
    if(NOT EXISTS "${file}")
        message(FATAL_ERROR "PROJV_STEAM_AUDIO: ${file} is missing")
    endif()
endforeach()
