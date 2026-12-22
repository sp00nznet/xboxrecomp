cmake_minimum_required(VERSION 3.20)
project(kernel_read_eof_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_read_eof_test test_main.c)
target_include_directories(kernel_read_eof_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_read_eof_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_read_eof_test COMMAND kernel_read_eof_test)
add_test(NAME kernel_read_eof_async_io_test COMMAND kernel_read_eof_test async)
# Both use the same temporary directory.
set_tests_properties(kernel_read_eof_test kernel_read_eof_async_io_test
    PROPERTIES RESOURCE_LOCK read_eof_dir)
