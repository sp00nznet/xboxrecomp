# input_touch - the on-screen touch controls' model (src/input/touch.c):
# the default layout at four reference safe areas (iPad Pro 13", iPhone 17
# Pro, a 4:3 and a 16:9 window) with no control outside its area and none
# overlapping, the overrides and their refusals, the hit tests (zones, the
# nearest centre, capture, the face buttons' slide), the stick and D-pad
# math, the show/hide machine, slot 0 through the input core
# (src/input/input_core.c) against a fake backend, and the menu by touch
# (the menu button's lift, a tap and a drag on src/input/pointer.c).
# No SDL and no window, so it builds and runs on every host:
#   cmake --build <build> --target input_touch_test && ctest -R input_touch

set(INPUT_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src/input)
add_executable(input_touch_test
    test_main.c
    ${INPUT_SRC}/touch.c
    ${INPUT_SRC}/touch_layout.c
    ${INPUT_SRC}/touch_edit.c
    ${INPUT_SRC}/pad_map.c
    ${INPUT_SRC}/input_core.c
    ${INPUT_SRC}/keyboard.c
    ${INPUT_SRC}/mouse.c
    ${INPUT_SRC}/pointer.c
    ${INPUT_SRC}/input_names.c
    ${INPUT_SRC}/input_map.c
    ${INPUT_SRC}/kbm_script.c)
target_include_directories(input_touch_test PRIVATE ${INPUT_SRC})
target_link_libraries(input_touch_test PRIVATE platform)
if(NOT WIN32)
    target_link_libraries(input_touch_test PRIVATE m)
endif()
enable_testing()
add_test(NAME input_touch COMMAND input_touch_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
