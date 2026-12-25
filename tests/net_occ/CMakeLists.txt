cmake_minimum_required(VERSION 3.20)
project(net_occ_test C)
# The visibility rule of a netplay session whose players draw at different
# render scales (src/enhance/net_occ.c), and its debug keys. One
# process per case: the module's state lasts the run, as in the game.
set(CMAKE_C_STANDARD 11)
set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
add_executable(net_occ_test test_main.c ${XR_SRC}/enhance/net_occ.c
    ${XR_SRC}/kernel/nv2a_backend_common.c ${XR_SRC}/kernel/nv2a_tex_pack.c
    ${XR_SRC}/platform/recomp_env.c ${XR_SRC}/platform/recomp_fatal.c)
target_include_directories(net_occ_test PRIVATE ${XR_SRC}/enhance ${XR_SRC}/platform
    ${XR_SRC}/kernel ${XR_SRC}/d3d)
if(NOT MSVC)
    target_compile_options(net_occ_test PRIVATE -Wall -Wextra)
endif()
if(NOT WIN32)
    target_link_libraries(net_occ_test PRIVATE m)
endif()
enable_testing()
add_test(NAME net_occ_plain COMMAND net_occ_test plain)
add_test(NAME net_occ_off COMMAND net_occ_test off)
add_test(NAME net_occ_hidden COMMAND net_occ_test hidden)
add_test(NAME net_occ_log COMMAND net_occ_test log ${CMAKE_CURRENT_BINARY_DIR}/occ.log)
set_tests_properties(net_occ_off PROPERTIES ENVIRONMENT "RECOMP_DEBUG=occ_fixed=off")
set_tests_properties(net_occ_hidden PROPERTIES ENVIRONMENT "RECOMP_DEBUG=occ_fixed=hidden")
set_tests_properties(net_occ_log PROPERTIES
    ENVIRONMENT "RECOMP_DEBUG=occ_log=${CMAKE_CURRENT_BINARY_DIR}/occ.log")
