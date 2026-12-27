cmake_minimum_required(VERSION 3.20)
project(guest_det_test C)
# Cross-platform: the deterministic scheduler is the same code on both
# hosts, over each host's critical sections and condition variables.
set(CMAKE_C_STANDARD 11)
# -DGUEST_DET_TSAN=ON builds all of it, the runtime too, under
# ThreadSanitizer (tests/posix_ctest.sh's guest_det_tsan): the ring's
# targeted wakes, the APU batch and the spin path's unlocked reads.
option(GUEST_DET_TSAN "Build with ThreadSanitizer" OFF)
if(GUEST_DET_TSAN)
    # The shared build (tests/CMakeLists.txt) has added the runtime already,
    # uninstrumented: TSan over half the program reports false races.
    if(XR_TEST_SHARED_RUNTIME)
        message(FATAL_ERROR "GUEST_DET_TSAN needs its own runtime build: configure tests/guest_det on its own")
    endif()
    include(CheckCSourceCompiles)
    set(CMAKE_REQUIRED_FLAGS -fsanitize=thread)
    set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=thread)
    check_c_source_compiles("int main(void) { return 0; }" XR_HAVE_TSAN)
    unset(CMAKE_REQUIRED_FLAGS)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
    if(NOT XR_HAVE_TSAN)
        message(FATAL_ERROR "guest_det_tsan: this compiler cannot build -fsanitize=thread")
    endif()
    add_compile_options(-fsanitize=thread -g -O1)
    add_link_options(-fsanitize=thread)
endif()
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(guest_det_test test_main.c)
target_include_directories(guest_det_test PRIVATE ../../src/kernel ../../src)
target_link_libraries(guest_det_test PRIVATE xboxrecomp)
if(WIN32)
    target_link_libraries(guest_det_test PRIVATE winmm)
endif()
enable_testing()
add_test(NAME guest_det_test COMMAND guest_det_test)
