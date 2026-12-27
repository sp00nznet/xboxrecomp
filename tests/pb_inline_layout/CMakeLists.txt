# pb_inline_layout - an INLINE_ARRAY batch's vertex layout is packed at each
# attribute's natural size (nv2a_pb_exec.c draw_inline_array): the short
# formats take two bytes a component, so Breakdown's 12-byte caption glyphs
# come out as four vertices, not three. Feeds nv2a_pb_exec_method()
# a hand-written method stream into a recording backend; no GPU, so it runs on
# every POSIX host.
#   cmake --build <build> --target pb_inline_layout
add_executable(pb_inline_layout test_main.c)
target_link_libraries(pb_inline_layout PRIVATE xboxrecomp)
target_include_directories(pb_inline_layout PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/d3d
    ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel)
enable_testing()
add_test(NAME pb_inline_layout COMMAND pb_inline_layout)
set_tests_properties(pb_inline_layout PROPERTIES ENVIRONMENT "RECOMP_DEBUG=")
