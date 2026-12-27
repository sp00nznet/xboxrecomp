/**
 * xbox_input joy_virtual_sdl -- the virtual wheel as an SDL virtual
 * joystick (openspec change wheel-page-ffb D11.1). POSIX hosts.
 *
 * RECOMP_DEBUG=joy_virtual=<dfgt|g29|@script>: a wheel nobody owns goes
 * through the whole path a real one takes. SDL lists it (type wheel, the
 * preset's vendor and product), xinput_device.c opens it because joy.c
 * holds the preset's bindings for its key (in memory, never in a settings
 * file), the Wheel page shows it, and its script turns the rim, presses
 * the pedals and the buttons. With RECOMP_DEBUG=ffb_fake the recording
 * device stands in for its haptic, and the torque that device would make
 * turns the rim through the script's physics: the closed loop a player's
 * hands would feel, with no wheel on the desk.
 *
 * The force thread steps it every 10 ms (xbox_FfbHostSetTickHook). Steps
 * on the poll clock ("g") are for the tests' closed loop, which counts
 * its own polls; here they count the force thread's ticks.
 */
#include "ffb_sdl.h"
#include "ffb.h"
#include "joy.h"
#include "joy_vwheel.h"
#include "input_map.h"
#include "recomp_env.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct xbox_vwheel *g_vw;
static SDL_JoystickID g_id;
static SDL_Joystick *g_js;              /* our own handle, for the setters */
static char g_key[XBOX_JOY_KEY_LEN];
static uint64_t g_ticks, g_t0;

/* The preset's bindings: what a player would set on the Wheel and
 * Controls pages for a DFGT in native mode. */
static void preset_bindings(const struct xbox_vwheel *vw, struct xbox_joy_dev_cfg *d)
{
    static const int k_buttons[][2] = {
        { 0, INPUT_A }, { 1, INPUT_B }, { 2, INPUT_X }, { 3, INPUT_Y },
        { 8, INPUT_BACK }, { 9, INPUT_START },
    };
    struct xbox_joy_bind *b;

    memset(d, 0, sizeof *d);
    snprintf(d->key, sizeof d->key, "%s", g_key);
    d->player = 1;
    d->steer_mode = XBOX_JOY_STEER_AUTO;
    d->wheel_degrees = vw->degrees;
    xbox_FfbCfgDefaults(&d->ffb);
    for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++)
        xbox_JoyBindDefaults(&d->src[s], XBOX_JOY_MODE_FULL);
    b = &d->src[0];
    b->target = XBOX_JOY_T_LEFT_X;
    /* Pedals rest at +32767 and press toward -32768 (D11.1). */
    xbox_JoyBindDefaults(&d->src[1], XBOX_JOY_MODE_PEDAL);
    d->src[1].target = XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER;
    d->src[1].invert = 1;
    xbox_JoyBindDefaults(&d->src[2], XBOX_JOY_MODE_PEDAL);
    d->src[2].target = XBOX_JOY_T_CONTROL + INPUT_LEFT_TRIGGER;
    d->src[2].invert = 1;
    for (size_t i = 0; i < sizeof k_buttons / sizeof k_buttons[0]; i++)
        if (k_buttons[i][0] < vw->nbuttons)
            d->src[XBOX_JOY_SRC_BUTTON(k_buttons[i][0])].target =
                XBOX_JOY_T_CONTROL + k_buttons[i][1];
    if (vw->nhats > 0) {
        d->src[XBOX_JOY_SRC_HAT(0, XBOX_JOY_DIR_UP)].target = XBOX_JOY_T_CONTROL + INPUT_DPAD_UP;
        d->src[XBOX_JOY_SRC_HAT(0, XBOX_JOY_DIR_DOWN)].target =
            XBOX_JOY_T_CONTROL + INPUT_DPAD_DOWN;
        d->src[XBOX_JOY_SRC_HAT(0, XBOX_JOY_DIR_LEFT)].target =
            XBOX_JOY_T_CONTROL + INPUT_DPAD_LEFT;
        d->src[XBOX_JOY_SRC_HAT(0, XBOX_JOY_DIR_RIGHT)].target =
            XBOX_JOY_T_CONTROL + INPUT_DPAD_RIGHT;
    }
}

/* The torque the recording device makes now, as the physics wants it:
 * steer over half the lock in force, the rate in steer a second over 10
 * (ffb_rec.c's units). 0 without a recording device. */
static float torque(void *ud, float angle, float rate)
{
    const struct xbox_ffb_rec *r = xbox_FfbHostRecOf(g_key);
    const struct xbox_joy_config *c = xbox_JoyConfig();
    const struct xbox_joy_dev_cfg *d = xbox_JoyConfigFindConst(c, g_key);
    float half = d ? xbox_JoyLockDeg(c, d) * 0.5f : 450.0f, s;

    (void)ud;
    if (!r || half <= 0.0f)
        return 0.0f;
    s = angle / half;
    s = s > 1.0f ? 1.0f : s < -1.0f ? -1.0f : s;
    return xbox_FfbRecTorque(r, s, rate / half / 10.0f);
}

static void tick(uint64_t now)
{
    struct xbox_vwheel *vw = g_vw;

    if (!vw || !g_js)
        return;
    /* The script's times are from the wheel's first tick, not the host's
     * boot. */
    if (!g_t0)
        g_t0 = now;
    xbox_VWheelStep(vw, now - g_t0, ++g_ticks, torque, NULL);
    for (int a = 0; a < vw->naxes; a++)
        SDL_SetJoystickVirtualAxis(g_js, a, xbox_VWheelAxis(vw, a));
    for (int b = 0; b < vw->nbuttons && b < XBOX_VWHEEL_BUTTONS; b++)
        SDL_SetJoystickVirtualButton(g_js, b, (vw->buttons >> b & 1) != 0);
    for (int h = 0; h < vw->nhats && h < XBOX_VWHEEL_HATS; h++)
        SDL_SetJoystickVirtualHat(g_js, h, vw->hat[h]);
}

void xbox_JoyVirtualStart(void)
{
    const char *spec = recomp_env(RENV_JOY_VIRTUAL);
    struct xbox_joy_dev_cfg d;
    SDL_VirtualJoystickDesc desc;
    char err[200];

    if (!spec || g_vw)
        return;
    if (!(g_vw = calloc(1, sizeof *g_vw)))
        return;
    /* The key alone means the DFGT. */
    if (!*spec || !strcmp(spec, "1"))
        spec = "dfgt";
    if (xbox_VWheelLoad(g_vw, spec, err, sizeof err) != 0) {
        fprintf(stderr, "[JOY] joy_virtual: %s; no virtual wheel\n", err);
        free(g_vw);
        g_vw = NULL;
        return;
    }
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_WHEEL;
    desc.vendor_id = g_vw->vid;
    desc.product_id = g_vw->pid;
    desc.naxes = (Uint16)g_vw->naxes;
    desc.nbuttons = (Uint16)g_vw->nbuttons;
    desc.nhats = (Uint16)g_vw->nhats;
    desc.name = g_vw->name;
    snprintf(g_key, sizeof g_key, "%04x_%04x", g_vw->vid, g_vw->pid);
    /* The bindings first, so the scan that lists it opens it. */
    preset_bindings(g_vw, &d);
    xbox_JoySetVirtual(&d);
    g_id = SDL_AttachVirtualJoystick(&desc);
    if (!g_id || !(g_js = SDL_OpenJoystick(g_id))) {
        fprintf(stderr, "[JOY] joy_virtual: SDL would not attach it: %s\n", SDL_GetError());
        xbox_JoySetVirtual(NULL);
        if (g_id)
            SDL_DetachVirtualJoystick(g_id);
        g_id = 0;
        free(g_vw);
        g_vw = NULL;
        return;
    }
    /* At rest before the first tick: pedals up, the rim centred. */
    for (int a = 0; a < g_vw->naxes; a++)
        SDL_SetJoystickVirtualAxis(g_js, a, xbox_VWheelAxis(g_vw, a));
    fprintf(stderr, "[JOY] joy_virtual: %s \"%s\" (%d degrees, %d steps)%s\n", g_key,
            g_vw->name, g_vw->degrees, g_vw->nsteps,
            xbox_FfbHostFake(NULL, 0, NULL) ? ", turned by the recorded forces" : "");
    fflush(stderr);
    xbox_FfbHostSetTickHook(tick);
}

void xbox_JoyVirtualStop(void)
{
    xbox_FfbHostSetTickHook(NULL);
    if (g_js)
        SDL_CloseJoystick(g_js);
    if (g_id)
        SDL_DetachVirtualJoystick(g_id);
    g_js = NULL;
    g_id = 0;
    free(g_vw);
    g_vw = NULL;
    g_ticks = g_t0 = 0;
    xbox_JoySetVirtual(NULL);
}
