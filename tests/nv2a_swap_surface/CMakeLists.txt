cmake_minimum_required(VERSION 3.20)
project(nv2a_swap_surface_regression C)
enable_testing()
add_executable(nv2a-swap-surface-test nv2a_swap_surface_test.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-swap-surface-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-swap-surface-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-swap-surface-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-swap-surface COMMAND nv2a-swap-surface-test)
