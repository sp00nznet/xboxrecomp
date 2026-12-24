/*
 * enhance_joy.c - [input.joy.<device>] into wheels and joysticks
 * (enhance_joy.h; openspec input-wheel D6, D7, D10).
 *
 * Each file is scanned into its own tables, then the layers are resolved
 * a source at a time: the highest file that names axisN (buttonN, hatN_dir)
 * decides that source whole. The menu edits the resolved config and Save
 * writes the differences from what the defaults file alone gives. Nothing
 * here runs per frame.
 */
#include "enhance_joy.h"
#include "enhance_cfg.h"
#include "recomp_cfg.h"
#include "recomp_env.h"
#include "ffb.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PREFIX  "input.joy."
#define NFILES  3               /* enhance_cfg_file: 0 title, 1 user, 2 defaults */

enum { HAS_MODE = 1, HAS_RANGE = 2, HAS_DEAD = 4, HAS_MIN = 8, HAS_INVERT = 16,
       HAS_CENTRE = 32 };
static const char *const k_set[] = { "_mode", "_range", "_dead_zone", "_min", "_invert",
                                     "_centre" };

/* The per-device single keys of the Wheel page and force feedback
 * (wheel-page-ffb D3): the highest file wins, as player does. */
enum { DK_DEGREES, DK_STEER_MODE, DK_FFB, DK_STRENGTH, DK_CENTRING, DK_SPRING, DK_DAMPER,
       DK_RUMBLE, DK_INVERT, DK_COUNT };
static const char *const k_dk[DK_COUNT] = {
    "wheel_degrees", "steer_mode", "ffb", "ffb_strength", "ffb_centring", "ffb_spring",
    "ffb_damper", "ffb_rumble", "ffb_invert",
};

/* One file's view of one device. */
struct file_src {
    unsigned char named;        /* the source key is in this file */
    unsigned char has;          /* HAS_* settings in this file */
    struct xbox_joy_bind b;
};
struct file_dev {
    char key[XBOX_JOY_KEY_LEN];
    int has_player, player;
    int has_as, as;
    int has_dk[DK_COUNT], dk[DK_COUNT];
    struct file_src src[XBOX_JOY_SRC_COUNT];
};
static struct file_dev s_file[NFILES][XBOX_JOY_CFG_MAX];
static int s_nfile[NFILES];

/* The resolved config: the menu's working copy, the last loaded or saved
 * one, and the defaults file's alone. The init thread, then the menu's. */
static struct xbox_joy_config s_cur, s_base, s_def;
static char s_name[XBOX_JOY_CFG_MAX][XBOX_JOY_NAME_LEN];
/* overlay.ffb_scope (D11.3): the menu's working value, the saved one and
 * the defaults file's. */
static int s_scope, s_scope_base, s_scope_def;

static int same_float(float a, float b);

static void say(const recomp_cfg *c, const char *key, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "[INPUT] config error: %s:%d: ", recomp_cfg_name(c), recomp_cfg_line(c, key));
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static struct file_dev *file_dev_of(int f, const char *key)
{
    for (int i = 0; i < s_nfile[f]; i++)
        if (!strcmp(s_file[f][i].key, key))
            return &s_file[f][i];
    if (s_nfile[f] >= XBOX_JOY_CFG_MAX)
        return NULL;
    struct file_dev *d = &s_file[f][s_nfile[f]++];
    memset(d, 0, sizeof *d);
    snprintf(d->key, sizeof d->key, "%s", key);
    return d;
}

static int number(const recomp_cfg *cfg, const char *key, double *v)
{
    recomp_cfg_type t = recomp_cfg_type_of(cfg, key);
    if (t != RCFG_FLOAT && t != RCFG_INT) {
        say(cfg, key, "%s should be a number; ignored", key);
        return 0;
    }
    *v = recomp_cfg_float(cfg, key, 0.0);
    return 1;
}

/* One key under input.joy.<dev>. */
static void scan_key(int f, const recomp_cfg *cfg, const char *key, const char *dev,
                     const char *name)
{
    struct file_dev *d;
    char lk[XBOX_JOY_KEY_LEN];
    size_t n = strlen(name);
    int src, s;

    lk[0] = 0;
    for (size_t i = 0; i < sizeof lk - 1 && dev[i] && dev[i] != '.'; i++) {
        lk[i] = (char)(dev[i] >= 'A' && dev[i] <= 'Z' ? dev[i] + 32 : dev[i]);
        lk[i + 1] = 0;
    }
    if (!xbox_JoyKeyValid(lk)) {
        say(cfg, key, "'%.*s' is not a device key (vvvv_pppp, the USB vendor and product in"
            " hex, or guid_ and 32 hex digits); ignored", (int)(name - dev - 1), dev);
        return;
    }
    if (!(d = file_dev_of(f, lk))) {
        say(cfg, key, "more than %d devices under [input.joy]; ignored", XBOX_JOY_CFG_MAX);
        return;
    }
    if (!strcmp(name, "name")) {
        return;
    } else if (!strcmp(name, "player")) {
        long long p = recomp_cfg_int(cfg, key, 0);
        if (recomp_cfg_type_of(cfg, key) != RCFG_INT || p < 1 || p > XBOX_MAX_CONTROLLERS) {
            say(cfg, key, "%s should be 1 to %d; ignored", key, XBOX_MAX_CONTROLLERS);
            return;
        }
        d->has_player = 1;
        d->player = (int)p;
        return;
    }
    for (int k = 0; k < DK_COUNT; k++) {
        recomp_cfg_type t;
        long long v;
        int lo = 0, hi = 100;
        if (strcmp(name, k_dk[k]))
            continue;
        t = recomp_cfg_type_of(cfg, key);
        if (k == DK_STEER_MODE) {
            int m = t == RCFG_STRING ? xbox_JoySteerModeFromName(recomp_cfg_string(cfg, key, ""))
                                     : -1;
            if (m < 0) {
                say(cfg, key, "%s should be \"auto\", \"pad\" or \"direct\"; ignored", key);
                return;
            }
            d->dk[k] = m;
        } else if (k == DK_FFB || k == DK_INVERT) {
            if (t != RCFG_BOOL) {
                say(cfg, key, "%s should be true or false; ignored", key);
                return;
            }
            d->dk[k] = recomp_cfg_bool(cfg, key, 0);
        } else {
            if (t != RCFG_INT) {
                say(cfg, key, "%s should be a whole number; ignored", key);
                return;
            }
            if (k == DK_DEGREES) {
                lo = XBOX_JOY_DEG_MIN;
                hi = XBOX_JOY_DEG_MAX;
            }
            v = recomp_cfg_int(cfg, key, 0);
            if (v < lo || v > hi) {
                long long c = v < lo ? lo : hi;
                say(cfg, key, "%s=%lld held to %lld (%d to %d)", key, v, c, lo, hi);
                v = c;
            }
            d->dk[k] = (int)v;
        }
        d->has_dk[k] = 1;
        return;
    }
    if (!strcmp(name, "as")) {
        const char *v = recomp_cfg_string(cfg, key, "");
        if (recomp_cfg_type_of(cfg, key) != RCFG_STRING
            || (strcmp(v, "joystick") && strcmp(v, "gamepad"))) {
            say(cfg, key, "%s should be \"joystick\" or \"gamepad\"; ignored", key);
            return;
        }
        d->has_as = 1;
        d->as = !strcmp(v, "joystick");
        return;
    }
    if ((src = xbox_JoySourceFromName(name)) >= 0) {
        const char *v = recomp_cfg_string(cfg, key, "");
        int t = recomp_cfg_type_of(cfg, key) == RCFG_STRING ? xbox_JoyTargetFromName(v) : -1;
        if (t < 0) {
            say(cfg, key, "%s should name a Duke control (a, right_trigger, dpad_up ...), a"
                " stick axis (left_x ...), a stick half (left_y+ ...) or none; ignored", key);
            return;
        }
        d->src[src].named = 1;
        d->src[src].b.target = (uint8_t)t;
        return;
    }
    for (s = 0; s < (int)(sizeof k_set / sizeof k_set[0]); s++) {
        size_t k = strlen(k_set[s]);
        char base[24];
        double v;
        int clamped;
        if (n <= k || strcmp(name + n - k, k_set[s]) || n - k >= sizeof base)
            continue;
        memcpy(base, name, n - k);
        base[n - k] = 0;
        if ((src = xbox_JoySourceFromName(base)) < 0)
            break;
        if (!xbox_JoySrcIsAxis(src)) {
            say(cfg, key, "%s: only an axis has %s; ignored", key, k_set[s] + 1);
            return;
        }
        struct file_src *fs = &d->src[src];
        switch (1 << s) {
        case HAS_MODE: {
            int m = recomp_cfg_type_of(cfg, key) == RCFG_STRING
                        ? xbox_JoyModeFromName(recomp_cfg_string(cfg, key, "")) : -1;
            if (m < 0) {
                say(cfg, key, "%s should be \"full\", \"pedal\", \"upper\" or \"lower\";"
                    " ignored", key);
                return;
            }
            fs->b.mode = (uint8_t)m;
            break;
        }
        case HAS_RANGE:
            if (!number(cfg, key, &v))
                return;
            fs->b.range = (float)v;     /* clamped once the dead zone is known */
            break;
        case HAS_DEAD:
            if (!number(cfg, key, &v))
                return;
            fs->b.dead_zone = xbox_JoyClampDead(v, &clamped);
            if (clamped)
                say(cfg, key, "%s=%g held to %g (0 to 0.5)", key, v, (double)fs->b.dead_zone);
            break;
        case HAS_MIN:
            if (!number(cfg, key, &v))
                return;
            fs->b.min = xbox_JoyClampMin(v, &clamped);
            if (clamped)
                say(cfg, key, "%s=%g held to %g (0 to 0.5)", key, v, (double)fs->b.min);
            break;
        case HAS_INVERT:
            if (recomp_cfg_type_of(cfg, key) != RCFG_BOOL) {
                say(cfg, key, "%s should be true or false; ignored", key);
                return;
            }
            fs->b.invert = (uint8_t)recomp_cfg_bool(cfg, key, 0);
            break;
        case HAS_CENTRE: {
            long long c = recomp_cfg_int(cfg, key, 0);
            if (recomp_cfg_type_of(cfg, key) != RCFG_INT) {
                say(cfg, key, "%s should be a whole number (a raw reading); ignored", key);
                return;
            }
            if (c < -32768 || c > 32767) {
                say(cfg, key, "%s=%lld held to %d (-32768 to 32767)", key, c,
                    c < 0 ? -32768 : 32767);
                c = c < 0 ? -32768 : 32767;
            }
            fs->b.centre = (int16_t)c;
            break;
        }
        }
        fs->has |= (unsigned char)(1 << s);
        return;
    }
    say(cfg, key, "unknown key '%s' under [input.joy.%s] (axisN, buttonN, hatN_up/down/left/"
        "right, their _mode, _range, _dead_zone, _min, _invert, _centre, player, as, name,"
        " wheel_degrees, steer_mode, ffb, ffb_strength, ffb_centring, ffb_spring, ffb_damper,"
        " ffb_rumble, ffb_invert); ignored",
        name, lk);
}

static void scan_file(int f)
{
    const recomp_cfg *cfg = enhance_cfg_file(f);

    s_nfile[f] = 0;
    for (size_t i = 0; cfg && i < recomp_cfg_count(cfg); i++) {
        const char *key = recomp_cfg_key_at(cfg, i), *dev, *dot;
        if (strncmp(key, PREFIX, sizeof PREFIX - 1) != 0)
            continue;
        enhance_cfg_lookup(key);        /* read, for report_unused */
        dev = key + sizeof PREFIX - 1;
        if (!(dot = strchr(dev, '.'))) {
            say(cfg, key, "%s: the keys go in a table per device, [input.joy.<vvvv_pppp>];"
                " ignored", key);
            continue;
        }
        scan_key(f, cfg, key, dev, dot + 1);
    }
    /* A setting is part of its source: without the source in the same
     * file it would change a binding the file does not make. */
    for (int i = 0; cfg && i < s_nfile[f]; i++) {
        struct file_dev *d = &s_file[f][i];
        for (int src = 0; src < XBOX_JOY_AXES; src++) {
            char key[128], sn[24];
            int s = 0;
            if (d->src[src].named || !d->src[src].has)
                continue;
            while (!(d->src[src].has & (1 << s)))
                s++;
            snprintf(key, sizeof key, PREFIX "%s.%s%s", d->key,
                     xbox_JoySourceName(src, sn, sizeof sn), k_set[s]);
            say(cfg, key, "%s without " PREFIX "%s.%s in the same file; ignored", key, d->key, sn);
            d->src[src].has = 0;
        }
    }
}

/* A named source's bind: the file's settings over the mode's defaults. */
static void file_bind(const struct file_src *fs, struct xbox_joy_bind *b, const recomp_cfg *cfg,
                      const char *dev, int src)
{
    int clamped;
    xbox_JoyBindDefaults(b, (fs->has & HAS_MODE) ? fs->b.mode : XBOX_JOY_MODE_FULL);
    b->target = fs->b.target;
    if (fs->has & HAS_DEAD)
        b->dead_zone = fs->b.dead_zone;
    if (fs->has & HAS_MIN)
        b->min = fs->b.min;
    if (fs->has & HAS_INVERT)
        b->invert = fs->b.invert;
    if (fs->has & HAS_CENTRE)
        b->centre = fs->b.centre;
    if (fs->has & HAS_RANGE) {
        b->range_set = 1;
        b->range = xbox_JoyClampRange(fs->b.range, b->dead_zone, &clamped);
        if (clamped && cfg) {
            char key[128], sn[24];
            snprintf(key, sizeof key, PREFIX "%s.%s_range", dev,
                     xbox_JoySourceName(src, sn, sizeof sn));
            say(cfg, key, "%s=%g held to %g (the dead zone + 0.05 to 1)", key,
                (double)fs->b.range, (double)b->range);
        }
    }
}

/* Files from..NFILES-1 into c (from 0: every layer; NFILES-1: the
 * defaults file alone). say: the range lines, once. */
static void apply_dk(struct xbox_joy_dev_cfg *d, int k, int v)
{
    switch (k) {
    case DK_DEGREES:    d->wheel_degrees = v; break;
    case DK_STEER_MODE: d->steer_mode = v; break;
    case DK_FFB:        d->ffb.on = v; break;
    case DK_STRENGTH:   d->ffb.strength = v; break;
    case DK_CENTRING:   d->ffb.centring = v; break;
    case DK_SPRING:     d->ffb.spring = v; break;
    case DK_DAMPER:     d->ffb.damper = v; break;
    case DK_RUMBLE:     d->ffb.rumble = v; break;
    case DK_INVERT:     d->ffb.invert = v; break;
    }
}

static int dk_value(const struct xbox_joy_dev_cfg *d, int k)
{
    switch (k) {
    case DK_DEGREES:    return d->wheel_degrees;
    case DK_STEER_MODE: return d->steer_mode;
    case DK_FFB:        return d->ffb.on;
    case DK_STRENGTH:   return d->ffb.strength;
    case DK_CENTRING:   return d->ffb.centring;
    case DK_SPRING:     return d->ffb.spring;
    case DK_DAMPER:     return d->ffb.damper;
    case DK_RUMBLE:     return d->ffb.rumble;
    default:            return d->ffb.invert;
    }
}

static void resolve(int from, struct xbox_joy_config *c, int say_lines)
{
    xbox_JoyConfigDefaults(c);
    c->enabled = enhance_cfg_bool("input.joysticks", 1);
    c->ffb = enhance_cfg_bool("input.ffb", 1);
    {
        long long l = enhance_cfg_int("input.steer_lock", 0);
        c->steer_lock = (int)(l < 0 ? 0 : l > XBOX_JOY_DEG_MAX ? XBOX_JOY_DEG_MAX : l);
    }
    {
        long long t = enhance_cfg_int("input.pad_threshold", 50);
        c->threshold = (int)(t < 1 ? 1 : t > 100 ? 100 : t);
    }
    /* Devices, lowest file first, so a table keeps its place in the list. */
    for (int f = NFILES - 1; f >= from; f--)
        for (int i = 0; i < s_nfile[f]; i++)
            xbox_JoyConfigAdd(c, s_file[f][i].key);
    for (int i = 0; i < c->ndev; i++) {
        struct xbox_joy_dev_cfg *d = &c->dev[i];
        for (int f = NFILES - 1; f >= from; f--) {
            const struct file_dev *fd = NULL;
            for (int k = 0; k < s_nfile[f] && !fd; k++)
                if (!strcmp(s_file[f][k].key, d->key))
                    fd = &s_file[f][k];
            if (!fd)
                continue;
            if (fd->has_player)
                d->player = fd->player;
            if (fd->has_as)
                d->as_joystick = fd->as;
            for (int k = 0; k < DK_COUNT; k++)
                if (fd->has_dk[k])
                    apply_dk(d, k, fd->dk[k]);
            for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++)
                if (fd->src[s].named)
                    file_bind(&fd->src[s], &d->src[s], say_lines ? enhance_cfg_file(f) : NULL,
                              d->key, s);
        }
    }
}

static void publish(void)
{
    xbox_JoySetConfig(&s_cur);
    /* The force model keeps its own copy per device: its thread never
     * reads the joystick config. */
    xbox_FfbSetEnabled(s_cur.ffb);
    for (int i = 0; i < s_cur.ndev; i++)
        xbox_FfbSetConfig(s_cur.dev[i].key, &s_cur.dev[i].ffb);
}

void enhance_joy_start(void)
{
    int bound = 0;

    for (int f = 0; f < NFILES; f++)
        scan_file(f);
    resolve(0, &s_cur, 1);
    resolve(NFILES - 1, &s_def, 0);
    s_base = s_cur;
    {
        const recomp_cfg *def = enhance_cfg_file(NFILES - 1);
        s_scope = enhance_cfg_bool("overlay.ffb_scope", 0);
        s_scope_def = def ? recomp_cfg_bool(def, "overlay.ffb_scope", 0) : 0;
        s_scope_base = s_scope;
    }
    memset(s_name, 0, sizeof s_name);
    publish();
    /* The phantom wheel of a no-wheel run (RECOMP_FFB_FAKE=...;phantom)
     * has no joystick to attach it: it starts here, on every host. A
     * stock run starts nothing (the first wheel's attach does). */
    if (recomp_env(RENV_FFB_FAKE))
        xbox_FfbHostStart();
    for (int i = 0; i < s_cur.ndev; i++)
        bound += xbox_JoyDevBound(&s_cur.dev[i]) > 0;
    /* A line only when a table binds something: a stock log stays as it
     * was. */
    if (bound || !s_cur.enabled) {
        fprintf(stderr, "[INPUT] joysticks: %s", s_cur.enabled ? "on" : "off (input.joysticks)");
        for (int i = 0; i < s_cur.ndev; i++)
            fprintf(stderr, "%s %s player %d %d bound%s", i ? "," : ":", s_cur.dev[i].key,
                    s_cur.dev[i].player, xbox_JoyDevBound(&s_cur.dev[i]),
                    s_cur.dev[i].as_joystick ? " (as joystick)" : "");
        fputc('\n', stderr);
        fflush(stderr);
    }
}

const struct xbox_joy_config *enhance_joy_config(void)
{
    return &s_cur;
}

const struct xbox_joy_dev_cfg *enhance_joy_default_dev(const char *key)
{
    return xbox_JoyConfigFindConst(&s_def, key);
}

static struct xbox_joy_dev_cfg *edit(const char *key)
{
    return xbox_JoyKeyValid(key) ? xbox_JoyConfigAdd(&s_cur, key) : NULL;
}

int enhance_joy_set_player(const char *key, int player)
{
    struct xbox_joy_dev_cfg *d = edit(key);
    if (!d || player < 1 || player > XBOX_MAX_CONTROLLERS)
        return 0;
    d->player = player;
    publish();
    return 1;
}

int enhance_joy_set_bind(const char *key, int src, const struct xbox_joy_bind *b)
{
    struct xbox_joy_dev_cfg *d = edit(key);
    int clamped, set;

    if (!d || src < 0 || src >= XBOX_JOY_SRC_COUNT)
        return 0;
    /* A range the player moves is theirs from then on: input.steer_lock
     * no longer stands in for it (D2). */
    set = !same_float(b->range, d->src[src].range) && b->target == d->src[src].target;
    d->src[src] = *b;
    if (set)
        d->src[src].range_set = 1;
    d->src[src].dead_zone = xbox_JoyClampDead(b->dead_zone, &clamped);
    d->src[src].min = xbox_JoyClampMin(b->min, &clamped);
    d->src[src].range = xbox_JoyClampRange(b->range, d->src[src].dead_zone, &clamped);
    publish();
    return 1;
}

int enhance_joy_set_wheel(const char *key, int degrees, int steer_mode)
{
    struct xbox_joy_dev_cfg *d = edit(key);
    if (!d)
        return 0;
    if (degrees >= 0)
        d->wheel_degrees = degrees < XBOX_JOY_DEG_MIN ? 0
                         : degrees > XBOX_JOY_DEG_MAX ? XBOX_JOY_DEG_MAX : degrees;
    if (steer_mode >= 0 && steer_mode < XBOX_JOY_STEER_COUNT)
        d->steer_mode = steer_mode;
    publish();
    return 1;
}

int enhance_joy_set_ffb(const char *key, const struct xbox_ffb_cfg *f)
{
    struct xbox_joy_dev_cfg *d = edit(key);
    if (!d || !f)
        return 0;
    d->ffb = *f;
#define HOLD(x) d->ffb.x = d->ffb.x < 0 ? 0 : d->ffb.x > 100 ? 100 : d->ffb.x
    HOLD(strength); HOLD(centring); HOLD(spring); HOLD(damper); HOLD(rumble);
#undef HOLD
    d->ffb.on = d->ffb.on != 0;
    d->ffb.invert = d->ffb.invert != 0;
    publish();
    return 1;
}

int enhance_joy_ffb_scope(void)
{
    return s_scope;
}

void enhance_joy_set_ffb_scope(int on)
{
    s_scope = on != 0;
}

int enhance_joy_clear_target(const char *key, int target)
{
    struct xbox_joy_dev_cfg *d = xbox_JoyConfigFind(&s_cur, key);
    int n = 0;
    if (!d || target == XBOX_JOY_T_NONE)
        return 0;
    for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++) {
        int t = d->src[s].target;
        if (t == target || (xbox_JoyTargetIsStick(target) && xbox_JoyTargetIsHalf(t)
                            && xbox_JoyTargetAxisOf(t) == target)) {
            d->src[s].target = XBOX_JOY_T_NONE;
            n++;
        }
    }
    if (n)
        publish();
    return n;
}

void enhance_joy_set_name(const char *key, const char *name)
{
    struct xbox_joy_dev_cfg *d = edit(key);
    if (d && name)
        snprintf(s_name[d - s_cur.dev], sizeof s_name[0], "%s", name);
}

static void dev_or_default(const struct xbox_joy_config *c, const char *key,
                           struct xbox_joy_dev_cfg *out)
{
    const struct xbox_joy_dev_cfg *d = xbox_JoyConfigFindConst(c, key);
    struct xbox_joy_config tmp;
    if (d) {
        *out = *d;
        return;
    }
    xbox_JoyConfigDefaults(&tmp);
    *out = *xbox_JoyConfigAdd(&tmp, key);
}

void enhance_joy_reset_device(const char *key)
{
    struct xbox_joy_dev_cfg *d = xbox_JoyConfigFind(&s_cur, key);
    if (!d)
        return;
    dev_or_default(&s_def, key, d);
    publish();
}

void enhance_joy_revert(void)
{
    s_cur = s_base;
    s_scope = s_scope_base;
    publish();
}

void enhance_joy_reset_all(void)
{
    for (int i = 0; i < s_cur.ndev; i++)
        dev_or_default(&s_def, s_cur.dev[i].key, &s_cur.dev[i]);
    s_scope = s_scope_def;
    publish();
}

static int same_float(float a, float b)
{
    return a - b < 1e-4f && b - a < 1e-4f;
}

static int same_bind(const struct xbox_joy_bind *a, const struct xbox_joy_bind *b, int axis)
{
    if (a->target != b->target)
        return 0;
    if (a->target == XBOX_JOY_T_NONE || !axis)
        return 1;
    return a->mode == b->mode && a->invert == b->invert && same_float(a->range, b->range)
        && same_float(a->dead_zone, b->dead_zone) && same_float(a->min, b->min)
        && a->centre == b->centre && a->range_set == b->range_set;
}

static int same_dev(const struct xbox_joy_dev_cfg *a, const struct xbox_joy_dev_cfg *b)
{
    if (a->player != b->player || a->as_joystick != b->as_joystick)
        return 0;
    for (int k = 0; k < DK_COUNT; k++)
        if (dk_value(a, k) != dk_value(b, k))
            return 0;
    for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++)
        if (!same_bind(&a->src[s], &b->src[s], xbox_JoySrcIsAxis(s)))
            return 0;
    return 1;
}

int enhance_joy_dirty(const char *key)
{
    int n = !key && s_scope != s_scope_base;
    for (int i = 0; i < s_cur.ndev; i++) {
        struct xbox_joy_dev_cfg base;
        if (key && strcmp(key, s_cur.dev[i].key))
            continue;
        dev_or_default(&s_base, s_cur.dev[i].key, &base);
        n += !same_dev(&s_cur.dev[i], &base);
    }
    return n;
}

/* A key the user files hold: a NULL for it deletes a line; for any other
 * key it would be noise in the patch. */
static int in_user_files(const char *key)
{
    for (int f = 0; f < NFILES - 1; f++) {
        const recomp_cfg *c = enhance_cfg_file(f);
        if (c && recomp_cfg_find(c, key) >= 0)
            return 1;
    }
    return 0;
}

static void put(enhance_joy_emit_fn emit, void *ud, int *n, const char *key, const char *v)
{
    if (!v && !in_user_files(key))
        return;
    emit(key, v, ud);
    (*n)++;
}

static void float_lit(float v, char *b, size_t n)
{
    snprintf(b, n, "%.3g", (double)v);
    if (!strpbrk(b, ".e"))
        snprintf(b + strlen(b), n - strlen(b), ".0");
}

int enhance_joy_pending(enhance_joy_emit_fn emit, void *ud)
{
    int n = 0;

    if (s_scope != s_scope_base)
        put(emit, ud, &n, "overlay.ffb_scope",
            s_scope != s_scope_def ? (s_scope ? "true" : "false") : NULL);

    for (int i = 0; i < s_cur.ndev; i++) {
        const struct xbox_joy_dev_cfg *d = &s_cur.dev[i];
        struct xbox_joy_dev_cfg def;
        char key[128], val[96], sn[24];
        int written = 0;

        if (!enhance_joy_dirty(d->key))
            continue;
        dev_or_default(&s_def, d->key, &def);
        snprintf(key, sizeof key, PREFIX "%s.player", d->key);
        snprintf(val, sizeof val, "%d", d->player);
        put(emit, ud, &n, key, d->player != def.player ? val : NULL);
        snprintf(key, sizeof key, PREFIX "%s.as", d->key);
        put(emit, ud, &n, key, d->as_joystick != def.as_joystick
                                   ? (d->as_joystick ? "\"joystick\"" : "\"gamepad\"") : NULL);
        for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++) {
            const struct xbox_joy_bind *b = &d->src[s];
            int axis = xbox_JoySrcIsAxis(s), same = same_bind(b, &def.src[s], axis);
            xbox_JoySourceName(s, sn, sizeof sn);
            snprintf(key, sizeof key, PREFIX "%s.%s", d->key, sn);
            snprintf(val, sizeof val, "\"%s\"", xbox_JoyTargetName(b->target));
            put(emit, ud, &n, key, same ? NULL : val);
            written |= !same;
            if (!axis)
                continue;
            /* The source is decided whole by the file that names it, so a
             * written one carries every setting off the mode's default. */
            for (int k = 0; k < (int)(sizeof k_set / sizeof k_set[0]); k++) {
                const char *v = NULL;
                snprintf(key, sizeof key, PREFIX "%s.%s%s", d->key, sn, k_set[k]);
                if (!same && b->target) {
                    switch (1 << k) {
                    case HAS_MODE:
                        if (b->mode != XBOX_JOY_MODE_FULL) {
                            snprintf(val, sizeof val, "\"%s\"", xbox_JoyModeName(b->mode));
                            v = val;
                        }
                        break;
                    case HAS_RANGE:
                        /* A range the player set is written even at 1, so
                         * input.steer_lock does not take its place. */
                        if (!same_float(b->range, 1.0f) || b->range_set)
                            float_lit(b->range, val, sizeof val), v = val;
                        break;
                    case HAS_DEAD:
                        if (!same_float(b->dead_zone, xbox_JoyDeadDefault(b->mode)))
                            float_lit(b->dead_zone, val, sizeof val), v = val;
                        break;
                    case HAS_MIN:
                        if (!same_float(b->min, 0.0f))
                            float_lit(b->min, val, sizeof val), v = val;
                        break;
                    case HAS_INVERT:
                        if (b->invert)
                            v = "true";
                        break;
                    case HAS_CENTRE:
                        if (b->centre && b->mode == XBOX_JOY_MODE_FULL) {
                            snprintf(val, sizeof val, "%d", b->centre);
                            v = val;
                        }
                        break;
                    }
                }
                put(emit, ud, &n, key, v);
            }
        }
        for (int k = 0; k < DK_COUNT; k++) {
            int cv = dk_value(d, k), dv = dk_value(&def, k);
            snprintf(key, sizeof key, PREFIX "%s.%s", d->key, k_dk[k]);
            if (cv == dv) {
                put(emit, ud, &n, key, NULL);
                continue;
            }
            if (k == DK_STEER_MODE)
                snprintf(val, sizeof val, "\"%s\"", xbox_JoySteerModeName(cv));
            else if (k == DK_FFB || k == DK_INVERT)
                snprintf(val, sizeof val, "%s", cv ? "true" : "false");
            else
                snprintf(val, sizeof val, "%d", cv);
            put(emit, ud, &n, key, val);
            written = 1;
        }
        snprintf(key, sizeof key, PREFIX "%s.name", d->key);
        if (written && s_name[i][0]) {
            char q[XBOX_JOY_NAME_LEN * 2 + 4];
            if (recomp_cfg_quote(s_name[i], q, sizeof q))
                put(emit, ud, &n, key, q);
        } else if (!written) {
            put(emit, ud, &n, key, NULL);
        }
    }
    return n;
}

void enhance_joy_saved(void)
{
    s_base = s_cur;
    s_scope_base = s_scope;
}
