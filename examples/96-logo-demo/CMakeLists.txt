# The logo demo: the word "ProjectV" in voxel letters lighting a plaster wall, drawn with the renderer gallery's
# film (its emitters light the wall), staged beside it as the island demo's is. assets/glyphs.png is the
# letters (tools/make_glyphs.py).
projv_add_example(logo_demo
    SOURCES      main.cpp
    INCLUDE_DIRS ../shared                          # film.h
                 ../../external/bimg/3rdparty/stb   # stb_image.h: the glyphs, and the screenshots to PNG
    ASSET_DIRS   assets
    LIBRARIES    bgfx::bimg bgfx::bx                # the captures written as PNGs (until V7: docs/plans/vulkan-backend.md)
)

set(filmSource "${CMAKE_CURRENT_SOURCE_DIR}/../30-renderers/renderers/film")
add_dependencies(logo_demo renderer_gallery_shaders)
set_property(TARGET logo_demo APPEND PROPERTY LINK_DEPENDS $<TARGET_PROPERTY:renderer_gallery_shaders,PROJV_SHADER_OUTPUTS>)
add_custom_command(TARGET logo_demo POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${filmSource}" "${CMAKE_BINARY_DIR}/examples/logo_demo/renderers/film"
    COMMENT "Staging film for logo_demo"
    VERBATIM
)
