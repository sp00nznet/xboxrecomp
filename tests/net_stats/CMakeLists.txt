cmake_minimum_required(VERSION 3.20)
project(net_stats_test C)
# The netplay connection line (src/net/net_stats.c, openspec coop-net-stats
# in the BLiNX 2 repo): its text and quality level from made-up session
# snapshots, and the meter's stall share and ended timeout. Pure: no
# sockets are opened, the session sources link only for the delay rule.
set(CMAKE_C_STANDARD 11)
if(WIN32)
    message(FATAL_ERROR "net_stats_test runs on POSIX hosts")
endif()
find_package(Threads REQUIRED)
add_executable(net_stats_test test_main.c
    ../../src/net/net_stats.c ../../src/net/net_proto.c ../../src/net/net_sock.c
    ../../src/net/net_session.c ../../src/net/net_pace.c)
target_include_directories(net_stats_test PRIVATE ../../src/net)
target_compile_options(net_stats_test PRIVATE -Wall -Wextra)
target_link_libraries(net_stats_test PRIVATE Threads::Threads)
enable_testing()
add_test(NAME net_stats_test COMMAND net_stats_test)
