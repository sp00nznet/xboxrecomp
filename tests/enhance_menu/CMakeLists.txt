# enhance_menu - the in-game menu (src/enhance/enhance_menu.c) as a title
# runs it, through xbox_enhance_init and xbox_InputGetState against a fake
# input backend with its own clock, drawn by the real overlay: navigation,
# the neutral pad, a Mods toggle through on_enable at xbox_mod_frame, the
# Controls capture and its refusals, Save of an action binding and of an
# item (config.toml holds only the changed keys), the Mouse group, the
# pack's miss snapshot, the Shaders page's parameter rows and their Save,
# and each page's draw list at 1080 lines against a
# pinned checksum. Pure C, no device:
#   cmake -S tests/enhance_menu -B build/enhance_menu
#   cmake --build build/enhance_menu && ctest --test-dir build/enhance_menu
# MENU_REF_OUT=<dir> also writes the menu in both sizes, rail unfocused and
# focused, at 1080p, 720p and a narrow 600x800, as PPM from the CPU reference
# raster: the pictures to review before pinning new sums.
cmake_minimum_required(VERSION 3.20)
project(enhance_menu_test C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XR_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
set(XR_SRC ${XR_ROOT}/src)
set(XR_TP ${XR_ROOT}/third_party)
set(_fonts "${XR_TP}/fonts/atkinson-hyperlegible/AtkinsonHyperlegible-Regular.ttf"
           "${XR_TP}/fonts/atkinson-hyperlegible/AtkinsonHyperlegible-Bold.ttf"
           "${XR_TP}/lucide/lucide-subset.ttf" "${XR_TP}/kenney-input/xbr-input.ttf")
string(REPLACE ";" "|" _fonts_arg "${_fonts}")
set(_fonts_c "${CMAKE_CURRENT_BINARY_DIR}/nv2a_overlay_fonts.c")
add_custom_command(
    OUTPUT "${_fonts_c}"
    COMMAND ${CMAKE_COMMAND} "-DOUT=${_fonts_c}"
            "-DNAMES=nv2a_ovl_font_regular|nv2a_ovl_font_bold|nv2a_ovl_font_icons|nv2a_ovl_font_input"
            "-DFILES=${_fonts_arg}"
            -P "${XR_ROOT}/cmake/embed_files.cmake"
    DEPENDS ${_fonts} "${XR_ROOT}/cmake/embed_files.cmake"
    VERBATIM)

set(_vendored ${XR_TP}/microui/microui.c ${XR_SRC}/kernel/nv2a_overlay_stb.c)
set_source_files_properties(${_vendored} PROPERTIES COMPILE_OPTIONS "-w")
if(NOT MSVC)
    # the saves re-sign's HMAC (kernel_crypto.c): its comment banners nest
    set_source_files_properties(${XR_SRC}/kernel/kernel_crypto.c PROPERTIES
        COMPILE_OPTIONS "-Wno-comment")
endif()
add_executable(enhance_menu_test
    test_main.c
    ${XR_SRC}/enhance/recomp_cfg.c
    ${XR_SRC}/enhance/enhance_cfg.c
    ${XR_SRC}/enhance/enhance.c
    ${XR_SRC}/apu/apu_gain.c
    ${XR_SRC}/kernel/nv2a_scene_ao.c
    ${XR_SRC}/kernel/nv2a_present_chain.c
    ${XR_SRC}/kernel/nv2a_dbg_draw.c
    ${XR_SRC}/enhance/shader_profile.c
    ${XR_SRC}/enhance/shader_profile_req.c
    ${XR_SRC}/enhance/shader_profile_edit.c
    ${XR_SRC}/enhance/shader_param_kinds.c
    ${XR_SRC}/enhance/file_watch.c
    ${XR_SRC}/enhance/enhance_input.c
    ${XR_SRC}/enhance/enhance_actions.c
    ${XR_SRC}/enhance/enhance_menu.c
    # The Render page's overlay.theme row resolves and sets the theme.
    ${XR_SRC}/enhance/enhance_theme.c
    ${XR_SRC}/kernel/nv2a_overlay_theme.c
    ${XR_SRC}/enhance/enhance_files.c
    ${XR_SRC}/enhance/file_browser.c
    ${XR_SRC}/enhance/saves_zip.c
    ${XR_SRC}/enhance/saves_store.c
    ${XR_SRC}/enhance/saves_sign.c
    ${XR_SRC}/kernel/kernel_crypto.c
    ${XR_ROOT}/tests/saves_keys/crypto_stubs.c
    ${XR_SRC}/enhance/enhance_menu_layout.c
    ${XR_SRC}/enhance/enhance_menu_input.c
    ${XR_SRC}/enhance/enhance_osk.c
    ${XR_SRC}/enhance/enhance_text.c
    ${XR_SRC}/enhance/enhance_mod_status.c
    ${XR_SRC}/enhance/mod.c
    # mod.c gives mods tilt steering's re-centre (api->tilt_recentre).
    ${XR_SRC}/input/tilt.c
    # The Controls page's wheels and joysticks (input-wheel).
    ${XR_SRC}/input/joy.c
    ${XR_SRC}/input/ffb.c
    ${XR_SRC}/input/ffb_rec.c
    ${XR_SRC}/input/ffb_host.c
    ${XR_SRC}/enhance/enhance_padrec.c
    # The touch controls' keys, model and layer (the Controls page rows).
    ${XR_SRC}/enhance/enhance_touch.c
    ${XR_SRC}/enhance/enhance_touch_layout.c
    ${XR_SRC}/enhance/enhance_tilt.c
    ${XR_SRC}/enhance/enhance_joy.c
    # The launch page (enhance_prelaunch.h): xbox_enhance_init reads its key.
    ${XR_SRC}/enhance/enhance_prelaunch.c
    ${XR_SRC}/enhance/enhance_prelaunch_rows.c
    ${XR_SRC}/input/touch.c
    ${XR_SRC}/input/touch_layout.c
    ${XR_SRC}/input/touch_edit.c
    ${XR_SRC}/kernel/nv2a_overlay_touch.c
    # The pad session's menu side, without a pad (mod.c asks padrec_playing).
    ${XR_ROOT}/tests/pad_session/padrec_stub.c
    ${XR_ROOT}/tests/enhance_net_stub.c
    # The import's check and a rename's header (pad_file_check).
    ${XR_SRC}/usb/pad_header.c
    ${XR_SRC}/usb/pad_script.c
    ${XR_SRC}/enhance/hud_anchor.c
    ${XR_SRC}/enhance/hud_capture.c
    ${XR_SRC}/kernel/recomp_hook.c
    ${XR_SRC}/enhance/mod_describe.c
    ${XR_SRC}/input/input_core.c
    ${XR_SRC}/input/pad_map.c
    ${XR_SRC}/input/keyboard.c
    ${XR_SRC}/input/mouse.c
    ${XR_SRC}/input/pointer.c
    ${XR_SRC}/input/host_open.c
    ${XR_SRC}/input/text_input.c
    ${XR_SRC}/input/input_names.c
    ${XR_SRC}/input/input_map.c
    ${XR_SRC}/input/kbm_script.c
    ${XR_SRC}/kernel/nv2a_backend_common.c
    ${XR_SRC}/kernel/nv2a_tex_pack.c
    ${XR_SRC}/kernel/nv2a_host_image.c
    ${XR_SRC}/kernel/file_read_filter.c
    ${XR_SRC}/kernel/nv2a_glyph_pages.c
    ${XR_SRC}/kernel/nv2a_xbr.c
    ${XR_SRC}/kernel/nv2a_overlay.c
    ${XR_SRC}/kernel/nv2a_overlay_ui.c
    ${XR_SRC}/enhance/enhance_host.c
    ${XR_SRC}/kernel/nv2a_overlay_font.c
    ${XR_SRC}/kernel/nv2a_overlay_glyph.c
    ${XR_SRC}/kernel/nv2a_overlay_ref.c
    ${XR_SRC}/kernel/nv2a_stats.c
    ${XR_SRC}/platform/recomp_env.c
    ${XR_SRC}/platform/pb_backend.c
    ${XR_SRC}/platform/recomp_fatal.c
    ${XR_SRC}/platform/recomp_exe_dir.c
    ${XR_SRC}/platform/recomp_exit_hook.c
    ${_vendored} "${_fonts_c}")
target_include_directories(enhance_menu_test PRIVATE ${XR_SRC}/enhance ${XR_SRC}/usb ${XR_SRC}/platform
    ${XR_SRC}/input ${XR_SRC}/kernel ${XR_SRC}/d3d ${XR_SRC} ${XR_TP}/microui ${XR_TP}/stb ${XR_SRC}/../third_party/librashader)
target_compile_definitions(enhance_menu_test PRIVATE RECOMP_ENV_HAVE_ENHANCE_KEYS
    XBOXRECOMP_ENHANCE)
if(NOT MSVC)
    # The pinned checksums hash float positions: no fused multiply-adds,
    # which arm64 clang makes by default and x86 compilers do not.
    target_compile_options(enhance_menu_test PRIVATE -Wall -Wextra -ffp-contract=off)
endif()
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(enhance_menu_test PRIVATE m Threads::Threads)
endif()
# enhance.c sets present.shader; the chain module dlopens librashader.
target_link_libraries(enhance_menu_test PRIVATE ${CMAKE_DL_LIBS})
if(WIN32)
    # host_open.c: ShellExecuteW.
    target_link_libraries(enhance_menu_test PRIVATE shell32 ole32 bcrypt)
endif()
# A librashader stand-in with a fixed parameter table (the present_chain
# test's), for the Shaders page.
add_library(fake_lrs_params MODULE ${CMAKE_CURRENT_LIST_DIR}/../present_chain/fake_lrs.c)
target_compile_definitions(fake_lrs_params PRIVATE FAKE_ABI=2 FAKE_API=5 FAKE_PARAMS)
set_target_properties(fake_lrs_params PROPERTIES PREFIX "")
add_dependencies(enhance_menu_test fake_lrs_params)
target_compile_definitions(enhance_menu_test PRIVATE
    FAKE_LRS_PARAMS="$<TARGET_FILE:fake_lrs_params>")
enable_testing()
add_test(NAME enhance_menu COMMAND enhance_menu_test
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# The launch page's GLES rows: gles counts as built here (pb_backend.c
# alone), so RECOMP_PB_BACKEND=gles reaches the caps as on a phone.
set_source_files_properties(${XR_SRC}/platform/pb_backend.c PROPERTIES
    COMPILE_DEFINITIONS XBOXRECOMP_PB_GLES)
