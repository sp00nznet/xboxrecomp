cmake_minimum_required(VERSION 3.20)
project(nv2a_view_test C)
# The own-view layout and remap (nv2a_view.c) are pure apart from the local
# view and the census, so the test builds the file alone, on every host.
set(CMAKE_C_STANDARD 11)
add_executable(nv2a_view_test test_main.c ../../src/kernel/nv2a_view.c)
target_include_directories(nv2a_view_test PRIVATE ../../src/kernel)
if(NOT WIN32)
    target_link_libraries(nv2a_view_test PRIVATE m)
endif()
enable_testing()
add_test(NAME nv2a_view_test COMMAND nv2a_view_test)
