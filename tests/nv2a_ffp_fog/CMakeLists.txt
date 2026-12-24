cmake_minimum_required(VERSION 3.20)
project(nv2a_ffp_fog_regression C)
enable_testing()
add_executable(nv2a-ffp-fog-test nv2a_ffp_fog_test.c          # includes nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-ffp-fog-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-ffp-fog-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-ffp-fog-test PRIVATE m pthread)
endif()
# The switch is read once, so the same test runs once each way.
add_test(NAME nv2a-ffp-fog-off COMMAND nv2a-ffp-fog-test off)
add_test(NAME nv2a-ffp-fog-on COMMAND nv2a-ffp-fog-test on)
set_tests_properties(nv2a-ffp-fog-on PROPERTIES ENVIRONMENT "RECOMP_FFP_FOG=1")
