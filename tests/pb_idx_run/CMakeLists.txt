# pb_idx_run - nv2a_pb_exec_run's ARRAY_ELEMENT16 run (nv2a_pb_exec.c): the
# walk stores a non-incrementing header's index words in one call, and must
# draw exactly what the word-by-word path draws, held merge chains included.
# Walks a hand-written pushbuffer in guest memory; no GPU backend, so it runs
# on every POSIX host.
#   cmake --build <build> --target pb_idx_run
add_executable(pb_idx_run test_main.c)
target_link_libraries(pb_idx_run PRIVATE xboxrecomp)
target_include_directories(pb_idx_run PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/d3d
    ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel)
enable_testing()
add_test(NAME pb_idx_run COMMAND pb_idx_run)
