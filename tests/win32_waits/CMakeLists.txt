cmake_minimum_required(VERSION 3.20)
project(win32_waits_test C)
# Waits on events and semaphores: the real ones on Windows, src/platform's
# elsewhere. Both must answer the same.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(win32_waits_test test_main.c)
target_link_libraries(win32_waits_test PRIVATE platform)
enable_testing()
add_test(NAME win32_waits_test COMMAND win32_waits_test)
