cmake_minimum_required(VERSION 3.20)
project(usb_ohci_posix_test C)
# The OHCI register model behind a real POSIX fault: a PROT_NONE aperture, a
# SIGBUS/SIGSEGV handler and an arch decoder (A64 on arm64, x86-64 on Linux).
# Needs a POSIX arm64 or x86-64 Linux host; elsewhere the model stays off by
# design and the test exits 77 (skipped).
include(${CMAKE_CURRENT_LIST_DIR}/../xr_test.cmake)
if(WIN32)
    xr_test_refuse("This regression covers the POSIX trap path")
    return()
endif()
set(CMAKE_C_STANDARD 11)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()

# The guest window needs an XBE header to map; the synthetic one is enough.
set(TEST_XBE ${CMAKE_CURRENT_BINARY_DIR}/test.xbe)
add_custom_command(OUTPUT ${TEST_XBE}
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/mkxbe.py ${TEST_XBE}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/mkxbe.py)
add_custom_target(usb_ohci_posix_xbe ALL DEPENDS ${TEST_XBE})

add_executable(usb_ohci_posix_test test_main.c)
add_dependencies(usb_ohci_posix_test usb_ohci_posix_xbe)
target_include_directories(usb_ohci_posix_test PRIVATE
    ../../src/kernel ../../src/usb)
target_link_libraries(usb_ohci_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME usb_ohci_posix_test COMMAND usb_ohci_posix_test ${TEST_XBE})
set_tests_properties(usb_ohci_posix_test PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME usb_ohci_posix_off COMMAND usb_ohci_posix_test ${TEST_XBE} off)
