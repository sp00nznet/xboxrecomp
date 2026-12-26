# mod_env_rows - a package's env row through xboxrecomp_mods() (drop-in
# mods D7, task 1.13). The fixture build set (gen/, as the CLI writes it)
# has one third-party package whose setting is bound to its own row,
# RECOMP_ENVMOD_SPEED, in gen/recomp_env_mods.h. xboxrecomp_mods() puts that
# header on the real recomp_env target (src/platform) with
# RECOMP_ENV_HAVE_MOD_KEYS, both PUBLIC, so:
#   - mod.c's env_id() finds the row: the descriptor is accepted and the
#     row's value reaches the setting;
#   - RENV_COUNT is the same in a toolkit TU (tk_count.c, in the mod
#     layer's library) and in the game's TU, and the row comes last.
#   cmake -S tests/mod_env_rows -B build/mod_env_rows
#   cmake --build build/mod_env_rows && ctest --test-dir build/mod_env_rows
cmake_minimum_required(VERSION 3.20)
project(mod_env_rows_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XBOXRECOMP_ENHANCE ON)
include(${CMAKE_CURRENT_LIST_DIR}/../mods_cmake/mod_runtime.cmake)
include(${XR_ROOT}/cmake/xboxrecomp_mods.cmake)
mods_fixture_runtime(modrt)
# A toolkit TU: compiled in the mod layer's library, as mod.c is.
target_sources(modrt PRIVATE ${CMAKE_CURRENT_LIST_DIR}/tk_count.c)

add_executable(mod_env_rows_test test_main.c)
target_link_libraries(mod_env_rows_test PRIVATE modrt)
if(NOT MSVC)
    target_compile_options(mod_env_rows_test PRIVATE -Wall -Wextra)
endif()
xboxrecomp_mods(mod_env_rows_test LIST ${CMAKE_CURRENT_LIST_DIR}/gen/xbr_mods.cmake)

enable_testing()
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/run)
add_test(NAME mod_env_rows COMMAND mod_env_rows_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/run)
