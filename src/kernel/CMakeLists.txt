cmake_minimum_required(VERSION 3.20)

# Xbox Kernel Replacement Layer
# Replaces 147 Xbox kernel imports with Win32 equivalents.
# Memory layout, file I/O, threading, synchronization, crypto, HAL.

set(KERNEL_SOURCES
    kernel_path.c
    kernel_pool.c
    kernel_rtl.c
    kernel_memory.c
    kernel_file.c
    file_read_filter.c
    kernel_ramfs.c
    kernel_missing.c
    kernel_thread.c
    kernel_suspend_trace.c
    kernel_user_apc.c
    kernel_sync.c
    kernel_hal.c
    kernel_prof.c
    kernel_pacing.c
    guest_time.c
    portable_math.c
    guest_state_hash.c
    kernel_guest_cpu.c
    kernel_guest_det.c
    kernel_reset_probe.c
    kernel_guest_unwind.c
    kernel_xbox.c
    kernel_keys.c
    kernel_language.c
    kernel_ob.c
    kernel_io.c
    kernel_crypto.c
    kernel_thunks.c
    kernel_bridge.c
    xbox_memory_layout.c
    xbe_sections.c
    guest_vmem.c
    icall_feedback.c
    recomp_trace.c
    recomp_store_trace.c
    recomp_hook.c
    recomp_hook_run.c
    recomp_guest_call.c
    recomp_diff.c
    nv2a_pb_scan.c
    nv2a_pb_exec.c
    nv2a_pb_cost.c
    nv2a_census.c
    nv2a_flip_hold.c
    nv2a_kick_wake.c
    nv2a_pipe_sync.c
    nv2a_pipe_track.c
    nv2a_backend_common.c
    nv2a_opts_at.c
    nv2a_aspect.c
    nv2a_view.c
    nv2a_scene_ao.c
    nv2a_2d.c
    nv2a_tex_pack.c
    nv2a_host_image.c
    nv2a_glyph_pages.c
    nv2a_xbr.c
    nv2a_tex_dump.c
    nv2a_vsh_cpu.c
    nv2a_vsh_ff.c
    nv2a_vsh_cdump.c
    nv2a_fb_ring.c
    nv2a_combiner.c
)

# The enhancements overlay (stats strip, toasts, the menu; enhance-menu-
# preview R2, R7, R8): microui and stb_truetype vendored unmodified in
# third_party/, built with their own warnings off, and the Atkinson
# Hyperlegible Regular and Bold TTFs (Bold: the display face of the
# menu's title and section headers, overlay-menu-rework D8) embedded as C
# arrays at build time, with the Lucide icon subset and the input-glyph
# font beside them (overlay-revamp D7, D8). Only XBOXRECOMP_ENHANCE builds
# carry any of it.
if(XBOXRECOMP_ENHANCE)
    get_filename_component(_xr_root "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
    set(_xr_tp "${_xr_root}/third_party")
    set(_ovl_fonts
        "${_xr_tp}/fonts/atkinson-hyperlegible/AtkinsonHyperlegible-Regular.ttf"
        "${_xr_tp}/fonts/atkinson-hyperlegible/AtkinsonHyperlegible-Bold.ttf"
        "${_xr_tp}/lucide/lucide-subset.ttf"
        "${_xr_tp}/kenney-input/xbr-input.ttf")
    # The size gate of 3B.1: the embedded faces stay under 0.7 MB.
    set(_ovl_font_bytes 0)
    foreach(_f IN LISTS _ovl_fonts)
        file(SIZE "${_f}" _sz)
        math(EXPR _ovl_font_bytes "${_ovl_font_bytes} + ${_sz}")
    endforeach()
    if(_ovl_font_bytes GREATER_EQUAL 716800)
        message(FATAL_ERROR "overlay fonts: ${_ovl_font_bytes} bytes, over the 0.7 MB cap")
    endif()
    set(_ovl_fonts_c "${CMAKE_CURRENT_BINARY_DIR}/nv2a_overlay_fonts.c")
    # "|" between list items: a ";" would split the command's argument.
    string(REPLACE ";" "|" _ovl_fonts_arg "${_ovl_fonts}")
    set(_ovl_font_names "nv2a_ovl_font_regular|nv2a_ovl_font_bold|nv2a_ovl_font_icons|nv2a_ovl_font_input")
    # The names and files as a dependency: Ninja reruns the command when its
    # line changes, the Xcode generator does not, and a face added from git
    # is older than the existing output (an iOS tree then failed to link
    # nv2a_ovl_font_bold). file(CONFIGURE) rewrites it only on a change.
    set(_ovl_fonts_list "${CMAKE_CURRENT_BINARY_DIR}/nv2a_overlay_fonts.list")
    file(CONFIGURE OUTPUT "${_ovl_fonts_list}"
        CONTENT "${_ovl_font_names}\n${_ovl_fonts_arg}\n" @ONLY)
    add_custom_command(
        OUTPUT "${_ovl_fonts_c}"
        COMMAND ${CMAKE_COMMAND} "-DOUT=${_ovl_fonts_c}"
                "-DNAMES=${_ovl_font_names}"
                "-DFILES=${_ovl_fonts_arg}"
                -P "${_xr_root}/cmake/embed_files.cmake"
        DEPENDS ${_ovl_fonts} "${_xr_root}/cmake/embed_files.cmake" "${_ovl_fonts_list}"
        COMMENT "Embedding the overlay fonts"
        VERBATIM)
    set(_ovl_vendored "${_xr_tp}/microui/microui.c"
                      "${CMAKE_CURRENT_SOURCE_DIR}/nv2a_overlay_stb.c")
    set_source_files_properties(${_ovl_vendored} PROPERTIES
        COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/w,-w>")
    # The game theme's solver rounds doubles to bytes that the overlay_theme
    # ctest and the CLI's Python mirror pin: no fused multiply-adds, which
    # arm64 clang makes by default and x86 compilers do not.
    set_source_files_properties(nv2a_overlay_theme.c PROPERTIES
        COMPILE_OPTIONS "$<$<NOT:$<C_COMPILER_ID:MSVC>>:-ffp-contract=off>")
    list(APPEND KERNEL_SOURCES
        nv2a_overlay.c
        nv2a_overlay_ui.c
        nv2a_overlay_theme.c
        nv2a_overlay_font.c
        nv2a_overlay_glyph.c
        nv2a_overlay_touch.c
        nv2a_stats.c
        nv2a_present_chain.c
        nv2a_dbg_draw.c
        ${_ovl_vendored}
        "${_ovl_fonts_c}")
endif()

add_library(xbox_kernel STATIC ${KERNEL_SOURCES})

# The languages the game ships (kernel_language.h), from its game.toml
# [system] languages through the CLI: the menu offers only these, and
# system.language refuses any other. On kernel_language.c alone, so a new
# list recompiles one file. Empty: the game declares none.
set(XBOXRECOMP_LANGUAGES "" CACHE STRING
    "Languages the game ships, a comma list of en ja de fr es it ko zh pt (game.toml [system] languages)")
if(XBOXRECOMP_LANGUAGES)
    string(REPLACE "," ";" _xr_langs "${XBOXRECOMP_LANGUAGES}")
    foreach(_l IN LISTS _xr_langs)
        if(NOT _l MATCHES "^(en|ja|de|fr|es|it|ko|zh|pt)$")
            message(FATAL_ERROR "XBOXRECOMP_LANGUAGES=${XBOXRECOMP_LANGUAGES}: '${_l}' "
                "is not one of en ja de fr es it ko zh pt")
        endif()
    endforeach()
    set_source_files_properties(kernel_language.c PROPERTIES
        COMPILE_DEFINITIONS "XBOXRECOMP_LANGUAGES=\"${XBOXRECOMP_LANGUAGES}\"")
endif()
if(XBOXRECOMP_ENHANCE)
    target_include_directories(xbox_kernel PUBLIC "${_xr_tp}/microui" "${_xr_tp}/stb"
                                                  "${_xr_tp}/librashader")
    # present.shader loads librashader at run time (nv2a_present_chain.c).
    target_link_libraries(xbox_kernel PRIVATE ${CMAKE_DL_LIBS})
endif()

# See src/platform/CMakeLists.txt: resolve src/ relative to this file, not via
# CMAKE_SOURCE_DIR, which is the consuming project's root under add_subdirectory().
get_filename_component(XBOXRECOMP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

target_include_directories(xbox_kernel PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${XBOXRECOMP_SRC_DIR}
)
# The store trace's runtime includes the header the lifter puts in gen/, so
# the two cannot drift; only that file sees templates/runtime.
set_source_files_properties(recomp_store_trace.c PROPERTIES
    INCLUDE_DIRECTORIES "${XBOXRECOMP_SRC_DIR}/../templates/runtime;${XBOXRECOMP_SRC_DIR}/platform")
# The portable transcendentals (RECOMP_PORTABLE_MATH, recomp_types.h) must
# give the same bits on every host: no fused multiply-adds, which arm64
# clang makes by default (MSVC's /fp:precise default makes none), and the
# vendored musl sources are not ours to warn about.
set(_xr_musl "${XBOXRECOMP_SRC_DIR}/../third_party/musl-math/src")
set(XBOXRECOMP_MUSL_MATH_SOURCES
    ${_xr_musl}/__rem_pio2_large.c ${_xr_musl}/__rem_pio2.c ${_xr_musl}/__sin.c
    ${_xr_musl}/__cos.c ${_xr_musl}/__tan.c ${_xr_musl}/sin.c ${_xr_musl}/cos.c
    ${_xr_musl}/tan.c ${_xr_musl}/atan.c ${_xr_musl}/atan2.c ${_xr_musl}/log2_data.c
    ${_xr_musl}/log2.c ${_xr_musl}/log1p.c ${_xr_musl}/expm1.c
    CACHE INTERNAL "musl's transcendentals behind RECOMP_PORTABLE_MATH")
target_sources(xbox_kernel PRIVATE ${XBOXRECOMP_MUSL_MATH_SOURCES})
set_source_files_properties(${XBOXRECOMP_MUSL_MATH_SOURCES} PROPERTIES
    INCLUDE_DIRECTORIES "${_xr_musl}"
    COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/fp:precise;/w,-ffp-contract=off;-w>")
set_source_files_properties(portable_math.c PROPERTIES
    INCLUDE_DIRECTORIES "${XBOXRECOMP_SRC_DIR}/../templates/runtime;${XBOXRECOMP_SRC_DIR}/platform"
    COMPILE_DEFINITIONS RECOMP_PORTABLE_MATH
    COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/fp:precise,-ffp-contract=off>")

if(WIN32)
    # platform is an INTERFACE target on Windows: it contributes the src/
    # include path that "platform/xbox_winnt.h" resolves against.
    target_link_libraries(xbox_kernel PUBLIC platform kernel32 bcrypt)
elseif(XBOXRECOMP_MOBILE)
    # No toolkit source includes openssl/: iOS and Android, which have no
    # OpenSSL to link, go without. Dropping the stale link on the other
    # POSIX hosts is a follow-up (their package lists change with it).
    target_link_libraries(xbox_kernel PUBLIC platform)
else()
    # Linux: platform layer (POSIX host primitives) + OpenSSL for crypto.
    find_package(OpenSSL REQUIRED)
    target_link_libraries(xbox_kernel PUBLIC platform OpenSSL::Crypto)
endif()

# The watchdog finalises the APU's WAV dump before _exit (apu_wav_close_nowait).
# Link-only, so xbox_apu follows xbox_kernel on the link line.
target_link_libraries(xbox_kernel PRIVATE xbox_apu)
# The trapped-MMIO dispatch (xbox_PosixMmioFault, xbox_VehMmioFault) routes
# to the APU and to the USB OHCI model.
target_link_libraries(xbox_kernel PRIVATE xbox_usb)

if(MSVC)
    target_compile_options(xbox_kernel PRIVATE /W4 /WX- /O2 /GS- /Gy)
    target_compile_definitions(xbox_kernel PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(xbox_kernel PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()

# The trapped-MMIO dispatch (xbox_VehMmioFault, xbox_PosixMmioFault) routes
# to the APU and the USB OHCI models. Link-only: both already call back into
# the kernel, and CMake repeats static libraries in such a cycle.
target_link_libraries(xbox_kernel PRIVATE xbox_apu xbox_usb)

target_compile_definitions(xbox_kernel PRIVATE $<$<CONFIG:Debug>:_DEBUG>)
