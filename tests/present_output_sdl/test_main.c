/*
 * present_output_sdl test: see CMakeLists.txt.
 *
 * The Moto Edge 20 Lite's window (2180x1080 landscape beside the
 * navigation bar, 1080x2180 at its first surfaceChanged) with BLiNX's
 * 640x480 frame letterboxed: the overlay, and the touch controls on it,
 * must get the whole window, not the frame's 1360 wide rectangle.
 */
#include "present_sdl_output.h"

#include <stdio.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

/* The window at w x h, its events pumped so the renderer saw the size. */
static void resize(SDL_Window *win, int w, int h)
{
    SDL_SetWindowSize(win, w, h);
    SDL_SyncWindow(win);
    SDL_PumpEvents();
}

static void expect(SDL_Renderer *ren, int w, int h, const char *what)
{
    int ow = -1, oh = -1;
    CHECK(xbox_PresentOutputSize(ren, &ow, &oh), "%s: no output size: %s", what, SDL_GetError());
    CHECK(ow == w && oh == h, "%s: output %dx%d, want the window's %dx%d", what, ow, oh, w, h);
}

int main(void)
{
    SDL_Window *win;
    SDL_Renderer *ren;
    int cw = 0, ch = 0;

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        printf("SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    win = SDL_CreateWindow("present_output_sdl", 1280, 960, SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE);
    ren = win ? SDL_CreateRenderer(win, NULL) : NULL;
    if (!ren) {
        printf("window or renderer: %s\n", SDL_GetError());
        return 1;
    }

    /* Before the first frame: no letterbox. */
    resize(win, 2180, 1080);
    expect(ren, 2180, 1080, "wide, no frame yet");

    /* The first frame sets the letterbox (fb_present_sdl.c). */
    SDL_SetRenderLogicalPresentation(ren, 640, 480, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    expect(ren, 2180, 1080, "wide, letterboxed");
    /* What placed the overlay before: the frame's rectangle. Kept as a
     * check so an SDL that changes it is noticed. */
    SDL_GetCurrentRenderOutputSize(ren, &cw, &ch);
    CHECK(cw == 1440 && ch == 1080, "SDL's current view %dx%d, not the letterbox's 1440x1080",
          cw, ch);

    /* The overlay's own draw sets the letterbox aside (ovl_draw). */
    SDL_SetRenderLogicalPresentation(ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
    expect(ren, 2180, 1080, "wide, letterbox set aside");
    SDL_SetRenderLogicalPresentation(ren, 640, 480, SDL_LOGICAL_PRESENTATION_LETTERBOX);

    /* Portrait, as Android's first surfaceChanged, then landscape again
     * and the full panel: the size follows each change. */
    resize(win, 1080, 2180);
    expect(ren, 1080, 2180, "portrait");
    resize(win, 2400, 1080);
    expect(ren, 2400, 1080, "the full panel");
    resize(win, 1024, 768);
    expect(ren, 1024, 768, "4:3, no bars");

    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    printf("present_output_sdl: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
