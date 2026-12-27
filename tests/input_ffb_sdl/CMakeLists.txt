# input_ffb_sdl - force feedback through the SDL backend with no wheel on
# the desk (openspec change wheel-page-ffb D11, D14): the virtual wheel
# (RECOMP_DEBUG=joy_virtual) attached as an SDL virtual joystick, listed
# and opened through its preset bindings, the recording device
# (RECOMP_DEBUG=ffb_fake) standing in for its haptic, the force thread, the
# title's rumble taken by the wheel, the focus mute from an SDL event, the
# closed loop (the recorded centring spring bringing a released rim back)
# and the stop. POSIX only; no window, no sound, no real device (skips when
# a host joystick shows or SDL has no virtual joystick driver):
#   cmake --build <build> --target input_ffb_sdl_test && ctest -R input_ffb_sdl

set(INPUT_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src/input)
find_package(SDL3 3.2 CONFIG REQUIRED)
find_package(Threads REQUIRED)
add_executable(input_ffb_sdl_test
    test_main.c
    ${INPUT_SRC}/xinput_device.c
    ${INPUT_SRC}/joy.c
    ${INPUT_SRC}/ffb.c
    ${INPUT_SRC}/ffb_rec.c
    ${INPUT_SRC}/ffb_host.c
    ${INPUT_SRC}/ffb_sdl.c
    ${INPUT_SRC}/joy_vwheel.c
    ${INPUT_SRC}/joy_virtual_sdl.c
    ${INPUT_SRC}/input_core.c
    ${INPUT_SRC}/pad_map.c
    ${INPUT_SRC}/keyboard.c
    ${INPUT_SRC}/mouse.c
    ${INPUT_SRC}/pointer.c
    ${INPUT_SRC}/input_names.c
    ${INPUT_SRC}/input_map.c
    ${INPUT_SRC}/kbm_script.c)
target_include_directories(input_ffb_sdl_test PRIVATE ${INPUT_SRC} ${INPUT_SRC}/..)
target_link_libraries(input_ffb_sdl_test PRIVATE platform SDL3::SDL3 m Threads::Threads)
enable_testing()
add_test(NAME input_ffb_sdl COMMAND input_ffb_sdl_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(input_ffb_sdl PROPERTIES
    SKIP_RETURN_CODE 77
    TIMEOUT 60
    ENVIRONMENT "SDL_VIDEO_DRIVER=dummy;SDL_AUDIO_DRIVER=dummy;SDL_JOYSTICK_HIDAPI=0;SDL_JOYSTICK_IOKIT=0;SDL_JOYSTICK_MFI=0")
