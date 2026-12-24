/**
 * xbox_input joy -- wheels and other joysticks as a Duke pad source; the
 * pure half (joy.h; openspec change input-wheel).
 */
#include "joy.h"
#include "input_map.h"
#include "recomp_env.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The config in force; atomic, never freed once published. */
static const struct xbox_joy_config *g_cfg;
/* The menu's device page is shown; atomic. */
static int g_listen;
/* Moves on each config set and listen change; atomic. */
static unsigned g_gen;
/* Each port's last joystick part and its change count: the poll thread
 * of that port only. */
static XBOX_GAMEPAD g_last[XBOX_MAX_CONTROLLERS];
static DWORD g_changes[XBOX_MAX_CONTROLLERS];

static int trace_on(void)
{
    return recomp_env(RENV_JOY_TRACE) != NULL;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

static int same_nocase(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (lower((unsigned char)*a) != lower((unsigned char)*b))
            return 0;
    return *a == *b;
}

/* ── names ───────────────────────────────────────────────────────────── */

static const char *const k_types[XBOX_JOY_TYPE_COUNT] = {
    "other", "wheel", "flight stick", "throttle", "arcade stick", "gamepad",
};

const char *xbox_JoyTypeName(int type)
{
    return type >= 0 && type < XBOX_JOY_TYPE_COUNT ? k_types[type] : k_types[0];
}

static const char *const k_dirs[4] = { "up", "down", "left", "right" };

const char *xbox_JoySourceName(int src, char *buf, size_t n)
{
    if (src < 0 || src >= XBOX_JOY_SRC_COUNT || !n)
        return NULL;
    if (src < XBOX_JOY_AXES)
        snprintf(buf, n, "axis%d", src);
    else if (src < XBOX_JOY_AXES + XBOX_JOY_BUTTONS)
        snprintf(buf, n, "button%d", src - XBOX_JOY_AXES);
    else {
        int h = src - XBOX_JOY_AXES - XBOX_JOY_BUTTONS;
        snprintf(buf, n, "hat%d_%s", h / 4, k_dirs[h % 4]);
    }
    return buf;
}

/* A decimal index after prefix, all of it, under max; -1 otherwise. */
static int index_after(const char *s, const char *prefix, int max, const char **end)
{
    size_t k = strlen(prefix);
    long v = 0;
    const char *p;

    if (strncmp(s, prefix, k) != 0)
        return -1;
    p = s + k;
    if (*p < '0' || *p > '9')
        return -1;
    while (*p >= '0' && *p <= '9' && v < 1000)
        v = v * 10 + (*p++ - '0');
    if (v >= max)
        return -1;
    *end = p;
    return (int)v;
}

int xbox_JoySourceFromName(const char *name)
{
    const char *end;
    int i;

    if (!name)
        return -1;
    if ((i = index_after(name, "axis", XBOX_JOY_AXES, &end)) >= 0 && !*end)
        return XBOX_JOY_SRC_AXIS(i);
    if ((i = index_after(name, "button", XBOX_JOY_BUTTONS, &end)) >= 0 && !*end)
        return XBOX_JOY_SRC_BUTTON(i);
    if ((i = index_after(name, "hat", XBOX_JOY_HATS, &end)) >= 0 && *end == '_')
        for (int d = 0; d < 4; d++)
            if (!strcmp(end + 1, k_dirs[d]))
                return XBOX_JOY_SRC_HAT(i, d);
    return -1;
}

const char *xbox_JoySourceLabel(int src, char *buf, size_t n)
{
    if (src < 0 || src >= XBOX_JOY_SRC_COUNT || !n)
        return NULL;
    if (src < XBOX_JOY_AXES)
        snprintf(buf, n, "Axis %d", src);
    else if (src < XBOX_JOY_AXES + XBOX_JOY_BUTTONS)
        snprintf(buf, n, "Button %d", src - XBOX_JOY_AXES);
    else {
        int h = src - XBOX_JOY_AXES - XBOX_JOY_BUTTONS;
        if (h / 4)
            snprintf(buf, n, "Hat %d %s", h / 4, k_dirs[h % 4]);
        else
            snprintf(buf, n, "Hat %s", k_dirs[h % 4]);
    }
    return buf;
}

static const char *const k_sticks[] = {
    "left_x", "left_y", "right_x", "right_y",
    "left_x+", "left_x-", "left_y+", "left_y-",
    "right_x+", "right_x-", "right_y+", "right_y-",
};

const char *xbox_JoyTargetName(int t)
{
    if (t == XBOX_JOY_T_NONE)
        return "none";
    if (t >= XBOX_JOY_T_CONTROL && t < XBOX_JOY_T_CONTROL + INPUT_PAD_CONTROL_COUNT)
        return xbox_InputMap_ControlName(t - XBOX_JOY_T_CONTROL);
    if (t >= XBOX_JOY_T_LEFT_X && t < XBOX_JOY_T_COUNT)
        return k_sticks[t - XBOX_JOY_T_LEFT_X];
    return NULL;
}

int xbox_JoyTargetFromName(const char *name)
{
    int c;

    if (!name)
        return -1;
    if (same_nocase(name, "none"))
        return XBOX_JOY_T_NONE;
    for (int i = 0; i < XBOX_JOY_T_COUNT - XBOX_JOY_T_LEFT_X; i++)
        if (same_nocase(name, k_sticks[i]))
            return XBOX_JOY_T_LEFT_X + i;
    c = xbox_InputMap_ControlFromName(name);
    if (c >= 0 && c < INPUT_PAD_CONTROL_COUNT)
        return XBOX_JOY_T_CONTROL + c;
    return -1;
}

int xbox_JoyTargetAxisOf(int t)
{
    if (xbox_JoyTargetIsStick(t))
        return t;
    if (xbox_JoyTargetIsHalf(t))
        return XBOX_JOY_T_LEFT_X + (t - XBOX_JOY_T_LEFT_X_POS) / 2;
    return 0;
}

int xbox_JoyTargetIsAnalog(int t)
{
    return t >= XBOX_JOY_T_CONTROL + INPUT_A && t <= XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER;
}

static const char *const k_modes[XBOX_JOY_MODE_COUNT] = { "full", "pedal", "upper", "lower" };

const char *xbox_JoyModeName(int mode)
{
    return mode >= 0 && mode < XBOX_JOY_MODE_COUNT ? k_modes[mode] : NULL;
}

int xbox_JoyModeFromName(const char *name)
{
    for (int m = 0; name && m < XBOX_JOY_MODE_COUNT; m++)
        if (same_nocase(name, k_modes[m]))
            return m;
    return -1;
}

/* ── the binding and the maths ───────────────────────────────────────── */

float xbox_JoyDeadDefault(int mode)
{
    /* A wheel has no slop to hide; a pedal's pot wears at its rest end. */
    return mode == XBOX_JOY_MODE_FULL ? 0.0f : XBOX_JOY_DEAD_PEDAL;
}

void xbox_JoyBindDefaults(struct xbox_joy_bind *b, int mode)
{
    memset(b, 0, sizeof *b);
    b->mode = (uint8_t)(mode >= 0 && mode < XBOX_JOY_MODE_COUNT ? mode : XBOX_JOY_MODE_FULL);
    b->range = 1.0f;
    b->dead_zone = xbox_JoyDeadDefault(b->mode);
}

static float clampf(double v, double lo, double hi, double def, int *clamped)
{
    *clamped = 0;
    if (!(v == v)) {                    /* NaN */
        *clamped = 1;
        return (float)def;
    }
    if (v < lo) { *clamped = 1; return (float)lo; }
    if (v > hi) { *clamped = 1; return (float)hi; }
    return (float)v;
}

float xbox_JoyClampDead(double v, int *clamped)
{
    return clampf(v, 0.0, XBOX_JOY_DEAD_MAX, 0.0, clamped);
}

float xbox_JoyClampRange(double v, float dead, int *clamped)
{
    return clampf(v, (double)dead + XBOX_JOY_RANGE_GAP, 1.0, 1.0, clamped);
}

float xbox_JoyClampMin(double v, int *clamped)
{
    return clampf(v, 0.0, XBOX_JOY_MIN_MAX, 0.0, clamped);
}

float xbox_JoyAxisOut(int16_t v, const struct xbox_joy_bind *b, float *in)
{
    /* -32768 reads as -1, not one step past it. */
    float x = v <= -32767 ? -1.0f : (float)v / 32767.0f;
    float t, sign = 1.0f, u;
    float d = b->dead_zone, r = b->range, m = b->min;

    /* A wheel whose straight ahead reads off zero (wheel-page-ffb D3):
     * each side's travel to its own end, so either lock still reads 1. At
     * centre 0 the line above stands, bit for bit. */
    if (b->centre && b->mode == XBOX_JOY_MODE_FULL) {
        int c = b->centre;
        x = v >= c ? (c < 32767 ? (float)(v - c) / (float)(32767 - c) : 0.0f)
                   : (float)(v - c) / (float)(32768 + c);
        if (x < -1.0f)
            x = -1.0f;
    }

    if (b->invert)
        x = -x;
    switch (b->mode) {
    case XBOX_JOY_MODE_PEDAL: t = (x + 1.0f) * 0.5f;     break;
    case XBOX_JOY_MODE_UPPER: t = x > 0.0f ? x : 0.0f;   break;
    case XBOX_JOY_MODE_LOWER: t = x < 0.0f ? -x : 0.0f;  break;
    default:
        sign = x < 0.0f ? -1.0f : 1.0f;
        t = fabsf(x);
        break;
    }
    if (in)
        *in = sign * t;
    /* With a minimum the first step past d jumps to m, so a centre that
     * jitters by a few LSB (or rests at -1 through SDL's rescale of an
     * unsigned axis) would flick the stick to +-m with hands off. */
    if (m > 0.0f && d < XBOX_JOY_MIN_DEAD)
        d = XBOX_JOY_MIN_DEAD;
    if (t <= d)
        return 0.0f;
    /* r - d is at least the gap once clamped; a hand-built bind may not
     * be, and then any travel past d is full. */
    u = r - d > 1e-6f ? (t - d) / (r - d) : 1.0f;
    if (u > 1.0f)
        u = 1.0f;
    return sign * (m + (1.0f - m) * u);
}

static int16_t to_axis(float f)
{
    long v = lroundf(f * 32767.0f);
    return (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
}

static SHORT *stick_of(XBOX_GAMEPAD *g, int axis)
{
    switch (axis) {
    case XBOX_JOY_T_LEFT_X:  return &g->sThumbLX;
    case XBOX_JOY_T_LEFT_Y:  return &g->sThumbLY;
    case XBOX_JOY_T_RIGHT_X: return &g->sThumbRX;
    default:                 return &g->sThumbRY;
    }
}

static int mag(int v) { return v < 0 ? -v : v; }

void xbox_JoyWrite(XBOX_GAMEPAD *g, int target, float out, int threshold_pct)
{
    float a = fabsf(out);

    if (target >= XBOX_JOY_T_CONTROL && target < XBOX_JOY_T_CONTROL + INPUT_PAD_CONTROL_COUNT) {
        int ctl = target - XBOX_JOY_T_CONTROL;
        if (ctl >= INPUT_A) {
            long v = lroundf(a * 255.0f);
            uint8_t b = (uint8_t)(v > 255 ? 255 : v);
            if (b > g->bAnalogButtons[ctl - INPUT_A])
                g->bAnalogButtons[ctl - INPUT_A] = b;
        } else if (a * 100.0f >= (float)threshold_pct) {
            g->wButtons |= (WORD)(1u << ctl);
        }
        return;
    }
    if (xbox_JoyTargetIsStick(target) || xbox_JoyTargetIsHalf(target)) {
        SHORT *s = stick_of(g, xbox_JoyTargetAxisOf(target));
        float val = out;
        int16_t v;
        if (xbox_JoyTargetIsHalf(target))
            val = ((target - XBOX_JOY_T_LEFT_X_POS) & 1) ? -a : a;
        v = to_axis(val);
        if (mag(v) > mag(*s))
            *s = v;
    }
}

void xbox_JoyMerge(XBOX_GAMEPAD *dst, const XBOX_GAMEPAD *src)
{
    dst->wButtons |= src->wButtons;
    for (int i = 0; i < 8; i++)
        if (src->bAnalogButtons[i] > dst->bAnalogButtons[i])
            dst->bAnalogButtons[i] = src->bAnalogButtons[i];
    if (mag(src->sThumbLX) > mag(dst->sThumbLX)) dst->sThumbLX = src->sThumbLX;
    if (mag(src->sThumbLY) > mag(dst->sThumbLY)) dst->sThumbLY = src->sThumbLY;
    if (mag(src->sThumbRX) > mag(dst->sThumbRX)) dst->sThumbRX = src->sThumbRX;
    if (mag(src->sThumbRY) > mag(dst->sThumbRY)) dst->sThumbRY = src->sThumbRY;
}

/* ── the config ──────────────────────────────────────────────────────── */

void xbox_JoyConfigDefaults(struct xbox_joy_config *c)
{
    memset(c, 0, sizeof *c);
    c->enabled = 1;
    c->threshold = 50;
    c->ffb = 1;
}

const struct xbox_joy_dev_cfg *xbox_JoyConfigFindConst(const struct xbox_joy_config *c,
                                                       const char *key)
{
    for (int i = 0; c && key && i < c->ndev; i++)
        if (!strcmp(c->dev[i].key, key))
            return &c->dev[i];
    return NULL;
}

struct xbox_joy_dev_cfg *xbox_JoyConfigFind(struct xbox_joy_config *c, const char *key)
{
    return (struct xbox_joy_dev_cfg *)xbox_JoyConfigFindConst(c, key);
}

struct xbox_joy_dev_cfg *xbox_JoyConfigAdd(struct xbox_joy_config *c, const char *key)
{
    struct xbox_joy_dev_cfg *d = xbox_JoyConfigFind(c, key);

    if (d || !key || c->ndev >= XBOX_JOY_CFG_MAX)
        return d;
    d = &c->dev[c->ndev++];
    memset(d, 0, sizeof *d);
    snprintf(d->key, sizeof d->key, "%s", key);
    d->player = 1;
    d->steer_mode = XBOX_JOY_STEER_AUTO;
    xbox_FfbCfgDefaults(&d->ffb);
    for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++)
        xbox_JoyBindDefaults(&d->src[s], XBOX_JOY_MODE_FULL);
    return d;
}

int xbox_JoyDevBound(const struct xbox_joy_dev_cfg *d)
{
    int n = 0;
    for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++)
        n += d->src[s].target != XBOX_JOY_T_NONE;
    return n;
}

void xbox_JoyMapDevice(const struct xbox_joy_dev_cfg *d, const struct xbox_joy_raw *raw,
                       int threshold_pct, XBOX_GAMEPAD *out)
{
    static const uint8_t k_bit[4] = { XBOX_JOY_HAT_UP, XBOX_JOY_HAT_DOWN, XBOX_JOY_HAT_LEFT,
                                      XBOX_JOY_HAT_RIGHT };

    memset(out, 0, sizeof *out);
    for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++) {
        const struct xbox_joy_bind *b = &d->src[s];
        float v;

        if (b->target == XBOX_JOY_T_NONE)
            continue;
        if (s < XBOX_JOY_AXES) {
            if (s >= raw->naxes)
                continue;
            v = xbox_JoyAxisOut(raw->axis[s], b, NULL);
        } else if (s < XBOX_JOY_AXES + XBOX_JOY_BUTTONS) {
            int i = s - XBOX_JOY_AXES;
            if (i >= raw->nbuttons)
                continue;
            v = (float)((raw->buttons >> i) & 1u);
        } else {
            int h = (s - XBOX_JOY_AXES - XBOX_JOY_BUTTONS) / 4;
            int dir = (s - XBOX_JOY_AXES - XBOX_JOY_BUTTONS) % 4;
            if (h >= raw->nhats)
                continue;
            v = (raw->hat[h] & k_bit[dir]) ? 1.0f : 0.0f;
        }
        if (v != 0.0f)
            xbox_JoyWrite(out, b->target, v, threshold_pct);
    }
}

static void wheel_drop(uint32_t p);

static int config_live(const struct xbox_joy_config *c)
{
    if (!c || !c->enabled)
        return 0;
    for (int i = 0; i < c->ndev; i++)
        if (xbox_JoyDevBound(&c->dev[i]))
            return 1;
    return 0;
}

/* The virtual wheel's preset table (D11.1): merged into every published
 * config whose files do not name its key, so the menu's Save never writes
 * it, and a table the player saved for it wins. */
static struct xbox_joy_dev_cfg g_virtual;
static int g_have_virtual;
static struct xbox_joy_config g_last_set;
static int g_have_last;

void xbox_JoySetVirtual(const struct xbox_joy_dev_cfg *d)
{
    struct xbox_joy_config c;

    g_have_virtual = d != NULL;
    if (d)
        g_virtual = *d;
    if (g_have_last) {
        c = g_last_set;
    } else {
        xbox_JoyConfigDefaults(&c);
    }
    xbox_JoySetConfig(&c);
}

void xbox_JoySetConfig(const struct xbox_joy_config *c)
{
    struct xbox_joy_config *n = NULL;

    if (c) {
        if (c != &g_last_set)
            g_last_set = *c;
        g_have_last = 1;
    }
    if (c && (n = malloc(sizeof *n))) {
        *n = *c;
        if (g_have_virtual && !xbox_JoyConfigFindConst(n, g_virtual.key)
            && n->ndev < XBOX_JOY_CFG_MAX)
            n->dev[n->ndev++] = g_virtual;
        /* input.steer_lock stands in for an unset steering range (D2), in
         * the published copy only: the menu's config keeps it unset, so
         * Save writes no range the player never chose. */
        for (int i = 0; i < n->ndev; i++) {
            int a = xbox_JoySteerAxis(&n->dev[i]);
            if (a >= 0 && !n->dev[i].src[a].range_set)
                n->dev[i].src[a].range = xbox_JoyRangeInForce(n, &n->dev[i], a);
        }
    }
    __atomic_store_n(&g_cfg, n, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_ACQ_REL);
    xbox_InputSetJoyHook(config_live(n) ? xbox_JoyFeed : NULL);
    /* With the hook gone no feed clears the snapshots, and a mod steering
     * from one would hold the car at the rim's last angle (joysticks
     * turned off, or the last binding removed, with the rim turned). */
    if (!config_live(n))
        for (uint32_t p = 0; p < XBOX_MAX_CONTROLLERS; p++)
            wheel_drop(p);
    if (n && trace_on()) {
        char sn[24];
        for (int i = 0; i < n->ndev; i++) {
            const struct xbox_joy_dev_cfg *d = &n->dev[i];
            fprintf(stderr, "[JOY] config %s: player %d%s, %d bound\n", d->key, d->player,
                    d->as_joystick ? ", as joystick" : "", xbox_JoyDevBound(d));
            for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++) {
                const struct xbox_joy_bind *b = &d->src[s];
                if (!b->target)
                    continue;
                if (xbox_JoySrcIsAxis(s))
                    fprintf(stderr, "[JOY]   %s -> %s (%s%s, range %.2f, dead zone %.2f,"
                            " min %.2f)\n", xbox_JoySourceName(s, sn, sizeof sn),
                            xbox_JoyTargetName(b->target), xbox_JoyModeName(b->mode),
                            b->invert ? ", inverted" : "", (double)b->range,
                            (double)b->dead_zone, (double)b->min);
                else
                    fprintf(stderr, "[JOY]   %s -> %s\n", xbox_JoySourceName(s, sn, sizeof sn),
                            xbox_JoyTargetName(b->target));
            }
        }
        fflush(stderr);
    }
}

const struct xbox_joy_config *xbox_JoyConfig(void)
{
    return __atomic_load_n(&g_cfg, __ATOMIC_ACQUIRE);
}

int xbox_JoyEnabled(void)
{
    const struct xbox_joy_config *c = xbox_JoyConfig();
    return !c || c->enabled;
}

int xbox_JoyWanted(const char *key)
{
    const struct xbox_joy_config *c = xbox_JoyConfig();
    const struct xbox_joy_dev_cfg *d;

    if (c && !c->enabled)
        return 0;
    if (__atomic_load_n(&g_listen, __ATOMIC_ACQUIRE))
        return 1;
    d = xbox_JoyConfigFindConst(c, key);
    return d && xbox_JoyDevBound(d) > 0;
}

int xbox_JoyAsJoystick(const char *key)
{
    const struct xbox_joy_config *c = xbox_JoyConfig();
    const struct xbox_joy_dev_cfg *d = xbox_JoyConfigFindConst(c, key);
    return c && c->enabled && d && d->as_joystick;
}

void xbox_JoyListen(int on)
{
    if (__atomic_exchange_n(&g_listen, on ? 1 : 0, __ATOMIC_ACQ_REL) != (on ? 1 : 0))
        __atomic_add_fetch(&g_gen, 1, __ATOMIC_ACQ_REL);
}

int xbox_JoyListening(void)
{
    return __atomic_load_n(&g_listen, __ATOMIC_ACQUIRE);
}

unsigned xbox_JoyGeneration(void)
{
    return __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE);
}

void xbox_JoyKey(uint16_t vendor, uint16_t product, const uint8_t guid[16],
                 char out[XBOX_JOY_KEY_LEN])
{
    if (vendor || product || !guid) {
        snprintf(out, XBOX_JOY_KEY_LEN, "%04x_%04x", vendor, product);
        return;
    }
    memcpy(out, "guid_", 5);
    for (int i = 0; i < 16; i++)
        snprintf(out + 5 + 2 * i, 3, "%02x", guid[i]);
}

static int is_hex(int c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int xbox_JoyKeyValid(const char *key)
{
    size_t n;

    if (!key)
        return 0;
    n = strlen(key);
    if (n == 9 && key[4] == '_') {
        for (int i = 0; i < 9; i++)
            if (i != 4 && !is_hex((unsigned char)key[i]))
                return 0;
        return 1;
    }
    if (n == 37 && !strncmp(key, "guid_", 5)) {
        for (int i = 5; i < 37; i++)
            if (!is_hex((unsigned char)key[i]))
                return 0;
        return 1;
    }
    return 0;
}

/* ── wheels (wheel-page-ffb) ─────────────────────────────────────────── */

static const char *const k_steer[XBOX_JOY_STEER_COUNT] = { "auto", "pad", "direct" };

const char *xbox_JoySteerModeName(int mode)
{
    return mode >= 0 && mode < XBOX_JOY_STEER_COUNT ? k_steer[mode] : NULL;
}

int xbox_JoySteerModeFromName(const char *name)
{
    for (int m = 0; name && m < XBOX_JOY_STEER_COUNT; m++)
        if (same_nocase(name, k_steer[m]))
            return m;
    return -1;
}

int xbox_JoyWheelDegreesDefault(uint16_t vid, uint16_t pid)
{
    /* hid-lg4ff's table: every Logitech wheel it knows turns 900 degrees
     * in native mode, but the old Driving Force and GT Force (and a DFGT
     * left in compatibility mode, which reports the same id) turn 270. */
    if (vid == 0x046d && pid == 0xc294)
        return 270;
    return 900;
}

int xbox_JoyKeyVidPid(const char *key, uint16_t *vid, uint16_t *pid)
{
    if (!key || strlen(key) != 9 || key[4] != '_' || !xbox_JoyKeyValid(key))
        return 0;
    *vid = (uint16_t)strtoul(key, NULL, 16);
    *pid = (uint16_t)strtoul(key + 5, NULL, 16);
    return 1;
}

int xbox_JoyDevDegrees(const struct xbox_joy_dev_cfg *d)
{
    uint16_t v = 0, p = 0;
    if (d && d->wheel_degrees >= XBOX_JOY_DEG_MIN)
        return d->wheel_degrees;
    if (d && xbox_JoyKeyVidPid(d->key, &v, &p))
        return xbox_JoyWheelDegreesDefault(v, p);
    return 900;
}

int xbox_JoySteerAxis(const struct xbox_joy_dev_cfg *d)
{
    static const int k_t[2] = { XBOX_JOY_T_LEFT_X, XBOX_JOY_T_RIGHT_X };
    for (int k = 0; d && k < 2; k++)
        for (int a = 0; a < XBOX_JOY_AXES; a++)
            if (d->src[a].target == k_t[k] && d->src[a].mode == XBOX_JOY_MODE_FULL)
                return a;
    return -1;
}

int xbox_JoyPedalAxis(const struct xbox_joy_dev_cfg *d, int target)
{
    for (int a = 0; d && a < XBOX_JOY_AXES; a++)
        if (d->src[a].target == target && d->src[a].mode != XBOX_JOY_MODE_FULL)
            return a;
    return -1;
}

int xbox_JoyQualifies(const struct xbox_joy_info *info, const struct xbox_joy_dev_cfg *d)
{
    if (info && info->type == XBOX_JOY_TYPE_WHEEL)
        return 1;
    /* SDL leaves many wheels untyped, so a bound steering axis decides
     * there; a device it typed as something else is not a wheel however
     * it is bound (a force-feedback flight stick would get a centring
     * spring it never asked for). */
    return (!info || info->type == XBOX_JOY_TYPE_OTHER) && xbox_JoySteerAxis(d) >= 0;
}

int xbox_JoyFfbWanted(const struct xbox_joy_config *c, const struct xbox_joy_info *info,
                      const struct xbox_joy_dev_cfg *d)
{
    return xbox_JoyQualifies(info, d) && (!c || c->ffb) && (!d || d->ffb.on);
}

float xbox_JoyRangeInForce(const struct xbox_joy_config *c, const struct xbox_joy_dev_cfg *d,
                           int src)
{
    const struct xbox_joy_bind *b;
    int clamped;

    if (!d || src < 0 || src >= XBOX_JOY_SRC_COUNT)
        return 1.0f;
    b = &d->src[src];
    /* A game tuned for a short stick throw ships a lock in degrees, which
     * this wheel's rotation turns into a range (D2). */
    if (!b->range_set && c && c->steer_lock > 0 && src == xbox_JoySteerAxis(d))
        return xbox_JoyClampRange((double)c->steer_lock / xbox_JoyDevDegrees(d), b->dead_zone,
                                  &clamped);
    return b->range;
}

float xbox_JoyLockDeg(const struct xbox_joy_config *c, const struct xbox_joy_dev_cfg *d)
{
    int a = xbox_JoySteerAxis(d);
    return (a >= 0 ? xbox_JoyRangeInForce(c, d, a) : 1.0f) * (float)xbox_JoyDevDegrees(d);
}

float xbox_JoyRangeForLock(float lock_deg, int degrees, float dead)
{
    int clamped;
    if (degrees < XBOX_JOY_DEG_MIN)
        degrees = 900;
    if (lock_deg < XBOX_JOY_LOCK_MIN)
        lock_deg = XBOX_JOY_LOCK_MIN;
    return xbox_JoyClampRange((double)lock_deg / degrees, dead, &clamped);
}

void xbox_JoyWheelAngle(const struct xbox_joy_config *c, const struct xbox_joy_dev_cfg *d,
                        int16_t raw, float *angle_deg, float *steer)
{
    int a = xbox_JoySteerAxis(d);
    const struct xbox_joy_bind *b;
    float deg, ang, half, dead, m;

    if (a < 0) {
        if (angle_deg) *angle_deg = 0.0f;
        if (steer) *steer = 0.0f;
        return;
    }
    b = &d->src[a];
    deg = (float)xbox_JoyDevDegrees(d);
    /* One axis unit is deg / 65535 of rotation: the axis covers the
     * wheel's whole turn end to end. */
    ang = (float)((int)raw - (int)b->centre) / 65535.0f * deg;
    if (b->invert)
        ang = -ang;
    if (angle_deg)
        *angle_deg = ang;
    if (!steer)
        return;
    half = xbox_JoyLockDeg(c, d) * 0.5f;
    dead = b->dead_zone * deg * 0.5f;
    m = fabsf(ang);
    if (m <= dead || half - dead <= 1e-3f) {
        *steer = 0.0f;
        return;
    }
    m = (m - dead) / (half - dead);
    if (m > 1.0f)
        m = 1.0f;
    *steer = ang < 0.0f ? -m : m;
}

void xbox_JoySteerToAxis(const struct xbox_joy_config *c, const struct xbox_joy_dev_cfg *d,
                         float steer, float *axis, float *gain)
{
    int a = xbox_JoySteerAxis(d);
    const struct xbox_joy_bind *b;
    float deg, half, dead, ang, raw;

    *axis = steer;
    *gain = 1.0f;
    if (a < 0)
        return;
    b = &d->src[a];
    deg = (float)xbox_JoyDevDegrees(d);
    half = xbox_JoyLockDeg(c, d) * 0.5f;
    dead = b->dead_zone * deg * 0.5f;
    if (half - dead <= 1e-3f) {
        *axis = (float)b->centre / 32767.0f;
        return;
    }
    steer = steer < -1.0f ? -1.0f : steer > 1.0f ? 1.0f : steer;
    /* xbox_JoyWheelAngle backwards: the dead zone, the lock, the invert,
     * the centre. */
    ang = steer == 0.0f ? 0.0f : (dead + fabsf(steer) * (half - dead)) * (steer < 0 ? -1 : 1);
    if (b->invert)
        ang = -ang;
    raw = (float)b->centre + ang / deg * 65535.0f;
    raw = raw < -32767.0f ? -32767.0f : raw > 32767.0f ? 32767.0f : raw;
    *axis = raw / 32767.0f;
    /* One steer unit is (half - dead) degrees, one axis fraction deg / 2
     * (32767 of the 65535 units the whole turn covers). */
    *gain = deg * 0.5f / (half - dead);
}

/* The snapshot per player (D9): a sequence lock, as g_raw is published.
 * The writers are the port's poll thread and the phantom's tick, which
 * may share player 1, so each takes the lock by its odd count. */
static struct {
    unsigned seq;
    struct xbox_joy_wheel w;
} g_wheel[XBOX_MAX_CONTROLLERS];
/* The writer's last reading and its time, for the rate. */
static struct { float angle; uint64_t t; int have; } g_wheel_prev[XBOX_MAX_CONTROLLERS];

/* Stores w for player p. cfg non-NULL: only while it is still the
 * published config, checked under the lock, so a feed that read the config
 * before a swap that took the hook away never writes after the swap's
 * clear (xbox_JoySetConfig). */
static void wheel_store_for(uint32_t p, const struct xbox_joy_wheel *w,
                            const struct xbox_joy_config *cfg)
{
    unsigned q;
    uint32_t n;

    for (;;) {
        q = __atomic_load_n(&g_wheel[p].seq, __ATOMIC_RELAXED);
        if (!(q & 1) && __atomic_compare_exchange_n(&g_wheel[p].seq, &q, q + 1, 0,
                                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            break;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (!cfg || cfg == __atomic_load_n(&g_cfg, __ATOMIC_ACQUIRE)) {
        n = g_wheel[p].w.seq;
        g_wheel[p].w = *w;
        g_wheel[p].w.seq = n + 1;
    }
    __atomic_store_n(&g_wheel[p].seq, q + 2, __ATOMIC_RELEASE);
}

static void wheel_store(uint32_t p, const struct xbox_joy_wheel *w)
{
    wheel_store_for(p, w, NULL);
}

/* Any thread: the snapshot only (the rate's history is the feed's). */
static void wheel_drop(uint32_t p)
{
    static const struct xbox_joy_wheel none;
    if (p < XBOX_MAX_CONTROLLERS && __atomic_load_n(&g_wheel[p].w.present, __ATOMIC_RELAXED))
        wheel_store(p, &none);
}

/* The feed's thread. */
static void wheel_clear(DWORD port)
{
    if (port >= XBOX_MAX_CONTROLLERS || !g_wheel[port].w.present)
        return;
    wheel_drop(port);
    g_wheel_prev[port].have = 0;
}

static void wheel_publish_raw(DWORD port, const struct xbox_joy_config *c,
                              const struct xbox_joy_dev_cfg *d, int16_t raw)
{
    struct xbox_joy_wheel w;
    uint64_t now = xbox_InputNowMs();

    memset(&w, 0, sizeof w);
    w.present = 1;
    w.steer_mode = d->steer_mode;
    xbox_JoyWheelAngle(c, d, raw, &w.angle_deg, &w.steer);
    w.lock_deg = xbox_JoyLockDeg(c, d);
    w.wheel_deg = (float)xbox_JoyDevDegrees(d);
    snprintf(w.key, sizeof w.key, "%s", d->key);
    w.rate_dps = g_wheel[port].w.rate_dps;
    if (g_wheel_prev[port].have && now > g_wheel_prev[port].t) {
        float dt = (float)(now - g_wheel_prev[port].t) / 1000.0f;
        float a = dt / 0.05f;           /* smoothed over 50 ms */
        w.rate_dps += ((w.angle_deg - g_wheel_prev[port].angle) / dt - w.rate_dps)
                      * (a > 1.0f ? 1.0f : a);
    }
    if (!g_wheel_prev[port].have || now > g_wheel_prev[port].t) {
        g_wheel_prev[port].angle = w.angle_deg;
        g_wheel_prev[port].t = now;
        g_wheel_prev[port].have = 1;
    }
    wheel_store_for(port, &w, c);
}

void xbox_JoyWheelPublish(uint32_t player, const struct xbox_joy_wheel *w)
{
    static const struct xbox_joy_wheel none;
    if (player >= XBOX_MAX_CONTROLLERS)
        return;
    wheel_store(player, w && w->present ? w : &none);
}

int xbox_JoyWheelRead(uint32_t player, struct xbox_joy_wheel *out)
{
    if (player >= XBOX_MAX_CONTROLLERS || !out)
        return -1;
    for (;;) {
        unsigned q = __atomic_load_n(&g_wheel[player].seq, __ATOMIC_ACQUIRE);
        if (q & 1)
            continue;
        memcpy(out, (const void *)&g_wheel[player].w, sizeof *out);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_wheel[player].seq, __ATOMIC_RELAXED) == q)
            break;
    }
    /* A direct-mode mod never steers from a wheel the title cannot see
     * (the menu, a capture, a playback hold the port neutral). */
    if (out->present && xbox_InputPortNeutral(player))
        out->steer = 0.0f;
    return 0;
}

/* ── pedal calibration (D4.1) ────────────────────────────────────────── */

void xbox_JoyPedalCalStart(struct xbox_joy_pcal *p, const int *axes, int n, uint64_t now)
{
    memset(p, 0, sizeof *p);
    p->t0 = now;
    if (n > XBOX_JOY_PCAL_PEDALS)
        n = XBOX_JOY_PCAL_PEDALS;
    for (int i = 0; i < n; i++) {
        p->axis[i] = axes[i];
        p->lo[i] = 2.0f;
        p->hi[i] = -2.0f;
    }
    p->n = n < 0 ? 0 : n;
}

/* The unit travel of a pedal reading: its bind's invert and mode, no dead
 * zone, no range. */
static float pedal_travel(const struct xbox_joy_bind *b, int16_t v)
{
    struct xbox_joy_bind u = *b;
    float in = 0.0f;
    u.dead_zone = 0.0f;
    u.range = 1.0f;
    u.min = 0.0f;
    (void)xbox_JoyAxisOut(v, &u, &in);
    return fabsf(in);
}

int xbox_JoyPedalCalStep(struct xbox_joy_pcal *p, const struct xbox_joy_dev_cfg *d,
                         const struct xbox_joy_raw *raw, uint64_t now)
{
    int resting = now - p->t0 < XBOX_JOY_PCAL_REST_MS;

    for (int i = 0; d && raw && i < p->n; i++) {
        int a = p->axis[i];
        float t;
        if (a < 0 || a >= raw->naxes)
            continue;
        t = pedal_travel(&d->src[a], raw->axis[a]);
        if (resting) {
            /* The rest and its noise from the first 100 ms: the player
             * has not reached the pedals yet. */
            p->rest[i] = (p->rest[i] * (float)p->cnt[i] + t) / (float)(p->cnt[i] + 1);
            p->cnt[i]++;
            if (t < p->lo[i]) p->lo[i] = t;
            if (t > p->hi[i]) p->hi[i] = t;
            p->noise[i] = p->hi[i] - p->lo[i];
        } else if (t > p->furthest[i]) {
            p->furthest[i] = t;
        }
    }
    if (!resting)
        p->rested = 1;
    return now - p->t0 >= XBOX_JOY_PCAL_MS;
}

int xbox_JoyPedalCalEnd(const struct xbox_joy_pcal *p, struct xbox_joy_pcal_out *out)
{
    for (int i = 0; i < p->n; i++) {
        float dead = p->rest[i] + p->noise[i] + 0.01f, range;
        out[i].axis = p->axis[i];
        /* A pedal not pressed past a quarter was not calibrated: left as
         * it is, and the status line names it. */
        out[i].ok = p->furthest[i] - p->rest[i] > 0.25f;
        if (dead < 0.005f) dead = 0.005f;
        if (dead > 0.10f) dead = 0.10f;
        /* A pedal that never reaches its end still gives full output when
         * pressed to the floor. */
        range = 0.98f * p->furthest[i];
        if (range < dead + XBOX_JOY_RANGE_GAP) range = dead + XBOX_JOY_RANGE_GAP;
        if (range > 1.0f) range = 1.0f;
        out[i].dead_zone = dead;
        out[i].range = range;
    }
    return p->n;
}

/* ── the hook ────────────────────────────────────────────────────────── */

DWORD xbox_JoyFeed(DWORD port, XBOX_GAMEPAD *g, int *fed, xbox_joy_read_fn rd)
{
    static const XBOX_GAMEPAD none;
    const struct xbox_joy_config *c = xbox_JoyConfig();
    struct xbox_joy_raw raw;
    XBOX_GAMEPAD acc, one;
    int wants = 0, any = 0, steer_seen = 0, sa;

    *fed = 0;
    if (port >= XBOX_MAX_CONTROLLERS)
        return 0;
    if (!c || !c->enabled || !rd)
        return g_changes[port];
    /* Only a port some table feeds reads the devices: the others pay a
     * walk of the config. */
    for (int i = 0; i < c->ndev && !wants; i++)
        wants = (DWORD)(c->dev[i].player - 1) == port && xbox_JoyDevBound(&c->dev[i]);
    if (!wants) {
        wheel_clear(port);
        return g_changes[port];
    }
    memset(&acc, 0, sizeof acc);
    for (int dev = 0; dev < XBOX_JOY_MAX; dev++) {
        const struct xbox_joy_dev_cfg *d;
        if (rd(dev, &raw) != ERROR_SUCCESS)
            continue;
        d = xbox_JoyConfigFindConst(c, raw.key);
        if (!d || (DWORD)(d->player - 1) != port || !xbox_JoyDevBound(d))
            continue;
        xbox_JoyMapDevice(d, &raw, c->threshold, &one);
        xbox_JoyMerge(&acc, &one);
        any = 1;
        if (!steer_seen && (sa = xbox_JoySteerAxis(d)) >= 0 && sa < raw.naxes) {
            steer_seen = 1;
            wheel_publish_raw(port, c, d, raw.axis[sa]);
        }
    }
    if (!steer_seen)
        wheel_clear(port);
    if (!any)
        acc = none;
    if (memcmp(&acc, &g_last[port], sizeof acc) != 0) {
        g_last[port] = acc;
        g_changes[port]++;
    }
    if (any) {
        xbox_JoyMerge(g, &acc);
        *fed = 1;
    }
    return g_changes[port];
}

void xbox_JoyReset(void)
{
    for (DWORD p = 0; p < XBOX_MAX_CONTROLLERS; p++)
        wheel_clear(p);
    memset(g_wheel_prev, 0, sizeof g_wheel_prev);
    __atomic_store_n(&g_cfg, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_listen, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_ACQ_REL);
    memset(g_last, 0, sizeof g_last);
    memset(g_changes, 0, sizeof g_changes);
    g_have_virtual = g_have_last = 0;
    xbox_InputSetJoyHook(NULL);
}

/* ── capture ─────────────────────────────────────────────────────────── */

void xbox_JoyCaptureStart(struct xbox_joy_capture *c, int target, uint64_t now)
{
    memset(c, 0, sizeof *c);
    c->target = target;
    c->t0 = now;
}

void xbox_JoyInferAxis(int target, int16_t rest, int32_t delta, struct xbox_joy_pick *p)
{
    float x = rest <= -32767 ? -1.0f : (float)rest / 32767.0f;
    int centred = fabsf(x) < 0.25f;

    p->target = target;
    p->invert = 0;
    if (xbox_JoyTargetIsStick(target)) {
        if (centred) {
            /* A wheel whose right reads negative steers inverted. */
            p->mode = XBOX_JOY_MODE_FULL;
            p->invert = delta < 0;
        } else {
            /* A throttle on a stick: the half the prompt asked for. */
            p->mode = XBOX_JOY_MODE_PEDAL;
            p->invert = rest > 0;
            p->target = XBOX_JOY_T_LEFT_X_POS + 2 * (target - XBOX_JOY_T_LEFT_X);
        }
        return;
    }
    if (centred) {
        /* Combined pedals on one centred axis: each pedal one side. */
        p->mode = delta >= 0 ? XBOX_JOY_MODE_UPPER : XBOX_JOY_MODE_LOWER;
    } else {
        p->mode = XBOX_JOY_MODE_PEDAL;
        p->invert = rest > 0;
    }
}

static uint64_t nbits_mask(int n)
{
    return n >= 64 ? ~0ull : (1ull << n) - 1u;
}

int xbox_JoyCaptureStep(struct xbox_joy_capture *c, const struct xbox_joy_raw *raw,
                        const int *ok, int n, uint64_t now, struct xbox_joy_pick *pick)
{
    static const int k_dir[4] = { XBOX_JOY_DIR_UP, XBOX_JOY_DIR_RIGHT, XBOX_JOY_DIR_DOWN,
                                  XBOX_JOY_DIR_LEFT };   /* by hat bit */
    int best_dev = -1, best_ax = -1;
    int32_t best = 0;

    if (now - c->t0 >= XBOX_JOY_CAP_TIMEOUT_MS)
        return -1;
    if (n > XBOX_JOY_MAX)
        n = XBOX_JOY_MAX;
    for (int dev = 0; dev < n; dev++) {
        const struct xbox_joy_raw *r = &raw[dev];
        uint64_t fresh;
        int naxes = r->naxes < XBOX_JOY_AXES ? r->naxes : XBOX_JOY_AXES;

        if (!ok[dev])
            continue;
        if (!c->seen[dev]) {
            /* The first frame is the rest, and what is held now must be
             * let go before it counts. */
            c->seen[dev] = 1;
            c->first[dev] = now;
            memcpy(c->rest[dev], r->axis, sizeof c->rest[dev]);
            c->held_btn[dev] = r->buttons;
            memcpy(c->held_hat[dev], r->hat, sizeof c->held_hat[dev]);
            continue;
        }
        c->held_btn[dev] &= r->buttons;
        fresh = r->buttons & ~c->held_btn[dev] & nbits_mask(r->nbuttons);
        if (fresh) {
            int i = 0;
            while (!(fresh & (1ull << i)))
                i++;
            pick->dev = dev;
            pick->src = XBOX_JOY_SRC_BUTTON(i);
            pick->target = c->target;
            pick->mode = XBOX_JOY_MODE_FULL;
            pick->invert = 0;
            return 1;
        }
        for (int h = 0; h < r->nhats && h < XBOX_JOY_HATS; h++) {
            uint8_t f;
            c->held_hat[dev][h] &= r->hat[h];
            f = (uint8_t)(r->hat[h] & ~c->held_hat[dev][h]);
            for (int b = 0; b < 4; b++)
                if (f & (1u << b)) {
                    pick->dev = dev;
                    pick->src = XBOX_JOY_SRC_HAT(h, k_dir[b]);
                    pick->target = c->target;
                    pick->mode = XBOX_JOY_MODE_FULL;
                    pick->invert = 0;
                    return 1;
                }
        }
        if (now - c->first[dev] < XBOX_JOY_CAP_SETTLE_MS) {
            /* A wheel still self-centring from the last turn: follow it. */
            memcpy(c->rest[dev], r->axis, sizeof c->rest[dev]);
            continue;
        }
        for (int a = 0; a < naxes; a++) {
            int32_t d = (int32_t)r->axis[a] - c->rest[dev][a];
            if (mag(d) >= XBOX_JOY_CAP_BAR) {
                if (!c->over[dev][a]) {
                    c->over[dev][a] = now + 1;
                    if (trace_on())
                        fprintf(stderr, "[JOY] capture: device %d axis%d a candidate (rest %d,"
                                " now %d)\n", dev, a, c->rest[dev][a], r->axis[a]);
                }
                if (mag(d) > mag(c->peak[dev][a]))
                    c->peak[dev][a] = d;
            }
            if (c->over[dev][a] && mag(c->peak[dev][a]) > mag(best)) {
                best = c->peak[dev][a];
                best_dev = dev;
                best_ax = a;
            }
        }
    }
    if (best_dev >= 0) {
        int32_t cur = (int32_t)raw[best_dev].axis[best_ax] - c->rest[best_dev][best_ax];
        if (now + 1 - c->over[best_dev][best_ax] >= XBOX_JOY_CAP_HOLD_MS
            || mag(cur) < XBOX_JOY_CAP_BAR / 2) {
            pick->dev = best_dev;
            pick->src = XBOX_JOY_SRC_AXIS(best_ax);
            xbox_JoyInferAxis(c->target, c->rest[best_dev][best_ax], best, pick);
            if (trace_on())
                fprintf(stderr, "[JOY] capture: device %d axis%d picked (peak %d, %s%s)\n",
                        best_dev, best_ax, best, xbox_JoyModeName(pick->mode),
                        pick->invert ? ", inverted" : "");
            return 1;
        }
    }
    return 0;
}

/* ── DirectInput's pure helpers ──────────────────────────────────────── */

uint8_t xbox_JoyPovToHat(uint32_t pov)
{
    static const uint8_t k_hat[8] = {
        XBOX_JOY_HAT_UP, XBOX_JOY_HAT_UP | XBOX_JOY_HAT_RIGHT, XBOX_JOY_HAT_RIGHT,
        XBOX_JOY_HAT_DOWN | XBOX_JOY_HAT_RIGHT, XBOX_JOY_HAT_DOWN,
        XBOX_JOY_HAT_DOWN | XBOX_JOY_HAT_LEFT, XBOX_JOY_HAT_LEFT,
        XBOX_JOY_HAT_UP | XBOX_JOY_HAT_LEFT,
    };
    /* Centred is 0xFFFF in the low word (DirectInput's documented test)
     * or any value past a full turn. */
    if ((pov & 0xFFFFu) == 0xFFFFu || pov >= 36000u)
        return 0;
    return k_hat[((pov + 2250u) / 4500u) % 8u];
}

static const char *find_nocase(const char *s, const char *what)
{
    size_t k = strlen(what);
    for (; s && *s; s++) {
        size_t i = 0;
        while (i < k && s[i] && lower((unsigned char)s[i]) == lower((unsigned char)what[i]))
            i++;
        if (i == k)
            return s;
    }
    return NULL;
}

int xbox_JoyNameIsXInput(const char *name)
{
    return find_nocase(name, "IG_") != NULL;
}

static int hex4(const char *p, uint16_t *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int c = lower((unsigned char)p[i]);
        if (c >= '0' && c <= '9') v = v * 16 + (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (unsigned)(c - 'a' + 10);
        else return 0;
    }
    *out = (uint16_t)v;
    return 1;
}

int xbox_JoyNameVidPid(const char *name, uint16_t *vid, uint16_t *pid)
{
    const char *v = find_nocase(name, "VID_"), *p = find_nocase(name, "PID_");
    return v && p && hex4(v + 4, vid) && hex4(p + 4, pid);
}
