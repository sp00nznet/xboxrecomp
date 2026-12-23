cmake_minimum_required(VERSION 3.20)
project(hid_raw_input_regression C)
# When RECOMP_HID's Raw Input reader (src/input/raw_input_gamepad.c) says a pad
# is connected. The device list is faked, so no controller is needed.
if(NOT WIN32)
    message(FATAL_ERROR "Raw Input is Windows only")
endif()
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(hid_raw_input_test test_main.c ../../src/input/hid_profiles.c)
target_include_directories(hid_raw_input_test PRIVATE ../../src/input ../../src)
target_link_libraries(hid_raw_input_test PRIVATE hid setupapi user32)
add_test(NAME hid_raw_input COMMAND hid_raw_input_test)
