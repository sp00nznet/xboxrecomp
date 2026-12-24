/*
 * input_joy_sdl test: see CMakeLists.txt.
 *
 * The real SDL backend behind the public API, headless (the poll pumps
 * SDL), with a fake clock in the core only: each step moves it a second
 * on, so every slot is asked. The test keeps its own handle on each
 * virtual device to drive it; whether the backend holds one open is read
 * from its list (xbox_InputJoyList).
 */
#include "host_pad.h"
#include "input_backend.h"
#include "input_map.h"
#include "joy.h"
#include "pad_map.h"
#include "recomp_env.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t f_now = 100000;
static uint64_t f_clock(void) { return f_now; }
static xbox_input_backend g_be;

extern void xbox_InputSetMainPump(int on);

#define WHEEL_KEY "046d_c24f"
#define PAD_KEY   "1234_0090"

static int g_attached;

static SDL_JoystickID attach_wheel(SDL_Joystick **js)
{
    SDL_VirtualJoystickDesc d;
    SDL_JoystickID id;

    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_WHEEL;
    d.naxes = 6;
    d.nbuttons = 16;
    d.nhats = 1;
    d.vendor_id = 0x046d;
    d.product_id = 0xc24f;
    d.name = "joy test wheel";
    id = SDL_AttachVirtualJoystick(&d);
    if (!id) {
        printf("%s attach: %s\n", g_attached ? "FAIL" : "SKIP", SDL_GetError());
        exit(g_attached ? 1 : 77);
    }
    g_attached = 1;
    *js = SDL_OpenJoystick(id);
    /* The pedal on axis 2 rests at +32767 (an inverted pedal). */
    SDL_SetJoystickVirtualAxis(*js, 2, 32767);
    SDL_UpdateJoysticks();
    return id;
}

static SDL_JoystickID attach_pad(SDL_Joystick **js)
{
    SDL_VirtualJoystickDesc d;
    SDL_JoystickID id;

    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 6;
    d.nbuttons = 15;
    d.vendor_id = 0x1234;
    d.product_id = 0x0090;
    d.name = "joy test pad";
    id = SDL_AttachVirtualJoystick(&d);
    if (!id)
        printf("FAIL attach pad: %s\n", SDL_GetError()), exit(1);
    if (!SDL_IsGamepad(id)) {
        char guid[64], map[512];
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof guid);
        snprintf(map, sizeof map, "%s,joy test pad,a:b0,b:b1,x:b2,y:b3,back:b4,"
                 "guide:b5,start:b6,leftstick:b7,rightstick:b8,leftshoulder:b9,"
                 "rightshoulder:b10,dpup:b11,dpdown:b12,dpleft:b13,dpright:b14,"
                 "leftx:a0,lefty:a1,rightx:a2,righty:a3,lefttrigger:a4,righttrigger:a5", guid);
        SDL_AddGamepadMapping(map);
    }
    *js = SDL_OpenJoystick(id);
    return id;
}

/* One poll of every slot a second later; the connected mask. */
static uint32_t step(XBOX_INPUT_STATE st[XBOX_MAX_CONTROLLERS])
{
    uint32_t m = 0;

    f_now += XBOX_INPUT_PROBE_MS;
    for (DWORD p = 0; p < XBOX_MAX_CONTROLLERS; p++) {
        memset(&st[p], 0, sizeof st[p]);
        if (xbox_InputGetPadState(p, &st[p]) == ERROR_SUCCESS)
            m |= 1u << p;
    }
    return m;
}

/* The backend's entry for key: -1 absent, else its open flag; *dev its
 * index. */
static int listed(const char *key, int *dev)
{
    struct xbox_joy_info info[XBOX_JOY_MAX];
    int n = xbox_InputJoyList(info, XBOX_JOY_MAX);
    for (int i = 0; i < n; i++)
        if (!strcmp(info[i].key, key)) {
            if (dev)
                *dev = info[i].dev;
            return info[i].open;
        }
    return -1;
}

static struct xbox_joy_config g_cfg;

static void bind_wheel(int player)
{
    struct xbox_joy_dev_cfg *d;

    xbox_JoyConfigDefaults(&g_cfg);
    d = xbox_JoyConfigAdd(&g_cfg, WHEEL_KEY);
    d->player = player;
    xbox_JoyBindDefaults(&d->src[0], XBOX_JOY_MODE_FULL);
    d->src[0].target = XBOX_JOY_T_LEFT_X;
    xbox_JoyBindDefaults(&d->src[2], XBOX_JOY_MODE_PEDAL);
    d->src[2].target = XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER;
    d->src[2].invert = 1;
    d->src[XBOX_JOY_SRC_BUTTON(0)].target = XBOX_JOY_T_CONTROL + INPUT_A;
    xbox_JoySetConfig(&g_cfg);
}

/* Forces off open no force device and start no thread, and every close
 * of a wheel still plugged in gives it its own centring back
 * (wheel-page-ffb D7). The recording device stands in for the haptic the
 * virtual wheel lacks (RECOMP_FFB_FAKE, set in main). Runs first, before
 * anything has started the force thread. */
static void test_ffb_off(void)
{
    XBOX_INPUT_STATE st[XBOX_MAX_CONTROLLERS];
    struct xbox_ffb_rec_counts rc;
    struct xbox_joy_dev_cfg *d;
    SDL_Joystick *wj;
    SDL_JoystickID w;

    w = attach_wheel(&wj);
    bind_wheel(1);
    g_cfg.ffb = 0;
    xbox_JoySetConfig(&g_cfg);
    step(st);
    step(st);
    CHECK(listed(WHEEL_KEY, NULL) == 1 && xbox_FfbCount() == 0 && !xbox_FfbHostRunning(),
          "input.ffb = false: the wheel open, no force device (%d), no thread (%d)",
          xbox_FfbCount(), xbox_FfbHostRunning());
    g_cfg.ffb = 1;
    d = &g_cfg.dev[0];
    d->ffb.on = 0;
    xbox_JoySetConfig(&g_cfg);
    step(st);
    step(st);
    CHECK(xbox_FfbCount() == 0 && !xbox_FfbHostRunning(), "the device's ffb = false: none");
    d->ffb.on = 1;
    d->ffb.centring = 45;
    xbox_JoySetConfig(&g_cfg);
    xbox_FfbSetConfig(WHEEL_KEY, &d->ffb);      /* as enhance_joy publishes it */
    step(st);
    CHECK(xbox_FfbCount() == 1 && xbox_FfbHostRunning(), "turned on: attached at the scan");
    d->ffb.on = 0;
    xbox_JoySetConfig(&g_cfg);
    step(st);
    xbox_FfbRecLastClosed(&rc);
    CHECK(xbox_FfbCount() == 0 && listed(WHEEL_KEY, NULL) == 1 && rc.last_autocentre == 45,
          "turned off: detached, the wheel's centring back at 45 (%d)", rc.last_autocentre);
    step(st);
    CHECK(xbox_FfbCount() == 0, "and not attached again at the next scan");

    /* Unbound, opened only for the menu's listen: closing it as listen
     * ends gives the centring back too (the model keeps the player's 45
     * by key). */
    xbox_JoySetConfig(NULL);
    step(st);
    CHECK(listed(WHEEL_KEY, NULL) == 0, "unbound: closed");
    xbox_JoyListen(1);
    step(st);
    CHECK(listed(WHEEL_KEY, NULL) == 1 && xbox_FfbCount() == 1, "listened to: open, attached");
    xbox_JoyListen(0);
    step(st);
    xbox_FfbRecLastClosed(&rc);
    CHECK(listed(WHEEL_KEY, NULL) == 0 && xbox_FfbCount() == 0
          && rc.last_autocentre == 45,
          "listen over: closed, autocentre %d, not 0", rc.last_autocentre);
    SDL_CloseJoystick(wj);
    SDL_DetachVirtualJoystick(w);
    step(st);
    step(st);
}

static void test_wheel(void)
{
    XBOX_INPUT_STATE st[XBOX_MAX_CONTROLLERS], before[XBOX_MAX_CONTROLLERS];
    SDL_Joystick *wj, *pj;
    SDL_JoystickID w, p;
    uint32_t m;
    int dev = -1;

    /* No config yet: listed, never opened, every slot empty. */
    w = attach_wheel(&wj);
    CHECK(!SDL_IsGamepad(w), "a virtual wheel is no gamepad");
    m = step(st);
    m = step(st);
    CHECK(m == 0, "an unbound wheel connects nothing: 0x%x", m);
    CHECK(listed(WHEEL_KEY, &dev) == 0, "listed, not opened (%d)", listed(WHEEL_KEY, NULL));

    /* Bound: opened at the next scan, slot 0 by the wheel alone. */
    bind_wheel(1);
    m = step(st);
    CHECK(listed(WHEEL_KEY, NULL) == 1, "bound: opened");
    m = step(st);
    CHECK(m == 1, "slot 0 by the wheel: 0x%x", m);
    SDL_SetJoystickVirtualAxis(wj, 0, 16384);
    SDL_SetJoystickVirtualAxis(wj, 2, -32768);
    SDL_SetJoystickVirtualButton(wj, 0, true);
    m = step(st);
    CHECK(st[0].Gamepad.sThumbLX >= 16380 && st[0].Gamepad.sThumbLX <= 16388,
          "steering: %d", st[0].Gamepad.sThumbLX);
    CHECK(st[0].Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255, "pedal down: %u",
          st[0].Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER]);
    CHECK(st[0].Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255, "button 0 on A");
    SDL_SetJoystickVirtualAxis(wj, 0, 0);
    SDL_SetJoystickVirtualAxis(wj, 2, 32767);
    SDL_SetJoystickVirtualButton(wj, 0, false);

    /* Detached: the slot goes at the next probe; back, rebound by key. */
    SDL_CloseJoystick(wj);
    SDL_DetachVirtualJoystick(w);
    m = step(st);
    m = step(st);
    CHECK(m == 0 && listed(WHEEL_KEY, NULL) == -1, "detached: 0x%x", m);
    w = attach_wheel(&wj);
    m = step(st);
    m = step(st);
    CHECK(m == 1 && listed(WHEEL_KEY, NULL) == 1, "re-attached and rebound: 0x%x", m);

    /* Beside a gamepad: the pad takes slot 0 as ever, and while the wheel
     * is idle the pad reads as it does with no binding at all. */
    p = attach_pad(&pj);
    SDL_SetJoystickVirtualAxis(pj, SDL_GAMEPAD_AXIS_LEFTY, 1200);
    SDL_SetJoystickVirtualButton(pj, SDL_GAMEPAD_BUTTON_BACK, true);
    xbox_JoySetConfig(NULL);
    step(st);
    m = step(before);
    CHECK(m == 1, "the pad on slot 0: 0x%x", m);
    bind_wheel(1);
    step(st);
    m = step(st);
    CHECK(m == 1 && !memcmp(&st[0].Gamepad, &before[0].Gamepad, sizeof st[0].Gamepad),
          "an idle wheel leaves the pad bit for bit");
    SDL_SetJoystickVirtualAxis(wj, 0, -20000);
    step(st);
    CHECK(st[0].Gamepad.sThumbLX <= -19990 && st[0].Gamepad.sThumbLY == before[0].Gamepad.sThumbLY,
          "steering merges per axis: (%d, %d)", st[0].Gamepad.sThumbLX, st[0].Gamepad.sThumbLY);

    /* Player 2: slot 1 only. */
    bind_wheel(2);
    step(st);
    m = step(st);
    CHECK(m == 3 && st[1].Gamepad.sThumbLX <= -19990, "player 2: 0x%x, %d", m,
          st[1].Gamepad.sThumbLX);
    CHECK(!memcmp(&st[0].Gamepad, &before[0].Gamepad, sizeof st[0].Gamepad),
          "slot 0 is the pad's alone again");
    SDL_SetJoystickVirtualAxis(wj, 0, 0);

    /* as = "joystick" moves the gamepad across: it leaves slot 0 and
     * feeds through its own table. */
    {
        struct xbox_joy_dev_cfg *d = xbox_JoyConfigAdd(&g_cfg, PAD_KEY);
        d->as_joystick = 1;
        d->player = 3;
        d->src[XBOX_JOY_SRC_BUTTON(4)].target = XBOX_JOY_T_CONTROL + INPUT_X;  /* back */
        xbox_JoySetConfig(&g_cfg);
    }
    step(st);
    m = step(st);
    CHECK(listed(PAD_KEY, NULL) == 1, "the gamepad is on the joystick side");
    CHECK(!(m & 1) && (m & 4) && st[2].Gamepad.bAnalogButtons[XBOX_BUTTON_X] == 255,
          "slot 0 empty, the moved pad on slot 2 by its table: 0x%x", m);
    {
        struct xbox_joy_dev_cfg *d = xbox_JoyConfigFind(&g_cfg, PAD_KEY);
        d->as_joystick = 0;
        xbox_JoySetConfig(&g_cfg);
    }
    step(st);
    m = step(st);
    CHECK((m & 1) && listed(PAD_KEY, NULL) == -1, "without as it is a pad again: 0x%x", m);

    /* The menu: listening opens an unbound device; capture through the
     * try-lock read. */
    xbox_JoySetConfig(NULL);
    step(st);
    CHECK(listed(WHEEL_KEY, NULL) == 0, "unbound again: closed");
    xbox_JoyListen(1);
    step(st);
    CHECK(listed(WHEEL_KEY, &dev) == 1, "listening: opened");
    {
        struct xbox_joy_capture c;
        struct xbox_joy_pick pick;
        struct xbox_joy_raw raw[XBOX_JOY_MAX];
        int ok[XBOX_JOY_MAX], r = 0;
        uint64_t t = 1000;
        memset(ok, 0, sizeof ok);
        xbox_JoyCaptureStart(&c, XBOX_JOY_T_LEFT_X, t);
        for (int i = 0; i < 60 && !r; i++) {
            if (i == 30)
                SDL_SetJoystickVirtualAxis(wj, 0, 25000);
            if (i == 35)
                SDL_SetJoystickVirtualAxis(wj, 0, 0);
            SDL_UpdateJoysticks();      /* the window's pump would */
            t += 16;
            ok[dev] = xbox_InputJoyPeek(dev, &raw[dev]) == ERROR_SUCCESS;
            r = xbox_JoyCaptureStep(&c, raw, ok, XBOX_JOY_MAX, t, &pick);
        }
        CHECK(r == 1 && pick.dev == dev && pick.src == 0 && pick.mode == XBOX_JOY_MODE_FULL
              && !pick.invert, "captured the steering: r=%d src=%d", r, pick.src);
    }
    xbox_JoyListen(0);
    step(st);
    CHECK(listed(WHEEL_KEY, NULL) == 0, "left the page: closed");

    /* The kill switch: nothing listed, nothing opened. */
    bind_wheel(1);
    g_cfg.enabled = 0;
    xbox_JoySetConfig(&g_cfg);
    m = step(st);
    CHECK(listed(WHEEL_KEY, NULL) == -1 && m == 1, "input.joysticks off: 0x%x", m);

    SDL_CloseJoystick(pj);
    SDL_DetachVirtualJoystick(p);
    SDL_CloseJoystick(wj);
    SDL_DetachVirtualJoystick(w);
    xbox_JoySetConfig(NULL);
    step(st);
}

int main(void)
{
    int v = SDL_GetVersion(), n = 0;
    SDL_JoystickID *host;

    recomp_env_set(RENV_FFB_FAKE, "joy_sdl_ffb.csv;caps=constant+autocentre");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        printf("FAIL SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    host = SDL_GetJoysticks(&n);
    if (n > 0) {
        printf("SKIP a host joystick is attached (%s); unplug it to run this test\n",
               SDL_GetJoystickNameForID(host[0]));
        SDL_free(host);
        return 77;
    }
    SDL_free(host);
    g_be = xbox_input_host_backend;
    g_be.now_ms = f_clock;
    xbox_InputSetBackend(&g_be);
    xbox_InputSetMainPump(0);
    test_ffb_off();
    test_wheel();
    printf("input_joy_sdl (SDL %d.%d.%d): %d checks, %d failed\n", SDL_VERSIONNUM_MAJOR(v),
           SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v), g_checks, g_fail);
    return g_fail ? 1 : 0;
}
