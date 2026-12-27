/**
 * xbox_input touch -- the on-screen controls' model (touch.h): the
 * fingers, the show/hide machine and the published pad. The layout is a
 * list (touch_layout.c) and its editor runs here while the state is EDIT
 * (touch_edit.c). No SDL, no overlay, no clock: touch_sdl.c feeds it,
 * input_core.c reads it.
 */
#include "touch.h"
#include "touch_edit.h"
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

/* ── the controls' old names (the old keys', touch.h's targets) ─────── */

static const char *const k_names[XBOX_TOUCH_TARGETS] = {
    "left_stick", "right_stick", "dpad", "face", "black", "white", "left_trigger",
    "right_trigger", "back", "start", "left_thumb", "right_thumb", "menu", "tilt_centre",
    "a", "b", "x", "y",
};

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
    xbox_TouchLayoutDefault(&c->layout);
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
    int target;                 /* an item of s_lay; -1: down outside every zone */
    int pointer;                /* the menu's pointer (D7) */
    int editor;                 /* the layout editor's (touch_edit.h) */
    int dragged;                /* the menu: moved past a tap */
    unsigned seq;               /* the order it went down: the last one drives a stick */
    float x0, y0, x, y;
    float wheel_y;              /* the menu: where the last wheel step was sent */
};

static struct finger s_f[XBOX_TOUCH_FINGERS];
static unsigned s_seq;
static const struct xbox_touch_config *s_cfg;     /* atomic; never freed */
static struct xbox_touch_layout s_lay;
static const struct xbox_touch_config *s_lay_cfg; /* the config s_lay was resolved with */
static float s_area[4], s_density = 1.0f;
static int s_lay_ok;
static struct xbox_touch_machine s_m;
static void (*s_menu_fn)(void);
static void (*s_tilt_fn)(void);
static void (*s_action_fn)(const char *name, int down);
/* The action buttons held (D7): a bit per control, the first of each name,
 * in s_act_cfg's layout. A config never freed keeps the names readable for
 * the releases after it changed. */
static uint32_t s_act_held;
static const struct xbox_touch_config *s_act_cfg;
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

void xbox_TouchSetActionFn(void (*fn)(const char *name, int down))
{
    __atomic_store_n(&s_action_fn, fn, __ATOMIC_RELEASE);
}

int xbox_TouchMenuRequest(void)
{
    void (*menu)(void) = __atomic_load_n(&s_menu_fn, __ATOMIC_ACQUIRE);
    if (!menu)
        return 0;
    menu();
    return 1;
}

static void publish(void);

static void resolve(void)
{
    const struct xbox_touch_config *c = xbox_TouchConfig(), *was = s_lay_cfg;
    if (s_lay_ok && s_lay_cfg == c)
        return;
    xbox_TouchLayoutResolve(c, s_area[0], s_area[1], s_area[2], s_area[3], &s_lay);
    s_lay_cfg = c;
    s_lay_ok = 1;
    /* A finger holds an item by its index, which another list gives to
     * another control: it lets go rather than press something else. Only
     * when the list itself changed (tilt or opacity leave it as it was). */
    if (was && c && !xbox_TouchLayoutEqual(&was->layout, &c->layout)) {
        int held = 0;
        for (int i = 0; i < XBOX_TOUCH_FINGERS; i++)
            if (s_f[i].used && !s_f[i].pointer && !s_f[i].editor) {
                s_f[i].used = 0;
                held = 1;
            }
        if (held)
            publish();
    }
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
         * would jump to the new centre's offset. Let go instead; an edit
         * gesture ends too, its working copy kept (touch_edit.c). */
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

static int playing(const struct finger *f)
{
    return f->used && !f->pointer && !f->editor && f->target >= 0 && f->target < s_lay.n;
}

/* The finger that drives a stick input: of the fingers on its copies, the
 * one that went down last (the tilt arbiter's last-input-wins rule), so
 * two copies never sum past the gate. -1 for none. */
static int stick_driver(int input)
{
    int best = -1;
    for (int i = 0; i < XBOX_TOUCH_FINGERS; i++)
        if (playing(&s_f[i]) && s_lay.it[s_f[i].target].input == input
            && (best < 0 || s_f[i].seq - s_f[best].seq < 0x80000000u))
            best = i;
    return best;
}

void xbox_TouchGamepad(XBOX_GAMEPAD *g)
{
    int ls = stick_driver(XBOX_TOUCH_IN_LEFT_STICK), rs = stick_driver(XBOX_TOUCH_IN_RIGHT_STICK);
    memset(g, 0, sizeof *g);
    for (int i = 0; i < XBOX_TOUCH_FINGERS; i++) {
        const struct finger *f = &s_f[i];
        const struct xbox_touch_item *it;
        if (!playing(f))
            continue;
        it = &s_lay.it[f->target];
        /* Copies of a button OR together, and so do the D-pad's arms. */
        switch (it->input) {
        case XBOX_TOUCH_IN_LEFT_STICK:
            if (i == ls)
                xbox_TouchStick(f->x - it->x, f->y - it->y, it->r, &g->sThumbLX, &g->sThumbLY);
            break;
        case XBOX_TOUCH_IN_RIGHT_STICK:
            if (i == rs)
                xbox_TouchStick(f->x - it->x, f->y - it->y, it->r, &g->sThumbRX, &g->sThumbRY);
            break;
        case XBOX_TOUCH_IN_DPAD:
            g->wButtons |= xbox_TouchDpad(f->x - it->x, f->y - it->y, it->r);
            break;
        case XBOX_TOUCH_IN_A: g->bAnalogButtons[XBOX_BUTTON_A] = 255; break;
        case XBOX_TOUCH_IN_B: g->bAnalogButtons[XBOX_BUTTON_B] = 255; break;
        case XBOX_TOUCH_IN_X: g->bAnalogButtons[XBOX_BUTTON_X] = 255; break;
        case XBOX_TOUCH_IN_Y: g->bAnalogButtons[XBOX_BUTTON_Y] = 255; break;
        case XBOX_TOUCH_IN_BLACK: g->bAnalogButtons[XBOX_BUTTON_BLACK] = 255; break;
        case XBOX_TOUCH_IN_WHITE: g->bAnalogButtons[XBOX_BUTTON_WHITE] = 255; break;
        /* A press is full travel: a finger has no pressure to give. */
        case XBOX_TOUCH_IN_LEFT_TRIGGER: g->bAnalogButtons[XBOX_BUTTON_LTRIGGER] = 255; break;
        case XBOX_TOUCH_IN_RIGHT_TRIGGER: g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] = 255; break;
        case XBOX_TOUCH_IN_BACK: g->wButtons |= XBOX_GAMEPAD_BACK; break;
        case XBOX_TOUCH_IN_START: g->wButtons |= XBOX_GAMEPAD_START; break;
        case XBOX_TOUCH_IN_LEFT_THUMB: g->wButtons |= XBOX_GAMEPAD_LEFT_THUMB; break;
        case XBOX_TOUCH_IN_RIGHT_THUMB: g->wButtons |= XBOX_GAMEPAD_RIGHT_THUMB; break;
        /* The menu and tilt_centre buttons: their callbacks; an action:
         * the bridge (publish). None plays into the pad. */
        default: break;
        }
    }
}

/* The first control of c's layout naming the same action as control k:
 * two copies of one action press it once. */
static int action_rep(const struct xbox_touch_config *c, int k)
{
    const struct xbox_touch_layout_def *d = &c->layout;
    for (int i = 0; i < k; i++)
        if (d->c[i].input == XBOX_TOUCH_IN_ACTION && !strcmp(d->c[i].action, d->c[k].action))
            return i;
    return k;
}

/* The action buttons' edges into the bridge (D7): a press when the first
 * finger lands on one, the release when the last one leaves. */
static void actions_step(void)
{
    void (*fn)(const char *, int) = __atomic_load_n(&s_action_fn, __ATOMIC_ACQUIRE);
    const struct xbox_touch_config *c = s_lay_cfg;
    uint32_t held = 0, gone, came;
    for (int i = 0; c && i < XBOX_TOUCH_FINGERS; i++) {
        const struct xbox_touch_item *it;
        if (!playing(&s_f[i]))
            continue;
        it = &s_lay.it[s_f[i].target];
        if (it->input == XBOX_TOUCH_IN_ACTION && it->ctl >= 0 && it->ctl < c->layout.n)
            held |= 1u << action_rep(c, it->ctl);
    }
    if (s_act_cfg != c) {
        /* Another list: every press of the last one ends by its name. */
        for (int k = 0; s_act_cfg && k < XBOX_TOUCH_CTL_MAX; k++)
            if (s_act_held & (1u << k) && fn)
                fn(s_act_cfg->layout.c[k].action, 0);
        s_act_held = 0;
        s_act_cfg = c;
    }
    gone = s_act_held & ~held;
    came = held & ~s_act_held;
    s_act_held = held;
    for (int k = 0; c && (gone | came) && k < XBOX_TOUCH_CTL_MAX; k++) {
        const char *name = c->layout.c[k].action;
        if (!((gone | came) & (1u << k)))
            continue;
        if (trace_on())
            fprintf(stderr, "[TOUCH] action %s %s\n", name, came & (1u << k) ? "down" : "up");
        if (fn)
            fn(name, (came >> k) & 1u);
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
        if (!playing(f))
            continue;
        /* Any copy held: tilt steering yields to a finger on it. */
        if (s_lay.it[f->target].input == XBOX_TOUCH_IN_LEFT_STICK)
            sticks |= XBOX_TOUCH_SRC_LEFT;
        else if (s_lay.it[f->target].input == XBOX_TOUCH_IN_RIGHT_STICK)
            sticks |= XBOX_TOUCH_SRC_RIGHT;
    }
    __atomic_store_n(&s_sticks, sticks, __ATOMIC_RELEASE);
    actions_step();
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
static int slides(int item)
{
    int in = s_lay.it[item].input;
    return in == XBOX_TOUCH_IN_A || in == XBOX_TOUCH_IN_B || in == XBOX_TOUCH_IN_X
        || in == XBOX_TOUCH_IN_Y || in == XBOX_TOUCH_IN_BLACK || in == XBOX_TOUCH_IN_WHITE;
}

/* From item a to item b: both slide, and not between two clusters (a
 * duplicate cluster keeps its finger in its own diamond). */
static int slides_to(int a, int b)
{
    const struct xbox_touch_item *p = &s_lay.it[a], *q = &s_lay.it[b];
    if (!slides(a) || !slides(b))
        return 0;
    return !(p->in_cluster && q->in_cluster && p->ctl != q->ctl);
}

/* The editor has the fingers: EDIT, with the menu shut. */
static int editing(void)
{
    return s_m.state == XBOX_TOUCH_VIS_EDIT && !s_menu_ptr;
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
    if (st != XBOX_TOUCH_VIS_SHOWN && !s_menu_ptr && !editing())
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
    f->seq = ++s_seq;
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
    if (editing()) {
        f->editor = 1;
        xbox_touch_edit_down(xbox_TouchEditor(), id, x, y);
        return;
    }
    f->target = xbox_TouchHit(&s_lay, x, y);
    if (trace_on())
        fprintf(stderr, "[TOUCH] finger %llu down at (%.0f, %.0f): %s\n",
                (unsigned long long)id, x, y,
                f->target >= 0 ? xbox_TouchInputName(s_lay.it[f->target].input) : "nothing");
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
    if (f->editor) {
        xbox_touch_edit_move(xbox_TouchEditor(), id, x, y);
        return;
    }
    if (f->target < 0)
        return;
    if (slides(f->target)) {
        int t = xbox_TouchHit(&s_lay, x, y);
        if (t >= 0 && t != f->target && slides_to(f->target, t)) {
            if (trace_on())
                fprintf(stderr, "[TOUCH] finger %llu slides %s -> %s\n",
                        (unsigned long long)id, xbox_TouchInputName(s_lay.it[f->target].input),
                        xbox_TouchInputName(s_lay.it[t].input));
            f->target = t;
        }
    }
    publish();
}

void xbox_TouchFingerUp(uint64_t id, float x, float y)
{
    struct finger *f = find(id);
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
    if (f->editor) {
        f->used = 0;
        xbox_touch_edit_up(xbox_TouchEditor(), id, x, y);
        return;
    }
    if (trace_on())
        fprintf(stderr, "[TOUCH] finger %llu up at (%.0f, %.0f): %s\n", (unsigned long long)id,
                x, y, playing(f) ? xbox_TouchInputName(s_lay.it[f->target].input) : "nothing");
    /* The menu acts on the lift, so the menu, which opens at its next
     * step, never sees this finger as a press of its own (D7). */
    if (playing(f)) {
        const struct xbox_touch_item *it = &s_lay.it[f->target];
        float s;
        if (it->input == XBOX_TOUCH_IN_MENU) {
            void (*menu)(void) = __atomic_load_n(&s_menu_fn, __ATOMIC_ACQUIRE);
            if (menu && xbox_TouchInZone(it, x, y, &s))
                menu();
        } else if (it->input == XBOX_TOUCH_IN_TILT_CENTRE) {
            void (*tilt)(void) = __atomic_load_n(&s_tilt_fn, __ATOMIC_ACQUIRE);
            if (tilt && xbox_TouchInZone(it, x, y, &s))
                tilt();
        }
    }
    f->used = 0;
    publish();
}

int xbox_TouchWheel(float x, float y, int steps)
{
    if (!editing())
        return 0;
    xbox_touch_edit_wheel(xbox_TouchEditor(), x, y, steps);
    return 1;
}

void xbox_TouchReleaseAll(void)
{
    memset(s_f, 0, sizeof s_f);
    xbox_touch_edit_cancel_gesture(xbox_TouchEditor());
    publish();
}

/* ── show and hide (D6) ──────────────────────────────────────────────── */

static const char *const k_vis[] = { "off", "wait", "shown", "hidden_pad", "hidden_key", "menu",
                                     "edit" };

const char *xbox_TouchVisName(int state)
{
    return state >= 0 && state <= XBOX_TOUCH_VIS_EDIT ? k_vis[state] : "?";
}

int xbox_touch_vis_step(struct xbox_touch_machine *m, const struct xbox_touch_inputs *in,
                        uint64_t now_ms)
{
    int pads = in->test ? 0 : in->pads;
    int kbd = in->test ? 0 : in->kbd;
    int st = m->state, shown;

    /* The state is stored atomically: the menu thread reads it through
     * xbox_TouchState (the editor's "Turn Touch controls on" check). */
    if (!in->enabled) {
        __atomic_store_n(&m->state, XBOX_TOUCH_VIS_OFF, __ATOMIC_RELAXED);
        m->key_seen = 0;
        return XBOX_TOUCH_VIS_OFF;
    }
    /* The editor holds the screen: a pad or a key is its command (the
     * menu turns them into nudges and Done), never a reason to hide what
     * is being edited. */
    if (in->edit) {
        __atomic_store_n(&m->state, XBOX_TOUCH_VIS_EDIT, __ATOMIC_RELAXED);
        return XBOX_TOUCH_VIS_EDIT;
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
        case XBOX_TOUCH_VIS_EDIT:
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
    __atomic_store_n(&m->state, st, __ATOMIC_RELAXED);
    return st;
}

int xbox_TouchState(void)
{
    return __atomic_load_n(&s_m.state, __ATOMIC_RELAXED);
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
        else if (old == XBOX_TOUCH_VIS_EDIT)
            fprintf(stderr, "[TOUCH] shown (the editor closed)\n");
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
    case XBOX_TOUCH_VIS_EDIT:
        fprintf(stderr, "[TOUCH] editing the layout\n");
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

static void edit_sync(void)
{
    const struct xbox_touch_config *c = xbox_TouchConfig();
    struct xbox_touch_area a;
    a.sx = s_area[0];
    a.sy = s_area[1];
    a.sw = s_area[2];
    a.sh = s_area[3];
    a.scale = c ? c->scale : XBOX_TOUCH_SCALE_DEF;
    xbox_TouchEditSync(&a, c && c->tilt);
}

int xbox_TouchStep(const struct xbox_touch_inputs *in_, uint64_t now_ms)
{
    struct xbox_touch_inputs in = *in_;
    int old = s_m.state, st, ptr;

    edit_sync();
    in.edit = xbox_TouchEditor()->state != XBOX_TOUCH_EDIT_IDLE;
    st = xbox_touch_vis_step(&s_m, &in, now_ms);
    if (in.edit && st == XBOX_TOUCH_VIS_OFF) {
        /* The controls went off under the editor (the layer gone, the key
         * turned off elsewhere): nothing to edit on. The menu takes the
         * close and ends it. */
        struct xbox_touch_editor *e = xbox_TouchEditor();
        if (e->state != XBOX_TOUCH_EDIT_AWAY && e->result == XBOX_TOUCH_ER_NONE) {
            struct xbox_touch_edit_cmdv c;
            memset(&c, 0, sizeof c);
            e->work = e->base;
            c.cmd = XBOX_TOUCH_EC_CANCEL;
            xbox_touch_edit_command(e, &c, NULL, NULL);
            edit_sync();
        }
    }
    ptr = st != XBOX_TOUCH_VIS_OFF && in.menu_open;
    s_in = in;
    s_in_ms = now_ms;
    /* The menu closed under hidden controls: its pointer finger goes, so
     * its lift clicks nothing in the next menu (or in the editor). */
    if (s_menu_ptr && !ptr)
        xbox_TouchReleaseAll();
    s_menu_ptr = ptr;
    if (st == old)
        return st;
    /* Every hide lets go of every finger and publishes the neutral pad
     * while slot 0 is still live, so the title reads the release before
     * the pad goes away and no press stays held. The editor's fingers end
     * with it too. */
    if (old == XBOX_TOUCH_VIS_SHOWN || old == XBOX_TOUCH_VIS_MENU || old == XBOX_TOUCH_VIS_EDIT
        || st == XBOX_TOUCH_VIS_EDIT)
        xbox_TouchReleaseAll();
    __atomic_store_n(&s_live, st == XBOX_TOUCH_VIS_SHOWN, __ATOMIC_RELEASE);
    /* The slot's connection is cached a second when it is away
     * (input_core.c): asked again at the next read either way. */
    if ((old == XBOX_TOUCH_VIS_SHOWN) != (st == XBOX_TOUCH_VIS_SHOWN))
        xbox_InputTouchChanged();
    log_change(old, st, &in);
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
    if (s_m.state == XBOX_TOUCH_VIS_EDIT && !s_menu_ptr) {
        /* The working copy, its marks and the chrome; nothing while the
         * menu covers it (AWAY). */
        xbox_touch_edit_draw(xbox_TouchEditor(), s);
        s->shown = s->edit;
    } else if (s->shown) {
        for (int t = 0; t < s_lay.n && s->n < XBOX_TOUCH_ITEMS_MAX; t++) {
            const struct xbox_touch_item *it = &s_lay.it[t];
            struct xbox_touch_draw_item *d;
            if (!it->shown || it->kind == XBOX_TOUCH_KIND_CLUSTER)
                continue;
            d = &s->it[s->n++];
            d->input = it->input;
            d->kind = it->kind;
            d->x = it->x;
            d->y = it->y;
            d->r = it->r;
            if (it->input == XBOX_TOUCH_IN_ACTION && c && it->ctl < c->layout.n)
                memcpy(d->label, c->layout.c[it->ctl].label, sizeof d->label);
            for (int i = 0; i < XBOX_TOUCH_FINGERS; i++) {
                const struct finger *f = &s_f[i];
                if (!playing(f) || f->target != t)
                    continue;
                if (it->kind == XBOX_TOUCH_KIND_DPAD) {
                    d->pressed |= xbox_TouchDpad(f->x - it->x, f->y - it->y, it->r);
                } else if (it->kind == XBOX_TOUCH_KIND_STICK) {
                    int16_t sx, sy;
                    /* The copy that drives the stick shows the knob. */
                    if (stick_driver(it->input) != i)
                        continue;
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
    }
    h = fnv(h, &s->shown, sizeof s->shown);
    h = fnv(h, &s->opacity, sizeof s->opacity);
    h = fnv(h, &s->density, sizeof s->density);
    h = fnv(h, &s->n, sizeof s->n);
    for (int i = 0; i < s->n; i++)
        h = fnv(h, &s->it[i], sizeof s->it[i]);
    h = fnv(h, &s->edit, sizeof s->edit);
    h = fnv(h, &s->nc, sizeof s->nc);
    for (int i = 0; i < s->nc; i++)
        h = fnv(h, &s->c[i], sizeof s->c[i]);
    return h;
}

void xbox_TouchReset(void)
{
    memset(s_f, 0, sizeof s_f);
    s_seq = 0;
    memset(&s_m, 0, sizeof s_m);
    memset(&s_in, 0, sizeof s_in);
    s_in_ms = 0;
    s_menu_ptr = 0;
    s_act_held = 0;
    s_act_cfg = NULL;
    __atomic_store_n(&s_screen_seen, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_offered, 0, __ATOMIC_RELAXED);
    memset(&s_lay, 0, sizeof s_lay);
    memset(s_area, 0, sizeof s_area);
    s_density = 1.0f;
    s_lay_ok = 0;
    s_lay_cfg = NULL;
    xbox_TouchEditReset();
    __atomic_store_n(&s_live, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_sticks, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_cfg, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_menu_fn, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_tilt_fn, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_action_fn, NULL, __ATOMIC_RELEASE);
    xbox_InputSetTouchSource(NULL);
    spin_lock(&s_lock);
    memset(&s_raw, 0, sizeof s_raw);
    s_packet = 0;
    spin_unlock(&s_lock);
}
