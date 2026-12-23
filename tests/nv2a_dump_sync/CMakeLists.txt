cmake_minimum_required(VERSION 3.20)
project(nv2a_dump_sync_regression C)
enable_testing()
add_executable(nv2a-dump-sync-test nv2a_dump_sync_test.c
    ../nv2a_ffp_backend/nv2a_backend_fixture.c
    ../../src/kernel/nv2a_pb_exec.c
    ../../src/kernel/nv2a_vsh_interp.c
    ../../src/kernel/nv2a_combiner.c
    ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(nv2a-dump-sync-test PRIVATE
    ../nv2a_ffp_backend ../../src/kernel ../../src)
if(MSVC)
    target_compile_definitions(nv2a-dump-sync-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-dump-sync-test PRIVATE m pthread)
endif()
# Dumps outside a flip (after a draw, the report's) read the back end's surface back first;
# without RECOMP_FB_DUMP a report asks for no read back.
add_test(NAME nv2a-dump-sync COMMAND nv2a-dump-sync-test
         "${CMAKE_CURRENT_BINARY_DIR}/nv2a-dump-sync-")
set_tests_properties(nv2a-dump-sync PROPERTIES ENVIRONMENT
    "RECOMP_FB_DUMP=${CMAKE_CURRENT_BINARY_DIR}/nv2a-dump-sync-")
add_test(NAME nv2a-dump-sync-nodump COMMAND nv2a-dump-sync-test nodump)
