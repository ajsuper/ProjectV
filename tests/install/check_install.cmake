# The `install_consumer` test: install the build tree to a fresh prefix, then configure, build and run
# tests/install/consumer against it. Catches an install that names what it does not carry
# (known-latent-issues #40: ENet and RmlUi in the export, in no package).
#
#   cmake -DBUILD_DIR=... -DSOURCE=.../tests/install/consumer -DWORK=... [-DCONFIG=...] [-DPREFIX_PATH=...] -P check_install.cmake
#
# PREFIX_PATH: where the build tree found what it does not vendor and the install does not carry (GLFW, from vcpkg on
# Windows), its CMAKE_PREFIX_PATH with | for ; -- a user's project has to find that too.
foreach(var BUILD_DIR SOURCE WORK)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "check_install: ${var} is not set")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
set(prefix "${WORK}/prefix")
set(build "${WORK}/build")

function(step what)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "check_install: ${what} failed (${rc})\n${out}\n${err}")
    endif()
    message(STATUS "check_install: ${what}")
endfunction()

set(config_args)
if(CONFIG)
    set(config_args --config ${CONFIG})
endif()

step("install to ${prefix}" ${CMAKE_COMMAND} --install "${BUILD_DIR}" --prefix "${prefix}" ${config_args})
if(PREFIX_PATH)   # by the environment: a list does not survive being an argument
    string(REPLACE "|" ";" found_in "${PREFIX_PATH}")
    cmake_path(CONVERT "${found_in}" TO_NATIVE_PATH_LIST found_in)
    set(ENV{CMAKE_PREFIX_PATH} "${found_in}")
endif()
step("configure the consumer" ${CMAKE_COMMAND} -S "${SOURCE}" -B "${build}" "-DCMAKE_PREFIX_PATH=${prefix}"
     -DCMAKE_BUILD_TYPE=${CONFIG})
step("build the consumer" ${CMAKE_COMMAND} --build "${build}" ${config_args})

# Built and linked is the check on Windows: GLFW comes from vcpkg there as a DLL the consumer's folder does
# not hold, so it would not start. Elsewhere it runs too.
if(CMAKE_HOST_WIN32)
    return()
endif()
step("run the consumer" "${build}/consumer")
