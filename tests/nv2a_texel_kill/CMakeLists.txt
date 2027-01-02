cmake_minimum_required(VERSION 3.20)
project(nv2a_texel_kill_regression C)
enable_testing()
add_executable(nv2a-texel-kill-test nv2a_texel_kill_test.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-texel-kill-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-texel-kill-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-texel-kill-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-texel-kill COMMAND nv2a-texel-kill-test)
set_tests_properties(nv2a-texel-kill PROPERTIES ENVIRONMENT "RECOMP_TEXEL_KILL=1")
# The switch is read once, so "off" is a run of its own.
add_test(NAME nv2a-texel-kill-off COMMAND nv2a-texel-kill-test off)
set_tests_properties(nv2a-texel-kill-off PROPERTIES ENVIRONMENT "RECOMP_TEXEL_KILL=0")
