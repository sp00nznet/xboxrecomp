cmake_minimum_required(VERSION 3.20)
project(gles_warm_test C)
# The GLES shader warm-up's GL-free half (src/d3d/gles_warm.c): the compile
# thread's queue (order, hand-over, a wait for the program being made, a
# queued one left to the caller, failures, pause and stop) through fake
# build callbacks, and the warm list file (read, append, dedupe, damaged
# lines, another version's file). Plain pthreads and stdio: every POSIX
# host runs it; the GL half runs in the gles smoke and on devices.
set(CMAKE_C_STANDARD 11)
include(${CMAKE_CURRENT_LIST_DIR}/../xr_test.cmake)
if(WIN32)
    xr_test_refuse("gles_warm is the GLES backend's (POSIX hosts only)")
    return()
endif()
find_package(Threads REQUIRED)
add_executable(gles_warm_test test_main.c ${CMAKE_CURRENT_LIST_DIR}/../../src/d3d/gles_warm.c)
target_include_directories(gles_warm_test PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/d3d)
target_link_libraries(gles_warm_test PRIVATE Threads::Threads)
# The worker's time limit, short here so the stuck-worker cases run fast.
target_compile_definitions(gles_warm_test PRIVATE GLES_WARM_WAIT_MS=200)
if(GLES_WARM_TSAN)
    target_compile_options(gles_warm_test PRIVATE -fsanitize=thread -g)
    target_link_options(gles_warm_test PRIVATE -fsanitize=thread)
endif()
enable_testing()
add_test(NAME gles_warm_test COMMAND gles_warm_test)
