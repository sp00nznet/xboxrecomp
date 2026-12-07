cmake_minimum_required(VERSION 3.20)
project(nv2a_zclamp_regression C)
enable_testing()
add_executable(nv2a-zclamp-test zclamp_test.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-zclamp-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-zclamp-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-zclamp-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-zclamp COMMAND nv2a-zclamp-test)
