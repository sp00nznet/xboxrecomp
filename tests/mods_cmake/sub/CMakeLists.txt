# tests/mods_cmake's configures that need a project of their own, by CASE:
#   off            XBOXRECOMP_ENHANCE off: xboxrecomp_mods() adds nothing,
#                  and a game whose xbr_mods_register() call is guarded
#                  (XBR_HAVE_MOD_TABLE, as D5's) builds and links against
#                  the toolkit's recomp_env (a package source would not
#                  compile here: no mod.h, no layer define);
#   slots_ok       a built-in's required slot is in the slot file;
#   slots_missing  one is not: the configure stops (run.cmake checks the
#                  message names the mod and the VA);
#   stale          a third-party package outside both trees (STALE_EXT,
#                  which run.cmake writes and edits between builds): its
#                  staged copy follows the package, so a header deleted
#                  there fails the next build and a package that left the
#                  build set leaves the stage.
cmake_minimum_required(VERSION 3.20)
project(mods_cmake_sub C)
set(CMAKE_C_STANDARD 11)

if(CASE STREQUAL "stale")
    # No mod layer needed: the package and the table are plain C, built
    # into a library that is never linked.
    set(XBOXRECOMP_ENHANCE ON)
    include(${XR_ROOT}/cmake/xboxrecomp_mods.cmake)
    add_library(game STATIC ${CMAKE_CURRENT_LIST_DIR}/stale_lib.c)
    xboxrecomp_mods(game LIST ${STALE_EXT}/gen/xbr_mods.cmake)
    return()
endif()
if(CASE STREQUAL "off")
    set(XBOXRECOMP_ENHANCE OFF)
else()
    set(XBOXRECOMP_ENHANCE ON)
endif()
include(${XR_ROOT}/cmake/xboxrecomp_mods.cmake)
add_executable(game ${CMAKE_CURRENT_LIST_DIR}/off_main.c)

if(CASE STREQUAL "off")
    add_subdirectory(${XR_ROOT}/src/platform platform)
    target_link_libraries(game PRIVATE recomp_env)
    target_include_directories(game PRIVATE ${XR_ROOT}/src/enhance)
    xboxrecomp_mods(game LIST ${LIST})
else()
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/slots.cmake
        "set(XBR_MODS_SCHEMA 1)\n"
        "set(XBR_MODS_TABLE \"${FIX}/mods/xbr_mods.builtin.c\")\n"
        "set(XBR_MODS_REQUIRED_SLOTS \"core|0x7C9D0|demo_play_load\")\n")
    if(CASE STREQUAL "slots_missing")
        file(APPEND ${CMAKE_CURRENT_BINARY_DIR}/slots.cmake
            "list(APPEND XBR_MODS_REQUIRED_SLOTS \"wide|0x00096BB0|gfx_lens_flare\")\n")
    endif()
    xboxrecomp_mods(game LIST ${CMAKE_CURRENT_BINARY_DIR}/slots.cmake
        SLOTS ${FIX}/src/recomp/gen/recomp_hook_slots.c)
endif()
