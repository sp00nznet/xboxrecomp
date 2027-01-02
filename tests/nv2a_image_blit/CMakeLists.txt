cmake_minimum_required(VERSION 3.20)
project(nv2a_image_blit_regression C)
enable_testing()
add_executable(nv2a-image-blit-test nv2a_image_blit_test.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-image-blit-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-image-blit-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-image-blit-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-image-blit COMMAND nv2a-image-blit-test)
# The switch is read once, so each setting is a run of its own.
add_test(NAME nv2a-image-blit-off COMMAND nv2a-image-blit-test off)
set_tests_properties(nv2a-image-blit PROPERTIES ENVIRONMENT "RECOMP_IMAGE_BLIT=1")
set_tests_properties(nv2a-image-blit-off PROPERTIES ENVIRONMENT "RECOMP_IMAGE_BLIT=0")
