cmake_minimum_required(VERSION 3.20)
project(recomp_relaunch_test C)
# The in-place restart (src/platform/recomp_relaunch.c) the Netplay page
# uses: the test relaunches itself with arguments and environment changes,
# and the second image checks it got the same arguments, the set and unset
# variables, and no descriptor of the first image's.
set(CMAKE_C_STANDARD 11)
set(P ../../src/platform)
add_executable(recomp_relaunch_test test_main.c ${P}/recomp_relaunch.c)
target_include_directories(recomp_relaunch_test PRIVATE ${P} ../../src)
enable_testing()
add_test(NAME recomp_relaunch_test COMMAND recomp_relaunch_test first "two words")
