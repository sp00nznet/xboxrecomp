cmake_minimum_required(VERSION 3.20)
project(nv2a_log_writes_regression C)
enable_testing()
# The test includes nv2a_pb_exec.c, to count its writes.
add_executable(nv2a-log-writes-test nv2a_log_writes_test.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-log-writes-test PRIVATE ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-log-writes-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-log-writes-test PRIVATE m pthread)
endif()
add_test(NAME nv2a-log-writes COMMAND nv2a-log-writes-test
         "${CMAKE_CURRENT_BINARY_DIR}/nv2a-log-writes.log")
