# mod_hook_cost - what a hook slot costs per call (drop-in mods task 1.10):
# ns per call for a direct call, a slot with no hook, a slot whose hook's
# mod is dormant, and a slot with a running empty hook, through the real
# mod layer (mod.c) and hook runner (recomp_hook_run.c). It prints the
# numbers and never fails on one: they depend on the host and its load. It
# fails only when a call goes the wrong way (a hook that should run does
# not). Pure C, no device:
#   cmake -S tests/mod_hook_cost -B build/mod_hook_cost
#   cmake --build build/mod_hook_cost && ctest --test-dir build/mod_hook_cost -V
cmake_minimum_required(VERSION 3.20)
project(mod_hook_cost_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XR_SRC ${CMAKE_CURRENT_LIST_DIR}/../../src)
add_executable(mod_hook_cost_test
    test_main.c
    cost_gen.c
    ${XR_SRC}/enhance/recomp_cfg.c
    ${XR_SRC}/enhance/enhance_cfg.c
    ${XR_SRC}/enhance/enhance.c
    ${XR_SRC}/apu/apu_gain.c
    ${XR_SRC}/kernel/nv2a_scene_ao.c
    ${XR_SRC}/kernel/nv2a_present_chain.c
    ${XR_SRC}/kernel/nv2a_dbg_draw.c
    ${XR_SRC}/enhance/shader_profile.c
    ${XR_SRC}/enhance/shader_profile_req.c
    ${XR_SRC}/enhance/enhance_input.c
    ${XR_SRC}/enhance/enhance_actions.c
    ${XR_SRC}/enhance/mod.c
    # mod.c gives mods tilt steering's re-centre (api->tilt_recentre).
    ${XR_SRC}/input/tilt.c
    # mod.c gives mods the wheel (api->wheel_read, ffb_set: v17).
    ${XR_SRC}/input/joy.c
    ${XR_SRC}/input/ffb.c
    # The pad session's menu side, without a pad (mod.c asks padrec_playing).
    ${XR_SRC}/../tests/pad_session/padrec_stub.c
    ${XR_SRC}/../tests/enhance_net_stub.c
    ${XR_SRC}/enhance/hud_anchor.c
    ${XR_SRC}/enhance/hud_capture.c
    ${XR_SRC}/kernel/recomp_hook.c
    ${XR_SRC}/kernel/recomp_hook_run.c
    ${XR_SRC}/enhance/mod_describe.c
    ${XR_SRC}/input/input_core.c
    ${XR_SRC}/input/pad_map.c
    ${XR_SRC}/input/keyboard.c
    ${XR_SRC}/input/mouse.c
    ${XR_SRC}/input/pointer.c
    ${XR_SRC}/input/input_names.c
    ${XR_SRC}/input/input_map.c
    ${XR_SRC}/input/kbm_script.c
    ${XR_SRC}/kernel/nv2a_backend_common.c
    ${XR_SRC}/kernel/nv2a_tex_pack.c
    ${XR_SRC}/kernel/nv2a_host_image.c
    ${XR_SRC}/kernel/file_read_filter.c
    ${XR_SRC}/kernel/nv2a_glyph_pages.c
    ${XR_SRC}/kernel/nv2a_xbr.c
    ${XR_SRC}/platform/recomp_env.c
    ${XR_SRC}/platform/recomp_fatal.c
    ${XR_SRC}/platform/recomp_exe_dir.c
    ${XR_SRC}/platform/recomp_exit_hook.c)
target_include_directories(mod_hook_cost_test PRIVATE ${XR_SRC}/enhance ${XR_SRC}/usb ${XR_SRC}/platform
    ${XR_SRC}/input ${XR_SRC}/kernel ${XR_SRC}/d3d ${XR_SRC} ${XR_SRC}/../third_party/librashader)
target_compile_definitions(mod_hook_cost_test PRIVATE RECOMP_ENV_HAVE_ENHANCE_KEYS
    XBOXRECOMP_ENHANCE)
if(NOT MSVC)
    target_compile_options(mod_hook_cost_test PRIVATE -Wall -Wextra)
endif()
if(NOT WIN32)
    target_link_libraries(mod_hook_cost_test PRIVATE m)
endif()
# enhance.c sets present.shader; the chain module dlopens librashader.
target_link_libraries(mod_hook_cost_test PRIVATE ${CMAKE_DL_LIBS})
enable_testing()
add_test(NAME mod_hook_cost COMMAND mod_hook_cost_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
