cmake_minimum_required(VERSION 3.20)
project(apu_mixdown_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_mixdown_test test_main.c)
target_include_directories(apu_mixdown_test PRIVATE ../../src ../../src/apu)
# The whole runtime: the APU delivers its interrupt and resolves physical
# addresses through the kernel.
target_link_libraries(apu_mixdown_test PRIVATE xboxrecomp)
enable_testing()
# Registered TWICE, on purpose. mcpx_apu_mixdown_all caches its getenv in a
# static, so one process can only ever exercise one arm -- and an arm that
# cannot fail is not a test. The off arm is the negative control: it must show
# the effect bins really are discarded without this change, or the on arm
# proves nothing.
# The expectation is RECOMP_-prefixed so a Proton runner that forwards only
# RECOMP_* variables into the prefix passes it on.
add_test(NAME apu_mixdown_all COMMAND apu_mixdown_test)
set_tests_properties(apu_mixdown_all PROPERTIES
                     ENVIRONMENT "RECOMP_APU_MIXDOWN_ALL=1;RECOMP_TEST_MIXDOWN_EXPECT=1")
add_test(NAME apu_mixdown_two_bins COMMAND apu_mixdown_test)
set_tests_properties(apu_mixdown_two_bins PROPERTIES
                     ENVIRONMENT "RECOMP_APU_MIXDOWN_ALL=0;RECOMP_TEST_MIXDOWN_EXPECT=0")

# RECOMP_APU_MIXDOWN_SENDS, also twice for the same reason: =0 must keep a
# centred 3D voice centred, and the default must still show the imbalance.
add_executable(apu_mixdown_sends_test test_sends.c)
target_include_directories(apu_mixdown_sends_test PRIVATE ../../src ../../src/apu)
target_link_libraries(apu_mixdown_sends_test PRIVATE xboxrecomp)
add_test(NAME apu_mixdown_sends_off COMMAND apu_mixdown_sends_test)
set_tests_properties(apu_mixdown_sends_off PROPERTIES
                     ENVIRONMENT "RECOMP_APU_MIXDOWN_SENDS=0;RECOMP_TEST_SENDS_EXPECT_BALANCED=1")
add_test(NAME apu_mixdown_sends_on COMMAND apu_mixdown_sends_test)
set_tests_properties(apu_mixdown_sends_on PROPERTIES
                     ENVIRONMENT "RECOMP_TEST_SENDS_EXPECT_BALANCED=0")
