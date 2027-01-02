cmake_minimum_required(VERSION 3.20)
project(nv2a_depth_clear_rect_regression C)
enable_testing()
add_executable(nv2a-depth-clear-rect-test nv2a_depth_clear_rect_test.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-depth-clear-rect-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-depth-clear-rect-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-depth-clear-rect-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-depth-clear-rect COMMAND nv2a-depth-clear-rect-test)
set_tests_properties(nv2a-depth-clear-rect PROPERTIES ENVIRONMENT "RECOMP_DEPTH_CLEAR_RECT=1")
# The switch is read once, so "off" is a run of its own.
add_test(NAME nv2a-depth-clear-rect-off COMMAND nv2a-depth-clear-rect-test off)
set_tests_properties(nv2a-depth-clear-rect-off PROPERTIES ENVIRONMENT "RECOMP_DEPTH_CLEAR_RECT=0")
