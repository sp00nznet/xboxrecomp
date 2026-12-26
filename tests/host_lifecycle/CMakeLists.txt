cmake_minimum_required(VERSION 3.20)
project(host_lifecycle_test C)
# The gate and hooks an iOS app runs on its way to the background and back
# (src/platform/host_lifecycle.c): hook order, the deadline, a submitting
# thread held until the return, one hook run per round. Plain pthreads, so a
# Mac or Linux host runs it; the iOS callers are the SDL and Metal files.
set(CMAKE_C_STANDARD 11)
include(${CMAKE_CURRENT_LIST_DIR}/../xr_test.cmake)
if(WIN32)
    xr_test_refuse("host_lifecycle is the POSIX hosts' (iOS) lifecycle gate")
    return()
endif()
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(host_lifecycle_test test_main.c)
target_include_directories(host_lifecycle_test PRIVATE ../../src/platform ../../src)
target_link_libraries(host_lifecycle_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME host_lifecycle_test COMMAND host_lifecycle_test)
