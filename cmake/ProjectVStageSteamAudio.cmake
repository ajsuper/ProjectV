# projv_stage_steam_audio(<target>) -- copies Steam Audio's shared library beside a program, where the audio
# module looks for it (about 50 MB, so only programs with sound ask). A no-op when ProjectV was built without
# PROJV_STEAM_AUDIO. Installed with ProjectV, so a consumer calls it too.
function(projv_stage_steam_audio target)
    if(PROJV_STEAM_AUDIO_LIBRARY)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PROJV_STEAM_AUDIO_LIBRARY}" "$<TARGET_FILE_DIR:${target}>"
            VERBATIM)
    endif()
endfunction()
