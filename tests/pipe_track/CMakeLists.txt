cmake_minimum_required(VERSION 3.20)
project(pipe_track_test C)
# det.pipe's copy guard (nv2a_pipe_track.c): the ranges a stream's draws
# read, from their vertex arrays, index ranges, textures and palettes, and
# the merged range set the render half looks reads up in. Links the runtime
# for nv2a_stage_decode and nv2a_tex_extent; no guest memory, no GPU.
include(${CMAKE_CURRENT_LIST_DIR}/../xr_test.cmake)
set(CMAKE_C_STANDARD 11)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(pipe_track_test test_main.c)
target_include_directories(pipe_track_test PRIVATE ../../src/kernel ../../src/d3d)
target_link_libraries(pipe_track_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME pipe_track COMMAND pipe_track_test)
