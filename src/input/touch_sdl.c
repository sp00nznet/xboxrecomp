/**
 * xbox_input touch, SDL side (POSIX): SDL3's finger events into the touch
 * model (touch.h, the touch-controls design, D2, D5, D7, D10).
 *
 * Only a direct touch device counts (a screen, SDL_TOUCH_DEVICE_DIRECT):
 * a Mac trackpad's touches are indirect and are left to the mouse. While
 * the machine is out of OFF (the config on, a screen, the TOUCH layer
 * armed), SDL's touch-to-mouse synthesis is turned off, so a tap reaches
 * the menu's pointer once, through touch.c, and never twice; touch.c
 * routes fingers to the pointer whenever the menu is open, controls shown
 * or hidden. In OFF (the feature off, or its layer never armed) the hint
 * is left or put back to SDL's default: the menu keeps SDL's synthesised
 * taps, as without the feature. The hint is turned off only with no
 * finger on the screen (xbox_TouchHintNext): SDL would keep a finger that
 * went down with its taps as held for good.
 *
 * RECOMP_DEBUG=touch_test makes the left mouse button a finger (and pads
 * and keys never hide the controls), so the layout, the drawing and the
 * menu by touch can be checked on a Mac or on the Deck's desktop.
 *
 * While the layout editor is open (vis EDIT, the menu shut) the mouse is a
 * finger on every host, touch_test or not, and its wheel resizes
 * (touch-layout-editor D5): those events are taken, so the mouse look
 * source and the menu's pointer never see them.
 */
#include "touch_sdl.h"
#include "recomp_env.h"

#include <stdio.h>
#include <time.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
#define TOUCH_HOST 1            /* the screen is the device */
#else
#define TOUCH_HOST 0
#endif

/* touch_test's mouse finger: an id SDL never gives a finger. */
#define MOUSE_FINGER ((uint64_t)-2)

static int s_hint;              /* SDL_HINT_TOUCH_MOUSE_EVENTS turned off */
static int s_screen;            /* a direct touch device is listed or seen */
static int s_screen_checked;
static int s_offer_checked;     /* the screen asked about for the menu's rows */
static int s_finger_down;       /* a finger went down since the last sync */
static int s_mouse_down;        /* touch_test: the left button is held as a finger */
static float s_wheel_acc;       /* the editor's wheel: the fraction of a step not sent yet */
static float s_win_w, s_win_h;  /* the window in points */
static SDL_TouchID s_dev;       /* the last device asked about, and its answer */
static int s_dev_direct = -1;
static uint64_t s_snap;

static int touch_on(void)
{
    const struct xbox_touch_config *c = xbox_TouchConfig();
    return c && c->enabled;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int direct(SDL_TouchID dev)
{
    if (dev != s_dev || s_dev_direct < 0) {
        s_dev = dev;
        s_dev_direct = SDL_GetTouchDeviceType(dev) == SDL_TOUCH_DEVICE_DIRECT;
    }
    return s_dev_direct;
}

static int screen_listed(void)
{
    int n = 0, found = 0;
    SDL_TouchID *ids = SDL_GetTouchDevices(&n);
    for (int i = 0; ids && i < n && !found; i++)
        found = SDL_GetTouchDeviceType(ids[i]) == SDL_TOUCH_DEVICE_DIRECT;
    SDL_free(ids);
    return found;
}

/* A finger on a touch screen now: the hint waits for none (touch.c,
 * xbox_TouchHintNext). */
static int screen_fingers_down(void)
{
    int n = 0, down = 0;
    SDL_TouchID *ids = SDL_GetTouchDevices(&n);
    for (int i = 0; ids && i < n && !down; i++) {
        int f = 0;
        SDL_Finger **fs;
        if (SDL_GetTouchDeviceType(ids[i]) != SDL_TOUCH_DEVICE_DIRECT)
            continue;
        fs = SDL_GetTouchFingers(ids[i], &f);
        down = fs && f > 0;
        SDL_free(fs);
    }
    SDL_free(ids);
    return down;
}

/* The menu's Touch rows follow a touch screen with the feature on or off
 * (xbox_TouchOffered): asked once, and noted again when a finger lands on
 * one. Read-only, so a stock run is unchanged. */
static void offer_screen(const SDL_Event *ev)
{
    if (!s_offer_checked) {
        s_offer_checked = 1;
        if (screen_listed())
            xbox_TouchNoteScreen();
    }
    if (ev->type == SDL_EVENT_FINGER_DOWN && direct(ev->tfinger.touchID))
        xbox_TouchNoteScreen();
}

static int mouse_finger(const SDL_Event *ev)
{
    int st = xbox_TouchState();
    int edit = st == XBOX_TOUCH_VIS_EDIT && !xbox_TouchMenuPointer();
    /* A fraction left from one edit (or from before the menu took the
     * pointer) is no part of the next swipe. Every way into the editor
     * passes through the menu, whose pointer events land here. */
    if (!edit)
        s_wheel_acc = 0.0f;
    if (!edit && !recomp_env_on(RENV_TOUCH_TEST))
        return 0;
    if (!edit && st != XBOX_TOUCH_VIS_SHOWN && !xbox_TouchMenuPointer()) {
        s_mouse_down = 0;
        return 0;
    }
    switch (ev->type) {
    case SDL_EVENT_MOUSE_WHEEL: {
        int steps;
        if (!edit || ev->wheel.which == SDL_TOUCH_MOUSEID)
            return 0;
        /* Summed to whole steps: a trackpad sends many fractional events
         * a swipe (0.1 and so on), and each forced up to a full step
         * resized by dozens of steps. A mouse wheel's whole notches pass
         * straight through. */
        s_wheel_acc += ev->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -ev->wheel.y
                                                                      : ev->wheel.y;
        steps = (int)s_wheel_acc;
        s_wheel_acc -= (float)steps;
        /* Taken even at no step, so the look source never turns. */
        xbox_TouchWheel(ev->wheel.mouse_x, ev->wheel.mouse_y, steps);
        return 1;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (ev->button.which == SDL_TOUCH_MOUSEID || ev->button.button != SDL_BUTTON_LEFT)
            return 0;
        s_mouse_down = 1;
        s_finger_down = 1;
        xbox_TouchFingerDown(MOUSE_FINGER, ev->button.x, ev->button.y);
        return 1;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (ev->button.which == SDL_TOUCH_MOUSEID || ev->button.button != SDL_BUTTON_LEFT
            || !s_mouse_down)
            return 0;
        s_mouse_down = 0;
        xbox_TouchFingerUp(MOUSE_FINGER, ev->button.x, ev->button.y);
        return 1;
    case SDL_EVENT_MOUSE_MOTION:
        if (ev->motion.which == SDL_TOUCH_MOUSEID || !s_mouse_down)
            return 0;
        xbox_TouchFingerMove(MOUSE_FINGER, ev->motion.x, ev->motion.y);
        return 1;
    }
    return 0;
}

int xbox_TouchSdlEvent(const SDL_Event *ev)
{
    float x, y;

    offer_screen(ev);
    if (!touch_on())
        return 0;
    switch (ev->type) {
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
        if (!direct(ev->tfinger.touchID))
            return 0;
        if (!s_screen)
            xbox_TouchNoteScreen();
        s_screen = 1;
        if (s_win_w <= 0 || s_win_h <= 0) {
            /* Before the first sync measured the window. */
            int w = 0, h = 0;
            SDL_Window *win = SDL_GetWindowFromID(ev->tfinger.windowID);
            if (win && SDL_GetWindowSize(win, &w, &h)) {
                s_win_w = (float)w;
                s_win_h = (float)h;
            }
        }
        /* Normalised to the window: into points, the layout's unit. */
        x = ev->tfinger.x * s_win_w;
        y = ev->tfinger.y * s_win_h;
        if (ev->type == SDL_EVENT_FINGER_DOWN) {
            s_finger_down = 1;
            xbox_TouchFingerDown((uint64_t)ev->tfinger.fingerID, x, y);
        } else if (ev->type == SDL_EVENT_FINGER_MOTION) {
            xbox_TouchFingerMove((uint64_t)ev->tfinger.fingerID, x, y);
        } else if (ev->type == SDL_EVENT_FINGER_UP) {
            xbox_TouchFingerUp((uint64_t)ev->tfinger.fingerID, x, y);
        } else {
            /* A system gesture took the touches (Control Centre from the
             * top edge): every press ends. */
            xbox_TouchReleaseAll();
        }
        return 0;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_WHEEL:
        return mouse_finger(ev);
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND:
        s_mouse_down = 0;
        xbox_TouchReleaseAll();
        return 0;
    }
    return 0;
}

void xbox_TouchSdlSuspend(void)
{
    if (!touch_on())
        return;
    s_mouse_down = 0;
    xbox_TouchReleaseAll();
}

int xbox_TouchSdlSync(SDL_Window *win, struct xbox_touch_inputs *in)
{
    struct xbox_touch_snapshot snap;
    uint64_t h;
    int on = touch_on();

    /* Off and never on: the stock pass. */
    if (!on && xbox_TouchState() == XBOX_TOUCH_VIS_OFF && !s_hint)
        return 0;
    in->test = recomp_env_on(RENV_TOUCH_TEST);
    if (on) {
        int w = 0, h_ = 0;
        SDL_Rect safe;
        float density = win ? SDL_GetWindowPixelDensity(win) : 1.0f;
        if (!s_screen_checked) {
            s_screen_checked = 1;
            s_screen |= screen_listed();
            if (s_screen)
                xbox_TouchNoteScreen();
        }
        /* touch.controls = on away from a phone or tablet still needs a
         * screen to touch, or touch_test's mouse. */
        if (!TOUCH_HOST && !in->test && !s_screen)
            in->enabled = 0;
        if (win && SDL_GetWindowSize(win, &w, &h_)) {
            s_win_w = (float)w;
            s_win_h = (float)h_;
        }
        /* The notch, the Dynamic Island and the home indicator stay
         * clear; the whole window where SDL knows no safe area. */
        if (!win || !SDL_GetWindowSafeArea(win, &safe) || safe.w <= 0 || safe.h <= 0) {
            safe.x = safe.y = 0;
            safe.w = w;
            safe.h = h_;
        }
        xbox_TouchSetSafeArea((float)safe.x, (float)safe.y, (float)safe.w, (float)safe.h,
                              density > 0 ? density : 1.0f);
    } else {
        in->enabled = 0;
    }
    in->finger_down = s_finger_down;
    s_finger_down = 0;
    /* The hint follows the machine, not the config: a layer that failed
     * to arm, or a host with no screen, stays OFF with SDL's taps, and
     * turned off live (the menu) they feed the pointer again. */
    {
        int want = xbox_TouchStep(in, now_ms()) != XBOX_TOUCH_VIS_OFF;
        if (want != s_hint
            && xbox_TouchHintNext(s_hint, want, want && screen_fingers_down()) != s_hint) {
            s_hint = want;
            if (s_hint)
                SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
            else
                SDL_ResetHint(SDL_HINT_TOUCH_MOUSE_EVENTS);
        }
    }
    h = xbox_TouchSnapshot(&snap);
    if (h == s_snap)
        return 0;
    s_snap = h;
    return 1;
}
