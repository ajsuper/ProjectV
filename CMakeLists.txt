cmake_minimum_required(VERSION 3.20) # bgfx.cmake requires 3.20.
# $<LINK_ONLY:...> in a target's own link libraries: how the engine links Jolt without taking on
# its compile flags (see projv_physics). CMake 3.24+; older versions fall back to passing Jolt's
# flags to the whole engine, which builds and runs the same but needs the same CPU features.
if(POLICY CMP0131)
    cmake_policy(SET CMP0131 NEW)
endif()
# C as well as C++: several dependencies and one example bring C sources -- bgfx's 3rdparty,
# Assimp's bundled zlib, and Lua, which the SceneEditor's brush system embeds.
project(ProjectV VERSION 0.1.0 LANGUAGES C CXX)

# Links `dep` to `target` for linking only: none of its compile flags, defines or include paths reach
# the target's sources (one file each includes Jolt, ENet and RmlUi; see projv_physics). The name goes
# through $<TARGET_NAME:> with any alias resolved, because an install export copies a name inside
# $<LINK_ONLY:> verbatim otherwise: a vendored `enet` reached consumers as a bare `-lenet`, and the
# alias `RmlUi::Core` as a target no package defines (known-latent-issues #40).
function(projv_link_only target dep)
    get_target_property(real ${dep} ALIASED_TARGET)
    if(NOT real)
        set(real ${dep})
    endif()
    target_link_libraries(${target} PRIVATE "$<LINK_ONLY:$<TARGET_NAME:${real}>>")
endfunction()

# ProjectV builds as one static library, `projectV`, exported as `ProjectV::projectV`.
#
# Every dependency is resolved the same way: look for an installed config package first
# (which is what vcpkg, a system install, or a superbuild provides), and fall back to the
# in-tree submodule. That means the vcpkg build and the submodule build take the *same*
# code path through this file rather than being two separate build systems that drift.

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# A killed build can leave zero-byte objects and dependency files that the next build trusts.
# Configure runs between builds, so it clears them here (cmake/scrub_truncated_build.cmake).
include(scrub_truncated_build)
projv_scrub_truncated_build("${PROJECT_BINARY_DIR}")
# The submodule patches (cmake/patches/) are applied with `git apply`, which takes a patch's line endings
# literally. .gitattributes keeps them LF in a checkout, but a clone made before it, or a patch copied through
# an editor, can carry CRLF, and then every hunk fails to match. So configure applies an LF copy written to the
# build folder, whatever the checkout holds. (`--ignore-whitespace` would match the context but write the CRs into
# the patched sources.)
#
# Written with file(CONFIGURE ... NEWLINE_STYLE LF), not file(WRITE): on Windows file(WRITE) writes text mode and
# turns every LF back into CRLF. CONFIGURE substitutes @VAR@, so each @ goes in as @PROJV_AT@ and comes out as itself
# (a hunk line starts with a space, + or -, so no #cmakedefine line can occur).
function(projv_lf_patch patch outVar)
    file(READ "${patch}" text)
    string(REPLACE "\r\n" "\n" text "${text}")
    string(REPLACE "@" "@PROJV_AT@" text "${text}")
    set(PROJV_AT "@")
    get_filename_component(leaf "${patch}" NAME)
    set(lf "${PROJECT_BINARY_DIR}/patches/${leaf}")
    file(CONFIGURE OUTPUT "${lf}" CONTENT "${text}" @ONLY NEWLINE_STYLE LF)
    set(${outVar} "${lf}" PARENT_SCOPE)
endfunction()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Build type only matters for single-config generators, where an unset one silently means
# "no optimisation flags at all" -- which used to be masked by -O3 being hard-appended to
# CMAKE_CXX_FLAGS for every build, debug included.
get_property(PROJV_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT PROJV_MULTI_CONFIG AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

# This engine and its examples are compute-bound in ways that care -- voxelization, noise
# generation, tree64 construction -- and the previous build hard-appended -O3 to every
# configuration, so CMake's stock RelWithDebInfo (-O2) would be a silent slowdown against what this
# code was developed and profiled against.
#
# Applied per target rather than by raising CMAKE_CXX_FLAGS_RELWITHDEBINFO globally: that reaches
# the vendored third-party code too, and Assimp's generated IFC readers are large enough that GCC
# has been seen to segfault compiling them at -O3. Our code wants the optimisation; their code
# should build the way upstream expects.
set(PROJV_OPTIMISED_BUILD_FLAGS
    $<$<AND:$<NOT:$<CONFIG:Debug>>,$<CXX_COMPILER_ID:GNU,Clang,AppleClang>>:-O3>)

# Archives land in the build tree. They used to be written to an in-source lib/, which is
# how that directory accumulated archives for targets that no longer existed and handed
# stale objects to anything linking -L lib.
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

option(PROJV_BUILD_EXAMPLES "Build the bundled examples" OFF)
option(PROJV_INSTALL        "Generate the install and export rules" ON)
option(PROJV_XR             "Build the OpenXR module (xr/): VR through a headset runtime, Vulkan only" OFF)
# What draws (docs/plans/vulkan-backend.md, D11): bgfx, the reference, or the Vulkan backend being built.
set(PROJV_RENDER_BACKEND "bgfx" CACHE STRING "The GPU backend: bgfx or vulkan")
set_property(CACHE PROJV_RENDER_BACKEND PROPERTY STRINGS bgfx vulkan)
if(NOT PROJV_RENDER_BACKEND MATCHES "^(bgfx|vulkan)$")
    message(FATAL_ERROR "PROJV_RENDER_BACKEND must be bgfx or vulkan, not ${PROJV_RENDER_BACKEND}")
endif()
if(PROJV_RENDER_BACKEND STREQUAL "vulkan" AND PROJV_XR)
    message(FATAL_ERROR "PROJV_XR needs the bgfx backend until the Vulkan backend's V6 (docs/plans/vulkan-backend.md)")
endif()
option(PROJV_VK_VALIDATION_DEFAULT "The Vulkan backend's validation is on unless PROJV_VK_VALIDATION=0 (D12)" ON)

# --- Logging categories (all ON by default) -----------------------------------------
option(PROJV_LOG_TRACE  "Enable trace logging"             ON)
option(PROJV_LOG_PERF   "Enable performance logging"        ON)
option(PROJV_LOG_EDIT   "Enable editing pathway logging"    ON)
option(PROJV_LOG_RENDER "Enable rendering pathway logging"  ON)
option(PROJV_LOG_INFO   "Enable info logging"               ON)
option(PROJV_LOG_WARN   "Enable warning logging"            ON)
option(PROJV_LOG_ERROR  "Enable error logging"              ON)

# Preset: disable everything except WARN+ERROR for release/production builds.
# Usage: cmake -DPROJV_LOG_MINIMAL=ON ..
# It masks the optional categories when the set is worked out below, and never writes them: the
# PROJV_LOG_<CATEGORY> cache entries keep what the user chose, so turning it off brings them back.
option(PROJV_LOG_MINIMAL "Disable all optional logging (keep only WARN+ERROR)" OFF)

set(PROJV_LOG_DEFS "")
foreach(category TRACE PERF EDIT RENDER INFO WARN ERROR)
    if(PROJV_LOG_MINIMAL AND NOT category MATCHES "^(WARN|ERROR)$")
        continue()
    endif()
    if(PROJV_LOG_${category})
        list(APPEND PROJV_LOG_DEFS PROJV_ENABLE_${category})
    endif()
endforeach()
message(STATUS "ProjectV logging categories: ${PROJV_LOG_DEFS}")

# --- Linux GLFW native backend: Wayland (default) or X11 -----------------------------
# This is PUBLIC on the target below rather than a directory-scope define. render_instance.h
# selects GLFW_EXPOSE_NATIVE_WAYLAND or _X11 from it, so a consumer that compiled without it
# would pick a different native handle than the library it links against.
option(PROJV_USE_X11 "Use X11 backend for GLFW on Linux (OFF = Wayland)" OFF)
if(PROJV_USE_X11)
    message(STATUS "GLFW Linux backend: X11")
else()
    message(STATUS "GLFW Linux backend: Wayland")
endif()

# =====================================================================================
# Dependencies
# =====================================================================================

# bgfx. The config package is what vcpkg's `bgfx` port installs; the submodule fallback is
# bgfx.cmake, which is what that port is *built from*, so both give the same targets and the
# same bgfx_compile_shaders. This replaced an ExternalProject that shelled out to bgfx's GENie
# makefile and then declared IMPORTED targets whose location was hardcoded to a macOS path on
# every platform -- so the imported bgfx target had never been correct on Linux.
find_package(bgfx CONFIG QUIET)
if(bgfx_FOUND)
    message(STATUS "bgfx: found installed config package")
    set(PROJV_BGFX_STAGING_MB 32)   # a bgfx built elsewhere keeps its default staging buffer
else()
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/bgfx.cmake/CMakeLists.txt")
        message(FATAL_ERROR
            "bgfx was not found and external/bgfx.cmake is missing.\n"
            "Either install bgfx (vcpkg: `vcpkg install bgfx[tools]`) or check out the "
            "submodules: git submodule update --init --recursive")
    endif()
    message(STATUS "bgfx: building from external/bgfx.cmake")
    set(PROJV_VENDORED_DEPS ON)
    # Point bgfx.cmake at the bgfx/bx/bimg submodules this repo already pins, rather than at
    # its own nested copies, so the engine keeps building against the revisions it was
    # developed against.
    set(BGFX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/bgfx" CACHE STRING "" FORCE)
    set(BX_DIR   "${CMAKE_CURRENT_SOURCE_DIR}/external/bx"   CACHE STRING "" FORCE)
    set(BIMG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/bimg" CACHE STRING "" FORCE)
    set(BGFX_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE) # ~30 sample apps we never run.
    set(BGFX_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    # shaderc only. The texture and geometry viewers link bgfx's example-common, which drags in
    # the sample framework this build has no use for and adds minutes to a cold build.
    set(BGFX_BUILD_TOOLS          ON  CACHE BOOL "" FORCE)
    set(BGFX_BUILD_TOOLS_SHADER   ON  CACHE BOOL "" FORCE)
    set(BGFX_BUILD_TOOLS_BIN2C    OFF CACHE BOOL "" FORCE)
    set(BGFX_BUILD_TOOLS_GEOMETRY OFF CACHE BOOL "" FORCE)
    set(BGFX_BUILD_TOOLS_TEXTURE  OFF CACHE BOOL "" FORCE)
    set(BGFX_BUILD_EXAMPLE_COMMON OFF CACHE BOOL "" FORCE)
    set(BGFX_INSTALL        ${PROJV_INSTALL} CACHE BOOL "" FORCE)
    if(PROJV_XR)
        # Two renderers (a headset's eyes) of film's size hold ~100 framebuffers, and a resize briefly holds a
        # renderer's old ones and its new ones at once (bgfx frees at the end of the frame). Past bgfx's default
        # 128, createFrameBuffer fails and the passes whose targets it was making draw into the window instead.
        set(BGFX_CONFIG_MAX_FRAME_BUFFERS 512 CACHE STRING "" FORCE)
    endif()
    # Patches to the bgfx submodule, applied here in this order when they are not already, as Jolt's
    # patch is (a bgfx found elsewhere has neither):
    # - bgfx-frame-timer-opt-in.patch: Vulkan's whole-frame GPU timer runs only while the profiler is
    #   on (BGFX_DEBUG_PROFILER), as the per-view timers already do. The NVIDIA driver segfaults in
    #   that timer now and then (docs/plans/known-latent-issues.md #25), and nothing reads GPU times
    #   without turning the profiler on.
    # - bgfx-vulkan-hooks.patch (PROJV_XR): hooks that let the OpenXR runtime create bgfx's VkInstance
    #   and VkDevice (XR_KHR_vulkan_enable2), and bgfx::getNativeTexture, the VkImage behind a texture,
    #   for copying each eye into the headset's swapchain (src/xr/). Unset, the hooks change nothing,
    #   so a non-xr build that finds them applied (by an xr configure: the submodule is shared) leaves them.
    # Both touch src/renderer_vk.cpp, in hunks apart, so each applies with or without the other.
    # Each is applied from an LF copy (projv_lf_patch), so a checkout with CRLF line endings still applies.
    projv_lf_patch("${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/bgfx-frame-timer-opt-in.patch" PROJV_BGFX_TIMER_PATCH)
    set(PROJV_BGFX_PATCHES "${PROJV_BGFX_TIMER_PATCH}")
    if(PROJV_XR)
        projv_lf_patch("${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/bgfx-vulkan-hooks.patch" PROJV_BGFX_HOOKS_PATCH)
        list(APPEND PROJV_BGFX_PATCHES "${PROJV_BGFX_HOOKS_PATCH}")
    endif()
    find_package(Git QUIET)
    if(GIT_FOUND)
        foreach(PROJV_BGFX_PATCH IN LISTS PROJV_BGFX_PATCHES)
            get_filename_component(PROJV_BGFX_PATCH_NAME "${PROJV_BGFX_PATCH}" NAME)
            execute_process(COMMAND "${GIT_EXECUTABLE}" apply --reverse --check "${PROJV_BGFX_PATCH}"
                            WORKING_DIRECTORY "${BGFX_DIR}"
                            RESULT_VARIABLE PROJV_BGFX_PATCHED OUTPUT_QUIET ERROR_QUIET)
            if(NOT PROJV_BGFX_PATCHED EQUAL 0)
                execute_process(COMMAND "${GIT_EXECUTABLE}" apply --check "${PROJV_BGFX_PATCH}"
                                WORKING_DIRECTORY "${BGFX_DIR}"
                                RESULT_VARIABLE PROJV_BGFX_PATCH_CLEAN OUTPUT_QUIET ERROR_QUIET)
                if(NOT PROJV_BGFX_PATCH_CLEAN EQUAL 0 AND PROJV_BGFX_PATCH_NAME STREQUAL "bgfx-frame-timer-opt-in.patch")
                    # An earlier version of the timer patch may be in place: src/renderer_vk.cpp goes back
                    # to the pinned commit before this one is applied -- and with it the Vulkan hooks'
                    # part of that file, so their other files go back too and the hooks are re-applied
                    # next, when PROJV_XR asks for them.
                    message(STATUS "Replacing an earlier bgfx-frame-timer-opt-in.patch in external/bgfx")
                    execute_process(COMMAND "${GIT_EXECUTABLE}" checkout -- src/renderer_vk.cpp src/bgfx.cpp include/bgfx/platform.h
                                    WORKING_DIRECTORY "${BGFX_DIR}" OUTPUT_QUIET ERROR_QUIET)
                endif()
                execute_process(COMMAND "${GIT_EXECUTABLE}" apply "${PROJV_BGFX_PATCH}"
                                WORKING_DIRECTORY "${BGFX_DIR}"
                                RESULT_VARIABLE PROJV_BGFX_PATCH_FAILED)
                if(PROJV_BGFX_PATCH_FAILED)
                    message(FATAL_ERROR "Could not apply ${PROJV_BGFX_PATCH} to external/bgfx: is the "
                                        "submodule at the pinned commit (`git submodule update external/bgfx`)?")
                endif()
                message(STATUS "Applied cmake/patches/${PROJV_BGFX_PATCH_NAME} to external/bgfx")
            endif()
        endforeach()
    elseif(PROJV_XR)
        message(FATAL_ERROR "PROJV_XR needs git, to apply cmake/patches/bgfx-vulkan-hooks.patch to external/bgfx")
    else()
        message(WARNING "git was not found to patch external/bgfx: Vulkan times every frame on the GPU")
    endif()
    add_subdirectory(external/bgfx.cmake)
    # Vulkan stages a frame's buffer and texture updates in one scratch buffer per frame in flight;
    # past it every update allocates Vulkan memory of its own, which stalled big uploads for seconds
    # (docs/plans/known-latent-issues.md #45). bgfx's default is 32 MB; the engine's flush stages at
    # most three quarters of this. Three of them are allocated (in VRAM, where resizable BAR exposes it).
    set(PROJV_BGFX_STAGING_MB 128 CACHE STRING "bgfx's Vulkan scratch staging buffer, MB per frame in flight")
    math(EXPR PROJV_BGFX_STAGING_BYTES "${PROJV_BGFX_STAGING_MB} * 1048576")
    target_compile_definitions(bgfx PRIVATE BGFX_CONFIG_PER_FRAME_SCRATCH_STAGING_BUFFER_SIZE=${PROJV_BGFX_STAGING_BYTES})
endif()
if(PROJV_XR AND bgfx_FOUND)
    message(FATAL_ERROR "PROJV_XR needs the submodule bgfx (cmake/patches/bgfx-vulkan-hooks.patch); "
                        "an installed bgfx package lacks the Vulkan hooks.")
endif()

# bgfx.cmake names its libraries `bgfx`, `bx` and `bimg` with no namespace; the installed
# config package names them `bgfx::bgfx` and so on. Normalise to the namespaced spelling so
# the rest of this file does not care which one is in play.
foreach(lib bgfx bx bimg)
    if(NOT TARGET bgfx::${lib} AND TARGET ${lib})
        add_library(bgfx::${lib} ALIAS ${lib})
    endif()
endforeach()
if(NOT TARGET bgfx::bgfx)
    message(FATAL_ERROR "bgfx was resolved but no usable bgfx target was produced.")
endif()

# glm / spdlog / nlohmann_json / glfw3: same find-then-fallback shape.
# Each vendored dependency installs its own config package into the same prefix, so the
# find_dependency() calls in ProjectVConfig.cmake resolve there. Without this the export set
# would name targets that exist nowhere in the install tree.
find_package(glm CONFIG QUIET)
if(NOT glm_FOUND)
    set(GLM_BUILD_INSTALL ${PROJV_INSTALL} CACHE BOOL "" FORCE)
    add_subdirectory(external/glm)
    set(PROJV_VENDORED_DEPS ON)
endif()

find_package(spdlog CONFIG QUIET)
if(NOT spdlog_FOUND)
    set(SPDLOG_INSTALL ${PROJV_INSTALL} CACHE BOOL "" FORCE)
    add_subdirectory(external/spdlog)
    set(PROJV_VENDORED_DEPS ON)
endif()

find_package(nlohmann_json CONFIG QUIET)
if(NOT nlohmann_json_FOUND)
    set(JSON_Install ${PROJV_INSTALL} CACHE BOOL "" FORCE)
    add_subdirectory(external/json)
    set(PROJV_VENDORED_DEPS ON)
endif()

# EnTT: header-only, so the submodule path declares its target directly rather than running
# EnTT's own CMake, which needs 3.28 against our 3.20 floor. The vendored target is IMPORTED and
# named EnTT::EnTT, the same name the installed package exports, so ProjectV's export set records
# `EnTT::EnTT` whichever path produced it and find_dependency(EnTT) resolves it for a consumer.
# Pinned (v4.0.0); upgrade it deliberately, with the unit tests run.
find_package(EnTT CONFIG QUIET)
if(NOT TARGET EnTT::EnTT)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/entt/src/entt/entt.hpp")
        message(FATAL_ERROR "EnTT was not found and external/entt is missing: run "
                            "`git submodule update --init external/entt`, or install EnTT.")
    endif()
    add_library(EnTT::EnTT INTERFACE IMPORTED GLOBAL)
    set_target_properties(EnTT::EnTT PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/external/entt/src"
        INTERFACE_COMPILE_FEATURES cxx_std_20)
    set(PROJV_VENDORED_ENTT ON)
    set(PROJV_VENDORED_DEPS ON)
endif()

# Jolt Physics: the dynamics library (runtime/physics). Pinned (v5.6.0); upgrade it deliberately,
# with the physics determinism tests run, because a new Jolt can change simulation results.
#
# The options are part of the engine's contract, not tuning:
# - CROSS_PLATFORM_DETERMINISTIC: the same inputs give bit-identical results on every platform
#   and compiler Jolt supports. Networking, replays and the save/restore tests rest on it.
# - CPP_RTTI_ENABLED: our physics code subclasses Jolt interfaces and is compiled with RTTI, which
#   needs the base classes' typeinfo; Jolt without RTTI would leave it undefined at link time.
# - USE_ASSERTS: misuse fails loudly in the dev build. PROJV_PHYSICS_ASSERTS, off in release.
# - Everything Jolt can build that the engine does not use (GPU compute, the debug renderer, the
#   profiler, object streams, LTO, warnings-as-errors) is off.
option(PROJV_PHYSICS_ASSERTS "Build Jolt with its assertions on" ON)
find_package(Jolt CONFIG QUIET)
if(NOT TARGET Jolt::Jolt)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/JoltPhysics/Build/CMakeLists.txt")
        message(FATAL_ERROR "Jolt was not found and external/JoltPhysics is missing: run "
                            "`git submodule update --init external/JoltPhysics`, or install Jolt.")
    endif()
    set(CROSS_PLATFORM_DETERMINISTIC ON CACHE BOOL "" FORCE)
    set(DOUBLE_PRECISION OFF CACHE BOOL "" FORCE)
    set(CPP_RTTI_ENABLED ON CACHE BOOL "" FORCE)
    set(USE_ASSERTS ${PROJV_PHYSICS_ASSERTS} CACHE BOOL "" FORCE)
    set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
    set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
    set(ENABLE_OBJECT_STREAM OFF CACHE BOOL "" FORCE)
    set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
    set(PROFILER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
    set(JPH_USE_DX12 OFF CACHE BOOL "" FORCE)
    set(JPH_USE_VK OFF CACHE BOOL "" FORCE)
    set(JPH_USE_MTL OFF CACHE BOOL "" FORCE)
    set(JPH_USE_CPU_COMPUTE OFF CACHE BOOL "" FORCE)
    set(JPH_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    # Jolt's default on MSVC is the static C runtime (/MT); everything else here (bgfx, GLFW's DLL, the
    # engine) uses the DLL runtime (/MD), and mixing them does not link. No effect off MSVC.
    set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "" FORCE)
    set(ENABLE_INSTALL ${PROJV_INSTALL} CACHE BOOL "" FORCE)
    # One patch to the submodule: a read-only accessor for the impulses the solver applied at each
    # contact, which breaking under load needs (runtime/physics/physics_world.h: contactLoads). Applied
    # here when it is not already; a Jolt found elsewhere lacks it, and the engine then breaks on
    # impact energy alone (PROJV_JOLT_APPLIED_IMPULSES undefined).
    projv_lf_patch("${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/jolt-applied-impulses.patch" PROJV_JOLT_PATCH)
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(COMMAND "${GIT_EXECUTABLE}" apply --reverse --check "${PROJV_JOLT_PATCH}"
                        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/external/JoltPhysics"
                        RESULT_VARIABLE PROJV_JOLT_PATCHED OUTPUT_QUIET ERROR_QUIET)
        if(NOT PROJV_JOLT_PATCHED EQUAL 0)
            # An earlier version of the patch may be in place: the files it touches carry nothing
            # else, so they go back to the pinned commit before this one is applied.
            execute_process(COMMAND "${GIT_EXECUTABLE}" apply --check "${PROJV_JOLT_PATCH}"
                            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/external/JoltPhysics"
                            RESULT_VARIABLE PROJV_JOLT_PATCH_CLEAN OUTPUT_QUIET ERROR_QUIET)
            if(NOT PROJV_JOLT_PATCH_CLEAN EQUAL 0)
                message(STATUS "Replacing an earlier jolt-applied-impulses.patch in external/JoltPhysics")
                execute_process(COMMAND "${GIT_EXECUTABLE}" checkout --
                                        Jolt/Physics/Constraints/ContactConstraintManager.cpp
                                        Jolt/Physics/Constraints/ContactConstraintManager.h
                                        Jolt/Physics/PhysicsSystem.h
                                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/external/JoltPhysics"
                                OUTPUT_QUIET ERROR_QUIET)
            endif()
            execute_process(COMMAND "${GIT_EXECUTABLE}" apply "${PROJV_JOLT_PATCH}"
                            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/external/JoltPhysics"
                            RESULT_VARIABLE PROJV_JOLT_PATCH_FAILED)
            if(PROJV_JOLT_PATCH_FAILED)
                message(FATAL_ERROR "Could not apply ${PROJV_JOLT_PATCH} to external/JoltPhysics: is the "
                                    "submodule at the pinned commit (`git submodule update external/JoltPhysics`)?")
            endif()
            message(STATUS "Applied cmake/patches/jolt-applied-impulses.patch to external/JoltPhysics")
        endif()
        set(PROJV_JOLT_APPLIED_IMPULSES ON)
    else()
        message(WARNING "git was not found to patch external/JoltPhysics: breaking under load is off")
    endif()
    add_subdirectory(external/JoltPhysics/Build)
    set(PROJV_VENDORED_DEPS ON)
endif()

# ENet: UDP with reliable and unreliable channels (net/, docs/plans/networking.md). Pinned (v1.3.18).
# Only src/net/transport_enet.cpp includes it (the `layering` test enforces it). vcpkg's port is
# found first; otherwise the submodule is built, given the include path its own CMake leaves out.
find_package(unofficial-enet CONFIG QUIET)
if(TARGET unofficial::enet::enet)
    set(PROJV_ENET_TARGET unofficial::enet::enet)
else()
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/enet/CMakeLists.txt")
        message(FATAL_ERROR "ENet was not found and external/enet is missing: run "
                            "`git submodule update --init external/enet`, or install ENet.")
    endif()
    add_subdirectory(external/enet EXCLUDE_FROM_ALL)
    target_include_directories(enet INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/external/enet/include>)
    set_target_properties(enet PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if(WIN32)
        target_link_libraries(enet INTERFACE ws2_32 winmm)
    endif()
    set(PROJV_ENET_TARGET enet)
    set(PROJV_VENDORED_ENET ON)
    set(PROJV_VENDORED_DEPS ON)
endif()

# The UI's user layer (docs/plans/ui.md, D5, D8): RmlUi 6.3, with FreeType 2.14.3 as its font engine.
# Only src/ui/user/ includes RmlUi (the `layering` test enforces it). Installed copies are found first
# (vcpkg's `rmlui` and `freetype`); otherwise the submodules are built, static, FreeType without its
# optional codecs (zlib, bzip2, png, brotli, HarfBuzz), which RmlUi does not need.
option(PROJV_BUILD_UI "Build the UI module (ui/): the host, the dev layer and the user layer" ON)
if(PROJV_BUILD_UI)
    find_package(Freetype QUIET)
    if(NOT TARGET Freetype::Freetype)
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/freetype/CMakeLists.txt")
            message(FATAL_ERROR "FreeType was not found and external/freetype is missing: run "
                                "`git submodule update --init external/freetype`, or install FreeType.")
        endif()
        foreach(codec ZLIB BZIP2 PNG HARFBUZZ BROTLI)
            set(FT_DISABLE_${codec} ON CACHE BOOL "" FORCE)
        endforeach()
        set(PROJV_SAVED_SHARED ${BUILD_SHARED_LIBS})
        set(BUILD_SHARED_LIBS OFF)
        add_subdirectory(external/freetype EXCLUDE_FROM_ALL)
        set(BUILD_SHARED_LIBS ${PROJV_SAVED_SHARED})
        set_target_properties(freetype PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_compile_options(freetype PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>)
        add_library(Freetype::Freetype ALIAS freetype)
        set(PROJV_VENDORED_FREETYPE ON)
        set(PROJV_VENDORED_DEPS ON)
    endif()

    find_package(RmlUi CONFIG QUIET)
    if(TARGET RmlUi::Core)
        set(PROJV_RMLUI_TARGET RmlUi::Core)
    else()
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/RmlUi/CMakeLists.txt")
            message(FATAL_ERROR "RmlUi was not found and external/RmlUi is missing: run "
                                "`git submodule update --init external/RmlUi`, or install RmlUi.")
        endif()
        set(RMLUI_SAMPLES OFF CACHE BOOL "" FORCE)
        set(RMLUI_FONT_ENGINE "freetype" CACHE STRING "" FORCE)
        set(RMLUI_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
        set(PROJV_SAVED_SHARED ${BUILD_SHARED_LIBS})
        set(BUILD_SHARED_LIBS OFF)
        add_subdirectory(external/RmlUi EXCLUDE_FROM_ALL)
        set(BUILD_SHARED_LIBS ${PROJV_SAVED_SHARED})
        # Installed into ProjectV's own export (below) as ProjectV::rmlui_core, not RmlUi's "Core".
        set_target_properties(rmlui_core PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME rmlui_core)
        set(PROJV_RMLUI_TARGET RmlUi::Core)
        set(PROJV_VENDORED_RMLUI ON)
        set(PROJV_VENDORED_DEPS ON)
    endif()
endif()

# GLFW has no submodule; it is a system package on every platform ProjectV supports.
find_package(glfw3 CONFIG QUIET)
if(glfw3_FOUND)
    set(PROJV_GLFW_TARGET glfw)
else()
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(GLFW3 QUIET IMPORTED_TARGET glfw3)
    endif()
    if(TARGET PkgConfig::GLFW3)
        set(PROJV_GLFW_TARGET PkgConfig::GLFW3)
    else()
        message(STATUS "glfw3: no config or pkg-config module found, falling back to -lglfw")
        set(PROJV_GLFW_TARGET glfw)
    endif()
endif()

# =====================================================================================
# The library
# =====================================================================================

# One target. There used to be sixteen, one per .cpp, which no consumer ever linked a subset
# of -- its only real effect was that compose_io/voxel_management/material reference each
# other, so every caller had to wrap the archives in -Wl,--start-group and get the order
# right. Four of the seven example Makefiles did not, and worked only by luck.
add_library(projectV STATIC
    src/core/application.cpp
    src/core/events.cpp
    src/core/paths.cpp
    src/core/time.cpp

    src/graphics/basic_renderer.cpp
    src/graphics/gpu/formats.cpp
    src/graphics/camera.cpp
    src/graphics/disk_io.cpp
    src/graphics/engine_shaders.cpp
    src/graphics/gpu_interface.cpp
    src/graphics/manage_resources.cpp
    src/graphics/perform_renderer.cpp
    src/graphics/platform.cpp
    src/graphics/render_instance.cpp
    src/graphics/scene_gpu.cpp
    src/graphics/type_mapping.cpp

    src/runtime/entities.cpp
    src/runtime/loading.cpp
    src/runtime/fracture.cpp
    src/runtime/impact_fracture.cpp
    src/runtime/net.cpp
    src/runtime/replication.cpp
    src/runtime/physics.cpp
    src/runtime/scene_bridge.cpp

    src/utils/animation.cpp
    src/utils/attachments.cpp
    src/utils/collision_geometry.cpp
    src/utils/component_space.cpp
    src/net/transport_loopback.cpp
    src/net/wire.cpp
    src/utils/compose_io.cpp
    src/utils/scene_loading.cpp
    src/utils/editing.cpp
    src/utils/loose_bvh.cpp
    src/utils/block_table.cpp
    src/utils/tile_collision.cpp
    src/utils/tile_table.cpp
    src/utils/blob_voxels.cpp
    src/utils/material.cpp
    src/utils/picking.cpp
    src/utils/scene_query.cpp
    src/utils/voxel_islands.cpp
    src/utils/voxel_set.cpp
    src/utils/voxel_window.cpp
    src/utils/voxel_management.cpp
    src/utils/voxel_math.cpp
)
add_library(ProjectV::projectV ALIAS projectV)

# PUBLIC, so consumers inherit the include path. These were PRIVATE, which is exactly why
# every example Makefile had to re-list the same eight -I flags by hand.
#
# Headers install under <prefix>/include/projv/, and the install interface points *at* that
# directory rather than at its parent. So `#include "core/ecs.h"` keeps working unchanged
# while the install root stays free of a top-level core/, utils/ and data_structures/.
target_include_directories(projectV PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/projv>
)

target_compile_features(projectV PUBLIC cxx_std_20)

# PUBLIC. The log macros compile their call sites out, so a consumer built with a different
# set than the library silently gets different behaviour -- which is the situation the
# example Makefiles were in, each defining its own -DPROJV_ENABLE_* by hand.
target_compile_definitions(projectV PUBLIC ${PROJV_LOG_DEFS})
target_compile_definitions(projectV PRIVATE PROJV_BGFX_STAGING_MB=${PROJV_BGFX_STAGING_MB})
if(WIN32)
    # windows.h defines min, max, near and far as macros unless told not to, and drags in half of Win32.
    target_compile_definitions(projectV PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
if(PROJV_USE_X11)
    target_compile_definitions(projectV PUBLIC PROJV_USE_X11)
endif()

target_compile_options(projectV PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra>
    $<$<CXX_COMPILER_ID:MSVC>:/W4>
    ${PROJV_OPTIMISED_BUILD_FLAGS}
)

# glm and spdlog are used header-only, which is how they were used before the build was
# consolidated -- no example ever linked either. It matters more than it looks: spdlog's compiled
# target puts SPDLOG_COMPILED_LIB on its PUBLIC interface, so linking it would make libspdlog a
# hard requirement of every consumer of ProjectV, and of the installed package.
if(TARGET glm::glm-header-only)
    set(PROJV_GLM_TARGET glm::glm-header-only)
else()
    set(PROJV_GLM_TARGET glm::glm)
endif()
if(TARGET spdlog::spdlog_header_only)
    set(PROJV_SPDLOG_TARGET spdlog::spdlog_header_only)
else()
    set(PROJV_SPDLOG_TARGET spdlog::spdlog)
endif()

# PUBLIC: these appear in the public headers. GLFW in render_instance.h and graphics/gpu/gpu.h, glm
# through core/math.h, spdlog through core/log.h, and nlohmann_json through graphics/disk_io.h.
# bgfx is PRIVATE: only the GPU backend includes it (src/graphics/bgfx/; the `layering` test
# enforces it), so a program sees gpu:: and never bgfx's headers.
if(PROJV_RENDER_BACKEND STREQUAL "bgfx")
    target_sources(projectV PRIVATE src/graphics/bgfx/gpu_bgfx.cpp)
    target_compile_definitions(projectV PRIVATE PROJV_GPU_BGFX)
    target_link_libraries(projectV PRIVATE
        bgfx::bgfx
        bgfx::bx
        bgfx::bimg
    )
else()
    # The Vulkan backend (docs/plans/vulkan-backend.md, D3): Vulkan-Headers, volk (the loader, loaded at
    # run time) and VMA, pinned submodules. Compiled apart so their headers reach src/graphics/gpu/ and
    # the ImGui renderer, and nothing else (the `layering` test enforces it).
    foreach(dep Vulkan-Headers volk VulkanMemoryAllocator SPIRV-Reflect)
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/${dep}/README.md")
            message(FATAL_ERROR "The Vulkan backend needs external/${dep}: run `git submodule update --init external/${dep}`")
        endif()
    endforeach()
    set(PROJV_VULKAN_INCLUDES
        "${CMAKE_CURRENT_SOURCE_DIR}/external/Vulkan-Headers/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/external/volk"
        "${CMAKE_CURRENT_SOURCE_DIR}/external/VulkanMemoryAllocator/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/external/SPIRV-Reflect")
    set(PROJV_VULKAN_DEFS VK_NO_PROTOTYPES)
    if(WIN32)
        list(APPEND PROJV_VULKAN_DEFS VK_USE_PLATFORM_WIN32_KHR NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    add_library(projv_gpu_vulkan OBJECT
        src/graphics/gpu/vk_device.cpp
        src/graphics/gpu/vk_frame.cpp
        src/graphics/gpu/vk_memory.cpp
        src/graphics/gpu/vk_resources.cpp
        external/SPIRV-Reflect/spirv_reflect.c   # a shader's interface, read when it is loaded (V2.5)
    )
    target_include_directories(projv_gpu_vulkan PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${PROJV_VULKAN_INCLUDES})
    target_compile_definitions(projv_gpu_vulkan PRIVATE ${PROJV_VULKAN_DEFS} ${PROJV_LOG_DEFS}
        $<$<BOOL:${PROJV_VK_VALIDATION_DEFAULT}>:PROJV_VK_VALIDATION_DEFAULT>)
    target_compile_features(projv_gpu_vulkan PRIVATE cxx_std_20)
    target_compile_options(projv_gpu_vulkan PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra;-Wno-missing-field-initializers>
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        ${PROJV_OPTIMISED_BUILD_FLAGS}
    )
    # VMA is not our code: its warnings are not ours to fix.
    set_source_files_properties(src/graphics/gpu/vk_memory.cpp external/SPIRV-Reflect/spirv_reflect.c PROPERTIES
        COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>")

    # projv_glslc (docs/plans/vulkan-backend.md, V2.1): the shaders, still in bgfx's dialect, ported in
    # memory and compiled to SPIR-V with glslang's GLSL front end. glslang and spirv-opt are bgfx.cmake's
    # until V7 (V2.2). projv_compile_shaders() and the engine's embedded shaders use it when it exists.
    if(TARGET glslang AND TARGET spirv-opt)
        add_executable(projv_glslc tools/glslc/projv_glslc.cpp external/SPIRV-Reflect/spirv_reflect.c)
        target_include_directories(projv_glslc PRIVATE external/SPIRV-Reflect)
        target_compile_features(projv_glslc PRIVATE cxx_std_20)
        target_link_libraries(projv_glslc PRIVATE glslang spirv-opt)
        set_target_properties(projv_glslc PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    else()
        message(FATAL_ERROR "The Vulkan backend compiles its shaders with glslang from bgfx.cmake's build "
                            "(external/bgfx.cmake), which this configuration does not have")
    endif()
    target_link_libraries(projv_gpu_vulkan PRIVATE ${PROJV_GLFW_TARGET} ${PROJV_GLM_TARGET} ${PROJV_SPDLOG_TARGET})
    target_sources(projectV PRIVATE $<TARGET_OBJECTS:projv_gpu_vulkan>)
    target_compile_definitions(projectV PRIVATE PROJV_GPU_VULKAN)
    target_link_libraries(projectV PRIVATE ${CMAKE_DL_LIBS})
endif()
target_link_libraries(projectV PUBLIC
    ${PROJV_GLM_TARGET}
    ${PROJV_SPDLOG_TARGET}
    nlohmann_json::nlohmann_json
    EnTT::EnTT
    ${PROJV_GLFW_TARGET}
)

# The physics sources are the only code that includes Jolt (the `layering` test enforces it), and
# they are compiled apart from the rest of the engine: Jolt's usage requirements carry its SIMD
# flags (-mavx2 and friends) and its configuration defines, which must reach every file that
# includes a Jolt header and no other. -ffp-contract=off keeps the compiler from fusing our own
# multiply-adds in code that feeds the simulation, the same rule Jolt's deterministic build follows.
add_library(projv_physics OBJECT
    src/runtime/physics/job_pool.cpp
    src/runtime/physics/mass_cached_shape.cpp
    src/runtime/physics/physics_world.cpp
    src/runtime/physics/voxel_grid_shape.cpp
    src/runtime/physics/voxel_shape.cpp
)
target_include_directories(projv_physics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(projv_physics PRIVATE cxx_std_20)
target_compile_definitions(projv_physics PRIVATE ${PROJV_LOG_DEFS})
if(PROJV_JOLT_APPLIED_IMPULSES)
    target_compile_definitions(projv_physics PRIVATE PROJV_JOLT_APPLIED_IMPULSES)
endif()
target_compile_options(projv_physics PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra;-ffp-contract=off>
    $<$<CXX_COMPILER_ID:MSVC>:/W4;/fp:precise>
    ${PROJV_OPTIMISED_BUILD_FLAGS}
)
target_link_libraries(projv_physics PRIVATE
    Jolt::Jolt bgfx::bgfx bgfx::bx ${PROJV_GLM_TARGET} ${PROJV_SPDLOG_TARGET} nlohmann_json::nlohmann_json EnTT::EnTT)
target_sources(projectV PRIVATE $<TARGET_OBJECTS:projv_physics>)
# The runtime code that decides what the simulation is given (a strike's shards, the island pass, commands) follows
# the same rule: no fused multiply-add, so a compiler that fuses by default (GCC and Clang on ARM, or with -mfma)
# makes the same numbers as one that does not. MSVC does not contract under /fp:precise.
set_source_files_properties(src/runtime/physics.cpp src/runtime/fracture.cpp PROPERTIES
    COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-ffp-contract=off>")
# Link only: Jolt's compile flags and defines stay on projv_physics.
projv_link_only(projectV Jolt::Jolt)

# OpenXR (xr/, PROJV_XR): VR through a headset runtime, on the Vulkan backend. Compiled apart, as the
# UI is, so OpenXR's and Vulkan's headers reach src/xr/ and no other file. The Khronos SDK (headers
# and loader) is fetched, pinned, when no installed OpenXR package is found; Vulkan's headers and
# loader are the system's (bgfx loads the same libvulkan at run time). Installed, a fetched loader installs
# itself (OpenXRConfig.cmake, as the vendored dependencies do), and ProjectVConfig finds both again.
if(PROJV_XR)
    find_package(Vulkan REQUIRED)
    find_package(OpenXR CONFIG QUIET)
    if(NOT TARGET OpenXR::openxr_loader)
        include(FetchContent)
        set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(openxr
            GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
            GIT_TAG        release-1.1.54
            GIT_SHALLOW    TRUE)
        FetchContent_MakeAvailable(openxr)
        if(NOT TARGET OpenXR::openxr_loader)
            add_library(OpenXR::openxr_loader ALIAS openxr_loader)
        endif()
    endif()
    add_library(projv_xr OBJECT src/xr/xr.cpp)
    target_include_directories(projv_xr PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_features(projv_xr PRIVATE cxx_std_20)
    target_compile_definitions(projv_xr PRIVATE ${PROJV_LOG_DEFS})
    if(WIN32)
        target_compile_definitions(projv_xr PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)   # as projectV's own sources
    endif()
    if(PROJV_USE_X11)
        target_compile_definitions(projv_xr PRIVATE PROJV_USE_X11)
    endif()
    target_compile_options(projv_xr PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra;-Wno-missing-field-initializers>
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        ${PROJV_OPTIMISED_BUILD_FLAGS}
    )
    target_link_libraries(projv_xr PRIVATE OpenXR::openxr_loader Vulkan::Vulkan bgfx::bgfx bgfx::bx
        ${PROJV_GLM_TARGET} ${PROJV_SPDLOG_TARGET} nlohmann_json::nlohmann_json EnTT::EnTT ${PROJV_GLFW_TARGET})
    target_sources(projectV PRIVATE $<TARGET_OBJECTS:projv_xr>)
    target_link_libraries(projectV PRIVATE $<LINK_ONLY:OpenXR::openxr_loader> $<LINK_ONLY:Vulkan::Vulkan>)
    target_compile_definitions(projectV PUBLIC PROJV_XR)
endif()

# The UI (docs/plans/ui.md): the host now; the dev layer (Dear ImGui) and the user layer (RmlUi) join it,
# each the only code that includes its library (the `layering` test enforces it). Compiled apart so
# those libraries' include paths reach these files and no other.
option(PROJV_DEV_UI_DEFAULT "The dev layer is on unless a program says otherwise (off: only --dev-ui turns it on)" ON)
if(PROJV_BUILD_UI)
    # Dear ImGui (docking branch, external/imgui), compiled once, here: the dev layer draws with it, and
    # a program's panels -- or its whole interface, as the scene editor's -- use the same copy.
    set(PROJV_IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/imgui")
    add_library(projv_ui OBJECT
        src/ui/host.cpp
        src/ui/dev/dev_layer.cpp
        src/ui/dev/panels.cpp
        "${PROJV_IMGUI_DIR}/imgui.cpp"
        "${PROJV_IMGUI_DIR}/imgui_draw.cpp"
        "${PROJV_IMGUI_DIR}/imgui_tables.cpp"
        "${PROJV_IMGUI_DIR}/imgui_widgets.cpp"
    )
    # Third-party: not our warnings to fix.
    set_source_files_properties(
        "${PROJV_IMGUI_DIR}/imgui.cpp" "${PROJV_IMGUI_DIR}/imgui_draw.cpp"
        "${PROJV_IMGUI_DIR}/imgui_tables.cpp" "${PROJV_IMGUI_DIR}/imgui_widgets.cpp"
        PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>")
    target_include_directories(projv_ui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include "${PROJV_IMGUI_DIR}")
    if(PROJV_DEV_UI_DEFAULT)
        target_compile_definitions(projv_ui PRIVATE PROJV_DEV_UI_DEFAULT)
    endif()
    target_compile_features(projv_ui PRIVATE cxx_std_20)
    target_compile_definitions(projv_ui PRIVATE ${PROJV_LOG_DEFS})
    target_compile_options(projv_ui PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra>
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        ${PROJV_OPTIMISED_BUILD_FLAGS}
    )
    target_link_libraries(projv_ui PRIVATE
        ${PROJV_GLFW_TARGET} ${PROJV_GLM_TARGET} ${PROJV_SPDLOG_TARGET} nlohmann_json::nlohmann_json EnTT::EnTT)
    if(PROJV_RENDER_BACKEND STREQUAL "bgfx")
        target_sources(projv_ui PRIVATE src/ui/dev/imgui_bgfx.cpp)
        target_link_libraries(projv_ui PRIVATE bgfx::bgfx bgfx::bx)
    else()
        # ImGui's own Vulkan backend, through volk (V1.7).
        target_sources(projv_ui PRIVATE src/ui/dev/imgui_vulkan.cpp "${PROJV_IMGUI_DIR}/backends/imgui_impl_vulkan.cpp")
        set_source_files_properties("${PROJV_IMGUI_DIR}/backends/imgui_impl_vulkan.cpp" PROPERTIES
            COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>")
        target_include_directories(projv_ui PRIVATE ${PROJV_VULKAN_INCLUDES})
        target_compile_definitions(projv_ui PRIVATE ${PROJV_VULKAN_DEFS} IMGUI_IMPL_VULKAN_USE_VOLK)
    endif()
    target_sources(projectV PRIVATE $<TARGET_OBJECTS:projv_ui>)
    target_compile_definitions(projectV PUBLIC PROJV_UI)

    # The user layer (D5): RmlUi, compiled apart so its include paths reach src/ui/user/ and nothing else.
    # Images for documents decode through bimg.
    if(TARGET bgfx::bimg_decode)
        set(PROJV_BIMG_DECODE_TARGET bgfx::bimg_decode)
    else()
        set(PROJV_BIMG_DECODE_TARGET bimg_decode)
    endif()
    add_library(projv_ui_user OBJECT
        src/ui/user/user_layer.cpp
    )
    # The user layer draws through bgfx until the Vulkan backend's V6; on Vulkan its documents run and
    # nothing is drawn (the headless recording interface, V1.8).
    if(PROJV_RENDER_BACKEND STREQUAL "bgfx")
        target_sources(projv_ui_user PRIVATE src/ui/user/render_bgfx.cpp)
        target_compile_definitions(projv_ui_user PRIVATE PROJV_GPU_BGFX)
    endif()
    target_include_directories(projv_ui_user PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_features(projv_ui_user PRIVATE cxx_std_20)
    target_compile_definitions(projv_ui_user PRIVATE ${PROJV_LOG_DEFS})
    target_compile_options(projv_ui_user PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra>
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        ${PROJV_OPTIMISED_BUILD_FLAGS}
    )
    target_link_libraries(projv_ui_user PRIVATE
        ${PROJV_RMLUI_TARGET} ${PROJV_BIMG_DECODE_TARGET} bgfx::bgfx bgfx::bimg bgfx::bx ${PROJV_GLFW_TARGET}
        ${PROJV_GLM_TARGET} ${PROJV_SPDLOG_TARGET} nlohmann_json::nlohmann_json EnTT::EnTT)
    target_sources(projectV PRIVATE $<TARGET_OBJECTS:projv_ui_user>)
    projv_link_only(projectV ${PROJV_RMLUI_TARGET})
    projv_link_only(projectV ${PROJV_BIMG_DECODE_TARGET})
    # ui/dev.h includes imgui.h: a panel is ImGui code.
    target_include_directories(projectV PUBLIC
        $<BUILD_INTERFACE:${PROJV_IMGUI_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/projv/third_party/imgui>)
endif()

# ENet, likewise reached from one file only.
target_sources(projectV PRIVATE src/net/transport_enet.cpp)
projv_link_only(projectV ${PROJV_ENET_TARGET})
set_source_files_properties(src/net/transport_enet.cpp PROPERTIES
    INCLUDE_DIRECTORIES "$<TARGET_PROPERTY:${PROJV_ENET_TARGET},INTERFACE_INCLUDE_DIRECTORIES>")

if(APPLE)
    target_link_libraries(projectV PUBLIC
        "-framework Cocoa" "-framework Metal" "-framework IOKit" "-framework QuartzCore")
endif()

include(ProjectVRuntimeDlls)
include(ProjectVShaders)
include(ProjectVEngineShaders)
projv_embed_engine_shaders(TARGET projectV SHADER_DIRS shaders/engine shaders/engine/imgui shaders/engine/rmlui INCLUDE_DIR shaders/include)

if(PROJV_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

# Unit tests: CPU only, no display, run with ctest. On in the dev preset.
option(PROJV_BUILD_TESTS "Build the unit tests (CPU only, run with ctest)" OFF)
if(PROJV_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests/unit)
endif()

# Manual tests need a display and a GPU, so they are opt-in even in a developer build.
option(PROJV_BUILD_MANUAL_TESTS "Build the manual (windowed) test harnesses" OFF)
if(PROJV_BUILD_MANUAL_TESTS)
    add_subdirectory(tests/manual)
endif()

# Tools for checking renderer changes (docs/plans/shader-library.md): projv_imgdiff compares captures.
# It reads images with the stb_image that bgfx's bimg vendors, so it needs the submodule build.
set(PROJV_STB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/bgfx.cmake/bimg/3rdparty/stb")
if((PROJV_BUILD_TESTS OR PROJV_BUILD_EXAMPLES) AND EXISTS "${PROJV_STB_DIR}/stb_image.h")
    add_executable(projv_imgdiff tools/imgdiff/main.cpp)
    target_include_directories(projv_imgdiff PRIVATE "${PROJV_STB_DIR}")
    target_compile_features(projv_imgdiff PRIVATE cxx_std_20)
endif()

# The GPU check (tests/gpu): renderers drawn headless and compared with references. Needs the examples, whose
# renderer folders it draws, and the stb_image the comparison reads with.
if(PROJV_BUILD_TESTS AND PROJV_BUILD_EXAMPLES AND EXISTS "${PROJV_STB_DIR}/stb_image.h")
    add_subdirectory(tests/gpu)
endif()

# projv_voxel_report: what a scene's voxels cost in the data textures (docs/plans/scene-optimization.md).
if(PROJV_BUILD_TESTS OR PROJV_BUILD_EXAMPLES)
    add_executable(projv_voxel_report tools/voxel_report/main.cpp)
    target_link_libraries(projv_voxel_report PRIVATE projectV)
    target_compile_features(projv_voxel_report PRIVATE cxx_std_20)
    projv_copy_runtime_dlls(projv_voxel_report)
endif()

# Documentation: the `docs` target (web site + API reference) and the `docs` link-check test.
include(ProjectVDocs)

# =====================================================================================
# Install / export
# =====================================================================================

# An install whose dependencies came from external/ is self-contained: each vendored project
# installs its own config package into the same prefix, and ProjectVConfig finds them there.
# That works, but it means the prefix carries ProjectV's copies of bgfx, glm, spdlog and
# nlohmann_json -- so install it somewhere of its own rather than over a prefix that already
# has those from another source. A vcpkg build has no such problem: every dependency comes
# from find_package and nothing extra is installed.
if(PROJV_INSTALL AND PROJV_VENDORED_DEPS)
    message(STATUS
        "ProjectV: installing will also install the vendored dependencies (they are built from "
        "external/ rather than found as packages). Use a dedicated install prefix, or configure "
        "with the vcpkg preset for an install that carries only ProjectV.")
endif()

if(PROJV_INSTALL)
    install(TARGETS projectV
        EXPORT ProjectVTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )

    install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/projv
        FILES_MATCHING PATTERN "*.h"
    )
    # The shader library (shaders/include/): every renderer includes it, so it ships, and
    # projv_compile_shaders finds it at <prefix>/include/projv/shaders.
    install(DIRECTORY shaders/include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/projv/shaders
        FILES_MATCHING PATTERN "*.sc"
    )

    # ImGui's headers, for ui/dev.h and a program's own ImGui code.
    if(PROJV_BUILD_UI)
        install(DIRECTORY external/imgui/
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/projv/third_party/imgui
            FILES_MATCHING PATTERN "*.h" PATTERN "backends" EXCLUDE PATTERN "examples" EXCLUDE
            PATTERN "misc" EXCLUDE PATTERN "docs" EXCLUDE PATTERN ".git*" EXCLUDE)
    endif()

    # A vendored EnTT has no install of its own, so it gets one here: its headers, and a config
    # package that recreates the EnTT::EnTT target the export set names.
    if(PROJV_VENDORED_ENTT)
        install(DIRECTORY external/entt/src/entt
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/projv/third_party)
        configure_file(cmake/EnTTConfig.vendored.cmake.in
            "${CMAKE_CURRENT_BINARY_DIR}/EnTTConfig.cmake" @ONLY)
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/EnTTConfig.cmake"
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/EnTT)
    endif()

    # Vendored libraries linked privately, whose own install rules do not run (their subdirectories are
    # EXCLUDE_FROM_ALL; RmlUi's skip their export when not the top project): a static ProjectV still needs
    # them at link time, so they install into ProjectV's export, as ProjectV::enet, ProjectV::rmlui_core
    # and ProjectV::freetype. Found as packages instead, ProjectVConfig finds them again.
    set(projv_private_vendored)
    if(PROJV_VENDORED_ENET)
        list(APPEND projv_private_vendored enet)
    endif()
    if(PROJV_BUILD_UI AND PROJV_VENDORED_RMLUI)
        list(APPEND projv_private_vendored rmlui_core)
        if(PROJV_VENDORED_FREETYPE)
            list(APPEND projv_private_vendored freetype)
        endif()
    endif()
    if(projv_private_vendored)
        install(TARGETS ${projv_private_vendored}
            EXPORT ProjectVTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()

    install(EXPORT ProjectVTargets
        FILE ProjectVTargets.cmake
        NAMESPACE ProjectV::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ProjectV
    )

    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ProjectVConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/ProjectVConfig.cmake"
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ProjectV
    )
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/ProjectVConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
    )
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/ProjectVConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/ProjectVConfigVersion.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ProjectVShaders.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ProjectV
    )
endif()
