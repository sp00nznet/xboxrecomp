cmake_minimum_required(VERSION 3.20)
project(apu_sdl2_test C)

if(WIN32)
    message(FATAL_ERROR "The SDL2 audio backend is POSIX-only")
endif()

set(CMAKE_C_STANDARD 11)
find_package(SDL2 REQUIRED)
add_executable(apu_sdl2_test test_main.c ../../src/apu/apu_speakers.c)
target_include_directories(apu_sdl2_test PRIVATE ../../src/apu)
target_link_libraries(apu_sdl2_test PRIVATE SDL2::SDL2 m)
enable_testing()
# SDL's own "disk" driver: the device writes what it is given into a file.
foreach(speakers off stereo auto 5.1)
    add_test(NAME apu_sdl2_${speakers} COMMAND apu_sdl2_test ${speakers} ${CMAKE_CURRENT_BINARY_DIR}/${speakers}.raw)
endforeach()
