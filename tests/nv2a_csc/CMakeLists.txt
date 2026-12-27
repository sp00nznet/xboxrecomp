# nv2a_csc - SET_CONTROL0 CRYCB_TO_RGB in the code both GPU backends share:
# which stages a draw binds as raw YUV, the raw texels' byte order for YUY2
# and UYVY, the conversion back to RGB against the stock texel decoder, and
# the HLSL and MSL text the combiner generators emit with and without it
# (Breakdown's intro movie). API-free, every host.
#   cmake -S tests/nv2a_csc -B build/nv2a_csc
#   cmake --build build/nv2a_csc && ctest --test-dir build/nv2a_csc
cmake_minimum_required(VERSION 3.20)
project(nv2a_csc_test C)
set(CMAKE_C_STANDARD 11)
add_executable(nv2a_csc_test test_main.c
    ../../src/kernel/nv2a_backend_common.c
    ../../src/kernel/nv2a_tex_pack.c
    ../../src/d3d/d3d8_combiners_parse.c
    ../../src/d3d/d3d8_combiners_hlsl.c
    ../../src/d3d/d3d8_combiners_msl.c)
target_include_directories(nv2a_csc_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/d3d)
if(NOT MSVC)
    target_compile_options(nv2a_csc_test PRIVATE -Wall -Wextra)
endif()
if(NOT WIN32)
    target_link_libraries(nv2a_csc_test PRIVATE m)
endif()
enable_testing()
add_test(NAME nv2a_csc COMMAND nv2a_csc_test)
