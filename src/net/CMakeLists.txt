# Netplay: online co-op's input lockstep (openspec coop-p1-lockstep, in the
# BLiNX 2 repo). Game-agnostic and off unless a session is asked for; the
# enhance layer starts it. Needs only libc and the host's sockets, so the
# ctest runs two peers in one process without the runtime.

add_library(xbox_net STATIC
    net_proto.c
    net_sock.c
    net_session.c
    net_stats.c
    net_pace.c
    net_discover.c
)

target_include_directories(xbox_net PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(WIN32)
    target_link_libraries(xbox_net PUBLIC ws2_32 bcrypt)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(xbox_net PUBLIC Threads::Threads)
endif()

if(MSVC)
    target_compile_options(xbox_net PRIVATE /W4 /O2)
else()
    target_compile_options(xbox_net PRIVATE -Wall -Wextra -O2)
endif()
