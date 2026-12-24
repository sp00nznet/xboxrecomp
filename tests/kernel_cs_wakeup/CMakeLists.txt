cmake_minimum_required(VERSION 3.20)
project(kernel_cs_wakeup_test C)
include(${CMAKE_CURRENT_LIST_DIR}/../xr_test.cmake)
if(NOT WIN32)
    xr_test_refuse("kernel_cs_wakeup: the test thread is a Win32 one")
    return()
endif()
# RECOMP_CS_MODE=guest: a release between a waiter counting itself in and
# making its semaphore still wakes it. Windows only: the test thread is a
# Win32 one.
set(CMAKE_C_STANDARD 11)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(kernel_cs_wakeup_test test_main.c)
target_include_directories(kernel_cs_wakeup_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_cs_wakeup_test PRIVATE xboxrecomp)
enable_testing()

set(XBE ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
add_test(NAME kernel_cs_wakeup COMMAND kernel_cs_wakeup_test ${XBE})
set_tests_properties(kernel_cs_wakeup PROPERTIES TIMEOUT 60)
