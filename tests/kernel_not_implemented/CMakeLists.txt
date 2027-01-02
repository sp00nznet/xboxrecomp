cmake_minimum_required(VERSION 3.20)
project(kernel_not_implemented_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_not_implemented_test test_main.c)
target_include_directories(kernel_not_implemented_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_not_implemented_test PRIVATE xboxrecomp)
enable_testing()
# The switch is read once, so each setting is a process of its own.
foreach(setting 0 1)
    add_test(NAME kernel_not_implemented_${setting}
             COMMAND kernel_not_implemented_test
             ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
    set_tests_properties(kernel_not_implemented_${setting} PROPERTIES
        ENVIRONMENT "RECOMP_KERNEL_UNIMPL_FAIL=${setting}")
endforeach()
