cmake_minimum_required(VERSION 3.20)
project(nv2a_inline_array_regression C)
enable_testing()
add_executable(nv2a-inline-array-test nv2a_inline_array_test.c
    ../nv2a_ffp_backend/nv2a_backend_fixture.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-inline-array-test PRIVATE
    ../nv2a_ffp_backend ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-inline-array-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-inline-array-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-inline-array COMMAND nv2a-inline-array-test)
