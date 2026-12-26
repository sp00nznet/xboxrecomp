cmake_minimum_required(VERSION 3.20)
project(gen_incremental_test NONE)
# A regeneration rewrites only the generated files whose bytes changed: an
# identical run touches nothing, a hook slot added rewrites only that
# function's chunk (recomp_funcs.h keeps its bytes, so the other chunks do
# not recompile), and the wrapped output compiles and links with a slot file
# (tools/recomp/test_gen_incremental.py). The translator needs capstone, which
# a bare system Python lacks, so the interpreter is, in order:
# XBOXRECOMP_PYTHON (the one the CLI runs the toolkit's tools with), the
# checkout's own .venv, uv with capstone at the games' pin (xboxrecomp-cli
# scaffold: a different version could change gen/), then CMake's Python.
# Skipped (77) with no C compiler, or when that last one has no capstone.
get_filename_component(root ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)
set(script ${root}/tools/recomp/test_gen_incremental.py)
find_program(UV_EXECUTABLE uv)
if(DEFINED ENV{XBOXRECOMP_PYTHON})
    set(gen_cmd $ENV{XBOXRECOMP_PYTHON} ${script})
elseif(EXISTS ${root}/.venv/bin/python)
    set(gen_cmd ${root}/.venv/bin/python ${script})
elseif(EXISTS ${root}/.venv/Scripts/python.exe)
    set(gen_cmd ${root}/.venv/Scripts/python.exe ${script})
elseif(UV_EXECUTABLE)
    set(gen_cmd ${UV_EXECUTABLE} run --quiet --no-project
        --with capstone==5.0.9 python ${script})
else()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(gen_cmd ${Python3_EXECUTABLE} ${script})
endif()
message(STATUS "gen_incremental runs: ${gen_cmd}")
enable_testing()
add_test(NAME gen_incremental COMMAND ${gen_cmd})
set_tests_properties(gen_incremental PROPERTIES
    SKIP_RETURN_CODE 77
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
