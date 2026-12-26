# Shared FMV player: Media Foundation decode onto a D3D8 texture.
add_library(xbox_video STATIC
    video_player.c
    video_pump.c
    window_title.c
    fb_window_wanted.c
)
# The framebuffer window: GDI on Windows; on POSIX an SDL3 window that owns
# the process main thread (fb_present_sdl.c, xbox_HostWindowMain), which then
# also pumps the events the game controllers are read from.
if(WIN32)
    target_sources(xbox_video PRIVATE fb_present.c)
    # The GDI window records keys in src/input's key table.
    target_link_libraries(xbox_video PUBLIC xbox_input)
else()
    find_package(SDL3 3.2 CONFIG REQUIRED)
    # fb_present_gles.c: the GLES backend's zero-copy window present on
    # Android (stubs elsewhere).
    target_sources(xbox_video PRIVATE fb_present_sdl.c fb_present_gles.c)
    target_link_libraries(xbox_video PUBLIC SDL3::SDL3 xbox_input)
    # The overlay's placement is the window's whole output, letterbox or
    # not (present_sdl_output.h): a wide window and resizes, on SDL's
    # dummy driver.
    if(NOT IOS AND NOT ANDROID)
        add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/present_output_sdl
                         ${CMAKE_CURRENT_BINARY_DIR}/present_output_sdl)
    endif()
    if(APPLE)
        # The window's CAMetalLayer present for the Metal backend (manual
        # retain/release, like nv2a_pb_metal.m).
        target_sources(xbox_video PRIVATE fb_present_metal.m)
        # metal_compile.h lives with the Metal backend. An embedder that
        # leaves out the bundled xbox_d3d8 (XBOXRECOMP_BUILD_D3D8=OFF, or its
        # own target: tests/cmake_d3d8_consumer) still gets the window's
        # present, so the compile helper comes along here instead.
        target_include_directories(xbox_video PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../d3d)
        get_property(_xr_metal_compile GLOBAL PROPERTY XBOXRECOMP_METAL_COMPILE_BUILT)
        if(NOT _xr_metal_compile)
            target_sources(xbox_video PRIVATE ../d3d/metal_compile.m)
        endif()
        target_link_libraries(xbox_video PUBLIC
            "-framework Metal" "-framework QuartzCore" "-framework CoreGraphics"
            "-framework Foundation")
        # fbm_window_level raises an NSWindow; a UIKit window has no level.
        if(NOT IOS)
            target_link_libraries(xbox_video PUBLIC "-framework AppKit")
        else()
            # The controller notice and the first-run screen (ios_notice.h),
            # UIKit views over SDL's window. ARC: it only makes views.
            target_sources(xbox_video PRIVATE ios_notice.m)
            set_source_files_properties(ios_notice.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_link_libraries(xbox_video PUBLIC "-framework UIKit")
        endif()
        if(XBOXRECOMP_ENHANCE)
            # present.shader's Metal chain (librashader.h, loaded at run time).
            target_include_directories(xbox_video PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/librashader)
        endif()
    endif()
endif()
target_include_directories(xbox_video PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
if(XBOXRECOMP_ENHANCE)
    # The touch controls name their glyphs (nv2a_overlay_glyph.h, which
    # includes microui.h for its font handle).
    target_include_directories(xbox_video PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/microui)
endif()
# xbox_input: the windows record keys in its key table (keyboard.c).
# xbox_nv2a: the window scans out the PVIDEO overlay (nv2a_mmio_hook.c).
target_link_libraries(xbox_video PUBLIC xbox_input xbox_nv2a)
if(TARGET xbox_d3d8)
    target_link_libraries(xbox_video PUBLIC xbox_d3d8)
endif()
if(WIN32)
    # gpu_present.c: the framebuffer window's D3D11 presenter.
    target_sources(xbox_video PRIVATE gpu_present.c)
    target_link_libraries(xbox_video PUBLIC mfplat mfreadwrite mfuuid mf ole32
                          d3d11 dxgi dxguid d3dcompiler)
endif()
