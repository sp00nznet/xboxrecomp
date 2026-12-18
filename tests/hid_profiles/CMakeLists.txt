cmake_minimum_required(VERSION 3.20)
project(hid_profiles_regression C)
# RECOMP_HID's profile parser and the vendor report decoders
# (src/input/hid_profiles.c). No Windows headers and no device, so it
# builds and runs on every host.
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(hid_profiles_test test_main.c ../../src/input/hid_profiles.c)
target_include_directories(hid_profiles_test PRIVATE ../../src/input ../../src)
add_test(NAME hid_profiles COMMAND hid_profiles_test)
