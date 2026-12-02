cmake_minimum_required(VERSION 3.20)
project(kernel_tick_count_test C)
# KeTickCount's clock (xbox_TickCountMs): 1 ms resolution and monotonic, on
# both hosts.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_tick_count_test test_main.c)
target_include_directories(kernel_tick_count_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_tick_count_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_tick_count_test COMMAND kernel_tick_count_test)
