# projv_compile_shaders() -- compile a renderer's shaders to SPIR-V with projv_glslc.
#
# Output is written *flat*, beside the sources, as <name>.spv: renderer folders name their shaders in
# resources.json ("./previewRenderer/previewShaders/albedo.spv").
#
#   projv_compile_shaders(
#       TARGET       path_tracer              # shaders build before this target
#       SHADER_DIRS  tree64Renderer/pathTracerShaders fastRenderer/pathTracerShaders ...
#       [INCLUDE_DIRS dir...]                 # extra include roots, e.g. an example's sharedShaders
#   )
#
# All of a target's shader directories go in one call. An example with seven renderer folders
# still gets one <target>_shaders custom target, rather than seven that collide on the name.
#
# Convention, matching every renderer in the tree: vs_*.sc are vertex shaders, *.frag are
# fragment shaders, *.comp compute shaders (docs/plans/compute-passes.md), and any other .sc is a
# shared include compiled by nobody. The shaders are GLSL
# 4.50 with the engine's pjv_compat.glsl (docs/reference/shader-library.md).

function(projv_compile_shaders)
    set(oneValueArgs TARGET)
    set(multiValueArgs SHADER_DIRS INCLUDE_DIRS)
    cmake_parse_arguments(ARG "" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if(NOT ARG_TARGET)
        message(FATAL_ERROR "projv_compile_shaders: TARGET is required")
    endif()
    if(NOT ARG_SHADER_DIRS)
        message(FATAL_ERROR "projv_compile_shaders: SHADER_DIRS is required")
    endif()

    _projv_find_glslc(glslc)

    # Include roots: the engine's shader library (shaders/include/) so pjv_engine.sc and the rest resolve,
    # then whatever the caller adds. The .sc files in the include directories are every shader's includes
    # too (a renderer's light rig, its shared helpers): without them as dependencies, editing one rebuilt
    # nothing and the old binaries ran on.
    set(includeFlags "")
    _projv_engine_shader_include(engineShaderInclude)
    if(engineShaderInclude)
        list(APPEND includeFlags -i "${engineShaderInclude}")
    endif()
    set(includeDirSources "")
    foreach(dir IN LISTS ARG_INCLUDE_DIRS)
        get_filename_component(dir "${dir}" ABSOLUTE)
        list(APPEND includeFlags -i "${dir}")
        file(GLOB dirSources "${dir}/*.sc")
        list(APPEND includeDirSources ${dirSources})
    endforeach()

    set(allOutputs "")
    foreach(rawShaderDir IN LISTS ARG_SHADER_DIRS)
        get_filename_component(shaderDir "${rawShaderDir}" ABSOLUTE)

        file(GLOB vertexShaders "${shaderDir}/vs_*.sc")
        file(GLOB fragmentShaders "${shaderDir}/*.frag")
        file(GLOB computeShaders "${shaderDir}/*.comp")

        if(NOT vertexShaders AND NOT fragmentShaders AND NOT computeShaders)
            message(FATAL_ERROR
                "projv_compile_shaders: no vs_*.sc, *.frag or *.comp found in ${shaderDir}")
        endif()

        # A shared .sc include cannot be compiled on its own, but every shader that includes it must
        # rebuild when it changes; so must a fragment shader that includes a sibling .frag (a variant is
        # a few #defines in front of another shader: the scene editor's albedo_lean.frag), and the
        # engine's shader library, included by nearly everything.
        file(GLOB sharedIncludes "${shaderDir}/*.sc")
        if(vertexShaders)
            list(REMOVE_ITEM sharedIncludes ${vertexShaders})
        endif()
        list(APPEND sharedIncludes ${fragmentShaders} ${computeShaders})
        list(APPEND sharedIncludes ${includeDirSources})
        if(engineShaderInclude)
            file(GLOB engineShaderSources "${engineShaderInclude}/*.sc" "${engineShaderInclude}/*.glsl")
            list(APPEND sharedIncludes ${engineShaderSources})
        endif()

        foreach(shader IN LISTS vertexShaders fragmentShaders computeShaders)
            if(shader IN_LIST vertexShaders)
                set(shaderType v)
            elseif(shader IN_LIST computeShaders)
                set(shaderType c)
            else()
                set(shaderType f)
            endif()
            get_filename_component(shaderName "${shader}" NAME_WE)
            set(output "${shaderDir}/${shaderName}.spv")
            add_custom_command(
                OUTPUT "${output}"
                COMMAND ${glslc} -f "${shader}" -o "${output}" --type ${shaderType} ${includeFlags}
                DEPENDS "${shader}" ${sharedIncludes} ${glslc}
                COMMENT "projv_glslc ${shaderName}"
                VERBATIM
            )
            list(APPEND allOutputs "${output}")
        endforeach()
    endforeach()

    add_custom_target(${ARG_TARGET}_shaders DEPENDS ${allOutputs})
    add_dependencies(${ARG_TARGET} ${ARG_TARGET}_shaders)

    # Published so the example helper can make the executable's link depend on the compiled shaders.
    # Without that, a shader-only edit rebuilds the .spv but never re-runs the POST_BUILD staging
    # step, and the example keeps loading the previously staged copy.
    set_property(TARGET ${ARG_TARGET}_shaders PROPERTY PROJV_SHADER_OUTPUTS "${allOutputs}")
endfunction()

# --- helpers -------------------------------------------------------------------------

# projv_glslc arrives as a target: the build's own (tools/glslc), or ProjectV::projv_glslc from an install.
function(_projv_find_glslc outVar)
    if(TARGET projv_glslc)
        set(${outVar} projv_glslc PARENT_SCOPE)
    elseif(TARGET ProjectV::projv_glslc)
        set(${outVar} ProjectV::projv_glslc PARENT_SCOPE)
    else()
        message(FATAL_ERROR "projv_compile_shaders: no projv_glslc (find_package(ProjectV) imports it)")
    endif()
endfunction()

# The engine's shader library (shaders/include/: pjv_engine.sc, pjv_color.sc, pjv_scene.sc, ...).
# Found beside the C++ headers the target exports, so ask the target rather than guessing: those are
# include/ in a build tree, whose sibling shaders/include/ is the library, and <prefix>/include/projv
# in an install tree, which carries it as shaders/.
function(_projv_engine_shader_include outVar)
    set(${outVar} "" PARENT_SCOPE)

    set(candidates "")
    if(TARGET ProjectV::projectV)
        get_target_property(interfaceDirs ProjectV::projectV INTERFACE_INCLUDE_DIRECTORIES)
        if(interfaceDirs)
            foreach(dir IN LISTS interfaceDirs)
                # Strip the $<BUILD_INTERFACE:...> / $<INSTALL_INTERFACE:...> wrappers a build-tree
                # target carries; an imported target's are already resolved to plain paths.
                string(REGEX REPLACE "^\\$<[A-Z_]+:(.+)>$" "\\1" dir "${dir}")
                list(APPEND candidates "${dir}/../shaders/include" "${dir}/shaders")
            endforeach()
        endif()
    endif()
    # Fallbacks for a caller that has not imported the target yet.
    list(APPEND candidates
        "${CMAKE_CURRENT_LIST_DIR}/../shaders/include"
        "${CMAKE_CURRENT_LIST_DIR}/../../../include/projv/shaders"
    )

    foreach(candidate IN LISTS candidates)
        if(EXISTS "${candidate}/pjv_engine.sc")
            get_filename_component(resolved "${candidate}" ABSOLUTE)
            set(${outVar} "${resolved}" PARENT_SCOPE)
            return()
        endif()
    endforeach()

    message(WARNING
        "projv_compile_shaders: could not locate the engine's shader library "
        "(pjv_engine.sc). Any shader that includes it will fail to compile.")
endfunction()
