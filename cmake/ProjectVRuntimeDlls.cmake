# projv_copy_runtime_dlls(<target>) -- on Windows, copy the DLLs a program links (GLFW from vcpkg, today) beside it
# after each link, so it starts from its own folder without the package manager's bin/ on PATH. Without it every
# example, and projv_unit_tests under ctest, exits with 0xc0000135 (STATUS_DLL_NOT_FOUND).
#
# $<TARGET_RUNTIME_DLLS> needs CMake 3.21 (the project's minimum is 3.20); elsewhere, and off Windows, this is a
# no-op. A program that links no shared library has an empty list, which `copy_if_different` would refuse (it
# needs a source), so then the command is `cmake -E true`.
function(projv_copy_runtime_dlls target)
    if(NOT WIN32 OR CMAKE_VERSION VERSION_LESS 3.21)
        return()
    endif()
    set(dlls "$<TARGET_RUNTIME_DLLS:${target}>")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "$<IF:$<BOOL:${dlls}>,${CMAKE_COMMAND};-E;copy_if_different;${dlls};$<TARGET_FILE_DIR:${target}>,${CMAKE_COMMAND};-E;true>"
        COMMAND_EXPAND_LISTS
        VERBATIM
    )
endfunction()
