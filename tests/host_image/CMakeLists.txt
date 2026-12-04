# host_image - host images for guest textures (src/kernel/nv2a_host_image.c)
# and their first provider, the glyph-page compositor (nv2a_glyph_pages.c)
# with the integer xBR it falls back to (nv2a_xbr.c): providers asked in
# order, the generation bumps, a glyph file the test writes loaded and
# every refusal, synthetic swizzled pages composed or declined. Pure C, no
# device:
#   cmake -S tests/host_image -B build/host_image
#   cmake --build build/host_image && ctest --test-dir build/host_image
cmake_minimum_required(VERSION 3.20)
project(host_image_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
add_executable(host_image_test test_main.c
    ${XR_SRC}/kernel/nv2a_host_image.c
    ${XR_SRC}/kernel/nv2a_glyph_pages.c
    ${XR_SRC}/kernel/nv2a_xbr.c
    ${XR_SRC}/kernel/nv2a_tex_pack.c
    ${XR_SRC}/kernel/nv2a_backend_common.c)
target_include_directories(host_image_test PRIVATE ${XR_SRC}/kernel ${XR_SRC}/d3d)
if(NOT MSVC)
    target_compile_options(host_image_test PRIVATE -Wall -Wextra)
endif()
if(NOT WIN32)
    target_link_libraries(host_image_test PRIVATE m)
endif()
enable_testing()
add_test(NAME host_image COMMAND host_image_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
