# occ_grid - visibility counts at guest resolution above 1x:
# nv2a_occ_grid_fit's shift and centre index (odd and even scales, hor+
# pads, the cases it leaves alone), the batch and alpha_lo picks, and the
# alpha_lo variant the MSL, HLSL and GLSL emitters and the basic shaders
# make (the stock text unchanged without it).
# Standalone:
#   cmake -S tests/occ_grid -B build/occ_grid
#   cmake --build build/occ_grid && ctest --test-dir build/occ_grid
cmake_minimum_required(VERSION 3.20)
project(occ_grid_test C)
set(CMAKE_C_STANDARD 11)
add_executable(occ_grid_test test_main.c
    ../../src/kernel/nv2a_backend_common.c
    ../../src/kernel/nv2a_tex_pack.c
    ../../src/d3d/d3d8_combiners_parse.c
    ../../src/d3d/d3d8_combiners_msl.c
    ../../src/d3d/d3d8_combiners_hlsl.c
    ../../src/d3d/d3d8_combiners_glsl.c)
target_include_directories(occ_grid_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/d3d)
if(NOT MSVC)
    target_compile_options(occ_grid_test PRIVATE -Wall -Wextra)
endif()
if(NOT WIN32)
    target_link_libraries(occ_grid_test PRIVATE m)
endif()
enable_testing()
add_test(NAME occ_grid COMMAND occ_grid_test)
