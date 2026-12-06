# overlay_theme - the game colour theme (overlay-menu-rework D9): the
# contrast solver (nv2a_overlay_theme.c) on hostile seeds (a yellow accent,
# a white tint, a grey accent), every D8 guard met or the token sent back
# to stock with its trace line, the stock theme untouched by any resolve,
# fixed seeds pinned (the CLI's Python mirror pins the same), and the
# sources of enhance_theme.c: a built-in preset, a theme.toml, the order.
# Synthetic seeds only. POSIX:
#   cmake -S tests/overlay_theme -B build/overlay_theme
#   cmake --build build/overlay_theme && ctest --test-dir build/overlay_theme
cmake_minimum_required(VERSION 3.20)
project(overlay_theme_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
find_package(Threads REQUIRED)

set(XR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
set(XR_SRC ${XR_ROOT}/src)
set(XR_TP ${XR_ROOT}/third_party)
set(_fonts "${XR_TP}/fonts/atkinson-hyperlegible/AtkinsonHyperlegible-Regular.ttf"
           "${XR_TP}/fonts/atkinson-hyperlegible/AtkinsonHyperlegible-Bold.ttf"
           "${XR_TP}/lucide/lucide-subset.ttf" "${XR_TP}/kenney-input/xbr-input.ttf")
string(REPLACE ";" "|" _fonts_arg "${_fonts}")
set(_fonts_c "${CMAKE_CURRENT_BINARY_DIR}/nv2a_overlay_fonts.c")
add_custom_command(
    OUTPUT "${_fonts_c}"
    COMMAND ${CMAKE_COMMAND} "-DOUT=${_fonts_c}"
            "-DNAMES=nv2a_ovl_font_regular|nv2a_ovl_font_bold|nv2a_ovl_font_icons|nv2a_ovl_font_input"
            "-DFILES=${_fonts_arg}"
            -P "${XR_ROOT}/cmake/embed_files.cmake"
    DEPENDS ${_fonts} "${XR_ROOT}/cmake/embed_files.cmake"
    VERBATIM)

set(_vendored ${XR_TP}/microui/microui.c ${XR_SRC}/kernel/nv2a_overlay_stb.c)
set_source_files_properties(${_vendored} PROPERTIES COMPILE_OPTIONS "-w")
# A synthetic preset, as the CLI passes a game's (without the "#"s).
set_source_files_properties(${XR_SRC}/enhance/enhance_theme.c PROPERTIES
    COMPILE_DEFINITIONS "XBOXRECOMP_OVERLAY_THEME=\"E0533A,5A3020\"")
add_executable(overlay_theme_test test_main.c
    ${XR_SRC}/kernel/nv2a_overlay_theme.c
    ${XR_SRC}/enhance/enhance_theme.c
    ${XR_SRC}/enhance/recomp_cfg.c
    ${XR_SRC}/platform/recomp_env.c
    ${XR_SRC}/platform/recomp_fatal.c
    ${XR_SRC}/platform/recomp_exe_dir.c
    ${XR_SRC}/kernel/nv2a_overlay.c
    ${XR_SRC}/kernel/nv2a_overlay_ui.c
    ${XR_SRC}/kernel/nv2a_overlay_font.c
    ${XR_SRC}/kernel/nv2a_overlay_glyph.c
    ${XR_SRC}/kernel/nv2a_stats.c
    ${_vendored} "${_fonts_c}")
target_include_directories(overlay_theme_test PRIVATE ${XR_SRC}/enhance ${XR_SRC}/input
    ${XR_SRC}/kernel ${XR_SRC}/platform ${XR_SRC} ${XR_TP}/microui ${XR_TP}/stb)
target_compile_definitions(overlay_theme_test PRIVATE XBOXRECOMP_ENHANCE)
if(NOT MSVC)
    # The pins hold bytes rounded from doubles: no fused multiply-adds,
    # which arm64 clang makes by default (the runtime's file is built so
    # too, src/kernel/CMakeLists.txt).
    target_compile_options(overlay_theme_test PRIVATE -Wall -Wextra -ffp-contract=off)
endif()
target_link_libraries(overlay_theme_test PRIVATE Threads::Threads)
if(NOT WIN32)
    target_link_libraries(overlay_theme_test PRIVATE m)
endif()
enable_testing()
add_test(NAME overlay_theme COMMAND overlay_theme_test)
