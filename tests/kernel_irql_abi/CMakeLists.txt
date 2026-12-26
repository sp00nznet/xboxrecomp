cmake_minimum_required(VERSION 3.20)
project(kernel_irql_abi_test C)
set(CMAKE_C_STANDARD 11)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(kernel_irql_abi_test test_main.c)
target_include_directories(kernel_irql_abi_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_irql_abi_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_irql_abi_test COMMAND kernel_irql_abi_test)
# lower_raises_case checks the gated rule: a KfLowerIrql that raises is left
# uncounted only while the one-CPU DISPATCH gate is on (xbox_KfLowerIrql).
# With the gate off, the default on every host, the raise is counted by
# design, so each test sets the gate rather than assume a title's config:
# the first checks the uncounted lower, the second the counted one.
set_tests_properties(kernel_irql_abi_test PROPERTIES
                     ENVIRONMENT "RECOMP_DISPATCH_GATE=1")
add_test(NAME kernel_irql_abi_gate_off_test COMMAND kernel_irql_abi_test gate-off)
set_tests_properties(kernel_irql_abi_gate_off_test PROPERTIES
                     ENVIRONMENT "RECOMP_DISPATCH_GATE=0")
