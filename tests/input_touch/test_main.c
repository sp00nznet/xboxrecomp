/*
 * input_touch test: see CMakeLists.txt.
 *
 * The expected values are written from the spec (the touch-controls
 * design, D3 to D7, D11), not read back from touch.c's tables.
 */
#include "touch.h"
#include "touch_edit.h"
#include "touch_layout.h"
#include "tilt.h"
#include "pad_map.h"
#include "pointer.h"
#include "input_backend.h"
#include "host_pad.h"
#include "recomp_env.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

/* The reference safe areas, in points (D11): the iPad Pro 13" and the
 * iPhone 17 Pro in landscape, less their notch and home indicator, and a
 * 4:3 and a 16:9 window. */
static const struct { const char *name; float w, h; } k_areas[] = {
    { "iPad Pro 13", 1376, 1012 },
    { "iPhone 17 Pro", 750, 381 },
    { "4:3 window", 1024, 768 },
    { "16:9 window", 1280, 720 },
};

/* Tilt steering on too, so every control is drawn (tilt_centre shows only
 * then; test_tilt_centre checks it off). */
static void on_config(struct xbox_touch_config *c)
{
    xbox_TouchConfigDefaults(c);
    c->mode = XBOX_TOUCH_MODE_ON;
    c->enabled = 1;
    c->tilt = 1;
}

/* The layout is a list (touch-layout-editor D2): an old target's item, or
 * a blank one (not shown, at the origin) when the list has none, as a
 * hidden control was before. */
static const struct xbox_touch_item *LT(const struct xbox_touch_layout *l, int target)
{
    static const struct xbox_touch_item none = { 0, 0, 0, 0, 0, -1, -1, -1, 0 };
    int i = xbox_TouchLayoutItemOf(l, target);
    return i >= 0 ? &l->it[i] : &none;
}

/* A drawn item's old target. */
#define DT(d) xbox_TouchInputTarget((d)->input)

/* The old target under (x, y), -1 for none. */
static int HT(const struct xbox_touch_layout *l, float x, float y)
{
    int i = xbox_TouchHit(l, x, y);
    return i >= 0 ? l->it[i].target : -1;
}

/* ── 1. layout ───────────────────────────────────────────────────────── */

static void test_layout_defaults(void)
{
    struct xbox_touch_config c;
    struct xbox_touch_layout l;
    on_config(&c);
    for (unsigned a = 0; a < sizeof k_areas / sizeof k_areas[0]; a++) {
        const float sx = 40, sy = 10, w = k_areas[a].w, h = k_areas[a].h;
        xbox_TouchLayoutResolve(&c, sx, sy, w, h, &l);
        for (int t = 0; t < XBOX_TOUCH_COUNT; t++) {
            const struct xbox_touch_item *i = LT(&l, t);
            CHECK(i->shown, "%s: %s hidden by default", k_areas[a].name, xbox_TouchTargetName(t));
            CHECK(i->x - i->r >= sx - 0.01f && i->x + i->r <= sx + w + 0.01f
                      && i->y - i->r >= sy - 0.01f && i->y + i->r <= sy + h + 0.01f,
                  "%s: %s at (%.1f, %.1f) r %.1f leaves the safe area", k_areas[a].name,
                  xbox_TouchTargetName(t), i->x, i->y, i->r);
            for (int u = t + 1; u < XBOX_TOUCH_COUNT; u++) {
                const struct xbox_touch_item *j = LT(&l, u);
                float d = hypotf(i->x - j->x, i->y - j->y);
                CHECK(d >= i->r + j->r, "%s: %s and %s overlap (%.1f apart, radii %.1f + %.1f)",
                      k_areas[a].name, xbox_TouchTargetName(t), xbox_TouchTargetName(u), d,
                      i->r, j->r);
            }
        }
        /* The face buttons sit inside their cluster and apart. */
        for (int t = XBOX_TOUCH_A; t <= XBOX_TOUCH_Y; t++) {
            const struct xbox_touch_item *i = LT(&l, t), *f = LT(&l, XBOX_TOUCH_FACE);
            CHECK(hypotf(i->x - f->x, i->y - f->y) + i->r <= f->r + 0.01f,
                  "%s: %s outside the face cluster", k_areas[a].name, xbox_TouchTargetName(t));
            for (int u = t + 1; u <= XBOX_TOUCH_Y; u++)
                CHECK(hypotf(i->x - (*LT(&l, u)).x, i->y - (*LT(&l, u)).y) >= i->r + (*LT(&l, u)).r,
                      "%s: %s and %s overlap", k_areas[a].name, xbox_TouchTargetName(t),
                      xbox_TouchTargetName(u));
        }
    }
    /* Y at the top, B right, X left, A at the bottom. */
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 700, &l);
    CHECK((*LT(&l, XBOX_TOUCH_Y)).y < (*LT(&l, XBOX_TOUCH_A)).y && (*LT(&l, XBOX_TOUCH_X)).x < (*LT(&l, XBOX_TOUCH_B)).x
              && fabsf((*LT(&l, XBOX_TOUCH_A)).x - (*LT(&l, XBOX_TOUCH_FACE)).x) < 0.01f,
          "face diamond");
    CHECK(fabsf((*LT(&l, XBOX_TOUCH_FACE)).r - 85.0f) < 0.01f, "face size %.2f",
          (*LT(&l, XBOX_TOUCH_FACE)).r);
}

static void test_layout_overrides(void)
{
    struct xbox_touch_config c, keep;
    struct xbox_touch_layout l;
    char err[160];
    double v[3];
    float lim;

    on_config(&c);
    v[0] = 0.5; v[1] = 0.25;
    CHECK(xbox_TouchParsePlace(&c.layout, "face", v, 2, err, sizeof err) == 0, "move: %s", err);
    v[0] = 0.2; v[1] = 0.5; v[2] = 200;
    CHECK(xbox_TouchParsePlace(&c.layout, "left_stick", v, 3, err, sizeof err) == 0, "resize: %s", err);
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    CHECK(fabsf((*LT(&l, XBOX_TOUCH_FACE)).x - 500) < 0.01f && fabsf((*LT(&l, XBOX_TOUCH_FACE)).y - 200) < 0.01f,
          "moved face at (%.1f, %.1f)", (*LT(&l, XBOX_TOUCH_FACE)).x, (*LT(&l, XBOX_TOUCH_FACE)).y);
    CHECK(fabsf((*LT(&l, XBOX_TOUCH_FACE)).r - 85) < 0.01f, "move kept the size");
    CHECK(fabsf((*LT(&l, XBOX_TOUCH_LEFT_STICK)).r - 100) < 0.01f
              && fabsf((*LT(&l, XBOX_TOUCH_LEFT_STICK)).x - 200) < 0.01f,
          "resized stick r %.1f x %.1f", (*LT(&l, XBOX_TOUCH_LEFT_STICK)).r, (*LT(&l, XBOX_TOUCH_LEFT_STICK)).x);
    /* The centre is held so the control stays inside: 0,0 is a corner. */
    v[0] = 0; v[1] = 0;
    xbox_TouchParsePlace(&c.layout, "start", v, 2, err, sizeof err);
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    CHECK(fabsf((*LT(&l, XBOX_TOUCH_START)).x - 24) < 0.01f && fabsf((*LT(&l, XBOX_TOUCH_START)).y - 24) < 0.01f,
          "corner start at (%.1f, %.1f)", (*LT(&l, XBOX_TOUCH_START)).x, (*LT(&l, XBOX_TOUCH_START)).y);

    /* Refusals: each leaves the config as it was. */
    keep = c;
    v[0] = 0.5; v[1] = 0.5; v[2] = 100;
    err[0] = 0;
    CHECK(xbox_TouchParsePlace(&c.layout, "left_stik", v, 2, err, sizeof err) < 0 && err[0],
          "unknown control accepted");
    CHECK(xbox_TouchParsePlace(&c.layout, "a", v, 2, err, sizeof err) < 0, "a face button is no control to move");
    CHECK(xbox_TouchParsePlace(&c.layout, "dpad", v, 1, err, sizeof err) < 0, "one number accepted");
    CHECK(xbox_TouchParsePlace(&c.layout, "dpad", v, 4, err, sizeof err) < 0, "four numbers accepted");
    v[0] = 1.5;
    CHECK(xbox_TouchParsePlace(&c.layout, "dpad", v, 2, err, sizeof err) < 0, "x 1.5 accepted");
    v[0] = 0.5; v[1] = -0.1;
    CHECK(xbox_TouchParsePlace(&c.layout, "dpad", v, 2, err, sizeof err) < 0, "y -0.1 accepted");
    v[1] = 0.5; v[2] = 10;
    CHECK(xbox_TouchParsePlace(&c.layout, "dpad", v, 3, err, sizeof err) < 0, "size 10 accepted");
    v[2] = 500;
    CHECK(xbox_TouchParsePlace(&c.layout, "dpad", v, 3, err, sizeof err) < 0, "size 500 accepted");
    CHECK(xbox_TouchParseHide(&c.layout, "turbo", err, sizeof err) < 0, "hide turbo accepted");
    /* The menu button is the touch player's way into the menu. */
    CHECK(xbox_TouchParseHide(&c.layout, "menu", err, sizeof err) < 0, "hide menu accepted");
    CHECK(!memcmp(&c, &keep, sizeof c), "a refusal changed the config");

    /* Hide: a control, one face button, the whole cluster. */
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    {
        float bx = LT(&l, XBOX_TOUCH_BLACK)->x, by = LT(&l, XBOX_TOUCH_BLACK)->y;
        CHECK(HT(&l, bx, by) == XBOX_TOUCH_BLACK, "black before its hide");
        CHECK(xbox_TouchParseHide(&c.layout, "black", err, sizeof err) == 0, "hide black");
        xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
        CHECK(HT(&l, bx, by) < 0, "a hidden control takes a finger");
    }
    CHECK(xbox_TouchParseHide(&c.layout, "x", err, sizeof err) == 0, "hide x");
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    CHECK(!(*LT(&l, XBOX_TOUCH_BLACK)).shown && (*LT(&l, XBOX_TOUCH_WHITE)).shown, "black hidden alone");
    CHECK(!(*LT(&l, XBOX_TOUCH_X)).shown && (*LT(&l, XBOX_TOUCH_A)).shown && (*LT(&l, XBOX_TOUCH_Y)).shown,
          "x hidden alone");
    CHECK(HT(&l, (*LT(&l, XBOX_TOUCH_BLACK)).x, (*LT(&l, XBOX_TOUCH_BLACK)).y) < 0,
          "a hidden control takes a finger");
    xbox_TouchParseHide(&c.layout, "face", err, sizeof err);
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    for (int t = XBOX_TOUCH_A; t <= XBOX_TOUCH_Y; t++)
        CHECK(!(*LT(&l, t)).shown, "face hidden, %s shown", xbox_TouchTargetName(t));

    /* Scale, and its clamp to 0.45 of the shorter side. */
    on_config(&c);
    c.scale = 0.5f;
    xbox_TouchLayoutResolve(&c, 0, 0, 1376, 1012, &l);
    CHECK(fabsf((*LT(&l, XBOX_TOUCH_LEFT_STICK)).r - 37.5f) < 0.01f, "scale 0.5: r %.2f",
          (*LT(&l, XBOX_TOUCH_LEFT_STICK)).r);
    c.scale = 2.0f;
    xbox_TouchLayoutResolve(&c, 0, 0, 750, 381, &l);
    lim = 381 * 0.45f * 0.5f;
    CHECK(fabsf((*LT(&l, XBOX_TOUCH_LEFT_STICK)).r - lim) < 0.01f, "scale clamp: r %.2f, want %.2f",
          (*LT(&l, XBOX_TOUCH_LEFT_STICK)).r, lim);
    {
        int clamped;
        CHECK(xbox_TouchClampOpacity(5, &clamped) == 1.0f && clamped, "opacity 5");
        CHECK(xbox_TouchClampOpacity(0.05, &clamped) == 0.1f && clamped, "opacity 0.05");
        CHECK(xbox_TouchClampOpacity(0.5, &clamped) == 0.5f && !clamped, "opacity 0.5");
        CHECK(xbox_TouchClampScale(3, &clamped) == 2.0f && clamped, "scale 3");
        CHECK(xbox_TouchClampScale(0.75, &clamped) == 0.75f && !clamped, "scale 0.75");
    }
    CHECK(xbox_TouchModeFromName("auto") == XBOX_TOUCH_MODE_AUTO
              && xbox_TouchModeFromName("on") == XBOX_TOUCH_MODE_ON
              && xbox_TouchModeFromName("off") == XBOX_TOUCH_MODE_OFF
              && xbox_TouchModeFromName("yes") < 0,
          "mode names");
    CHECK(xbox_TouchModeResolve(XBOX_TOUCH_MODE_ON) && !xbox_TouchModeResolve(XBOX_TOUCH_MODE_OFF),
          "on and off resolve");
#if defined(__ANDROID__)
    CHECK(xbox_TouchModeResolve(XBOX_TOUCH_MODE_AUTO), "auto off on Android");
#else
    /* Every host the ctests run on is a desktop: auto is off. */
    CHECK(!xbox_TouchModeResolve(XBOX_TOUCH_MODE_AUTO), "auto on on a desktop");
#endif
}

/* ── 2. hit tests and the math ───────────────────────────────────────── */

static void test_hits(void)
{
    struct xbox_touch_config c;
    struct xbox_touch_layout l;
    const struct xbox_touch_item *a, *b, *ls;
    on_config(&c);
    xbox_TouchLayoutResolve(&c, 0, 0, 750, 381, &l);
    a = LT(&l, XBOX_TOUCH_A);
    b = LT(&l, XBOX_TOUCH_B);
    ls = LT(&l, XBOX_TOUCH_LEFT_STICK);
    CHECK(HT(&l, a->x, a->y) == XBOX_TOUCH_A, "A at its centre");
    CHECK(HT(&l, a->x + a->r * 1.2f, a->y + a->r * 0.3f) != XBOX_TOUCH_FACE,
          "the cluster itself is a target");
    /* The zones: 1.25 the drawn circle, a stick's 1.5. */
    CHECK(HT(&l, ls->x + ls->r * 1.45f, ls->y) == XBOX_TOUCH_LEFT_STICK,
          "the stick's zone stops short of 1.5");
    CHECK(HT(&l, ls->x, ls->y - ls->r * 1.55f) != XBOX_TOUCH_LEFT_STICK,
          "the stick's zone reaches past 1.5");
    {
        const struct xbox_touch_item *st = LT(&l, XBOX_TOUCH_START);
        CHECK(HT(&l, st->x, st->y + st->r * 1.2f) == XBOX_TOUCH_START,
              "start's zone at 1.2");
        CHECK(HT(&l, st->x, st->y + st->r * 1.3f) < 0, "start's zone at 1.3");
    }
    /* The nearest centre in units of its zone: just off A towards B. */
    CHECK(HT(&l, a->x + (b->x - a->x) * 0.45f, a->y + (b->y - a->y) * 0.45f)
              == XBOX_TOUCH_A,
          "nearer A");
    CHECK(HT(&l, a->x + (b->x - a->x) * 0.55f, a->y + (b->y - a->y) * 0.55f)
              == XBOX_TOUCH_B,
          "nearer B");
    CHECK(HT(&l, 375, 200) < 0, "the middle of the screen is a control");
}

static void test_math(void)
{
    int16_t x, y;
    xbox_TouchStick(0, 0, 100, &x, &y);
    CHECK(x == 0 && y == 0, "centre (%d, %d)", x, y);
    xbox_TouchStick(0.07f * 85, 0, 100, &x, &y);
    CHECK(x == 0 && y == 0, "inside the deadzone (%d, %d)", x, y);
    xbox_TouchStick(0.5f * 85, 0, 100, &x, &y);
    {
        int want = (int)(32767.0f * (0.5f - 0.08f) / 0.92f + 0.5f);
        CHECK(abs(x - want) <= 1 && y == 0, "half travel %d, want %d", x, want);
    }
    xbox_TouchStick(85, 0, 100, &x, &y);
    CHECK(x == 32767 && y == 0, "full travel at 0.85 r: (%d, %d)", x, y);
    xbox_TouchStick(500, 0, 100, &x, &y);
    CHECK(x == 32767 && y == 0, "clamped (%d, %d)", x, y);
    xbox_TouchStick(0, -85, 100, &x, &y);
    CHECK(x == 0 && y == 32767, "finger up is Y up (%d, %d)", x, y);
    xbox_TouchStick(-85, 85, 100, &x, &y);
    CHECK(abs(x + 23170) <= 2 && abs(y + 23170) <= 2, "down-left diagonal (%d, %d)", x, y);

    CHECK(xbox_TouchDpad(0, 0, 60) == 0, "dpad centre");
    CHECK(xbox_TouchDpad(10, 10, 60) == 0, "dpad dead centre (0.25 r)");
    CHECK(xbox_TouchDpad(0, -50, 60) == XBOX_GAMEPAD_DPAD_UP, "up");
    CHECK(xbox_TouchDpad(0, 50, 60) == XBOX_GAMEPAD_DPAD_DOWN, "down");
    CHECK(xbox_TouchDpad(-50, 0, 60) == XBOX_GAMEPAD_DPAD_LEFT, "left");
    CHECK(xbox_TouchDpad(50, 0, 60) == XBOX_GAMEPAD_DPAD_RIGHT, "right");
    CHECK(xbox_TouchDpad(40, -40, 60) == (XBOX_GAMEPAD_DPAD_UP | XBOX_GAMEPAD_DPAD_RIGHT),
          "up-right");
    CHECK(xbox_TouchDpad(-40, 40, 60) == (XBOX_GAMEPAD_DPAD_DOWN | XBOX_GAMEPAD_DPAD_LEFT),
          "down-left");
    /* 20 degrees off right is still right; 25 is the diagonal. */
    CHECK(xbox_TouchDpad(50 * cosf(0.349f), -50 * sinf(0.349f), 60) == XBOX_GAMEPAD_DPAD_RIGHT,
          "20 degrees");
    CHECK(xbox_TouchDpad(50 * cosf(0.436f), -50 * sinf(0.436f), 60)
              == (XBOX_GAMEPAD_DPAD_RIGHT | XBOX_GAMEPAD_DPAD_UP),
          "25 degrees");
}

/* ── 3. fingers on the live model ────────────────────────────────────── */

static int s_menu_calls;
static void menu_fn(void) { s_menu_calls++; }

static struct xbox_touch_inputs inputs(void)
{
    struct xbox_touch_inputs in;
    memset(&in, 0, sizeof in);
    in.enabled = 1;
    in.polled_ms = 1;
    return in;
}

/* The controls on, shown, at the iPhone's safe area and density 3. */
static void shown(void)
{
    struct xbox_touch_config c;
    struct xbox_touch_inputs in = inputs();
    xbox_TouchReset();
    on_config(&c);
    xbox_TouchSetConfig(&c);
    xbox_TouchSetMenuFn(menu_fn);
    xbox_TouchSetSafeArea(0, 0, 750, 381, 3);
    CHECK(xbox_TouchStep(&in, 5000) == XBOX_TOUCH_VIS_SHOWN, "not shown");
}

static const struct xbox_touch_item *item(int t)
{
    return LT(xbox_TouchLayout(), t);
}

static void test_fingers(void)
{
    XBOX_GAMEPAD g;
    const struct xbox_touch_item *a, *b, *ls, *rs, *rst;

    shown();
    a = item(XBOX_TOUCH_A);
    b = item(XBOX_TOUCH_B);
    ls = item(XBOX_TOUCH_LEFT_STICK);
    rs = item(XBOX_TOUCH_RIGHT_STICK);
    rst = item(XBOX_TOUCH_RIGHT_STICK);
    /* Capture holds when the finger leaves the zone. */
    xbox_TouchFingerDown(1, a->x, a->y);
    xbox_TouchFingerMove(1, 375, 200);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 255, "A let go outside its zone");
    xbox_TouchFingerUp(1, 375, 200);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 0, "A held after the lift");
    /* A slides to B; A does not slide onto a stick. */
    xbox_TouchFingerDown(2, a->x, a->y);
    xbox_TouchFingerMove(2, b->x, b->y);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_B] == 255 && g.bAnalogButtons[XBOX_BUTTON_A] == 0,
          "A did not slide to B");
    xbox_TouchFingerMove(2, rst->x, rst->y);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_B] == 255 && g.sThumbRX == 0 && g.sThumbRY == 0,
          "B slid onto the stick");
    xbox_TouchFingerUp(2, rst->x, rst->y);
    /* A stick finger never becomes a button. */
    xbox_TouchFingerDown(3, ls->x, ls->y);
    xbox_TouchFingerMove(3, a->x, a->y);
    xbox_TouchGamepad(&g);
    /* Far right and a little up: full travel, mostly X. */
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 0 && g.sThumbLX > 32000
              && hypot(g.sThumbLX, g.sThumbLY) > 32700,
          "stick finger (LX %d, LY %d)", g.sThumbLX, g.sThumbLY);
    xbox_TouchFingerUp(3, a->x, a->y);
    /* Two sticks and a button at once. */
    xbox_TouchFingerDown(4, ls->x, ls->y);
    xbox_TouchFingerMove(4, ls->x + ls->r * 0.85f, ls->y);
    xbox_TouchFingerDown(5, rs->x, rs->y);
    xbox_TouchFingerMove(5, rs->x, rs->y - rs->r);
    xbox_TouchFingerDown(6, a->x, a->y);
    xbox_TouchGamepad(&g);
    CHECK(g.sThumbLX == 32767 && g.sThumbLY == 0 && g.sThumbRX == 0 && g.sThumbRY == 32767
              && g.bAnalogButtons[XBOX_BUTTON_A] == 255,
          "two sticks and A: L(%d, %d) R(%d, %d) A %d", g.sThumbLX, g.sThumbLY, g.sThumbRX,
          g.sThumbRY, g.bAnalogButtons[XBOX_BUTTON_A]);
    /* Every other control's Duke field. */
    {
        static const struct { int t; int analog; uint16_t bit; } k[] = {
            { XBOX_TOUCH_X, XBOX_BUTTON_X, 0 }, { XBOX_TOUCH_Y, XBOX_BUTTON_Y, 0 },
            { XBOX_TOUCH_BLACK, XBOX_BUTTON_BLACK, 0 }, { XBOX_TOUCH_WHITE, XBOX_BUTTON_WHITE, 0 },
            { XBOX_TOUCH_LEFT_TRIGGER, XBOX_BUTTON_LTRIGGER, 0 },
            { XBOX_TOUCH_RIGHT_TRIGGER, XBOX_BUTTON_RTRIGGER, 0 },
            { XBOX_TOUCH_BACK, -1, XBOX_GAMEPAD_BACK }, { XBOX_TOUCH_START, -1, XBOX_GAMEPAD_START },
            { XBOX_TOUCH_LEFT_THUMB, -1, XBOX_GAMEPAD_LEFT_THUMB },
            { XBOX_TOUCH_RIGHT_THUMB, -1, XBOX_GAMEPAD_RIGHT_THUMB },
        };
        xbox_TouchReleaseAll();
        for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) {
            const struct xbox_touch_item *it = item(k[i].t);
            XBOX_GAMEPAD z;
            xbox_TouchFingerDown(10 + i, it->x, it->y);
            xbox_TouchGamepad(&g);
            memset(&z, 0, sizeof z);
            if (k[i].analog >= 0)
                z.bAnalogButtons[k[i].analog] = 255;
            else
                z.wButtons = k[i].bit;
            CHECK(!memcmp(&g, &z, sizeof g), "%s: wrong Duke state", xbox_TouchTargetName(k[i].t));
            xbox_TouchFingerUp(10 + i, it->x, it->y);
        }
    }
    /* The D-pad live: the direction follows the finger. */
    {
        const struct xbox_touch_item *d = item(XBOX_TOUCH_DPAD);
        xbox_TouchFingerDown(20, d->x, d->y - d->r * 0.8f);
        xbox_TouchGamepad(&g);
        CHECK(g.wButtons == XBOX_GAMEPAD_DPAD_UP, "dpad up 0x%x", g.wButtons);
        xbox_TouchFingerMove(20, d->x + d->r * 0.8f, d->y);
        xbox_TouchGamepad(&g);
        CHECK(g.wButtons == XBOX_GAMEPAD_DPAD_RIGHT, "dpad right 0x%x", g.wButtons);
        xbox_TouchFingerUp(20, d->x + d->r * 0.8f, d->y);
    }
    /* Ten fingers; the eleventh is ignored until one lifts. */
    xbox_TouchReleaseAll();
    for (int i = 0; i < XBOX_TOUCH_FINGERS; i++)
        xbox_TouchFingerDown(100 + (uint64_t)i, 375, 200);
    xbox_TouchFingerDown(200, a->x, a->y);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 0, "an eleventh finger pressed A");
    xbox_TouchFingerUp(100, 375, 200);
    xbox_TouchFingerDown(201, a->x, a->y);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 255, "a finger after a lift is ignored");
    xbox_TouchReleaseAll();
    xbox_TouchGamepad(&g);
    {
        XBOX_GAMEPAD z;
        memset(&z, 0, sizeof z);
        CHECK(!memcmp(&g, &z, sizeof g), "release all left a press");
    }
    /* The snapshot follows the fingers and only moves when they do. */
    {
        struct xbox_touch_snapshot s;
        uint64_t h0 = xbox_TouchSnapshot(&s), h1, h2;
        int found = 0;
        CHECK(s.shown && s.n == XBOX_TOUCH_TARGETS - 1, "snapshot %d items", s.n);
        xbox_TouchFingerDown(30, a->x, a->y);
        h1 = xbox_TouchSnapshot(&s);
        for (int i = 0; i < s.n; i++)
            if (s.it[i].input == XBOX_TOUCH_IN_A)
                found = s.it[i].pressed;
        CHECK(h1 != h0 && found, "the snapshot did not see A");
        xbox_TouchFingerMove(30, a->x + 0.01f, a->y);
        h2 = xbox_TouchSnapshot(&s);
        CHECK(h2 == h1, "a still finger moved the snapshot");
        xbox_TouchFingerUp(30, a->x, a->y);
    }
}

/* ── 4. the show/hide machine (D6) ───────────────────────────────────── */

static void test_machine(void)
{
    struct xbox_touch_machine m;
    struct xbox_touch_inputs in;
    memset(&m, 0, sizeof m);
    in = inputs();
    in.enabled = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 0) == XBOX_TOUCH_VIS_OFF, "off");
    in.enabled = 1;
    in.polled_ms = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 0) == XBOX_TOUCH_VIS_WAIT, "wait before the first read");
    in.polled_ms = 100;
    CHECK(xbox_touch_vis_step(&m, &in, 1099) == XBOX_TOUCH_VIS_WAIT, "shown inside the grace");
    CHECK(xbox_touch_vis_step(&m, &in, 1100) == XBOX_TOUCH_VIS_SHOWN, "not shown after the grace");
    /* A pad: hidden at once, back at once. */
    in.pads = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 1200) == XBOX_TOUCH_VIS_HIDDEN_PAD, "pad");
    in.pads = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 1201) == XBOX_TOUCH_VIS_SHOWN, "pad gone");
    /* A keyboard listed but silent changes nothing; a key hides. */
    in.kbd = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 1300) == XBOX_TOUCH_VIS_SHOWN, "a listed keyboard hid");
    in.key_down = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 1301) == XBOX_TOUCH_VIS_HIDDEN_KEY, "key");
    in.key_down = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 1302) == XBOX_TOUCH_VIS_HIDDEN_KEY, "key hide held");
    /* A pad over a key; the pad gone, the keyboard still counts. */
    in.pads = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 1303) == XBOX_TOUCH_VIS_HIDDEN_PAD, "pad over key");
    in.pads = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 1304) == XBOX_TOUCH_VIS_HIDDEN_KEY, "pad gone, key kept");
    /* A finger brings them back, and the keyboard counts only after its
     * next key. */
    in.finger_down = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 1305) == XBOX_TOUCH_VIS_SHOWN, "finger");
    in.finger_down = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 1306) == XBOX_TOUCH_VIS_SHOWN, "key_seen kept");
    /* The keyboard put away brings them back too. */
    in.key_down = 1;
    xbox_touch_vis_step(&m, &in, 1307);
    in.key_down = 0;
    in.kbd = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 1308) == XBOX_TOUCH_VIS_SHOWN, "keyboard gone");
    /* The menu. */
    in.menu_open = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 1400) == XBOX_TOUCH_VIS_MENU, "menu");
    in.menu_open = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 1401) == XBOX_TOUCH_VIS_SHOWN, "menu closed");
    in.menu_open = 1;
    xbox_touch_vis_step(&m, &in, 1402);
    in.pads = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 1403) == XBOX_TOUCH_VIS_HIDDEN_PAD, "pad in the menu");
    in.pads = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 1404) == XBOX_TOUCH_VIS_MENU, "pad gone in the menu");
    in.menu_open = 0;
    /* touch_test: pads and keys read 0. */
    in.test = 1;
    in.pads = 2;
    in.kbd = 1;
    in.key_down = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 1500) == XBOX_TOUCH_VIS_SHOWN, "test hid");
    in = inputs();
    /* A key during the wait: hidden by the keyboard when the wait ends. */
    memset(&m, 0, sizeof m);
    in.polled_ms = 100;
    in.kbd = 1;
    in.key_down = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 200) == XBOX_TOUCH_VIS_WAIT, "key in the wait");
    in.key_down = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 1200) == XBOX_TOUCH_VIS_HIDDEN_KEY, "after the wait");
    /* A pad at launch: never shown. */
    memset(&m, 0, sizeof m);
    in = inputs();
    in.pads = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 5000) == XBOX_TOUCH_VIS_HIDDEN_PAD, "pad at launch");
    /* Off from any state. */
    in.enabled = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 5001) == XBOX_TOUCH_VIS_OFF, "turned off");
}

/* ── 5. slot 0 through the input core (D4) ───────────────────────────── */

static uint64_t f_now = 5000;
static int f_plugged, f_calls, f_reads;
static DWORD f_packet;

static void f_init(void) {}
static DWORD f_get_raw(DWORD p, InputRaw *raw, DWORD *packet, int extras)
{
    XBOX_GAMEPAD g;
    (void)extras;
    f_calls++;
    if (p != 0 || !f_plugged)
        return ERROR_DEVICE_NOT_CONNECTED;
    memset(&g, 0, sizeof g);
    g.wButtons = XBOX_GAMEPAD_START;
    xbox_PadRawFromGamepad(&g, 0, raw);
    *packet = ++f_packet;
    return ERROR_SUCCESS;
}
static DWORD f_read_raw(DWORD p, InputRaw *raw)
{
    DWORD packet;
    f_reads++;
    return f_get_raw(p, raw, &packet, 1);
}
static DWORD f_set(DWORD p, const XBOX_VIBRATION *v) { (void)p; (void)v; return ERROR_SUCCESS; }
static int f_kb(XBOX_INPUT_STATE *s) { (void)s; return 0; }
/* One step of the touch machine run from inside a later clock read (after
 * f_step_skip more): the controls come or go in the middle of a probe. */
static const struct xbox_touch_inputs *f_step_in;
static int f_step_skip;
static uint64_t f_clock(void)
{
    const struct xbox_touch_inputs *in = f_step_in;
    if (in && f_step_skip-- <= 0) {
        f_step_in = NULL;
        xbox_TouchStep(in, f_now);
    }
    return f_now;
}

static const xbox_input_backend k_fake = { f_init, f_get_raw, f_set, f_kb, f_clock, f_read_raw,
                                           NULL, NULL };
/* input_core.c's default; never called here. */
const xbox_input_backend xbox_input_host_backend = { NULL, f_get_raw, f_set, NULL, f_clock, NULL,
                                                     NULL, NULL };

static void test_core(void)
{
    XBOX_INPUT_STATE st;
    struct xbox_host_pad host;
    struct xbox_touch_inputs in = inputs();
    InputRaw raw;
    DWORD p1, p2;
    int calls;

    /* Off: the stock path. A missing pad is asked once a second. */
    xbox_TouchReset();
    f_plugged = 0;
    xbox_InputSetBackend(&k_fake);
    xbox_InputInit();
    calls = f_calls;
    CHECK(xbox_InputGetState(0, &st) == ERROR_DEVICE_NOT_CONNECTED, "off: connected");
    CHECK(xbox_InputGetState(0, &st) == ERROR_DEVICE_NOT_CONNECTED, "off: connected");
    CHECK(f_calls == calls, "off: %d backend calls inside the backoff", f_calls - calls);
    CHECK(!xbox_InputIsConnected(0), "off: IsConnected");

    /* Shown: slot 0 is the touch pad at once. */
    shown();
    CHECK(xbox_TouchLive(0) && !xbox_TouchLive(1), "live");
    CHECK(xbox_InputIsConnected(0), "IsConnected did not follow the controls");
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS, "GetState with the controls shown");
    p1 = st.dwPacketNumber;
    xbox_TouchFingerDown(1, item(XBOX_TOUCH_A)->x, item(XBOX_TOUCH_A)->y);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS
              && st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255,
          "A did not reach GetState");
    p2 = st.dwPacketNumber;
    CHECK(p2 != p1, "the packet did not move on A");
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.dwPacketNumber == p2,
          "the packet moved with no change");
    CHECK(xbox_InputGetPadState(0, &st) == ERROR_SUCCESS
              && st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255,
          "A did not reach GetPadState");
    xbox_InputHostRaw(0, &raw);
    CHECK(raw.src[INPUT_SRC_SOUTH] == 32767, "HostRaw south %d", raw.src[INPUT_SRC_SOUTH]);
    CHECK(xbox_InputGetState(1, &st) == ERROR_DEVICE_NOT_CONNECTED, "slot 1 took the touch pad");
    xbox_TouchFingerUp(1, item(XBOX_TOUCH_A)->x, item(XBOX_TOUCH_A)->y);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS
              && st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0 && st.dwPacketNumber != p2,
          "the lift did not reach GetState");
    /* The flip tick's read. */
    xbox_TouchFingerDown(2, item(XBOX_TOUCH_START)->x, item(XBOX_TOUCH_START)->y);
    CHECK(xbox_input_backend_read_host(0, &host) == ERROR_SUCCESS && host.connected
              && (host.pad.Gamepad.wButtons & XBOX_GAMEPAD_START)
              && host.raw.src[INPUT_SRC_START] == 32767 && host.extra == 0,
          "read_host(0) did not see the touch pad");
    xbox_TouchFingerUp(2, item(XBOX_TOUCH_START)->x, item(XBOX_TOUCH_START)->y);
    /* A backend pad wins. */
    f_plugged = 1;
    xbox_TouchFingerDown(3, item(XBOX_TOUCH_A)->x, item(XBOX_TOUCH_A)->y);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.wButtons == XBOX_GAMEPAD_START
              && st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0,
          "the touch pad won over a real one");
    /* The pad hides the controls: the release is published while live,
     * then the slot goes. */
    in.pads = 1;
    f_plugged = 0;
    CHECK(xbox_TouchStep(&in, 6000) == XBOX_TOUCH_VIS_HIDDEN_PAD, "hide");
    CHECK(!xbox_TouchLive(0), "live after the hide");
    {
        InputRaw zero;
        memset(&zero, 0, sizeof zero);
        CHECK(xbox_TouchRead(&raw, NULL) == 0 && !memcmp(&raw, &zero, sizeof raw),
              "the hide left a press published");
    }
    CHECK(!xbox_InputIsConnected(0), "IsConnected after the hide");
    CHECK(xbox_InputGetState(0, &st) == ERROR_DEVICE_NOT_CONNECTED, "GetState after the hide");
    CHECK(xbox_input_backend_read_host(0, &host) == ERROR_DEVICE_NOT_CONNECTED, "read_host after");
    /* Back when the pad goes. */
    in.pads = 0;
    CHECK(xbox_TouchStep(&in, 7000) == XBOX_TOUCH_VIS_SHOWN, "back");
    CHECK(xbox_InputIsConnected(0), "IsConnected did not follow the return");

    /* The controls go while a probe runs, between its touch read and its
     * store of the probe time: the next IsConnected still asks again. */
    {
        struct xbox_touch_inputs hide = inputs();
        hide.pads = 1;
        f_now += 2000;   /* the slot's probe is due */
        /* IsConnected's own clock read, then the probe's store. */
        f_step_skip = 1;
        f_step_in = &hide;
        xbox_InputIsConnected(0);
        CHECK(f_step_in == NULL && xbox_TouchState() == XBOX_TOUCH_VIS_HIDDEN_PAD,
              "the mid-probe hide did not run");
        CHECK(!xbox_InputIsConnected(0), "IsConnected held the controls after a mid-probe hide");
        /* And back. */
        f_now += 2000;
        in.pads = 0;
        f_step_skip = 1;
        f_step_in = &in;
        xbox_InputIsConnected(0);
        CHECK(xbox_TouchState() == XBOX_TOUCH_VIS_SHOWN, "the mid-probe show did not run");
        CHECK(xbox_InputIsConnected(0), "IsConnected missed the controls after a mid-probe show");
    }
    xbox_TouchReset();
    xbox_InputSetBackend(NULL);
}

/* ── tilt_centre (openspec tilt-steering D9) ─────────────────────── */

static int s_tilt_calls;
static void tilt_fn(void) { s_tilt_calls++; }

static void test_tilt_centre(void)
{
    char err[160];
    struct xbox_touch_config c;
    struct xbox_touch_layout l;
    struct xbox_touch_snapshot snap;
    const struct xbox_touch_item *tc;
    XBOX_GAMEPAD g;

    /* Off with tilt off, the touch default. */
    xbox_TouchConfigDefaults(&c);
    CHECK(!c.tilt, "tilt off by default");
    c.enabled = 1;
    xbox_TouchLayoutResolve(&c, 0, 0, 750, 381, &l);
    CHECK(!(*LT(&l, XBOX_TOUCH_TILT_CENTRE)).shown, "tilt_centre drawn with tilt off");
    CHECK(HT(&l, (*LT(&l, XBOX_TOUCH_TILT_CENTRE)).x, (*LT(&l, XBOX_TOUCH_TILT_CENTRE)).y)
              != XBOX_TOUCH_TILT_CENTRE, "tilt_centre hit with tilt off");
    c.tilt = 1;
    xbox_TouchParseHide(&c.layout, "tilt_centre", err, sizeof err);
    xbox_TouchLayoutResolve(&c, 0, 0, 750, 381, &l);
    CHECK(!(*LT(&l, XBOX_TOUCH_TILT_CENTRE)).shown, "hide works on tilt_centre");
    CHECK(xbox_TouchTargetFromName("tilt_centre") == XBOX_TOUCH_TILT_CENTRE, "its name");

    /* On: drawn, and its lift over it re-centres. */
    shown();
    xbox_TouchSnapshot(&snap);
    CHECK(snap.n == XBOX_TOUCH_TARGETS - 1, "tilt on: %d drawn", snap.n);
    tc = item(XBOX_TOUCH_TILT_CENTRE);
    CHECK(tc->shown && tc->kind == XBOX_TOUCH_KIND_PILL, "tilt_centre shown");
    s_tilt_calls = 0;
    xbox_TouchFingerDown(1, tc->x, tc->y);
    CHECK(s_tilt_calls == 0, "re-centred on the press");
    xbox_TouchGamepad(&g);
    CHECK(!g.wButtons && !g.sThumbLX && !g.bAnalogButtons[0], "it presses nothing");
    xbox_TouchFingerUp(1, tc->x, tc->y);
    CHECK(s_tilt_calls == 0, "no function set: nothing");
    xbox_TouchSetTiltFn(tilt_fn);
    xbox_TouchFingerDown(2, tc->x, tc->y);
    xbox_TouchFingerUp(2, tc->x + 3, tc->y);
    CHECK(s_tilt_calls == 1, "the lift re-centres: %d", s_tilt_calls);
    xbox_TouchFingerDown(3, tc->x, tc->y);
    xbox_TouchFingerMove(3, 375, 300);
    xbox_TouchFingerUp(3, 375, 300);
    CHECK(s_tilt_calls == 1, "a lift away does not");
    xbox_TouchReset();

    /* Its hit zone is clear of its neighbours' at the reference area, at
     * scale 1 and 1.25, in the default layout and in AM's (White moved to
     * [0.18, 0.12, 60]), so a press near one never lands on the other. */
    for (int am = 0; am < 2; am++)
        for (int k = 0; k < 2; k++) {
            static const int k_near[] = { XBOX_TOUCH_WHITE, XBOX_TOUCH_BACK, XBOX_TOUCH_MENU,
                                          XBOX_TOUCH_LEFT_TRIGGER, XBOX_TOUCH_START };
            const double white[3] = { 0.18, 0.12, 60 };
            char err[64];
            xbox_TouchConfigDefaults(&c);
            c.enabled = 1;
            c.tilt = 1;
            c.scale = k ? 1.25f : 1.0f;
            if (am)
                xbox_TouchParsePlace(&c.layout, "white", white, 3, err, sizeof err);
            xbox_TouchLayoutResolve(&c, 0, 0, 750, 381, &l);
            tc = LT(&l, XBOX_TOUCH_TILT_CENTRE);
            for (unsigned i = 0; i < sizeof k_near / sizeof k_near[0]; i++) {
                const struct xbox_touch_item *o = LT(&l, k_near[i]);
                float d = hypotf(o->x - tc->x, o->y - tc->y);
                CHECK(d > 1.25f * (o->r + tc->r), "%s layout, scale %g: tilt_centre's zone meets"
                      " %s's (%g apart)", am ? "AM's" : "the default", (double)c.scale,
                      xbox_TouchTargetName(k_near[i]), (double)d);
            }
        }
}

/* The source the core hands tilt steering: a finger on a stick is a bit
 * of its own, even at the stick's centre, so tilt yields to it. */
static unsigned s_tilt_src = 99;
static DWORD tilt_hook(DWORD port, XBOX_GAMEPAD *g, unsigned src, uint64_t now_ms)
{
    (void)port;
    (void)g;
    (void)now_ms;
    s_tilt_src = src;
    return 0;
}

static void test_tilt_source(void)
{
    XBOX_INPUT_STATE st;
    const struct xbox_touch_item *ls, *rs;

    f_plugged = 0;
    xbox_InputSetBackend(&k_fake);
    xbox_InputInit();
    shown();
    xbox_InputSetTiltFilter(tilt_hook);
    ls = item(XBOX_TOUCH_LEFT_STICK);
    rs = item(XBOX_TOUCH_RIGHT_STICK);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && s_tilt_src == XBOX_TOUCH_SRC_LIVE,
          "no finger: %u", s_tilt_src);
    xbox_TouchFingerDown(1, ls->x, ls->y);
    xbox_InputGetState(0, &st);
    CHECK(s_tilt_src == (XBOX_TOUCH_SRC_LIVE | XBOX_TOUCH_SRC_LEFT) && st.Gamepad.sThumbLX == 0,
          "a finger at the left stick's centre: %u", s_tilt_src);
    xbox_TouchFingerDown(2, rs->x, rs->y);
    xbox_InputGetState(0, &st);
    CHECK(s_tilt_src == (XBOX_TOUCH_SRC_LIVE | XBOX_TOUCH_SRC_LEFT | XBOX_TOUCH_SRC_RIGHT),
          "both sticks: %u", s_tilt_src);
    xbox_TouchFingerUp(1, ls->x, ls->y);
    xbox_InputGetState(0, &st);
    CHECK(s_tilt_src == (XBOX_TOUCH_SRC_LIVE | XBOX_TOUCH_SRC_RIGHT), "left lifted: %u",
          s_tilt_src);
    xbox_TouchFingerUp(2, rs->x, rs->y);
    xbox_InputGetState(0, &st);
    CHECK(s_tilt_src == XBOX_TOUCH_SRC_LIVE, "both lifted: %u", s_tilt_src);
    /* A real pad: the source says so (0). */
    f_plugged = 1;
    xbox_InputTouchChanged();
    xbox_InputGetState(0, &st);
    CHECK(s_tilt_src == 0, "a real pad: %u", s_tilt_src);
    f_plugged = 0;
    xbox_InputSetTiltFilter(NULL);
    xbox_TouchReset();
    xbox_InputSetBackend(NULL);
}

/* ── 6. the menu by touch (D7) ───────────────────────────────────────── */

static void test_menu(void)
{
    const struct xbox_touch_item *mb;
    struct xbox_touch_inputs in = inputs();
    struct xbox_pointer p;

    shown();
    mb = item(XBOX_TOUCH_MENU);
    s_menu_calls = 0;
    xbox_TouchFingerDown(1, mb->x, mb->y);
    CHECK(s_menu_calls == 0, "the menu opened on the press");
    xbox_TouchFingerUp(1, mb->x + 2, mb->y);
    CHECK(s_menu_calls == 1, "the lift on the menu button: %d calls", s_menu_calls);
    xbox_TouchFingerDown(2, mb->x, mb->y);
    xbox_TouchFingerMove(2, 375, 200);
    xbox_TouchFingerUp(2, 375, 200);
    CHECK(s_menu_calls == 1, "a lift off the button opened the menu");

    /* The menu open: the first finger is the pointer. */
    in.menu_open = 1;
    CHECK(xbox_TouchStep(&in, 6000) == XBOX_TOUCH_VIS_MENU, "menu state");
    CHECK(!xbox_TouchLive(0), "live in the menu");
    xbox_InputPointerReset();
    xbox_InputPointerTake(&p);
    xbox_TouchFingerDown(3, 100, 100);
    xbox_TouchFingerDown(4, 300, 300);          /* a second finger: ignored */
    xbox_TouchFingerMove(3, 105, 103);
    xbox_TouchFingerUp(4, 300, 300);
    xbox_TouchFingerUp(3, 105, 103);
    xbox_InputPointerTake(&p);
    CHECK(p.pressed == XBOX_POINTER_LEFT && p.buttons == 0, "tap: pressed 0x%x held 0x%x",
          p.pressed, p.buttons);
    CHECK(abs(p.press[0].x - 315) <= 1 && abs(p.press[0].y - 309) <= 1,
          "tap at (%d, %d), want the lift (315, 309)", p.press[0].x, p.press[0].y);
    CHECK(p.wheel == 0, "tap scrolled %d", p.wheel);
    /* A drag: wheel steps, no click. Down shows what is above. */
    xbox_TouchFingerDown(5, 100, 100);
    xbox_TouchFingerMove(5, 100, 150);
    xbox_TouchFingerMove(5, 100, 195);
    xbox_TouchFingerUp(5, 100, 195);
    xbox_InputPointerTake(&p);
    CHECK(p.pressed == 0, "drag clicked");
    CHECK(p.wheel == 2, "drag of 95 pt: %d steps, want 2", p.wheel);
    xbox_TouchFingerDown(6, 100, 300);
    xbox_TouchFingerMove(6, 100, 170);
    xbox_TouchFingerUp(6, 100, 170);
    xbox_InputPointerTake(&p);
    CHECK(p.wheel == -3 && p.pressed == 0, "drag up of 130 pt: %d steps, want -3", p.wheel);
    /* The menu closes: shown again, nothing held. */
    in.menu_open = 0;
    CHECK(xbox_TouchStep(&in, 6100) == XBOX_TOUCH_VIS_SHOWN, "after the menu");
    {
        XBOX_GAMEPAD g, z;
        memset(&z, 0, sizeof z);
        xbox_TouchGamepad(&g);
        CHECK(!memcmp(&g, &z, sizeof g), "a press held after the menu");
    }
    xbox_TouchReset();
}

/* ── 7. the menu under hidden controls, a key's hide, a rotation ─────── */

static void test_hidden(void)
{
    struct xbox_touch_inputs in = inputs();
    struct xbox_pointer p;
    XBOX_GAMEPAD g;
    const struct xbox_touch_item *a, *ls;

    /* A pad open and the menu opened with Guide+A: fingers still drive
     * the pointer, and slot 0 stays the real pad's. */
    shown();
    in.pads = 1;
    CHECK(xbox_TouchStep(&in, 6000) == XBOX_TOUCH_VIS_HIDDEN_PAD, "pad hide");
    CHECK(!xbox_TouchMenuPointer(), "pointer with the menu closed");
    in.menu_open = 1;
    CHECK(xbox_TouchStep(&in, 6010) == XBOX_TOUCH_VIS_HIDDEN_PAD, "pad + menu state");
    CHECK(xbox_TouchMenuPointer(), "no pointer in the menu over a pad");
    CHECK(!xbox_TouchLive(0), "live over a pad");
    xbox_InputPointerReset();
    xbox_InputPointerTake(&p);
    xbox_TouchFingerDown(1, 200, 150);
    xbox_TouchFingerUp(1, 202, 151);
    xbox_InputPointerTake(&p);
    CHECK(p.pressed == XBOX_POINTER_LEFT, "pad + menu: a tap did not click (0x%x)", p.pressed);
    xbox_TouchGamepad(&g);
    CHECK(g.wButtons == 0 && g.bAnalogButtons[XBOX_BUTTON_A] == 0, "pad + menu: a pad press");
    /* The menu closes with a finger still down: it is let go, and its
     * lift clicks nothing later. */
    xbox_TouchFingerDown(2, 200, 150);
    in.menu_open = 0;
    xbox_TouchStep(&in, 6020);
    CHECK(!xbox_TouchMenuPointer(), "pointer after the menu closed");
    xbox_InputPointerTake(&p);
    xbox_TouchFingerUp(2, 200, 150);
    xbox_InputPointerTake(&p);
    CHECK(p.pressed == 0, "the lift after the menu clicked");
    /* Hidden by a pad, menu closed: a finger is ignored. */
    xbox_TouchFingerDown(3, item(XBOX_TOUCH_A)->x, item(XBOX_TOUCH_A)->y);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 0, "a finger played over a pad");
    xbox_TouchFingerUp(3, 0, 0);

    /* The same with a keyboard's hide. */
    shown();
    in = inputs();
    in.kbd = 1;
    in.key_down = 1;
    CHECK(xbox_TouchStep(&in, 6000) == XBOX_TOUCH_VIS_HIDDEN_KEY, "key hide");
    in.key_down = 0;
    in.menu_open = 1;
    xbox_TouchStep(&in, 6010);
    CHECK(xbox_TouchMenuPointer(), "no pointer in the menu over a key");
    xbox_InputPointerReset();
    xbox_InputPointerTake(&p);
    xbox_TouchFingerDown(1, 300, 120);
    xbox_TouchFingerUp(1, 300, 120);
    xbox_InputPointerTake(&p);
    CHECK(p.pressed == XBOX_POINTER_LEFT, "key + menu: a tap did not click");
    in.menu_open = 0;
    xbox_TouchStep(&in, 6020);

    /* A finger on hidden-by-key controls brings them back and plays. */
    shown();
    in = inputs();
    in.kbd = 1;
    in.key_down = 1;
    xbox_TouchStep(&in, 6000);
    in.key_down = 0;
    CHECK(xbox_TouchStep(&in, 6010) == XBOX_TOUCH_VIS_HIDDEN_KEY, "key hide held");
    a = item(XBOX_TOUCH_A);
    xbox_TouchFingerDown(1, a->x, a->y);
    CHECK(xbox_TouchState() == XBOX_TOUCH_VIS_SHOWN, "the finger did not bring them back");
    CHECK(xbox_TouchLive(0), "not live after the finger");
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 255, "the returning finger did not press A");
    xbox_TouchFingerUp(1, a->x, a->y);
    /* The next pass with the same finger flag stays shown. */
    in.finger_down = 1;
    CHECK(xbox_TouchStep(&in, 6020) == XBOX_TOUCH_VIS_SHOWN, "shown after the pass");

    /* A rotation under a held stick lets it go. */
    ls = item(XBOX_TOUCH_LEFT_STICK);
    xbox_TouchFingerDown(2, ls->x + 30, ls->y);
    xbox_TouchGamepad(&g);
    CHECK(g.sThumbLX > 0, "the stick did not move");
    xbox_TouchSetSafeArea(0, 0, 381, 750, 3);
    xbox_TouchGamepad(&g);
    CHECK(g.sThumbLX == 0 && g.sThumbLY == 0, "a rotation kept the stick (%d, %d)", g.sThumbLX,
          g.sThumbLY);
    /* An unchanged area keeps a held finger. */
    ls = item(XBOX_TOUCH_LEFT_STICK);
    xbox_TouchFingerDown(3, ls->x + 30, ls->y);
    xbox_TouchSetSafeArea(0, 0, 381, 750, 3);
    xbox_TouchGamepad(&g);
    CHECK(g.sThumbLX > 0, "the same safe area let the stick go");

    /* The menu's Touch rows: offered once touch.controls is set by hand
     * (the test's config is "on"), or once a screen answered. */
    CHECK(xbox_TouchOffered(), "on by hand, not offered");
    xbox_TouchReset();
    if (!xbox_TouchModeResolve(XBOX_TOUCH_MODE_AUTO) && !recomp_env_on(RENV_TOUCH_TEST)) {
        struct xbox_touch_config c;
        CHECK(!xbox_TouchOffered(), "offered on a desktop with no screen");
        /* Back to auto after "on": the rows stay under the cursor. */
        on_config(&c);
        xbox_TouchSetConfig(&c);
        CHECK(xbox_TouchOffered(), "on by hand, not offered");
        xbox_TouchConfigDefaults(&c);
        xbox_TouchSetConfig(&c);
        CHECK(xbox_TouchOffered(), "the rows went with auto");
        xbox_TouchReset();
        /* The feature off (auto on a desktop): a screen still offers the
         * rows, as touch_sdl.c notes one whatever touch.controls says. */
        xbox_TouchConfigDefaults(&c);
        xbox_TouchSetConfig(&c);
        CHECK(!xbox_TouchConfig()->enabled && !xbox_TouchOffered(),
              "offered with the feature off and no screen");
        xbox_TouchNoteScreen();
        CHECK(xbox_TouchOffered(), "a screen answered with the feature off, not offered");
    }
    xbox_TouchReset();
}

/* A phone-wide window (the Moto Edge 20 Lite's 2180x1080 beside its
 * navigation bar, then the whole 2400x1080 panel), laid out first at the
 * portrait size Android reports at its first surfaceChanged: the layout
 * follows each size change, the right-hand controls sit in the right
 * half, nothing leaves the window, and a finger on each drawn control
 * (the snapshot the overlay draws) hits that control. */
static void wide_area(float w, float h, const char *name)
{
    struct xbox_touch_snapshot s;
    const struct xbox_touch_layout *l;
    int right = 0;

    xbox_TouchSetSafeArea(0, 0, w, h, 1);
    l = xbox_TouchLayout();
    CHECK(l->sw == w && l->sh == h, "%s: layout for %.0fx%.0f", name, l->sw, l->sh);
    xbox_TouchSnapshot(&s);
    CHECK(s.shown && s.n == XBOX_TOUCH_TARGETS - 1, "%s: %d drawn, want every target but FACE",
          name, s.n);
    for (int i = 0; i < s.n; i++) {
        const struct xbox_touch_draw_item *d = &s.it[i];
        uint64_t id = 100 + (uint64_t)i;
        XBOX_GAMEPAD g;
        CHECK(d->x - d->r >= -0.01f && d->x + d->r <= w + 0.01f && d->y - d->r >= -0.01f
                  && d->y + d->r <= h + 0.01f,
              "%s: %s at (%.1f, %.1f) leaves the window", name, xbox_TouchTargetName(DT(d)),
              d->x, d->y);
        CHECK(HT(l, d->x, d->y) == DT(d), "%s: a finger on the drawn %s hits %d",
              name, xbox_TouchTargetName(DT(d)), HT(l, d->x, d->y));
        switch (DT(d)) {
        case XBOX_TOUCH_RIGHT_STICK: case XBOX_TOUCH_RIGHT_TRIGGER: case XBOX_TOUCH_BLACK:
        case XBOX_TOUCH_RIGHT_THUMB: case XBOX_TOUCH_A: case XBOX_TOUCH_B: case XBOX_TOUCH_X:
        case XBOX_TOUCH_Y:
            right++;
            CHECK(d->x > w * 0.5f, "%s: %s at x %.1f, not in the right half", name,
                  xbox_TouchTargetName(DT(d)), d->x);
            break;
        }
        /* Pressed through the fingers' path, as touch_sdl.c feeds it. */
        if (DT(d) == XBOX_TOUCH_A || DT(d) == XBOX_TOUCH_RIGHT_TRIGGER) {
            xbox_TouchFingerDown(id, d->x, d->y);
            xbox_TouchGamepad(&g);
            CHECK(DT(d) == XBOX_TOUCH_A ? g.bAnalogButtons[XBOX_BUTTON_A] == 255
                                            : g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255,
                  "%s: a finger on %s did not press it", name, xbox_TouchTargetName(DT(d)));
            xbox_TouchFingerUp(id, d->x, d->y);
        }
    }
    CHECK(right == 8, "%s: %d right-hand controls drawn, want 8", name, right);
}

static void test_wide_window(void)
{
    shown();
    xbox_TouchSetSafeArea(0, 0, 1080, 2180, 1);
    CHECK(xbox_TouchLayout()->sw == 1080, "portrait layout");
    wide_area(2180, 1080, "2180x1080");
    wide_area(2400, 1080, "2400x1080");
    /* And back to a 4:3 window (the iPad's shape, the desktop's start). */
    wide_area(1280, 960, "1280x960");
    xbox_TouchReset();
}

/* SDL's touch-to-mouse hint: turned off only with no finger down, so a
 * finger SDL took for its taps is lifted with them; put back at once. */
static void test_hint(void)
{
    CHECK(xbox_TouchHintNext(0, 1, 0) == 1, "the hint stayed on SDL's default");
    CHECK(xbox_TouchHintNext(0, 1, 1) == 0, "the hint went off under a finger");
    CHECK(xbox_TouchHintNext(1, 0, 1) == 0, "the default waited for a lift");
    CHECK(xbox_TouchHintNext(1, 0, 0) == 0, "the default did not come back");
    CHECK(xbox_TouchHintNext(1, 1, 1) == 1 && xbox_TouchHintNext(0, 0, 1) == 0,
          "an unchanged hint moved");
}

/* ── 8. the layout as a list (touch-layout-editor D2, D13) ──────────── */

/* The fixed table the controls had before the list, from the
 * touch-controls spec's D3 (in the order it drew them), and its rules:
 * the size held to 0.45 of the shorter side, the centre held inside, the
 * face buttons on a diamond of 0.38 buttons offset 0.31. */
static const struct { int target; float x, y, size; int kind; } k_old[] = {
    { XBOX_TOUCH_LEFT_STICK, 0.12f, 0.58f, 150, XBOX_TOUCH_KIND_STICK },
    { XBOX_TOUCH_RIGHT_STICK, 0.70f, 0.80f, 120, XBOX_TOUCH_KIND_STICK },
    { XBOX_TOUCH_DPAD, 0.30f, 0.80f, 120, XBOX_TOUCH_KIND_DPAD },
    { XBOX_TOUCH_FACE, 0.88f, 0.50f, 170, XBOX_TOUCH_KIND_CLUSTER },
    { XBOX_TOUCH_BLACK, 0.82f, 0.12f, 56, XBOX_TOUCH_KIND_PILL },
    { XBOX_TOUCH_WHITE, 0.18f, 0.12f, 56, XBOX_TOUCH_KIND_PILL },
    { XBOX_TOUCH_LEFT_TRIGGER, 0.06f, 0.12f, 70, XBOX_TOUCH_KIND_PILL },
    { XBOX_TOUCH_RIGHT_TRIGGER, 0.94f, 0.12f, 70, XBOX_TOUCH_KIND_PILL },
    { XBOX_TOUCH_BACK, 0.42f, 0.08f, 48, XBOX_TOUCH_KIND_BUTTON },
    { XBOX_TOUCH_START, 0.58f, 0.08f, 48, XBOX_TOUCH_KIND_BUTTON },
    { XBOX_TOUCH_LEFT_THUMB, 0.05f, 0.90f, 48, XBOX_TOUCH_KIND_BUTTON },
    { XBOX_TOUCH_RIGHT_THUMB, 0.95f, 0.90f, 48, XBOX_TOUCH_KIND_BUTTON },
    { XBOX_TOUCH_MENU, 0.50f, 0.08f, 44, XBOX_TOUCH_KIND_BUTTON },
    { XBOX_TOUCH_TILT_CENTRE, 0.30f, 0.08f, 56, XBOX_TOUCH_KIND_PILL },
};

static float held_in(float v, float r, float lo, float span)
{
    return span < 2 * r ? lo + span * 0.5f : v < lo + r ? lo + r : v > lo + span - r ? lo + span - r : v;
}

static void test_list_builtin(void)
{
    struct xbox_touch_config c;
    struct xbox_touch_layout l;
    on_config(&c);
    for (unsigned a = 0; a < sizeof k_areas / sizeof k_areas[0]; a++) {
        const float sx = 40, sy = 10, w = k_areas[a].w, h = k_areas[a].h;
        float lim = (w < h ? w : h) * 0.45f;
        const struct xbox_touch_item *f = NULL;
        xbox_TouchLayoutResolve(&c, sx, sy, w, h, &l);
        CHECK(l.n == 18, "%s: %d items, want 14 controls and 4 face buttons", k_areas[a].name, l.n);
        for (unsigned k = 0; k < sizeof k_old / sizeof k_old[0]; k++) {
            const struct xbox_touch_item *it = &l.it[k];
            float size = k_old[k].size > lim ? lim : k_old[k].size, r = size * 0.5f;
            float x = held_in(sx + k_old[k].x * w, r, sx, w), y = held_in(sy + k_old[k].y * h, r, sy, h);
            CHECK(it->target == k_old[k].target && it->kind == k_old[k].kind && it->ctl == (int)k,
                  "%s: item %u is %d kind %d", k_areas[a].name, k, it->target, it->kind);
            CHECK(fabsf(it->x - x) < 0.01f && fabsf(it->y - y) < 0.01f && fabsf(it->r - r) < 0.01f,
                  "%s: %s at (%.2f, %.2f) r %.2f, want (%.2f, %.2f) r %.2f", k_areas[a].name,
                  xbox_TouchTargetName(k_old[k].target), it->x, it->y, it->r, x, y, r);
            if (k_old[k].target == XBOX_TOUCH_FACE)
                f = it;
        }
        /* Then A, B, X, Y: the order the overlay's pinned lists drew. */
        for (int i = 0; f && i < 4; i++) {
            static const float dir[4][2] = { { 0, 1 }, { 1, 0 }, { -1, 0 }, { 0, -1 } };
            const struct xbox_touch_item *it = &l.it[14 + i];
            float side = 2 * f->r;
            CHECK(it->target == XBOX_TOUCH_A + i && it->in_cluster && it->ctl == 3
                      && fabsf(it->x - (f->x + dir[i][0] * 0.31f * side)) < 0.01f
                      && fabsf(it->y - (f->y + dir[i][1] * 0.31f * side)) < 0.01f
                      && fabsf(it->r - 0.19f * side) < 0.01f,
                  "%s: face button %d", k_areas[a].name, i);
        }
    }
}

static void test_list_legacy(void)
{
    struct xbox_touch_layout_def d;
    char err[160];
    double v[3] = { 0.5, 0.25, 0 };
    xbox_TouchLayoutDefault(&d);
    CHECK(d.n == 14 && xbox_TouchLayoutItems(&d) == 17, "built-in: %d controls, %d items", d.n,
          xbox_TouchLayoutItems(&d));
    CHECK(xbox_TouchParsePlace(&d, "face", v, 2, err, sizeof err) == 0, "move face");
    {
        int i = xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_FACE);
        CHECK(i == 3 && d.c[i].x == 0.5f && d.c[i].y == 0.25f && d.c[i].size == 170,
              "face moved, size kept");
    }
    v[0] = 0.1234; v[1] = 0.9; v[2] = 99.6;
    xbox_TouchParsePlace(&d, "start", v, 3, err, sizeof err);
    {
        int i = xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_START);
        CHECK(fabsf(d.c[i].x - 0.123f) < 1e-6f && d.c[i].size == 100, "quantised: %g %g",
              (double)d.c[i].x, (double)d.c[i].size);
    }
    CHECK(xbox_TouchParseHide(&d, "x", err, sizeof err) == 0
              && d.c[xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_FACE)].face == 0xB,
          "hide x: mask");
    xbox_TouchParseHide(&d, "a", err, sizeof err);
    xbox_TouchParseHide(&d, "b", err, sizeof err);
    xbox_TouchParseHide(&d, "y", err, sizeof err);
    CHECK(xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_FACE) < 0 && d.n == 13,
          "the last face button took the cluster");
    CHECK(xbox_TouchParseHide(&d, "menu", err, sizeof err) < 0
              && xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_MENU) >= 0,
          "hide menu");
    CHECK(xbox_TouchParseHide(&d, "back", err, sizeof err) == 0
              && xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_BACK) < 0 && d.n == 12,
          "hide back");
    /* A place for a control the hide took is a no-op, not an error. */
    CHECK(xbox_TouchParsePlace(&d, "back", v, 2, err, sizeof err) == 0 && d.n == 12, "place hidden");
}

static void test_list_ops(void)
{
    struct xbox_touch_layout_def d, e;
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    int i, m;
    xbox_TouchLayoutDefault(&d);
    /* Duplicates, and the 32 cap. */
    i = xbox_TouchLayoutAdd(&d, XBOX_TOUCH_IN_RIGHT_TRIGGER, NULL, NULL, 0.5f, 0.5f, &a);
    CHECK(i == 14 && d.c[i].size == 70 && d.c[i].x == 0.5f, "a second RT");
    i = xbox_TouchLayoutAdd(&d, XBOX_TOUCH_IN_ACTION, "freecam.toggle", "Free cam", 0.2f, 0.3f, &a);
    CHECK(i == 15 && !strcmp(d.c[i].action, "freecam.toggle") && d.c[i].size == 56, "an action");
    CHECK(xbox_TouchLayoutAdd(&d, XBOX_TOUCH_IN_A, NULL, NULL, 0.5f, 0.5f, &a) == 16
              && d.c[16].size == 65,
          "a single A at 65 pt");
    while (d.n < XBOX_TOUCH_CTL_MAX
           && xbox_TouchLayoutAdd(&d, XBOX_TOUCH_IN_START, NULL, NULL, 0.5f, 0.5f, &a) >= 0)
        ;
    CHECK(d.n == XBOX_TOUCH_CTL_MAX, "%d controls", d.n);
    CHECK(xbox_TouchLayoutAdd(&d, XBOX_TOUCH_IN_START, NULL, NULL, 0.5f, 0.5f, &a) < 0,
          "past 32 controls");
    /* The 48 items: clusters count their buttons. */
    memset(&e, 0, sizeof e);
    for (int k = 0; k < 12; k++)
        CHECK(xbox_TouchLayoutAdd(&e, XBOX_TOUCH_IN_FACE, NULL, NULL, 0.5f, 0.5f, &a) == k,
              "cluster %d", k);
    CHECK(xbox_TouchLayoutItems(&e) == 48 && xbox_TouchLayoutAdd(&e, XBOX_TOUCH_IN_A, NULL, NULL, 0.5f, 0.5f, &a) < 0,
          "past 48 items");
    CHECK(xbox_TouchLayoutSetFace(&e, 0, 0x1) == 0 && xbox_TouchLayoutItems(&e) == 45,
          "SetFace to A alone");
    CHECK(xbox_TouchLayoutAdd(&e, XBOX_TOUCH_IN_FACE, NULL, NULL, 0.5f, 0.5f, &a) < 0
              && xbox_TouchLayoutAdd(&e, XBOX_TOUCH_IN_B, NULL, NULL, 0.5f, 0.5f, &a) == 12,
          "a cluster needs 4 items");
    CHECK(xbox_TouchLayoutSetFace(&e, 0, 0) == -2 && e.n == 12, "SetFace 0 removes");
    CHECK(xbox_TouchLayoutSetFace(&e, 11, 3) == -1, "SetFace on a B");
    /* The last menu stays; with a second one either can go. */
    xbox_TouchLayoutDefault(&d);
    m = xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_MENU);
    CHECK(!xbox_TouchLayoutCanRemove(&d, m) && xbox_TouchLayoutRemove(&d, m) < 0, "last menu removed");
    i = xbox_TouchLayoutAdd(&d, XBOX_TOUCH_IN_MENU, NULL, NULL, 0.9f, 0.9f, &a);
    CHECK(xbox_TouchLayoutRemove(&d, m) == m && xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_MENU) == i - 1
              && !xbox_TouchLayoutCanRemove(&d, i - 1),
          "the first of two menus removed");
    CHECK(xbox_TouchLayoutRemove(&d, 0) == 0 && d.c[0].input == XBOX_TOUCH_IN_RIGHT_STICK,
          "remove shifts the list");
}

static void test_list_clamps(void)
{
    struct xbox_touch_layout_def d;
    struct xbox_touch_area a = { 40, 10, 800, 400, 1.0f };
    int i;
    xbox_TouchLayoutDefault(&d);
    i = xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_LEFT_STICK);   /* 150 pt */
    /* Every edge: the whole control inside, the centre 75 pt in. */
    xbox_TouchLayoutMove(&d, i, -1.0f, 0.5f, &a);
    CHECK(fabsf(d.c[i].x - xbox_TouchQuantPos(75.0f / 800)) < 1e-6f, "left edge %g", (double)d.c[i].x);
    xbox_TouchLayoutMove(&d, i, 2.0f, 0.5f, &a);
    CHECK(fabsf(d.c[i].x - xbox_TouchQuantPos(725.0f / 800)) < 1e-6f, "right edge %g", (double)d.c[i].x);
    xbox_TouchLayoutMove(&d, i, 0.5f, 0.0f, &a);
    CHECK(fabsf(d.c[i].y - xbox_TouchQuantPos(75.0f / 400)) < 1e-6f, "top edge %g", (double)d.c[i].y);
    xbox_TouchLayoutMove(&d, i, 0.5f, 1.0f, &a);
    CHECK(fabsf(d.c[i].y - xbox_TouchQuantPos(325.0f / 400)) < 1e-6f, "bottom edge %g", (double)d.c[i].y);
    /* Min, max, the 0.45 cap and the scale. */
    xbox_TouchLayoutResize(&d, i, 3, &a);
    CHECK(d.c[i].size == 24, "min %g", (double)d.c[i].size);
    xbox_TouchLayoutResize(&d, i, 1000, &a);
    CHECK(d.c[i].size == 180, "0.45 of 400: %g", (double)d.c[i].size);
    a.sw = 2000;
    a.sh = 1500;
    xbox_TouchLayoutResize(&d, i, 1000, &a);
    CHECK(d.c[i].size == 400, "max %g", (double)d.c[i].size);
    a.scale = 2.0f;
    xbox_TouchLayoutResize(&d, i, 1000, &a);
    CHECK(d.c[i].size == 337, "0.45 of 1500 over scale 2: %g", (double)d.c[i].size);
    CHECK(xbox_TouchLayoutSizeMax(&a) == 337, "size max");
    /* Resize near an edge holds the centre inside. */
    a.sw = 800;
    a.sh = 400;
    a.scale = 1.0f;
    xbox_TouchLayoutResize(&d, i, 24, &a);
    xbox_TouchLayoutMove(&d, i, 0.0f, 0.5f, &a);
    xbox_TouchLayoutResize(&d, i, 160, &a);
    CHECK(fabsf(d.c[i].x - xbox_TouchQuantPos(80.0f / 800)) < 1e-6f, "grown at the edge %g", (double)d.c[i].x);
}

static void test_list_quant(void)
{
    struct xbox_touch_layout_def a, b;
    xbox_TouchLayoutDefault(&a);
    b = a;
    CHECK(xbox_TouchLayoutEqual(&a, &b), "equal copies");
    b.c[2].x = 0.3004f;
    xbox_TouchLayoutQuantise(&b);
    CHECK(xbox_TouchLayoutEqual(&a, &b), "0.3004 quantises to 0.3");
    b.c[2].size = 120.6f;
    xbox_TouchLayoutQuantise(&b);
    CHECK(b.c[2].size == 121 && !xbox_TouchLayoutEqual(&a, &b), "sizes to whole points");
    b = a;
    snprintf(b.c[0].label, sizeof b.c[0].label, "word");
    CHECK(xbox_TouchLayoutEqual(&a, &b), "labels are not compared");
    b.c[0].face = 3;
    CHECK(!xbox_TouchLayoutEqual(&a, &b), "the mask is");
    CHECK(xbox_TouchQuantPos(1.2f) == 1.0f && xbox_TouchQuantPos(-0.1f) == 0.0f, "0..1");
}

/* One def at 4:3, 16:9, 19.5:9 and a tiny window, in both landscape
 * orientations (the notch's inset on the left, then the right): each
 * control in the same place in the safe area, inside it. */
static void test_list_orient(void)
{
    static const struct { float w, h, inset; } k[] = {
        { 1024, 768, 0 }, { 1280, 720, 0 }, { 844, 390, 47 }, { 160, 90, 4 },
    };
    struct xbox_touch_config c;
    struct xbox_touch_layout l1, l2;
    struct xbox_touch_area a = { 0, 0, 800, 400, 1.0f };
    on_config(&c);
    xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_ACTION, "x.y", "Act", 0.4f, 0.5f, &a);
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) {
        float sw = k[i].w - k[i].inset;
        xbox_TouchLayoutResolve(&c, k[i].inset, 0, sw, k[i].h, &l1);
        xbox_TouchLayoutResolve(&c, 0, 0, sw, k[i].h, &l2);
        CHECK(l1.n == l2.n && l1.n == 19, "%gx%g: %d items", k[i].w, k[i].h, l1.n);
        for (int t = 0; t < l1.n; t++) {
            const struct xbox_touch_item *p = &l1.it[t], *q = &l2.it[t];
            CHECK(fabsf(p->x - k[i].inset - q->x) < 0.01f && p->y == q->y && p->r == q->r,
                  "%gx%g: item %d moved between orientations", k[i].w, k[i].h, t);
            if (!p->in_cluster)
                CHECK(p->x - p->r >= k[i].inset - 0.01f && p->x + p->r <= k[i].w + 0.01f
                          && p->y - p->r >= -0.01f && p->y + p->r <= k[i].h + 0.01f,
                      "%gx%g: item %d outside", k[i].w, k[i].h, t);
        }
    }
}

/* ── 9. playing a list: copies and action buttons (D2, D7) ──────────── */

static char s_act_log[256];
static void act_fn(const char *name, int down)
{
    size_t n = strlen(s_act_log);
    snprintf(s_act_log + n, sizeof s_act_log - n, "%s%c%s", n ? "," : "", down ? '+' : '-', name);
}

static void shown_with(const struct xbox_touch_config *c)
{
    struct xbox_touch_inputs in = inputs();
    xbox_TouchReset();
    xbox_TouchSetConfig(c);
    xbox_TouchSetMenuFn(menu_fn);
    xbox_TouchSetActionFn(act_fn);
    xbox_TouchSetSafeArea(0, 0, 1000, 500, 2);
    CHECK(xbox_TouchStep(&in, 5000) == XBOX_TOUCH_VIS_SHOWN, "not shown");
}

static const struct xbox_touch_item *ctl_it(int ctl)
{
    const struct xbox_touch_layout *l = xbox_TouchLayout();
    return &l->it[l->ctl_item[ctl]];
}

static void test_play_copies(void)
{
    struct xbox_touch_config c;
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    const struct xbox_touch_item *rt1, *rt2, *ls1, *ls2;
    XBOX_GAMEPAD g;
    int rt2i, ls2i, f2i, dp2i;
    on_config(&c);
    rt2i = xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_RIGHT_TRIGGER, NULL, NULL, 0.5f, 0.3f, &a);
    ls2i = xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_LEFT_STICK, NULL, NULL, 0.45f, 0.6f, &a);
    dp2i = xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_DPAD, NULL, NULL, 0.6f, 0.45f, &a);
    f2i = xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_FACE, NULL, NULL, 0.35f, 0.3f, &a);
    shown_with(&c);
    rt1 = LT(xbox_TouchLayout(), XBOX_TOUCH_RIGHT_TRIGGER);
    rt2 = ctl_it(rt2i);
    /* Copies of a button OR. */
    xbox_TouchFingerDown(1, rt1->x, rt1->y);
    xbox_TouchFingerDown(2, rt2->x, rt2->y);
    xbox_TouchFingerUp(1, rt1->x, rt1->y);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255, "RT let go with a copy held");
    xbox_TouchFingerUp(2, rt2->x, rt2->y);
    xbox_TouchGamepad(&g);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 0, "RT held after both lifts");
    /* Two D-pads: their arms OR. */
    {
        const struct xbox_touch_item *d1 = LT(xbox_TouchLayout(), XBOX_TOUCH_DPAD), *d2 = ctl_it(dp2i);
        xbox_TouchFingerDown(3, d1->x, d1->y - d1->r * 0.8f);
        xbox_TouchFingerDown(4, d2->x + d2->r * 0.8f, d2->y);
        xbox_TouchGamepad(&g);
        CHECK(g.wButtons == (XBOX_GAMEPAD_DPAD_UP | XBOX_GAMEPAD_DPAD_RIGHT), "dpads OR: 0x%x",
              g.wButtons);
        xbox_TouchFingerUp(3, 0, 0);
        xbox_TouchFingerUp(4, 0, 0);
    }
    /* Two copies of a stick: the finger down last drives it. */
    ls1 = LT(xbox_TouchLayout(), XBOX_TOUCH_LEFT_STICK);
    ls2 = ctl_it(ls2i);
    xbox_TouchFingerDown(5, ls1->x, ls1->y);
    xbox_TouchFingerMove(5, ls1->x + ls1->r, ls1->y);
    xbox_TouchGamepad(&g);
    CHECK(g.sThumbLX == 32767, "first copy drives: %d", g.sThumbLX);
    xbox_TouchFingerDown(6, ls2->x, ls2->y);
    xbox_TouchFingerMove(6, ls2->x - ls2->r, ls2->y);
    xbox_TouchGamepad(&g);
    CHECK(g.sThumbLX == -32767, "the last finger drives: %d", g.sThumbLX);
    xbox_TouchFingerUp(6, 0, 0);
    xbox_TouchGamepad(&g);
    CHECK(g.sThumbLX == 32767, "back to the first finger: %d", g.sThumbLX);
    xbox_TouchFingerUp(5, 0, 0);
    xbox_TouchGamepad(&g);
    CHECK(g.sThumbLX == 0, "let go");
    /* A finger slides within its cluster, never into another cluster's. */
    {
        const struct xbox_touch_layout *l = xbox_TouchLayout();
        const struct xbox_touch_item *a1 = NULL, *b2 = NULL, *a2 = NULL;
        for (int i = 0; i < l->n; i++) {
            if (l->it[i].in_cluster && l->it[i].ctl == 3 && l->it[i].input == XBOX_TOUCH_IN_A)
                a1 = &l->it[i];
            if (l->it[i].in_cluster && l->it[i].ctl == f2i && l->it[i].input == XBOX_TOUCH_IN_B)
                b2 = &l->it[i];
            if (l->it[i].in_cluster && l->it[i].ctl == f2i && l->it[i].input == XBOX_TOUCH_IN_A)
                a2 = &l->it[i];
        }
        CHECK(a1 && b2 && a2, "clusters resolved");
        if (a1 && b2 && a2) {
            xbox_TouchFingerDown(7, a2->x, a2->y);
            xbox_TouchFingerMove(7, b2->x, b2->y);
            xbox_TouchGamepad(&g);
            CHECK(g.bAnalogButtons[XBOX_BUTTON_B] == 255 && !g.bAnalogButtons[XBOX_BUTTON_A],
                  "slide within the copy");
            xbox_TouchFingerMove(7, a1->x, a1->y);
            xbox_TouchGamepad(&g);
            CHECK(g.bAnalogButtons[XBOX_BUTTON_B] == 255 && !g.bAnalogButtons[XBOX_BUTTON_A],
                  "slid into another cluster");
            xbox_TouchFingerUp(7, 0, 0);
        }
    }
    xbox_TouchReset();
}

static void test_play_actions(void)
{
    struct xbox_touch_config c;
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    struct xbox_touch_snapshot s;
    XBOX_GAMEPAD g;
    int a1, a2, a3, a4;
    on_config(&c);
    a1 = xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_ACTION, "cam.toggle", "Cam", 0.4f, 0.4f, &a);
    a2 = xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_ACTION, "cam.toggle", "Cam", 0.6f, 0.4f, &a);
    a3 = xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_ACTION, "shot.take", "Shot", 0.5f, 0.6f, &a);
    /* No label: an action this run does not have. */
    a4 = xbox_TouchLayoutAdd(&c.layout, XBOX_TOUCH_IN_ACTION, "gone.mod", NULL, 0.5f, 0.3f, &a);
    shown_with(&c);
    CHECK(!ctl_it(a4)->shown, "an unknown action shown");
    xbox_TouchSnapshot(&s);
    {
        int words = 0;
        for (int i = 0; i < s.n; i++)
            if (s.it[i].input == XBOX_TOUCH_IN_ACTION)
                words += !strcmp(s.it[i].label, "Cam") || !strcmp(s.it[i].label, "Shot");
        CHECK(words == 3, "%d action words drawn", words);
    }
    s_act_log[0] = 0;
    xbox_TouchFingerDown(1, ctl_it(a1)->x, ctl_it(a1)->y);
    xbox_TouchFingerDown(2, ctl_it(a2)->x, ctl_it(a2)->y);
    xbox_TouchGamepad(&g);
    CHECK(!memcmp(&g, &(XBOX_GAMEPAD){ 0 }, sizeof g), "an action played into the pad");
    xbox_TouchFingerUp(1, 0, 0);
    CHECK(!strcmp(s_act_log, "+cam.toggle"), "two copies: %s", s_act_log);
    xbox_TouchFingerUp(2, 0, 0);
    CHECK(!strcmp(s_act_log, "+cam.toggle,-cam.toggle"), "release: %s", s_act_log);
    s_act_log[0] = 0;
    xbox_TouchFingerDown(3, ctl_it(a3)->x, ctl_it(a3)->y);
    xbox_TouchFingerDown(4, ctl_it(a1)->x, ctl_it(a1)->y);
    xbox_TouchReleaseAll();
    CHECK(!strcmp(s_act_log, "+shot.take,+cam.toggle,-cam.toggle,-shot.take"), "release all: %s",
          s_act_log);
    xbox_TouchReset();
}

/* ── 10. the editor (D5, D6) ─────────────────────────────────────────── */

static void ed_open(struct xbox_touch_editor *e, const struct xbox_touch_layout_def *work,
                    float w, float h)
{
    struct xbox_touch_layout_def deflt;
    struct xbox_touch_area a = { 0, 0, w, h, 1.0f };
    memset(e, 0, sizeof *e);
    xbox_TouchLayoutDefault(&deflt);
    xbox_touch_edit_set_area(e, &a, 1);
    xbox_touch_edit_begin(e, work, work, &deflt);
}

static void tap(struct xbox_touch_editor *e, float x, float y)
{
    xbox_touch_edit_down(e, 1, x, y);
    xbox_touch_edit_up(e, 1, x, y);
}

static void tap_tool(struct xbox_touch_editor *e, int b)
{
    struct xbox_touch_rect r = xbox_touch_edit_tool(e, b);
    tap(e, r.x, r.y);
}

static const struct xbox_touch_item *ed_item(const struct xbox_touch_editor *e, int ctl)
{
    return &e->lay.it[e->lay.ctl_item[ctl]];
}

static void cmd(struct xbox_touch_editor *e, int c, int input, int dx, int dy)
{
    struct xbox_touch_edit_cmdv v;
    memset(&v, 0, sizeof v);
    v.cmd = c;
    v.input = input;
    v.dx = dx;
    v.dy = dy;
    xbox_touch_edit_command(e, &v, NULL, NULL);
}

static void test_edit_hits(void)
{
    static struct xbox_touch_editor e;
    struct xbox_touch_layout_def d;
    struct xbox_touch_rect r, t0, t5;
    float hx, hy;
    int ls;
    xbox_TouchLayoutDefault(&d);
    ed_open(&e, &d, 1000, 500);
    /* The toolbar: six in a row, centred, in the band covering the fewest
     * controls (the default pad leaves the middle freest). */
    t0 = xbox_touch_edit_tool(&e, 0);
    t5 = xbox_touch_edit_tool(&e, XBOX_TOUCH_TB_COUNT - 1);
    CHECK(fabsf((t0.x + t5.x) * 0.5f - 500) < 0.01f && t0.y == t5.y, "toolbar centred");
    CHECK(e.band == 1, "toolbar band %d", e.band);
    /* A control hit as a whole selects it; empty space clears. */
    ls = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_LEFT_STICK);
    tap(&e, ed_item(&e, ls)->x + 10, ed_item(&e, ls)->y - 10);
    CHECK(e.sel == ls, "select the stick: %d", e.sel);
    tap(&e, 500, 120);
    CHECK(e.sel == -1, "empty space kept the selection");
    /* The cluster is one control: a tap on its corner selects it. */
    {
        int f = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_FACE);
        const struct xbox_touch_item *it = ed_item(&e, f);
        tap(&e, it->x + it->r * 0.9f, it->y + it->r * 0.9f);
        CHECK(e.sel == f, "cluster corner: %d", e.sel);
    }
    /* The handle at (+r, +r), moved inward at the right and bottom edge. */
    e.sel = ls;
    CHECK(xbox_touch_edit_handle(&e, &hx, &hy) && hx == ed_item(&e, ls)->x + ed_item(&e, ls)->r
              && hy == ed_item(&e, ls)->y + ed_item(&e, ls)->r,
          "handle corner");
    {
        int rt = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_RIGHT_THUMB);
        const struct xbox_touch_item *it;
        xbox_TouchLayoutMove(&e.work, rt, 1.0f, 1.0f, &e.area);
        xbox_touch_edit_set_area(&e, &(struct xbox_touch_area){ 0, 0, 1000, 501, 1.0f }, 1);
        xbox_touch_edit_set_area(&e, &(struct xbox_touch_area){ 0, 0, 1000, 500, 1.0f }, 1);
        it = ed_item(&e, rt);
        e.sel = rt;
        xbox_touch_edit_handle(&e, &hx, &hy);
        CHECK(hx == it->x - it->r && hy == it->y - it->r, "handle moved in at the corner (%g, %g)",
              (double)hx, (double)hy);
    }
    /* The Remove pill above, or below at the top edge; none for the last
     * menu. */
    e.sel = ls;
    CHECK(xbox_touch_edit_remove_pill(&e, &r) && r.y < ed_item(&e, ls)->y, "remove above");
    e.sel = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_START);
    CHECK(xbox_touch_edit_remove_pill(&e, &r) && r.y > ed_item(&e, e.sel)->y, "remove below at the top");
    e.sel = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_MENU);
    CHECK(!xbox_touch_edit_remove_pill(&e, &r), "a pill for the last menu");
    /* Hit order: the toolbar over a control under it. */
    e.sel = -1;
    xbox_TouchLayoutMove(&e.work, ls, t0.x / 1000, t0.y / 500, &e.area);
    xbox_touch_edit_set_area(&e, &(struct xbox_touch_area){ 0, 0, 1000, 501, 1.0f }, 1);
    xbox_touch_edit_set_area(&e, &(struct xbox_touch_area){ 0, 0, 1000, 500, 1.0f }, 1);
    e.band = 1;
    t0 = xbox_touch_edit_tool(&e, XBOX_TOUCH_TB_GRID);
    tap(&e, t0.x, t0.y);
    CHECK(e.grid && e.sel == -1, "the toolbar under a control");
}

/* A small control is moved from its body, not resized: the handle sits
 * r*sqrt(2) from the centre and its target is 44 pt across, so on a 24 or
 * 44 pt control it would cover most of the body. Outside the drawn disc
 * the handle still wins. */
static void test_edit_small_handle(void)
{
    static struct xbox_touch_editor e;
    static const float k_size[] = { 24.0f, 44.0f };
    for (unsigned i = 0; i < sizeof k_size / sizeof k_size[0]; i++) {
        struct xbox_touch_layout_def d;
        const struct xbox_touch_item *it;
        float hx, hy, x, y;
        int k;
        xbox_TouchLayoutDefault(&d);
        k = xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_BACK);
        d.c[k].size = k_size[i];
        ed_open(&e, &d, 1000, 500);
        e.sel = k;
        it = ed_item(&e, k);
        CHECK(xbox_touch_edit_handle(&e, &hx, &hy), "%g pt: no handle", (double)k_size[i]);
        /* Toward the handle, 0.85 r out: inside both the body and the
         * handle's target. */
        x = it->x + (hx - it->x) * 0.6f;
        y = it->y + (hy - it->y) * 0.6f;
        CHECK(hypotf(x - hx, y - hy) <= XBOX_TOUCH_EDIT_HANDLE_HIT, "%g pt: not under the handle",
              (double)k_size[i]);
        xbox_touch_edit_down(&e, 1, x, y);
        xbox_touch_edit_move(&e, 1, x + 60, y + 30);
        xbox_touch_edit_up(&e, 1, x + 60, y + 30);
        CHECK(e.work.c[k].size == k_size[i] && e.work.c[k].x != d.c[k].x,
              "%g pt body: size %g, x %g", (double)k_size[i], (double)e.work.c[k].size,
              (double)e.work.c[k].x);
        /* On the handle itself, outside the disc: a resize. */
        it = ed_item(&e, k);
        e.sel = k;
        xbox_touch_edit_handle(&e, &hx, &hy);
        xbox_touch_edit_down(&e, 1, hx, hy);
        xbox_touch_edit_move(&e, 1, it->x + 40, it->y + 40);
        xbox_touch_edit_up(&e, 1, it->x + 40, it->y + 40);
        CHECK(e.work.c[k].size == 80, "%g pt handle: size %g", (double)k_size[i],
              (double)e.work.c[k].size);
    }
}

static void test_edit_gestures(void)
{
    static struct xbox_touch_editor e;
    struct xbox_touch_layout_def d;
    const struct xbox_touch_item *it;
    float hx, hy, x0, y0;
    int ls, st;
    xbox_TouchLayoutDefault(&d);
    ed_open(&e, &d, 1000, 500);
    ls = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_LEFT_STICK);
    st = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_START);
    it = ed_item(&e, ls);
    x0 = it->x;
    y0 = it->y;
    /* Under 6 pt is a select, not a move. */
    xbox_touch_edit_down(&e, 1, x0, y0);
    xbox_touch_edit_move(&e, 1, x0 + 5, y0);
    CHECK(e.work.c[ls].x == d.c[ls].x && e.sel == ls, "moved under the threshold");
    xbox_touch_edit_move(&e, 1, x0 + 100, y0 + 50);
    xbox_touch_edit_up(&e, 1, x0 + 100, y0 + 50);
    CHECK(fabsf(e.work.c[ls].x - xbox_TouchQuantPos((x0 + 100) / 1000)) < 1e-6f
              && fabsf(e.work.c[ls].y - xbox_TouchQuantPos((y0 + 50) / 500)) < 1e-6f,
          "drag: (%g, %g)", (double)e.work.c[ls].x, (double)e.work.c[ls].y);
    CHECK(xbox_touch_edit_unsaved(&e), "a drag left it saved");
    /* The grid snaps to 1/40. */
    tap_tool(&e, XBOX_TOUCH_TB_GRID);
    CHECK(e.grid, "grid on");
    it = ed_item(&e, ls);
    xbox_touch_edit_down(&e, 1, it->x, it->y);
    xbox_touch_edit_move(&e, 1, it->x + 33, it->y + 7);
    xbox_touch_edit_up(&e, 1, it->x + 33, it->y + 7);
    CHECK(fmodf(e.work.c[ls].x * 40.0f + 0.001f, 1.0f) < 0.01f
              && fmodf(e.work.c[ls].y * 40.0f + 0.001f, 1.0f) < 0.01f,
          "snapped (%g, %g)", (double)e.work.c[ls].x, (double)e.work.c[ls].y);
    /* The handle: size = 2 max(|dx|, |dy|), 8 pt steps with the grid. */
    e.sel = ls;
    xbox_touch_edit_handle(&e, &hx, &hy);
    it = ed_item(&e, ls);
    xbox_touch_edit_down(&e, 1, hx, hy);
    xbox_touch_edit_move(&e, 1, it->x + 61, it->y + 20);
    xbox_touch_edit_up(&e, 1, it->x + 61, it->y + 20);
    CHECK(e.work.c[ls].size == 120, "handle with grid: %g", (double)e.work.c[ls].size);
    tap_tool(&e, XBOX_TOUCH_TB_GRID);
    xbox_touch_edit_handle(&e, &hx, &hy);
    it = ed_item(&e, ls);
    xbox_touch_edit_down(&e, 1, hx, hy);
    xbox_touch_edit_move(&e, 1, it->x + 10, it->y + 71);
    xbox_touch_edit_up(&e, 1, it->x + 10, it->y + 71);
    CHECK(e.work.c[ls].size == 142, "handle: %g", (double)e.work.c[ls].size);
    /* Pinch: a second finger on a held control; the move stops. */
    it = ed_item(&e, ls);
    x0 = it->x;
    xbox_touch_edit_down(&e, 1, it->x - 20, it->y);
    xbox_touch_edit_down(&e, 2, it->x + 20, it->y);
    xbox_touch_edit_move(&e, 2, it->x + 60, it->y);    /* 40 -> 80 apart */
    /* 142 doubled, held to 0.45 of the 500 pt side. */
    CHECK(e.work.c[ls].size == 225 && ed_item(&e, ls)->x == x0, "pinch x2: %g",
          (double)e.work.c[ls].size);
    xbox_touch_edit_up(&e, 1, 0, 0);
    xbox_touch_edit_move(&e, 2, 900, 400);
    CHECK(e.work.c[ls].size == 225 && ed_item(&e, ls)->x == x0, "the other finger moved it");
    xbox_touch_edit_up(&e, 2, 900, 400);
    /* A third finger is ignored. */
    it = ed_item(&e, st);
    xbox_touch_edit_down(&e, 1, it->x, it->y);
    xbox_touch_edit_down(&e, 2, 10, 490);
    xbox_touch_edit_down(&e, 3, 990, 490);
    CHECK(e.nf == 2, "%d fingers", e.nf);
    xbox_touch_edit_up(&e, 3, 0, 0);
    xbox_touch_edit_up(&e, 2, 0, 0);
    xbox_touch_edit_up(&e, 1, 0, 0);
    /* The wheel: over a control, which it selects, 4 pt a step. */
    it = ed_item(&e, st);
    xbox_touch_edit_wheel(&e, it->x, it->y, 2);
    CHECK(e.sel == st && e.work.c[st].size == 56, "wheel: %g", (double)e.work.c[st].size);
    xbox_touch_edit_wheel(&e, it->x, it->y, -20);
    CHECK(e.work.c[st].size == 24, "wheel to the minimum: %g", (double)e.work.c[st].size);
    /* A rotation mid-drag ends the gesture; the work follows in 0..1. */
    it = ed_item(&e, st);
    xbox_touch_edit_down(&e, 1, it->x, it->y);
    xbox_touch_edit_move(&e, 1, it->x + 50, it->y + 50);
    x0 = e.work.c[st].x;
    xbox_touch_edit_set_area(&e, &(struct xbox_touch_area){ 0, 0, 500, 1000, 1.0f }, 1);
    xbox_touch_edit_move(&e, 1, 0, 0);
    CHECK(e.nf == 0 && e.work.c[st].x == x0, "a drag outlived the rotation");
    xbox_touch_edit_set_area(&e, &(struct xbox_touch_area){ 0, 0, 1000, 500, 1.0f }, 1);
    /* The background (cancel_gesture) keeps the work. */
    it = ed_item(&e, st);
    xbox_touch_edit_down(&e, 1, it->x, it->y);
    xbox_touch_edit_move(&e, 1, it->x + 50, it->y);
    xbox_touch_edit_cancel_gesture(&e);
    CHECK(e.nf == 0 && e.work.c[st].x != x0, "the background lost the work");
    /* Remove: the pill, then the command; never the last menu. */
    e.sel = st;
    {
        struct xbox_touch_rect r;
        int n = e.work.n;
        xbox_touch_edit_remove_pill(&e, &r);
        tap(&e, r.x, r.y + 20);   /* inside its 44 pt hit height */
        CHECK(e.work.n == n - 1 && e.sel == -1 && xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_START) < 0,
              "remove pill");
        e.sel = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_MENU);
        cmd(&e, XBOX_TOUCH_EC_REMOVE, 0, 0, 0);
        CHECK(e.work.n == n - 1, "the last menu removed");
    }
}

static void test_edit_results(void)
{
    static struct xbox_touch_editor e;
    struct xbox_touch_layout_def d, out, other;
    int ls;
    xbox_TouchLayoutDefault(&d);
    ls = xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_LEFT_STICK);
    /* Done and Cancel with no change: CLOSE. */
    ed_open(&e, &d, 1000, 500);
    tap_tool(&e, XBOX_TOUCH_TB_DONE);
    CHECK(xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_CLOSE, "Done unchanged");
    tap_tool(&e, XBOX_TOUCH_TB_CANCEL);
    CHECK(xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_CLOSE, "Cancel unchanged");
    /* Done with a change: SAVE with the work. */
    cmd(&e, XBOX_TOUCH_EC_RESUME, 0, 0, 0);
    e.sel = ls;
    cmd(&e, XBOX_TOUCH_EC_NUDGE, 0, 1, 0);
    CHECK(fabsf(e.work.c[ls].x - (d.c[ls].x + 0.005f)) < 1e-6f, "nudge 1/200");
    tap_tool(&e, XBOX_TOUCH_TB_DONE);
    CHECK(xbox_touch_edit_take(&e, &out) == XBOX_TOUCH_ER_SAVE && xbox_TouchLayoutEqual(&out, &e.work),
          "Done changed");
    cmd(&e, XBOX_TOUCH_EC_REBASE, 0, 0, 0);
    CHECK(!xbox_touch_edit_unsaved(&e), "rebase");
    /* While a result waits, the toolbar ignores presses. */
    e.sel = ls;
    cmd(&e, XBOX_TOUCH_EC_NUDGE, 0, 0, 1);
    tap_tool(&e, XBOX_TOUCH_TB_DONE);
    tap_tool(&e, XBOX_TOUCH_TB_CANCEL);
    CHECK(e.state == XBOX_TOUCH_EDIT_EDIT && xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_SAVE,
          "a press over a waiting result");
    e.busy = 1;
    tap_tool(&e, XBOX_TOUCH_TB_DONE);
    CHECK(xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_NONE, "a press over a full slot");
    e.busy = 0;
    /* Cancel with a change: CONFIRM; Keep editing, then Discard. */
    tap_tool(&e, XBOX_TOUCH_TB_CANCEL);
    CHECK(e.state == XBOX_TOUCH_EDIT_CONFIRM, "Cancel changed: state %d", e.state);
    {
        struct xbox_touch_rect k = xbox_touch_edit_confirm(&e, XBOX_TOUCH_CB_KEEP);
        struct xbox_touch_rect dd = xbox_touch_edit_confirm(&e, XBOX_TOUCH_CB_DISCARD);
        struct xbox_touch_rect t = xbox_touch_edit_tool(&e, XBOX_TOUCH_TB_DONE);
        tap(&e, t.x, t.y);
        CHECK(e.state == XBOX_TOUCH_EDIT_CONFIRM && xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_NONE,
              "the toolbar under the bar");
        tap(&e, k.x, k.y);
        CHECK(e.state == XBOX_TOUCH_EDIT_EDIT && xbox_touch_edit_unsaved(&e), "Keep editing");
        tap_tool(&e, XBOX_TOUCH_TB_CANCEL);
        tap(&e, dd.x, dd.y);
        CHECK(xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_CLOSE, "Discard");
        /* The keys: Esc keeps editing in the bar, Enter discards. */
        tap_tool(&e, XBOX_TOUCH_TB_CANCEL);
        cmd(&e, XBOX_TOUCH_EC_CANCEL, 0, 0, 0);
        CHECK(e.state == XBOX_TOUCH_EDIT_EDIT, "Esc in the bar");
        cmd(&e, XBOX_TOUCH_EC_CANCEL, 0, 0, 0);
        cmd(&e, XBOX_TOUCH_EC_DONE, 0, 0, 0);
        CHECK(xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_CLOSE, "Enter in the bar");
    }
    /* Reset, then Cancel brings the loaded one back. */
    other = d;
    xbox_TouchLayoutRemove(&other, 0);
    ed_open(&e, &other, 1000, 500);
    tap_tool(&e, XBOX_TOUCH_TB_RESET);
    CHECK(xbox_TouchLayoutEqual(&e.work, &d) && xbox_touch_edit_unsaved(&e), "Reset to the default");
    tap_tool(&e, XBOX_TOUCH_TB_CANCEL);
    CHECK(e.state == XBOX_TOUCH_EDIT_CONFIRM, "Cancel after Reset asks");
    /* Add and Layouts go AWAY, and come back. */
    ed_open(&e, &d, 1000, 500);
    tap_tool(&e, XBOX_TOUCH_TB_ADD);
    CHECK(e.state == XBOX_TOUCH_EDIT_AWAY && xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_ADD, "Add");
    {
        struct xbox_touch_edit_cmdv v;
        memset(&v, 0, sizeof v);
        v.cmd = XBOX_TOUCH_EC_ADD;
        v.input = XBOX_TOUCH_IN_ACTION;
        snprintf(v.action, sizeof v.action, "overlay.stats");
        snprintf(v.label, sizeof v.label, "Stats");
        xbox_touch_edit_command(&e, &v, NULL, NULL);
        CHECK(e.state == XBOX_TOUCH_EDIT_EDIT && e.work.n == 15 && e.sel == 14
                  && !strcmp(e.work.c[14].action, "overlay.stats"),
              "ADD came back with it");
        /* Placed where it covers nothing (the centre is free here). */
        CHECK(e.work.c[14].x == 0.5f && e.work.c[14].y == 0.5f, "ADD at (%g, %g)",
              (double)e.work.c[14].x, (double)e.work.c[14].y);
        xbox_touch_edit_command(&e, &v, NULL, NULL);
        CHECK(!xbox_touch_edit_overlapped(&e, 15), "a second ADD on the first");
    }
    tap_tool(&e, XBOX_TOUCH_TB_LAYOUTS);
    CHECK(e.state == XBOX_TOUCH_EDIT_AWAY && xbox_touch_edit_take(&e, &out) == XBOX_TOUCH_ER_LAYOUTS
              && xbox_TouchLayoutEqual(&out, &e.work),
          "Layouts");
    cmd(&e, XBOX_TOUCH_EC_RESUME, 0, 0, 0);
    CHECK(e.state == XBOX_TOUCH_EDIT_EDIT, "RESUME");
    tap_tool(&e, XBOX_TOUCH_TB_LAYOUTS);
    xbox_touch_edit_take(&e, NULL);
    {
        struct xbox_touch_edit_cmdv v;
        memset(&v, 0, sizeof v);
        v.cmd = XBOX_TOUCH_EC_REPLACE;
        e.sel = 2;
        xbox_touch_edit_command(&e, &v, &other, &other);
        CHECK(e.state == XBOX_TOUCH_EDIT_EDIT && e.sel == -1 && xbox_TouchLayoutEqual(&e.work, &other)
                  && !xbox_touch_edit_unsaved(&e),
              "REPLACE");
    }
    /* A full layout: ADD answers FULL and stays editing. */
    while (e.work.n < XBOX_TOUCH_CTL_MAX)
        cmd(&e, XBOX_TOUCH_EC_ADD, XBOX_TOUCH_IN_BACK, 0, 0);
    xbox_touch_edit_take(&e, NULL);
    cmd(&e, XBOX_TOUCH_EC_ADD, XBOX_TOUCH_IN_BACK, 0, 0);
    CHECK(e.state == XBOX_TOUCH_EDIT_EDIT && xbox_touch_edit_take(&e, NULL) == XBOX_TOUCH_ER_FULL,
          "full");
    cmd(&e, XBOX_TOUCH_EC_END, 0, 0, 0);
    CHECK(e.state == XBOX_TOUCH_EDIT_IDLE, "END");
}

static void test_edit_draw(void)
{
    static struct xbox_touch_editor e;
    struct xbox_touch_layout_def d;
    struct xbox_touch_snapshot s;
    int ls;
    xbox_TouchLayoutDefault(&d);
    ed_open(&e, &d, 1000, 500);
    memset(&s, 0, sizeof s);
    xbox_touch_edit_draw(&e, &s);
    CHECK(s.edit && s.n == 17 && s.nc == XBOX_TOUCH_TB_COUNT, "no selection: %d items, %d chrome",
          s.n, s.nc);
    ls = xbox_TouchLayoutFind(&e.work, XBOX_TOUCH_IN_LEFT_STICK);
    e.sel = ls;
    xbox_TouchLayoutMove(&e.work, ls, d.c[2].x, d.c[2].y, &e.area);   /* onto the D-pad */
    xbox_touch_edit_set_area(&e, &(struct xbox_touch_area){ 0, 0, 1000, 499, 1.0f }, 1);
    xbox_touch_edit_set_area(&e, &(struct xbox_touch_area){ 0, 0, 1000, 500, 1.0f }, 1);
    tap_tool(&e, XBOX_TOUCH_TB_GRID);
    memset(&s, 0, sizeof s);
    xbox_touch_edit_draw(&e, &s);
    CHECK(s.it[0].mark == 3 && s.it[2].mark == 2 && s.it[1].mark == 0, "marks %d %d %d",
          s.it[0].mark, s.it[1].mark, s.it[2].mark);
    /* The grid, the handle, Remove and the readout, then the toolbar. */
    CHECK(s.nc == 4 + XBOX_TOUCH_TB_COUNT && s.c[0].kind == XBOX_TOUCH_CH_GRID
              && s.c[1].kind == XBOX_TOUCH_CH_HANDLE && s.c[2].kind == XBOX_TOUCH_CH_TOOL
              && !strcmp(s.c[2].text, "Remove") && s.c[3].kind == XBOX_TOUCH_CH_TEXT
              && !strcmp(s.c[3].text, "Left stick \xC2\xB7 150 pt") && s.c[4 + 5].on,
          "chrome: %d, readout '%s'", s.nc, s.c[3].text);
    e.area.scale = 1.25f;
    memset(&s, 0, sizeof s);
    xbox_touch_edit_draw(&e, &s);
    CHECK(!strcmp(s.c[3].text, "Left stick \xC2\xB7 150 pt \xC3\x97" "1.25"), "scaled readout '%s'",
          s.c[3].text);
    e.area.scale = 1.0f;
    tap_tool(&e, XBOX_TOUCH_TB_CANCEL);
    memset(&s, 0, sizeof s);
    xbox_touch_edit_draw(&e, &s);
    CHECK(s.c[s.nc - 3].kind == XBOX_TOUCH_CH_PANEL && !strcmp(s.c[s.nc - 1].text, "Keep editing"),
          "the confirm bar last");
    e.state = XBOX_TOUCH_EDIT_AWAY;
    memset(&s, 0, sizeof s);
    xbox_touch_edit_draw(&e, &s);
    CHECK(!s.edit && !s.n && !s.nc, "AWAY drew");
}

/* The vis machine with EDIT, and the editor on the live model. */
static void test_edit_vis(void)
{
    struct xbox_touch_machine m;
    struct xbox_touch_inputs in = inputs();
    memset(&m, 0, sizeof m);
    in.kbd = 1;
    xbox_touch_vis_step(&m, &in, 5000);
    CHECK(m.state == XBOX_TOUCH_VIS_SHOWN, "shown");
    in.edit = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 5001) == XBOX_TOUCH_VIS_EDIT, "edit");
    in.pads = 1;
    in.key_down = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 5002) == XBOX_TOUCH_VIS_EDIT, "a pad and a key left EDIT");
    in.menu_open = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 5003) == XBOX_TOUCH_VIS_EDIT, "the menu left EDIT");
    in.menu_open = 0;
    in.edit = 0;
    in.key_down = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 5004) == XBOX_TOUCH_VIS_HIDDEN_PAD, "end to hidden_pad");
    in.pads = 0;
    in.edit = 1;
    xbox_touch_vis_step(&m, &in, 5005);
    in.edit = 0;
    CHECK(xbox_touch_vis_step(&m, &in, 5006) == XBOX_TOUCH_VIS_SHOWN, "end to shown");
    in.enabled = 0;
    in.edit = 1;
    CHECK(xbox_touch_vis_step(&m, &in, 5007) == XBOX_TOUCH_VIS_OFF, "edit while off");

    /* The live model: begin through the glue, fingers to the editor, the
     * neutral pad, the menu's pointer while AWAY. */
    {
        struct xbox_touch_layout_def d;
        struct xbox_touch_snapshot s;
        struct xbox_touch_inputs li = inputs();
        const struct xbox_touch_item *a;
        XBOX_GAMEPAD g;
        InputRaw raw;
        DWORD pkt;
        int ls;
        shown();
        a = item(XBOX_TOUCH_A);
        xbox_TouchFingerDown(9, a->x, a->y);
        xbox_TouchRead(&raw, &pkt);
        CHECK(xbox_TouchLive(0), "live before the edit");
        xbox_TouchLayoutDefault(&d);
        CHECK(xbox_TouchEditBegin(&d, &d, &d) == 0, "begin");
        CHECK(xbox_TouchEditBegin(&d, &d, &d) < 0, "a second begin");
        CHECK(xbox_TouchStep(&li, 6000) == XBOX_TOUCH_VIS_EDIT && !xbox_TouchLive(0), "EDIT, not live");
        xbox_TouchGamepad(&g);
        CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 0, "A held into the editor");
        xbox_TouchSnapshot(&s);
        CHECK(s.shown && s.edit && s.nc == XBOX_TOUCH_TB_COUNT, "edit snapshot");
        ls = xbox_TouchLayoutFind(&d, XBOX_TOUCH_IN_LEFT_STICK);
        a = item(XBOX_TOUCH_LEFT_STICK);
        xbox_TouchFingerDown(1, a->x, a->y);
        xbox_TouchFingerMove(1, a->x + 40, a->y);
        xbox_TouchFingerUp(1, a->x + 40, a->y);
        CHECK(xbox_TouchEditor()->work.c[ls].x != d.c[ls].x, "a finger did not edit");
        xbox_TouchGamepad(&g);
        CHECK(g.sThumbLX == 0, "the editor's finger played the stick");
        CHECK(xbox_TouchWheel(a->x + 40, a->y, 1) && xbox_TouchEditor()->work.c[ls].size == 154,
              "wheel");
        /* Layouts: AWAY, and the menu's pointer while it is open. */
        {
            struct xbox_touch_rect r = xbox_touch_edit_tool(xbox_TouchEditor(), XBOX_TOUCH_TB_LAYOUTS);
            struct xbox_touch_layout_def got;
            xbox_TouchFingerDown(2, r.x, r.y);
            xbox_TouchFingerUp(2, r.x, r.y);
            xbox_TouchStep(&li, 6001);
            CHECK(xbox_TouchEditResult(&got) == XBOX_TOUCH_ER_LAYOUTS && got.c[ls].size == 154,
                  "Layouts through the slot");
            CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_AWAY, "state %d", xbox_TouchEditState());
            li.menu_open = 1;
            xbox_TouchStep(&li, 6002);
            xbox_TouchSnapshot(&s);
            CHECK(xbox_TouchMenuPointer() && !s.shown, "AWAY: the menu's pointer, nothing drawn");
            li.menu_open = 0;
        }
        {
            struct xbox_touch_edit_cmdv c;
            memset(&c, 0, sizeof c);
            c.cmd = XBOX_TOUCH_EC_RESUME;
            xbox_TouchEditCommand(&c);
            c.cmd = XBOX_TOUCH_EC_END;
            xbox_TouchEditCommand(&c);
        }
        CHECK(xbox_TouchStep(&li, 6003) == XBOX_TOUCH_VIS_SHOWN && xbox_TouchLive(0), "back to shown");
        CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_IDLE, "IDLE after END");
        (void)pkt;
    }
    xbox_TouchReset();
}

/* The ring and the slots under two threads: a menu thread sends nudges
 * numbered in dx and takes LAYOUTS results; the window thread syncs and
 * taps Layouts with a numbered size each time it is editing again. No
 * command is lost or reordered, and results come in order. */
#define STRESS_RESULTS 300
#define STRESS_NUDGES 20000
static int s_obs_next, s_obs_bad;
static void observe(const struct xbox_touch_edit_cmdv *c)
{
    if (!c || c->cmd != XBOX_TOUCH_EC_NUDGE)
        return;
    if (c->dx != s_obs_next)
        s_obs_bad++;
    s_obs_next = c->dx + 1;
}

static int s_stress_done;
static int s_stress_bad_res, s_stress_res;

#ifdef _WIN32
static DWORD WINAPI stress_menu(LPVOID arg)
#else
static void *stress_menu(void *arg)
#endif
{
    int sent = 0, expect = 0;
    unsigned long spins = 0;
    (void)arg;
    while ((sent < STRESS_NUDGES || s_stress_res < STRESS_RESULTS) && spins++ < 400000000ul) {
        struct xbox_touch_layout_def got;
        int r;
        if (sent < STRESS_NUDGES) {
            struct xbox_touch_edit_cmdv c;
            memset(&c, 0, sizeof c);
            c.cmd = XBOX_TOUCH_EC_NUDGE;
            c.dx = sent;
            if (xbox_TouchEditCommand(&c) == 0)
                sent++;
        }
        r = xbox_TouchEditResult(&got);
        if (r == XBOX_TOUCH_ER_LAYOUTS) {
            struct xbox_touch_edit_cmdv c;
            if ((int)got.c[0].size != 24 + expect % 300)
                s_stress_bad_res++;
            expect++;
            s_stress_res++;
            memset(&c, 0, sizeof c);
            c.cmd = XBOX_TOUCH_EC_RESUME;
            while (xbox_TouchEditCommand(&c) < 0)
                ;
        } else if (r != XBOX_TOUCH_ER_NONE) {
            s_stress_bad_res++;
        }
    }
    __atomic_store_n(&s_stress_done, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* The menu's Begin landing inside a Sync that read the request sequence
 * before it: the Sync must not store its IDLE over the begin, or the menu
 * ends an edit the next Sync starts anyway, with no one taking its
 * results. The observe hook runs between that read and the state store. */
static int s_race_begin;

static void race_observe(const struct xbox_touch_edit_cmdv *c)
{
    struct xbox_touch_layout_def d;
    (void)c;
    if (!s_race_begin)
        return;
    s_race_begin = 0;
    xbox_TouchLayoutDefault(&d);
    CHECK(xbox_TouchEditBegin(&d, &d, &d) == 0, "the racing begin was refused");
}

static void test_edit_begin_race(void)
{
    struct xbox_touch_layout_def d;
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    struct xbox_touch_edit_cmdv c;
    xbox_TouchEditReset();
    xbox_TouchLayoutDefault(&d);
    CHECK(xbox_TouchEditBegin(&d, &d, &d) == 0, "begin");
    xbox_TouchEditSync(&a, 1);
    memset(&c, 0, sizeof c);
    c.cmd = XBOX_TOUCH_EC_END;
    xbox_TouchEditCommand(&c);
    xbox_TouchEditSync(&a, 1);
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_IDLE, "IDLE after END");
    xbox_TouchEditObserveForTest(race_observe);
    s_race_begin = 1;
    c.cmd = XBOX_TOUCH_EC_RESUME;     /* nothing while IDLE: only the hook runs */
    xbox_TouchEditCommand(&c);
    xbox_TouchEditSync(&a, 1);
    xbox_TouchEditObserveForTest(NULL);
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_EDIT, "the begin read as ended: state %d",
          xbox_TouchEditState());
    xbox_TouchEditSync(&a, 1);
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_EDIT
              && xbox_TouchEditor()->state == XBOX_TOUCH_EDIT_EDIT,
          "the begin was not taken: state %d", xbox_TouchEditState());
    xbox_TouchEditReset();
}

/* The Begin landing after Sync's last request check, before its state
 * store: that Sync stores IDLE over the begin's EDIT. The next Sync takes
 * the begin, and a menu poll during its ring drain (taken == seq by then)
 * must read EDIT, not the stale IDLE, or the menu closes an edit whose
 * editor keeps every finger. The hook gets NULL in that gap. */
static int s_late_begin, s_late_seen = -1;

static void late_observe(const struct xbox_touch_edit_cmdv *c)
{
    struct xbox_touch_layout_def d;
    if (!c) {
        if (!s_late_begin)
            return;
        s_late_begin = 0;
        xbox_TouchLayoutDefault(&d);
        CHECK(xbox_TouchEditBegin(&d, &d, &d) == 0, "the late begin was refused");
        return;
    }
    s_late_seen = xbox_TouchEditState();
}

static void test_edit_begin_late(void)
{
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    struct xbox_touch_edit_cmdv c;
    xbox_TouchEditReset();
    xbox_TouchEditObserveForTest(late_observe);
    s_late_begin = 1;
    s_late_seen = -1;
    xbox_TouchEditSync(&a, 1);     /* IDLE: the begin lands before its store */
    CHECK(s_late_begin == 0, "the gap hook never ran");
    memset(&c, 0, sizeof c);
    c.cmd = XBOX_TOUCH_EC_RESUME;  /* EDIT stays EDIT: only the hook runs */
    xbox_TouchEditCommand(&c);
    xbox_TouchEditSync(&a, 1);
    xbox_TouchEditObserveForTest(NULL);
    CHECK(s_late_seen == XBOX_TOUCH_EDIT_EDIT, "a poll during the take read %d", s_late_seen);
    CHECK(xbox_TouchEditState() == XBOX_TOUCH_EDIT_EDIT
              && xbox_TouchEditor()->state == XBOX_TOUCH_EDIT_EDIT,
          "the late begin was not taken: state %d", xbox_TouchEditState());
    xbox_TouchEditReset();
}

/* A Replace refused for a full ring leaves no sequence behind: once the
 * window drains the ring, the next Replace goes through. */
static void test_edit_replace_full(void)
{
    struct xbox_touch_layout_def d, w;
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    struct xbox_touch_edit_cmdv c;
    int pushed = 0;
    xbox_TouchEditReset();
    xbox_TouchLayoutDefault(&d);
    xbox_TouchEditBegin(&d, &d, &d);
    xbox_TouchEditSync(&a, 1);
    memset(&c, 0, sizeof c);
    c.cmd = XBOX_TOUCH_EC_RESUME;
    while (xbox_TouchEditCommand(&c) == 0 && pushed < 100)
        pushed++;
    w = d;
    w.c[0].size = 100;
    CHECK(xbox_TouchEditReplace(&w, &w) < 0, "a Replace into a full ring (%d)", pushed);
    xbox_TouchEditSync(&a, 1);
    CHECK(xbox_TouchEditReplace(&w, &w) == 0, "busy for good after a full ring");
    xbox_TouchEditSync(&a, 1);
    CHECK(xbox_TouchEditor()->work.c[0].size == 100, "the Replace did not run: %g",
          (double)xbox_TouchEditor()->work.c[0].size);
    xbox_TouchEditReset();
}

static void test_edit_threads(void)
{
    struct xbox_touch_layout_def d;
    struct xbox_touch_area a = { 0, 0, 1000, 500, 1.0f };
    int k = 0;
    unsigned long loops = 0;
#ifdef _WIN32
    HANDLE th;
#else
    pthread_t th;
#endif
    xbox_TouchEditReset();
    xbox_TouchEditObserveForTest(observe);
    s_obs_next = s_obs_bad = 0;
    xbox_TouchLayoutDefault(&d);
    xbox_TouchEditBegin(&d, &d, &d);
    xbox_TouchEditSync(&a, 1);
#ifdef _WIN32
    th = CreateThread(NULL, 0, stress_menu, NULL, 0, NULL);
#else
    pthread_create(&th, NULL, stress_menu, NULL);
#endif
    while (!__atomic_load_n(&s_stress_done, __ATOMIC_ACQUIRE) && loops++ < 400000000ul) {
        struct xbox_touch_editor *e = xbox_TouchEditor();
        xbox_TouchEditSync(&a, 1);
        if (e->state == XBOX_TOUCH_EDIT_EDIT && !e->busy && e->result == XBOX_TOUCH_ER_NONE
            && k < STRESS_RESULTS) {
            struct xbox_touch_rect r = xbox_touch_edit_tool(e, XBOX_TOUCH_TB_LAYOUTS);
            e->work.c[0].size = (float)(24 + k % 300);
            k++;
            xbox_touch_edit_down(e, 1, r.x, r.y);
            xbox_touch_edit_up(e, 1, r.x, r.y);
        }
    }
#ifdef _WIN32
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
#else
    pthread_join(th, NULL);
#endif
    xbox_TouchEditSync(&a, 1);
    CHECK(s_stress_done, "the stress timed out");
    CHECK(s_obs_next == STRESS_NUDGES && !s_obs_bad, "commands: %d applied, %d out of order",
          s_obs_next, s_obs_bad);
    CHECK(s_stress_res == STRESS_RESULTS && !s_stress_bad_res, "results: %d taken, %d bad",
          s_stress_res, s_stress_bad_res);
    xbox_TouchEditObserveForTest(NULL);
    xbox_TouchEditReset();
}

int main(void)
{
    test_layout_defaults();
    test_layout_overrides();
    test_hits();
    test_math();
    test_fingers();
    test_machine();
    test_core();
    test_menu();
    test_tilt_centre();
    test_tilt_source();
    test_hidden();
    test_wide_window();
    test_hint();
    test_list_builtin();
    test_list_legacy();
    test_list_ops();
    test_list_clamps();
    test_list_quant();
    test_list_orient();
    test_play_copies();
    test_play_actions();
    test_edit_hits();
    test_edit_gestures();
    test_edit_results();
    test_edit_draw();
    test_edit_vis();
    test_edit_small_handle();
    test_edit_begin_race();
    test_edit_begin_late();
    test_edit_replace_full();
    test_edit_threads();
    printf("input_touch: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
