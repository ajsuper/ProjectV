# The Terraformer demo (docs/plans/terraformer.md): a landscape 512 m across at 5 cm, sculpted by brushes of
# millions of voxels. Draws with the renderer gallery's film, staged beside it as the island demo's is.
projv_add_example(terraformer_demo
    SOURCES      main.cpp
    INCLUDE_DIRS ../shared   # film.h
    ASSET_FILES  physics_materials.json
    ASSET_DIRS   ui          # the HUD and the loading line
    SHARED_UI                # their style and font
)

set(filmSource "${CMAKE_CURRENT_SOURCE_DIR}/../30-renderers/renderers/film")
add_dependencies(terraformer_demo renderer_gallery_shaders)
set_property(TARGET terraformer_demo APPEND PROPERTY LINK_DEPENDS $<TARGET_PROPERTY:renderer_gallery_shaders,PROJV_SHADER_OUTPUTS>)
add_custom_command(TARGET terraformer_demo POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${filmSource}" "${CMAKE_BINARY_DIR}/examples/terraformer_demo/renderers/film"
    COMMENT "Staging film for terraformer_demo"
    VERBATIM
)
