cmake_minimum_required(VERSION 3.20)
project(nv2a_ffp_skinning_regression C)
enable_testing()
add_executable(nv2a-ffp-skinning-test nv2a_ffp_skinning_test.c
    ../nv2a_ffp_backend/nv2a_backend_fixture.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-ffp-skinning-test PRIVATE
    ../nv2a_ffp_backend ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-ffp-skinning-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-ffp-skinning-test PRIVATE m pthread)
endif()
# The switch is read once, so each setting is a run of its own. Without it the
# executor draws as it did before, which these checks must notice.
add_test(NAME nv2a-ffp-skinning COMMAND nv2a-ffp-skinning-test)
add_test(NAME nv2a-ffp-skinning-off COMMAND nv2a-ffp-skinning-test)
set_tests_properties(nv2a-ffp-skinning PROPERTIES ENVIRONMENT "RECOMP_FFP_SKINNING=1")
set_tests_properties(nv2a-ffp-skinning-off PROPERTIES ENVIRONMENT "RECOMP_FFP_SKINNING=0" WILL_FAIL TRUE)
