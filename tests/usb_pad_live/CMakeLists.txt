cmake_minimum_required(VERSION 3.20)
project(usb_pad_live_test C)
# The live pad file (RECOMP_DEBUG=pad_live) is read once a flip: a line appended
# before a frame's poll is pressed in that frame, and while no flip comes it
# is still read every 50 ms. Driven through a game's own XInputGetState tap
# (usb_gamepad_game_press) on the virtual clock, stepped by hand, so no guest
# memory and no USB transfer: this runs on every host.
set(CMAKE_C_STANDARD 11)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()

add_executable(usb_pad_live_test test_main.c)
target_include_directories(usb_pad_live_test PRIVATE
    ../../src/kernel ../../src/usb ../../src/input ../../src/platform)
target_link_libraries(usb_pad_live_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME usb_pad_live_test COMMAND usb_pad_live_test)
