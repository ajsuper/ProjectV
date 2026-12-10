# The falling-sand demo (docs/plans/falling-sand.md): a 3D falling-sand sandbox, drawn with the renderer gallery's
# film, staged beside it as the Terraformer's is. --headless-check runs the automaton's checks without a window.
projv_add_example(falling_sand_demo
    SOURCES      automaton.cpp main.cpp window.cpp
    INCLUDE_DIRS ../shared   # film.h
    ASSET_DIRS   ui          # the HUD (D15)
    SHARED_UI
)

set(filmSource "${CMAKE_CURRENT_SOURCE_DIR}/../30-renderers/renderers/film")
add_dependencies(falling_sand_demo renderer_gallery_shaders)
set_property(TARGET falling_sand_demo APPEND PROPERTY LINK_DEPENDS $<TARGET_PROPERTY:renderer_gallery_shaders,PROJV_SHADER_OUTPUTS>)
add_custom_command(TARGET falling_sand_demo POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${filmSource}" "${CMAKE_BINARY_DIR}/examples/falling_sand_demo/renderers/film"
    COMMENT "Staging film for falling_sand_demo"
    VERBATIM
)
