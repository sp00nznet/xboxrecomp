cmake_minimum_required(VERSION 3.20)
project(env_switch_test C)
# How the on/off RECOMP_* switches are read (src/platform/env_switch.h).
set(CMAKE_C_STANDARD 11)
add_executable(env_switch_test test_main.c)
target_include_directories(env_switch_test PRIVATE ../../src)
enable_testing()
add_test(NAME env_switch_test COMMAND env_switch_test)
