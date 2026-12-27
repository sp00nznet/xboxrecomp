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
# Four threads that spin for two seconds. Under ctest -j they would take the
# cores from the tests beside them, and some of those time something.
set_tests_properties(nv2a_gpu_rest_threads PROPERTIES RUN_SERIAL TRUE)
add_test(NAME nv2a_gpu_rest_runtime COMMAND nv2a_gpu_rest_test runtime
         ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
