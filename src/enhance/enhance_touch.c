/*
 * enhance_touch.c - [touch] into the touch controls (enhance_touch.h; cat
 * openspec touch-controls D3, D7, D9).
 *
 * The config is built once at init and published to src/input (touch.h),
 * which the window's thread and the input core read; the menu's rows
 * build a new one and publish it again. Nothing here runs per frame.
 */
#include "enhance_touch.h"
#include "enhance_actions.h"
#include "enhance_cfg.h"
#include "recomp_cfg.h"
#include "touch.h"
#include "nv2a_overlay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOGP "[TOUCH] "

static const char *const k_controls[] = { "auto", "on", "off", NULL };

/* The config in force: the one writer is the init thread, then the menu's
 * (under its lock); src/input keeps its own published copy. */
static struct xbox_touch_config s_cfg;
static int s_have;

/* The rows may be read before the start (a test's menu): the defaults. */
static void have(void)
{
    if (!s_have) {
        xbox_TouchConfigDefaults(&s_cfg);
        s_have = 1;
    }
}

static void menu_button(void)
{
    enhance_actions_request_menu("touch");
}

static void refuse(const recomp_cfg *f, const char *key, const char *why)
{
    int line = f ? recomp_cfg_line(f, key) : 0;
    if (line > 0)
        fprintf(stderr, LOGP "config error: %s:%d: %s\n", recomp_cfg_name(f), line, why);
    else
        fprintf(stderr, LOGP "config error: %s: %s\n", key, why);
}

/* touch.layout.<control>: the highest file whose entry is good wins, so a
 * player's bad entry leaves the game's (or the code's) place in force. */
static int read_place(struct xbox_touch_config *c, int control)
{
    char key[64], err[160];
    snprintf(key, sizeof key, "touch.layout.%s", xbox_TouchTargetName(control));
    if (!enhance_cfg_lookup(key))
        return 0;
    for (int i = 0; i < 3; i++) {
        const recomp_cfg *f = enhance_cfg_file(i);
        double v[3];
        size_t n;
        if (!f || recomp_cfg_type_of(f, key) == RCFG_NONE)
            continue;
        n = recomp_cfg_array_len(f, key);
        if (recomp_cfg_type_of(f, key) != RCFG_ARRAY || n > 3) {
            refuse(f, key, "want [x, y] or [x, y, size]");
            continue;
        }
        for (size_t k = 0; k < n; k++) {
            recomp_cfg_type t = recomp_cfg_array_type(f, key, k);
            v[k] = t == RCFG_INT || t == RCFG_FLOAT ? recomp_cfg_array_float(f, key, k, 0) : -1;
        }
        if (xbox_TouchParsePlace(c, xbox_TouchTargetName(control), v, (int)n, err, sizeof err)
            == 0)
            return 1;
        refuse(f, key, err);
    }
    return 0;
}

/* A touch.layout key that names no control (a typo) is refused, not left
 * as a silent no-op. */
static void unknown_places(void)
{
    static const char pre[] = "touch.layout.";
    for (int i = 0; i < 3; i++) {
        const recomp_cfg *f = enhance_cfg_file(i);
        size_t n = f ? recomp_cfg_count(f) : 0;
        for (size_t k = 0; k < n; k++) {
            const char *key = recomp_cfg_key_at(f, k);
            int t;
            if (!key || strncmp(key, pre, sizeof pre - 1))
                continue;
            t = xbox_TouchTargetFromName(key + sizeof pre - 1);
            if (t < 0 || t >= XBOX_TOUCH_COUNT) {
                char why[96];
                snprintf(why, sizeof why, "unknown control '%s'", key + sizeof pre - 1);
                refuse(f, key, why);
            }
        }
    }
}

static void read_hide(struct xbox_touch_config *c)
{
    const recomp_cfg *f = enhance_cfg_lookup("touch.hide");
    size_t n;
    char err[160];
    if (!f)
        return;
    if (recomp_cfg_type_of(f, "touch.hide") != RCFG_ARRAY) {
        refuse(f, "touch.hide", "want an array of control names");
        return;
    }
    n = recomp_cfg_array_len(f, "touch.hide");
    for (size_t i = 0; i < n; i++) {
        const char *name = recomp_cfg_array_string(f, "touch.hide", i, NULL);
        if (!name || xbox_TouchParseHide(c, name, err, sizeof err) < 0)
            refuse(f, "touch.hide", name ? err : "want control names (strings)");
    }
}

static void arm(void)
{
    if (!s_cfg.enabled || nv2a_overlay_layer_armed(NV2A_OVL_TOUCH))
        return;
    /* 1080 lines, as the other arms: the atlas follows the display. */
    if (nv2a_overlay_arm(1u << NV2A_OVL_TOUCH, 1080) < 0)
        fprintf(stderr, LOGP "the overlay did not arm; the controller notice stays\n");
}

void enhance_touch_start(void)
{
    double v;
    int clamped, moved = 0, hidden = 0;

    xbox_TouchConfigDefaults(&s_cfg);
    s_have = 1;
    s_cfg.mode = enhance_cfg_choice("touch.controls", k_controls, XBOX_TOUCH_MODE_AUTO);
    s_cfg.enabled = xbox_TouchModeResolve(s_cfg.mode);
    v = enhance_cfg_float("touch.opacity", XBOX_TOUCH_OPACITY_DEF);
    s_cfg.opacity = xbox_TouchClampOpacity(v, &clamped);
    if (clamped)
        fprintf(stderr, LOGP "touch.opacity=%g held to %g (0.1..1.0)\n", v, s_cfg.opacity);
    v = enhance_cfg_float("touch.scale", XBOX_TOUCH_SCALE_DEF);
    s_cfg.scale = xbox_TouchClampScale(v, &clamped);
    if (clamped)
        fprintf(stderr, LOGP "touch.scale=%g held to %g (0.5..2.0)\n", v, s_cfg.scale);
    read_hide(&s_cfg);
    for (int t = 0; t < XBOX_TOUCH_COUNT; t++)
        moved += read_place(&s_cfg, t);
    unknown_places();
    enhance_cfg_mark_read_prefix("touch.layout");
    for (int t = 0; t < XBOX_TOUCH_TARGETS; t++)
        hidden += (s_cfg.hidden >> t) & 1u;
    xbox_TouchSetMenuFn(menu_button);
    arm();
    xbox_TouchSetConfig(&s_cfg);
    /* Said when on or set, so a desktop's stock start line stays as it was. */
    if (s_cfg.enabled || enhance_cfg_source_of("touch.controls") != ENHANCE_SRC_DEFAULT)
        fprintf(stderr, LOGP "touch.controls=%s (%s): opacity %.2f, scale %.2f, %d hidden,"
                " %d moved\n", xbox_TouchModeName(s_cfg.mode), s_cfg.enabled ? "on" : "off",
                s_cfg.opacity, s_cfg.scale, hidden, moved);
}

void enhance_touch_set(const char *key, const char *value)
{
    int clamped;
    if (!key || !value)
        return;
    have();
    if (!strcmp(key, "touch.controls")) {
        int m = xbox_TouchModeFromName(value);
        if (m < 0)
            return;
        s_cfg.mode = m;
        s_cfg.enabled = xbox_TouchModeResolve(m);
        /* On from the menu: the menu runs, so the atlas has the symbols. */
        arm();
    } else if (!strcmp(key, "touch.opacity")) {
        s_cfg.opacity = xbox_TouchClampOpacity(atof(value), &clamped);
    } else if (!strcmp(key, "touch.scale")) {
        s_cfg.scale = xbox_TouchClampScale(atof(value), &clamped);
    } else {
        return;
    }
    xbox_TouchSetConfig(&s_cfg);
}

void enhance_touch_set_tilt(int on)
{
    have();
    if (s_cfg.tilt == !!on)
        return;
    s_cfg.tilt = !!on;
    xbox_TouchSetConfig(&s_cfg);
}

const char *enhance_touch_get(const char *key, char *buf, size_t n)
{
    if (!key)
        return NULL;
    have();
    if (!strcmp(key, "touch.controls"))
        snprintf(buf, n, "%s", xbox_TouchModeName(s_cfg.mode));
    else if (!strcmp(key, "touch.opacity"))
        snprintf(buf, n, "%g", (double)s_cfg.opacity);
    else if (!strcmp(key, "touch.scale"))
        snprintf(buf, n, "%g", (double)s_cfg.scale);
    else
        return NULL;
    return buf;
}
