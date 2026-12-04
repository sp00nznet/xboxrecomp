cmake_minimum_required(VERSION 3.20)
project(kernel_file_delete_log_test C)
# Cross-platform: the xbox_Nt* file functions called directly, so it covers
# the Win32 backend on Windows/Proton and the POSIX one elsewhere.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_file_delete_log_test test_main.c)
target_include_directories(kernel_file_delete_log_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_file_delete_log_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_file_delete_log_test COMMAND kernel_file_delete_log_test)
# The fork's RAM cache (on by default) backs Z:, so a delete there never
# reaches the host directory this test inspects. The log lines it checks
# belong to the on-disk path.
set_tests_properties(kernel_file_delete_log_test PROPERTIES ENVIRONMENT RECOMP_STORAGE_RAM_CACHE=0)
