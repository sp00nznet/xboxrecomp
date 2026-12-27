cmake_minimum_required(VERSION 3.20)
project(xboxrecomp VERSION 0.14.0 LANGUAGES C)

# Xbox Static Recompilation Runtime Library
# Provides link-time libraries for statically recompiled Xbox games.
# Pattern: extract emulator subsystems (xemu) into reusable static libraries.
#
# Libraries:
#   xbox_kernel    - Xbox kernel replacement layer (147 imports → Win32)
#   xbox_d3d8      - D3D8 → D3D11 graphics compatibility
#   xbox_dsound    - DirectSound → software mixer compatibility
#   xbox_input     - Xbox gamepad → XInput compatibility
#   xbox_apu       - MCPX APU audio emulation (extracted from xemu)
#   xbox_nv2a      - NV2A GPU emulation (extracted from xemu)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# macOS: the Metal render backend (src/d3d/nv2a_pb_metal.m) is Objective-C.
if(APPLE)
    enable_language(OBJC)
endif()

# The mobile hosts (iOS and iPadOS, Android): no OpenGL desktop layer, no
# pkg-config, no OpenSSL, and an app entry of the toolkit's own instead of
# the title's main. One name, so each exclusion says what it means.
if(IOS OR ANDROID)
    set(XBOXRECOMP_MOBILE ON)
else()
    set(XBOXRECOMP_MOBILE OFF)
endif()

# Common definitions for all targets
add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

# Option to build examples

# The umbrella target the game links (filled in below): made first so the
# reproducible-build flags reach the libraries and, through it, the game.
add_library(xboxrecomp INTERFACE)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/reproducible.cmake)
xboxrecomp_reproducible(xboxrecomp ${CMAKE_CURRENT_SOURCE_DIR})

# No floating-point contraction anywhere guest state is computed: arm64
# clang fuses a*b+c into one rounding by default, x86-64 compilers never do
# without -mfma, so the same lifted code gave a Mac and a PC different bits.
# Input lockstep (online co-op) and cross-host replays need them equal. On
# the toolkit's libraries (directory scope, before their add_subdirectory)
# and, through the interface target, on the game and its generated code. No
# change on x86-64; MSVC's /fp:precise default contracts nothing.
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-ffp-contract=off>")
    target_compile_options(xboxrecomp INTERFACE
        "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-ffp-contract=off>")
endif()

# ── Runtime Libraries ─────────────────────────────────────────

# Platform: Win32/NT type vocabulary + POSIX implementation of generic
# Win32 host primitives. Carries no Xbox semantics; provides the foundation
# the kernel HLE and the graphics/audio/input layers build on.
add_subdirectory(src/platform)

# Enhancements (render scale, aspect, frame pacing, mods) and their config
# files, config.toml over config.default.toml. Opt-in: off by default; a
# title turns it on and calls it.
# ON adds the xbox_enhance library and the layer's RECOMP_* config keys
# (recomp_env.h, RECOMP_ENV_HAVE_ENHANCE_KEYS), and defines
# XBOXRECOMP_ENHANCE for the runtime's few seams the layer's mods use (the
# batch filter, the input capture); OFF compiles those out.
option(XBOXRECOMP_ENHANCE "Build the opt-in enhancements layer (src/enhance)" OFF)
if(XBOXRECOMP_ENHANCE)
    target_compile_definitions(recomp_env PUBLIC RECOMP_ENV_HAVE_ENHANCE_KEYS XBOXRECOMP_ENHANCE)
    add_subdirectory(src/enhance)
endif()
# xboxrecomp_mods(<target>): a game's mod packages and their generated
# table (drop-in mods D5). Defined either way; with XBOXRECOMP_ENHANCE off
# it adds nothing, so a game calls it unconditionally.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/xboxrecomp_mods.cmake)
# present.shader's presets and librashader, staged beside every executable
# that links xbox_enhance when the top-level CMakeLists ends. Nothing without
# XBOXRECOMP_ENHANCE. xboxrecomp_present_shaders(<target>) stays defined for
# the games that call it and for an executable that does not link the layer.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/librashader.cmake)
# The staged Windows library must load on a stock Windows (an objdump reads
# its import table), and the dxvk-native Linux one in the Steam runtime (its
# NEEDED and glibc versions). Other hosts check the same pinned zips on
# request: they are downloads no macOS game needs.
option(XBOXRECOMP_LIBRASHADER_TEST_WIN64
    "Check the x86-64 Windows and Linux librashader libraries from any build" OFF)
if(CMAKE_OBJDUMP AND XBOXRECOMP_LIBRASHADER AND
   ((WIN32 AND XBOXRECOMP_ENHANCE) OR XBOXRECOMP_DXVK_NATIVE
    OR XBOXRECOMP_LIBRASHADER_TEST_WIN64))
    add_subdirectory(tests/librashader_imports)
endif()

# MCPX APU DSP emulation: the GP and EP run the title's DSP56300 programs on
# the MIT dsp56300 JIT (cmake/dsp56300.cmake, a pinned prebuilt archive per
# target) instead of the stub's host-side ack and stereo fold. It is the
# stock audio path for every game: ON by default on every target
# with an archive, and RECOMP_APU_DSP=0 still picks the stub at run time.
# ON defines XBOXRECOMP_APU_DSP on recomp_env (PUBLIC, so the APU and the key
# table agree) and links dsp56300 into xbox_apu. A target without an archive
# (iPadOS, MSVC, universal macOS) defaults OFF quietly, so such a configure
# never downloads anything; an explicit ON there warns and builds as OFF. A
# failed download is an error. src/apu adds the device model and defines
# XBOXRECOMP_APU_DSP_DEVICE with it.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/dsp56300.cmake)
_xboxrecomp_dsp56300_triple(_dsp56300_triple)
if(_dsp56300_triple)
    set(_dsp56300_default ON)
else()
    set(_dsp56300_default OFF)
endif()
# A tree configured when the option defaulted OFF holds that OFF in its
# cache, which option() never replaces: turn it ON once (cmake/dsp56300.cmake).
xboxrecomp_dsp56300_migrate(${_dsp56300_default})
option(XBOXRECOMP_APU_DSP "${XBOXRECOMP_APU_DSP_HELP}" ${_dsp56300_default})
set(XBOXRECOMP_APU_DSP_TARGET "")
if(XBOXRECOMP_APU_DSP)
    xboxrecomp_dsp56300(XBOXRECOMP_APU_DSP_TARGET _dsp56300_why)
    if(XBOXRECOMP_APU_DSP_TARGET)
        target_compile_definitions(recomp_env PUBLIC XBOXRECOMP_APU_DSP)
    else()
        message(WARNING "XBOXRECOMP_APU_DSP=ON but ${_dsp56300_why}: "
            "building without the APU DSP (the stub only)")
    endif()
endif()

# Linux: the D3D11 backend over dxvk-native (openspec linux-native-vulkan,
# phase 2). ON builds nv2a_pb_d3d11.c against DXVK's headers and libraries
# (cmake/dxvk_native.cmake, pinned), d3d11_host_sdl.c as its host and
# vkd3d-shader as its HLSL compiler, and makes d3d11 the default
# RECOMP_PB_BACKEND. OFF (the default) leaves the Linux build as it was:
# the CPU rasteriser and OpenGL.
option(XBOXRECOMP_DXVK_NATIVE
    "Linux: build the D3D11 backend over dxvk-native and vkd3d-shader" OFF)
if(XBOXRECOMP_DXVK_NATIVE)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/dxvk_native.cmake)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/vkd3d_shader.cmake)
    xboxrecomp_dxvk_native(XBOXRECOMP_DXVK_NATIVE_ROOT)
    target_compile_definitions(recomp_env PUBLIC XBOXRECOMP_DXVK_NATIVE)
endif()

# POSIX: the OpenGL ES 3 backend (openspec gles-backend), RECOMP_PB_BACKEND=gles.
# ON builds src/d3d/nv2a_pb_gles.c and its EGL host over the vendored glad
# loaders (third_party/glad): EGL and GLES are dlopen()ed at run time, so
# nothing links them and a host without them (the Mac) builds and stays on
# the CPU rasteriser. OFF (the default) builds as before; Android, where
# it is the GPU path (gles-backend D3, P3), defaults ON.
if(ANDROID)
    set(_xbr_gles_default ON)
else()
    set(_xbr_gles_default OFF)
endif()
option(XBOXRECOMP_PB_GLES "POSIX: build the OpenGL ES 3 backend (RECOMP_PB_BACKEND=gles)"
    ${_xbr_gles_default})
if(XBOXRECOMP_PB_GLES)
    if(WIN32)
        message(FATAL_ERROR "XBOXRECOMP_PB_GLES is for POSIX hosts")
    endif()
    target_compile_definitions(recomp_env PUBLIC XBOXRECOMP_PB_GLES)
endif()

# iOS and iPadOS: xboxrecomp_ios_app(), which makes a title's executable the
# app and gives it the toolkit's entry (src/platform/ios_host.m).
if(IOS)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ios_app.cmake)
endif()
# Android: xboxrecomp_android_app(), which makes a title's target the
# APK's libmain.so and gives it the toolkit's entry
# (src/platform/android_host.c), and the APK steps (no Gradle).
if(ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/android_app.cmake)
endif()

# Core: Xbox kernel replacement (memory layout, file I/O, threading, sync)
add_subdirectory(src/kernel)

# Graphics: bundled D3D8 compatibility layer. Embedding projects that use the
# pushbuffer executor directly may omit it, or define their own xbox_d3d8
# target before adding xboxrecomp.
option(XBOXRECOMP_BUILD_D3D8 "Build the bundled xbox_d3d8 compatibility layer" ON)
if(NOT TARGET xbox_d3d8)
    if(XBOXRECOMP_BUILD_D3D8)
        add_subdirectory(src/d3d)
    elseif(WIN32)
        message(FATAL_ERROR
            "XBOXRECOMP_BUILD_D3D8=OFF on Windows requires a replacement xbox_d3d8 target")
    endif()
endif()

# Audio: DirectSound → software mixer compatibility
add_subdirectory(src/audio)

# Audio: MCPX APU hardware emulation (voice processor, DSP)
add_subdirectory(src/apu)

# GPU: NV2A hardware emulation (register handlers, MMIO, push buffer)
add_subdirectory(src/nv2a)

# USB: MCPX OHCI host controllers. A title's XAPI is statically linked and
# drives these registers directly, so a pad only exists if they do.
add_subdirectory(src/usb)

# Input: Xbox gamepad → XInput
add_subdirectory(src/input)

# Netplay: online co-op's input lockstep (the enhance layer starts it)
add_subdirectory(src/net)

# Shared FMV player (Media Foundation -> D3D8 texture)
add_subdirectory(src/video)

# ── Umbrella target ───────────────────────────────────────────

# Convenience target that links all runtime libraries
set(XBOXRECOMP_LIBS xbox_kernel)
if(TARGET xbox_d3d8)
    list(APPEND XBOXRECOMP_LIBS xbox_d3d8)
endif()
list(APPEND XBOXRECOMP_LIBS
    xbox_dsound
    xbox_input
    xbox_usb
    xbox_apu
    xbox_nv2a
    xbox_video
    xbox_net
)
if(XBOXRECOMP_ENHANCE)
    # In the list, so GNU ld sees it inside the group below.
    list(APPEND XBOXRECOMP_LIBS xbox_enhance)
endif()
if(UNIX AND NOT APPLE)
    # The archives call each other both ways (the APU reaches the kernel's
    # memory map, the kernel raises the APU's interrupt). GNU ld scans each
    # archive once, so it needs the group; MSVC and ld64 rescan on their own.
    target_link_libraries(xboxrecomp INTERFACE
        -Wl,--start-group ${XBOXRECOMP_LIBS} -Wl,--end-group)
else()
    target_link_libraries(xboxrecomp INTERFACE ${XBOXRECOMP_LIBS})
endif()
# The generated code calls recomp_sin and the other x87 transcendentals
# through the kernel library's switchable set (src/kernel/portable_math.c):
# the host libm by default, one implementation for every host in the
# deterministic mode. Its float sources are compiled without contraction for
# the same reason: arm64 clang fuses a*b+c by default, x86-64 compilers
# without -mfma never do, and lockstep peers must compute the same bits.
target_compile_definitions(xboxrecomp INTERFACE RECOMP_PORTABLE_MATH)

# ── C regression tests ────────────────────────────────────────
#
# The tests under tests/ are self-contained CMake projects that can also be
# built alone; listing them here puts them under the root build's ctest, so
# one `cmake --build && ctest` covers them alongside whatever else a
# workspace builds. The Python side (lifter unit tests, conformance) stays
# with pytest -- see CONTRIBUTING.md.
# Off when a game pulls the toolkit in with add_subdirectory.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(_xbr_tests_default ON)
else()
    set(_xbr_tests_default OFF)
endif()
option(XBOXRECOMP_BUILD_TESTS "Build the C regression tests" ${_xbr_tests_default})
if(XBOXRECOMP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests/mmx_helpers)
    add_subdirectory(tests/xmm_helpers)
endif()

