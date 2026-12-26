cmake_minimum_required(VERSION 3.20)
project(launch_env_test C)
# The launcher-file shim the iOS entry applies before recomp_env_init
# (src/platform/launch_env.c): the KEY=value parser, set-if-unset precedence
# and the log rotation. Plain POSIX, so a Mac or Linux host runs it.
if(WIN32)
    message(FATAL_ERROR "launch_env is the POSIX hosts' launcher shim")
endif()
set(CMAKE_C_STANDARD 11)
add_executable(launch_env_test test_main.c ../../src/platform/launch_env.c)
target_include_directories(launch_env_test PRIVATE ../../src/platform)
enable_testing()
add_test(NAME launch_env_test COMMAND launch_env_test)
