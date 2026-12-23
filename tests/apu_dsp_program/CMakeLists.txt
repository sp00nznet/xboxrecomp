cmake_minimum_required(VERSION 3.20)
project(apu_dsp_program_test C)
# A DSP released from reset finds its program in its program memory, where the
# title reads it back. Uses the real guest window on the synthetic XBE.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_dsp_program_test test_main.c)
target_include_directories(apu_dsp_program_test PRIVATE ../../src ../../src/apu ../../src/kernel)
target_link_libraries(apu_dsp_program_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME apu_dsp_program
         COMMAND apu_dsp_program_test ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
