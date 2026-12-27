/**
 * Show the presented frames in a window: the POSIX half of fb_present.c.
 *
 * fb_present.c is Win32 GDI and runs its window on a thread of its own. That
 * cannot work on macOS, where AppKit -- and so SDL's video and event pump --
 * only runs on the process main thread, and the guest used to own that thread
 * for the whole run. So the shape is inverted here:
 *
 *   process main thread   SDL window, the one SDL event loop, the presents
 *   "guest-main" pthread  the boot sequence and the recompiled entry point
 *
 * xbox_HostWindowMain() does the inversion: it opens the window, starts the
 * guest on a pthread with the main thread's stack size and QoS, and pumps
 * events and presents until the guest returns or the window is closed.
 *
 * Frames come from the backend's flip (cpu_on_flip calls
 * xbox_FramebufferWindowPresent on the nv2a-ack thread, with the surface the
 * walker picked). The ack thread copies the finished surface into a free
 * slot of three and publishes it with a pointer swap under a mutex held for a
 * few instructions, so the walker never waits for the window and the window
 * never reads guest memory the rasteriser may be writing. The copy is the
 * same bytes RECOMP_FB_DUMP writes (bpp from pitch / width, 2 = R5G6B5,
 * 4 = X8R8G8B8), so the window shows what the dump shows.
 *
 * With RECOMP_PB_BACKEND=metal the window is a CAMetalLayer instead
 * (fb_present_metal.m; metal_present=readback keeps the SDL renderer): the
 * presenter owns the Metal device and queue and the backend adopts them
 * (xbox_FramebufferWindowMetal), so a frame drawn on the GPU reaches the
 * window by a blit into the back slot's texture
 * (xbox_FramebufferWindowBackTexture, then PublishTexture, inside the same
 * s_in_present handshake) and never through guest memory. Guest-bytes frames are uploaded into a slot. When the
 * layer cannot be set up, the window is re-created with the SDL renderer.
 *
 * With the dxvk-native build (XBOXRECOMP_DXVK_NATIVE) and RECOMP_PB_BACKEND=
 * d3d11 the window is lent to the D3D11 backend's swap chain instead
 * (fb_present_swap.h, d3d11_host_sdl.c): a Vulkan window with no renderer,
 * where the backend presents and draws the overlay on the ack thread, and
 * this loop keeps the events, input, title and fullscreen.
 *
 * RECOMP_HEADLESS=1 (or no display, or SDL video failing to start) skips all
 * of it: the guest runs on the main thread exactly as before.
 *
 * Knobs: RECOMP_PRESENT_VSYNC=0 presents without waiting for the display
 * (with the enhancements layer the env tier of present.vsync, which the
 * menu changes live: nv2a_host_vsync, read each loop);
 * RECOMP_PRESENT_STATS=1 prints a [PRESENT] line every 5 s (one is always
 * printed at exit); RECOMP_WINDOW_SCALE=<n> sizes the window (default 2).
 *
 * RECOMP_WINDOW_SHOT=<flip>[,<flip>...]: read back what the renderer drew for
 * the frame of that walker flip count (the number RECOMP_FB_DUMP_FLIPS and
 * RECOMP_FLIP_LOG print), at the window's pixel size, with
 * SDL_RenderReadPixels (the layer: a blit of the drawable), into
 * <prefix>win_flip<NNNNN>.png (img_dump.h). <prefix> is RECOMP_WINDOW_SHOT_PREFIX, else
 * RECOMP_FB_DUMP, else "window_". A flip the window dropped is shot at the
 * next frame it shows, under that frame's own flip number. Only the
 * process's own pixels are read.
 *
 * RECOMP_WINDOW_QUIT_AFTER=<seconds>: post SDL_EVENT_QUIT then, the event the
 * window's close button produces, so a script can test the close path.
 *
 * Enhancements (nv2a_host_opts, set by the opt-in layer's
 * xbox_enhance_init; all zero without it): present.filter = linear sets the
 * frame texture's scale mode on the same logical-size letterbox; integer
 * draws the frame at the largest whole multiple that fits, centred
 * (nv2a_present_rect; a frame larger than the window falls back to a
 * linear fit, never a crop, which is why SDL's integer-scale logical
 * presentation is not used); present.fullscreen opens the window borderless fullscreen on the
 * desktop. The default (nearest, windowed) runs exactly the code it always
 * did.
 *
 * The window title is the title's to choose: call xbox_HostWindowSetTitle()
 * before xbox_HostWindowMain(). Unset, it is the XBE certificate's name, or
 * "Xbox Recomp" before the loader has read one. RECOMP_TRACE=title appends
 * FPS and draws, once a second (window_title.h).
 */
#if !defined(_WIN32)

#include <SDL3/SDL.h>
#include "recomp_env.h"
#include "pb_backend.h"
#include "img_dump.h"
#include "recomp_exit_hook.h"
#include "platform/sdl_env.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sched.h>
#include <unistd.h>       /* pause: the parked ack thread */
#include <sys/resource.h>

#include "kernel/nv2a_pb_state.h"
#include "kernel/nv2a_backend_common.h"
#include "window_title.h"
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <strings.h>
#include "fb_present_metal.h"
#endif
#include "host_mobile.h"
#if XBOX_HOST_MOBILE
#include "host_lifecycle.h"
#endif
#if XBOX_HOST_IOS
#include "ios_notice.h"
#endif
#if XBOX_HOST_ANDROID
#include <jni.h>   /* the display rate vote */
#endif
#include "keyboard.h"         /* src/input: the notice's and touch's keyboard switch */
#include "keyboard_sdl.h"     /* src/input: keys into the pad stand-in */
#include "mouse_sdl.h"        /* src/input: the mouse and its capture */
#include "text_input_sdl.h"   /* src/input: typed text for the menu */
#include "host_open_sdl.h"    /* src/input: the menu's Open exports folder */
#include "touch_sdl.h"        /* src/input: the on-screen touch controls */
#include "tilt_sdl.h"         /* src/input: tilt steering's sensors */
#include "present_sdl_quit.h"
#include "present_sdl_output.h"
#include "fb_present_swap.h"
#include "fb_present_gles.h"
#ifdef XBOXRECOMP_ENHANCE
#include "kernel/nv2a_overlay.h"
#include "kernel/nv2a_overlay_glyph.h"   /* the touch controls' glyphs */
#include "kernel/nv2a_stats.h"
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void xbox_log_thread_role(const char *role, uint32_t routine);
extern void xbox_InputSetMainPump(int on);   /* src/input/xinput_device.c */
extern void xbox_InputSdlPadSync(void);      /* src/input/xinput_device.c */
extern uint64_t xbox_InputSdlFirstReadMs(void);
extern int xbox_InputSdlPadsOpen(void);

/* ── Handoff: three slots, one each for writer, reader and the ready frame ── */

struct fb_slot {
    uint8_t *px;
    size_t   cap;
    uint32_t w, h, bpp;
    uint32_t flip;                 /* the walker's flip count at this frame */
    /* Layer mode: the render scale and hor+ pad the frame was drawn at, for
     * display.overscan's crop (1 and 0 for an uploaded guest-size frame). */
    unsigned n;
    uint32_t pad;
    /* GL image mode (Android, GLES backend; fb_present_gles.c): the
     * AHardwareBuffer the frame is in, a reference the slot holds, else
     * NULL (the frame is px); and the release fence of the main thread's
     * last draw of it, which the ack thread waits for before the backend
     * draws into the slot's image again. */
    void    *buf;
    void    *release;
    uint32_t release_gen;   /* s_glgen when release was put down */
};

static struct fb_slot  s_slot[3];
static int             s_back = 0, s_ready = 1, s_front = 2;
static uint64_t        s_ready_seq;          /* frames published */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int    s_running;            /* window up: flips copy */
static Uint32          s_frame_event;        /* wakes the main loop */
static volatile int    s_wake_pending;
static volatile int    s_in_present;         /* ack thread inside Present */
/* Layer mode (macOS, Metal backend): the window has a CAMetalLayer and no
 * SDL_Renderer, and a slot is a GPU texture in fb_present_metal.m (indexed by
 * slot number) rather than bytes. Set once before the guest starts. */
static int             s_layer;
/* GL image mode: the SDL renderer's context samples the GLES backend's
 * window images (fb_present_gles.c). Set once before the guest starts. */
static int             s_glimg;
/* An image the main thread could not import (atomic): the backend falls back
 * to the readback at its next flip (xbox_FramebufferWindowImageSlot). */
static int             s_glimg_bad;
/* Renderer device resets so far (atomic): a release fence put down before
 * one is freed without a wait, its context gone. */
static uint32_t        s_glgen;
/* Swap mode (dxvk-native): the window the D3D11 backend's swap chain
 * presents to, or NULL. Set once before the guest starts. Its drawable and
 * display in pixels, and a client size the backend asked for (0: none),
 * cross threads as relaxed atomics, each packed w << 16 | h so the ack
 * thread never reads a new width with an old height. */
static SDL_Window     *s_swap_win;
static uint32_t        s_swap_size, s_disp_size;
static uint32_t        s_swap_req;
/* The close's handshake with the backend's Present (swap_close), seq_cst:
 * closing is the main thread's, busy (inside Present) and parked the ack
 * thread's. presents counts the backend's, relaxed. */
static int             s_swap_closing, s_swap_busy, s_swap_parked;
static uint64_t        s_swap_presents;

/* Ack-thread side counters, read by the stats line. */
static uint64_t s_flips, s_copy_ns;          /* relaxed atomics */

static uint64_t now_ns(clockid_t c)
{
    struct timespec ts;
    clock_gettime(c, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    (void)fb_va;
    (void)pitch;
}

/* The AA row step (#162, fb_present.c). Unused here: the SDL window takes
 * the walker's own surface size and skips a surface that is not 2 or 4
 * bytes a pixel, so an anti-aliased one is not shown rather than shown
 * squashed. */
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }

void xbox_FramebufferWindowStart(void) {}

static void present_copy(uint32_t fb_va, uint32_t pitch);
static void present_pixels(const uint8_t *src, uint32_t w, uint32_t h,
                           uint32_t pitch, uint32_t bpp, uint64_t t0);

/* Whether the window is up and takes frames: a GPU backend skips its
 * readback for the window when not (headless). */
int xbox_FramebufferWindowRunning(void)
{
    return !s_swap_win && __atomic_load_n(&s_running, __ATOMIC_SEQ_CST) != 0;
}

/* A GPU backend's frame, already in host memory (Metal: the presented
 * MTLTexture read back at the flip, BGRA8 = X8R8G8B8, bpp 4), handed to the
 * window instead of the guest surface. Same thread and handshake as
 * xbox_FramebufferWindowPresent. */
void xbox_FramebufferWindowPresentPixels(const void *px, uint32_t w, uint32_t h,
                                         uint32_t pitch, uint32_t bpp)
{
    if (s_swap_win || !__atomic_load_n(&s_running, __ATOMIC_SEQ_CST) || !px || !w || !h
            || (bpp != 2 && bpp != 4) || pitch < w * bpp)
        return;
#if XBOX_HOST_ANDROID
    xbox_HostGate();   /* as xbox_FramebufferWindowPresent */
#endif
    __atomic_add_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_running, __ATOMIC_SEQ_CST))
        present_pixels((const uint8_t *)px, w, h, pitch, bpp, now_ns(CLOCK_MONOTONIC));
    __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
}

/* Called by the backend at each flip, on the nv2a-ack thread. */
void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    /* Dekker-style handshake with the close path: each side stores its own
     * flag and then loads the other's, all seq_cst, so either the window sees
     * this present in flight or this present sees the window closing. */
    if (s_swap_win || !__atomic_load_n(&s_running, __ATOMIC_SEQ_CST) || !fb_va || !pitch)
        return;
#if XBOX_HOST_ANDROID
    /* Android does not freeze the guest in the background, as iOS does:
     * it stops here, at its next flip, until the app is back
     * (host_lifecycle.h); the other guest threads block on it. */
    xbox_HostGate();
#endif
    __atomic_add_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&s_running, __ATOMIC_SEQ_CST)) {   /* closing */
        __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
        return;
    }
    present_copy(fb_va, pitch);
    __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
}

static void present_copy(uint32_t fb_va, uint32_t pitch)
{
    const struct nv2a_pb_present *p;
    const uint8_t *src;
    uint32_t w = 640, h = 480, bpp;
    uint64_t t0 = now_ns(CLOCK_MONOTONIC);

    /* The walker's pick has the surface's own size; before its first pick
     * (or for a surface it did not pick) the display's 640x480. */
    p = nv2a_pb_present_state();
    if (p && p->offset && p->w && p->h && p->pitch == pitch
            && nv2a_pb_dma_resolve(p->offset) == fb_va) {
        w = p->w;
        h = p->h;
    }
    bpp = pitch / w;
    if (bpp != 2 && bpp != 4)
        return;
    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    present_pixels(src, w, h, pitch, bpp, t0);
}

/* The copy and the publish, from any w x h image of `bpp` bytes a pixel,
 * `pitch` bytes a row: guest memory for present_copy, a GPU backend's own
 * readback for xbox_FramebufferWindowPresentPixels. */
/* The back slot is filled: make it the ready one. An unshown ready frame is
 * overwritten (dropped), never waited for. */
static void publish(uint32_t w, uint32_t h, uint32_t bpp, uint64_t t0)
{
    struct fb_slot *s = &s_slot[s_back];   /* only this thread touches s_back */

    s->w = w;
    s->h = h;
    s->bpp = bpp;
    s->flip = nv2a_pb_gpu_state()->flips;
    pthread_mutex_lock(&s_lock);
    {
        int t = s_ready;
        s_ready = s_back;
        s_back = t;
        s_ready_seq++;
    }
    pthread_mutex_unlock(&s_lock);

    /* Wake the main loop, once per batch of frames it has not looked at. */
    if (!__atomic_exchange_n(&s_wake_pending, 1, __ATOMIC_ACQ_REL)) {
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = s_frame_event;
        SDL_PushEvent(&ev);
    }

    __atomic_add_fetch(&s_flips, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_copy_ns, now_ns(CLOCK_MONOTONIC) - t0, __ATOMIC_RELAXED);
}

/* The copy and the publish, from any w x h image of `bpp` bytes a pixel,
 * `pitch` bytes a row: guest memory for present_copy, a GPU backend's own
 * readback for xbox_FramebufferWindowPresentPixels. In layer mode the image
 * is uploaded into the back slot's texture instead. */
static void present_pixels(const uint8_t *src, uint32_t w, uint32_t h,
                           uint32_t pitch, uint32_t bpp, uint64_t t0)
{
    struct fb_slot *s;
    size_t need;
    uint32_t y;

#if defined(__APPLE__)
    if (s_layer) {
        if (fbm_upload(s_back, src, w, h, pitch, bpp)) {
            s_slot[s_back].n = 1;
            s_slot[s_back].pad = 0;
            publish(w, h, 4, t0);
        }
        return;
    }
#endif
    s = &s_slot[s_back];               /* only this thread touches s_back */
    need = (size_t)w * h * bpp;
    if (s->cap < need) {
        uint8_t *n = (uint8_t *)realloc(s->px, need);
        if (!n)
            return;
        s->px = n;
        s->cap = need;
    }
    for (y = 0; y < h; y++)
        memcpy(s->px + (size_t)y * w * bpp, src + (size_t)y * pitch,
               (size_t)w * bpp);
    if (s->buf) {                      /* bytes now: the main thread uploads them */
        fbg_buf_release(s->buf);
        s->buf = NULL;
    }
    publish(w, h, bpp, t0);
}

/* ── GL image mode: the GLES backend's side (nv2a-ack thread) ────────────
 *
 * Android only (fb_present_gles.c). The backend keeps one image per slot
 * and draws the frame into the back slot's at a flip; a flip later, its
 * pixels finished, it publishes the buffer there. */

/* The back slot for the backend's next frame, once the main thread's last
 * draw of its image has finished (its release fence); -1 when the window
 * takes no images. */
int xbox_FramebufferWindowImageSlot(void)
{
    static int said;
    struct fb_slot *s;
    int k;

    if (!s_glimg || s_swap_win || !__atomic_load_n(&s_running, __ATOMIC_SEQ_CST))
        return -1;
    if (__atomic_load_n(&s_glimg_bad, __ATOMIC_ACQUIRE))
        return -2;   /* the readback from now on */
#if XBOX_HOST_ANDROID
    xbox_HostGate();   /* as xbox_FramebufferWindowPresent */
#endif
    __atomic_add_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&s_running, __ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
        return -1;
    }
    k = s_back;
    s = &s_slot[k];
    if (s->release) {
        /* A second at most: a presenter context lost with the fence
         * unsignalled draws nothing from the image any more. */
        if (s->release_gen == __atomic_load_n(&s_glgen, __ATOMIC_ACQUIRE)
                && !fbg_wait(s->release, 1000000000ull) && !said++)
            fprintf(stderr, "[PRESENT] a window image's release fence timed out (once)\n");
        fbg_fence_free(s->release);
        s->release = NULL;
    }
    __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
    return k;
}

/* Slot k (the back slot ImageSlot gave) holds `buf`, w x h X8R8G8B8 in an
 * RGBA8 image, its pixels finished: publish it. */
void xbox_FramebufferWindowImagePublish(int k, void *buf, uint32_t w, uint32_t h)
{
    struct fb_slot *s;
    uint64_t t0 = now_ns(CLOCK_MONOTONIC);

    if (!s_glimg || s_swap_win || !__atomic_load_n(&s_running, __ATOMIC_SEQ_CST) || !buf
            || !w || !h)
        return;
#if XBOX_HOST_ANDROID
    xbox_HostGate();
#endif
    __atomic_add_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_running, __ATOMIC_SEQ_CST) && k == s_back) {
        s = &s_slot[k];
        if (s->buf != buf) {
            fbg_buf_acquire(buf);
            fbg_buf_release(s->buf);
            s->buf = buf;
        }
        s->n = 1;
        s->pad = 0;
        publish(w, h, 4, t0);
    }
    __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
}

/* ── Swap mode: the D3D11 backend's side (nv2a-ack thread) ─────────────── */

/* Wakes the main loop, once per batch it has not looked at. */
static void wake_loop(void)
{
    if (!__atomic_load_n(&s_running, __ATOMIC_ACQUIRE) || !s_frame_event)
        return;
    if (!__atomic_exchange_n(&s_wake_pending, 1, __ATOMIC_ACQ_REL)) {
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = s_frame_event;
        SDL_PushEvent(&ev);
    }
}

void *xbox_FramebufferWindowSwap(void)
{
    return s_swap_win;
}

void xbox_FramebufferWindowSwapSize(unsigned *w, unsigned *h)
{
    uint32_t v = __atomic_load_n(&s_swap_size, __ATOMIC_RELAXED);
    *w = v >> 16;
    *h = v & 0xFFFF;
}

void xbox_FramebufferWindowSwapDisplay(unsigned *w, unsigned *h)
{
    uint32_t v = __atomic_load_n(&s_disp_size, __ATOMIC_RELAXED);
    *w = v >> 16;
    *h = v & 0xFFFF;
}

void xbox_FramebufferWindowSwapResize(unsigned w, unsigned h)
{
    if (!s_swap_win || !w || !h || w > 0xFFFF || h > 0xFFFF)
        return;
    __atomic_store_n(&s_swap_req, (uint32_t)(w << 16 | h), __ATOMIC_RELAXED);
    wake_loop();
}

int xbox_FramebufferWindowSwapInternal(void)
{
    return nv2a_host_opts()->present_surface == NV2A_PRESENT_SURFACE_INTERNAL;
}

static void swap_park(void)
{
    __atomic_store_n(&s_swap_parked, 1, __ATOMIC_SEQ_CST);
    for (;;)
        pause();
}

/* The ack thread's depth in the bracket: the backend's callbacks nest the
 * Present inside on_flip, and only the outermost begin parks or marks busy.
 * Only the ack thread calls these. */
static int s_swap_depth;

void xbox_FramebufferWindowSwapWorkBegin(void)
{
    if (s_swap_depth++)
        return;
    /* Dekker-style, as xbox_FramebufferWindowPresent: either swap_close
     * sees this call busy, or this one sees the close and parks. */
    if (__atomic_load_n(&s_swap_closing, __ATOMIC_SEQ_CST))
        swap_park();
    __atomic_store_n(&s_swap_busy, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_swap_closing, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&s_swap_busy, 0, __ATOMIC_SEQ_CST);
        swap_park();
    }
}

void xbox_FramebufferWindowSwapWorkEnd(void)
{
    if (--s_swap_depth)
        return;
    __atomic_store_n(&s_swap_busy, 0, __ATOMIC_SEQ_CST);
}

void xbox_FramebufferWindowSwapPresentBegin(void)
{
    xbox_FramebufferWindowSwapWorkBegin();
}

void xbox_FramebufferWindowSwapPresentEnd(void)
{
    xbox_FramebufferWindowSwapWorkEnd();
    __atomic_add_fetch(&s_swap_presents, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_flips, 1, __ATOMIC_RELAXED);
}

/* Before exit() in swap mode: DXVK's static teardown under a call still
 * running on the ack thread crashed or hung the close. The
 * ack thread is the backend's only caller, and every backend callback (an
 * upload, a draw, a Map, the occlusion settle, the Present) runs inside the
 * work bracket, so once the close is flagged the thread either finishes the
 * callback it is in or parks at the next one. A thread already parked, or
 * outside a callback for 100 ms (a load, or the guest returned), is let be:
 * it parks before it touches DXVK again. A callback that does not end in
 * 2 s (a lost device) is not waited for. */
static void swap_close(void)
{
    uint64_t t0 = now_ns(CLOCK_MONOTONIC), dt;
    __atomic_store_n(&s_swap_closing, 1, __ATOMIC_SEQ_CST);
    for (;;) {
        if (__atomic_load_n(&s_swap_parked, __ATOMIC_SEQ_CST))
            return;
        dt = now_ns(CLOCK_MONOTONIC) - t0;
        if (dt >= 2000000000ull)
            break;
        if (dt >= 100000000ull && !__atomic_load_n(&s_swap_busy, __ATOMIC_SEQ_CST))
            return;
        SDL_Delay(1);
    }
    fprintf(stderr, "[PRESENT] the D3D11 backend's call did not end in 2 s;"
            " exiting under it\n");
}

/* ── Layer mode: the Metal backend's side (nv2a-ack thread) ─────────────── */

/* 1 with the layer's device and queue when the window presents GPU slot
 * textures; the Metal backend adopts them at its init. 0 otherwise
 * (headless, the renderer window, not macOS). */
int xbox_FramebufferWindowMetal(void **device, void **queue)
{
#if defined(__APPLE__)
    if (s_layer) {
        fbm_get(device, queue);
        return 1;
    }
#endif
    (void)device;
    (void)queue;
    return 0;
}

/* The back slot's id<MTLTexture> at w x h, for the backend to blit its frame
 * into, or NULL (no layer, window closing). n and pad are the render scale
 * and hor+ pad the frame was drawn at. A non-NULL return must be
 * followed by xbox_FramebufferWindowPublishTexture: the ack thread counts as
 * inside a present from here to there (the close path's handshake). */
static uint64_t s_tex_t0;
void *xbox_FramebufferWindowBackTexture(uint32_t w, uint32_t h, unsigned n, uint32_t pad)
{
#if defined(__APPLE__)
    void *t;
    if (!s_layer || !__atomic_load_n(&s_running, __ATOMIC_SEQ_CST) || !w || !h)
        return NULL;
    __atomic_add_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&s_running, __ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
        return NULL;
    }
    s_tex_t0 = now_ns(CLOCK_MONOTONIC);
    t = fbm_slot(s_back, w, h);
    if (!t) {
        __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
        return NULL;
    }
    s_slot[s_back].w = w;
    s_slot[s_back].h = h;
    s_slot[s_back].n = n;
    s_slot[s_back].pad = pad;
    return t;
#else
    (void)w;
    (void)h;
    (void)n;
    (void)pad;
    return NULL;
#endif
}

/* The back slot's blit is committed: publish it. */
void xbox_FramebufferWindowPublishTexture(void)
{
    publish(s_slot[s_back].w, s_slot[s_back].h, 4, s_tex_t0);
    __atomic_sub_fetch(&s_in_present, 1, __ATOMIC_SEQ_CST);
}

/* ── The guest thread ─────────────────────────────────────────────────── */

static int (*s_guest_main)(void);
static volatile int s_guest_rc;
static Uint32 s_guest_done_event;

static void *guest_thread(void *arg)
{
    (void)arg;
    /* The launch page (enhance_prelaunch.h), when one is set: the window
     * is up and its loop draws the overlay over the black it shows before
     * a first frame. The D3D11 swap chain draws the overlay in the
     * backend's present, which no guest has started yet. */
    recomp_prelaunch_run(s_swap_win ? "the D3D11 swap chain shows no overlay before the"
                                      " game's first frame"
                                    : NULL);
    s_guest_rc = s_guest_main();
    {
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = s_guest_done_event;
        SDL_PushEvent(&ev);
    }
    return NULL;
}

/* Title bar (window_title.h). A title's own xbox_HostWindowSetTitle wins;
 * otherwise the XBE certificate's name, which the loader hands
 * xbox_FramebufferWindowSetTitle. RECOMP_TRACE=title adds FPS and, once the
 * executor reports them, draws per frame, as the Win32 window does
 * (upstream 331d95b). Written from guest threads, read by the main thread:
 * a torn read shows a stale name until the next write, and s_name_gen,
 * bumped after each name change, makes sure there is one. */
static char s_title[128] = "Xbox Recomp";
static char s_xbe_title[128];
static int  s_host_title_set;
static int  s_have_draws;
static uint32_t s_frame_draws;
static unsigned s_name_gen;

void xbox_HostWindowSetTitle(const char *title)
{
    if (title && *title) {
        snprintf(s_title, sizeof s_title, "%s", title);
        __atomic_store_n(&s_host_title_set, 1, __ATOMIC_RELEASE);
        __atomic_add_fetch(&s_name_gen, 1, __ATOMIC_RELEASE);
#ifdef XBOXRECOMP_ENHANCE
        nv2a_overlay_set_game(title);   /* the menu's header names the game too */
#endif
    }
}

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    char buf[sizeof s_xbe_title];

    if (xbox_title_utf16_to_utf8(buf, sizeof buf, name, max_chars)) {
        memcpy(s_xbe_title, buf, strlen(buf) + 1);
        __atomic_add_fetch(&s_name_gen, 1, __ATOMIC_RELEASE);
#ifdef XBOXRECOMP_ENHANCE
        if (!__atomic_load_n(&s_host_title_set, __ATOMIC_ACQUIRE))
            nv2a_overlay_set_game(buf);
#endif
    }
}

/* Draws in the frame just flipped; the executor calls it at the flip. */
void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    __atomic_store_n(&s_frame_draws, draws, __ATOMIC_RELAXED);
    __atomic_store_n(&s_have_draws, 1, __ATOMIC_RELAXED);
}

/* The flips the title's FPS counts: in enhancements builds the stats
 * counters, so the title and the stats strip agree (RECOMP_TRACE=title
 * holds NV2A_STATS_TITLE for the run); otherwise this file's own. */
static uint64_t title_flips(void)
{
#ifdef XBOXRECOMP_ENHANCE
    return nv2a_stats_count(NV2A_STAT_FLIPS);
#else
    return __atomic_load_n(&s_flips, __ATOMIC_RELAXED);
#endif
}

static const char *window_name(void)
{
    if (__atomic_load_n(&s_host_title_set, __ATOMIC_ACQUIRE) || !s_xbe_title[0])
        return s_title;
    return s_xbe_title;
}

static int start_guest(void)
{
    pthread_attr_t attr;
    pthread_t th;
    struct rlimit rl;
    size_t stack = 64u << 20;
    int rc;

    /* At least the main thread's stack (8 MB by default), and generously
     * more: lifted code recurses on the native stack. */
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY
            && rl.rlim_cur > stack)
        stack = (size_t)rl.rlim_cur;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
#if defined(__APPLE__)
    /* Same scheduling class as the thread it replaces, so moving the guest
     * off the main thread does not move it to the efficiency cores. */
    {
        qos_class_t qos;
        int rel;
        if (pthread_get_qos_class_np(pthread_self(), &qos, &rel) == 0
                && qos != QOS_CLASS_UNSPECIFIED)
            pthread_attr_set_qos_class_np(&attr, qos, rel);
    }
#endif
    rc = pthread_create(&th, &attr, guest_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0)
        return 0;
    pthread_detach(th);
    return 1;
}

/* ── The window, on the process main thread ───────────────────────────── */

#define SHOT_MAX 32
static uint32_t s_shot[SHOT_MAX];
static int      s_shot_n;

static void shot_parse(void)
{
    const char *e = recomp_env(RENV_WINDOW_SHOT);
    while (e && *e && s_shot_n < SHOT_MAX) {
        char *end;
        unsigned long v = strtoul(e, &end, 0);
        if (end == e)
            break;
        s_shot[s_shot_n++] = (uint32_t)v;
        e = *end == ',' ? end + 1 : end;
    }
}

/* The first pending target this frame reaches, removed; -1 if none. */
static int shot_due(uint32_t flip)
{
    int i;
    for (i = 0; i < s_shot_n; i++)
        if (flip >= s_shot[i]) {
            s_shot[i] = s_shot[--s_shot_n];
            return 1;
        }
    return 0;
}

static void shot_path(char *path, size_t n, uint32_t flip)
{
    const char *prefix = recomp_env(RENV_WINDOW_SHOT_PREFIX);

    if (!prefix)
        prefix = recomp_env(RENV_FB_DUMP);
    if (!prefix)
        prefix = "window_";
    snprintf(path, n, "%swin_flip%05u%s", prefix, flip, img_dump_ext());
}

/* Between RenderTexture and RenderPresent: the back buffer is what is shown.
 * The read is of the whole window, letterbox bars included: logical
 * presentation is set aside for it (SDL3 reads only the logical viewport
 * otherwise) and restored, which leaves the drawn pixels as they are.
 * The read comes back 32-bit; BGR24 is the bytes B, G, R that img_dump
 * takes, as the layer's shots do. */
static void shot_save(SDL_Renderer *ren, uint32_t flip)
{
    SDL_Surface *read, *surf = NULL;
    SDL_RendererLogicalPresentation mode = SDL_LOGICAL_PRESENTATION_DISABLED;
    char path[512];
    int lw = 0, lh = 0;

    SDL_GetRenderLogicalPresentation(ren, &lw, &lh, &mode);
    if (mode != SDL_LOGICAL_PRESENTATION_DISABLED)
        SDL_SetRenderLogicalPresentation(ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
    read = SDL_RenderReadPixels(ren, NULL);
    if (mode != SDL_LOGICAL_PRESENTATION_DISABLED)
        SDL_SetRenderLogicalPresentation(ren, lw, lh, mode);
    if (read) {
        surf = SDL_ConvertSurface(read, SDL_PIXELFORMAT_BGR24);
        SDL_DestroySurface(read);
    }
    shot_path(path, sizeof path, flip);
    if (surf && img_dump_write(path, (const uint8_t *)surf->pixels, (size_t)surf->pitch,
                               (uint32_t)surf->w, (uint32_t)surf->h, 3, 0))
        fprintf(stderr, "[PRESENT] window shot: %s (%dx%d, flip %u)\n",
                path, surf->w, surf->h, flip);
    else
        fprintf(stderr, "[PRESENT] window shot at flip %u failed: %s\n",
                flip, surf ? "not written (an error or the dump budget)" : SDL_GetError());
    SDL_DestroySurface(surf);
}

#ifdef XBOXRECOMP_ENHANCE
/* ── The overlay (nv2a_overlay.h) on the renderer ─────────────────────────
 *
 * This loop is the overlay's one reader on SDL and on the CAMetalLayer: it
 * polls (the strip and toasts compose here), takes the visible lists and
 * draws them, or hands them to fbm_present. The overlay's wake posts the
 * frame event, so a change shows within one loop turn even while the guest
 * does not flip. */

static void ovl_wake(void)
{
    wake_loop();
}

/* Texture 0 is the atlas, 1.. the image slots; each re-made when its gen
 * moves. Premultiplied, linear: a list built for another size is scaled. */
static SDL_Texture *s_ovl_tex[1 + NV2A_OVL_IMAGES];
static uint64_t     s_ovl_tex_gen[1 + NV2A_OVL_IMAGES];
/* Each layer's list in SDL's vertex form, converted again only when its
 * gen or the placement moves. */
static struct ovl_conv {
    SDL_Vertex *v;
    uint32_t cap;
    uint64_t gen;
    uint32_t n;                 /* vertices of list gen */
    SDL_FRect place;
} s_ovl_conv[NV2A_OVL_COUNT];

static SDL_Texture *ovl_texture(SDL_Renderer *ren, uint16_t k)
{
    const uint32_t *px;
    uint32_t w, h;
    uint64_t gen;
    if (k == 0) {
        const struct nv2a_ovl_atlas *a = nv2a_overlay_atlas();
        if (!a)
            return NULL;
        px = a->px, w = a->w, h = a->h, gen = a->gen;
    } else {
        const struct nv2a_ovl_image *im = k <= NV2A_OVL_IMAGES ? nv2a_overlay_image(k) : NULL;
        if (!im || !im->px)
            return NULL;
        px = im->px, w = im->w, h = im->h, gen = im->gen;
    }
    if (s_ovl_tex[k] && s_ovl_tex_gen[k] == gen)
        return s_ovl_tex[k];
    if (s_ovl_tex[k])
        SDL_DestroyTexture(s_ovl_tex[k]);
    s_ovl_tex[k] = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC,
                                     (int)w, (int)h);
    s_ovl_tex_gen[k] = gen;
    if (s_ovl_tex[k]) {
        SDL_SetTextureBlendMode(s_ovl_tex[k], SDL_BLENDMODE_BLEND_PREMULTIPLIED);
        SDL_SetTextureScaleMode(s_ovl_tex[k], SDL_SCALEMODE_LINEAR);
        SDL_UpdateTexture(s_ovl_tex[k], NULL, px, (int)(w * 4));
    }
    return s_ovl_tex[k];
}

/* The visible lists over the whole output at place (output pixels, not
 * the frame's rectangle, so render.scale and the filter leave the size
 * alone), after the frame and before the shot, so a window shot
 * has them. */
static void ovl_draw(SDL_Renderer *ren, const SDL_FRect *place)
{
    const struct nv2a_ovl_list *ls[NV2A_OVL_COUNT];
    SDL_RendererLogicalPresentation mode = SDL_LOGICAL_PRESENTATION_DISABLED;
    int n, i, lw = 0, lh = 0;

    nv2a_overlay_set_placement((int)place->x, (int)place->y, (int)place->w, (int)place->h);
    n = nv2a_overlay_lists(ls);
    if (!n)
        return;
    /* The lists are in output pixels, not the frame's logical size. SDL
     * 3.2 maps each draw by the logical presentation as it is queued (no
     * intermediate target), so turning it off around these draws and back
     * on before the present leaves the frame's draw as it was. Re-check
     * after an SDL bump. */
    SDL_GetRenderLogicalPresentation(ren, &lw, &lh, &mode);
    if (mode != SDL_LOGICAL_PRESENTATION_DISABLED)
        SDL_SetRenderLogicalPresentation(ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
    for (i = 0; i < n; i++) {
        const struct nv2a_ovl_list *l = ls[i];
        float sx = l->out_w ? place->w / (float)l->out_w : 1.0f;
        float sy = l->out_h ? place->h / (float)l->out_h : 1.0f;
        struct ovl_conv *cv = &s_ovl_conv[l->layer < NV2A_OVL_COUNT ? l->layer : 0];
        uint32_t v, end, c;
        if (l->nvtx > cv->cap) {
            SDL_Vertex *nv = (SDL_Vertex *)realloc(cv->v, l->nvtx * sizeof *nv);
            if (!nv)
                continue;
            cv->v = nv;
            cv->cap = l->nvtx;
            cv->gen = 0;
            cv->n = 0;
        }
        /* Converted already unless the list or the placement moved; the
         * list after the one converted, only its vertices that moved (the
         * touch layer's knob). */
        v = 0;
        end = l->nvtx;
        if (!memcmp(&cv->place, place, sizeof *place) && cv->n == l->nvtx) {
            if (cv->gen == l->gen) {
                v = l->nvtx;
            } else if (cv->gen + 1 == l->gen) {
                v = l->dirty_lo;
                end = l->dirty_hi;
            }
        }
        cv->gen = l->gen;
        cv->n = l->nvtx;
        cv->place = *place;
        for (; v < end; v++) {
            const struct nv2a_ovl_vtx *p = &l->vtx[v];
            SDL_Vertex *q = &cv->v[v];
            q->position.x = place->x + p->x * sx;
            q->position.y = place->y + p->y * sy;
            q->tex_coord.x = p->u;
            q->tex_coord.y = p->v;
            q->color.r = (float)(p->rgba & 0xff) / 255.0f;
            q->color.g = (float)((p->rgba >> 8) & 0xff) / 255.0f;
            q->color.b = (float)((p->rgba >> 16) & 0xff) / 255.0f;
            q->color.a = (float)(p->rgba >> 24) / 255.0f;
        }
        for (c = 0; c < l->ncmd; c++) {
            const struct nv2a_ovl_cmd *k = &l->cmd[c];
            SDL_Texture *t = ovl_texture(ren, k->tex);
            SDL_Rect clip;
            if (!t || !k->count)
                continue;
            clip.x = (int)(place->x + k->clip[0] * sx);
            clip.y = (int)(place->y + k->clip[1] * sy);
            clip.w = (int)(k->clip[2] * sx + 0.999f);
            clip.h = (int)(k->clip[3] * sy + 0.999f);
            SDL_SetRenderClipRect(ren, &clip);
            SDL_RenderGeometryRaw(ren, t, &cv->v[0].position.x, sizeof(SDL_Vertex),
                                  &cv->v[0].color, sizeof(SDL_Vertex),
                                  &cv->v[0].tex_coord.x, sizeof(SDL_Vertex),
                                  (int)l->nvtx, l->idx + k->first, (int)k->count, 2);
        }
    }
    SDL_SetRenderClipRect(ren, NULL);
    if (mode != SDL_LOGICAL_PRESENTATION_DISABLED)
        SDL_SetRenderLogicalPresentation(ren, lw, lh, mode);
}

/* The overlay's textures go; the next draw makes them again. */
static void ovl_drop_textures(void)
{
    unsigned k;
    for (k = 0; k <= NV2A_OVL_IMAGES; k++) {
        if (s_ovl_tex[k])
            SDL_DestroyTexture(s_ovl_tex[k]);
        s_ovl_tex[k] = NULL;
        s_ovl_tex_gen[k] = 0;
    }
}

static void ovl_close(void)
{
    unsigned k;
    nv2a_overlay_set_wake(NULL);
    ovl_drop_textures();
    for (k = 0; k < NV2A_OVL_COUNT; k++)
        free(s_ovl_conv[k].v);
    memset(s_ovl_conv, 0, sizeof s_ovl_conv);
}

/* ── The touch controls (src/input/touch.h) on the TOUCH layer ───────────
 *
 * This loop is the layer's one writer: the model is in points, the layer
 * in the placement's output pixels, so each control goes through the
 * window's density and the window-to-output view (present.surface=
 * internal) here. Composed again when the model, the placement or the
 * atlas moved. */

/* What each input shows (D8): the Duke's glyphs, a word on Black and
 * White, the sliders icon on the menu button, an action's label as a
 * word on its pill. */
static void touch_face(const struct xbox_touch_draw_item *d, struct nv2a_ovl_touch_item *o)
{
    static const struct { int16_t src; uint8_t style; const char *label; } k[XBOX_TOUCH_IN_COUNT] = {
        [XBOX_TOUCH_IN_LEFT_STICK] = { NV2A_OVL_SRC_LSTICK, 0, NULL },
        [XBOX_TOUCH_IN_RIGHT_STICK] = { NV2A_OVL_SRC_RSTICK, 0, NULL },
        [XBOX_TOUCH_IN_BLACK] = { 0, NV2A_OVL_TOUCH_BLACK, "BLACK" },
        [XBOX_TOUCH_IN_WHITE] = { 0, NV2A_OVL_TOUCH_WHITE, "WHITE" },
        [XBOX_TOUCH_IN_TILT_CENTRE] = { 0, NV2A_OVL_TOUCH_THEME, "CENTRE" },
        [XBOX_TOUCH_IN_LEFT_TRIGGER] = { INPUT_SRC_LEFT_TRIGGER, 0, NULL },
        [XBOX_TOUCH_IN_RIGHT_TRIGGER] = { INPUT_SRC_RIGHT_TRIGGER, 0, NULL },
        [XBOX_TOUCH_IN_BACK] = { INPUT_SRC_BACK, 0, NULL },
        [XBOX_TOUCH_IN_START] = { INPUT_SRC_START, 0, NULL },
        [XBOX_TOUCH_IN_LEFT_THUMB] = { INPUT_SRC_LEFT_STICK_CLICK, 0, NULL },
        [XBOX_TOUCH_IN_RIGHT_THUMB] = { INPUT_SRC_RIGHT_STICK_CLICK, 0, NULL },
        [XBOX_TOUCH_IN_A] = { INPUT_SRC_SOUTH, 0, NULL },
        [XBOX_TOUCH_IN_B] = { INPUT_SRC_EAST, 0, NULL },
        [XBOX_TOUCH_IN_X] = { INPUT_SRC_WEST, 0, NULL },
        [XBOX_TOUCH_IN_Y] = { INPUT_SRC_NORTH, 0, NULL },
    };
    if (d->input < 0 || d->input >= XBOX_TOUCH_IN_COUNT)
        return;
    o->src = k[d->input].src;
    o->style = k[d->input].style;
    o->label = k[d->input].label;
    if (d->input == XBOX_TOUCH_IN_MENU)
        o->icon = NV2A_OVL_ICON_SLIDERS;
    else if (d->input == XBOX_TOUCH_IN_ACTION)
        o->label = d->label;    /* the snapshot outlives the draw */
}

/* A point of the window into the placement's output pixels. */
static void touch_out(float x, float y, float density, int px, int py, float *ox, float *oy)
{
    int wx = (int)(x * density + 0.5f), wy = (int)(y * density + 0.5f);
    nv2a_overlay_to_output(&wx, &wy);
    *ox = (float)(wx - px);
    *oy = (float)(wy - py);
}

static void touch_compose(void)
{
    static struct nv2a_ovl_touch t;
    /* Static: an action's label points into it until the draw is done. */
    static struct xbox_touch_snapshot s;
    int px, py, pw, ph;

    xbox_TouchSnapshot(&s);
    if (!s.shown) {
        nv2a_overlay_touch_draw(NULL);
        return;
    }
    nv2a_overlay_placement(&px, &py, &pw, &ph);
    memset(&t, 0, sizeof t);
    t.opacity = s.opacity;
    for (int i = 0; i < s.n && t.n < NV2A_OVL_TOUCH_MAX; i++) {
        const struct xbox_touch_draw_item *d = &s.it[i];
        struct nv2a_ovl_touch_item *o = &t.it[t.n++];
        float ex, ey;
        o->kind = d->kind == XBOX_TOUCH_KIND_PILL ? NV2A_OVL_TOUCH_PILL
                : d->kind == XBOX_TOUCH_KIND_STICK ? NV2A_OVL_TOUCH_STICK
                : d->kind == XBOX_TOUCH_KIND_DPAD ? NV2A_OVL_TOUCH_DPAD : NV2A_OVL_TOUCH_BUTTON;
        o->pressed = (uint16_t)d->pressed;
        o->kx = d->kx;
        o->ky = d->ky;
        o->mark = (uint8_t)d->mark;
        touch_face(d, o);
        touch_out(d->x, d->y, s.density, px, py, &o->x, &o->y);
        /* The radius through the same map, so a scaled output keeps the
         * controls' size on the screen. */
        touch_out(d->x + d->r, d->y, s.density, px, py, &ex, &ey);
        o->r = ex - o->x > 1.0f ? ex - o->x : 1.0f;
    }
    /* The editor's chrome (touch-layout-editor D10), after the controls:
     * positions and half sizes through the same map. */
    for (int i = 0; i < s.nc && t.n < NV2A_OVL_TOUCH_MAX; i++) {
        static const uint8_t k_kind[] = {
            [XBOX_TOUCH_CH_TOOL] = NV2A_OVL_TOUCH_TOOL,
            [XBOX_TOUCH_CH_HANDLE] = NV2A_OVL_TOUCH_HANDLE,
            [XBOX_TOUCH_CH_TEXT] = NV2A_OVL_TOUCH_TEXT,
            [XBOX_TOUCH_CH_PANEL] = NV2A_OVL_TOUCH_PANEL,
            [XBOX_TOUCH_CH_GRID] = NV2A_OVL_TOUCH_GRID,
        };
        const struct xbox_touch_chrome *c = &s.c[i];
        struct nv2a_ovl_touch_item *o = &t.it[t.n++];
        float ex, ey;
        if (c->kind < 0 || c->kind > XBOX_TOUCH_CH_GRID) {
            t.n--;
            continue;
        }
        o->kind = k_kind[c->kind];
        o->pressed = (uint16_t)(c->on != 0);
        o->label = c->text[0] ? c->text : NULL;
        touch_out(c->x, c->y, s.density, px, py, &o->x, &o->y);
        touch_out(c->x + c->w, c->y + c->h, s.density, px, py, &ex, &ey);
        o->r = ex - o->x > 1.0f ? ex - o->x : 1.0f;
        o->h = ey - o->y > 1.0f ? ey - o->y : 1.0f;
    }
    nv2a_overlay_touch_draw(&t);
}

/* One pass: what the window knows into the show/hide machine (D6), then
 * the layer composed when something moved. Host-neutral, so Linux (the
 * Deck's screen, touch_test) and later Android run what iOS runs.
 * Returns the machine's state: OFF leaves the banner its own rule. */
static int touch_sync(SDL_Window *win, int key_down)
{
    static uint64_t atlas;
    static int place[4];
    const struct xbox_touch_config *c = xbox_TouchConfig();
    struct xbox_touch_inputs in;
    int moved, p[4];
    uint64_t a;

    if ((!c || !c->enabled) && xbox_TouchState() == XBOX_TOUCH_VIS_OFF)
        return XBOX_TOUCH_VIS_OFF;
    memset(&in, 0, sizeof in);
    in.enabled = c && c->enabled && nv2a_overlay_layer_armed(NV2A_OVL_TOUCH);
    in.polled_ms = xbox_InputSdlFirstReadMs();
    in.pads = xbox_InputSdlPadsOpen();
    /* A keyboard the player turned off (input.keyboard) does not play. */
    in.kbd = xbox_InputKeyboardOn() && SDL_HasKeyboard();
    in.key_down = key_down;
    in.menu_open = (nv2a_overlay_visible() >> NV2A_OVL_MENU) & 1u;
    moved = xbox_TouchSdlSync(win, &in);
    nv2a_overlay_placement(&p[0], &p[1], &p[2], &p[3]);
    a = nv2a_overlay_atlas_gen();
    if (moved || a != atlas || memcmp(p, place, sizeof p)) {
        atlas = a;
        memcpy(place, p, sizeof p);
        touch_compose();
    }
    return xbox_TouchState();
}
#endif /* XBOXRECOMP_ENHANCE */

/* The renderer, or the layer's resources; the window goes after. */
static void close_present(SDL_Renderer *ren)
{
#ifdef XBOXRECOMP_ENHANCE
    ovl_close();
#endif
#if defined(__APPLE__)
    if (s_layer) {
        fbm_destroy();
        s_layer = 0;
        return;
    }
#endif
    if (ren)
        SDL_DestroyRenderer(ren);
}

/* present.filter changed live on the renderer path (layer mode passes the
 * filter to fbm_present at each present): the texture's scale mode, and the
 * logical presentation that integer placement does without. */
static void present_filter_set(SDL_Renderer *ren, SDL_Texture *tex, uint32_t w, uint32_t h,
                               int filter)
{
    if (!ren)
        return;
    if (tex)
        SDL_SetTextureScaleMode(tex, filter == NV2A_PRESENT_LINEAR ? SDL_SCALEMODE_LINEAR
                                                                   : SDL_SCALEMODE_NEAREST);
    if (filter == NV2A_PRESENT_INTEGER)
        SDL_SetRenderLogicalPresentation(ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
    else if (tex)
        SDL_SetRenderLogicalPresentation(ren, (int)w, (int)h,
                                         SDL_LOGICAL_PRESENTATION_LETTERBOX);
}

#if defined(__APPLE__)
#if !TARGET_OS_IPHONE
/* Whether present.fullscreen is a borderless window over the display (as
 * the D3D11 popup is) rather than a Spaces fullscreen. SDL3 defaults
 * SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES on, which makes every fullscreen
 * a new Space: a slide animation at start and at every switch, and a
 * switch macOS skips for an app that is not frontmost while SDL reports
 * success, so a live switch (the menu, opts_at) did nothing.
 * SDL_RaiseWindow before the switch is not the fix: whether a background
 * app may come forward is macOS's call (it may only bounce the Dock
 * icon), and a menu switch should not steal focus. Without Spaces SDL
 * makes the same window borderless at the display's size in place, above
 * the menu bar and the Dock, but the title bar's green button then zooms
 * instead. So stock runs keep Spaces, and the green button and
 * Ctrl-Cmd-F behave as in any Mac app; a run that asks for fullscreen
 * itself (fullscreen configured, the in-game menu armed, or opts_at)
 * goes borderless. SDL_VIDEO_MAC_FULLSCREEN_SPACES in the environment
 * wins over either (SDL reads the hint's environment variable first).
 * SDL caches the hint when Cocoa video starts, so it has to be set
 * before SDL_Init(SDL_INIT_VIDEO). Returns why the run goes borderless,
 * for the log, or NULL. */
static const char *mac_spaces_off(void)
{
    if (nv2a_host_opts()->fullscreen)
        return "present.fullscreen";
    if (recomp_env(RENV_OPTS_AT))
        return "opts_at";
#ifdef XBOXRECOMP_ENHANCE
    if (nv2a_overlay_layer_armed(NV2A_OVL_MENU))
        return "the menu can switch it";
#endif
    return NULL;
}
#endif

/* SDL puts a fullscreen window without Spaces above the menu bar and the
 * Dock and leaves it there when the app loses focus, so after Cmd-Tab the
 * game would still cover the display while keys go to an app nobody can
 * see. The D3D11 popup is not topmost, and Alt-Tab uncovers the desktop;
 * this does the same here: the normal level while the window has no
 * focus, back above the menu bar when it has. Checked on every pass (the
 * level is read, not remembered), so SDL raising it again on its own is
 * undone at once. SDL_HINT_ALLOW_TOPMOST=0 is not the fix: the menu bar
 * and the Dock would then draw over the focused game. */
static void mac_fullscreen_level(SDL_Window *win, int full, int spaces_off)
{
    int top;

    if (!full || !spaces_off)
        return;
    top = (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) != 0;
    if (fbm_window_level(win, top))
        fprintf(stderr, "[PRESENT] macOS fullscreen: %s\n",
                top ? "focused, above the menu bar" : "no focus, normal window level");
}
#endif

/* Swap mode: the drawable's pixel size, for the backend's swap chain. */
static void swap_size_note(SDL_Window *win)
{
    int w = 0, h = 0;
    if (SDL_GetWindowSizeInPixels(win, &w, &h) && w > 0 && h > 0
        && w <= 0xFFFF && h <= 0xFFFF)
        __atomic_store_n(&s_swap_size, (uint32_t)w << 16 | (uint32_t)h, __ATOMIC_RELAXED);
}

/* Swap mode, once a loop turn: a client size the backend asked for
 * (present.surface=internal), in pixels, made in SDL's points; a fullscreen
 * window keeps the display's. Then the drawable as it is now. */
static void swap_sync(SDL_Window *win)
{
    uint32_t req = __atomic_exchange_n(&s_swap_req, 0, __ATOMIC_RELAXED);
    if (req && !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN)) {
        float d = SDL_GetWindowPixelDensity(win);
        if (d <= 0.0f)
            d = 1.0f;
        if (!SDL_SetWindowSize(win, (int)((float)(req >> 16) / d + 0.5f),
                               (int)((float)(req & 0xFFFF) / d + 0.5f)))
            fprintf(stderr, "[PRESENT] swap window resize to %ux%u failed (%s)\n",
                    req >> 16, req & 0xFFFF, SDL_GetError());
    }
    swap_size_note(win);
}

/* SDL_PushEvent may be called from any thread. */
static int post_quit(const char *why)
{
    SDL_Event q;

    (void)why;
    memset(&q, 0, sizeof q);
    q.type = SDL_EVENT_QUIT;
    return SDL_PushEvent(&q) ? 1 : 0;
}

#if XBOX_HOST_IOS
/* "Connect a game controller": an iPad has no pad and often no keyboard,
 * and a title waiting at its first screen looks hung without one. Shown
 * once the title has read the host pads for this long with no pad open
 * and no keyboard it plays with; a pad or keyboard taking it away. Host pads off (a
 * script, RECOMP_HOST_PAD=0) means no read, so no notice.
 *
 * A keyboard counts once it has sent a key (key_seen). SDL lists a
 * keyboard on iPadOS whenever GCKeyboard.coalescedKeyboard exists, and
 * that is not proof a player has one in hand: a folio folded behind the
 * iPad, or a Mac's keyboard lent through Universal Control, is listed too.
 * The pad-less test iPad listed one on every stock launch, which kept the
 * notice away. A keyboard player sees the banner until the first key. */
#define CONTROLLER_NOTICE_MS 3000

static void controller_notice(SDL_Window *win, int *shown, uint64_t *checked, int key_seen)
{
    uint64_t now = now_ns(CLOCK_MONOTONIC) / 1000000ull;
    uint64_t first = xbox_InputSdlFirstReadMs();
    int pads, listed, kbd, want;

    if (!first || now - first < CONTROLLER_NOTICE_MS || now - *checked < 250)
        return;
    *checked = now;
    pads = xbox_InputSdlPadsOpen();
    /* A keyboard the player turned off (input.keyboard, RECOMP_KEYBOARD=0)
     * does not play the game. */
    listed = SDL_HasKeyboard();
    kbd = xbox_InputKeyboardOn() && listed && key_seen;
    want = !pads && !kbd;
    if (want == *shown)
        return;
    if (want) {
        xbox_IosNotice(win, XBOX_IOS_NOTICE_BANNER, "Connect a game controller");
        fprintf(stderr, "[INPUT] notice: connect a game controller (no pad; keyboard %s)\n",
                !listed ? "none" : !xbox_InputKeyboardOn() ? "off" : "listed, no key yet");
    } else if (*shown > 0) {
        xbox_IosNotice(win, XBOX_IOS_NOTICE_BANNER, NULL);
        fprintf(stderr, "[INPUT] notice cleared: %s\n", pads ? "a pad connected" : "a keyboard key");
    } else {
        /* The first look found one (*shown was -1): said once, so a log
         * tells why there was no notice. */
        fprintf(stderr, "[INPUT] no controller notice: %d pad(s), %s\n", pads,
                kbd ? "a keyboard in use" : "no keyboard in use");
    }
    *shown = want;
}
#endif

#if XBOX_HOST_MOBILE
/* The app's lifecycle (host_lifecycle.h). SDL calls a watch as it queues
 * the event. On iOS that is inside the UIKit callback on the main thread:
 * the GPU work has to be off the queue before the callback returns, and a
 * queued event would only be read after it. On Android the Java side only
 * posts onPause, onResume, onTrimMemory and onDestroy; SDL queues them on
 * this thread, inside Android_PumpEvents, and with its default
 * SDL_HINT_ANDROID_BLOCK_ON_PAUSE that pump then blocks in SDL_PollEvent
 * until the resume. The watch still runs before the block, so the gating
 * is the same on both.
 *
 * Android, unlike iOS, does not end the process after onDestroy: SDL's
 * Java side waits a second for this thread, then leaves the process alive
 * with the guest parked and 4 GB held, and the next launch's onCreate only
 * System.exit()s it, so the player's tap seems to do nothing. The app ends
 * itself there instead, once the logs are flushed. */
#if XBOX_HOST_ANDROID
static void android_end(const char *why)
{
    fprintf(stderr, "[PRESENT] %s: ending the process\n", why);
    xbox_HostTerminating();
    _exit(0);
}
#endif

#if XBOX_HOST_ANDROID
/* The display rate for the window (RECOMP_DEBUG=display_rate, default the
 * guest's 60 Hz). A phone panel left at 90 Hz shows each 60 Hz frame for
 * one refresh, then two (11 and 22 ms on the Moto): the motion
 * judders at a steady 60 flips/s, and a guest flip a few ms late lands
 * a whole refresh later. The activity's xbrDisplayRate sets the window's
 * preferred display mode, an app request the system honours below the
 * user's minimum rate; a surface's ANativeWindow_setFrameRate vote stays
 * inside that range and left the Moto, set to 90 Hz, at 90. Asked again
 * for each ANativeWindow SDL makes (a rotation) and after each resume
 * (lifecycle_watch clears s_rate_asked: a new surface can come back at
 * the old one's address), in case the activity was made again; this runs
 * on every loop and costs a property read when nothing changed. */
static void *s_rate_asked;

static void android_display_rate(SDL_Window *win)
{
    static int hz = -1;
    void *aw;
    JNIEnv *env;
    jobject act;
    jclass cls;
    jmethodID mid;

    if (hz < 0) {
        const char *e = recomp_env(RENV_DISPLAY_RATE);
        hz = e && *e ? atoi(e) : 60;
        if (hz < 0 || hz > 240)
            hz = 60;
        if (!hz)
            fprintf(stderr, "[PRESENT] display_rate=0: the panel keeps its own rate\n");
    }
    if (!hz)
        return;
    aw = SDL_GetPointerProperty(SDL_GetWindowProperties(win),
                                SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    if (!aw || aw == __atomic_load_n(&s_rate_asked, __ATOMIC_RELAXED))
        return;
    __atomic_store_n(&s_rate_asked, aw, __ATOMIC_RELAXED);
    env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    act = env ? (jobject)SDL_GetAndroidActivity() : NULL;
    if (!act) {
        fprintf(stderr, "[PRESENT] display rate: no activity to ask\n");
        return;
    }
    /* From the activity object, not FindClass: on this thread FindClass
     * sees only the system's classes. */
    cls = (*env)->GetObjectClass(env, act);
    mid = (*env)->GetMethodID(env, cls, "xbrDisplayRate", "(F)V");
    if (mid)
        (*env)->CallVoidMethod(env, act, mid, (jfloat)hz);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        mid = NULL;
    }
    fprintf(stderr, "[PRESENT] display rate: %d Hz asked of the activity%s\n", hz,
            mid ? "" : " (it has no xbrDisplayRate)");
    (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, act);
}
#endif

static bool lifecycle_watch(void *ud, SDL_Event *ev)
{
    (void)ud;
    switch (ev->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
        /* A finger held on the stick as the app leaves must not stay
         * held for the title while it is away. */
        xbox_TouchSdlSuspend();
        xbox_HostSuspend();
        break;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
#if XBOX_HOST_ANDROID
        __atomic_store_n(&s_rate_asked, NULL, __ATOMIC_RELAXED);   /* asked again */
#endif
        xbox_HostResume();
        break;
    case SDL_EVENT_LOW_MEMORY:
        xbox_HostLowMemory();
        break;
    case SDL_EVENT_TERMINATING:
        fprintf(stderr, "[PRESENT] the system is ending the app\n");
#if XBOX_HOST_ANDROID
        android_end("terminating");
#else
        xbox_HostTerminating();
#endif
        break;
    default:
        break;
    }
    return true;
}
#endif

/* The guest without a window. A d3d11 run in the dxvk-native build has no
 * window of its own to fall back on (the backend presents only to the one
 * lent here), so it draws with the CPU rasteriser instead of staying black
 * (pb_backend_demote, said once). */
static int run_headless(int (*guest_main)(void), const char *why)
{
#ifdef XBOXRECOMP_DXVK_NATIVE
    /* Only d3d11 needs the window: a gles run in a build with both draws
     * on a surfaceless context. */
    if (pb_backend_is("d3d11"))
        pb_backend_demote(why);
#else
    (void)why;
#endif
    return guest_main();
}

int xbox_HostWindowMain(int (*guest_main)(void))
{
    SDL_Window *win;
    SDL_Renderer *ren = NULL;
    SDL_Texture *tex = NULL;
    SDL_Texture *frame = NULL;   /* what is drawn: tex, or a slot's image (s_imp) */
    struct fbg_import imp[3];    /* GL image mode: each slot's image, imported */
    uint32_t tex_w = 0, tex_h = 0, tex_bpp = 0;
    uint64_t shown_seq = 0, presents = 0, dropped_base = 0;
    uint64_t t_start, cpu_start, t_stat, cpu_stat, pres_stat = 0, flips_stat = 0;
    struct xbox_title_clock title_clock = {0};
    int title_stats = recomp_env_on(RENV_TITLE_STATS);
    uint64_t upload_ns = 0;
    /* Stock: wait for the display unless RECOMP_PRESENT_VSYNC turns it off;
     * present.vsync replaces it (nv2a_host_vsync). */
    int vsync_stock = nv2a_host_vsync_stock(recomp_env(RENV_PRESENT_VSYNC), 1);
    int vsync = nv2a_host_vsync(vsync_stock);
    int vsync_refused = -1;   /* the value the renderer last refused */
    int stats = recomp_env_on(RENV_PRESENT_STATS);
    int scale = recomp_env(RENV_WINDOW_SCALE) ? atoi(recomp_env(RENV_WINDOW_SCALE)) : 2;
    int quit = 0, guest_done = 0, dirty = 0, shoot = 0, remake = 0;
    int touch_state = 0;         /* XBOX_TOUCH_VIS_OFF: the banner's own rule */
#if XBOX_HOST_MOBILE
    int away = 0;
#endif
#if XBOX_HOST_IOS
    int quit_noted = 0, notice = -1, key_seen = 0;
    uint64_t notice_checked = 0;
#endif
    double quit_after = recomp_env(RENV_WINDOW_QUIT_AFTER)
                      ? atof(recomp_env(RENV_WINDOW_QUIT_AFTER)) : 0.0;
    uint32_t shown_flip = 0;
    const struct nv2a_host_opts *eo = nv2a_host_opts();

    memset(imp, 0, sizeof imp);
    int filter = eo->present_filter;
    int full = eo->fullscreen;   /* present.fullscreen as last applied here */
#if defined(__APPLE__)
    int spaces_off = 0;          /* fullscreen is borderless, not a Space */
#endif
    uint32_t opts_gen = nv2a_host_opts_gen();
    SDL_FRect dst;               /* integer: where the frame goes */
    int dst_ok = 0, out_w = 0, out_h = 0;
#ifdef XBOXRECOMP_ENHANCE
    uint64_t ovl_seen = 0;       /* nv2a_overlay_poll's value at the last draw */
#endif

    /* Ctrl-C and SIGTERM keep their default meaning (benches rely on it);
     * SDL would turn them into SDL_EVENT_QUIT. Set before the headless
     * return: audio and input start SDL subsystems in headless runs too. */
    xbox_sdl_env_compat();
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
#ifdef XBOXRECOMP_ENHANCE
    if (title_stats)
        nv2a_stats_use(NV2A_STATS_TITLE, 1);
#endif
    if (recomp_env_on(RENV_HEADLESS))
        return run_headless(guest_main, "RECOMP_HEADLESS");
    shot_parse();

#if defined(__APPLE__) && !TARGET_OS_IPHONE
    {
        const char *why = mac_spaces_off();
        /* The environment's value outranks a normal-priority hint, and
         * SDL_SetHint then fails: say what the run really gets. */
        if (why && SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0"))
            fprintf(stderr, "[PRESENT] macOS fullscreen: borderless, no Spaces (%s)\n",
                    why);
        else if (why)
            fprintf(stderr, "[PRESENT] macOS fullscreen: Spaces kept"
                            " (SDL_VIDEO_MAC_FULLSCREEN_SPACES in the environment)\n");
        spaces_off = !SDL_GetHintBoolean(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, true);
    }
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "[PRESENT] SDL video unavailable (%s); running headless\n",
                SDL_GetError());
        return run_headless(guest_main, "SDL video unavailable");
    }
    if (scale < 1 || scale > 8)
        scale = 2;
    {
        /* Fullscreen with a NULL display mode is SDL3's borderless desktop
         * fullscreen; set after creation. */
        SDL_WindowFlags wflags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY
                               | (eo->fullscreen ? SDL_WINDOW_FULLSCREEN : 0);
#if XBOX_HOST_IOS
        /* SDL's view controller shows the status bar over a window that is
         * neither fullscreen nor borderless, whatever Info.plist says; a
         * UIKit window fills the screen either way. */
        wflags |= SDL_WINDOW_BORDERLESS;
#endif
        /* display.aspect: the padded frame's shape (854x480 at 16:9). */
        int win_w = (int)nv2a_host_window_w(640, 480, (unsigned)scale);
#ifdef XBOXRECOMP_DXVK_NATIVE
        /* The D3D11 backend over dxvk-native presents to the window itself
         * (DXVK_WSI_DRIVER=SDL3 takes the SDL_Window * as the HWND): a
         * Vulkan window, and no renderer to fight its swap chain for it. */
        if (pb_backend_is("d3d11")) {
            win = SDL_CreateWindow(window_name(), win_w, 480 * scale,
                                   wflags | SDL_WINDOW_VULKAN);
            if (win && eo->fullscreen)
                SDL_SetWindowFullscreenMode(win, NULL);
            if (win) {
                s_swap_win = win;
            } else {
                fprintf(stderr, "[PRESENT] Vulkan window failed (%s);"
                        " SDL renderer\n", SDL_GetError());
                pb_backend_demote("Vulkan window failed");
            }
        }
#endif
#if defined(__APPLE__)
        /* The Metal backend's frames stay on the GPU: a CAMetalLayer window
         * the backend blits into (fb_present_metal.m), unless
         * metal_present=readback asks for the renderer and readback. */
        const char *mp = recomp_env(RENV_METAL_PRESENT);
        if (pb_backend_is("metal") && !(mp && !strcasecmp(mp, "readback"))) {
            char why[256] = "";
            win = SDL_CreateWindow(window_name(), win_w, 480 * scale,
                                   wflags | SDL_WINDOW_METAL);
            if (win && eo->fullscreen)
                SDL_SetWindowFullscreenMode(win, NULL);
            if (!win)
                snprintf(why, sizeof why, "%s", SDL_GetError());
            else if (fbm_create(win, vsync, s_shot_n > 0, why, sizeof why))
                s_layer = dirty = 1;   /* paint black before the first frame */
            if (!s_layer) {
                fbm_destroy();
                if (win)
                    SDL_DestroyWindow(win);
                fprintf(stderr, "[PRESENT] window up: CAMetalLayer unavailable (%s);"
                        " SDL renderer, readback present\n", why);
            }
        }
#endif
        /* The OpenGL ES backend's window (XBOXRECOMP_PB_GLES, not written
         * yet) goes here, as the Vulkan window above is lent to D3D11: an
         * SDL_WINDOW_OPENGL window and its EGL context lent to the backend,
         * which then presents itself (s_swap_win), with the SDL renderer
         * below as its fallback. Until then a gles run is a cpu run
         * (pb_backend_built) and takes the renderer. */
        if (!s_layer && !s_swap_win) {
            win = SDL_CreateWindow(window_name(), win_w, 480 * scale, wflags);
            if (win && eo->fullscreen)
                SDL_SetWindowFullscreenMode(win, NULL);
            ren = win ? SDL_CreateRenderer(win, NULL) : NULL;
            if (ren && vsync && !SDL_SetRenderVSync(ren, 1))
                fprintf(stderr, "[PRESENT] renderer vsync unavailable (%s)\n",
                        SDL_GetError());
            if (!ren) {
                fprintf(stderr, "[PRESENT] SDL window/renderer failed (%s); running headless\n",
                        SDL_GetError());
                if (win)
                    SDL_DestroyWindow(win);
                SDL_QuitSubSystem(SDL_INIT_VIDEO);
                return run_headless(guest_main, "SDL window failed");
            }
        }
    }
    if (s_swap_win) {
        /* The display's size, for present.fullscreen's surface; the swap
         * chain's vsync is the backend's (present.vsync). */
        const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(win));
        swap_size_note(win);
        if (dm) {
            float d = dm->pixel_density > 0.0f ? dm->pixel_density : 1.0f;
            uint32_t dw = (uint32_t)((float)dm->w * d + 0.5f), dh = (uint32_t)((float)dm->h * d + 0.5f);
            if (dw <= 0xFFFF && dh <= 0xFFFF)
                __atomic_store_n(&s_disp_size, dw << 16 | dh, __ATOMIC_RELAXED);
        }
        fprintf(stderr, "[PRESENT] window up: Vulkan, lent to the D3D11 swap chain (%ux%u px);"
                " guest runs on a pthread\n", s_swap_size >> 16, s_swap_size & 0xFFFF);
    } else if (s_layer) {
        fprintf(stderr, "[PRESENT] window up: CAMetalLayer (zero-copy), vsync %s;"
                " guest runs on a pthread\n", vsync ? "on" : "off");
    } else {
        const char *rn = SDL_GetRendererName(ren);
        fprintf(stderr, "[PRESENT] window up: SDL %s renderer, vsync %s;"
                " guest runs on a pthread\n", rn ? rn : "?", vsync ? "on" : "off");
#if XBOX_HOST_ANDROID
        {
            /* The GLES backend's frames without a readback;
             * the backend decides whether it sends images. */
            char why[96];
            s_glimg = fbg_init(ren, why, sizeof why);
            if (!s_glimg)
                fprintf(stderr, "[PRESENT] window images off: %s\n", why);
        }
#endif
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
        SDL_RenderClear(ren);
        SDL_RenderPresent(ren);
        /* The renderer scales into the window itself; present.surface is
         * for the D3D11 swap chain and the CAMetalLayer. */
        if (eo->present_surface == NV2A_PRESENT_SURFACE_INTERNAL)
            fprintf(stderr, "[PRESENT] present.surface=internal ignored (SDL presenter)\n");
    }

    s_guest_done_event = SDL_RegisterEvents(2);
    if (s_guest_done_event == 0) {
        fprintf(stderr, "[PRESENT] SDL_RegisterEvents failed; running headless\n");
        close_present(ren);
        s_swap_win = NULL;   /* the backend's init must not adopt a dead window */
        SDL_DestroyWindow(win);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return run_headless(guest_main, "SDL_RegisterEvents failed");
    }
    s_frame_event = s_guest_done_event + 1;
#ifdef XBOXRECOMP_ENHANCE
    /* In swap mode the backend's present is the overlay's one reader and
     * names itself (ovl_present); this loop only feeds it input. */
    if (!s_swap_win) {
        nv2a_overlay_set_presenter(s_layer ? "Metal" : "SDL");
        nv2a_overlay_set_wake(ovl_wake);
    }
    /* The video is up and the guest not started: the display probe that
     * waited for it runs now, and the atlas is baked for it. */
    nv2a_overlay_display_ready();
#endif
    s_guest_main = guest_main;
    xbox_InputSetMainPump(1);
    xbox_InputSdlInit(win);
    xbox_log_thread_role("sdl-main", 0);
    s_running = 1;
    if (!start_guest()) {
        fprintf(stderr, "[PRESENT] cannot start the guest thread; running headless\n");
        s_running = 0;
        xbox_InputSetMainPump(0);
        close_present(ren);
        s_swap_win = NULL;   /* the backend's init must not adopt a dead window */
        SDL_DestroyWindow(win);
        return run_headless(guest_main, "no guest thread");
    }

    t_start = t_stat = now_ns(CLOCK_MONOTONIC);
    cpu_start = cpu_stat = now_ns(CLOCK_THREAD_CPUTIME_ID);
#if XBOX_HOST_ANDROID
    /* SDL 3.4's wait spins on Android: each pump inside it queues a poll
     * sentinel, the queueing sends the lifecycle WAKE, and the wait for
     * the next lifecycle event returns at once. The loop then held a whole
     * core (on the Mali phone, one of its two big ones, 20% of the app's
     * cycles in clock_gettime and the event mutex). Without the sentinel
     * the wait blocks until an event comes (a frame's wake, a touch, a
     * key) or its 100 ms; nothing here reads the sentinel. */
    SDL_SetEventEnabled(SDL_EVENT_POLL_SENTINEL, false);
#endif
#if XBOX_HOST_MOBILE
    if (!SDL_AddEventWatch(lifecycle_watch, NULL))
        fprintf(stderr, "[PRESENT] lifecycle watch failed (%s): no pause in the"
                " background\n", SDL_GetError());
#endif

    /* A quit asked for on another thread (RECOMP_DEBUG=pad_quit) comes as
     * the close button's SDL_EVENT_QUIT, so the window ends the run here. */
    recomp_quit_set(post_quit);
    while (!quit && !guest_done) {
        SDL_Event ev;
        uint64_t seq;
        int key_down = 0;

        /* One event loop for the window and the controllers: SDL_PumpEvents
         * (inside the wait) also updates the game controllers, which
         * xinput_device.c then only reads. */
        if (SDL_WaitEventTimeout(&ev, 100)) {
            do {
                int touch_took = 0;
#ifdef XBOXRECOMP_ENHANCE
                /* Fingers into the touch controls; under touch_test the
                 * left mouse button is one, and the mouse does not see it. */
                touch_took = xbox_TouchSdlEvent(&ev);
                /* Sensor samples for tilt steering (Android and iOS, and
                 * only while it is on). */
                xbox_TiltSdlEvent(&ev);
#endif
                /* Keys and the mouse for port 0, and the window events
                 * that release them; both only read the event. */
                xbox_InputSdlEvent(&ev);
                if (!touch_took)
                    xbox_InputSdlMouseEvent(&ev);
                xbox_InputSdlTextEvent(&ev);
                if (ev.type == SDL_EVENT_KEY_DOWN)
                    key_down = 1;
#if XBOX_HOST_ANDROID
                /* Back (SDL_HINT_ANDROID_TRAP_BACK_BUTTON, set by the host)
                 * opens the menu as the touch menu button does; it never
                 * ends the app. */
                if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.scancode == SDL_SCANCODE_AC_BACK
                        && !ev.key.repeat && !xbox_TouchMenuRequest())
                    fprintf(stderr, "[PRESENT] Back: no menu in this build\n");
#endif
#if XBOX_HOST_IOS
                if (ev.type == SDL_EVENT_KEY_DOWN)
                    key_seen = 1;
#endif
                if (ev.type == SDL_EVENT_QUIT) {
#if XBOX_HOST_ANDROID
                    /* onDestroy (or the pad quit, RECOMP_WINDOW_QUIT_AFTER):
                     * see android_end. */
                    android_end("quit");
#elif XBOX_HOST_IOS
                    /* An iOS app does not end itself: the system ends it
                     * (TERMINATING, then this) and the watch has flushed
                     * the logs. The pad quit and RECOMP_WINDOW_QUIT_AFTER
                     * come here too and are ignored. */
                    if (!quit_noted) {
                        quit_noted = 1;
                        fprintf(stderr, "[PRESENT] quit ignored: the system ends an iOS app\n");
                    }
#else
                    quit = 1;
#endif
                } else if (ev.type == s_guest_done_event)
                    guest_done = 1;
                else if (ev.type == s_frame_event)
                    __atomic_store_n(&s_wake_pending, 0, __ATOMIC_RELEASE);
                else if (ev.type == SDL_EVENT_WINDOW_EXPOSED
                         || ev.type == SDL_EVENT_WINDOW_RESIZED
                         || ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
                    dirty = 1;
                else if ((ev.type == SDL_EVENT_RENDER_DEVICE_RESET
                          || ev.type == SDL_EVENT_RENDER_TARGETS_RESET) && ren) {
                    /* The GL context was lost (Android can lose it across a
                     * pause; a desktop driver reset can too): the textures
                     * are remade from the frame in its slot and redrawn. */
                    fprintf(stderr, "[PRESENT] renderer %s reset: remaking the textures\n",
                            ev.type == SDL_EVENT_RENDER_DEVICE_RESET ? "device" : "targets");
                    if (tex)
                        SDL_DestroyTexture(tex);
                    tex = NULL;
                    frame = NULL;
                    tex_w = tex_h = tex_bpp = 0;
                    if (ev.type == SDL_EVENT_RENDER_DEVICE_RESET) {
                        int k;
                        for (k = 0; k < 3; k++)
                            fbg_drop(&imp[k], 0);   /* GL names gone with the context */
                        /* Fences of the old context are not waited for. */
                        __atomic_add_fetch(&s_glgen, 1, __ATOMIC_RELEASE);
                    }
                    remake = 1;
#ifdef XBOXRECOMP_ENHANCE
                    ovl_drop_textures();
#endif
                    dirty = 1;
                }
            } while (SDL_PollEvent(&ev));
        }
#if XBOX_HOST_ANDROID
        android_display_rate(win);
#endif
        /* The capture can change on the poll thread (the release key, a
         * script); relative mode has to be set here, on the window's. */
        xbox_InputSdlMouseSync(win);
        /* Text input for a menu field, asked for on the guest's thread;
         * SDL wants it started and stopped on this one. */
        xbox_InputSdlTextSync(win);
        /* The menu's Open exports folder, asked for on the guest's thread. */
        xbox_HostOpenSdlSync();
#if defined(__APPLE__)
        mac_fullscreen_level(win, full, spaces_off);
#endif
        /* Pads come and go here, on the thread that pumps their events
         * (xinput_device.c says why it cannot be a poll thread). */
        xbox_InputSdlPadSync();
#ifdef XBOXRECOMP_ENHANCE
        touch_state = touch_sync(win, key_down);
        /* The sensors open and close with tilt.enabled, here, on the
         * thread that pumps their events. */
        xbox_TiltSdlSync();
#else
        (void)key_down;
#endif
#if !XBOX_HOST_IOS
        (void)touch_state;   /* no banner away from iOS */
#else
        /* The touch controls take the banner's place (D6): it runs only
         * while they are off, by touch.controls, a build without the
         * enhancements layer or a layer that failed to arm. */
        if (touch_state == 0) {
            controller_notice(win, &notice, &notice_checked, key_seen);
        } else if (notice > 0) {
            xbox_IosNotice(win, XBOX_IOS_NOTICE_BANNER, NULL);
            fprintf(stderr, "[INPUT] notice cleared: the touch controls\n");
            notice = -1;
        }
        /* The app switcher's snapshot can leave SDL's window at another
         * size after a trip to the background (ios_notice.h). */
        if (xbox_IosWindowFit(win))
            dirty = 1;
#endif
        if (s_swap_win)
            swap_sync(win);
        /* Live present options (nv2a_host_opts_request): the walker applies
         * them at a flip and bumps the gen; the window and its renderer are
         * this thread's, so the change is made here. A new frame wakes the
         * loop, so it shows within a flip of the apply. */
        if (nv2a_host_opts_gen() != opts_gen) {
            opts_gen = nv2a_host_opts_gen();   /* acquire: the fields below are new */
            if (eo->present_filter != filter) {
                filter = eo->present_filter;
                present_filter_set(ren, frame, tex_w, tex_h, filter);
                dst_ok = 0;
                dirty = 1;
            }
            if (eo->fullscreen != full) {
                int want = eo->fullscreen;
                /* NULL mode: borderless desktop, as at creation. A failed
                 * switch keeps `full`, so the next gen change tries again. */
                if (want)
                    SDL_SetWindowFullscreenMode(win, NULL);
                if (!SDL_SetWindowFullscreen(win, want)) {
                    fprintf(stderr, "[PRESENT] present.fullscreen=%s failed (%s)\n",
                            want ? "on" : "off", SDL_GetError());
                } else {
                    full = want;
                    fprintf(stderr, "[PRESENT] present.fullscreen=%s (live)\n",
                            full ? "on" : "off");
                }
                dirty = 1;
            }
        }

        /* present.vsync from the menu: the renderer and the layer are this
         * thread's. The D3D11 swap chain's is the backend's own. */
        /* A renderer that refuses keeps its vsync; vsync_refused stops the
         * loop asking again each frame until the menu picks another value. */
        int want_vsync = nv2a_host_vsync(vsync_stock);
        if (!s_swap_win && want_vsync != vsync && want_vsync != vsync_refused) {
            int ok = 1;
#if defined(__APPLE__)
            if (s_layer)
                fbm_set_vsync(want_vsync);
            else
#endif
            if (!SDL_SetRenderVSync(ren, want_vsync)) {
                ok = 0;
                vsync_refused = want_vsync;
                fprintf(stderr, "[PRESENT] present.vsync: renderer vsync %s failed (%s),"
                        " stays %s\n", want_vsync ? "on" : "off", SDL_GetError(),
                        vsync ? "on" : "off");
            }
            if (ok) {
                vsync = want_vsync;
                vsync_refused = -1;
                fprintf(stderr, "[PRESENT] present.vsync: vsync %s (live)\n",
                        vsync ? "on" : "off");
            }
        } else if (want_vsync == vsync) {
            vsync_refused = -1;
        }

        pthread_mutex_lock(&s_lock);
        seq = s_ready_seq;
        if (seq != shown_seq) {
            int t = s_front;
            s_front = s_ready;
            s_ready = t;
        }
        pthread_mutex_unlock(&s_lock);

        if (seq != shown_seq && s_layer) {
            /* Layer mode: the slot is already a GPU texture. */
            dropped_base += seq - shown_seq - 1;
            shown_flip = s_slot[s_front].flip;
            /* A shot still pending (no drawable yet) is taken of this frame,
             * under its own flip number, as for a dropped flip. */
            shoot |= s_shot_n && shot_due(shown_flip);
            shown_seq = seq;
            dirty = 1;
        } else if ((seq != shown_seq || (remake && shown_seq)) && s_slot[s_front].buf) {
            /* GL image mode: the slot's image itself, imported once per
             * buffer; no upload. */
            struct fb_slot *f = &s_slot[s_front];
            uint64_t t0 = now_ns(CLOCK_MONOTONIC);
            SDL_Texture *t, *gone;

            if (seq != shown_seq)
                dropped_base += seq - shown_seq - 1;
            remake = 0;
            shown_flip = f->flip;
            shoot = s_shot_n && shot_due(shown_flip);
            shown_seq = seq;
            gone = NULL;
            t = NULL;
            if (!__atomic_load_n(&s_glimg_bad, __ATOMIC_RELAXED)) {
                gone = imp[s_front].stex;
                t = fbg_import(ren, &imp[s_front], f->buf, f->w, f->h);
            }
            if (!t) {
                /* The backend reads back from its next flip on; until then
                 * the last frame shown stays, unless the import that failed
                 * dropped its texture. */
                if (!__atomic_exchange_n(&s_glimg_bad, 1, __ATOMIC_RELEASE))
                    fprintf(stderr, "[PRESENT] window images off: an import failed;"
                            " the readback from the next frame\n");
                if (frame && frame == gone)
                    frame = NULL;
            }
            /* Each slot's texture keeps its own scale mode: set it on the
             * switch, as integer placement does on its next pass. */
            if (t && t != frame && filter == NV2A_PRESENT_INTEGER)
                dst_ok = 0;
            else if (t && t != frame)
                SDL_SetTextureScaleMode(t, filter == NV2A_PRESENT_LINEAR ? SDL_SCALEMODE_LINEAR
                                                                         : SDL_SCALEMODE_NEAREST);
            if (t && (f->w != tex_w || f->h != tex_h || tex_bpp != 4)) {
                tex_w = f->w;
                tex_h = f->h;
                tex_bpp = 4;
                if (tex)
                    SDL_DestroyTexture(tex);   /* the next bytes frame makes its own */
                tex = NULL;
                if (filter == NV2A_PRESENT_INTEGER)
                    dst_ok = 0;
                else
                    SDL_SetRenderLogicalPresentation(ren, (int)f->w, (int)f->h,
                                                     SDL_LOGICAL_PRESENTATION_LETTERBOX);
            }
            if (t)
                frame = t;
            upload_ns += now_ns(CLOCK_MONOTONIC) - t0;
            dirty = 1;
        } else if (seq != shown_seq || (remake && shown_seq)) {
            struct fb_slot *f = &s_slot[s_front];
            uint64_t t0 = now_ns(CLOCK_MONOTONIC);

            /* A remake (renderer reset) uploads the frame already shown. */
            if (seq != shown_seq)
                dropped_base += seq - shown_seq - 1;
            remake = 0;
            shown_flip = f->flip;
            shoot = s_shot_n && shot_due(shown_flip);
            shown_seq = seq;
            if (!tex || f->w != tex_w || f->h != tex_h || f->bpp != tex_bpp) {
                if (tex)
                    SDL_DestroyTexture(tex);
                tex = SDL_CreateTexture(ren, f->bpp == 4 ? SDL_PIXELFORMAT_XRGB8888
                                                         : SDL_PIXELFORMAT_RGB565,
                                        SDL_TEXTUREACCESS_STREAMING,
                                        (int)f->w, (int)f->h);
                tex_w = f->w;
                tex_h = f->h;
                tex_bpp = f->bpp;
                /* SDL3 textures start linear; the stock look is nearest. */
                if (tex)
                    SDL_SetTextureScaleMode(tex, filter == NV2A_PRESENT_LINEAR
                                                 ? SDL_SCALEMODE_LINEAR
                                                 : SDL_SCALEMODE_NEAREST);
                if (filter == NV2A_PRESENT_INTEGER)
                    dst_ok = 0;          /* new frame size: place it again */
                else
                    SDL_SetRenderLogicalPresentation(ren, (int)f->w, (int)f->h,
                                                     SDL_LOGICAL_PRESENTATION_LETTERBOX);
            }
            if (tex)
                SDL_UpdateTexture(tex, NULL, f->px, (int)(f->w * f->bpp));
            frame = tex;
            upload_ns += now_ns(CLOCK_MONOTONIC) - t0;
            dirty = 1;
        }
#ifdef XBOXRECOMP_ENHANCE
        /* Disarmed (every golden): one load. Armed, the poll composes the
         * strip and toasts when due; a move in what it draws redraws. */
        if (!s_swap_win && nv2a_overlay_armed()) {
            uint64_t e = nv2a_overlay_poll(now_ns(CLOCK_MONOTONIC) / 1000000ull);
            if (e != ovl_seen) {
                ovl_seen = e;
                dirty = 1;
            }
        }
#endif
#if XBOX_HOST_MOBILE
        /* In the background nothing is drawn (host_lifecycle.h): a present
         * there fails. The frame waits in its slot and is drawn on return. */
        if (xbox_HostSuspended()) {
            away = 1;
            continue;
        }
        if (away) {
            away = 0;
            dirty = 1;
        }
#endif
#if defined(__APPLE__)
        /* Not while minimised or hidden: nextDrawable then blocks for up to
         * its 1 s timeout, and the event pump and pad poll with it. */
        if (dirty && s_layer
                && !(SDL_GetWindowFlags(win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN))) {
            /* Before the first frame this paints the window black. */
            struct fb_slot *f = &s_slot[s_front];
            uint64_t t0 = now_ns(CLOCK_MONOTONIC);
            char path[512];
#ifdef XBOXRECOMP_ENHANCE
            const struct nv2a_ovl_list *ls[NV2A_OVL_COUNT];
            int nls = nv2a_overlay_visible() ? nv2a_overlay_lists(ls) : 0;
#else
            const struct nv2a_ovl_list *const *ls = NULL;
            int nls = 0;
#endif
            if (shoot)
                shot_path(path, sizeof path, shown_flip);
            if (fbm_present(win, s_front, shown_seq ? f->w : 0, shown_seq ? f->h : 0,
                            f->n, f->pad, filter, shoot ? path : NULL, shown_flip,
                            nls ? ls : NULL, nls)) {
                dirty = 0;
                shoot = 0;
                presents++;
#ifdef XBOXRECOMP_ENHANCE
                nv2a_stats_add(NV2A_STAT_PRESENTS, 1);
#endif
            }
            /* else no drawable (display asleep, window occluded): try again
             * at the next event or the 100 ms wake. */
            upload_ns += now_ns(CLOCK_MONOTONIC) - t0;
        }
#endif
        if (dirty && !s_layer && !s_swap_win) {
            dirty = 0;
            SDL_RenderClear(ren);
            if (frame && filter == NV2A_PRESENT_INTEGER) {
                int ow = 0, oh = 0;
                if (xbox_PresentOutputSize(ren, &ow, &oh)
                        && (!dst_ok || ow != out_w || oh != out_h)) {
                    struct nv2a_rect r;
                    int whole = nv2a_present_rect(tex_w, tex_h, (uint32_t)ow, (uint32_t)oh,
                                                  NV2A_PRESENT_INTEGER, &r);
                    dst.x = (float)r.x;
                    dst.y = (float)r.y;
                    dst.w = (float)r.w;
                    dst.h = (float)r.h;
                    out_w = ow;
                    out_h = oh;
                    dst_ok = 1;
                    /* A frame that does not fit even at 1x is shrunk:
                     * linear there, nearest for whole multiples. Set on
                     * every placement: a new texture starts nearest. */
                    SDL_SetTextureScaleMode(frame, whole ? SDL_SCALEMODE_NEAREST
                                                         : SDL_SCALEMODE_LINEAR);
                }
                SDL_RenderTexture(ren, frame, NULL, &dst);
            } else if (frame)
                SDL_RenderTexture(ren, frame, NULL, NULL);
#ifdef XBOXRECOMP_ENHANCE
            if (nv2a_overlay_visible()) {
                /* The whole output, not the frame's rectangle, as D3D11 and
                 * Metal: the overlay's size must not follow the filter or
                 * the frame's scale. */
                SDL_FRect pl = {0, 0, 0, 0};
                SDL_Rect sr;
                int ow = 0, oh = 0, ww = 0, wh = 0, wpw = 0, wph = 0, r[4];
                /* The window's pixels, not the current view's: with the
                 * frame's letterbox set that is the frame's rectangle
                 * (present_sdl_output.h). */
                xbox_PresentOutputSize(ren, &ow, &oh);
                /* Inside the window's safe area, as Metal (a phone's notch;
                 * the whole output on a desktop). */
                if (win && SDL_GetWindowSafeArea(win, &sr) && SDL_GetWindowSize(win, &ww, &wh)
                        && SDL_GetWindowSizeInPixels(win, &wpw, &wph)) {
                    int sa[4] = { sr.x, sr.y, sr.w, sr.h };
                    nv2a_overlay_safe_place(sa, ww, wh, wpw, wph, NULL, ow, oh, r);
                } else {
                    nv2a_overlay_safe_place(NULL, 0, 0, 0, 0, NULL, ow, oh, r);
                }
                pl.x = (float)r[0];
                pl.y = (float)r[1];
                pl.w = (float)r[2];
                pl.h = (float)r[3];
                ovl_draw(ren, &pl);
            }
#endif
            if (shoot) {
                shoot = 0;
                shot_save(ren, shown_flip);
            }
            SDL_RenderPresent(ren);
            presents++;
            if (frame && frame == imp[s_front].stex) {
                /* The ack thread waits on this before the slot's image is
                 * drawn into again (xbox_FramebufferWindowImageSlot). */
                struct fb_slot *f = &s_slot[s_front];
                fbg_fence_free(f->release);
                f->release = fbg_fence();
                f->release_gen = __atomic_load_n(&s_glgen, __ATOMIC_RELAXED);
            }
#ifdef XBOXRECOMP_ENHANCE
            nv2a_stats_add(NV2A_STAT_PRESENTS, 1);
#endif
        }

        if (win) {                     /* title bar: name, or 1 Hz stats */
            double fps;
            if (xbox_title_due(&title_clock, title_stats,
                               now_ns(CLOCK_MONOTONIC) / 1000000ull, title_flips(),
                               __atomic_load_n(&s_name_gen, __ATOMIC_ACQUIRE),
                               &fps)) {
                char tb[192];
                xbox_title_format(tb, sizeof tb, window_name(), title_stats, fps,
                                  __atomic_load_n(&s_have_draws, __ATOMIC_RELAXED),
                                  __atomic_load_n(&s_frame_draws, __ATOMIC_RELAXED));
                SDL_SetWindowTitle(win, tb);
            }
        }
        if (quit_after > 0 && (double)(now_ns(CLOCK_MONOTONIC) - t_start) / 1e9
                                  >= quit_after) {
            SDL_Event q;
            memset(&q, 0, sizeof q);
            q.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&q);
            quit_after = 0;
        }
        if (stats) {
            uint64_t t = now_ns(CLOCK_MONOTONIC);
            if (t - t_stat >= 5000000000ull) {
                uint64_t cpu = now_ns(CLOCK_THREAD_CPUTIME_ID);
                double dt = (double)(t - t_stat) / 1e9;
                uint64_t fl = __atomic_load_n(&s_flips, __ATOMIC_RELAXED);
                if (s_swap_win)
                    presents = __atomic_load_n(&s_swap_presents, __ATOMIC_RELAXED);
                /* In swap mode the backend presents its own frames; the
                 * flips are its Presents, nothing is copied. */
                fprintf(stderr, "[PRESENT] %.1f flips/s%s, %.1f presents/s,"
                        " main thread %.1f%% of a core, ack copy %.3f ms/flip\n",
                        (double)(fl - flips_stat) / dt, s_swap_win ? "" : " copied",
                        (double)(presents - pres_stat) / dt,
                        100.0 * (double)(cpu - cpu_stat) / (double)(t - t_stat),
                        fl ? (double)__atomic_load_n(&s_copy_ns, __ATOMIC_RELAXED) / (double)fl / 1e6 : 0.0);
                t_stat = t;
                cpu_stat = cpu;
                pres_stat = presents;
                flips_stat = fl;
            }
        }
    }

    /* While the presents still run: a netplay session leaves (and copies
     * its saves) before a stalled present can change the guest. */
    if (quit)
        recomp_exit_begin("window");
    /* No present may be mid-publish (it pushes an SDL event) once SDL goes. */
    recomp_quit_set(NULL);
    __atomic_store_n(&s_running, 0, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&s_in_present, __ATOMIC_SEQ_CST))
        sched_yield();
    if (s_swap_win) {
        swap_close();
        presents = __atomic_load_n(&s_swap_presents, __ATOMIC_RELAXED);
    }
    {
        uint64_t t = now_ns(CLOCK_MONOTONIC), cpu = now_ns(CLOCK_THREAD_CPUTIME_ID);
        double dt = (double)(t - t_start) / 1e9;
        uint64_t fl = __atomic_load_n(&s_flips, __ATOMIC_RELAXED);
        fprintf(stderr, "[PRESENT] %s after %.1f s (%s): %llu flips%s (%.1f/s),"
                " %llu presents (%.1f/s), %llu dropped, main thread %.1f%% of a"
                " core, upload %.3f ms/frame, ack copy %.3f ms/flip\n",
                quit ? "window closed" : "guest returned", dt,
                s_swap_win ? "D3D11 swap chain" : s_layer ? "CAMetalLayer" : "SDL renderer",
                (unsigned long long)fl, s_swap_win ? "" : " copied",
                dt > 0 ? (double)fl / dt : 0.0,
                (unsigned long long)presents, dt > 0 ? (double)presents / dt : 0.0,
                (unsigned long long)dropped_base,
                t > t_start ? 100.0 * (double)(cpu - cpu_start) / (double)(t - t_start) : 0.0,
                shown_seq ? (double)upload_ns / (double)shown_seq / 1e6 : 0.0,
                fl ? (double)__atomic_load_n(&s_copy_ns, __ATOMIC_RELAXED) / (double)fl / 1e6 : 0.0);
    }
    fflush(stdout);
    fflush(stderr);

    /* The guest is still running when the window closes, and there is no way
     * to stop lifted code mid-flight. exit() ends every thread; atexit
     * handlers (ICALL feedback, profiles) still run.
     *
     * Window and renderer go first, on this thread as AppKit wants, then the
     * video subsystem and nothing else (present_sdl_quit.h): the audio
     * stream and the game controllers are still in use on other threads.
     * Cmd-Q with sound on crashed in SDL_GetAudioStreamQueued when this was
     * SDL_Quit; the dummy driver's virtual clock never touches the stream. */
    /* A lent window stays up until exit() ends the process (as the Win32
     * window's WM_CLOSE ends it with the window up); swap_close above has
     * parked the backend, or found it idle, so exit() runs DXVK's teardown
     * with no Present under it. */
    if (s_swap_win) {
        if (quit)
            exit(0);
        return s_guest_rc;
    }
    if (tex)
        SDL_DestroyTexture(tex);
    {
        int k;
        for (k = 0; k < 3; k++)
            fbg_drop(&imp[k], 1);
    }
    close_present(ren);
    SDL_DestroyWindow(win);
    /* The main pump flag stays set: guest and OHCI threads keep running
     * until exit(), and must not start calling SDL_UpdateGamepads
     * while SDL is torn down under them. */
#if XBOX_HOST_MOBILE
    SDL_RemoveEventWatch(lifecycle_watch, NULL);
#endif
    SDL_QuitSubSystem(XBOX_PRESENT_SDL_QUIT);
#if !XBOX_HOST_MOBILE
    if (quit)
        exit(0);
#endif
    return s_guest_rc;
}

#endif /* !_WIN32 */
