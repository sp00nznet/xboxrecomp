cmake_minimum_required(VERSION 3.20)
project(nv2a_volume_textures_regression C)
enable_testing()
add_executable(nv2a-volume-textures-test nv2a_volume_textures_test.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-volume-textures-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-volume-textures-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-volume-textures-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-volume-textures COMMAND nv2a-volume-textures-test)
set_tests_properties(nv2a-volume-textures PROPERTIES ENVIRONMENT "RECOMP_VOLUME_TEXTURES=1")
# The switch is read once, so "off" is a run of its own.
add_test(NAME nv2a-volume-textures-off COMMAND nv2a-volume-textures-test off)
set_tests_properties(nv2a-volume-textures-off PROPERTIES ENVIRONMENT "RECOMP_VOLUME_TEXTURES=0")
