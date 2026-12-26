/**
 * xbox_input ffb_sdl -- SDL haptics as a force device (openspec change
 * wheel-page-ffb D8, D12), and the window's focus and the app's background
 * as mutes (D7). POSIX hosts: macOS, Linux, the Deck, Android.
 *
 * xinput_device.c calls xbox_FfbSdlAttach when it opens a joystick and
 * xbox_FfbSdlDetach before it closes one: the haptic is opened from the
 * joystick and closed before it. With RECOMP_FFB_FAKE the device is the
 * recording one instead, so a virtual wheel, which has no haptic, goes
 * through the whole path.
 *
 * Direction: every effect is on SDL_HAPTIC_STEERING_AXIS, where a positive
 * level pulls one way along the wheel's one axis. Drivers disagree on
 * which way that is, so a wheel that pulls the wrong way is the player's
 * ffb_invert (the Wheel page's Invert force row), not a per-driver table
 * here. Untested on hardware (no wheel on the bench): the sign of a real
 * DFGT under macOS and Linux is the first thing to check.
 */
#include "ffb.h"
#include "joy.h"
#include "ffb_sdl.h"
#include "recomp_env.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sdl_ffb {
    SDL_Joystick *js;                   /* the joystick's own handle, not ours */
    SDL_Haptic   *hap;                  /* NULL: rumble only */
    uint32_t      caps;
    int           id[XBOX_FFB_FX_COUNT];
    int           made[XBOX_FFB_FX_COUNT];
    /* The steering axis through joy.c's maths (D2), for the emulated terms. */
    int           axis;
    char          key[XBOX_JOY_KEY_LEN];
};

static int trace(void)
{
    return recomp_env(RENV_FFB_TRACE) != NULL;
}

static uint32_t sdl_caps(void *dev)
{
    return ((struct sdl_ffb *)dev)->caps;
}

static Sint16 s16(float v)
{
    v = v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
    return (Sint16)(v * 32767.0f);
}

static Uint16 u16(float v)
{
    v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
    return (Uint16)(v * 65535.0f);
}

/* The SDL effect for kind with e's numbers, infinite and on the steering
 * axis. */
static void fill(SDL_HapticEffect *fx, int kind, const struct xbox_ffb_effect *e)
{
    SDL_HapticDirection dir;

    memset(fx, 0, sizeof *fx);
    memset(&dir, 0, sizeof dir);
    dir.type = SDL_HAPTIC_STEERING_AXIS;
    dir.dir[0] = 1;
    switch (kind) {
    case XBOX_FFB_FX_CONSTANT:
        fx->type = SDL_HAPTIC_CONSTANT;
        fx->constant.direction = dir;
        fx->constant.length = SDL_HAPTIC_INFINITY;
        fx->constant.level = s16(e->level);
        break;
    case XBOX_FFB_FX_SPRING:
    case XBOX_FFB_FX_DAMPER:
        fx->type = kind == XBOX_FFB_FX_SPRING ? SDL_HAPTIC_SPRING : SDL_HAPTIC_DAMPER;
        fx->condition.direction = dir;
        fx->condition.length = SDL_HAPTIC_INFINITY;
        fx->condition.right_sat[0] = fx->condition.left_sat[0] = 0xFFFF;
        fx->condition.right_coeff[0] = fx->condition.left_coeff[0] = s16(e->coeff);
        fx->condition.center[0] = kind == XBOX_FFB_FX_SPRING ? s16(e->centre) : 0;
        break;
    case XBOX_FFB_FX_SINE:
        fx->type = SDL_HAPTIC_SINE;
        fx->periodic.direction = dir;
        fx->periodic.length = SDL_HAPTIC_INFINITY;
        fx->periodic.period = (Uint16)(e->period_ms ? e->period_ms : 83);
        fx->periodic.magnitude = s16(e->magnitude);
        break;
    default:
        fx->type = SDL_HAPTIC_LEFTRIGHT;
        fx->leftright.length = SDL_HAPTIC_INFINITY;
        fx->leftright.large_magnitude = u16(e->large);
        fx->leftright.small_magnitude = u16(e->small);
        break;
    }
}

static int sdl_create(void *dev, int kind)
{
    struct sdl_ffb *f = dev;
    static const struct xbox_ffb_effect zero;
    SDL_HapticEffect fx;

    if (!f->hap || kind < 0 || kind >= XBOX_FFB_FX_COUNT)
        return -1;
    fill(&fx, kind, &zero);
    f->id[kind] = SDL_CreateHapticEffect(f->hap, &fx);
    if (f->id[kind] < 0) {
        fprintf(stderr, "[FFB] %s: %s would not create: %s\n", f->key, xbox_FfbKindName(kind),
                SDL_GetError());
        return -1;
    }
    f->made[kind] = 1;
    return 0;
}

static int sdl_update(void *dev, int kind, const struct xbox_ffb_effect *e)
{
    struct sdl_ffb *f = dev;
    SDL_HapticEffect fx;
    struct xbox_ffb_effect on_axis;

    if (!f->hap || kind < 0 || kind >= XBOX_FFB_FX_COUNT || !f->made[kind])
        return -1;
    if (kind == XBOX_FFB_FX_SPRING || kind == XBOX_FFB_FX_DAMPER) {
        /* The model's spring is in steer units (lock-relative, after the
         * dead zone, the bind's centre and invert); the firmware's works on
         * the raw axis. Its centre and its stiffness are carried across,
         * through the published config (never freed; the tick holds the
         * device lock, so the joystick outlives this), and a damper's
         * coefficient per steer unit a second the same way. */
        const struct xbox_joy_config *c = xbox_JoyConfig();
        float centre = e->centre, gain = 1.0f;
        xbox_JoySteerToAxis(c, xbox_JoyConfigFindConst(c, f->key), e->centre, &centre, &gain);
        on_axis = *e;
        if (kind == XBOX_FFB_FX_SPRING)
            on_axis.centre = centre;
        on_axis.coeff = e->coeff * gain;
        e = &on_axis;
    }
    fill(&fx, kind, e);
    return SDL_UpdateHapticEffect(f->hap, f->id[kind], &fx) ? 0 : -1;
}

static int sdl_run(void *dev, int kind)
{
    struct sdl_ffb *f = dev;

    if (!f->hap || kind < 0 || kind >= XBOX_FFB_FX_COUNT || !f->made[kind])
        return -1;
    return SDL_RunHapticEffect(f->hap, f->id[kind], 1) ? 0 : -1;
}

static int sdl_stop_all(void *dev)
{
    struct sdl_ffb *f = dev;
    int rc = 0;

    if (f->hap)
        rc = SDL_StopHapticEffects(f->hap) ? 0 : -1;
    if (f->caps & XBOX_FFB_HW_RUMBLE)
        (void)SDL_RumbleJoystick(f->js, 0, 0, 0);
    return rc;
}

static int sdl_rumble(void *dev, float low, float high, uint32_t ms)
{
    struct sdl_ffb *f = dev;
    return SDL_RumbleJoystick(f->js, u16(low), u16(high), ms) ? 0 : -1;
}

static int sdl_autocentre(void *dev, int percent)
{
    struct sdl_ffb *f = dev;
    if (!f->hap || !(f->caps & XBOX_FFB_HW_AUTOCENTRE))
        return -1;
    return SDL_SetHapticAutocenter(f->hap, percent < 0 ? 0 : percent > 100 ? 100 : percent)
               ? 0 : -1;
}

static void sdl_close(void *dev)
{
    struct sdl_ffb *f = dev;

    if (f->hap) {
        for (int k = 0; k < XBOX_FFB_FX_COUNT; k++)
            if (f->made[k])
                SDL_DestroyHapticEffect(f->hap, f->id[k]);
        SDL_CloseHaptic(f->hap);
    }
    free(f);
}

static const struct xbox_ffb_ops k_sdl_ops = {
    sdl_caps, sdl_create, sdl_update, sdl_run, sdl_stop_all, sdl_rumble, sdl_autocentre,
    sdl_close, NULL,
};

/* The wheel's position for the emulated terms, through the published
 * config (never freed, so the pointer outlives a swap). The tick holds the
 * device lock; the joystick stays open until the detach, which waits on
 * that lock. */
struct pos_ud {
    SDL_Joystick *js;
    char key[XBOX_JOY_KEY_LEN];
};
static struct pos_ud g_pos[XBOX_JOY_MAX];

static int sdl_pos(void *ud, float *angle_deg, float *steer)
{
    const struct pos_ud *p = ud;
    const struct xbox_joy_config *c = xbox_JoyConfig();
    const struct xbox_joy_dev_cfg *d = xbox_JoyConfigFindConst(c, p->key);
    int a = d ? xbox_JoySteerAxis(d) : -1;

    if (a < 0 || !p->js)
        return 0;
    xbox_JoyWheelAngle(c, d, SDL_GetJoystickAxis(p->js, a), angle_deg, steer);
    return 1;
}

static uint32_t caps_of(SDL_Haptic *h)
{
    Uint32 f = h ? SDL_GetHapticFeatures(h) : 0;
    uint32_t c = 0;

    if (f & SDL_HAPTIC_CONSTANT)   c |= XBOX_FFB_HW_CONSTANT;
    if (f & SDL_HAPTIC_SPRING)     c |= XBOX_FFB_HW_SPRING;
    if (f & SDL_HAPTIC_DAMPER)     c |= XBOX_FFB_HW_DAMPER;
    if (f & SDL_HAPTIC_SINE)       c |= XBOX_FFB_HW_SINE;
    if (f & SDL_HAPTIC_LEFTRIGHT)  c |= XBOX_FFB_HW_LEFTRIGHT;
    if (f & SDL_HAPTIC_AUTOCENTER) c |= XBOX_FFB_HW_AUTOCENTRE;
    if (f & SDL_HAPTIC_GAIN)       c |= XBOX_FFB_HW_GAIN;
    return c;
}

int xbox_FfbSdlAttach(SDL_Joystick *js, const struct xbox_joy_info *info)
{
    const struct xbox_joy_config *c = xbox_JoyConfig();
    const struct xbox_joy_dev_cfg *d = xbox_JoyConfigFindConst(c, info->key);
    struct pos_ud *pu;
    struct sdl_ffb *f;
    struct xbox_ffb_rec *rec;
    int player = d ? d->player - 1 : 0, h;

    /* Only a wheel: a flight stick with a rumble motor is not one (D1).
     * Forces off (input.ffb, or the device's ffb) open nothing: the wheel
     * keeps its own firmware centring rather than a haptic held at
     * autocentre 0 and muted, which would leave the rim limp (D7). */
    if (!js || !xbox_JoyFfbWanted(c, info, d) || info->dev < 0 || info->dev >= XBOX_JOY_MAX)
        return -1;
    pu = &g_pos[info->dev];
    pu->js = js;
    snprintf(pu->key, sizeof pu->key, "%s", info->key);
    if ((rec = xbox_FfbHostRecFor(info->key))) {
        h = xbox_FfbHostAttach(&xbox_ffb_rec_ops, rec, player, info->key, sdl_pos, pu);
        if (trace())
            fprintf(stderr, "[FFB] %s: the recording device stands in for its haptic (%d)\n",
                    info->key, h);
        return h;
    }
    if (!(f = calloc(1, sizeof *f)))
        return -1;
    f->js = js;
    snprintf(f->key, sizeof f->key, "%s", info->key);
    if (SDL_IsJoystickHaptic(js)) {
        if (!SDL_WasInit(SDL_INIT_HAPTIC))
            SDL_InitSubSystem(SDL_INIT_HAPTIC);
        f->hap = SDL_OpenHapticFromJoystick(js);
        if (!f->hap)
            fprintf(stderr, "[FFB] %s: its haptic would not open: %s\n", info->key,
                    SDL_GetError());
    }
    f->caps = caps_of(f->hap);
    if (SDL_GetBooleanProperty(SDL_GetJoystickProperties(js), SDL_PROP_JOYSTICK_CAP_RUMBLE_BOOLEAN,
                               false))
        f->caps |= XBOX_FFB_HW_RUMBLE;
    if (f->hap && (f->caps & XBOX_FFB_HW_GAIN))
        (void)SDL_SetHapticGain(f->hap, 100);
    h = f->caps ? xbox_FfbHostAttach(&k_sdl_ops, f, player, info->key, sdl_pos, pu) : -1;
    if (h < 0) {
        if (f->hap)
            SDL_CloseHaptic(f->hap);
        free(f);
        if (trace())
            fprintf(stderr, "[FFB] %s: no force output\n", info->key);
        return -1;
    }
    return h;
}

void xbox_FfbSdlDetach(int h, int dev, int restore)
{
    xbox_FfbHostDetach(h, restore);
    if (dev >= 0 && dev < XBOX_JOY_MAX)
        memset(&g_pos[dev], 0, sizeof g_pos[dev]);
}

/* Any thread, with SDL's event lock held: flags only. */
static bool SDLCALL focus_watch(void *ud, SDL_Event *ev)
{
    (void)ud;
    switch (ev->type) {
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        xbox_FfbMute(XBOX_FFB_MUTE_FOCUS, 1);
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        xbox_FfbMute(XBOX_FFB_MUTE_FOCUS, 0);
        break;
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND:
        xbox_FfbMute(XBOX_FFB_MUTE_SUSPEND, 1);
        break;
    case SDL_EVENT_WILL_ENTER_FOREGROUND:
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        xbox_FfbMute(XBOX_FFB_MUTE_SUSPEND, 0);
        break;
    default:
        break;
    }
    return true;
}

void xbox_FfbSdlStart(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    SDL_AddEventWatch(focus_watch, NULL);
}
