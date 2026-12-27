cmake_minimum_required(VERSION 3.20)
project(recomp_exit_begin_test C)
# The exit hooks' begin stage (src/platform/recomp_exit_hook.c): a window's
# close runs the begin hooks once, before the presenter stops, and the
# ordinary run still calls them first when no window did.
set(CMAKE_C_STANDARD 11)
set(P ../../src/platform)
add_executable(recomp_exit_begin_test test_main.c ${P}/recomp_exit_hook.c)
target_include_directories(recomp_exit_begin_test PRIVATE ${P})
find_package(Threads REQUIRED)
target_link_libraries(recomp_exit_begin_test PRIVATE Threads::Threads)
enable_testing()
add_test(NAME recomp_exit_begin_test COMMAND recomp_exit_begin_test)
