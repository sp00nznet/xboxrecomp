# vstream_plan - the stream planner (nv2a_backend_common.c, gles-backend
# 5.4): the host bytes it lays out, read as a GPU reads vertex formats,
# give every vertex the float4 the CPU fetch decodes. No GPU, no guest
# memory: arrays in a local buffer.
#   cmake --build <build> --target vstream_plan
add_executable(vstream_plan test_main.c)
target_link_libraries(vstream_plan PRIVATE xboxrecomp)
target_include_directories(vstream_plan PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/d3d
    ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel)
enable_testing()
add_test(NAME vstream_plan COMMAND vstream_plan)
