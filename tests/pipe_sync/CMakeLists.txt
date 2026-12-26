cmake_minimum_required(VERSION 3.20)
project(pipe_sync_test C)
# det.pipe's hand-off between the ack thread and the pipe thread
# (nv2a_pipe_sync.c): the barrier, the drain and where a gated write lands.
# No runtime, so it builds alone, on every host; a mingw build run under
# tests/proton_run.sh covers the Win32 lock and condition variable.
# PIPE_SYNC_SANITIZE=thread (or address,undefined) for a sanitizer build.
set(CMAKE_C_STANDARD 11)
if(MSVC)
    message(FATAL_ERROR "pipe_sync_test needs gcc or clang (mingw on Windows)")
endif()
add_executable(pipe_sync_test test_main.c ../../src/kernel/nv2a_pipe_sync.c)
target_include_directories(pipe_sync_test PRIVATE ../../src/kernel)
set(PIPE_SYNC_SANITIZE "" CACHE STRING "sanitizers for the test build")
if(PIPE_SYNC_SANITIZE)
    target_compile_options(pipe_sync_test PRIVATE -fsanitize=${PIPE_SYNC_SANITIZE} -g)
    target_link_options(pipe_sync_test PRIVATE -fsanitize=${PIPE_SYNC_SANITIZE})
endif()
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(pipe_sync_test PRIVATE Threads::Threads)
endif()
enable_testing()
add_test(NAME pipe_sync_test COMMAND pipe_sync_test)
set_tests_properties(pipe_sync_test PROPERTIES TIMEOUT 120)
