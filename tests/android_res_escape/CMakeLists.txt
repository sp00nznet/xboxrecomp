cmake_minimum_required(VERSION 3.20)
project(android_res_escape_test NONE)
# The APK label's escaping for strings.xml (cmake/android/res_escape.cmake),
# checked by a CMake script: no NDK or SDK needed, so it runs on any host.
enable_testing()
add_test(NAME android_res_escape_test
         COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/check.cmake)
