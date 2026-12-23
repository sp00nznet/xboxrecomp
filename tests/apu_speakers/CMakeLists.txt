cmake_minimum_required(VERSION 3.20)
project(apu_speakers_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_speakers_test test_main.c)
target_include_directories(apu_speakers_test PRIVATE ../../src ../../src/apu)
# The whole runtime, as apu_monitor. test_main.c compiles apu_speakers.c and
# apu_vp.c itself, to reach their statics, and defines every xa2_* function,
# so the monitor submits to the fake device there.
target_link_libraries(apu_speakers_test PRIVATE xboxrecomp)
target_compile_definitions(apu_speakers_test PRIVATE _USE_MATH_DEFINES)
enable_testing()
add_test(NAME apu_speakers COMMAND apu_speakers_test)
