cmake_minimum_required(VERSION 3.20)
project(apu_pace_test C)
# The host audio output in a netplay session (openspec coop-pacing D7, in
# the BLiNX 2 repo): the rate control holds the queue near its target while
# the producer runs off the device's rate, and the starvation tail and
# fade-in leave no step larger than the signal's own, a session ending on
# another thread puts the ratio back to 1, and the queue ceiling cuts a
# catch-up with a fade. Pure: no device.
set(CMAKE_C_STANDARD 11)
add_executable(apu_pace_test test_main.c ../../src/apu/apu_drc.c ../../src/apu/apu_guard.c)
target_include_directories(apu_pace_test PRIVATE ../../src/apu)
if(NOT MSVC)
    target_compile_options(apu_pace_test PRIVATE -Wall -Wextra)
    target_link_libraries(apu_pace_test PRIVATE m)
endif()
enable_testing()
add_test(NAME apu_pace_test COMMAND apu_pace_test)
