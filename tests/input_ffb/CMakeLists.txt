# input_ffb - force feedback's model (src/input/ffb.c, openspec change
# wheel-page-ffb D6 to D8, D10, D11, D14): the D6 table row by row through
# the recording device with forced caps, the clamps, the strength and
# invert, each mute reason, the stale fade, the jolts, the effects created
# once and only updated past their steps, the vibration periods, the pad
# rumble and a claim, the CSV and its ops field, the scope, the virtual
# wheel's script, and its physics in closed loop with the model (a released
# wheel returning to centre, an emulated spring at its cap staying stable),
# and the runaway guard (a reversed motor caught, a correct wheel released
# and a hand cranking to the lock left alone).
# No SDL and no window, so it builds and runs on every host:
#   cmake --build <build> --target input_ffb_test && ctest -R input_ffb

set(INPUT_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src/input)
add_executable(input_ffb_test
    test_main.c
    ${INPUT_SRC}/ffb.c
    ${INPUT_SRC}/ffb_rec.c
    ${INPUT_SRC}/joy_vwheel.c
    ${INPUT_SRC}/joy.c
    ${INPUT_SRC}/pad_map.c
    ${INPUT_SRC}/input_core.c
    ${INPUT_SRC}/keyboard.c
    ${INPUT_SRC}/mouse.c
    ${INPUT_SRC}/pointer.c
    ${INPUT_SRC}/input_names.c
    ${INPUT_SRC}/input_map.c
    ${INPUT_SRC}/kbm_script.c)
target_include_directories(input_ffb_test PRIVATE ${INPUT_SRC})
target_link_libraries(input_ffb_test PRIVATE platform)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(input_ffb_test PRIVATE m Threads::Threads)
endif()
enable_testing()
add_test(NAME input_ffb COMMAND input_ffb_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
