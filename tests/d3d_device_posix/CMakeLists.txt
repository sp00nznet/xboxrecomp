cmake_minimum_required(VERSION 3.20)
project(d3d_device_posix_test C)
# RECOMP_D3D_DEVICE: the D3D GPU wait answered through the title's device
# pointer, both ways (fence mirror, executor semaphore).
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX mapping path")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(d3d_device_posix_test test_main.c)
target_include_directories(d3d_device_posix_test PRIVATE ../../src/kernel)
target_link_libraries(d3d_device_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME d3d_device_posix_test
         COMMAND d3d_device_posix_test
                 ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
