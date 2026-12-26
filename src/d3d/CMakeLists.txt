# Xbox D3D8 Compatibility Layer
#   _WIN32 -> backed by Direct3D 11 (d3d8_*.c, d3d8_combiners.c, d3d8_vsh.c)
#   Both   -> d3d8_vsh_parse.c, d3d8_combiners_parse.c (NV2A vertex-program
#             and register-combiner decoders) and d3d8_vsh_hlsl.c,
#             d3d8_combiners_hlsl.c (their HLSL emitters), d3d8_vsh_msl.c,
#             d3d8_combiners_msl.c (their MSL emitters), d3d8_vsh_glsl.c,
#             d3d8_combiners_glsl.c (their GLSL ES emitters): no graphics API
#   POSIX  -> backed by OpenGL 3.3 core via SDL3 + libepoxy (d3d8_gl.c)

if(WIN32)
    add_library(xbox_d3d8 STATIC
        d3d8_device.c
        d3d8_gamma.c
        d3d8_resources.c
        d3d8_shaders.c
        d3d8_states.c
        d3d8_combiners.c
        d3d8_vsh.c
        d3d8_vsh_parse.c
        d3d8_combiners_parse.c
        d3d8_vsh_hlsl.c
        d3d8_combiners_hlsl.c
        d3d8_vsh_msl.c
        d3d8_combiners_msl.c
        d3d8_vsh_glsl.c
        d3d8_combiners_glsl.c
        nv2a_pb_d3d11.c
        d3d11_host_win32.c
        shader_cache.c
    )
    target_link_libraries(xbox_d3d8 PUBLIC platform d3d11 dxgi dxguid d3dcompiler)
    # d3d11_host_win32.c's window records keys in src/input's key table.
    target_link_libraries(xbox_d3d8 PUBLIC xbox_input)
    # nv2a_pb_d3d11.c: the pushbuffer executor's state (nv2a_pb_state.h) and
    # guest memory (xbox_memory_layout.h) live with the kernel.
    target_include_directories(xbox_d3d8 PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../kernel ${CMAKE_CURRENT_SOURCE_DIR}/..)
    if(XBOXRECOMP_ENHANCE)
        # present.shader's D3D11 chain (librashader.h, loaded at run time).
        target_include_directories(xbox_d3d8 PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/librashader)
    endif()

    # Offline smoke test for the pure format layer (no D3D11 device needed).
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/d3d8_smoke
                     ${CMAKE_CURRENT_BINARY_DIR}/d3d8_smoke)
    # D3DCompile under the host's d3dcompiler_47 (Wine's, under Proton).
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/d3dcompile_smoke
                     ${CMAKE_CURRENT_BINARY_DIR}/d3dcompile_smoke)
    # The pushbuffer executor's D3D11 backend, driven by a synthetic stream.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/d3d11_backend_smoke
                     ${CMAKE_CURRENT_BINARY_DIR}/d3d11_backend_smoke)
else()
    add_library(xbox_d3d8 STATIC
        d3d8_vsh_parse.c
        d3d8_combiners_parse.c
        d3d8_vsh_hlsl.c
        d3d8_combiners_hlsl.c
        d3d8_vsh_msl.c
        d3d8_combiners_msl.c
        d3d8_vsh_glsl.c
        d3d8_combiners_glsl.c
        shader_cache.c
    )
    find_package(SDL3 3.2 CONFIG REQUIRED)
    target_link_libraries(xbox_d3d8 PUBLIC platform SDL3::SDL3)
    # iOS and Android have no desktop OpenGL and no pkg-config: the
    # pushbuffer executor renders there (Metal on iOS, the CPU rasteriser on
    # Android until its GLES backend), and the HLE GL entry points stay
    # unreferenced.
    if(NOT XBOXRECOMP_MOBILE)
        target_sources(xbox_d3d8 PRIVATE d3d8_gl.c)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(EPOXY REQUIRED epoxy)
        target_include_directories(xbox_d3d8 PRIVATE ${EPOXY_INCLUDE_DIRS})
        # EPOXY_LINK_LIBRARIES, not EPOXY_LIBRARIES: the latter is the bare
        # name `epoxy`, which only resolves if EPOXY_LIBRARY_DIRS happens to
        # be on the link path. That holds for the top-level build and not
        # when this is pulled in via add_subdirectory from tests/, where the
        # link fails with "library 'epoxy' not found". The _LINK_LIBRARIES
        # form is absolute paths.
        target_link_libraries(xbox_d3d8 PUBLIC ${EPOXY_LINK_LIBRARIES})
    endif()
    if(APPLE)
        # The pushbuffer executor's Metal backend (RECOMP_PB_BACKEND=metal).
        # Manual retain/release (no -fobjc-arc); shaders are MSL compiled at
        # runtime, so no metallib build step.
        # metal_compile.m: the compile options it shares with the window's
        # present shaders (src/video/fb_present_metal.m).
        target_sources(xbox_d3d8 PRIVATE nv2a_pb_metal.m metal_compile.m)
        set_property(GLOBAL PROPERTY XBOXRECOMP_METAL_COMPILE_BUILT ON)
        target_include_directories(xbox_d3d8 PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../kernel ${CMAKE_CURRENT_SOURCE_DIR}/..)
        target_link_libraries(xbox_d3d8 PUBLIC
            "-framework Metal" "-framework QuartzCore" "-framework Foundation")
        # The executor's backend, driven by a synthetic stream: Metal against
        # the CPU rasteriser, frame by frame. A Mac test; iOS builds no
        # command-line tools.
        if(NOT IOS)
            add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/nv2a_backend_smoke
                             ${CMAKE_CURRENT_BINARY_DIR}/nv2a_backend_smoke)
        endif()
    endif()
    if(XBOXRECOMP_PB_GLES)
        # The pushbuffer executor's OpenGL ES 3 backend (RECOMP_PB_BACKEND=gles)
        # and its EGL host, over the vendored glad loaders and Khronos
        # headers; EGL and GLES are dlopen()ed, never linked.
        set(_glad ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/glad)
        # gles_warm.c: the shader warm-up's compile thread and warm list
        # (no GL; tests/gles_warm).
        target_sources(xbox_d3d8 PRIVATE nv2a_pb_gles.c gles_host.c gles_warm.c
            ${_glad}/src/gles2.c ${_glad}/src/egl.c)
        target_include_directories(xbox_d3d8 PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../kernel ${CMAKE_CURRENT_SOURCE_DIR}/..
            ${_glad}/include ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/khronos)
        # No X11 or Wayland types in eglplatform.h: the context is surfaceless.
        target_compile_definitions(xbox_d3d8 PRIVATE EGL_NO_PLATFORM_SPECIFIC_TYPES)
        set_source_files_properties(${_glad}/src/gles2.c ${_glad}/src/egl.c
            PROPERTIES COMPILE_OPTIONS "-w")
        # The executor's backend, driven by a synthetic stream against the CPU
        # rasteriser (RECOMP_SMOKE_BACKEND=gles); it skips (77) with no EGL.
        # Android builds it only when asked (--target nv2a_backend_smoke),
        # for tests/android_device.sh's GAME_BUILD.
        if(NOT APPLE AND NOT XBOXRECOMP_MOBILE)
            add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/nv2a_backend_smoke
                             ${CMAKE_CURRENT_BINARY_DIR}/nv2a_backend_smoke)
        elseif(ANDROID)
            add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/nv2a_backend_smoke
                             ${CMAKE_CURRENT_BINARY_DIR}/nv2a_backend_smoke EXCLUDE_FROM_ALL)
        endif()
    endif()
    if(XBOXRECOMP_DXVK_NATIVE)
        # The D3D11 backend Windows builds, over dxvk-native's D3D11 and DXGI
        # (cmake/dxvk_native.cmake) with the SDL presenter's window as its
        # host and vkd3d-shader (cmake/vkd3d_shader.cmake) as its HLSL
        # compiler.
        target_sources(xbox_d3d8 PRIVATE
            nv2a_pb_d3d11.c d3d11_host_sdl.c d3d11_hlsl_vkd3d.c)
        target_include_directories(xbox_d3d8 PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../kernel ${CMAKE_CURRENT_SOURCE_DIR}/..)
        target_link_libraries(xbox_d3d8 PUBLIC dxvk::d3d11 dxvk::dxgi xbox_input)
        xboxrecomp_vkd3d_shader(xbox_d3d8)
        if(XBOXRECOMP_ENHANCE)
            # librashader.h: present.shader runs librashader's D3D11 runtime
            # as on Windows, from the Linux build of it
            # (third_party/librashader/build-linux.sh), loaded at run time.
            target_include_directories(xbox_d3d8 PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/librashader)
        endif()
    endif()
endif()

target_include_directories(xbox_d3d8 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# The CPU rasteriser's texture cache, driven by a synthetic stream (POSIX:
# the Proton test set does not run it).
if(NOT WIN32)
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_tex_cache
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_tex_cache)
    # And its vertex-program path's near clip and border colour.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_clip_border
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_clip_border)
    # And a stride-0 vertex array: every vertex reads its one element.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_stride0
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_stride0)
    # And draw merging: back-to-back strips reach a GPU backend as one list.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_draw_merge
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_draw_merge)
    # And DRAW_ARRAYS runs expanded into indices up to the batch's cap.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_draw_arrays
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_draw_arrays)
    # And the stream planner: native vertex formats read as fetch decodes them.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/vstream_plan
                     ${CMAKE_CURRENT_BINARY_DIR}/vstream_plan)
    # And INLINE_ARRAY payloads laid out packed, at each attribute's size.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_inline_layout
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_inline_layout)
    # And the vertex-constant write generation the D3D11 backend's c[]
    # upload skip trusts.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_vsh_cgen
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_vsh_cgen)
    # And the transform program and constant uploads the walk executes as
    # one run: the same state as word by word.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_xf_run
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_xf_run)
    # And the ARRAY_ELEMENT16 index words it executes as one run: the same
    # draws as word by word, merge chains included.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_idx_run
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_idx_run)
    # And the semaphore release's context DMA base (RAMHT/PRAMIN lookup).
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_semaphore
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_semaphore)
    # And the 2D engine's surfaces and image blits (nv2a_2d.c).
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pb_image_blit
                     ${CMAKE_CURRENT_BINARY_DIR}/pb_image_blit)
    # And PGRAPH 0x400B10 from the executor's releases or a fence mirror.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pgraph_fence
                     ${CMAKE_CURRENT_BINARY_DIR}/pgraph_fence)
    # And where in it the fence sits, per XDK (5558: bits 0..4).
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pgraph_fence_5558
                     ${CMAKE_CURRENT_BINARY_DIR}/pgraph_fence_5558)
endif()

# The HLSL the parse -> generate pipeline emits, against recorded hashes
# (every host: the emitters are API-free).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/d3d8_hlsl_split
                 ${CMAKE_CURRENT_BINARY_DIR}/d3d8_hlsl_split)

if(MSVC)
    target_compile_options(xbox_d3d8 PRIVATE /W4 /O2)
else()
    target_compile_options(xbox_d3d8 PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()
# The D3D11 backend's on-disk shader cache (every host: plain file I/O).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/shader_cache
                 ${CMAKE_CURRENT_BINARY_DIR}/shader_cache)
# The MSL emitters' (d3d8_msl.h) hash test; it builds on every host, and on
# macOS also compiles each case with Metal.
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/d3d8_msl_split
                 ${CMAKE_CURRENT_BINARY_DIR}/d3d8_msl_split)
# The basic shaders' texts (nv2a_basic_hlsl.h, nv2a_basic_msl.h): the stock
# ones locked by checksum, render.snap_2d's compiled with Metal on macOS.
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/basic_shaders
                 ${CMAKE_CURRENT_BINARY_DIR}/basic_shaders)
# The GLSL ES emitters' (d3d8_glsl.h, nv2a_basic_glsl.h) hash test over the
# MSL test's programs, and the GLSL corpus through glslangValidator when it
# is installed (a skip otherwise).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/d3d8_glsl_split
                 ${CMAKE_CURRENT_BINARY_DIR}/d3d8_glsl_split)
# Every combiner-key bit and vertex-program bit changes the HLSL, MSL and
# GLSL texts together or none of them: a feature one emitter lacks fails
# here, not in a golden.
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/shader_key_parity
                 ${CMAKE_CURRENT_BINARY_DIR}/shader_key_parity)
