cmake_minimum_required(VERSION 3.20)
project(input_mkb_regression C)
# The mouse+keyboard layer's poll (src/input/mkb_input.c) fed through its
# event entry points: no raw-input thread, window or mouse. Win32 only,
# as the layer is.
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(input_mkb_test test_main.c
    ../../src/input/mkb_input.c ../../src/input/input_map.c)
target_include_directories(input_mkb_test PRIVATE ../../src/input ../../src)
target_link_libraries(input_mkb_test PRIVATE user32)
add_test(NAME input_mkb COMMAND input_mkb_test)
