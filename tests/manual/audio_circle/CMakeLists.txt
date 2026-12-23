# The song through the HRTF, walked round the listener: judged on headphones (docs/plans/audio.md, S0).
projv_add_example(audio_circle SOURCES main.cpp)
add_custom_command(TARGET audio_circle POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/examples/74-audio/assets/chill_lofi.ogg" "$<TARGET_FILE_DIR:audio_circle>/chill_lofi.ogg"
    VERBATIM)
projv_stage_steam_audio(audio_circle)
