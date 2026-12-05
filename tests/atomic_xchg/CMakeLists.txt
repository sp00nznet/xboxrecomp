cmake_minimum_required(VERSION 3.20)
project(atomic_xchg_test C)
# Header-only: the RECOMP_ATOMIC_XCHG* macros from recomp_types.h, raced on
# two real host threads. No runtime build needed.
set(CMAKE_C_STANDARD 11)
add_executable(atomic_xchg_test test_main.c)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(atomic_xchg_test PRIVATE Threads::Threads)
endif()
enable_testing()
add_test(NAME atomic_xchg_test COMMAND atomic_xchg_test)
# A non-atomic exchange does not only miscount: an unlock lost between the
# other thread's load and store leaves the word at 1, and both threads spin
# forever. The timeout turns that into a failure.
set_tests_properties(atomic_xchg_test PROPERTIES TIMEOUT 60)
