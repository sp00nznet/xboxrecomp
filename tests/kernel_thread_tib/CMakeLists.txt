cmake_minimum_required(VERSION 3.20)
project(kernel_thread_tib_test C)
set(CMAKE_C_STANDARD 11)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(kernel_thread_tib_test test_main.c)
target_include_directories(kernel_thread_tib_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_thread_tib_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_thread_tib_test COMMAND kernel_thread_tib_test
         ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
