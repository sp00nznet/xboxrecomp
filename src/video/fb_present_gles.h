/* fb_present_gles.c: the window's zero-copy present of the GLES backend's
 * frames on Android (gles-backend 6.1). Called by fb_present_sdl.c
 * only; see fb_present_gles.c. Elsewhere every call is a stub that says no. */
#ifndef FB_PRESENT_GLES_H
#define FB_PRESENT_GLES_H

#include <stdint.h>
#include <SDL3/SDL.h>

/* What the main thread holds of one slot's image: its own reference to the
 * AHardwareBuffer, the EGLImage and GL texture made from it in the
 * renderer's context, and the SDL texture wrapping that. */
struct fbg_import {
    void        *buf;
    void        *img;
    unsigned     tex;
    SDL_Texture *stex;
};

/* Main thread, once the SDL renderer is up: 1 when its context can sample
 * the backend's images (an OpenGL ES renderer on Android with every entry
 * point), with a reason in why otherwise. */
int  fbg_init(SDL_Renderer *ren, char *why, size_t n);
int  fbg_on(void);

/* Ack thread: a reference to an image for a slot, taken at its publish,
 * and the one it replaces given back. */
void fbg_buf_acquire(void *buf);
void fbg_buf_release(void *buf);

/* Main thread: the SDL texture for `buf` (w x h, XRGB8888 bytes), made
 * into *imp unless it is there already; NULL on failure. */
SDL_Texture *fbg_import(SDL_Renderer *ren, struct fbg_import *imp, void *buf,
                        uint32_t w, uint32_t h);
/* Main thread: drops what *imp holds. gl 0 after a renderer reset, when the
 * GL names went with the context. */
void fbg_drop(struct fbg_import *imp, int gl);

/* The release fence of a slot: put down by the main thread after a present
 * that drew it, waited for and freed by the ack thread before it draws into
 * the slot again. fbg_wait: 1 when signalled (or none), 0 after timeout_ns. */
void *fbg_fence(void);
int   fbg_wait(void *sync, uint64_t timeout_ns);
void  fbg_fence_free(void *sync);

#endif
