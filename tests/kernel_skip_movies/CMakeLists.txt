cmake_minimum_required(VERSION 3.20)
project(kernel_skip_movies_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_skip_movies_test test_main.c)
target_include_directories(kernel_skip_movies_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_skip_movies_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_skip_movies_test COMMAND kernel_skip_movies_test)

# RECOMP_SKIP_MOVIES=hold: the switch is read once per process, so its own
# executable.
add_executable(kernel_skip_movies_hold_test test_hold.c)
target_include_directories(kernel_skip_movies_hold_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_skip_movies_hold_test PRIVATE xboxrecomp)
add_test(NAME kernel_skip_movies_hold_test COMMAND kernel_skip_movies_hold_test)
