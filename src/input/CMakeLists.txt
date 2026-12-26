# Xbox Input → XInput Compatibility Layer
#   pad_map.c       the host pad -> Duke mapping table and pure helpers
#   input_core.c    public API, connection cache, probe backoff
#   xinput_device.c host backends (XInput on Windows, SDL3 elsewhere)
#   keyboard.c      the key table, the compiled-in key map, the runtime
#                   bindings and the keyboard-and-mouse composer (every host)
#   mouse.c         the mouse: motion as a stick, buttons, capture (every
#                   host; its Win32 half holds the window side)
#   input_names.c   the binding vocabulary: key, mouse and control names
#   kbm_script.c    RECOMP_DEBUG=kbm_script, injected key and mouse events
#   keyboard_sdl.c  the SDL window's key events into that table (POSIX)
#   mouse_sdl.c     the SDL window's mouse events and relative mode (POSIX)
#   text_input.c    typed text for the menu's fields: the ring and the
#                   request (every host; its Win32 half reads WM_CHAR)
#   text_input_sdl.c SDL_EVENT_TEXT_INPUT and SDL's text input (POSIX)
#   pointer.c       the absolute pointer for the menu's mouse: a seqlocked
#                   snapshot, Win32 and SDL formats (every host)
#   host_open.c     the menu's "Open exports folder": ShellExecuteW on
#                   Windows, a request for the window's thread elsewhere
#   host_open_sdl.c that request through SDL_OpenURL (POSIX)
#   touch.c         the on-screen touch controls: fingers, the show/hide
#                   machine and the pad they publish (every host)
#   touch_layout.c  their layout as a list of controls, the old keys turned
#                   into one, and its resolution against the safe area
#   touch_edit.c    the on-screen layout editor and its threads' slots
#   touch_sdl.c     SDL's finger events and the safe area into it (POSIX)
#   tilt.c          tilt steering: the sensor filter, the centre, the axis
#                   maths and the arbiter against the pad (every host)
#   tilt_sdl.c      SDL's device sensors into it (POSIX; Android and iOS
#                   only, a stub elsewhere)
#   joy.c           wheels and joysticks: the binding model, the axis
#                   maths, the merge onto a slot's pad and the menu's
#                   capture (every host; xinput_device.c lists and reads
#                   the devices); the wheel's degrees, its snapshot and
#                   pedal calibration (wheel-page-ffb)
#   ffb.c           force feedback's model: the sources, the mutes, the
#                   mapping onto a device's effects and the diffing (every
#                   host, pure)
#   ffb_rec.c       the recording force device, RECOMP_FFB_FAKE (every host)
#   ffb_host.c      the force thread, the phantom, the attach and the exit
#                   stop (every host)
#   ffb_sdl.c       SDL haptics as a force device, the focus mute (POSIX)
#   joy_vwheel.c    the virtual wheel's script and physics (every host, pure)
#   joy_virtual_sdl.c the virtual wheel as an SDL virtual joystick (POSIX)

add_library(xbox_input STATIC
    pad_map.c
    input_core.c
    xinput_device.c
    keyboard.c
    mouse.c
    input_names.c
    kbm_script.c
    text_input.c
    pointer.c
    host_open.c
    touch.c
    touch_layout.c
    touch_edit.c
    tilt.c
    joy.c
    ffb.c
    ffb_rec.c
    ffb_host.c
    joy_vwheel.c
)

target_include_directories(xbox_input PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# The mapping rules (bindings, remapping, deadzones), also buildable alone;
# keyboard.c resolves its key map through them.
add_subdirectory(mapping)
target_link_libraries(xbox_input PUBLIC xbox_input_map)

if(WIN32)
    # mingw-w64's libxinput.a imports XINPUT1_3.dll, the DirectX June 2010
    # redistributable: stock Windows 10/11 lacks it and the exe dies with
    # 0xC0000135 before main. Proton ships it, so only native Windows shows
    # this. XINPUT1_4.dll is part of Windows since 8. The Windows SDK's
    # xinput.lib already imports 1_4 and the SDK has no xinput1_4.lib, so
    # MSVC keeps the plain name. tests/input_xinput_imports checks the result.
    target_link_libraries(xbox_input PUBLIC platform
        $<IF:$<BOOL:${MINGW}>,xinput1_4,xinput>)
    # host_open.c: ShellExecuteW.
    target_link_libraries(xbox_input PUBLIC shell32 ole32)
else()
    find_package(SDL3 3.2 CONFIG REQUIRED)
    target_sources(xbox_input PRIVATE keyboard_sdl.c mouse_sdl.c text_input_sdl.c
        host_open_sdl.c touch_sdl.c tilt_sdl.c ffb_sdl.c joy_virtual_sdl.c)
    target_link_libraries(xbox_input PUBLIC platform SDL3::SDL3 m)
endif()

if(MSVC)
    target_compile_options(xbox_input PRIVATE /W4 /O2)
else()
    target_compile_options(xbox_input PRIVATE -Wall -Wextra -O2)
endif()

# The mapping table, deadzone and connection cache, against a fake backend
# (every host, no device needed).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/pad_map
                 ${CMAKE_CURRENT_BINARY_DIR}/pad_map)
# The key map and its README table (every host, no SDL), and the SDL key
# and focus rules against synthetic events (POSIX).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_keyboard
                 ${CMAKE_CURRENT_BINARY_DIR}/input_keyboard)
# The key map through the mapping rules, against a frozen copy of the old
# resolver, and the Win32 key and mouse message decoding (every host).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_keyboard_map
                 ${CMAKE_CURRENT_BINARY_DIR}/input_keyboard_map)
# The names, the bindings, the composer, the mouse model and capture, the
# injector and the port-0 merge (every host, no SDL, no window).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_bindings
                 ${CMAKE_CURRENT_BINARY_DIR}/input_bindings)
# Beside the SDL key test: game controller hot-plug through SDL's virtual
# joysticks (POSIX).
if(NOT WIN32)
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_keyboard_sdl
                     ${CMAKE_CURRENT_BINARY_DIR}/input_keyboard_sdl)
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_hotplug_sdl
                     ${CMAKE_CURRENT_BINARY_DIR}/input_hotplug_sdl)
endif()
# The text ring: UTF-8 and UTF-16, control characters, overflow, the gate,
# the request and two threads (every host, no SDL, no window).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_text
                 ${CMAKE_CURRENT_BINARY_DIR}/input_text)
# The pointer snapshot: both writers' formats, the wheel's rest, the
# seqlock against a writer thread (every host, no SDL, no window).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_pointer
                 ${CMAKE_CURRENT_BINARY_DIR}/input_pointer)
# The touch controls: the layout list and its overrides, the hit tests, the
# stick and D-pad math, the show/hide machine, slot 0 through the input
# core against a fake backend, the menu by touch, and the layout editor's
# machine and threads (every host, no SDL).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_touch
                 ${CMAKE_CURRENT_BINARY_DIR}/input_touch)
# Tilt steering: the angle, the filter, the centre, the axis maths and the
# arbiter, then port 0 through the input core against a fake backend, from
# synthetic sensor samples (every host, no SDL).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_tilt
                 ${CMAKE_CURRENT_BINARY_DIR}/input_tilt)
# Its [tilt] keys (src/enhance/enhance_tilt.c) over a faked config store,
# built as a desktop and as a phone.
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/enhance_tilt
                 ${CMAKE_CURRENT_BINARY_DIR}/enhance_tilt)
# Wheels and joysticks: the axis maths, the targets, the merge, the
# capture detector, DirectInput's pure helpers and the slots through the
# input core against a fake backend (every host, no SDL).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_joy
                 ${CMAKE_CURRENT_BINARY_DIR}/input_joy)
# Their [input.joy.*] tables (src/enhance/enhance_joy.c) over real config
# texts: the layering per source, the errors and the menu's Save.
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/enhance_joy
                 ${CMAKE_CURRENT_BINARY_DIR}/enhance_joy)
# Force feedback: the model, the recording device and the virtual wheel's
# script and physics in closed loop (every host, no SDL).
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_ffb
                 ${CMAKE_CURRENT_BINARY_DIR}/input_ffb)
# The SDL side with a virtual wheel (POSIX), and its forces through the
# recording device with the virtual wheel's physics.
if(NOT WIN32)
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_joy_sdl
                     ${CMAKE_CURRENT_BINARY_DIR}/input_joy_sdl)
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_ffb_sdl
                     ${CMAKE_CURRENT_BINARY_DIR}/input_ffb_sdl)
endif()
# The XInput DLL a game's exe imports must ship with Windows (Windows builds
# with an objdump to read the import table).
if(WIN32 AND CMAKE_OBJDUMP)
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../tests/input_xinput_imports
                     ${CMAKE_CURRENT_BINARY_DIR}/input_xinput_imports)
endif()
