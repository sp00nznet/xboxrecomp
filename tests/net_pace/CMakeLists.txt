cmake_minimum_required(VERSION 3.20)
project(net_pace_test C)
# A netplay session's pacing math (src/net/net_pace.c, openspec coop-pacing
# in the BLiNX 2 repo): the slack's trimmed mean and spread, the time
# sync's rate, the adaptive delay's target and hysteresis, the summary's
# percentiles; and a two-peer simulation in which the rate closes a phase
# gap. Pure: no sockets, no clock.
set(CMAKE_C_STANDARD 11)
add_executable(net_pace_test test_main.c ../../src/net/net_pace.c)
target_include_directories(net_pace_test PRIVATE ../../src/net)
if(NOT MSVC)
    target_compile_options(net_pace_test PRIVATE -Wall -Wextra)
    target_link_libraries(net_pace_test PRIVATE m)
endif()
enable_testing()
add_test(NAME net_pace_test COMMAND net_pace_test)
