# touch_layout - saved touch layouts (openspec touch-layout-editor D3,
# D4, D13): the file's parse and serialiser (a byte-exact round trip), its
# refusals and states, the folder's list, rename, delete and free name, and
# enhance_touch.c's active layout, Done's save and the migration of the
# touch.layout and touch.hide keys, in a work folder under the build dir.
# The input side (touch_layout.c, touch_edit.c) is real; the actions, the
# overlay and touch.c's published config are stubs in test_main.c. Pure C:
#   cmake -S tests/touch_layout -B build/touch_layout
#   cmake --build build/touch_layout && ctest --test-dir build/touch_layout
cmake_minimum_required(VERSION 3.20)
project(touch_layout_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
add_executable(touch_layout_test
    test_main.c
    ${XR_SRC}/enhance/enhance_touch.c
    ${XR_SRC}/enhance/enhance_touch_layout.c
    ${XR_SRC}/enhance/shader_profile.c
    ${XR_SRC}/enhance/recomp_cfg.c
    ${XR_SRC}/enhance/enhance_cfg.c
    ${XR_SRC}/enhance/file_browser.c
    ${XR_SRC}/input/touch_layout.c
    ${XR_SRC}/input/touch_edit.c
    ${XR_SRC}/kernel/nv2a_present_chain.c
    ${XR_SRC}/platform/recomp_env.c
    ${XR_SRC}/platform/recomp_fatal.c
    ${XR_SRC}/platform/recomp_exe_dir.c)
target_include_directories(touch_layout_test PRIVATE ${XR_SRC}/enhance ${XR_SRC}/input
    ${XR_SRC}/platform ${XR_SRC}/kernel ${XR_SRC} ${XR_SRC}/../third_party/librashader)
target_compile_definitions(touch_layout_test PRIVATE RECOMP_ENV_HAVE_ENHANCE_KEYS
    XBOXRECOMP_ENHANCE)
if(NOT MSVC)
    target_compile_options(touch_layout_test PRIVATE -Wall -Wextra)
endif()
if(NOT WIN32)
    target_link_libraries(touch_layout_test PRIVATE m)
endif()
target_link_libraries(touch_layout_test PRIVATE ${CMAKE_DL_LIBS})
enable_testing()
foreach(_case file folder active migrate none resume)
    add_test(NAME touch_layout_${_case} COMMAND touch_layout_test ${_case}
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
# Cases share the work folder; run them one at a time.
set_tests_properties(touch_layout_file touch_layout_folder touch_layout_active
    touch_layout_migrate touch_layout_none touch_layout_resume PROPERTIES RESOURCE_LOCK touch_layout_work)
