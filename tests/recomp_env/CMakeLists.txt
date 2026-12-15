cmake_minimum_required(VERSION 3.20)
project(recomp_env_test C)
# The recomp.env loader on its own: it needs nothing else from the runtime.
set(CMAKE_C_STANDARD 11)
add_executable(recomp_env_test test_main.c ../../src/kernel/recomp_env.c)
target_include_directories(recomp_env_test PRIVATE ../../src/kernel)
enable_testing()
add_test(NAME recomp_env_test COMMAND recomp_env_test)
