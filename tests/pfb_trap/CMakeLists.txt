cmake_minimum_required(VERSION 3.20)
project(pfb_trap_test C)
# Windows only in substance: the page trap is a vectored exception handler.
# Elsewhere the test checks that the trap stays off.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(pfb_trap_test test_main.c)
target_include_directories(pfb_trap_test PRIVATE ../../src/kernel)
target_link_libraries(pfb_trap_test PRIVATE xboxrecomp)
enable_testing()

set(XBE ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
# One process per mode: the switches are read once.
foreach(mode on held undecoded off)
    add_test(NAME pfb_trap_${mode} COMMAND pfb_trap_test ${mode} ${XBE})
endforeach()
# It measures times below a millisecond.
set_tests_properties(pfb_trap_on PROPERTIES RUN_SERIAL TRUE)
