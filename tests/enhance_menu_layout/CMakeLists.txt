# enhance_menu_layout - the in-game menu's geometry (src/enhance/
# enhance_menu_layout.c, overlay-menu-rework D1-D4, D12) at the D12 output
# sizes, ui scales, size modes, rail focus and hint modes: the grid, the
# rules that keep help off the rows, the rail's width, one baseline per row,
# glyph boxes inside their lines, paragraph heights, the Deck's rail, rows
# and footer, the hit test and the dialog. The line boxes and the text
# widths come from the real Atkinson Hyperlegible face through the overlay's
# role rules (src/kernel/nv2a_overlay_role.h). Standalone:
#   cmake -S tests/enhance_menu_layout -B build/enhance_menu_layout
#   cmake --build build/enhance_menu_layout && ctest --test-dir build/enhance_menu_layout
cmake_minimum_required(VERSION 3.20)
project(enhance_menu_layout_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(XR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
add_executable(enhance_menu_layout_test test_main.c
    ${XR_ROOT}/src/enhance/enhance_menu_layout.c)
target_include_directories(enhance_menu_layout_test PRIVATE
    ${XR_ROOT}/src/enhance ${XR_ROOT}/src/kernel ${XR_ROOT}/third_party/stb)
target_compile_definitions(enhance_menu_layout_test PRIVATE
    "FONT_REGULAR=\"${XR_ROOT}/third_party/fonts/atkinson-hyperlegible/AtkinsonHyperlegible-Regular.ttf\"")
if(NOT MSVC)
    target_compile_options(enhance_menu_layout_test PRIVATE -Wall -Wextra)
    # stb_truetype's implementation is vendored: its warnings are not ours
    set_source_files_properties(test_main.c PROPERTIES COMPILE_OPTIONS "-Wno-unused-function")
    find_library(MATH_LIB m)
    if(MATH_LIB)
        target_link_libraries(enhance_menu_layout_test PRIVATE ${MATH_LIB})
    endif()
endif()
enable_testing()
add_test(NAME enhance_menu_layout COMMAND enhance_menu_layout_test)
