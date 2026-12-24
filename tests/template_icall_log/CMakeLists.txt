cmake_minimum_required(VERSION 3.20)
project(template_icall_log_test C)
# The new-game template's own source file against stubs: it is copied into
# every project, so nothing else in this repository compiles it.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
add_executable(template_icall_log_test test_main.c
    ../../templates/new-game/src/recomp_manual.c)
target_link_libraries(template_icall_log_test PRIVATE Threads::Threads)
enable_testing()
# One process per case: the table under test lives as long as the process.
foreach(case one_address two_addresses null_address full_table threads)
    add_test(NAME template_icall_log_${case} COMMAND template_icall_log_test ${case})
    set_tests_properties(template_icall_log_${case} PROPERTIES TIMEOUT 60)
endforeach()
