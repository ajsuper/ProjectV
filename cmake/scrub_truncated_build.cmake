# Deletes what a killed build leaves behind that the next build would trust: zero-byte object files
# (make sees them as newer than their source and archives them empty) and zero-byte dependency files
# (CMake's dependency scan aborts on them). Each deleted .o.d takes its object along, so that object
# is rebuilt and writes the file again. docs/plans/known-latent-issues.md #12.
#
# Two ways in:
#   include(scrub_truncated_build)                           -- configure does it for its build tree
#   cmake -DBUILD_DIR=build -P cmake/scrub_truncated_build.cmake   -- by hand, without configuring
#
# Run it only while nothing is compiling in that tree: a compiler that has just opened its output
# has a zero-byte file too. Configure and the -P form are both run between builds.

function(projv_scrub_truncated_build dir)
    if(NOT IS_DIRECTORY "${dir}")
        return()
    endif()
    file(GLOB_RECURSE candidates LIST_DIRECTORIES false
        "${dir}/*.o" "${dir}/*.obj" "${dir}/*.o.d" "${dir}/*.obj.d" "${dir}/link.d")
    set(removed "")
    foreach(path IN LISTS candidates)
        file(SIZE "${path}" size)
        if(NOT size EQUAL 0)
            continue()
        endif()
        file(REMOVE "${path}")
        list(APPEND removed "${path}")
        if(path MATCHES "^(.*\\.(o|obj))\\.d$")
            file(REMOVE "${CMAKE_MATCH_1}")   # its object, so the next build writes both again
        endif()
    endforeach()
    list(LENGTH removed count)
    if(count GREATER 0)
        list(JOIN removed "\n  " listing)
        message(WARNING "Removed ${count} zero-byte build file(s) left by an interrupted build; "
                        "the next build remakes them:\n  ${listing}")
    endif()
endfunction()

if(CMAKE_SCRIPT_MODE_FILE)
    if(NOT BUILD_DIR)
        message(FATAL_ERROR "Usage: cmake -DBUILD_DIR=<build dir> -P ${CMAKE_SCRIPT_MODE_FILE}")
    endif()
    get_filename_component(dir "${BUILD_DIR}" ABSOLUTE)
    projv_scrub_truncated_build("${dir}")
endif()
