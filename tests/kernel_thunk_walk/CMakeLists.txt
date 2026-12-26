cmake_minimum_required(VERSION 3.20)
project(kernel_thunk_walk_test C)
# Cross-platform: the thunk walk over a plain buffer standing in for guest
# memory, as tests/kernel_bridge does. xbox_kernel_bridge_init() resolves its
# table once per process, so each layout is its own test run.
set(CMAKE_C_STANDARD 11)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(kernel_thunk_walk_test test_main.c)
target_include_directories(kernel_thunk_walk_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_thunk_walk_test PRIVATE xboxrecomp)
enable_testing()
foreach(_case halo code_below garbage_after_null)
    add_test(NAME kernel_thunk_walk_${_case} COMMAND kernel_thunk_walk_test ${_case})
endforeach()
