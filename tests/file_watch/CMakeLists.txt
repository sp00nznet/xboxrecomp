# file_watch - stat stamps and the two-poll debounce (src/enhance/file_watch.c):
# an unchanged file reports nothing, a write reports once after it held for
# a poll, a write still moving waits, a create and a delete report, a write
# undone before the second poll reports nothing, and whole-second times fall
# back on the bytes' hash. Writes temp files in the
# build dir. Pure C:
#   cmake -S tests/file_watch -B build/file_watch
#   cmake --build build/file_watch && ctest --test-dir build/file_watch
cmake_minimum_required(VERSION 3.20)
project(file_watch_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
add_executable(file_watch_test test_main.c ${XR_SRC}/enhance/file_watch.c)
target_include_directories(file_watch_test PRIVATE ${XR_SRC}/enhance)
if(NOT MSVC)
    target_compile_options(file_watch_test PRIVATE -Wall -Wextra)
endif()
enable_testing()
add_test(NAME file_watch COMMAND file_watch_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
