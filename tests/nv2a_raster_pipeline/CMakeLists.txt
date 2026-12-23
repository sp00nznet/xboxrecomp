cmake_minimum_required(VERSION 3.20)
project(nv2a_raster_pipeline_regression C)
enable_testing()
# The job counters start 40 jobs before they wrap, and before the point where
# they would as signed numbers, so that the tests run over both.
foreach(first 0xFFFFFFD8 0x7FFFFFD8)
    set(name nv2a-raster-pipeline-${first})
    add_executable(${name} nv2a_raster_pipeline_test.c
        ../../src/kernel/nv2a_pb_exec.c
        ../../src/kernel/nv2a_vsh_interp.c
        ../../src/kernel/nv2a_combiner.c
        ../../src/kernel/nv2a_flip_hold.c)
    target_include_directories(${name} PRIVATE ../../src/kernel ../../src)
    target_compile_definitions(${name} PRIVATE NV_PIPE_FIRST_JOB=${first}u)
    if(MSVC)
        target_compile_definitions(${name} PRIVATE _CRT_SECURE_NO_WARNINGS)
    elseif(NOT WIN32)
        target_link_libraries(${name} PRIVATE m pthread)
    endif()
    add_test(NAME ${name} COMMAND ${name})
    # A thread that waits for a job that never comes would hang, not fail.
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endforeach()
