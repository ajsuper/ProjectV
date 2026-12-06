# The ultra-res demo (docs/plans/scene-optimization.md, D14): a world generated as you fly, 2 cm voxels
# near and coarser to the horizon, within a VRAM budget. Draws with the renderer gallery's fast (or film),
# staged beside it as the island demo's are.
projv_add_example(ultra_res_demo
    SOURCES      main.cpp
    INCLUDE_DIRS ../shared   # film.h
                 ../../external/bimg/3rdparty/stb   # stb_image.h, for the scans and the models' textures
                 external/cgltf                     # the models' glTF (docs/plans/scanned-models.md)
)

set(filmSource "${CMAKE_CURRENT_SOURCE_DIR}/../30-renderers/renderers/film")
set(fastSource "${CMAKE_CURRENT_SOURCE_DIR}/../30-renderers/renderers/fast")
add_dependencies(ultra_res_demo renderer_gallery_shaders)
set_property(TARGET ultra_res_demo APPEND PROPERTY LINK_DEPENDS $<TARGET_PROPERTY:renderer_gallery_shaders,PROJV_SHADER_OUTPUTS>)
add_custom_command(TARGET ultra_res_demo POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${filmSource}" "${CMAKE_BINARY_DIR}/examples/ultra_res_demo/renderers/film"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${fastSource}" "${CMAKE_BINARY_DIR}/examples/ultra_res_demo/renderers/fast"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/assets" "${CMAKE_BINARY_DIR}/examples/ultra_res_demo/assets"
    COMMENT "Staging film and fast for ultra_res_demo"
    VERBATIM
)
