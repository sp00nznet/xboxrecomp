# enhance_tilt - the [tilt] keys into tilt steering (src/enhance/enhance_tilt.c,
# openspec change tilt-steering D4, D7): the clamps and their lines, the
# dead zone held under a new range, the menu's set and get, and the host
# rule, built twice: as a desktop (tilt.enabled forced off, no line) and
# as a phone (ENHANCE_TILT_HOST_CAN=1). The config store is faked here.
#   cmake --build <build> --target enhance_tilt_test && ctest -R enhance_tilt

set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
foreach(host desktop phone)
    add_executable(enhance_tilt_${host}_test
        test_main.c
        ${XR_SRC}/enhance/enhance_tilt.c
        ${XR_SRC}/input/tilt.c)
    target_include_directories(enhance_tilt_${host}_test PRIVATE ${XR_SRC}/enhance
        ${XR_SRC}/input ${XR_SRC}/platform ${XR_SRC})
    target_link_libraries(enhance_tilt_${host}_test PRIVATE platform)
    if(NOT WIN32)
        target_link_libraries(enhance_tilt_${host}_test PRIVATE m)
    endif()
    enable_testing()
    add_test(NAME enhance_tilt_${host} COMMAND enhance_tilt_${host}_test
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
target_compile_definitions(enhance_tilt_phone_test PRIVATE ENHANCE_TILT_HOST_CAN=1
    TILT_TEST_PHONE=1)
