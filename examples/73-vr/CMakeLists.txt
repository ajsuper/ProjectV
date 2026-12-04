projv_add_example(vr
    SOURCES      main.cpp
    INCLUDE_DIRS ../shared   # film.h
)

# The renderer gallery's film, staged beside the binary as the island demo's is, its shaders compiled by the
# gallery. One per eye.
set(filmSource "${CMAKE_CURRENT_SOURCE_DIR}/../30-renderers/renderers/film")
add_dependencies(vr renderer_gallery_shaders)
set_property(TARGET vr APPEND PROPERTY LINK_DEPENDS $<TARGET_PROPERTY:renderer_gallery_shaders,PROJV_SHADER_OUTPUTS>)
add_custom_command(TARGET vr POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${filmSource}" "${CMAKE_BINARY_DIR}/examples/vr/renderers/film"
    COMMENT "Staging film for vr"
    VERBATIM
)

# The sandbox's arena, where the sculptor starts: its compose.json and voxels (its entities are the sandbox's own,
# and not read here).
add_custom_command(TARGET vr POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/../16-sandbox/scene" "${CMAKE_BINARY_DIR}/examples/vr/arena"
    COMMENT "Staging the sandbox's arena for vr"
    VERBATIM
)
