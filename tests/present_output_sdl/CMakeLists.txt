# present_output_sdl - the overlay's placement on the SDL presenter
# (src/video/present_sdl_output.h): the window's whole output in pixels
# with the frame's 4:3 letterbox set, on a phone-wide window, after a
# resize to portrait and back, and in a 4:3 window. POSIX only; SDL's dummy
# video driver and its software renderer, so no display is needed:
#   cmake --build <build> --target present_output_sdl_test && ctest -R present_output_sdl

find_package(SDL3 3.2 CONFIG REQUIRED)
add_executable(present_output_sdl_test test_main.c)
target_include_directories(present_output_sdl_test PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/video)
target_link_libraries(present_output_sdl_test PRIVATE SDL3::SDL3)
enable_testing()
add_test(NAME present_output_sdl COMMAND present_output_sdl_test)
set_tests_properties(present_output_sdl PROPERTIES
    ENVIRONMENT "SDL_VIDEO_DRIVER=dummy;SDL_AUDIO_DRIVER=dummy;SDL_RENDER_DRIVER=software")
