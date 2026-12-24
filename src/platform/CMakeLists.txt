cmake_minimum_required(VERSION 3.20)
project(platform C)

# Platform layer
#   xbox_winnt.h   - Win32 / NT type vocabulary (header only)
#   win32_compat.* - POSIX implementation of generic Win32 host primitives
#
# On Windows the real <windows.h> is used, so this is an INTERFACE library
# that only contributes the src/ include path. On Linux it is a real static
# library carrying the POSIX primitive implementations.

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# src/, the directory this one lives in. Resolved relative to here rather than
# via CMAKE_SOURCE_DIR, which points at the *consuming* project's root when a
# game project pulls xboxrecomp in with add_subdirectory() -- the documented
# integration pattern -- and would send "platform/xbox_winnt.h" looking in the
# game's own src/ tree. PROJECT_SOURCE_DIR is no good either: this file
# declares its own project().
get_filename_component(XBOXRECOMP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# recomp_env: every environment variable the runtime reads, read once
# (recomp_env.h). A real library on every host; platform carries it to all
# of the runtime's libraries, so the host clock (host_time.h) and the window
# exit hook (recomp_exit_hook.h) ride with it, and the in-process sampler
# (host_prof.h, RECOMP_TRACE=prof) that uses both, and the [MEM] exit line
# (mem_stats.h), which the GPU backends feed, and the [FATAL] line for the
# deaths the games' crash handlers miss (recomp_fatal.h).
# The debug image writer (img_dump.h) rides with it too: every dumper in the
# runtime names and writes its PNGs or BMPs through it, under one budget.
# The stdio buffering and the flush once a flip (recomp_stdio.h) too.
# The executor backend's one selector (pb_backend.h) reads RECOMP_PB_BACKEND
# here too, so the presenter, the executor and the menu agree on it.
add_library(recomp_env STATIC recomp_env.c recomp_exe_dir.c recomp_exit_hook.c recomp_relaunch.c host_time.c
    host_prof.c mem_stats.c recomp_fatal.c img_dump.c pb_backend.c recomp_stdio.c)
target_include_directories(recomp_env PUBLIC
    ${XBOXRECOMP_SRC_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}
)
# stb_image_write, vendored unmodified (third_party/stb/VERSION).
target_include_directories(recomp_env PRIVATE ${XBOXRECOMP_SRC_DIR}/../third_party/stb)

if(WIN32)
    add_library(platform INTERFACE)
    target_link_libraries(platform INTERFACE recomp_env)
    target_include_directories(platform INTERFACE ${XBOXRECOMP_SRC_DIR})
else()
    # launch_env.c: the launcher's KEY=value files for a host that starts the
    # game from its own main (iOS, ios_host.m). host_lifecycle.c: the gate
    # and hooks for an app sent to the background (iOS; plain C, pthreads).
    add_library(platform STATIC win32_compat.c launch_env.c host_lifecycle.c)
    target_include_directories(platform PUBLIC
        ${XBOXRECOMP_SRC_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    find_package(Threads REQUIRED)
    target_link_libraries(platform PUBLIC Threads::Threads recomp_env)
    if(NOT APPLE)
        target_link_libraries(platform PUBLIC m)   # feclearexcept etc.; libSystem has them on macOS
    endif()
    if(ANDROID)
        # ASharedMemory (libandroid): the RAM backing when a vendor policy
        # refuses memfd_create (win32_compat.c).
        target_link_libraries(platform PUBLIC android)
    endif()
    # dladdr (the games' crash reports name the faulting function) lives in
    # libdl before glibc 2.34; sniper's 2.31 links fail without it.
    target_link_libraries(platform PUBLIC ${CMAKE_DL_LIBS})
    target_compile_options(platform PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
    # glibc declares pthread_setname_np, pthread_[gs]etaffinity_np, the
    # CPU_* set macros and dladdr only under _GNU_SOURCE, and a header that
    # pulls in <pthread.h> first (win32_compat.h) settles it for the whole
    # file, so a #define in one .c is too late for the others. Every target
    # that links the platform layer gets it on the command line.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(platform PUBLIC _GNU_SOURCE)
    endif()
endif()
