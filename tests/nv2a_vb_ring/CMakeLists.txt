# nv2a_vb_ring - the D3D11 vertex ring's placement (src/d3d/nv2a_vb_ring.h):
# one reservation per batch keeps every stream and index of a draw in the
# generation it reads. Header only, cross-platform.
# Standalone:
#   cmake -S tests/nv2a_vb_ring -B build/nv2a_vb_ring
#   cmake --build build/nv2a_vb_ring && ctest --test-dir build/nv2a_vb_ring
cmake_minimum_required(VERSION 3.20)
project(nv2a_vb_ring_test C)
set(CMAKE_C_STANDARD 11)
add_executable(nv2a_vb_ring_test test_main.c)
target_include_directories(nv2a_vb_ring_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/d3d)
if(NOT MSVC)
    target_compile_options(nv2a_vb_ring_test PRIVATE -Wall -Wextra)
endif()
enable_testing()
add_test(NAME nv2a_vb_ring COMMAND nv2a_vb_ring_test)
