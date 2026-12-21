# The transparency lab: the see-through march measured against a CPU reference. See main.cpp.
projv_add_example(transparency_lab
    SOURCES      main.cpp
    SHADERS      renderer/shaders
    ASSET_DIRS   renderer
    INCLUDE_DIRS ../shared   # film.h (--renderer film-fast)
)

# The renderer gallery's film, staged beside the binary as VR's is, its shaders compiled by the gallery.
set(filmSource "${CMAKE_CURRENT_SOURCE_DIR}/../30-renderers/renderers/film")
add_dependencies(transparency_lab renderer_gallery_shaders)
set_property(TARGET transparency_lab APPEND PROPERTY LINK_DEPENDS $<TARGET_PROPERTY:renderer_gallery_shaders,PROJV_SHADER_OUTPUTS>)
add_custom_command(TARGET transparency_lab POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${filmSource}" "${CMAKE_BINARY_DIR}/examples/transparency_lab/renderers/film"
    COMMENT "Staging film for transparency_lab"
    VERBATIM
)
