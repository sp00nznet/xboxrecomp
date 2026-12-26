/*
 * input_ffb_sdl test: see CMakeLists.txt.
 *
 * The real SDL backend behind the public API, headless (the poll pumps
 * SDL), with a fake clock in the core only (each step moves it a second,
 * so every slot is asked). The force thread runs on the host's own clock,
 * so the closed loop takes real time: about three seconds.
 */
#include "ffb.h"
#include "ffb_sdl.h"
#include "input_backend.h"
#include "joy.h"
#include "recomp_env.h"

#include <SDL3/SDL.h>
#include <math.h>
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

#define DFGT_KEY "046d_c29a"

static uint32_t step(void)
{
    XBOX_INPUT_STATE st;
    uint32_t m = 0;

    f_now += XBOX_INPUT_PROBE_MS;
    for (DWORD p = 0; p < XBOX_MAX_CONTROLLERS; p++)
        if (xbox_InputGetPadState(p, &st) == ERROR_SUCCESS)
            m |= 1u << p;
    return m;
}

static int listed_open(const char *key)
{
    struct xbox_joy_info info[XBOX_JOY_MAX];
    int n = xbox_InputJoyList(info, XBOX_JOY_MAX);
    for (int i = 0; i < n; i++)
        if (!strcmp(info[i].key, key))
            return info[i].open;
    return -1;
}

/* Polls port 0 for ms of real time; the wheel's last snapshot. */
static struct xbox_joy_wheel run_for(int ms)
{
    struct xbox_joy_wheel w;
    uint64_t end = SDL_GetTicks() + (uint64_t)ms;

    do {
        step();
        SDL_Delay(10);
    } while (SDL_GetTicks() < end);
    xbox_JoyWheelRead(0, &w);
    return w;
}

static void write_script(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f)
        printf("FAIL cannot write %s\n", path), exit(1);
    /* A light rim (the closed loop in input_ffb shows why: the spec's DFGT
     * inertia settles in about 4 s), turned to 90 degrees and let go. */
    fputs("physics inertia=0.008\n0:steer=90\n400:hands=off\n", f);
    fclose(f);
}

int main(void)
{
    int n = 0;
    SDL_JoystickID *host;
    struct xbox_joy_wheel w;
    struct xbox_ffb_rec *rec;
    struct xbox_ffb_rec_counts rc;
    XBOX_VIBRATION vib = { 40000, 0 };
    SDL_Event ev;
    FILE *csv;
    char line[1024];
    int rows = 0;

    write_script("vwheel.joy");
    remove("ffb_sdl.csv");
    recomp_env_set(RENV_JOY_VIRTUAL, "@vwheel.joy");
    recomp_env_set(RENV_FFB_FAKE, "ffb_sdl.csv");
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
    /* The enhancement layer's start, as enhance_joy_start does it with
     * RECOMP_FFB_FAKE set. */
    xbox_FfbHostStart();

    /* The first poll starts SDL: the virtual wheel attaches, its preset
     * table is merged, the scan lists and opens it. */
    step();
    step();
    if (listed_open(DFGT_KEY) < 0) {
        printf("SKIP SDL lists no virtual wheel: %s\n", SDL_GetError());
        return 77;
    }
    CHECK(listed_open(DFGT_KEY) == 1, "the virtual DFGT is open (its preset binds it)");
    CHECK(xbox_JoyConfigFindConst(xbox_JoyConfig(), DFGT_KEY) != NULL, "its table is merged");
    CHECK(xbox_FfbCount() == 1 && xbox_FfbHandleOf(0) >= 0, "the recording device attached:"
          " %d devices", xbox_FfbCount());
    CHECK(xbox_FfbCaps(0) == 0xFFu, "every cap: 0x%x", (unsigned)xbox_FfbCaps(0));
    rec = xbox_FfbHostRecOf(DFGT_KEY);
    CHECK(rec != NULL, "kept by key for the physics");

    /* The rim turns to 90 under the script's hands. */
    w = run_for(300);
    CHECK(w.present && fabsf(w.angle_deg - 90.0f) < 3.0f, "held at 90: %.1f (present %d)",
          (double)w.angle_deg, w.present);

    /* The title's rumble goes to the wheel. */
    CHECK(xbox_InputSetState(0, &vib) == ERROR_SUCCESS, "SetState on the wheel's port");
    run_for(100);
    xbox_FfbRecCounts(rec, &rc);
    CHECK(rc.update > 0 && rc.rows > 0, "the forces moved: %u updates, %u rows", rc.update,
          rc.rows);
    vib.wLeftMotorSpeed = 0;
    xbox_InputSetState(0, &vib);

    /* Hands off at 400 ms: the recorded centring spring brings it back. */
    w = run_for(2600);
    CHECK(fabsf(w.angle_deg) < 6.0f, "centred by the recorded spring: %.1f",
          (double)w.angle_deg);

    /* Out of focus: muted, from SDL's event. */
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    SDL_PushEvent(&ev);
    CHECK(xbox_FfbMutes() & XBOX_FFB_MUTE_FOCUS, "focus lost mutes: 0x%x", xbox_FfbMutes());
    ev.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    SDL_PushEvent(&ev);
    CHECK(!(xbox_FfbMutes() & XBOX_FFB_MUTE_FOCUS), "and gained unmutes");

    /* The virtual wheel gone: the scan closes it and its force output. */
    xbox_JoyVirtualStop();
    step();
    step();
    CHECK(listed_open(DFGT_KEY) < 0 && xbox_FfbCount() == 0, "detached: listed %d, %d devices",
          listed_open(DFGT_KEY), xbox_FfbCount());
    xbox_FfbHostStop();

    csv = fopen("ffb_sdl.csv", "r");
    CHECK(csv != NULL, "the recording");
    while (csv && fgets(line, sizeof line, csv))
        rows++;
    if (csv)
        fclose(csv);
    CHECK(rows > 100, "a row per change: %d", rows);
    SDL_Quit();
    printf("input_ffb_sdl (SDL %d.%d.%d): %d checks, %d failed\n",
           SDL_VERSIONNUM_MAJOR(SDL_GetVersion()), SDL_VERSIONNUM_MINOR(SDL_GetVersion()),
           SDL_VERSIONNUM_MICRO(SDL_GetVersion()), g_checks, g_fail);
    return g_fail ? 1 : 0;
}
