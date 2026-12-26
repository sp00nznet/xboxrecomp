/*
 * enhance_tilt.c - [tilt] into tilt steering (enhance_tilt.h; openspec
 * tilt-steering D4, D7, D9).
 *
 * The config is built once at init and published to src/input (tilt.h);
 * the menu's rows build it again and publish it. Nothing here runs per
 * frame.
 */
#include "enhance_tilt.h"
#include "enhance_cfg.h"
#include "enhance_touch.h"
#include "host_mobile.h"
#include "tilt.h"
#include "touch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOGP "[TILT] "

static const char *const k_axes[] = { "none", "left_x", "left_y", "right_x", "right_y", NULL };

/* The config in force: the one writer is the init thread, then the menu's
 * (under its lock); src/input keeps its own published copy. */
static struct xbox_tilt_config s_cfg;
static int s_have;

static void have(void)
{
    if (!s_have) {
        xbox_TiltConfigDefaults(&s_cfg);
        s_have = 1;
    }
}

/* Only a phone or a tablet has the sensors (D7): elsewhere tilt stays off
 * whatever the keys say. tests/enhance_tilt builds a phone's view too. */
#ifndef ENHANCE_TILT_HOST_CAN
#define ENHANCE_TILT_HOST_CAN XBOX_HOST_MOBILE
#endif
static int host_can(void)
{
    return ENHANCE_TILT_HOST_CAN;
}

static void publish(void)
{
    xbox_TiltSetConfig(&s_cfg);
    enhance_touch_set_tilt(xbox_TiltOn());
}

static void held(const char *key, double v, double got, const char *range)
{
    fprintf(stderr, LOGP "%s=%g held to %g (%s)\n", key, v, got, range);
}

void enhance_tilt_start(void)
{
    double v;
    int clamped, want;

    xbox_TiltConfigDefaults(&s_cfg);
    s_have = 1;
    s_cfg.axis = enhance_cfg_choice("tilt.axis", k_axes, XBOX_TILT_AXIS_NONE);
    v = enhance_cfg_float("tilt.range", XBOX_TILT_RANGE_DEF);
    s_cfg.range = xbox_TiltClampRange(v, &clamped);
    if (clamped)
        held("tilt.range", v, s_cfg.range, "10..90");
    v = enhance_cfg_float("tilt.dead_zone", XBOX_TILT_DEAD_DEF);
    s_cfg.dead_zone = xbox_TiltClampDeadZone(v, s_cfg.range, &clamped);
    if (clamped)
        held("tilt.dead_zone", v, s_cfg.dead_zone, "0..10, 5 under tilt.range");
    v = enhance_cfg_float("tilt.smoothing", XBOX_TILT_SMOOTH_DEF);
    s_cfg.smoothing = xbox_TiltClampSmoothing(v, &clamped);
    if (clamped)
        held("tilt.smoothing", v, s_cfg.smoothing, "0..1");
    s_cfg.invert = enhance_cfg_bool("tilt.invert", 0);
    want = enhance_cfg_bool("tilt.enabled", 0);
    s_cfg.enabled = want && host_can() && s_cfg.axis != XBOX_TILT_AXIS_NONE;
    xbox_TouchSetTiltFn(xbox_TiltRecentre);
    publish();
    /* A line only on a phone, for a game that opted in, or for a player
     * who asked: a desktop log stays as it was, opt-in or not. */
    if (host_can() && s_cfg.axis != XBOX_TILT_AXIS_NONE)
        fprintf(stderr, LOGP "tilt.axis=%s tilt.enabled=%s: range %g, dead zone %g, smoothing"
                " %.2f%s\n", xbox_TiltAxisName(s_cfg.axis), s_cfg.enabled ? "on" : "off",
                (double)s_cfg.range, (double)s_cfg.dead_zone, (double)s_cfg.smoothing,
                s_cfg.invert ? ", inverted" : "");
    if (want && !s_cfg.enabled)
        fprintf(stderr, LOGP "tilt.enabled ignored: %s\n",
                s_cfg.axis == XBOX_TILT_AXIS_NONE ? "this game sets no tilt.axis"
                                                  : "no motion sensors on this host");
}

static int truthy(const char *v)
{
    return !strcmp(v, "true") || !strcmp(v, "on") || !strcmp(v, "1") || !strcmp(v, "yes");
}

void enhance_tilt_set(const char *key, const char *value)
{
    int clamped;
    if (!key)
        return;
    have();
    if (!strcmp(key, "tilt.recentre")) {
        xbox_TiltRecentre();
        return;
    }
    if (!value)
        return;
    if (!strcmp(key, "tilt.enabled")) {
        s_cfg.enabled = truthy(value) && host_can() && s_cfg.axis != XBOX_TILT_AXIS_NONE;
    } else if (!strcmp(key, "tilt.range")) {
        s_cfg.range = xbox_TiltClampRange(atof(value), &clamped);
        s_cfg.dead_zone = xbox_TiltClampDeadZone(s_cfg.dead_zone, s_cfg.range, &clamped);
    } else if (!strcmp(key, "tilt.dead_zone")) {
        s_cfg.dead_zone = xbox_TiltClampDeadZone(atof(value), s_cfg.range, &clamped);
    } else if (!strcmp(key, "tilt.smoothing")) {
        s_cfg.smoothing = xbox_TiltClampSmoothing(atof(value), &clamped);
    } else if (!strcmp(key, "tilt.invert")) {
        s_cfg.invert = truthy(value);
    } else {
        return;
    }
    publish();
}

const char *enhance_tilt_get(const char *key, char *buf, size_t n)
{
    if (!key)
        return NULL;
    have();
    if (!strcmp(key, "tilt.enabled"))
        snprintf(buf, n, "%s", s_cfg.enabled ? "true" : "false");
    else if (!strcmp(key, "tilt.range"))
        snprintf(buf, n, "%g", (double)s_cfg.range);
    else if (!strcmp(key, "tilt.dead_zone"))
        snprintf(buf, n, "%g", (double)s_cfg.dead_zone);
    else if (!strcmp(key, "tilt.smoothing"))
        snprintf(buf, n, "%g", (double)s_cfg.smoothing);
    else if (!strcmp(key, "tilt.invert"))
        snprintf(buf, n, "%s", s_cfg.invert ? "true" : "false");
    else
        return NULL;
    return buf;
}
