# placement_delta - the placement delta reader (src/enhance/placement_delta.c):
# a move, a remove and an add by clone on a made-up memory image (two sets,
# headers and records, an arena); a bad hash refuses its row alone, a wrong
# release refuses the file, a newer version and another format are not
# read, an unknown key is a warning, the cap and a shared pool cap, a row
# with no set or a loose check, a full arena; revert restores the image
# byte for byte, and a second apply after it gives the same bytes; the
# Godot plugin's saved output parses and validates; nan, inf and values
# past FLT_MAX are refused, and a check is exactly 8 hex digits.
# No game data. Pure C:
#   cmake -S tests/placement_delta -B build/placement_delta
#   cmake --build build/placement_delta && ctest --test-dir build/placement_delta
cmake_minimum_required(VERSION 3.20)
project(placement_delta_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
add_executable(placement_delta_test
    test_main.c
    ${XR_SRC}/enhance/placement_delta.c
    ${XR_SRC}/enhance/recomp_cfg.c)
target_include_directories(placement_delta_test PRIVATE ${XR_SRC}/enhance)
if(NOT MSVC)
    target_compile_options(placement_delta_test PRIVATE -Wall -Wextra)
endif()
if(NOT WIN32)
    target_link_libraries(placement_delta_test PRIVATE m)
endif()
enable_testing()
add_test(NAME placement_delta COMMAND placement_delta_test)
