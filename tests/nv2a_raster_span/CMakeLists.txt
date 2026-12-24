cmake_minimum_required(VERSION 3.20)
project(nv2a_raster_span_regression C)
enable_testing()
find_package(Threads REQUIRED)

function(add_raster_test target source)
    add_executable(${target} ${source}
        ../../src/kernel/nv2a_pb_exec.c
        ../../src/kernel/nv2a_vsh_interp.c
        ../../src/kernel/nv2a_combiner.c
        ../../src/kernel/nv2a_flip_hold.c)
    target_include_directories(${target} PRIVATE ../../src/kernel ../../src)
    target_link_libraries(${target} PRIVATE Threads::Threads)
    if(MSVC)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        # The two ways are compared to the bit: no multiply and add in one.
        target_compile_options(${target} PRIVATE -ffp-contract=off)
        if(NOT WIN32)
            target_link_libraries(${target} PRIVATE m)
        endif()
    endif()
endfunction()

# Random scenes, drawn both ways. The filter switches are read once per process.
add_raster_test(nv2a-raster-span-test nv2a_raster_span_test.c)
add_test(NAME nv2a-raster-span COMMAND nv2a-raster-span-test)
add_test(NAME nv2a-raster-span-bilinear COMMAND nv2a-raster-span-test 500 10001)
add_test(NAME nv2a-raster-span-aniso8 COMMAND nv2a-raster-span-test 500 20001)
add_test(NAME nv2a-raster-span-aniso16 COMMAND nv2a-raster-span-test 500 30001)
set_tests_properties(nv2a-raster-span-bilinear PROPERTIES ENVIRONMENT "RECOMP_TEX_BILINEAR=1")
set_tests_properties(nv2a-raster-span-aniso8 PROPERTIES ENVIRONMENT "RECOMP_TEX_ANISO=8")
set_tests_properties(nv2a-raster-span-aniso16 PROPERTIES ENVIRONMENT "RECOMP_TEX_ANISO=16")

add_raster_test(nv2a-raster-span-portable-test nv2a_raster_span_test.c)
target_compile_definitions(nv2a-raster-span-portable-test PRIVATE SPAN_PORTABLE SPAN_BLOCKS=4)
add_test(NAME nv2a-raster-span-portable COMMAND nv2a-raster-span-portable-test 1000 40001)

# What the rasteriser's own tests ask of it, with the switch on.
foreach(test nv2a_raster_batch nv2a_persp_color nv2a_shadow_map nv2a_poly_offset
             nv2a_near_clip nv2a_rhw0_quad)
    string(REPLACE "_" "-" name ${test})
    add_raster_test(${name}-spans-test ../${test}/${test}_test.c)
    add_test(NAME ${name}-spans COMMAND ${name}-spans-test)
    set_tests_properties(${name}-spans PROPERTIES ENVIRONMENT "RECOMP_RASTER_SPANS=1")
endforeach()
add_raster_test(nv2a-zclamp-spans-test ../nv2a_zclamp/zclamp_test.c)
add_test(NAME nv2a-zclamp-spans COMMAND nv2a-zclamp-spans-test)
set_tests_properties(nv2a-zclamp-spans PROPERTIES ENVIRONMENT "RECOMP_RASTER_SPANS=1")

add_raster_test(nv2a-tex-filter-spans-test ../nv2a_tex_filter/nv2a_tex_filter_test.c)
set(env_nearest  "RECOMP_RASTER_SPANS=1")
set(env_bilinear "RECOMP_RASTER_SPANS=1;RECOMP_TEX_BILINEAR=1")
set(env_aniso8   "RECOMP_RASTER_SPANS=1;RECOMP_TEX_ANISO=8")
set(env_aniso16  "RECOMP_RASTER_SPANS=1;RECOMP_TEX_ANISO=16")
foreach(mode nearest bilinear aniso8 aniso16)
    foreach(variant 2d xf rc)
        set(name nv2a-tex-filter-${mode}-${variant}-spans)
        add_test(NAME ${name} COMMAND nv2a-tex-filter-spans-test ${mode} ${variant})
        set_tests_properties(${name} PROPERTIES ENVIRONMENT "${env_${mode}}")
    endforeach()
endforeach()
