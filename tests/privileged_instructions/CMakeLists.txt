cmake_minimum_required(VERSION 3.20)
project(privileged_instructions_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(probe ${CMAKE_CURRENT_BINARY_DIR}/probe.c)
set(xbe ${CMAKE_CURRENT_BINARY_DIR}/probe.xbe)
add_custom_command(OUTPUT ${probe} ${xbe}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/generate_probe.py ${probe} ${xbe}
    DEPENDS generate_probe.py ../../tools/recomp/lifter.py ../../templates/runtime/recomp_types.h
    VERBATIM)
add_executable(privileged_instructions_test test_main.c ${probe})
target_include_directories(privileged_instructions_test PRIVATE
    ../../src/kernel ../../src ../../templates/runtime)
target_link_libraries(privileged_instructions_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME privileged_instructions_test COMMAND privileged_instructions_test ${xbe})
