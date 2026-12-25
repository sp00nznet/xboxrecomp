cmake_minimum_required(VERSION 3.20)
project(apu_stretch_test C)
# The host audio's time stretch in a netplay session (openspec coop-audio,
# in the BLiNX 2 repo): tempo 1 is the input, a stretched tone keeps its
# pitch with no step above its own, and the tempo control keeps a det
# producer's device fed at full speed, at 70%, through heavy frames and a
# speed change. Pure: no device.
set(CMAKE_C_STANDARD 11)
add_executable(apu_stretch_test test_main.c ../../src/apu/apu_stretch.c ../../src/apu/apu_drc.c)
target_include_directories(apu_stretch_test PRIVATE ../../src/apu)
if(NOT MSVC)
    target_compile_options(apu_stretch_test PRIVATE -Wall -Wextra)
    target_link_libraries(apu_stretch_test PRIVATE m)
endif()
enable_testing()
add_test(NAME apu_stretch_test COMMAND apu_stretch_test)
