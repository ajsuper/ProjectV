projv_add_example(audio
    SOURCES    main.cpp
    ASSET_DIRS assets
)
projv_stage_steam_audio(audio)   # its library beside the program: the HRTF
