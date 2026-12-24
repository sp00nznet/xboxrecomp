cmake_minimum_required(VERSION 3.20)
project(nv2a_vsh_batch_regression C)
enable_testing()
find_package(Threads REQUIRED)

# The test includes nv2a_pb_exec.c.
add_executable(nv2a-vsh-batch-test nv2a_vsh_batch_test.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-vsh-batch-test PRIVATE ../../src/kernel ../../src)
target_link_libraries(nv2a-vsh-batch-test PRIVATE Threads::Threads)
if(MSVC)
    target_compile_definitions(nv2a-vsh-batch-test PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    # The two ways are compared to the bit: no multiply and add in one.
    target_compile_options(nv2a-vsh-batch-test PRIVATE -ffp-contract=off)
    if(NOT WIN32)
        target_link_libraries(nv2a-vsh-batch-test PRIVATE m)
    endif()
endif()
add_test(NAME nv2a-vsh-batch COMMAND nv2a-vsh-batch-test)
