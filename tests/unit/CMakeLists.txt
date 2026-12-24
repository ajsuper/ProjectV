# Unit tests: pure CPU, no window and no GPU, so they run anywhere ctest does.
#
#   cmake --preset dev && cmake --build --preset dev && ctest --preset dev
#
# doctest is found as a package first and taken from the submodule otherwise, the same order every
# other dependency follows. It is header-only, so the submodule path names its header directory
# rather than running its own CMake build.
find_package(doctest CONFIG QUIET)
if(NOT TARGET doctest::doctest)
    if(NOT EXISTS "${PROJECT_SOURCE_DIR}/external/doctest/doctest/doctest.h")
        message(FATAL_ERROR "PROJV_BUILD_TESTS needs doctest: run "
                            "`git submodule update --init external/doctest`, or install it.")
    endif()
    add_library(projv_doctest INTERFACE)
    target_include_directories(projv_doctest SYSTEM INTERFACE "${PROJECT_SOURCE_DIR}/external/doctest")
    add_library(doctest::doctest ALIAS projv_doctest)
endif()

add_executable(projv_unit_tests
    main.cpp
    test_application.cpp
    test_lifecycle.cpp
    test_attachments.cpp
    test_block_table.cpp
    test_component_space.cpp
    test_voxel_set.cpp
    test_voxel_window.cpp
    test_paged_allocator.cpp
    test_voxel_pool_sizing.cpp
    test_palette_overflow.cpp
    test_tile_collision.cpp
    test_tile_table.cpp
    test_color.cpp
    test_collision_geometry.cpp
    test_entities.cpp
    test_events.cpp
    test_input.cpp
    test_local_ids.cpp
    test_net.cpp
    test_loose_bvh.cpp
    test_physics_character.cpp
    test_physics_edits.cpp
    test_physics_fracture.cpp
    test_physics_golden.cpp
    test_physics_tiles.cpp
    test_physics_grid.cpp
    test_physics_debris.cpp
    test_physics_groups.cpp
    test_physics_contacts.cpp
    test_physics_kinematic.cpp
    test_physics_loading.cpp
    test_physics_joints.cpp
    test_physics_materials.cpp
    test_physics_net.cpp
    test_physics_prediction.cpp
    test_physics_queries.cpp
    test_physics_reliability.cpp
    test_replication.cpp
    test_physics_runtime.cpp
    test_physics_world.cpp
    test_slot_reuse.cpp
    test_scene_bridge.cpp
    test_scene_delete.cpp
    test_scene_loading.cpp
    test_render_passes.cpp
    test_shaders.cpp
    test_world_loading.cpp
    test_time.cpp
    test_voxel_edits.cpp
    test_vr_sculpt.cpp
)
target_link_libraries(projv_unit_tests PRIVATE projectV doctest::doctest)
# The VR sculptor's model (examples/73-vr/sculpt.h): pure CPU, so tested whether or not PROJV_XR is on.
target_include_directories(projv_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/examples/73-vr")
projv_copy_runtime_dlls(projv_unit_tests)   # GLFW's DLL beside it on Windows (cmake/ProjectVRuntimeDlls.cmake)
if(PROJV_BUILD_UI)
    target_sources(projv_unit_tests PRIVATE test_ui.cpp test_ui_user.cpp)
endif()
if(PROJV_BUILD_AUDIO)
    target_sources(projv_unit_tests PRIVATE test_audio.cpp test_runtime_audio.cpp test_impact_sounds.cpp test_sound_reflections.cpp)
    projv_stage_steam_audio(projv_unit_tests)
    target_compile_definitions(projv_unit_tests PRIVATE $<$<BOOL:${PROJV_STEAM_AUDIO}>:PROJV_TEST_STEAM_AUDIO>
        PROJV_AUDIO_ASSETS="${PROJECT_SOURCE_DIR}/examples/74-audio/assets")
endif()
if(WIN32)
    target_link_libraries(projv_unit_tests PRIVATE dbghelp)   # main.cpp's crash report
endif()
# Committed test data: the golden physics recording (test_physics_golden.cpp).
target_compile_definitions(projv_unit_tests PRIVATE PROJV_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
    PROJV_SHARED_UI_DIR="${PROJECT_SOURCE_DIR}/examples/shared/ui")
target_compile_options(projv_unit_tests PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra>
)

add_test(NAME projv_unit_tests COMMAND projv_unit_tests)

# The physics soak: thousands of bodies for minutes of simulated time. Not in the default run
# (`ctest --preset dev` excludes the label); `ctest --preset soak`, or set PROJV_SOAK yourself.
add_test(NAME physics_soak COMMAND projv_unit_tests -tc=soak*)
set_tests_properties(physics_soak PROPERTIES ENVIRONMENT "PROJV_SOAK=1" LABELS soak TIMEOUT 3600)

# The example self-tests below are bash scripts, so they are left out on Windows.

# Real sockets on localhost (ENet). Not in the default run either: `ctest --preset net`.
add_test(NAME net_sockets COMMAND projv_unit_tests -tc=enet* --no-skip)
set_tests_properties(net_sockets PROPERTIES LABELS net TIMEOUT 60)
# The multiplayer example as three processes (a server, two headless clients) on localhost.
if(NOT WIN32 AND TARGET mp_server AND TARGET mp_client)
    add_test(NAME multiplayer_selftest
             COMMAND ${PROJECT_SOURCE_DIR}/examples/70-multiplayer/selftest.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(multiplayer_selftest PROPERTIES LABELS net TIMEOUT 120)
endif()
# A hundred bot clients against one server, as real sockets (examples/70-multiplayer/scale.sh).
if(NOT WIN32 AND TARGET mp_server AND TARGET mp_bots)
    add_test(NAME multiplayer_scale
             COMMAND ${PROJECT_SOURCE_DIR}/examples/70-multiplayer/scale.sh ${CMAKE_BINARY_DIR} 100)
    set_tests_properties(multiplayer_scale PROPERTIES LABELS net TIMEOUT 180)
endif()

# The party game as four processes (a server; three clients wandering, shoving, building, bombing).
if(NOT WIN32 AND TARGET party_demo_server AND TARGET party_demo)
    add_test(NAME party_selftest
             COMMAND ${PROJECT_SOURCE_DIR}/examples/90-party-demo/selftest.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(party_selftest PROPERTIES LABELS net TIMEOUT 300)
endif()

# The playground as three processes (a server; two clients using every tool on the castle).
if(NOT WIN32 AND TARGET playground_demo_server AND TARGET playground_demo)
    add_test(NAME playground_selftest
             COMMAND ${PROJECT_SOURCE_DIR}/examples/95-playground-demo/selftest.sh ${CMAKE_BINARY_DIR})
    set_tests_properties(playground_selftest PROPERTIES LABELS net TIMEOUT 180)
endif()

# The audio example walked with no window and no sound device: what each ear is sent (examples/74-audio).
if(TARGET audio)
    add_test(NAME audio_check COMMAND audio --headless-check WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/examples/audio)
    set_tests_properties(audio_check PROPERTIES TIMEOUT 120)
endif()
# The lifecycle example's whole loop -- worlds closed and opened, a session hosted and left -- without a
# window (examples/19-lifecycle: --headless-check). CPU only.
if(TARGET lifecycle)
    add_test(NAME lifecycle_check COMMAND lifecycle --headless-check
             WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/examples/lifecycle)
    set_tests_properties(lifecycle_check PROPERTIES TIMEOUT 120)
endif()

# The falling-sand automaton's scenarios, without a window (examples/92-falling-sand-demo: --headless-check). CPU only.
if(TARGET falling_sand_demo)
    add_test(NAME falling_sand_check COMMAND falling_sand_demo --headless-check
             WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/examples/falling_sand_demo)
    set_tests_properties(falling_sand_check PROPERTIES TIMEOUT 300)
endif()

# The logo demo's scene, built without a window and checked (examples/96-logo-demo: --headless-check). CPU only.
if(TARGET logo_demo)
    add_test(NAME logo_demo_check COMMAND logo_demo --headless-check
             WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/examples/logo_demo)
    set_tests_properties(logo_demo_check PROPERTIES TIMEOUT 60)
endif()

# The install as a user's project sees it: installed to a fresh prefix, a program outside the tree found
# it with find_package, built, linked and ran (known-latent-issues #40). See tests/install/.
if(PROJV_INSTALL)
    string(REPLACE ";" "|" consumer_prefix_path "${CMAKE_PREFIX_PATH}")
    add_test(NAME install_consumer
             COMMAND ${CMAKE_COMMAND}
                     -DBUILD_DIR=${CMAKE_BINARY_DIR}
                     -DSOURCE=${PROJECT_SOURCE_DIR}/tests/install/consumer
                     -DWORK=${CMAKE_CURRENT_BINARY_DIR}/install_consumer
                     -DCONFIG=$<CONFIG>
                     "-DPREFIX_PATH=${consumer_prefix_path}"
                     -P ${PROJECT_SOURCE_DIR}/tests/install/check_install.cmake)
    set_tests_properties(install_consumer PROPERTIES TIMEOUT 600)
endif()

# The Terraformer demo's headless check (examples/99-terraformer-demo): a 64 m world generated and sculpted
# twice, no window, no GPU. A few seconds.
if(TARGET terraformer_demo)
    add_test(NAME terraformer_headless COMMAND terraformer_demo --headless-check)
    set_tests_properties(terraformer_headless PROPERTIES TIMEOUT 300)
endif()

# Not a compile: a scan of the voxel layer's includes. See check_layering.cmake.
add_test(NAME layering
         COMMAND ${CMAKE_COMMAND} -DPROJV_ROOT=${PROJECT_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/check_layering.cmake)

# The shader library: each file compiles alone and together, and declares no uniform
# and no unprefixed symbol. See check_shader_library.cmake.
add_test(NAME shader_library
         COMMAND ${CMAKE_COMMAND}
                 -DGLSLC=$<TARGET_FILE:projv_glslc>
                 -DLIBRARY=${PROJECT_SOURCE_DIR}/shaders/include
                 -DWORK=${CMAKE_CURRENT_BINARY_DIR}/shader_library
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/check_shader_library.cmake)
