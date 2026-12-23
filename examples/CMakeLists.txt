# Bundled examples, in reading order. Each subdirectory declares itself with projv_add_example();
# the helper lives in cmake/ProjectVExample.cmake alongside the shader rule it uses.
#
# Two kinds. Feature examples (00-74) each teach one part of the engine and draw with the basic
# renderer (graphics/basic_renderer.h, in the engine), unless rendering is what they teach. Demos (80 and up, `_demo`)
# put many features together to show what the engine can do, and draw with the full renderers.
# The numbering is the order they are meant to be read, not a priority.
include(ProjectVExample)

# Feature examples.
add_subdirectory(00-hello-voxel)
add_subdirectory(10-scene-previewer)
add_subdirectory(15-entities)
add_subdirectory(16-sandbox)
add_subdirectory(17-physics)
add_subdirectory(18-world-loading)
add_subdirectory(19-lifecycle)
add_subdirectory(30-renderers)
add_subdirectory(35-gpu-compute)
add_subdirectory(36-gpu-edit-scale)
add_subdirectory(39-transparency-lab)
add_subdirectory(40-advanced-renderer)
add_subdirectory(50-terrain-generator)
add_subdirectory(55-mountains)
add_subdirectory(56-santa-fe)
add_subdirectory(70-multiplayer)
if(PROJV_BUILD_UI)
    add_subdirectory(72-user-interface)
endif()
if(PROJV_XR)
    add_subdirectory(73-vr)   # needs an OpenXR runtime and a headset to show anything
endif()

if(PROJV_BUILD_AUDIO)
    add_subdirectory(74-audio)
endif()

# Demos.
add_subdirectory(80-voxel-mayhem-demo)
add_subdirectory(85-explosion-demo)
add_subdirectory(90-party-demo)
if(PROJV_BUILD_UI)
    add_subdirectory(92-falling-sand-demo)   # its HUD is RmlUi
endif()
add_subdirectory(95-playground-demo)
add_subdirectory(96-logo-demo)
if(PROJV_BUILD_UI)
    add_subdirectory(97-island-demo)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/98-ultra-res-demo/external/cgltf/cgltf.h")
    add_subdirectory(98-ultra-res-demo)
else()
    message(STATUS "examples: skipping 98-ultra-res-demo (needs examples/98-ultra-res-demo/external/cgltf; "
                   "run `git submodule update --init --recursive`)")
endif()
if(PROJV_BUILD_UI)
    add_subdirectory(99-terraformer-demo)
endif()

# Examples with third-party dependencies of their own. Each is skipped, with a reason, when its
# submodule is not checked out -- an uninitialised submodule should not fail the whole build.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/20-mesh-voxelizer/external/assimp/CMakeLists.txt")
    add_subdirectory(20-mesh-voxelizer)
else()
    message(STATUS "examples: skipping 20-mesh-voxelizer (needs examples/20-mesh-voxelizer/external/assimp; "
                   "run `git submodule update --init --recursive`)")
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/60-scene-editor/external/lua/lua.c"
   AND EXISTS "${CMAKE_SOURCE_DIR}/external/imgui/imgui.cpp")
    add_subdirectory(60-scene-editor)
else()
    message(STATUS "examples: skipping 60-scene-editor (needs external/imgui and "
                   "examples/60-scene-editor/external/lua; run `git submodule update --init --recursive`)")
endif()
