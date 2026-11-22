cmake_minimum_required(VERSION 3.20)
project(kernel_cs_wakeup_test C)
# RECOMP_CS_MODE=guest: a release between a waiter counting itself in and
# making its semaphore still wakes it. Windows only: the test thread is a
# Win32 one.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_cs_wakeup_test test_main.c)
target_include_directories(kernel_cs_wakeup_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_cs_wakeup_test PRIVATE xboxrecomp)
enable_testing()

set(XBE ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
add_test(NAME kernel_cs_wakeup COMMAND kernel_cs_wakeup_test ${XBE})
set_tests_properties(kernel_cs_wakeup PROPERTIES TIMEOUT 60)
