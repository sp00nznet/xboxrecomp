cmake_minimum_required(VERSION 3.20)
project(guest_lock_wake_test C)
# One wake per guest CPU hand-off (kernel_guest_cpu.c): the
# targeted wake in both queues, and a hammer of every let-go, priority
# change and suspend that a lost wake turns into a hang.
# -DGUEST_LOCK_WAKE_TSAN=ON builds all of it, the runtime too, under
# ThreadSanitizer (tests/posix_ctest.sh's guest_lock_wake_tsan).
set(CMAKE_C_STANDARD 11)
option(GUEST_LOCK_WAKE_TSAN "Build with ThreadSanitizer" OFF)
if(GUEST_LOCK_WAKE_TSAN)
    # The shared build (tests/CMakeLists.txt) has added the runtime already,
    # uninstrumented: TSan over half the program reports false races.
    if(XR_TEST_SHARED_RUNTIME)
        message(FATAL_ERROR "GUEST_LOCK_WAKE_TSAN needs its own runtime build: configure tests/guest_lock_wake on its own")
    endif()
    # A compiler that cannot link TSan reports n/a instead of failing.
    include(CheckCSourceCompiles)
    set(CMAKE_REQUIRED_FLAGS -fsanitize=thread)
    set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=thread)
    check_c_source_compiles("int main(void) { return 0; }" XR_HAVE_TSAN)
    unset(CMAKE_REQUIRED_FLAGS)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
    if(NOT XR_HAVE_TSAN)
        message(FATAL_ERROR "guest_lock_wake_tsan: this compiler cannot build -fsanitize=thread")
    endif()
    add_compile_options(-fsanitize=thread -g -O1)
    add_link_options(-fsanitize=thread)
endif()
# Under tests/CMakeLists.txt the whole suite shares one runtime build.
if(NOT TARGET xboxrecomp)
    add_subdirectory(../.. runtime)
endif()
add_executable(guest_lock_wake_test test_main.c)
target_include_directories(guest_lock_wake_test PRIVATE ../../src/kernel ../../src)
target_link_libraries(guest_lock_wake_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME guest_lock_wake_test COMMAND guest_lock_wake_test)
