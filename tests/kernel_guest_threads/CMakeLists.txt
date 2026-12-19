cmake_minimum_required(VERSION 3.20)
project(kernel_guest_threads_test C)
# The watchdog's guest thread dump lists live workers only, and frees a
# worker's slot when it ends.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_guest_threads_test test_main.c)
target_include_directories(kernel_guest_threads_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_guest_threads_test PRIVATE xboxrecomp)
enable_testing()

add_test(NAME kernel_guest_threads
         COMMAND kernel_guest_threads_test
                 ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
set_tests_properties(kernel_guest_threads PROPERTIES
    PASS_REGULAR_EXPRESSION "guest thread dump lists only live workers: ok"
    FAIL_REGULAR_EXPRESSION "FAIL"
    TIMEOUT 60)
