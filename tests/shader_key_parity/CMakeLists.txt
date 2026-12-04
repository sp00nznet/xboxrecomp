# shader_key_parity - every combiner-key bit (nv2a_ps_key_build's layout)
# and vertex-program bit changes the HLSL, MSL and GLSL ES texts together or
# none of them (gles-backend design D7), with the GLSL gaps named in the
# test. API-free, so every host.
#   cmake --build <build> --target shader_key_parity

add_executable(shader_key_parity key_parity.c)
target_link_libraries(shader_key_parity PRIVATE xbox_d3d8)
target_include_directories(shader_key_parity PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../src/kernel ${CMAKE_CURRENT_LIST_DIR}/../../src)
enable_testing()
add_test(NAME shader_key_parity COMMAND shader_key_parity)
