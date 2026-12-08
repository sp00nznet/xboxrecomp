cmake_minimum_required(VERSION 3.20)
project(pad_movie_reads_test C)
# Pad movies on the reads clock (src/usb/usb_gamepad.c usb_gamepad_title_read)
# with the host pad and the flip count stubbed; play and record are separate
# runs because the movie state is per process.
set(CMAKE_C_STANDARD 11)
add_executable(pad_movie_reads_test test_main.c
    ../../src/usb/usb_gamepad.c ../../src/usb/pad_movie.c)
target_include_directories(pad_movie_reads_test PRIVATE
    ../../src/usb ../../src/input ../../src)
if(MSVC)
    target_compile_definitions(pad_movie_reads_test PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
enable_testing()
add_test(NAME pad_movie_reads_play
    COMMAND pad_movie_reads_test play ${CMAKE_CURRENT_BINARY_DIR})
add_test(NAME pad_movie_reads_record
    COMMAND pad_movie_reads_test record ${CMAKE_CURRENT_BINARY_DIR})
