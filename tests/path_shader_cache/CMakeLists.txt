cmake_minimum_required(VERSION 3.20)
project(path_shader_cache_test C)
# The D3D11 shader cache keeps the player's disk across a netplay session's
# xbox_path_reinit to the scratch disk (openspec coop-pacing D6).
set(CMAKE_C_STANDARD 11)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(path_shader_cache_test test_main.c)
target_include_directories(path_shader_cache_test PRIVATE ../../src/kernel)
target_link_libraries(path_shader_cache_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME path_shader_cache_test COMMAND path_shader_cache_test)
