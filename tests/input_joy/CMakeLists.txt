# input_joy - wheels and joysticks' model (src/input/joy.c, openspec
# change input-wheel D3, D5, D7, D9, D12): the names and keys, the axis
# maths in every mode with the dead zone, range, minimum and invert, the
# targets, the per-axis merge, the capture detector on scripted frames,
# DirectInput's pure helpers, then the slots through the input core
# (src/input/input_core.c) against a fake backend. No SDL and no window,
# so it builds and runs on every host:
#   cmake --build <build> --target input_joy_test && ctest -R input_joy

set(INPUT_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src/input)
add_executable(input_joy_test
    test_main.c
    ${INPUT_SRC}/joy.c
    ${INPUT_SRC}/pad_map.c
    ${INPUT_SRC}/input_core.c
    ${INPUT_SRC}/keyboard.c
    ${INPUT_SRC}/mouse.c
    ${INPUT_SRC}/pointer.c
    ${INPUT_SRC}/input_names.c
    ${INPUT_SRC}/input_map.c
    ${INPUT_SRC}/kbm_script.c)
target_include_directories(input_joy_test PRIVATE ${INPUT_SRC})
target_link_libraries(input_joy_test PRIVATE platform)
if(NOT WIN32)
    target_link_libraries(input_joy_test PRIVATE m)
endif()
enable_testing()
add_test(NAME input_joy COMMAND input_joy_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
