# enhance_joy - the [input.joy.<device>] tables into wheels and joysticks
# (src/enhance/enhance_joy.c, openspec change input-wheel D6, D7): the
# three-file layering a source at a time, none unbinding a defaults
# binding, a setting without its source, bad modes, targets, keys and
# ranges (their lines and clamps), player and as, a guid_ key,
# input.joysticks = false, and the menu's edits through Save's pending
# keys. Real config texts through recomp_cfg; the layers are faked here.
#   cmake --build <build> --target enhance_joy_test && ctest -R enhance_joy

set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
add_executable(enhance_joy_test
    test_main.c
    ${XR_SRC}/enhance/enhance_joy.c
    ${XR_SRC}/enhance/recomp_cfg.c
    ${XR_SRC}/input/joy.c
    ${XR_SRC}/input/ffb.c
    ${XR_SRC}/input/ffb_rec.c
    ${XR_SRC}/input/ffb_host.c
    ${XR_SRC}/input/input_map.c)
target_include_directories(enhance_joy_test PRIVATE ${XR_SRC}/enhance ${XR_SRC}/input
    ${XR_SRC}/platform ${XR_SRC})
target_link_libraries(enhance_joy_test PRIVATE platform)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(enhance_joy_test PRIVATE m Threads::Threads)
endif()
enable_testing()
add_test(NAME enhance_joy COMMAND enhance_joy_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
