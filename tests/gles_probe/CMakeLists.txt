# gles_probe - what the host's EGL + OpenGL ES 3.x driver offers (gles-backend
# P0): version, renderer, the full extension list, the limits the backend
# sizes itself by, and whether a surfaceless context works. EGL and GLES are
# dlopen()ed, so it builds everywhere and exits 77 (skip) on a host with no
# EGL, such as the Mac. tests/android_device.sh runs it on a phone. On Mesa
# with no display server (an ssh session), set EGL_PLATFORM=surfaceless, and
# LIBGL_ALWAYS_SOFTWARE=1 for llvmpipe.
#   cmake -S tests/gles_probe -B build/gles_probe
#   cmake --build build/gles_probe && ./build/gles_probe/gles_probe
cmake_minimum_required(VERSION 3.20)
project(gles_probe C)
if(WIN32)
    message(FATAL_ERROR "gles_probe needs dlopen (POSIX hosts and Android)")
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_executable(gles_probe gles_probe.c)
target_compile_options(gles_probe PRIVATE -Wall -Wextra)
target_link_libraries(gles_probe PRIVATE ${CMAKE_DL_LIBS})
enable_testing()
add_test(NAME gles_probe COMMAND gles_probe)
set_tests_properties(gles_probe PROPERTIES SKIP_RETURN_CODE 77)
