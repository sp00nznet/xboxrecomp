/**
 * xbox_input touch -- the on-screen controls' model (touch.h): the layout,
 * the fingers, the show/hide machine and the published pad. No SDL, no
 * overlay, no clock: touch_sdl.c feeds it, input_core.c reads it.
 */
#include "touch.h"
#include "pad_map.h"
#include "pointer.h"
#include "recomp_env.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define spin_yield() SwitchToThread()
#else
#include <sched.h>
#define spin_yield() sched_yield()
#endif

/* ── the controls and the default layout (D3) ─────────────────────────── */

static const char *const k_names[XBOX_TOUCH_TARGETS] = {
    "left_stick", "right_stick", "dpad", "face", "black", "white", "left_trigger",
    "right_trigger", "back", "start", "left_thumb", "right_thumb", "menu", "tilt_centre",
    "a", "b", "x", "y",
};

/* Landscape, normalised to the safe area, sizes in points: a starting
 * point the device tests tune (tests/input_touch checks no two overlap at
 * the reference safe areas). White sits on the left and Black on the
 * right, where the fork's map puts them (White = left shoulder, Black =
 * right, pad_map.h), so a player who knows a modern pad finds them where
 * the shoulders are. */
static const struct { float x, y, size; int kind; } k_default[XBOX_TOUCH_COUNT] = {
    [XBOX_TOUCH_LEFT_TRIGGER]  = { 0.06f, 0.12f, 70, XBOX_TOUCH_KIND_PILL },
    [XBOX_TOUCH_WHITE]         = { 0.18f, 0.12f, 56, XBOX_TOUCH_KIND_PILL },
    [XBOX_TOUCH_LEFT_STICK]    = { 0.12f, 0.58f, 150, XBOX_TOUCH_KIND_STICK },
    [XBOX_TOUCH_DPAD]          = { 0.30f, 0.80f, 120, XBOX_TOUCH_KIND_DPAD },
    [XBOX_TOUCH_LEFT_THUMB]    = { 0.05f, 0.90f, 48, XBOX_TOUCH_KIND_BUTTON },
    [XBOX_TOUCH_BACK]          = { 0.42f, 0.08f, 48, XBOX_TOUCH_KIND_BUTTON },
    [XBOX_TOUCH_MENU]          = { 0.50f, 0.08f, 44, XBOX_TOUCH_KIND_BUTTON },
    /* Only while tilt steering is on (openspec tilt-steering D9):
     * between White and Back, clear of both at the reference areas. */
    [XBOX_TOUCH_TILT_CENTRE]   = { 0.30f, 0.08f, 56, XBOX_TOUCH_KIND_PILL },
    [XBOX_TOUCH_START]         = { 0.58f, 0.08f, 48, XBOX_TOUCH_KIND_BUTTON },
    [XBOX_TOUCH_RIGHT_TRIGGER] = { 0.94f, 0.12f, 70, XBOX_TOUCH_KIND_PILL },
    [XBOX_TOUCH_BLACK]         = { 0.82f, 0.12f, 56, XBOX_TOUCH_KIND_PILL },
    [XBOX_TOUCH_FACE]          = { 0.88f, 0.50f, 170, XBOX_TOUCH_KIND_CLUSTER },
    [XBOX_TOUCH_RIGHT_STICK]   = { 0.70f, 0.80f, 120, XBOX_TOUCH_KIND_STICK },
    [XBOX_TOUCH_RIGHT_THUMB]   = { 0.95f, 0.90f, 48, XBOX_TOUCH_KIND_BUTTON },
};

/* A face button's diameter and its centre's offset, in the cluster's side:
 * a diamond of four 0.38 buttons whose outer edges touch the side. */
#define FACE_BTN 0.38f
#define FACE_OFF 0.31f
#define PLACE_MIN 24.0f
#define PLACE_MAX 400.0f
#define PLACE_AREA 0.45f         /* of the safe area's shorter side, at most */
#define ZONE 1.25f              /* the hit zone over the drawn circle */
#define ZONE_STICK 1.5f
#define STICK_REACH 0.85f
#define STICK_DEAD 0.08f
#define DPAD_DEAD 0.25f
#define TAP_PT 12.0f            /* a menu tap moves less than this */
#define WHEEL_PT 40.0f          /* a menu drag's points per wheel step */

const char *xbox_TouchTargetName(int target)
{
    return target >= 0 && target < XBOX_TOUCH_TARGETS ? k_names[target] : NULL;
}

int xbox_TouchTargetFromName(const char *name)
{
    if (!name)
        return -1;
    for (int t = 0; t < XBOX_TOUCH_TARGETS; t++)
        if (!strcmp(name, k_names[t]))
            return t;
    return -1;
}

static const char *const k_modes[] = { "auto", "on", "off" };

int xbox_TouchModeFromName(const char *name)
{
    for (int i = 0; name && i < 3; i++)
        if (!strcmp(name, k_modes[i]))
            return i;
    return -1;
}

const char *xbox_TouchModeName(int mode)
{
    return mode >= 0 && mode < 3 ? k_modes[mode] : "auto";
}

int xbox_TouchModeResolve(int mode)
{
    if (mode == XBOX_TOUCH_MODE_ON)
        return 1;
    if (mode == XBOX_TOUCH_MODE_OFF)
        return 0;
#if (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
    return 1;
#else
    return 0;
#endif
}

void xbox_TouchConfigDefaults(struct xbox_touch_config *c)
{
    memset(c, 0, sizeof *c);
    c->mode = XBOX_TOUCH_MODE_AUTO;
    c->enabled = xbox_TouchModeResolve(c->mode);
    c->opacity = XBOX_TOUCH_OPACITY_DEF;
    c->scale = XBOX_TOUCH_SCALE_DEF;
}

void xbox_TouchDefaultPlace(int control, float *x, float *y, float *size)
{
    if (control < 0 || control >= XBOX_TOUCH_COUNT) {
        *x = *y = 0.5f;
        *size = 48;
        return;
    }
    *x = k_default[control].x;
    *y = k_default[control].y;
    *size = k_default[control].size;
}

int xbox_TouchParsePlace(struct xbox_touch_config *c, const char *control, const double *v,
                         int n, char *err, size_t errlen)
{
    int t = xbox_TouchTargetFromName(control);
    if (t < 0 || t >= XBOX_TOUCH_COUNT) {
        snprintf(err, errlen, "unknown control '%s'", control ? control : "");
        return -1;
    }
    if (n != 2 && n != 3) {
        snprintf(err, errlen, "%s: want [x, y] or [x, y, size], got %d number%s", control, n,
                 n == 1 ? "" : "s");
        return -1;
    }
    if (!(v[0] >= 0.0 && v[0] <= 1.0) || !(v[1] >= 0.0 && v[1] <= 1.0)) {
        snprintf(err, errlen, "%s: x and y must be 0..1 (of the safe area)", control);
        return -1;
    }
    if (n == 3 && !(v[2] >= PLACE_MIN && v[2] <= PLACE_MAX)) {
        snprintf(err, errlen, "%s: size must be %d..%d points", control, (int)PLACE_MIN,
                 (int)PLACE_MAX);
        return -1;
    }
    c->place[t].x = (float)v[0];
    c->place[t].y = (float)v[1];
    c->place[t].size = n == 3 ? (float)v[2] : 0.0f;
    c->place[t].set = 1;
    return 0;
}

int xbox_TouchParseHide(struct xbox_touch_config *c, const char *name, char *err, size_t errlen)
{
    int t = xbox_TouchTargetFromName(name);
    if (t < 0) {
        snprintf(err, errlen, "hide: unknown control '%s'", name ? name : "");
        return -1;
    }
    /* With no pad and no keyboard the button is the one way into the
     * menu a player can find (Back+L3 held is the other). */
    if (t == XBOX_TOUCH_MENU) {
        snprintf(err, errlen, "hide: 'menu' stays, the touch player's only way into the menu");
        return -1;
    }
    c->hidden |= 1u << t;
    return 0;
}

static float clamp_to(double v, float lo, float hi, float def, int *clamped)
{
    *clamped = 0;
    if (!(v == v)) {   /* NaN */
        *clamped = 1;
        return def;
    }
    if (v < lo) {
        *clamped = 1;
        return lo;
    }
    if (v > hi) {
        *clamped = 1;
        return hi;
    }
    return (float)v;
}

float xbox_TouchClampOpacity(double v, int *clamped)
{
    return clamp_to(v, 0.1f, 1.0f, XBOX_TOUCH_OPACITY_DEF, clamped);
}

float xbox_TouchClampScale(double v, int *clamped)
{
    return clamp_to(v, 0.5f, 2.0f, XBOX_TOUCH_SCALE_DEF, clamped);
}

/* ── the layout ──────────────────────────────────────────────────────── */

void xbox_TouchLayoutResolve(const struct xbox_touch_config *c, float sx, float sy, float sw,
                             float sh, struct xbox_touch_layout *out)
{
    float lim = (sw < sh ? sw : sh) * PLACE_AREA;
    float scale = c ? c->scale : XBOX_TOUCH_SCALE_DEF;
    uint32_t hidden = c ? c->hidden : 0;

    memset(out, 0, sizeof *out);
    out->sx = sx;
    out->sy = sy;
    out->sw = sw;
    out->sh = sh;
    for (int t = 0; t < XBOX_TOUCH_COUNT; t++) {
        struct xbox_touch_item *it = &out->t[t];
        float x = k_default[t].x, y = k_default[t].y, size = k_default[t].size, r;
        if (c && c->place[t].set) {
            x = c->place[t].x;
            y = c->place[t].y;
            if (c->place[t].size > 0)
                size = c->place[t].size;
        }
        size *= scale;
        if (size > lim)
            size = lim;
        r = size * 0.5f;
        it->x = sx + x * sw;
        it->y = sy + y * sh;
        /* The whole control inside the area; one larger than the area
         * (a tiny window) sits at its middle. */
        it->x = sw < 2 * r ? sx + sw * 0.5f : it->x < sx + r ? sx + r
              : it->x > sx + sw - r ? sx + sw - r : it->x;
        it->y = sh < 2 * r ? sy + sh * 0.5f : it->y < sy + r ? sy + r
              : it->y > sy + sh - r ? sy + sh - r : it->y;
        it->r = r;
        it->kind = k_default[t].kind;
        it->shown = !(hidden & (1u << t));
        if (t == XBOX_TOUCH_TILT_CENTRE && !(c && c->tilt))
            it->shown = 0;
    }
    /* The face buttons: Y at the top, B right, X left, A at the bottom. */
    {
        const struct xbox_touch_item *f = &out->t[XBOX_TOUCH_FACE];
        static const float k_dir[4][2] = { { 0, 1 }, { 1, 0 }, { -1, 0 }, { 0, -1 } };
        float side = 2 * f->r;
        for (int i = 0; i < 4; i++) {
            struct xbox_touch_item *it = &out->t[XBOX_TOUCH_A + i];
            it->x = f->x + k_dir[i][0] * FACE_OFF * side;
            it->y = f->y + k_dir[i][1] * FACE_OFF * side;
            it->r = FACE_BTN * side * 0.5f;
            it->kind = XBOX_TOUCH_KIND_BUTTON;
            it->shown = f->shown && !(hidden & (1u << (XBOX_TOUCH_A + i)));
        }
    }
}

static float zone_of(const struct xbox_touch_item *it)
{
    return it->r * (it->kind == XBOX_TOUCH_KIND_STICK ? ZONE_STICK : ZONE);
}

static int in_zone(const struct xbox_touch_item *it, float x, float y, float *score)
{
    float dx = x - it->x, dy = y - it->y, z = zone_of(it);
    float d = sqrtf(dx * dx + dy * dy);
    if (!it->shown || it->kind == XBOX_TOUCH_KIND_CLUSTER || z <= 0 || d > z)
        return 0;
    *score = d / z;
    return 1;
}

int xbox_TouchHit(const struct xbox_touch_layout *l, float x, float y)
{
    int best = -1;
    float best_s = 2.0f, s;
    for (int t = 0; t < XBOX_TOUCH_TARGETS; t++)
        if (in_zone(&l->t[t], x, y, &s) && s < best_s) {
            best = t;
            best_s = s;
        }
    return best;
}

/* ── the math (D5) ───────────────────────────────────────────────────── */

static int16_t axis(float v)
{
    float s = v * 32767.0f;
    if (s > 32767.0f)
        s = 32767.0f;
    if (s < -32767.0f)
        s = -32767.0f;
    return (int16_t)(s < 0 ? s - 0.5f : s + 0.5f);
}

void xbox_TouchStick(float dx, float dy, float r, int16_t *x, int16_t *y)
{
    float reach = STICK_REACH * r, u, v, m;
    *x = *y = 0;
    if (reach <= 0)
        return;
    u = dx / reach;
    v = dy / reach;
    m = sqrtf(u * u + v * v);
    if (m <= STICK_DEAD)
        return;
    if (m > 1.0f) {
        u /= m;
        v /= m;
        m = 1.0f;
    }
    /* The rest of the travel rescaled from the deadzone's edge, so a
     * finger just past it moves the stick a little, not 8%. */
    {
        float k = (m - STICK_DEAD) / (1.0f - STICK_DEAD) / m;
        *x = axis(u * k);
        *y = axis(-v * k);    /* points grow down; the Duke's Y is up */
    }
}

uint16_t xbox_TouchDpad(float dx, float dy, float r)
{
    static const uint16_t k_sector[8] = {
        XBOX_GAMEPAD_DPAD_RIGHT,
        XBOX_GAMEPAD_DPAD_RIGHT | XBOX_GAMEPAD_DPAD_UP,
        XBOX_GAMEPAD_DPAD_UP,
        XBOX_GAMEPAD_DPAD_UP | XBOX_GAMEPAD_DPAD_LEFT,
        XBOX_GAMEPAD_DPAD_LEFT,
        XBOX_GAMEPAD_DPAD_LEFT | XBOX_GAMEPAD_DPAD_DOWN,
        XBOX_GAMEPAD_DPAD_DOWN,
        XBOX_GAMEPAD_DPAD_DOWN | XBOX_GAMEPAD_DPAD_RIGHT,
    };
    float deg;
    int s;
    if (r <= 0 || sqrtf(dx * dx + dy * dy) < DPAD_DEAD * r)
        return 0;
    deg = atan2f(-dy, dx) * (180.0f / 3.14159265f);
    s = (int)floorf((deg + 22.5f) / 45.0f);
    return k_sector[((s % 8) + 8) % 8];
}

/* ── state (the window's thread writes; see touch.h) ─────────────────── */

struct finger {
    uint64_t id;
    int used;
    int target;                 /* -1: down outside every zone */
    int pointer;                /* the menu's pointer (D7) */
    int dragged;                /* the menu: moved past a tap */
    float x0, y0, x, y;
    float wheel_y;              /* the menu: where the last wheel step was sent */
};

static struct finger s_f[XBOX_TOUCH_FINGERS];
static const struct xbox_touch_config *s_cfg;     /* atomic; never freed */
static struct xbox_touch_layout s_lay;
static const struct xbox_touch_config *s_lay_cfg; /* the config s_lay was resolved with */
static float s_area[4], s_density = 1.0f;
static int s_lay_ok;
static struct xbox_touch_machine s_m;
static void (*s_menu_fn)(void);
static void (*s_tilt_fn)(void);
static int s_live;                                /* atomic */
static int s_sticks;                              /* atomic: XBOX_TOUCH_SRC_LEFT/RIGHT held */
static int s_menu_ptr;      /* the menu is open: fingers are its pointer (D7) */
static struct xbox_touch_inputs s_in;             /* the last step's inputs */
static uint64_t s_in_ms;                          /* and its clock */
static int s_screen_seen;                         /* atomic: a touch screen answered */
static int s_offered;                             /* atomic: the Touch rows were offered */

/* The published pad (D2): one struct copy under a spin lock, as g_raw in
 * input_core.c. */
static InputRaw s_raw;
static DWORD s_packet;
static unsigned char s_lock;

static void spin_lock(unsigned char *l)
{
    unsigned spins = 0;
    while (__atomic_test_and_set(l, __ATOMIC_ACQUIRE))
        if (++spins >= 64) {
            spins = 0;
            spin_yield();
        }
}

static void spin_unlock(unsigned char *l)
{
    __atomic_clear(l, __ATOMIC_RELEASE);
}

static int trace_on(void)
{
    return recomp_env(RENV_TOUCH_TRACE) != NULL;
}

static int touch_src(DWORD slot, InputRaw *raw, DWORD *packet)
{
    if (slot != 0 || !__atomic_load_n(&s_live, __ATOMIC_ACQUIRE))
        return 0;
    if (raw) {
        spin_lock(&s_lock);
        *raw = s_raw;
        if (packet)
            *packet = s_packet;
        spin_unlock(&s_lock);
    }
    return XBOX_TOUCH_SRC_LIVE | __atomic_load_n(&s_sticks, __ATOMIC_ACQUIRE);
}

int xbox_TouchLive(DWORD slot)
{
    return slot == 0 && __atomic_load_n(&s_live, __ATOMIC_ACQUIRE);
}

int xbox_TouchRead(InputRaw *raw, DWORD *packet)
{
    spin_lock(&s_lock);
    if (raw)
        *raw = s_raw;
    if (packet)
        *packet = s_packet;
    spin_unlock(&s_lock);
    return xbox_TouchLive(0);
}

void xbox_TouchSetConfig(const struct xbox_touch_config *c)
{
    struct xbox_touch_config *n = NULL;
    if (c && (n = malloc(sizeof *n)) != NULL)
        *n = *c;
    __atomic_store_n(&s_cfg, n, __ATOMIC_RELEASE);
    /* input_core.c consults the source only while one is installed: off,
     * its probe pays one load of a NULL pointer. */
    xbox_InputSetTouchSource(n && n->enabled ? touch_src : NULL);
}

const struct xbox_touch_config *xbox_TouchConfig(void)
{
    return __atomic_load_n(&s_cfg, __ATOMIC_ACQUIRE);
}

void xbox_TouchSetMenuFn(void (*fn)(void))
{
    __atomic_store_n(&s_menu_fn, fn, __ATOMIC_RELEASE);
}

void xbox_TouchSetTiltFn(void (*fn)(void))
{
    __atomic_store_n(&s_tilt_fn, fn, __ATOMIC_RELEASE);
}

int xbox_TouchMenuRequest(void)
{
    void (*menu)(void) = __atomic_load_n(&s_menu_fn, __ATOMIC_ACQUIRE);
    if (!menu)
        return 0;
    menu();
    return 1;
}

static void resolve(void)
{
    const struct xbox_touch_config *c = xbox_TouchConfig();
    if (s_lay_ok && s_lay_cfg == c)
        return;
    xbox_TouchLayoutResolve(c, s_area[0], s_area[1], s_area[2], s_area[3], &s_lay);
    s_lay_cfg = c;
    s_lay_ok = 1;
}

void xbox_TouchSetSafeArea(float sx, float sy, float sw, float sh, float density)
{
    if (density <= 0)
        density = 1.0f;
    if (s_area[0] != sx || s_area[1] != sy || s_area[2] != sw || s_area[3] != sh) {
        int held = 0;
        for (int i = 0; i < XBOX_TOUCH_FINGERS; i++)
            held |= s_f[i].used && !s_f[i].pointer;
        s_area[0] = sx;
        s_area[1] = sy;
        s_area[2] = sw;
        s_area[3] = sh;
        s_lay_ok = 0;
        /* A rotation moves the controls under a held finger: its stick
         * would jump to the new centre's offset. Let go instead. */
        if (held)
            xbox_TouchReleaseAll();
    }
    s_density = density;
    resolve();
}

const struct xbox_touch_layout *xbox_TouchLayout(void)
{
    resolve();
    return &s_lay;
}

void xbox_TouchGamepad(XBOX_GAMEPAD *g)
{
    memset(g, 0, sizeof *g);
    for (int i = 0; i < XBOX_TOUCH_FINGERS; i++) {
        const struct finger *f = &s_f[i];
        const struct xbox_touch_item *it;
        if (!f->used || f->pointer || f->target < 0)
            continue;
        it = &s_lay.t[f->target];
        switch (f->target) {
        case XBOX_TOUCH_LEFT_STICK:
            xbox_TouchStick(f->x - it->x, f->y - it->y, it->r, &g->sThumbLX, &g->sThumbLY);
            break;
        case XBOX_TOUCH_RIGHT_STICK:
            xbox_TouchStick(f->x - it->x, f->y - it->y, it->r, &g->sThumbRX, &g->sThumbRY);
            break;
        case XBOX_TOUCH_DPAD:
            g->wButtons |= xbox_TouchDpad(f->x - it->x, f->y - it->y, it->r);
            break;
        case XBOX_TOUCH_A: g->bAnalogButtons[XBOX_BUTTON_A] = 255; break;
        case XBOX_TOUCH_B: g->bAnalogButtons[XBOX_BUTTON_B] = 255; break;
        case XBOX_TOUCH_X: g->bAnalogButtons[XBOX_BUTTON_X] = 255; break;
        case XBOX_TOUCH_Y: g->bAnalogButtons[XBOX_BUTTON_Y] = 255; break;
        case XBOX_TOUCH_BLACK: g->bAnalogButtons[XBOX_BUTTON_BLACK] = 255; break;
        case XBOX_TOUCH_WHITE: g->bAnalogButtons[XBOX_BUTTON_WHITE] = 255; break;
        /* A press is full travel: a finger has no pressure to give. */
        case XBOX_TOUCH_LEFT_TRIGGER: g->bAnalogButtons[XBOX_BUTTON_LTRIGGER] = 255; break;
        case XBOX_TOUCH_RIGHT_TRIGGER: g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] = 255; break;
        case XBOX_TOUCH_BACK: g->wButtons |= XBOX_GAMEPAD_BACK; break;
        case XBOX_TOUCH_START: g->wButtons |= XBOX_GAMEPAD_START; break;
        case XBOX_TOUCH_LEFT_THUMB: g->wButtons |= XBOX_GAMEPAD_LEFT_THUMB; break;
        case XBOX_TOUCH_RIGHT_THUMB: g->wButtons |= XBOX_GAMEPAD_RIGHT_THUMB; break;
        default: break;   /* the menu and tilt_centre buttons: their callbacks */
        }
    }
}

/* The fingers' Duke state into the published pad; the packet moves when
 * the raw state does, so a title that reads edges by packet sees each. */
static void publish(void)
{
    XBOX_GAMEPAD g;
    InputRaw raw;
    int sticks = 0;
    for (int i = 0; i < XBOX_TOUCH_FINGERS; i++) {
        const struct finger *f = &s_f[i];
        if (f->used && !f->pointer && f->target == XBOX_TOUCH_LEFT_STICK)
            sticks |= XBOX_TOUCH_SRC_LEFT;
        else if (f->used && !f->pointer && f->target == XBOX_TOUCH_RIGHT_STICK)
            sticks |= XBOX_TOUCH_SRC_RIGHT;
    }
    __atomic_store_n(&s_sticks, sticks, __ATOMIC_RELEASE);
    xbox_TouchGamepad(&g);
    xbox_PadRawFromGamepad(&g, 0, &raw);
    if (!memcmp(&raw, &s_raw, sizeof raw))
        return;
    spin_lock(&s_lock);
    s_raw = raw;
    s_packet++;
    spin_unlock(&s_lock);
    if (trace_on())
        fprintf(stderr, "[TOUCH] pad: buttons 0x%04x A%d B%d X%d Y%d K%d W%d LT%d RT%d"
                " L(%d,%d) R(%d,%d)\n", g.wButtons, g.bAnalogButtons[0] > 0,
                g.bAnalogButtons[1] > 0, g.bAnalogButtons[2] > 0, g.bAnalogButtons[3] > 0,
                g.bAnalogButtons[4] > 0, g.bAnalogButtons[5] > 0, g.bAnalogButtons[6] > 0,
                g.bAnalogButtons[7] > 0, g.sThumbLX, g.sThumbLY, g.sThumbRX, g.sThumbRY);
}

static struct finger *find(uint64_t id)
{
    for (int i = 0; i < XBOX_TOUCH_FINGERS; i++)
        if (s_f[i].used && s_f[i].id == id)
            return &s_f[i];
    return NULL;
}

static int pointer_taken(void)
{
    for (int i = 0; i < XBOX_TOUCH_FINGERS; i++)
        if (s_f[i].used && s_f[i].pointer)
            return 1;
    return 0;
}

/* A face button, Black or White: a finger slides between these (A to B),
 * never onto a stick or the D-pad. */
static int slides(int t)
{
    return t == XBOX_TOUCH_A || t == XBOX_TOUCH_B || t == XBOX_TOUCH_X || t == XBOX_TOUCH_Y
        || t == XBOX_TOUCH_BLACK || t == XBOX_TOUCH_WHITE;
}

void xbox_TouchFingerDown(uint64_t id, float x, float y)
{
    struct finger *f = find(id);
    int st = s_m.state;
    if (st == XBOX_TOUCH_VIS_HIDDEN_KEY && !s_menu_ptr) {
        /* The finger that puts the keyboard away (D6) steps the machine
         * now, so it also plays the control it landed on instead of only
         * bringing the controls back. */
        struct xbox_touch_inputs in = s_in;
        in.finger_down = 1;
        in.key_down = 0;
        st = xbox_TouchStep(&in, s_in_ms);
    }
    if (st != XBOX_TOUCH_VIS_SHOWN && !s_menu_ptr)
        return;
    if (!f)
        for (int i = 0; i < XBOX_TOUCH_FINGERS && !f; i++)
            if (!s_f[i].used)
                f = &s_f[i];
    if (!f)
        return;   /* an eleventh finger, until one lifts */
    resolve();
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->id = id;
    f->x0 = f->x = x;
    f->y0 = f->y = y;
    f->target = -1;
    if (s_menu_ptr) {
        /* The first finger is the menu's pointer; others are ignored. It
         * is whenever the menu is open, the controls hidden by a pad or a
         * key too: the player opened it with Guide+A or F10 and taps a
         * row, as SDL's synthesised taps let them before (D7). */
        if (!pointer_taken()) {
            f->pointer = 1;
            f->wheel_y = y;
            xbox_InputPointerSdlMove(x, y, s_density);
        }
        return;
    }
    f->target = xbox_TouchHit(&s_lay, x, y);
    if (trace_on())
        fprintf(stderr, "[TOUCH] finger %llu down at (%.0f, %.0f): %s\n",
                (unsigned long long)id, x, y,
                f->target >= 0 ? xbox_TouchTargetName(f->target) : "nothing");
    publish();
}

void xbox_TouchFingerMove(uint64_t id, float x, float y)
{
    struct finger *f = find(id);
    if (!f)
        return;
    f->x = x;
    f->y = y;
    if (f->pointer) {
        float dx = x - f->x0, dy = y - f->y0;
        xbox_InputPointerSdlMove(x, y, s_density);
        if (!f->dragged && dx * dx + dy * dy > TAP_PT * TAP_PT)
            f->dragged = 1;
        if (f->dragged) {
            /* A drag down shows what is above, as a wheel turned away from
             * the player does (pointer.h: positive is away). */
            int steps = (int)((y - f->wheel_y) / WHEEL_PT);
            if (steps) {
                xbox_InputPointerWheel(steps);
                f->wheel_y += (float)steps * WHEEL_PT;
            }
        }
        return;
    }
    if (f->target < 0)
        return;
    if (slides(f->target)) {
        int t = xbox_TouchHit(&s_lay, x, y);
        if (t >= 0 && t != f->target && slides(t)) {
            if (trace_on())
                fprintf(stderr, "[TOUCH] finger %llu slides %s -> %s\n",
                        (unsigned long long)id, xbox_TouchTargetName(f->target),
                        xbox_TouchTargetName(t));
            f->target = t;
        }
    }
    publish();
}

void xbox_TouchFingerUp(uint64_t id, float x, float y)
{
    struct finger *f = find(id);
    void (*menu)(void);
    if (!f)
        return;
    f->x = x;
    f->y = y;
    if (f->pointer) {
        /* A tap is a click at the lift: press and release together, which
         * the pointer keeps until the menu's next take (pointer.h). */
        if (!f->dragged) {
            xbox_InputPointerSdlMove(x, y, s_density);
            xbox_InputPointerSdlButton(XBOX_POINTER_LEFT, 1, x, y, s_density);
            xbox_InputPointerSdlButton(XBOX_POINTER_LEFT, 0, x, y, s_density);
        }
        f->used = 0;
        return;
    }
    if (trace_on())
        fprintf(stderr, "[TOUCH] finger %llu up at (%.0f, %.0f): %s\n", (unsigned long long)id,
                x, y, f->target >= 0 ? xbox_TouchTargetName(f->target) : "nothing");
    /* The menu acts on the lift, so the menu, which opens at its next
     * step, never sees this finger as a press of its own (D7). */
    if (f->target == XBOX_TOUCH_MENU) {
        float s;
        menu = __atomic_load_n(&s_menu_fn, __ATOMIC_ACQUIRE);
        if (menu && in_zone(&s_lay.t[XBOX_TOUCH_MENU], x, y, &s))
            menu();
    } else if (f->target == XBOX_TOUCH_TILT_CENTRE) {
        float s;
        void (*tilt)(void) = __atomic_load_n(&s_tilt_fn, __ATOMIC_ACQUIRE);
        if (tilt && in_zone(&s_lay.t[XBOX_TOUCH_TILT_CENTRE], x, y, &s))
            tilt();
    }
    f->used = 0;
    publish();
}

void xbox_TouchReleaseAll(void)
{
    memset(s_f, 0, sizeof s_f);
    publish();
}

/* ── show and hide (D6) ──────────────────────────────────────────────── */

static const char *const k_vis[] = { "off", "wait", "shown", "hidden_pad", "hidden_key", "menu" };

const char *xbox_TouchVisName(int state)
{
    return state >= 0 && state <= XBOX_TOUCH_VIS_MENU ? k_vis[state] : "?";
}

int xbox_touch_vis_step(struct xbox_touch_machine *m, const struct xbox_touch_inputs *in,
                        uint64_t now_ms)
{
    int pads = in->test ? 0 : in->pads;
    int kbd = in->test ? 0 : in->kbd;
    int st = m->state, shown;

    if (!in->enabled) {
        m->state = XBOX_TOUCH_VIS_OFF;
        m->key_seen = 0;
        return m->state;
    }
    /* A keyboard counts once it has sent a key (the banner's rule): one
     * listed on iPadOS may be a folio folded away. */
    if (kbd && in->key_down)
        m->key_seen = 1;
    if (!kbd)
        m->key_seen = 0;
    shown = in->menu_open ? XBOX_TOUCH_VIS_MENU : XBOX_TOUCH_VIS_SHOWN;

    if (st == XBOX_TOUCH_VIS_OFF)
        st = XBOX_TOUCH_VIS_WAIT;
    if (pads > 0) {
        /* Any state, at once. */
        st = XBOX_TOUCH_VIS_HIDDEN_PAD;
    } else {
        switch (st) {
        case XBOX_TOUCH_VIS_WAIT:
            /* A pad on at launch enumerates within the grace. */
            if (in->polled_ms && now_ms - in->polled_ms >= XBOX_TOUCH_GRACE_MS)
                st = m->key_seen ? XBOX_TOUCH_VIS_HIDDEN_KEY : shown;
            break;
        case XBOX_TOUCH_VIS_SHOWN:
        case XBOX_TOUCH_VIS_MENU:
            if (kbd && in->key_down)
                st = XBOX_TOUCH_VIS_HIDDEN_KEY;
            else
                st = shown;
            break;
        case XBOX_TOUCH_VIS_HIDDEN_PAD:
            /* No grace: the player needs control now. */
            st = m->key_seen ? XBOX_TOUCH_VIS_HIDDEN_KEY : shown;
            break;
        case XBOX_TOUCH_VIS_HIDDEN_KEY:
            /* A finger on the screen: the player put the keyboard away. */
            if (in->finger_down || !m->key_seen) {
                m->key_seen = 0;
                st = shown;
            }
            break;
        default:
            st = XBOX_TOUCH_VIS_WAIT;
            break;
        }
    }
    m->state = st;
    return st;
}

int xbox_TouchState(void)
{
    return s_m.state;
}

int xbox_TouchMenuPointer(void)
{
    return s_menu_ptr;
}

void xbox_TouchNoteScreen(void)
{
    __atomic_store_n(&s_screen_seen, 1, __ATOMIC_RELAXED);
}

int xbox_TouchOffered(void)
{
    const struct xbox_touch_config *c = xbox_TouchConfig();
    if (__atomic_load_n(&s_offered, __ATOMIC_RELAXED))
        return 1;
    /* Once shown the rows stay for the session: cycling touch.controls
     * back to auto on a desktop would otherwise take them from under the
     * cursor. */
    if (xbox_TouchModeResolve(XBOX_TOUCH_MODE_AUTO) || recomp_env_on(RENV_TOUCH_TEST)
        || (c && c->mode != XBOX_TOUCH_MODE_AUTO)
        || __atomic_load_n(&s_screen_seen, __ATOMIC_RELAXED)) {
        __atomic_store_n(&s_offered, 1, __ATOMIC_RELAXED);
        return 1;
    }
    return 0;
}

int xbox_TouchHintNext(int hint, int want, int fingers_down)
{
    /* SDL clears its touch-mouse latch only on a lift it sees with the
     * hint on: turned off under a finger (touch.controls set by a tap,
     * which applies before the lift), the latch sticks and SDL's taps
     * never come back once the hint is reset. So it waits for no finger
     * on the screen; putting SDL's default back never waits. */
    if (want && !hint && fingers_down)
        return hint;
    return want;
}

static void log_change(int old, int st, const struct xbox_touch_inputs *in)
{
    switch (st) {
    case XBOX_TOUCH_VIS_SHOWN:
        if (old == XBOX_TOUCH_VIS_MENU)
            fprintf(stderr, "[TOUCH] shown (the menu closed)\n");
        else
            fprintf(stderr, "[TOUCH] shown (no pad, no keyboard in use%s)\n",
                    in->test ? "; touch_test" : "");
        break;
    case XBOX_TOUCH_VIS_HIDDEN_PAD:
        fprintf(stderr, "[TOUCH] hidden: a pad connected\n");
        break;
    case XBOX_TOUCH_VIS_HIDDEN_KEY:
        fprintf(stderr, "[TOUCH] hidden: a keyboard key\n");
        break;
    case XBOX_TOUCH_VIS_MENU:
        fprintf(stderr, "[TOUCH] menu: touches drive the pointer\n");
        break;
    case XBOX_TOUCH_VIS_OFF:
        if (old != XBOX_TOUCH_VIS_WAIT)
            fprintf(stderr, "[TOUCH] off\n");
        break;
    default:
        if (trace_on())
            fprintf(stderr, "[TOUCH] %s\n", xbox_TouchVisName(st));
        break;
    }
}

int xbox_TouchStep(const struct xbox_touch_inputs *in, uint64_t now_ms)
{
    int old = s_m.state, st = xbox_touch_vis_step(&s_m, in, now_ms);
    int ptr = st != XBOX_TOUCH_VIS_OFF && in->menu_open;

    s_in = *in;
    s_in_ms = now_ms;
    /* The menu closed under hidden controls: its pointer finger goes, so
     * its lift clicks nothing in the next menu. */
    if (s_menu_ptr && !ptr)
        xbox_TouchReleaseAll();
    s_menu_ptr = ptr;
    if (st == old)
        return st;
    /* Every hide lets go of every finger and publishes the neutral pad
     * while slot 0 is still live, so the title reads the release before
     * the pad goes away and no press stays held. */
    if (old == XBOX_TOUCH_VIS_SHOWN || old == XBOX_TOUCH_VIS_MENU)
        xbox_TouchReleaseAll();
    __atomic_store_n(&s_live, st == XBOX_TOUCH_VIS_SHOWN, __ATOMIC_RELEASE);
    /* The slot's connection is cached a second when it is away
     * (input_core.c): asked again at the next read either way. */
    if ((old == XBOX_TOUCH_VIS_SHOWN) != (st == XBOX_TOUCH_VIS_SHOWN))
        xbox_InputTouchChanged();
    log_change(old, st, in);
    return st;
}

/* ── the snapshot ────────────────────────────────────────────────────── */

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}

uint64_t xbox_TouchSnapshot(struct xbox_touch_snapshot *s)
{
    const struct xbox_touch_config *c = xbox_TouchConfig();
    uint64_t h = 14695981039346656037ull;

    resolve();
    memset(s, 0, sizeof *s);
    s->shown = s_m.state == XBOX_TOUCH_VIS_SHOWN;
    s->opacity = c ? c->opacity : XBOX_TOUCH_OPACITY_DEF;
    s->density = s_density;
    if (s->shown)
        for (int t = 0; t < XBOX_TOUCH_TARGETS; t++) {
            const struct xbox_touch_item *it = &s_lay.t[t];
            struct xbox_touch_draw_item *d;
            if (!it->shown || it->kind == XBOX_TOUCH_KIND_CLUSTER)
                continue;
            d = &s->it[s->n++];
            d->target = t;
            d->kind = it->kind;
            d->x = it->x;
            d->y = it->y;
            d->r = it->r;
            for (int i = 0; i < XBOX_TOUCH_FINGERS; i++) {
                const struct finger *f = &s_f[i];
                if (!f->used || f->pointer || f->target != t)
                    continue;
                if (it->kind == XBOX_TOUCH_KIND_DPAD) {
                    d->pressed |= xbox_TouchDpad(f->x - it->x, f->y - it->y, it->r);
                } else if (it->kind == XBOX_TOUCH_KIND_STICK) {
                    int16_t sx, sy;
                    xbox_TouchStick(f->x - it->x, f->y - it->y, it->r, &sx, &sy);
                    /* Quantised to 1/64 of the radius: a still finger's
                     * jitter does not redraw. */
                    d->kx = floorf((float)sx / 32767.0f * 64.0f + 0.5f) / 64.0f;
                    d->ky = -floorf((float)sy / 32767.0f * 64.0f + 0.5f) / 64.0f;
                    d->pressed = 1;
                } else {
                    d->pressed = 1;
                }
            }
        }
    h = fnv(h, &s->shown, sizeof s->shown);
    h = fnv(h, &s->opacity, sizeof s->opacity);
    h = fnv(h, &s->density, sizeof s->density);
    h = fnv(h, &s->n, sizeof s->n);
    for (int i = 0; i < s->n; i++)
        h = fnv(h, &s->it[i], sizeof s->it[i]);
    return h;
}

void xbox_TouchReset(void)
{
    memset(s_f, 0, sizeof s_f);
    memset(&s_m, 0, sizeof s_m);
    memset(&s_in, 0, sizeof s_in);
    s_in_ms = 0;
    s_menu_ptr = 0;
    __atomic_store_n(&s_screen_seen, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_offered, 0, __ATOMIC_RELAXED);
    memset(&s_lay, 0, sizeof s_lay);
    memset(s_area, 0, sizeof s_area);
    s_density = 1.0f;
    s_lay_ok = 0;
    s_lay_cfg = NULL;
    __atomic_store_n(&s_live, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_sticks, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_cfg, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_menu_fn, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_tilt_fn, NULL, __ATOMIC_RELEASE);
    xbox_InputSetTouchSource(NULL);
    spin_lock(&s_lock);
    memset(&s_raw, 0, sizeof s_raw);
    s_packet = 0;
    spin_unlock(&s_lock);
}
