cmake_minimum_required(VERSION 3.20)
project(filemap_mach_test C)
# The Mach named-memory-entry backing for CreateFileMapping, which iOS uses
# because its sandbox refuses shm_open. Forced on here so a Mac exercises it.
if(NOT APPLE)
    message(FATAL_ERROR "This regression covers the Darwin Mach mapping path")
endif()
set(CMAKE_C_STANDARD 11)
add_executable(filemap_mach_test test_main.c ../../src/platform/win32_compat.c)
target_include_directories(filemap_mach_test PRIVATE ../../src ../../src/platform)
target_compile_definitions(filemap_mach_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(filemap_mach_test PRIVATE -Wno-format)
enable_testing()
add_test(NAME filemap_mach_test COMMAND filemap_mach_test)
