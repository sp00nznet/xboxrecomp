cmake_minimum_required(VERSION 3.20)
project(net_discover_test C)
# Netplay's LAN host discovery (src/net/net_discover.c, openspec
# net-lan-discovery in the BLiNX 2 repo): the probe and reply's encode and
# decode, what a host and a browser must drop, the join check's reasons, and
# a responder and a browser in one process over loopback (a CI runner may
# not deliver broadcasts, so the browser targets 127.0.0.1).
set(CMAKE_C_STANDARD 11)
if(WIN32)
    message(FATAL_ERROR "net_discover_test runs on POSIX hosts")
endif()
find_package(Threads REQUIRED)
add_executable(net_discover_test test_main.c ../../src/net/net_discover.c
    ../../src/net/net_sock.c)
target_include_directories(net_discover_test PRIVATE ../../src/net)
target_compile_options(net_discover_test PRIVATE -Wall -Wextra)
target_link_libraries(net_discover_test PRIVATE Threads::Threads)
enable_testing()
add_test(NAME net_discover_test COMMAND net_discover_test)
set_tests_properties(net_discover_test PROPERTIES TIMEOUT 60)
