cmake_minimum_required(VERSION 3.20)
project(nv2a_stencil_regression C)
enable_testing()
add_executable(nv2a-stencil-test nv2a_stencil_test.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-stencil-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-stencil-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-stencil-test PRIVATE m pthread)
endif()
# The switch is read once, so each setting is a run of its own. Without it the
# executor draws as it did before, which these checks must notice.
add_test(NAME nv2a-stencil COMMAND nv2a-stencil-test)
add_test(NAME nv2a-stencil-off COMMAND nv2a-stencil-test)
set_tests_properties(nv2a-stencil PROPERTIES ENVIRONMENT "RECOMP_STENCIL=1")
set_tests_properties(nv2a-stencil-off PROPERTIES ENVIRONMENT "RECOMP_STENCIL=0" WILL_FAIL TRUE)
