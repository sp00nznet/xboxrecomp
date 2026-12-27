# input_joy_sdl - wheels and joysticks through the SDL backend
# (src/input/xinput_device.c, openspec change input-wheel D1, D2, D12)
# and the input core, with SDL's virtual joysticks: a wheel (type WHEEL, 6
# axes, 16 buttons, a hat) listed and left closed while unbound, opened
# once bound, its steering, pedal and button on the slot, detach and
# re-attach, beside a virtual gamepad that reads as before while the wheel
# is idle, player 2, as = "joystick" moving a gamepad across, the menu's
# listen and capture, and the kill switch; force feedback off (input.ffb,
# or the device's ffb) opening no force device and starting no thread, and
# a close with the wheel still plugged in (forces turned off, the menu's
# listen over) giving it its centring back (openspec change
# wheel-page-ffb D7; the recording device stands in for a haptic). POSIX
# only; no window, no sound,
# no real device (skips when a host joystick shows or SDL has no virtual
# joystick driver):
#   cmake --build <build> --target input_joy_sdl_test && ctest -R input_joy_sdl

set(INPUT_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src/input)
find_package(SDL3 3.2 CONFIG REQUIRED)
add_executable(input_joy_sdl_test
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
target_include_directories(input_joy_sdl_test PRIVATE ${INPUT_SRC} ${INPUT_SRC}/..)
target_link_libraries(input_joy_sdl_test PRIVATE platform SDL3::SDL3 m)
enable_testing()
add_test(NAME input_joy_sdl COMMAND input_joy_sdl_test)
set_tests_properties(input_joy_sdl PROPERTIES
    SKIP_RETURN_CODE 77
    ENVIRONMENT "SDL_VIDEO_DRIVER=dummy;SDL_AUDIO_DRIVER=dummy;SDL_JOYSTICK_HIDAPI=0;SDL_JOYSTICK_IOKIT=0;SDL_JOYSTICK_MFI=0")
