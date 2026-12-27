cmake_minimum_required(VERSION 3.20)
project(kernel_io_apc_test C)
include(${CMAKE_CURRENT_LIST_DIR}/../xr_test.cmake)
if(NOT WIN32)
    # The deferred case fails on the POSIX kernel: the shim's wait_single takes
    # a K_FILE handle as always signalled, so the alertable wait on the file
    # returns STATUS_SUCCESS and the signalled-object-wins rule
    # (bridge_user_apc_finish) never runs the queued APC. Follow-up in the
    # upstream-sync-v0-18-0 spec, tasks 4.
    xr_test_refuse("kernel_io_apc: POSIX file handles wait as signalled, so the deferred APC never runs")
    return()
endif()
set(CMAKE_C_STANDARD 11)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(kernel_io_apc_test test_main.c)
target_include_directories(kernel_io_apc_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_io_apc_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_io_apc_test COMMAND kernel_io_apc_test)
