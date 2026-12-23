cmake_minimum_required(VERSION 3.20)
project(nv2a_draw_log C)
enable_testing()
add_executable(nv2a_draw_log_test test_main.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a_draw_log_test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a_draw_log_test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a_draw_log_test PRIVATE m pthread)
endif()
add_test(NAME nv2a_draw_log_quiet COMMAND nv2a_draw_log_test 0 quiet.txt)
add_test(NAME nv2a_draw_log_verbose COMMAND nv2a_draw_log_test 5 verbose.txt)
set_tests_properties(nv2a_draw_log_verbose PROPERTIES ENVIRONMENT
                     "RECOMP_PB_EXEC_VERBOSE=1")
