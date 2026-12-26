cmake_minimum_required(VERSION 3.20)
project(net_session_test C)
# Two netplay peers in one process over loopback (src/net, openspec
# coop-p1-lockstep in the BLiNX 2 repo): the wire format, the settings
# compare, a handshake with a save pack, a refusal, 3000 polls in step with
# matching hash windows, a forced desync and a guessed result, a pulled
# cable, BYE and pause. The net library needs only libc and sockets, so it
# builds here on its own, without the runtime.
set(CMAKE_C_STANDARD 11)
if(WIN32)
    message(FATAL_ERROR "net_session_test runs on POSIX hosts (pthreads in the harness)")
endif()
find_package(Threads REQUIRED)
add_executable(net_session_test test_main.c
    ../../src/net/net_proto.c ../../src/net/net_sock.c ../../src/net/net_session.c
    ../../src/net/net_pace.c)
target_include_directories(net_session_test PRIVATE ../../src/net)
target_compile_options(net_session_test PRIVATE -Wall -Wextra)
target_link_libraries(net_session_test PRIVATE Threads::Threads)
enable_testing()
add_test(NAME net_session_test COMMAND net_session_test)
set_tests_properties(net_session_test PROPERTIES TIMEOUT 120)
