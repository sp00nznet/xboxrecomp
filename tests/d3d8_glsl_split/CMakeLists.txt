# d3d8_glsl_split - the GLSL ES d3d8_vsh_glsl.c, d3d8_combiners_glsl.c and
# nv2a_basic_glsl.h emit for d3d8_msl_split's pseudo-random programs and
# combiner registers, hashed and checked against expected.h (every host: the
# emitters are API-free).
#   cmake --build <build> --target d3d8_glsl_split
# GLSL_DUMP=<file> writes the text, GLSL_EXPECT_OUT=<file> a new expected.h,
# GLSL_CORPUS=<dir> every text as a file plus corpus.txt, and
# GLSL_CENSUS_KEYS=<log> adds a RECOMP_TRACE=pb_census=keys log's shaders.
#
# d3d8_glsl_corpus: the whole corpus through glslangValidator (ES profile,
# each text compiled, the corpus.txt pairs linked); a skip (77) on a host
# without it. The same corpus compiles on a device's driver with
# `gles_probe --corpus <dir>` (tests/gles_probe).

add_executable(d3d8_glsl_split glsl_split.c)
target_link_libraries(d3d8_glsl_split PRIVATE xbox_d3d8)
# nv2a_ps_key_state (nv2a_backend_common.h) turns census keys into states.
target_include_directories(d3d8_glsl_split PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel ${CMAKE_CURRENT_LIST_DIR}/../../src)
enable_testing()
add_test(NAME d3d8_glsl_split COMMAND d3d8_glsl_split)
add_test(NAME d3d8_glsl_corpus
         COMMAND sh ${CMAKE_CURRENT_LIST_DIR}/glslang_corpus.sh
                 $<TARGET_FILE:d3d8_glsl_split> ${CMAKE_CURRENT_BINARY_DIR}/corpus)
set_tests_properties(d3d8_glsl_corpus PROPERTIES SKIP_RETURN_CODE 77)
