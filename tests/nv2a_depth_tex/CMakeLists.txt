# nv2a_depth_tex - depth textures (D16, D24S8 and their linear forms) in the
# shared code: the swizzled classification and sizes of the SZ_DEPTH formats,
# the depth bits and the shadow compare's host function, the stage decode of
# a D16 texture from its format word, the pixel-shader key, and the HLSL and
# MSL the combiner generators emit for a shadow-map stage (a comparison
# sampler, the projected reference) against a stock stage's text. On macOS
# the MSL is also compiled with Metal.
#   cmake -S tests/nv2a_depth_tex -B build/nv2a_depth_tex
#   cmake --build build/nv2a_depth_tex && ctest --test-dir build/nv2a_depth_tex
cmake_minimum_required(VERSION 3.20)
project(nv2a_depth_tex_test C)
set(CMAKE_C_STANDARD 11)
add_executable(nv2a_depth_tex_test test_main.c
    ../../src/kernel/nv2a_backend_common.c
    ../../src/kernel/nv2a_tex_pack.c
    ../../src/d3d/d3d8_combiners_parse.c
    ../../src/d3d/d3d8_combiners_hlsl.c
    ../../src/d3d/d3d8_combiners_msl.c)
target_include_directories(nv2a_depth_tex_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/d3d)
if(APPLE)
    enable_language(OBJC)
    target_sources(nv2a_depth_tex_test PRIVATE msl_compile.m)
    target_compile_definitions(nv2a_depth_tex_test PRIVATE MSL_HAVE_METAL=1)
    target_link_libraries(nv2a_depth_tex_test PRIVATE "-framework Metal" "-framework Foundation")
endif()
if(NOT MSVC)
    target_compile_options(nv2a_depth_tex_test PRIVATE -Wall -Wextra)
endif()
if(NOT WIN32)
    target_link_libraries(nv2a_depth_tex_test PRIVATE m)
endif()
enable_testing()
add_test(NAME nv2a_depth_tex COMMAND nv2a_depth_tex_test)
