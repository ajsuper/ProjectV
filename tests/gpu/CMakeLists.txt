# The GPU check (docs/plans/vulkan-backend.md, D13, V3.4): each renderer drawn headless on a fixed scene and
# compared with a reference in refs/. `ctest --preset gpu` runs it; it is left out of the other presets, which
# need no GPU. A reference is made with
#   cd <the folder the test runs in> && <build>/bin/projv_gpu_check <renderer> --write tests/gpu/refs/<renderer>.tga
# (README.md beside this file).
add_executable(projv_gpu_check gpu_check.cpp)
target_link_libraries(projv_gpu_check PRIVATE ProjectV::projectV)
target_include_directories(projv_gpu_check PRIVATE "${PROJV_STB_DIR}" "${PROJECT_SOURCE_DIR}/tools/imgdiff"
                           "${PROJECT_SOURCE_DIR}/examples/shared")
target_compile_options(projv_gpu_check PRIVATE ${PROJV_OPTIMISED_BUILD_FLAGS})
target_compile_features(projv_gpu_check PRIVATE cxx_std_20)
set_target_properties(projv_gpu_check PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
projv_copy_runtime_dlls(projv_gpu_check)

# The basic renderer as compute passes (docs/plans/compute-passes.md), against basic's reference, run from here,
# where their folders are: basic-compute (C1) one pass over the screen; compaction (C2) a pass listing two
# pixels in five in a buffer, and a pass dispatched indirectly over the list.
projv_compile_shaders(TARGET projv_gpu_check
                      SHADER_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/renderers/basic-compute/shaders"
                                  "${CMAKE_CURRENT_SOURCE_DIR}/renderers/compaction/shaders"
                      INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/renderers/shared")
foreach(renderer IN ITEMS basic-compute compaction)
    string(REPLACE "-" "_" testName "gpu_${renderer}")
    add_test(NAME ${testName}
             COMMAND projv_gpu_check ${renderer} --compare "${CMAKE_CURRENT_SOURCE_DIR}/refs/basic.tga"
                     --out "${CMAKE_CURRENT_BINARY_DIR}/${renderer}.tga"
             WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(${testName} PROPERTIES LABELS gpu TIMEOUT 120)
endforeach()

# Where each renderer is staged: its resources.json names its shaders from there.
set(gpuCheckDirs
    "basic=${CMAKE_CURRENT_BINARY_DIR}"
    "basic-scaled=${CMAKE_CURRENT_BINARY_DIR}"
    "fast=${CMAKE_BINARY_DIR}/examples/renderer_gallery"
    "pt-reference=${CMAKE_BINARY_DIR}/examples/renderer_gallery"
    "voxel=${CMAKE_BINARY_DIR}/examples/voxel_mayhem_demo")
foreach(entry IN LISTS gpuCheckDirs)
    string(REPLACE "=" ";" pair "${entry}")
    list(GET pair 0 renderer)
    list(GET pair 1 dir)
    if(renderer STREQUAL "fast" OR renderer STREQUAL "pt-reference")
        if(NOT TARGET renderer_gallery)
            continue()
        endif()
    elseif(renderer STREQUAL "voxel" AND NOT TARGET voxel_mayhem_demo)
        continue()
    endif()
    add_test(NAME gpu_${renderer}
             COMMAND projv_gpu_check ${renderer} --compare "${CMAKE_CURRENT_SOURCE_DIR}/refs/${renderer}.tga"
                     --out "${CMAKE_CURRENT_BINARY_DIR}/${renderer}.tga"
             WORKING_DIRECTORY "${dir}")
    set_tests_properties(gpu_${renderer} PROPERTIES LABELS gpu TIMEOUT 120)
endforeach()

# The voxel pool filling and emptying (V4): sparse banks where the device has them, and growth by copy, which
# PROJV_VK_SPARSE=0 forces. Drawn with basic, against its reference.
add_test(NAME gpu_pool
         COMMAND projv_gpu_check basic --pool --compare "${CMAKE_CURRENT_SOURCE_DIR}/refs/basic.tga"
         WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME gpu_pool_copied
         COMMAND projv_gpu_check basic --pool --compare "${CMAKE_CURRENT_SOURCE_DIR}/refs/basic.tga"
         WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(gpu_pool gpu_pool_copied PROPERTIES LABELS gpu TIMEOUT 120)
set_tests_properties(gpu_pool_copied PROPERTIES ENVIRONMENT "PROJV_VK_SPARSE=0")

# Ray queries (docs/plans/ray-queries.md, Q1, a prototype): boxes in two bottom levels, three instances, a ray a
# texel cast at them in a compute shader and the hits compared with the CPU's. Skipped (77) on a device without
# ray queries.
add_executable(projv_gpu_rays gpu_rays.cpp)
target_link_libraries(projv_gpu_rays PRIVATE ProjectV::projectV)
target_compile_features(projv_gpu_rays PRIVATE cxx_std_20)
set_target_properties(projv_gpu_rays PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
projv_copy_runtime_dlls(projv_gpu_rays)
projv_compile_shaders(TARGET projv_gpu_rays SHADER_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/rays")
add_test(NAME gpu_rays COMMAND projv_gpu_rays "${CMAKE_CURRENT_SOURCE_DIR}/rays/rays.spv")
set_tests_properties(gpu_rays PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)

# Compute jobs outside a renderer (docs/plans/gpu-compute.md, C1).
add_executable(projv_gpu_compute gpu_compute.cpp)
target_link_libraries(projv_gpu_compute PRIVATE ProjectV::projectV)
target_compile_features(projv_gpu_compute PRIVATE cxx_std_20)
set_target_properties(projv_gpu_compute PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
projv_copy_runtime_dlls(projv_gpu_compute)
projv_compile_shaders(TARGET projv_gpu_compute SHADER_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/compute")
add_test(NAME gpu_compute COMMAND projv_gpu_compute "${CMAKE_CURRENT_SOURCE_DIR}/compute")
set_tests_properties(gpu_compute PROPERTIES LABELS gpu TIMEOUT 60)

# The GPU's tile encoder against the CPU's, byte for byte (docs/plans/gpu-compute.md, E1).
add_executable(projv_gpu_tile_encode gpu_tile_encode.cpp)
target_link_libraries(projv_gpu_tile_encode PRIVATE ProjectV::projectV)
target_compile_features(projv_gpu_tile_encode PRIVATE cxx_std_20)
set_target_properties(projv_gpu_tile_encode PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
projv_copy_runtime_dlls(projv_gpu_tile_encode)
add_test(NAME gpu_tile_encode COMMAND projv_gpu_tile_encode)
set_tests_properties(gpu_tile_encode PROPERTIES LABELS gpu TIMEOUT 120)

# Voxels edited on the GPU against the same edits on the CPU, byte for byte (docs/plans/gpu-compute.md, E2).
add_executable(projv_gpu_edit gpu_edit.cpp)
target_link_libraries(projv_gpu_edit PRIVATE ProjectV::projectV)
target_compile_features(projv_gpu_edit PRIVATE cxx_std_20)
set_target_properties(projv_gpu_edit PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
projv_copy_runtime_dlls(projv_gpu_edit)
projv_compile_shaders(TARGET projv_gpu_edit SHADER_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/edit")
add_test(NAME gpu_edit COMMAND projv_gpu_edit "${CMAKE_CURRENT_SOURCE_DIR}/edit")
set_tests_properties(gpu_edit PROPERTIES LABELS gpu TIMEOUT 120)

# Physics collides with what a GPU stage wrote back (docs/plans/gpu-compute.md, E4).
add_executable(projv_gpu_edit_physics gpu_edit_physics.cpp)
target_link_libraries(projv_gpu_edit_physics PRIVATE ProjectV::projectV)
target_compile_features(projv_gpu_edit_physics PRIVATE cxx_std_20)
set_target_properties(projv_gpu_edit_physics PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
projv_copy_runtime_dlls(projv_gpu_edit_physics)
add_dependencies(projv_gpu_edit_physics projv_gpu_edit)   # its shaders (tests/gpu/edit)
add_test(NAME gpu_edit_physics COMMAND projv_gpu_edit_physics "${CMAKE_CURRENT_SOURCE_DIR}/edit")
set_tests_properties(gpu_edit_physics PROPERTIES LABELS gpu TIMEOUT 120)

# Voxels written by a compute job (docs/plans/gpu-compute.md, C2): the example's check, no window
# (examples/35-gpu-compute: --headless-check).
if(TARGET gpu_compute)
    add_test(NAME gpu_voxels_written COMMAND gpu_compute --headless-check
             WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/examples/gpu_compute)
    set_tests_properties(gpu_voxels_written PROPERTIES LABELS gpu TIMEOUT 120)
endif()
