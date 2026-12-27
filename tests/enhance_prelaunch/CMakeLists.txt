# enhance_prelaunch - the launch page's rows and decision
# (src/enhance/enhance_prelaunch_rows.c), pure: which rows a backend's caps,
# a phone and touch controls show, the "not on this renderer" reason by
# key, and when the page shows. The page itself (Start game's Save, the
# first-launch marker) is in tests/enhance_menu.
#   cmake -S tests/enhance_prelaunch -B build/enhance_prelaunch
#   cmake --build build/enhance_prelaunch && ctest --test-dir build/enhance_prelaunch
cmake_minimum_required(VERSION 3.20)
project(enhance_prelaunch_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
add_executable(enhance_prelaunch_test test_main.c ${XR_SRC}/enhance/enhance_prelaunch_rows.c)
target_include_directories(enhance_prelaunch_test PRIVATE ${XR_SRC}/enhance ${XR_SRC}/platform)
if(NOT MSVC)
    target_compile_options(enhance_prelaunch_test PRIVATE -Wall -Wextra)
endif()
enable_testing()
add_test(NAME enhance_prelaunch COMMAND enhance_prelaunch_test)
