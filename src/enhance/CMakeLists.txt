# Enhancements layer (opt-in: XBOXRECOMP_ENHANCE=ON in the root CMakeLists).
#   recomp_cfg.c   TOML-subset reader, no dependencies (C11 + libc)
#   enhance_cfg.c  the layering: env > title config.toml > config.toml >
#                  config.default.toml beside the executable > default
#   enhance.c      xbox_enhance_init: the toolkit's keys into nv2a_host_opts
#   enhance_input.c the [input] keys into src/input (keyboard and mouse),
#                  and a mod's input state and capture
#   enhance_actions.c host actions: the registry, [input.actions], the pad
#                  filter and the flip tick (enhance_actions.h)
#   mod.c          the mods: the title's table, the mod API, the frame and
#                  batch-filter dispatch, descriptors and their settings (mod.h)
#   hud_anchor.c   the HUD layer: a mod's HUD table, elements moved to the
#                  wide frame's edges (hud_anchor.h)
#   hud_capture.c  the HUD mapping capture (RECOMP_DEBUG=hud_capture,
#                  hud_capture.h)
#   mod_describe.c the descriptor dump (RECOMP_MODS_DESCRIBE=json)
#   enhance_menu.c the in-game menu (menu.enabled): items, pages, Save
#                  (enhance_menu.h)
#   enhance_display.c the display probe behind overlay.ui_fit
#   enhance_theme.c   overlay.theme and overlay.accent: the game colour
#                  theme's sources through the solver (enhance_theme.h)
#   enhance_host.c    xbox_host_is_deck, for a game's or host's defaults
#   shader_profile.c shader profiles: the profile files, the composer (one
#                  .slangp from a chain of presets; shader_profile.h)
#   shader_profile_req.c a profile as the chain's request, the start's
#                  present.profile / present.shader choice
#   shader_profile_edit.c the Shaders page's profiles: picker, chain edits,
#                  Save (shader_profile_edit.h)
#   file_browser.c the in-overlay file browser's model: roots, listing, name
#                  checks, import cap, atomic writes (file_browser.h)
#   saves_zip.c    the Saves page's zip: a stored writer, a validating
#                  reader, the manifest (saves_zip.h)
#   saves_store.c  the Saves page's file work: list, export, staged import
#                  with rollback (saves_store.h)
#   saves_sign.c   saves made under other console keys re-signed for this
#                  build by saves-signing.toml's recipes (saves_sign.h)
#   enhance_files.c the menu's import and export texts: the export marker
#                  and header, a config value as TOML (enhance_files.h)
#   shader_param_kinds.c a parameter as a toggle, a choice or a slider: the
#                  sidecar and a profile's [param_kinds] (shader_param_kinds.h)
#   file_watch.c   a file changed on disk: stat stamps and a two-poll
#                  debounce (file_watch.h)
#   placement_delta.c a placement delta file: parse, validate against the
#                  guest tables, apply and revert with a journal
#                  (placement_delta.h)
#   enhance_text.c menu text with input glyphs: {pad:} {key:} {mouse:}
#                  {act:} tokens (enhance_text.h)
#   enhance_menu_layout.c the menu's geometry for the draw, the wrap and the
#                  hit test, pure (enhance_menu_layout.h)
#   enhance_mod_status.c the mods' status panels and the latest device for
#                  glyph_name (mod API version 7, enhance_mod_status.h)
#   enhance_menu_input.c the menu's input rules: focus regions, button
#                  owners, the pad's events, pointer and tooltip thresholds,
#                  pure (enhance_menu_input.h)
#   enhance_osk.c  the on-screen keyboard for a text field on a pad: grid,
#                  model, draw and hit test (enhance_osk.h)
#   enhance_padrec.c pad recordings from the menu and the padrec.* actions,
#                  and their strip; the session is src/usb/pad_session.c
#                  (enhance_padrec.h)
#   enhance_touch.c the [touch] keys into the on-screen touch controls
#                  (src/input/touch.h), their overlay layer and menu rows
#                  (enhance_touch.h)
#   enhance_touch_layout.c the saved touch layouts' files: parse, write,
#                  list, rename (enhance_touch_layout.h)
#   enhance_tilt.c the [tilt] keys into tilt steering (src/input/tilt.h),
#                  the touch button's re-centre and the menu rows
#                  (enhance_tilt.h)
#   enhance_joy.c  [input.joy.<device>] into wheels and joysticks
#                  (src/input/joy.h): the layering and the menu's Save
#                  (enhance_joy.h)
#   enhance_prelaunch.c the launch page: the menu on its Start section
#                  before the guest starts (prelaunch.show, enhance_prelaunch.h);
#                  enhance_prelaunch_rows.c its rows and decision, pure
#   enhance_net.c  netplay (online co-op): the session at boot, the lockstep
#                  hooks, desync reports and the Netplay page (enhance_net.h)
# docs/runtime/config.md has the file format and the keys.
#
# The layer links the runtime (xbox_kernel, for nv2a_host_opts_set; xbox_apu,
# for the master volume), never
# the other way round: with the layer off the options stay zero (stock).

add_library(xbox_enhance STATIC recomp_cfg.c enhance_cfg.c enhance.c enhance_input.c
    enhance_actions.c mod.c hud_anchor.c hud_capture.c mod_describe.c enhance_menu.c
    shader_profile.c shader_profile_req.c shader_profile_edit.c file_browser.c
    shader_param_kinds.c enhance_files.c file_watch.c placement_delta.c)
target_include_directories(xbox_enhance PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(xbox_enhance PUBLIC recomp_env xbox_kernel xbox_input xbox_usb)
target_sources(xbox_enhance PRIVATE enhance_text.c enhance_menu_layout.c)
target_sources(xbox_enhance PRIVATE enhance_mod_status.c enhance_menu_input.c enhance_osk.c)
target_sources(xbox_enhance PRIVATE saves_zip.c saves_store.c saves_sign.c)
target_sources(xbox_enhance PRIVATE enhance_display.c enhance_host.c)
# overlay.theme = game (overlay-menu-rework D9). The game's reviewed
# preset, game.toml [overlay.theme] through the CLI, is built into this one
# file, so a new preset recompiles only it. Empty: the game has none.
target_sources(xbox_enhance PRIVATE enhance_theme.c)
set(XBOXRECOMP_OVERLAY_THEME "" CACHE STRING
    "The overlay's game theme preset, accent and tint: #RRGGBB,#RRGGBB (game.toml [overlay.theme])")
if(XBOXRECOMP_OVERLAY_THEME)
    if(NOT XBOXRECOMP_OVERLAY_THEME MATCHES "^#[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f],#[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]$")
        message(FATAL_ERROR "XBOXRECOMP_OVERLAY_THEME=${XBOXRECOMP_OVERLAY_THEME}: "
            "accent and tint as #RRGGBB,#RRGGBB")
    endif()
    # Without the "#": a Makefile generator would read it as a comment.
    string(REPLACE "#" "" _xr_theme "${XBOXRECOMP_OVERLAY_THEME}")
    set_source_files_properties(enhance_theme.c PROPERTIES
        COMPILE_DEFINITIONS "XBOXRECOMP_OVERLAY_THEME=\"${_xr_theme}\"")
endif()
target_sources(xbox_enhance PRIVATE enhance_padrec.c)
target_sources(xbox_enhance PRIVATE enhance_touch.c enhance_touch_layout.c enhance_tilt.c
                                    enhance_joy.c)
target_sources(xbox_enhance PRIVATE enhance_prelaunch.c enhance_prelaunch_rows.c)
# Netplay (online co-op, src/net): the session's start, the lockstep hooks,
# the reports and the Netplay page. Its handshake compares the commits the
# exe was built from: xbr_build_id rewrites a header with them at every
# build (only when they changed), the game's from the top-level source dir.
target_sources(xbox_enhance PRIVATE enhance_net.c net_occ.c)
target_link_libraries(xbox_enhance PUBLIC xbox_net)
add_custom_target(xbr_build_id
    COMMAND ${CMAKE_COMMAND} -DTOOLKIT_DIR=${PROJECT_SOURCE_DIR}
            -DGAME_DIR=${CMAKE_SOURCE_DIR}
            -DOUT=${CMAKE_CURRENT_BINARY_DIR}/xbr_build_id.h
            -P ${PROJECT_SOURCE_DIR}/cmake/build_id.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/xbr_build_id.h
    COMMENT "netplay build id"
    VERBATIM)
add_dependencies(xbox_enhance xbr_build_id)
target_include_directories(xbox_enhance PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
# audio.volume sets the APU's master gain (apu_gain.h).
target_link_libraries(xbox_enhance PUBLIC xbox_apu)
if(WIN32)
    # enhance_host.c reads the SMBIOS names from the registry.
    target_link_libraries(xbox_enhance PRIVATE advapi32)
endif()
# The saves zip's manifest names the toolkit that wrote it (overlay-saves).
target_compile_definitions(xbox_enhance PRIVATE
    XBR_TOOLKIT_VERSION="${xboxrecomp_VERSION}")
if(NOT MSVC)
    target_compile_options(xbox_enhance PRIVATE -Wall -Wextra)
endif()
