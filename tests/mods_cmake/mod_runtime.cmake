# The mod layer as a fixture game links it, for tests/mods_cmake and
# tests/mod_env_rows: the toolkit's real recomp_env target (src/platform),
# so xboxrecomp_mods() can put its env rows there as on a game, and a static
# library of the sources tests/mod_hook compiles, over it. With the
# enhancements layer on, as the toolkit sets it: RECOMP_ENV_HAVE_ENHANCE_KEYS
# and XBOXRECOMP_ENHANCE on recomp_env, PUBLIC.
#
#   include(../mods_cmake/mod_runtime.cmake)
#   mods_fixture_runtime(modrt)        # then link modrt, call xboxrecomp_mods()

set(XR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
get_filename_component(XR_ROOT "${XR_ROOT}" ABSOLUTE)
set(XR_SRC ${XR_ROOT}/src)

function(mods_fixture_runtime lib)
    if(NOT TARGET recomp_env)
        add_subdirectory(${XR_SRC}/platform platform)
        target_compile_definitions(recomp_env PUBLIC RECOMP_ENV_HAVE_ENHANCE_KEYS
            XBOXRECOMP_ENHANCE)
    endif()
    add_library(${lib} STATIC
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
        # mod.c gives mods tilt steering's re-centre and gate (API v15).
        ${XR_SRC}/input/tilt.c
        # mod.c gives mods the wheel (api->wheel_read, ffb_set: v17).
        ${XR_SRC}/input/joy.c
        ${XR_SRC}/input/ffb.c
        ${XR_ROOT}/tests/pad_session/padrec_stub.c
        ${XR_ROOT}/tests/enhance_net_stub.c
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
        ${XR_ROOT}/tests/mods_cmake/game_stubs.c)
    target_include_directories(${lib} PUBLIC ${XR_SRC}/enhance ${XR_SRC}/usb ${XR_SRC}/platform
        ${XR_SRC}/input ${XR_SRC}/kernel ${XR_SRC}/d3d ${XR_SRC}
        ${XR_ROOT}/third_party/librashader ${XR_ROOT}/tests/mods_cmake)
    target_link_libraries(${lib} PUBLIC recomp_env ${CMAKE_DL_LIBS})
    if(NOT WIN32)
        target_link_libraries(${lib} PUBLIC m)
    endif()
endfunction()
