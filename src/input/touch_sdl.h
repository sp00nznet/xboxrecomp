/**
 * xbox_input touch, SDL side (POSIX): SDL's finger events, the window's
 * safe area and SDL's touch-to-mouse hint into the touch model of
 * touch.h. See touch_sdl.c.
 */
#ifndef XBOX_INPUT_TOUCH_SDL_H
#define XBOX_INPUT_TOUCH_SDL_H

#include <SDL3/SDL.h>
#include "touch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Every event of the main loop. Returns at its first test while the
 * controls are off. Returns 1 when the event was the touch controls' and
 * the mouse and pointer must not see it (RECOMP_DEBUG=touch_test, where
 * the left mouse button is a finger), else 0. */
int  xbox_TouchSdlEvent(const SDL_Event *ev);
/* Once per pass of the main loop, on its thread, after the events: the
 * safe area and density, the hint, then a step of the show/hide machine
 * with *in (finger_down and test filled here). Returns 1 when what the
 * controls draw moved (xbox_TouchSnapshot's value). */
int  xbox_TouchSdlSync(SDL_Window *win, struct xbox_touch_inputs *in);
/* The app goes to the background (the lifecycle watch, on the main
 * thread): nothing stays held. */
void xbox_TouchSdlSuspend(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_TOUCH_SDL_H */
