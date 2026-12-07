/*
 * enhance_tilt test: see CMakeLists.txt. Built twice; TILT_TEST_PHONE is
 * the phone's build.
 */
#include "enhance_tilt.h"
#include "enhance_cfg.h"
#include "tilt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ── the config store, faked: key=value pairs ────────────────────────── */

static const char *s_keys[16], *s_vals[16];
static int s_n;

static void keys(const char *const *kv)
{
    for (s_n = 0; kv[2 * s_n]; s_n++) {
        s_keys[s_n] = kv[2 * s_n];
        s_vals[s_n] = kv[2 * s_n + 1];
    }
}

static const char *val(const char *key)
{
    for (int i = 0; i < s_n; i++)
        if (!strcmp(s_keys[i], key))
            return s_vals[i];
    return NULL;
}

int enhance_cfg_choice(const char *key, const char *const *choices, int def)
{
    const char *v = val(key);
    for (int i = 0; v && choices[i]; i++)
        if (!strcmp(v, choices[i]))
            return i;
    return def;
}

double enhance_cfg_float(const char *key, double def)
{
    const char *v = val(key);
    return v ? atof(v) : def;
}

int enhance_cfg_bool(const char *key, int def)
{
    const char *v = val(key);
    return v ? !strcmp(v, "true") : def;
}

/* What enhance_tilt reaches outside: the touch controls' flag and button,
 * and the input core's hook. */
static int s_touch_tilt = -1;
void enhance_touch_set_tilt(int on);
void enhance_touch_set_tilt(int on) { s_touch_tilt = on; }
void xbox_TouchSetTiltFn(void (*fn)(void));
void xbox_TouchSetTiltFn(void (*fn)(void)) { (void)fn; }
void xbox_InputSetTiltFilter(xbox_input_tilt_fn fn) { (void)fn; }

static const char *get(const char *key)
{
    static char buf[32];
    return enhance_tilt_get(key, buf, sizeof buf);
}

int main(void)
{
#ifdef TILT_TEST_PHONE
    const int phone = 1;
#else
    const int phone = 0;
#endif
    const struct xbox_tilt_config *c;

    /* The game's opt-in and the player's switch. */
    keys((const char *const[]){ "tilt.axis", "left_x", "tilt.enabled", "true", NULL });
    enhance_tilt_start();
    c = xbox_TiltConfig();
    CHECK(c && c->axis == XBOX_TILT_AXIS_LEFT_X, "the axis");
    CHECK(c->enabled == phone && xbox_TiltOn() == phone && s_touch_tilt == phone,
          "enabled only on a phone: %d", c->enabled);
    CHECK(!strcmp(get("tilt.enabled"), phone ? "true" : "false"), "get: %s",
          get("tilt.enabled"));
    /* The menu cannot turn it on on a desktop either. */
    enhance_tilt_set("tilt.enabled", "false");
    enhance_tilt_set("tilt.enabled", "true");
    CHECK(xbox_TiltOn() == phone, "the menu's switch: %d", xbox_TiltOn());

    /* No opt-in: off whatever the player says. */
    keys((const char *const[]){ "tilt.enabled", "true", NULL });
    enhance_tilt_start();
    CHECK(!xbox_TiltOn() && xbox_TiltConfig()->axis == XBOX_TILT_AXIS_NONE, "no axis: off");

    /* The clamps at start. */
    keys((const char *const[]){ "tilt.axis", "left_x", "tilt.range", "200", "tilt.dead_zone",
                                "-3", "tilt.smoothing", "1.5", NULL });
    enhance_tilt_start();
    c = xbox_TiltConfig();
    CHECK(c->range == 90 && c->dead_zone == 0 && c->smoothing == 1, "held: %g %g %g",
          (double)c->range, (double)c->dead_zone, (double)c->smoothing);
    keys((const char *const[]){ "tilt.axis", "left_x", "tilt.range", "12", "tilt.dead_zone",
                                "9", NULL });
    enhance_tilt_start();
    c = xbox_TiltConfig();
    CHECK(c->range == 12 && c->dead_zone == 7, "the dead zone 5 under the range: %g",
          (double)c->dead_zone);

    /* The menu: a new range holds the dead zone under it again. */
    keys((const char *const[]){ "tilt.axis", "left_x", "tilt.dead_zone", "10", NULL });
    enhance_tilt_start();
    CHECK(xbox_TiltConfig()->dead_zone == 10, "dead zone 10 at range 30");
    enhance_tilt_set("tilt.range", "10");
    c = xbox_TiltConfig();
    CHECK(c->range == 10 && c->dead_zone == 5, "range 10: the dead zone re-held to %g",
          (double)c->dead_zone);
    CHECK(!strcmp(get("tilt.dead_zone"), "5") && !strcmp(get("tilt.range"), "10"),
          "get after: %s %s", get("tilt.dead_zone"), get("tilt.range"));
    enhance_tilt_set("tilt.range", "300");
    CHECK(xbox_TiltConfig()->range == 90, "the menu's range held too");
    enhance_tilt_set("tilt.dead_zone", "50");
    CHECK(xbox_TiltConfig()->dead_zone == 10, "the menu's dead zone held");
    enhance_tilt_set("tilt.invert", "true");
    CHECK(xbox_TiltConfig()->invert && !strcmp(get("tilt.invert"), "true"), "invert");
    CHECK(get("tilt.axis") == NULL && get("nope") == NULL, "not the menu's keys");

    xbox_TiltReset();
    printf("enhance_tilt (%s): %d checks, %d failed\n", phone ? "phone" : "desktop", g_checks,
           g_fail);
    return g_fail ? 1 : 0;
}
