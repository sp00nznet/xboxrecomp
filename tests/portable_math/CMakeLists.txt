cmake_minimum_required(VERSION 3.20)
project(portable_math_test C)
enable_testing()
# The portable transcendentals (src/kernel/portable_math.c) against bit
# patterns pinned on one host: the same table must hold on every host, or
# two lockstep peers would compute different guest state.
set(_musl ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/musl-math/src)
set(_musl_src
    ${_musl}/__rem_pio2_large.c ${_musl}/__rem_pio2.c ${_musl}/__sin.c ${_musl}/__cos.c
    ${_musl}/__tan.c ${_musl}/sin.c ${_musl}/cos.c ${_musl}/tan.c ${_musl}/atan.c
    ${_musl}/atan2.c ${_musl}/log2_data.c ${_musl}/log2.c ${_musl}/log1p.c ${_musl}/expm1.c)
set_source_files_properties(${_musl_src} PROPERTIES INCLUDE_DIRECTORIES "${_musl}")
add_executable(portable_math_test test_main.c ../../src/kernel/portable_math.c ${_musl_src})
target_include_directories(portable_math_test PRIVATE ../../templates/runtime ../../src)
target_compile_definitions(portable_math_test PRIVATE RECOMP_PORTABLE_MATH)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(portable_math_test PRIVATE -ffp-contract=off)
    set_source_files_properties(${_musl_src} PROPERTIES COMPILE_OPTIONS -w)
endif()
if(NOT WIN32)
    target_link_libraries(portable_math_test PRIVATE m)
endif()
add_test(NAME portable-math COMMAND portable_math_test)
