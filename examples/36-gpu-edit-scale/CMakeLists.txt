projv_add_example(gpu_edit_scale
    SOURCES      main.cpp sea_sim.cpp
    INCLUDE_DIRS ${PROJV_STB_DIR}   # stb_image_write: --bench's capture
    SHADERS      shaders
    ASSET_DIRS   shaders
)
