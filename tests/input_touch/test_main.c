/*
 * input_touch test: see CMakeLists.txt.
 *
 * The expected values are written from the spec (the touch-controls
 * design, D3 to D7, D11), not read back from touch.c's tables.
 */
#include "touch.h"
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
            const struct xbox_touch_item *i = &l.t[t];
            CHECK(i->shown, "%s: %s hidden by default", k_areas[a].name, xbox_TouchTargetName(t));
            CHECK(i->x - i->r >= sx - 0.01f && i->x + i->r <= sx + w + 0.01f
                      && i->y - i->r >= sy - 0.01f && i->y + i->r <= sy + h + 0.01f,
                  "%s: %s at (%.1f, %.1f) r %.1f leaves the safe area", k_areas[a].name,
                  xbox_TouchTargetName(t), i->x, i->y, i->r);
            for (int u = t + 1; u < XBOX_TOUCH_COUNT; u++) {
                const struct xbox_touch_item *j = &l.t[u];
                float d = hypotf(i->x - j->x, i->y - j->y);
                CHECK(d >= i->r + j->r, "%s: %s and %s overlap (%.1f apart, radii %.1f + %.1f)",
                      k_areas[a].name, xbox_TouchTargetName(t), xbox_TouchTargetName(u), d,
                      i->r, j->r);
            }
        }
        /* The face buttons sit inside their cluster and apart. */
        for (int t = XBOX_TOUCH_A; t <= XBOX_TOUCH_Y; t++) {
            const struct xbox_touch_item *i = &l.t[t], *f = &l.t[XBOX_TOUCH_FACE];
            CHECK(hypotf(i->x - f->x, i->y - f->y) + i->r <= f->r + 0.01f,
                  "%s: %s outside the face cluster", k_areas[a].name, xbox_TouchTargetName(t));
            for (int u = t + 1; u <= XBOX_TOUCH_Y; u++)
                CHECK(hypotf(i->x - l.t[u].x, i->y - l.t[u].y) >= i->r + l.t[u].r,
                      "%s: %s and %s overlap", k_areas[a].name, xbox_TouchTargetName(t),
                      xbox_TouchTargetName(u));
        }
    }
    /* Y at the top, B right, X left, A at the bottom. */
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 700, &l);
    CHECK(l.t[XBOX_TOUCH_Y].y < l.t[XBOX_TOUCH_A].y && l.t[XBOX_TOUCH_X].x < l.t[XBOX_TOUCH_B].x
              && fabsf(l.t[XBOX_TOUCH_A].x - l.t[XBOX_TOUCH_FACE].x) < 0.01f,
          "face diamond");
    CHECK(fabsf(l.t[XBOX_TOUCH_FACE].r - 85.0f) < 0.01f, "face size %.2f",
          l.t[XBOX_TOUCH_FACE].r);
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
    CHECK(xbox_TouchParsePlace(&c, "face", v, 2, err, sizeof err) == 0, "move: %s", err);
    v[0] = 0.2; v[1] = 0.5; v[2] = 200;
    CHECK(xbox_TouchParsePlace(&c, "left_stick", v, 3, err, sizeof err) == 0, "resize: %s", err);
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    CHECK(fabsf(l.t[XBOX_TOUCH_FACE].x - 500) < 0.01f && fabsf(l.t[XBOX_TOUCH_FACE].y - 200) < 0.01f,
          "moved face at (%.1f, %.1f)", l.t[XBOX_TOUCH_FACE].x, l.t[XBOX_TOUCH_FACE].y);
    CHECK(fabsf(l.t[XBOX_TOUCH_FACE].r - 85) < 0.01f, "move kept the size");
    CHECK(fabsf(l.t[XBOX_TOUCH_LEFT_STICK].r - 100) < 0.01f
              && fabsf(l.t[XBOX_TOUCH_LEFT_STICK].x - 200) < 0.01f,
          "resized stick r %.1f x %.1f", l.t[XBOX_TOUCH_LEFT_STICK].r, l.t[XBOX_TOUCH_LEFT_STICK].x);
    /* The centre is held so the control stays inside: 0,0 is a corner. */
    v[0] = 0; v[1] = 0;
    xbox_TouchParsePlace(&c, "start", v, 2, err, sizeof err);
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    CHECK(fabsf(l.t[XBOX_TOUCH_START].x - 24) < 0.01f && fabsf(l.t[XBOX_TOUCH_START].y - 24) < 0.01f,
          "corner start at (%.1f, %.1f)", l.t[XBOX_TOUCH_START].x, l.t[XBOX_TOUCH_START].y);

    /* Refusals: each leaves the config as it was. */
    keep = c;
    v[0] = 0.5; v[1] = 0.5; v[2] = 100;
    err[0] = 0;
    CHECK(xbox_TouchParsePlace(&c, "left_stik", v, 2, err, sizeof err) < 0 && err[0],
          "unknown control accepted");
    CHECK(xbox_TouchParsePlace(&c, "a", v, 2, err, sizeof err) < 0, "a face button is no control to move");
    CHECK(xbox_TouchParsePlace(&c, "dpad", v, 1, err, sizeof err) < 0, "one number accepted");
    CHECK(xbox_TouchParsePlace(&c, "dpad", v, 4, err, sizeof err) < 0, "four numbers accepted");
    v[0] = 1.5;
    CHECK(xbox_TouchParsePlace(&c, "dpad", v, 2, err, sizeof err) < 0, "x 1.5 accepted");
    v[0] = 0.5; v[1] = -0.1;
    CHECK(xbox_TouchParsePlace(&c, "dpad", v, 2, err, sizeof err) < 0, "y -0.1 accepted");
    v[1] = 0.5; v[2] = 10;
    CHECK(xbox_TouchParsePlace(&c, "dpad", v, 3, err, sizeof err) < 0, "size 10 accepted");
    v[2] = 500;
    CHECK(xbox_TouchParsePlace(&c, "dpad", v, 3, err, sizeof err) < 0, "size 500 accepted");
    CHECK(xbox_TouchParseHide(&c, "turbo", err, sizeof err) < 0, "hide turbo accepted");
    /* The menu button is the touch player's way into the menu. */
    CHECK(xbox_TouchParseHide(&c, "menu", err, sizeof err) < 0, "hide menu accepted");
    CHECK(!memcmp(&c, &keep, sizeof c), "a refusal changed the config");

    /* Hide: a control, one face button, the whole cluster. */
    CHECK(xbox_TouchParseHide(&c, "black", err, sizeof err) == 0, "hide black");
    CHECK(xbox_TouchParseHide(&c, "x", err, sizeof err) == 0, "hide x");
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    CHECK(!l.t[XBOX_TOUCH_BLACK].shown && l.t[XBOX_TOUCH_WHITE].shown, "black hidden alone");
    CHECK(!l.t[XBOX_TOUCH_X].shown && l.t[XBOX_TOUCH_A].shown && l.t[XBOX_TOUCH_Y].shown,
          "x hidden alone");
    CHECK(xbox_TouchHit(&l, l.t[XBOX_TOUCH_BLACK].x, l.t[XBOX_TOUCH_BLACK].y) < 0,
          "a hidden control takes a finger");
    xbox_TouchParseHide(&c, "face", err, sizeof err);
    xbox_TouchLayoutResolve(&c, 0, 0, 1000, 800, &l);
    for (int t = XBOX_TOUCH_A; t <= XBOX_TOUCH_Y; t++)
        CHECK(!l.t[t].shown, "face hidden, %s shown", xbox_TouchTargetName(t));

    /* Scale, and its clamp to 0.45 of the shorter side. */
    on_config(&c);
    c.scale = 0.5f;
    xbox_TouchLayoutResolve(&c, 0, 0, 1376, 1012, &l);
    CHECK(fabsf(l.t[XBOX_TOUCH_LEFT_STICK].r - 37.5f) < 0.01f, "scale 0.5: r %.2f",
          l.t[XBOX_TOUCH_LEFT_STICK].r);
    c.scale = 2.0f;
    xbox_TouchLayoutResolve(&c, 0, 0, 750, 381, &l);
    lim = 381 * 0.45f * 0.5f;
    CHECK(fabsf(l.t[XBOX_TOUCH_LEFT_STICK].r - lim) < 0.01f, "scale clamp: r %.2f, want %.2f",
          l.t[XBOX_TOUCH_LEFT_STICK].r, lim);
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
    a = &l.t[XBOX_TOUCH_A];
    b = &l.t[XBOX_TOUCH_B];
    ls = &l.t[XBOX_TOUCH_LEFT_STICK];
    CHECK(xbox_TouchHit(&l, a->x, a->y) == XBOX_TOUCH_A, "A at its centre");
    CHECK(xbox_TouchHit(&l, a->x + a->r * 1.2f, a->y + a->r * 0.3f) != XBOX_TOUCH_FACE,
          "the cluster itself is a target");
    /* The zones: 1.25 the drawn circle, a stick's 1.5. */
    CHECK(xbox_TouchHit(&l, ls->x + ls->r * 1.45f, ls->y) == XBOX_TOUCH_LEFT_STICK,
          "the stick's zone stops short of 1.5");
    CHECK(xbox_TouchHit(&l, ls->x, ls->y - ls->r * 1.55f) != XBOX_TOUCH_LEFT_STICK,
          "the stick's zone reaches past 1.5");
    {
        const struct xbox_touch_item *st = &l.t[XBOX_TOUCH_START];
        CHECK(xbox_TouchHit(&l, st->x, st->y + st->r * 1.2f) == XBOX_TOUCH_START,
              "start's zone at 1.2");
        CHECK(xbox_TouchHit(&l, st->x, st->y + st->r * 1.3f) < 0, "start's zone at 1.3");
    }
    /* The nearest centre in units of its zone: just off A towards B. */
    CHECK(xbox_TouchHit(&l, a->x + (b->x - a->x) * 0.45f, a->y + (b->y - a->y) * 0.45f)
              == XBOX_TOUCH_A,
          "nearer A");
    CHECK(xbox_TouchHit(&l, a->x + (b->x - a->x) * 0.55f, a->y + (b->y - a->y) * 0.55f)
              == XBOX_TOUCH_B,
          "nearer B");
    CHECK(xbox_TouchHit(&l, 375, 200) < 0, "the middle of the screen is a control");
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
    return &xbox_TouchLayout()->t[t];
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
            if (s.it[i].target == XBOX_TOUCH_A)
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
    CHECK(!l.t[XBOX_TOUCH_TILT_CENTRE].shown, "tilt_centre drawn with tilt off");
    CHECK(xbox_TouchHit(&l, l.t[XBOX_TOUCH_TILT_CENTRE].x, l.t[XBOX_TOUCH_TILT_CENTRE].y)
              != XBOX_TOUCH_TILT_CENTRE, "tilt_centre hit with tilt off");
    c.tilt = 1;
    c.hidden = 1u << XBOX_TOUCH_TILT_CENTRE;
    xbox_TouchLayoutResolve(&c, 0, 0, 750, 381, &l);
    CHECK(!l.t[XBOX_TOUCH_TILT_CENTRE].shown, "hide works on tilt_centre");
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
                xbox_TouchParsePlace(&c, "white", white, 3, err, sizeof err);
            xbox_TouchLayoutResolve(&c, 0, 0, 750, 381, &l);
            tc = &l.t[XBOX_TOUCH_TILT_CENTRE];
            for (unsigned i = 0; i < sizeof k_near / sizeof k_near[0]; i++) {
                const struct xbox_touch_item *o = &l.t[k_near[i]];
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
              "%s: %s at (%.1f, %.1f) leaves the window", name, xbox_TouchTargetName(d->target),
              d->x, d->y);
        CHECK(xbox_TouchHit(l, d->x, d->y) == d->target, "%s: a finger on the drawn %s hits %d",
              name, xbox_TouchTargetName(d->target), xbox_TouchHit(l, d->x, d->y));
        switch (d->target) {
        case XBOX_TOUCH_RIGHT_STICK: case XBOX_TOUCH_RIGHT_TRIGGER: case XBOX_TOUCH_BLACK:
        case XBOX_TOUCH_RIGHT_THUMB: case XBOX_TOUCH_A: case XBOX_TOUCH_B: case XBOX_TOUCH_X:
        case XBOX_TOUCH_Y:
            right++;
            CHECK(d->x > w * 0.5f, "%s: %s at x %.1f, not in the right half", name,
                  xbox_TouchTargetName(d->target), d->x);
            break;
        }
        /* Pressed through the fingers' path, as touch_sdl.c feeds it. */
        if (d->target == XBOX_TOUCH_A || d->target == XBOX_TOUCH_RIGHT_TRIGGER) {
            xbox_TouchFingerDown(id, d->x, d->y);
            xbox_TouchGamepad(&g);
            CHECK(d->target == XBOX_TOUCH_A ? g.bAnalogButtons[XBOX_BUTTON_A] == 255
                                            : g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255,
                  "%s: a finger on %s did not press it", name, xbox_TouchTargetName(d->target));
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
    printf("input_touch: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
