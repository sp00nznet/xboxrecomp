cmake_minimum_required(VERSION 3.20)
project(nv2a_gpu_rest_test C)
# Cross-platform: the doorbell is a vectored exception handler on Windows and
# a signal handler everywhere else. No title and no game files.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(nv2a_gpu_rest_test test_main.c)
target_include_directories(nv2a_gpu_rest_test PRIVATE ../../src/kernel ../../src)
target_link_libraries(nv2a_gpu_rest_test PRIVATE xboxrecomp)
enable_testing()

add_test(NAME nv2a_gpu_rest_steps COMMAND nv2a_gpu_rest_test steps)
add_test(NAME nv2a_gpu_rest_threads COMMAND nv2a_gpu_rest_test threads)
add_test(NAME nv2a_gpu_rest_runtime COMMAND nv2a_gpu_rest_test runtime
         ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
