/**
 * xbox_input ffb_sdl -- SDL haptics as a force device, and the virtual
 * wheel (openspec change wheel-page-ffb D8, D11.1). POSIX hosts.
 */
#ifndef XBOX_INPUT_FFB_SDL_H
#define XBOX_INPUT_FFB_SDL_H

#include <SDL3/SDL.h>
#include "joy.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The pumping thread, as a joystick opens: its force output attached
 * (the haptic, its rumble, or the recording device under RECOMP_FFB_FAKE)
 * when it qualifies as a wheel with its forces on (xbox_JoyFfbWanted). A
 * handle, or -1 (none). */
int  xbox_FfbSdlAttach(SDL_Joystick *js, const struct xbox_joy_info *info);
/* Before the joystick closes: the handle detached, the haptic closed.
 * restore 1 hands the wheel its autocentre back at its centring (every
 * close but an unplug); the attacher's own SDL handle stays open. */
void xbox_FfbSdlDetach(int h, int dev, int restore);
/* Once, with the joystick subsystem up: the focus and background mutes. */
void xbox_FfbSdlStart(void);

/* RECOMP_DEBUG=joy_virtual: the virtual wheel attached as an SDL virtual
 * joystick, its preset bindings handed to joy.c (never saved), its script
 * and physics stepped by the force thread. Once, after the joystick
 * subsystem is up; nothing without the key. */
void xbox_JoyVirtualStart(void);
void xbox_JoyVirtualStop(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_FFB_SDL_H */
