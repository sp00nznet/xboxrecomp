/*
 * The SDL presenter's whole output in pixels, for the overlay's placement
 * (fb_present_sdl.c, ovl_draw): the window's drawable, never the frame's
 * letterboxed rectangle.
 *
 * SDL_GetCurrentRenderOutputSize is the current view's size, and SDL 3.4
 * makes that the logical presentation's destination rectangle while one is
 * set (UpdateLogicalPresentation sets view->pixel_w from logical_dst_rect).
 * The presenter sets a 4:3 letterbox at the first frame, so on a wide
 * window the overlay was placed in the frame's width from the left edge:
 * on a 2180x1080 phone window a 1360 wide strip, and every touch control
 * right of it (the face buttons, the right stick, RT, Black) was clipped
 * away once the game drew. SDL_GetRenderOutputSize does not follow the
 * view. tests/present_output_sdl holds both against a wide window and a
 * resize.
 */
#ifndef XBOX_PRESENT_SDL_OUTPUT_H
#define XBOX_PRESENT_SDL_OUTPUT_H

#include <SDL3/SDL.h>

static inline bool xbox_PresentOutputSize(SDL_Renderer *ren, int *w, int *h)
{
    return SDL_GetRenderOutputSize(ren, w, h);
}

#endif
