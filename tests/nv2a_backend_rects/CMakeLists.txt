cmake_minimum_required(VERSION 3.20)
project(nv2a_backend_rects_regression C)
enable_testing()
add_executable(nv2a-backend-rects-test nv2a_backend_rects_test.c
    ../nv2a_ffp_backend/nv2a_backend_fixture.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-backend-rects-test PRIVATE
    ../nv2a_ffp_backend ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-backend-rects-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-backend-rects-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-backend-rects COMMAND nv2a-backend-rects-test)
# A swizzled surface written row by row is cleared through the clip.
add_test(NAME nv2a-backend-rects-row-major COMMAND nv2a-backend-rects-test)
set_tests_properties(nv2a-backend-rects-row-major PROPERTIES ENVIRONMENT "RECOMP_SWIZZLED_RT=0")
