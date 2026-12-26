/**
 * xbox_input tilt, SDL side (POSIX): the device's accelerometer and
 * gyroscope through SDL3's sensor API into the tilt model of tilt.h, on
 * Android and iOS. Elsewhere every call returns at once. See tilt_sdl.c.
 */
#ifndef XBOX_INPUT_TILT_SDL_H
#define XBOX_INPUT_TILT_SDL_H

#include <SDL3/SDL.h>
#include "tilt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Every event of the main loop: sensor samples, the display's
 * orientation and the return from the background (a re-centre). Returns
 * at its first test while no sensor is open. */
void xbox_TiltSdlEvent(const SDL_Event *ev);
/* Once per pass of the main loop, on its thread: the sensors asked for
 * once (a game that set tilt.axis), opened while tilt is on and closed
 * while it is off, and a stale feed noted. */
void xbox_TiltSdlSync(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_TILT_SDL_H */
