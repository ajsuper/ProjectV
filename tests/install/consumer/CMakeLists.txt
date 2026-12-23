# A program outside the tree, built against an installed ProjectV the way a user's would be:
# find_package and one target, nothing else on its include or link path (known-latent-issues #40).
cmake_minimum_required(VERSION 3.20)
project(projv_install_consumer CXX)

find_package(ProjectV CONFIG REQUIRED)

add_executable(consumer main.cpp)
target_compile_features(consumer PRIVATE cxx_std_20)
target_link_libraries(consumer PRIVATE ProjectV::projectV)
projv_stage_steam_audio(consumer)   # sound through an HRTF: Steam Audio's library, beside the program
