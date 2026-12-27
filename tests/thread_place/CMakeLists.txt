cmake_minimum_required(VERSION 3.20)
project(thread_place_test C)
# Header-only: thread_place_pick from src/platform/thread_place.h, the cores
# a RECOMP_DEBUG=thread_place spec gives each role. No runtime build needed.
set(CMAKE_C_STANDARD 11)
add_executable(thread_place_test test_main.c)
target_include_directories(thread_place_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
enable_testing()
add_test(NAME thread_place_test COMMAND thread_place_test)
