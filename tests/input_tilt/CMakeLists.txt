# input_tilt - tilt steering's model (src/input/tilt.c, openspec change
# tilt-steering D11), fed synthetic sensor samples: the in-plane angle in
# portrait and both landscapes, a pitched-back grip, the axis maths (dead
# zone, range, the clamp, invert, every axis), the centre (quadrant snap,
# the grip's offset, an orientation change), the filter (the gyroscope
# alone, a yaw that must not steer, the accelerometer settling), the
# arbiter (last input wins, a phone at rest never takes the axis back),
# then port 0 through the input core (src/input/input_core.c) against a
# fake backend. No SDL and no window, so it builds and runs on every host:
#   cmake --build <build> --target input_tilt_test && ctest -R input_tilt

set(INPUT_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src/input)
add_executable(input_tilt_test
    test_main.c
    ${INPUT_SRC}/tilt.c
    ${INPUT_SRC}/pad_map.c
    ${INPUT_SRC}/input_core.c
    ${INPUT_SRC}/keyboard.c
    ${INPUT_SRC}/mouse.c
    ${INPUT_SRC}/pointer.c
    ${INPUT_SRC}/input_names.c
    ${INPUT_SRC}/input_map.c
    ${INPUT_SRC}/kbm_script.c)
target_include_directories(input_tilt_test PRIVATE ${INPUT_SRC})
target_link_libraries(input_tilt_test PRIVATE platform)
if(NOT WIN32)
    target_link_libraries(input_tilt_test PRIVATE m)
endif()
enable_testing()
add_test(NAME input_tilt COMMAND input_tilt_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
