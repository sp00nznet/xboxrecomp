cmake_minimum_required(VERSION 3.20)
project(usb_input_diag_test C)
# RECOMP_INPUT_DIAG's line for pad 0, on every host. The host pad, the window
# and the executor's flip count are stubs in the test.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../../src/platform platform)
add_executable(usb_input_diag_test test_main.c
    ../../src/usb/usb_gamepad.c ../../src/usb/pad_movie.c)
target_include_directories(usb_input_diag_test PRIVATE ../../src/usb ../../src/input)
target_link_libraries(usb_input_diag_test PRIVATE platform)
enable_testing()
add_test(NAME usb_input_diag_test COMMAND usb_input_diag_test)
add_test(NAME usb_input_diag_off COMMAND usb_input_diag_test off)
set_tests_properties(usb_input_diag_off PROPERTIES ENVIRONMENT "RECOMP_INPUT_DIAG=0")
