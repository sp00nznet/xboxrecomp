/*
 * input_joy test: see CMakeLists.txt.
 *
 * The expected values are worked from the spec (openspec change
 * input-wheel D3, D5, D7, D9), not read back from joy.c.
 */
#include "joy.h"
#include "input_backend.h"
#include "input_map.h"
#include "pad_map.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

#define NEAR(a, b) (fabsf((float)(a) - (float)(b)) < 1e-4f)

static struct xbox_joy_bind bind(int target, int mode, int invert, float range, float dead,
                                 float min)
{
    struct xbox_joy_bind b;
    xbox_JoyBindDefaults(&b, mode);
    b.target = (uint8_t)target;
    b.invert = (uint8_t)invert;
    b.range = range;
    b.dead_zone = dead;
    b.min = min;
    return b;
}

/* ── names and keys ─────────────────────────────────────────────────── */

static void test_names(void)
{
    char buf[32];

    CHECK(!strcmp(xbox_JoySourceName(XBOX_JOY_SRC_AXIS(2), buf, sizeof buf), "axis2"), "axis2");
    CHECK(!strcmp(xbox_JoySourceName(XBOX_JOY_SRC_BUTTON(12), buf, sizeof buf), "button12"),
          "button12");
    CHECK(!strcmp(xbox_JoySourceName(XBOX_JOY_SRC_HAT(1, XBOX_JOY_DIR_LEFT), buf, sizeof buf),
                  "hat1_left"), "hat1_left: %s", buf);
    for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++)
        CHECK(xbox_JoySourceFromName(xbox_JoySourceName(s, buf, sizeof buf)) == s,
              "source %d round trip (%s)", s, buf);
    CHECK(xbox_JoySourceFromName("axis16") == -1, "axis16 is past the axes");
    CHECK(xbox_JoySourceFromName("button64") == -1, "button64 is past the buttons");
    CHECK(xbox_JoySourceFromName("hat0_middle") == -1, "a hat has four directions");
    CHECK(xbox_JoySourceFromName("axis") == -1 && xbox_JoySourceFromName("axis1x") == -1,
          "an index, all of it");
    CHECK(!strcmp(xbox_JoySourceLabel(XBOX_JOY_SRC_HAT(0, XBOX_JOY_DIR_UP), buf, sizeof buf),
                  "Hat up"), "the first hat has no number: %s", buf);
    CHECK(!strcmp(xbox_JoySourceLabel(XBOX_JOY_SRC_BUTTON(3), buf, sizeof buf), "Button 3"),
          "Button 3");

    for (int t = 0; t < XBOX_JOY_T_COUNT; t++)
        CHECK(xbox_JoyTargetFromName(xbox_JoyTargetName(t)) == t, "target %d round trip (%s)", t,
              xbox_JoyTargetName(t));
    CHECK(xbox_JoyTargetFromName("A") == XBOX_JOY_T_CONTROL + INPUT_A, "names ignore case");
    CHECK(xbox_JoyTargetFromName("left_stick_up") == -1, "the keyboard's stick keys are not"
          " targets");
    CHECK(xbox_JoyTargetFromName("left_y-") == XBOX_JOY_T_LEFT_Y_NEG, "left_y-");
    CHECK(xbox_JoyTargetAxisOf(XBOX_JOY_T_RIGHT_Y_NEG) == XBOX_JOY_T_RIGHT_Y, "a half's axis");
    CHECK(xbox_JoyTargetIsAnalog(XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER)
          && !xbox_JoyTargetIsAnalog(XBOX_JOY_T_CONTROL + INPUT_START), "analog controls");
    for (int m = 0; m < XBOX_JOY_MODE_COUNT; m++)
        CHECK(xbox_JoyModeFromName(xbox_JoyModeName(m)) == m, "mode %d round trip", m);
    CHECK(xbox_JoyModeFromName("half") == -1, "unknown mode");

    {
        char key[XBOX_JOY_KEY_LEN];
        uint8_t g[16];
        for (int i = 0; i < 16; i++)
            g[i] = (uint8_t)(i * 17);
        xbox_JoyKey(0x046d, 0xc24f, g, key);
        CHECK(!strcmp(key, "046d_c24f"), "the G29's key: %s", key);
        CHECK(xbox_JoyKeyValid(key), "valid");
        xbox_JoyKey(0, 0, g, key);
        CHECK(!strcmp(key, "guid_00112233445566778899aabbccddeeff"), "no vendor: the GUID: %s",
              key);
        CHECK(xbox_JoyKeyValid(key), "a guid key is valid");
        CHECK(!xbox_JoyKeyValid("046d-c24f") && !xbox_JoyKeyValid("046d_c24") &&
              !xbox_JoyKeyValid("guid_00") && !xbox_JoyKeyValid("046g_c24f"), "bad keys");
    }
}

/* ── the axis maths (D5) ────────────────────────────────────────────── */

static void test_axis(void)
{
    struct xbox_joy_bind b;
    float in, prev;

    /* full: signed, ends exact, -32768 is -1 and no overflow. */
    b = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 1, 0, 0);
    CHECK(NEAR(xbox_JoyAxisOut(32767, &b, NULL), 1.0f), "full right");
    CHECK(NEAR(xbox_JoyAxisOut(-32768, &b, NULL), -1.0f), "full left at -32768");
    CHECK(NEAR(xbox_JoyAxisOut(-32767, &b, NULL), -1.0f), "full left at -32767");
    CHECK(NEAR(xbox_JoyAxisOut(0, &b, NULL), 0.0f), "centre");
    CHECK(NEAR(xbox_JoyAxisOut(16384, &b, &in), 16384.0f / 32767.0f) && NEAR(in, 16384.0f / 32767.0f),
          "linear, in reported");
    /* invert after the read. */
    b.invert = 1;
    CHECK(NEAR(xbox_JoyAxisOut(32767, &b, NULL), -1.0f), "inverted");
    /* dead zone 0.1, range 0.5, minimum 0.2. */
    b = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 0.5f, 0.1f, 0.2f);
    CHECK(xbox_JoyAxisOut((int16_t)(0.1f * 32767), &b, NULL) == 0.0f, "at the dead zone: 0");
    CHECK(xbox_JoyAxisOut((int16_t)(-0.05f * 32767), &b, NULL) == 0.0f, "inside it: 0");
    {
        float o = xbox_JoyAxisOut((int16_t)(0.1f * 32767) + 40, &b, NULL);
        CHECK(o >= 0.2f && o < 0.21f, "just past it: the minimum (%f)", (double)o);
    }
    CHECK(NEAR(xbox_JoyAxisOut((int16_t)(0.3f * 32767), &b, NULL), 0.2f + 0.8f * 0.5f),
          "halfway from dead zone to range");
    CHECK(NEAR(xbox_JoyAxisOut((int16_t)(0.5f * 32767) + 1, &b, NULL), 1.0f), "full at the range");
    CHECK(NEAR(xbox_JoyAxisOut(32767, &b, NULL), 1.0f), "saturated past it");
    CHECK(NEAR(xbox_JoyAxisOut(-32768, &b, NULL), -1.0f), "both sides");

    /* A minimum with the dead zone left at 0: a centre jittering by a few
     * LSB (or resting at -1) must not jump to +-min; past the floor it does. */
    b = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 1, 0, 0.25f);
    CHECK(xbox_JoyAxisOut(-1, &b, NULL) == 0.0f && xbox_JoyAxisOut(2, &b, NULL) == 0.0f &&
              xbox_JoyAxisOut(-60, &b, NULL) == 0.0f,
          "minimum: centre jitter reads 0");
    {
        float o = xbox_JoyAxisOut((int16_t)(XBOX_JOY_MIN_DEAD * 32767) + 40, &b, NULL);
        CHECK(o >= 0.25f && o < 0.26f, "minimum: just past the floor (%f)", (double)o);
    }
    b.min = 0;
    CHECK(xbox_JoyAxisOut(2, &b, NULL) > 0.0f, "no minimum: no floor");

    /* pedal: 0 at rest (-32768), 1 pressed; inverted it rests at +32767. */
    b = bind(XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER, XBOX_JOY_MODE_PEDAL, 0, 1, 0.02f, 0);
    CHECK(xbox_JoyAxisOut(-32768, &b, NULL) == 0.0f, "pedal at rest");
    CHECK(NEAR(xbox_JoyAxisOut(32767, &b, NULL), 1.0f), "pedal pressed");
    CHECK(NEAR(xbox_JoyAxisOut(0, &b, NULL), (0.5f - 0.02f) / 0.98f), "pedal half way");
    b.invert = 1;
    CHECK(xbox_JoyAxisOut(32767, &b, NULL) == 0.0f, "inverted pedal at rest");
    CHECK(NEAR(xbox_JoyAxisOut(-32768, &b, NULL), 1.0f), "inverted pedal pressed");
    /* upper and lower: two pedals sharing a centred axis. */
    b = bind(XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER, XBOX_JOY_MODE_UPPER, 0, 1, 0, 0);
    CHECK(NEAR(xbox_JoyAxisOut(32767, &b, NULL), 1.0f) && xbox_JoyAxisOut(-32768, &b, NULL) == 0,
          "upper");
    b.mode = XBOX_JOY_MODE_LOWER;
    CHECK(NEAR(xbox_JoyAxisOut(-32768, &b, NULL), 1.0f) && xbox_JoyAxisOut(32767, &b, NULL) == 0,
          "lower");

    /* Every mode is monotonic over a sweep, and stays in its range. */
    for (int m = 0; m < XBOX_JOY_MODE_COUNT; m++) {
        int ok = 1, inrange = 1;
        b = bind(XBOX_JOY_T_LEFT_X, m, 0, 0.7f, 0.05f, 0.25f);
        prev = -2;
        for (long v = -32768; v <= 32767; v += 97) {
            float o = xbox_JoyAxisOut((int16_t)v, &b, NULL);
            if (m == XBOX_JOY_MODE_LOWER)
                o = -o;         /* lower grows as the axis falls */
            if (o < prev - 1e-6f)
                ok = 0;
            if (o < -1 || o > 1)
                inrange = 0;
            prev = o;
        }
        CHECK(ok && inrange, "mode %s monotonic and in range", xbox_JoyModeName(m));
    }

    /* The clamps. */
    {
        int c;
        CHECK(xbox_JoyClampDead(0.7, &c) == 0.5f && c, "dead zone over 0.5");
        CHECK(xbox_JoyClampDead(-1, &c) == 0.0f && c, "dead zone under 0");
        CHECK(NEAR(xbox_JoyClampRange(0.1, 0.2f, &c), 0.25f) && c, "range under dead + 0.05");
        CHECK(xbox_JoyClampRange(1.5, 0, &c) == 1.0f && c, "range over 1");
        CHECK(xbox_JoyClampRange(NAN, 0, &c) == 1.0f && c, "range not a number");
        CHECK(xbox_JoyClampMin(0.6, &c) == 0.5f && c, "minimum over 0.5");
        CHECK(NEAR(xbox_JoyClampMin(0.3, &c), 0.3f) && !c, "a good minimum");
        CHECK(xbox_JoyDeadDefault(XBOX_JOY_MODE_FULL) == 0.0f
              && NEAR(xbox_JoyDeadDefault(XBOX_JOY_MODE_PEDAL), 0.02f), "dead zone defaults");
    }
}

/* ── targets and the merge (D3, D5) ─────────────────────────────────── */

static void test_targets(void)
{
    XBOX_GAMEPAD g;

    memset(&g, 0, sizeof g);
    xbox_JoyWrite(&g, XBOX_JOY_T_LEFT_X, -1.0f, 50);
    CHECK(g.sThumbLX == -32767, "stick axis full left: %d", g.sThumbLX);
    xbox_JoyWrite(&g, XBOX_JOY_T_LEFT_X, 0.5f, 50);
    CHECK(g.sThumbLX == -32767, "the larger magnitude stays");
    xbox_JoyWrite(&g, XBOX_JOY_T_LEFT_Y_NEG, 0.5f, 50);
    CHECK(g.sThumbLY == -16384, "a half's sign: %d", g.sThumbLY);
    xbox_JoyWrite(&g, XBOX_JOY_T_RIGHT_X_POS, -1.0f, 50);
    CHECK(g.sThumbRX == 32767, "a half takes |out|");
    xbox_JoyWrite(&g, XBOX_JOY_T_CONTROL + INPUT_A, 0.5f, 50);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 128, "A pressure: %u", g.bAnalogButtons[0]);
    xbox_JoyWrite(&g, XBOX_JOY_T_CONTROL + INPUT_LEFT_TRIGGER, -1.0f, 50);
    CHECK(g.bAnalogButtons[XBOX_BUTTON_LTRIGGER] == 255, "a full axis on a trigger: |out|");
    xbox_JoyWrite(&g, XBOX_JOY_T_CONTROL + INPUT_START, 0.49f, 50);
    CHECK(!(g.wButtons & XBOX_GAMEPAD_START), "under the threshold");
    xbox_JoyWrite(&g, XBOX_JOY_T_CONTROL + INPUT_START, 0.5f, 50);
    CHECK(g.wButtons & XBOX_GAMEPAD_START, "at the threshold");
    xbox_JoyWrite(&g, XBOX_JOY_T_CONTROL + INPUT_DPAD_LEFT, 1.0f, 50);
    CHECK(g.wButtons & XBOX_GAMEPAD_DPAD_LEFT, "D-pad");

    /* The merge: a pad stick resting at (0, 1200) and a wheel's X. */
    {
        XBOX_GAMEPAD pad, wheel;
        memset(&pad, 0, sizeof pad);
        memset(&wheel, 0, sizeof wheel);
        pad.sThumbLY = 1200;
        pad.sThumbLX = 300;
        pad.wButtons = XBOX_GAMEPAD_BACK;
        pad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] = 200;
        wheel.sThumbLX = -9000;
        wheel.wButtons = XBOX_GAMEPAD_START;
        wheel.bAnalogButtons[XBOX_BUTTON_RTRIGGER] = 100;
        wheel.bAnalogButtons[XBOX_BUTTON_A] = 255;
        xbox_JoyMerge(&pad, &wheel);
        CHECK(pad.sThumbLX == -9000 && pad.sThumbLY == 1200, "per axis: (%d, %d)", pad.sThumbLX,
              pad.sThumbLY);
        CHECK(pad.wButtons == (XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_START), "buttons ORed");
        CHECK(pad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 200
              && pad.bAnalogButtons[XBOX_BUTTON_A] == 255, "analogs maxed");
        wheel.sThumbLX = 9000;
        pad.sThumbLX = -9000;
        xbox_JoyMerge(&pad, &wheel);
        CHECK(pad.sThumbLX == -9000, "the destination wins a tie");
    }

    /* A whole device: steering, pedals, buttons and a hat. */
    {
        struct xbox_joy_config c;
        struct xbox_joy_dev_cfg *d;
        struct xbox_joy_raw raw;
        xbox_JoyConfigDefaults(&c);
        d = xbox_JoyConfigAdd(&c, "046d_c24f");
        CHECK(d && d->player == 1 && !xbox_JoyDevBound(d), "a new table: player 1, nothing bound");
        d->src[0] = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 0.5f, 0, 0);
        d->src[2] = bind(XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER, XBOX_JOY_MODE_PEDAL, 1, 1, 0.02f,
                         0);
        d->src[XBOX_JOY_SRC_BUTTON(0)].target = XBOX_JOY_T_CONTROL + INPUT_A;
        d->src[XBOX_JOY_SRC_BUTTON(1)].target = XBOX_JOY_T_LEFT_X_NEG;
        d->src[XBOX_JOY_SRC_HAT(0, XBOX_JOY_DIR_UP)].target = XBOX_JOY_T_CONTROL + INPUT_DPAD_UP;
        d->src[40].target = XBOX_JOY_T_CONTROL + INPUT_B;    /* button 24: past the device's */
        CHECK(xbox_JoyDevBound(d) == 6, "six bound");
        memset(&raw, 0, sizeof raw);
        raw.naxes = 6;
        raw.nbuttons = 16;
        raw.nhats = 1;
        raw.axis[0] = 8192;             /* a quarter turn: half of range 0.5 */
        raw.axis[2] = 32767;            /* the pedal at rest (inverted) */
        raw.buttons = 1u | (1ull << 24);
        raw.hat[0] = XBOX_JOY_HAT_UP | XBOX_JOY_HAT_RIGHT;
        xbox_JoyMapDevice(d, &raw, 50, &g);
        CHECK(g.sThumbLX == 16384, "steering through the range: %d", g.sThumbLX);
        CHECK(g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 0, "the pedal at rest");
        CHECK(g.bAnalogButtons[XBOX_BUTTON_A] == 255 && g.bAnalogButtons[XBOX_BUTTON_B] == 0,
              "button 0 is A; button 24 is past the device's 16");
        CHECK(g.wButtons == XBOX_GAMEPAD_DPAD_UP, "the hat's up: 0x%x", g.wButtons);
        raw.axis[2] = -32768;
        raw.buttons = 2;                /* button 1: a full left */
        xbox_JoyMapDevice(d, &raw, 50, &g);
        CHECK(g.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255, "pedal down");
        CHECK(g.sThumbLX == -32767, "a button on left_x- wins over the steering: %d", g.sThumbLX);
    }
}

/* ── capture (D7) ───────────────────────────────────────────────────── */

static struct xbox_joy_raw s_cap_raw[2];
static int s_cap_ok[2] = { 1, 0 };

static int frames(struct xbox_joy_capture *c, uint64_t *t, int n, struct xbox_joy_pick *p)
{
    int r = 0;
    for (int i = 0; i < n && !r; i++) {
        *t += 16;
        r = xbox_JoyCaptureStep(c, s_cap_raw, s_cap_ok, 2, *t, p);
    }
    return r;
}

static void cap_reset(int16_t rest2)
{
    memset(s_cap_raw, 0, sizeof s_cap_raw);
    s_cap_raw[0].naxes = 4;
    s_cap_raw[0].nbuttons = 8;
    s_cap_raw[0].nhats = 1;
    s_cap_raw[0].axis[2] = rest2;
    s_cap_raw[0].axis[3] = rest2;
}

static void test_capture(void)
{
    struct xbox_joy_capture c;
    struct xbox_joy_pick p;
    uint64_t t = 1000;
    int r;

    /* A wheel turned right and held: full, not inverted, after 400 ms. */
    cap_reset(-32768);
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_LEFT_X, t);
    CHECK(frames(&c, &t, 25, &p) == 0, "nothing moves: waiting");
    s_cap_raw[0].axis[0] = 20000;
    r = frames(&c, &t, 20, &p);
    CHECK(r == 0, "held under 400 ms: still waiting");
    r = frames(&c, &t, 10, &p);
    CHECK(r == 1 && p.src == XBOX_JOY_SRC_AXIS(0) && p.mode == XBOX_JOY_MODE_FULL && !p.invert
          && p.target == XBOX_JOY_T_LEFT_X, "wheel right: r=%d src=%d mode=%d inv=%d", r, p.src,
          p.mode, p.invert);

    /* Turned the other way and let go: inverted, on the release. */
    cap_reset(-32768);
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_LEFT_X, t);
    frames(&c, &t, 25, &p);
    s_cap_raw[0].axis[0] = -25000;
    frames(&c, &t, 3, &p);
    s_cap_raw[0].axis[0] = -1000;
    r = frames(&c, &t, 1, &p);
    CHECK(r == 1 && p.src == 0 && p.invert, "wheel left, let go: inverted (r=%d)", r);

    /* A pedal resting at +32767 asked for the right trigger: pedal,
     * inverted. One resting at -32768: pedal, not inverted. */
    cap_reset(32767);
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER, t);
    frames(&c, &t, 25, &p);
    s_cap_raw[0].axis[2] = -20000;
    r = frames(&c, &t, 40, &p);
    CHECK(r == 1 && p.src == 2 && p.mode == XBOX_JOY_MODE_PEDAL && p.invert
          && p.target == XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER, "pedal from +32767");
    cap_reset(-32768);
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_CONTROL + INPUT_LEFT_TRIGGER, t);
    frames(&c, &t, 25, &p);
    s_cap_raw[0].axis[3] = 10000;
    r = frames(&c, &t, 40, &p);
    CHECK(r == 1 && p.src == 3 && p.mode == XBOX_JOY_MODE_PEDAL && !p.invert, "pedal from -32768");

    /* A pedal asked for a stick axis: pedal on the half the prompt named. */
    cap_reset(-32768);
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_LEFT_Y, t);
    frames(&c, &t, 25, &p);
    s_cap_raw[0].axis[3] = 0;
    r = frames(&c, &t, 40, &p);
    CHECK(r == 1 && p.mode == XBOX_JOY_MODE_PEDAL && p.target == XBOX_JOY_T_LEFT_Y_POS,
          "a throttle on the stick's Y: target %d", p.target);

    /* Combined pedals on a centred axis: upper or lower by the move. */
    cap_reset(-32768);
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_CONTROL + INPUT_LEFT_TRIGGER, t);
    frames(&c, &t, 25, &p);
    s_cap_raw[0].axis[1] = -30000;
    r = frames(&c, &t, 40, &p);
    CHECK(r == 1 && p.src == 1 && p.mode == XBOX_JOY_MODE_LOWER, "combined: lower");
    xbox_JoyInferAxis(XBOX_JOY_T_CONTROL + INPUT_A, 0, 20000, &p);
    CHECK(p.mode == XBOX_JOY_MODE_UPPER && !p.invert, "combined: upper");

    /* Two axes moved: the larger wins. */
    cap_reset(-32768);
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_LEFT_X, t);
    frames(&c, &t, 25, &p);
    s_cap_raw[0].axis[0] = 17000;
    s_cap_raw[0].axis[1] = 30000;
    r = frames(&c, &t, 40, &p);
    CHECK(r == 1 && p.src == 1, "the larger move wins: src %d", p.src);

    /* A button binds at once; one held at arm waits for its release. */
    cap_reset(-32768);
    s_cap_raw[0].buttons = 1u << 3;
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_CONTROL + INPUT_A, t);
    CHECK(frames(&c, &t, 5, &p) == 0, "held at arm: not bound");
    s_cap_raw[0].buttons = 0;
    frames(&c, &t, 1, &p);
    s_cap_raw[0].buttons = 1u << 3;
    r = frames(&c, &t, 1, &p);
    CHECK(r == 1 && p.src == XBOX_JOY_SRC_BUTTON(3) && p.target == XBOX_JOY_T_CONTROL + INPUT_A,
          "pressed again: button 3");

    /* A hat direction, on the second device. */
    cap_reset(-32768);
    s_cap_raw[1].nhats = 1;
    s_cap_ok[1] = 1;
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_CONTROL + INPUT_DPAD_DOWN, t);
    frames(&c, &t, 2, &p);
    s_cap_raw[1].hat[0] = XBOX_JOY_HAT_DOWN;
    r = frames(&c, &t, 1, &p);
    CHECK(r == 1 && p.dev == 1 && p.src == XBOX_JOY_SRC_HAT(0, XBOX_JOY_DIR_DOWN), "hat down");
    s_cap_ok[1] = 0;

    /* A wheel still self-centring at arm: its first 300 ms are rest. */
    cap_reset(-32768);
    s_cap_raw[0].axis[0] = 30000;
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_LEFT_X, t);
    frames(&c, &t, 5, &p);
    s_cap_raw[0].axis[0] = 0;
    CHECK(frames(&c, &t, 30, &p) == 0, "the spring back is not a move");

    /* Nothing for 10 s: given up. */
    cap_reset(-32768);
    xbox_JoyCaptureStart(&c, XBOX_JOY_T_LEFT_X, t);
    r = frames(&c, &t, 700, &p);
    CHECK(r == -1, "the timeout: %d", r);
}

/* ── DirectInput's pure helpers (D9) ────────────────────────────────── */

static void test_dinput(void)
{
    uint16_t v = 0, p = 0;

    CHECK(xbox_JoyPovToHat(0xFFFFFFFFu) == 0 && xbox_JoyPovToHat(0xFFFF) == 0, "centred");
    CHECK(xbox_JoyPovToHat(0) == XBOX_JOY_HAT_UP, "up");
    CHECK(xbox_JoyPovToHat(4500) == (XBOX_JOY_HAT_UP | XBOX_JOY_HAT_RIGHT), "up-right");
    CHECK(xbox_JoyPovToHat(9000) == XBOX_JOY_HAT_RIGHT, "right");
    CHECK(xbox_JoyPovToHat(18000) == XBOX_JOY_HAT_DOWN, "down");
    CHECK(xbox_JoyPovToHat(27000) == XBOX_JOY_HAT_LEFT, "left");
    CHECK(xbox_JoyPovToHat(35999) == XBOX_JOY_HAT_UP, "just short of a turn: up");
    CHECK(xbox_JoyPovToHat(2249) == XBOX_JOY_HAT_UP && xbox_JoyPovToHat(2250) ==
          (XBOX_JOY_HAT_UP | XBOX_JOY_HAT_RIGHT), "the sector edge");
    CHECK(xbox_JoyNameIsXInput("\\\\?\\HID#VID_045E&PID_028E&IG_00#7&1&0&0000#{...}"),
          "an XInput pad");
    CHECK(!xbox_JoyNameIsXInput("\\\\?\\HID#VID_046D&PID_C24F#7&2&0&0000#{...}"), "a G29");
    CHECK(xbox_JoyNameVidPid("\\\\?\\HID#vid_046d&pid_c24f#7", &v, &p) && v == 0x046d
          && p == 0xc24f, "vid and pid: %04x %04x", v, p);
    CHECK(!xbox_JoyNameVidPid("\\\\?\\HID#VID_046D", &v, &p), "no pid");
}

/* ── through the input core (D3, D8) ────────────────────────────────── */

static uint64_t f_now = 5000;
static int f_plugged[2];
static XBOX_GAMEPAD f_pad[2];
static DWORD f_packet[2];
static int f_dev_on[2];
static struct xbox_joy_raw f_dev[2];
static int f_reads;

static void f_init(void) {}
static DWORD f_get_raw(DWORD p, InputRaw *raw, DWORD *packet, int extras)
{
    (void)extras;
    if (p > 1 || !f_plugged[p])
        return ERROR_DEVICE_NOT_CONNECTED;
    xbox_PadRawFromGamepad(&f_pad[p], 0, raw);
    *packet = f_packet[p];
    return ERROR_SUCCESS;
}
static DWORD f_set_rc = ERROR_SUCCESS;
static DWORD f_set(DWORD p, const XBOX_VIBRATION *v) { (void)p; (void)v; return f_set_rc; }
static int f_kb(XBOX_INPUT_STATE *s) { (void)s; return 0; }
static uint64_t f_clock(void) { return f_now; }
static DWORD f_joy_read(int dev, struct xbox_joy_raw *raw)
{
    f_reads++;
    if (dev < 0 || dev > 1 || !f_dev_on[dev])
        return ERROR_DEVICE_NOT_CONNECTED;
    *raw = f_dev[dev];
    return ERROR_SUCCESS;
}

static const xbox_input_backend k_fake = { f_init, f_get_raw, f_set, f_kb, f_clock, NULL, NULL,
                                           NULL, NULL, f_joy_read, NULL };
/* input_core.c's default; never called here. */
const xbox_input_backend xbox_input_host_backend = { NULL, f_get_raw, f_set, NULL, f_clock, NULL,
                                                     NULL, NULL, NULL, NULL, NULL };

static void read_both(XBOX_INPUT_STATE st[2], DWORD rc[2])
{
    for (DWORD p = 0; p < 2; p++) {
        memset(&st[p], 0, sizeof st[p]);
        rc[p] = xbox_InputGetPadState(p, &st[p]);
    }
}

static void test_core(void)
{
    struct xbox_joy_config c;
    struct xbox_joy_dev_cfg *d;
    XBOX_INPUT_STATE a[2], b[2];
    DWORD ra[2], rb[2], pk;

    xbox_InputSetBackend(&k_fake);
    xbox_JoyReset();
    memset(f_dev, 0, sizeof f_dev);
    snprintf(f_dev[0].key, sizeof f_dev[0].key, "046d_c24f");
    f_dev[0].naxes = 3;
    f_dev[0].nbuttons = 8;
    f_dev[0].axis[0] = 16384;
    f_dev[0].axis[2] = 32767;
    snprintf(f_dev[1].key, sizeof f_dev[1].key, "1234_0001");
    f_dev[1].naxes = 2;
    f_dev[1].nbuttons = 4;

    /* A pad on slot 0, nothing on 1; no binding: the hook stays NULL and
     * nothing is read from the devices. */
    f_plugged[0] = 1;
    f_pad[0].sThumbLY = 1200;
    f_packet[0] = 7;
    f_dev_on[0] = f_dev_on[1] = 1;
    f_reads = 0;
    read_both(a, ra);
    xbox_JoyConfigDefaults(&c);
    xbox_JoyConfigAdd(&c, "046d_c24f");         /* a table with no binding */
    xbox_JoySetConfig(&c);
    read_both(b, rb);
    CHECK(f_reads == 0, "no binding: the devices are never read (%d)", f_reads);
    CHECK(!memcmp(a, b, sizeof a) && ra[0] == rb[0] && ra[1] == rb[1],
          "no binding: every read bit for bit as without it");
    CHECK(ra[0] == ERROR_SUCCESS && ra[1] == ERROR_DEVICE_NOT_CONNECTED, "the pad on 0 only");

    /* The wheel bound on player 2: slot 1 connected by the wheel alone. */
    d = xbox_JoyConfigFind(&c, "046d_c24f");
    d->player = 2;
    d->src[0] = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 1, 0, 0);
    d->src[2] = bind(XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER, XBOX_JOY_MODE_PEDAL, 1, 1, 0.02f, 0);
    xbox_JoySetConfig(&c);
    f_now += XBOX_INPUT_PROBE_MS;
    read_both(b, rb);
    CHECK(!memcmp(&a[0], &b[0], sizeof a[0]) && rb[0] == ra[0],
          "slot 0 unchanged by a wheel on player 2");
    CHECK(rb[1] == ERROR_SUCCESS && b[1].Gamepad.sThumbLX == 16384
          && b[1].Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 0,
          "slot 1 by the wheel alone: rc %lu LX %d", (unsigned long)rb[1], b[1].Gamepad.sThumbLX);
    CHECK(xbox_InputIsConnected(1), "connected");
    pk = b[1].dwPacketNumber;
    read_both(b, rb);
    CHECK(b[1].dwPacketNumber == pk, "an idle wheel keeps its packet");
    f_dev[0].axis[2] = 0;               /* half the pedal */
    read_both(b, rb);
    CHECK(b[1].dwPacketNumber == pk + 1 && b[1].Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] > 100,
          "a wheel-only change moves the packet (%lu -> %lu)", (unsigned long)pk,
          (unsigned long)b[1].dwPacketNumber);
    /* Unplugged: the slot disconnects at the next probe. */
    f_dev_on[0] = 0;
    xbox_InputJoyChanged();
    read_both(b, rb);
    CHECK(rb[1] == ERROR_DEVICE_NOT_CONNECTED && !xbox_InputIsConnected(1), "unplugged");
    f_dev_on[0] = 1;

    /* On player 1 beside the pad: the steering merges per axis, the pad's
     * own Y stays, and the pad's packet moves by the wheel's changes. */
    d->player = 1;
    xbox_JoySetConfig(&c);
    xbox_InputJoyChanged();
    f_dev[0].axis[0] = -8192;
    read_both(b, rb);
    CHECK(rb[0] == ERROR_SUCCESS && b[0].Gamepad.sThumbLX == -8192 && b[0].Gamepad.sThumbLY == 1200,
          "merged: (%d, %d)", b[0].Gamepad.sThumbLX, b[0].Gamepad.sThumbLY);
    CHECK(b[0].dwPacketNumber > f_packet[0], "the packet carries the wheel's changes");
    CHECK(rb[1] == ERROR_DEVICE_NOT_CONNECTED, "slot 1 is empty again");

    /* The kill switch: the hook goes, reads are the pad's again. */
    c.enabled = 0;
    xbox_JoySetConfig(&c);
    f_reads = 0;
    read_both(b, rb);
    CHECK(f_reads == 0 && !memcmp(&a[0], &b[0], sizeof a[0]), "input.joysticks off");
    CHECK(!xbox_JoyWanted("046d_c24f"), "nothing wanted while off");
    c.enabled = 1;
    xbox_JoySetConfig(&c);
    CHECK(xbox_JoyWanted("046d_c24f") && !xbox_JoyWanted("1234_0001"), "bound is wanted");
    xbox_JoyListen(1);
    CHECK(xbox_JoyWanted("1234_0001"), "listening: every device");
    {
        unsigned g = xbox_JoyGeneration();
        xbox_JoyListen(0);
        CHECK(xbox_JoyGeneration() != g, "a listen change moves the generation");
    }
    d->as_joystick = 1;
    xbox_JoySetConfig(&c);
    CHECK(xbox_JoyAsJoystick("046d_c24f") && !xbox_JoyAsJoystick("1234_0001"), "as joystick");
    xbox_JoyReset();
    xbox_InputSetBackend(NULL);
}

/* ── wheels (openspec change wheel-page-ffb D1 to D5, D9) ────────── */

static void test_wheel_maths(void)
{
    struct xbox_joy_bind b = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 1, 0, 0);
    struct xbox_joy_config c;
    struct xbox_joy_dev_cfg *d;
    float ang, st;

    /* Centre 0 is phase 1 bit for bit. */
    for (int v = -32768; v <= 32767; v += 97) {
        struct xbox_joy_bind z = b;
        float x = v <= -32767 ? -1.0f : (float)v / 32767.0f;
        CHECK(xbox_JoyAxisOut((int16_t)v, &z, NULL) == x, "centre 0 at %d", v);
    }
    /* A centre of +1000: each side to its own end, full lock still 1. */
    b.centre = 1000;
    CHECK(xbox_JoyAxisOut(1000, &b, NULL) == 0.0f, "the centre reads 0");
    CHECK(NEAR(xbox_JoyAxisOut(32767, &b, NULL), 1.0f), "right end 1");
    CHECK(NEAR(xbox_JoyAxisOut(-32768, &b, NULL), -1.0f), "left end -1");
    CHECK(NEAR(xbox_JoyAxisOut(1000 + (32767 - 1000) / 2, &b, NULL), 0.5f), "half right: %f",
          (double)xbox_JoyAxisOut(1000 + (32767 - 1000) / 2, &b, NULL));
    CHECK(NEAR(xbox_JoyAxisOut((int16_t)(1000 - 33768 / 2), &b, NULL), -0.5f), "half left");
    b.centre = -2000;
    CHECK(NEAR(xbox_JoyAxisOut(-2000, &b, NULL), 0.0f) && NEAR(xbox_JoyAxisOut(32767, &b, NULL), 1)
          && NEAR(xbox_JoyAxisOut(-32768, &b, NULL), -1), "a negative centre");
    b.mode = XBOX_JOY_MODE_PEDAL;
    b.dead_zone = 0;
    CHECK(NEAR(xbox_JoyAxisOut(0, &b, NULL), 0.5f), "a centre is for full mode only");

    /* The degrees table (D2). */
    CHECK(xbox_JoyWheelDegreesDefault(0x046d, 0xc29a) == 900, "DFGT 900");
    CHECK(xbox_JoyWheelDegreesDefault(0x046d, 0xc294) == 270, "DF / compat 270");
    CHECK(xbox_JoyWheelDegreesDefault(0x046d, 0xc24f) == 900, "G29 900");
    CHECK(xbox_JoyWheelDegreesDefault(0x1234, 0x0001) == 900, "anything else 900");
    {
        uint16_t v, pp;
        CHECK(xbox_JoyKeyVidPid("046d_c29a", &v, &pp) && v == 0x046d && pp == 0xc29a, "key ids");
        CHECK(!xbox_JoyKeyVidPid("guid_00112233445566778899aabbccddeeff", &v, &pp),
              "a guid key has no ids");
    }

    xbox_JoyConfigDefaults(&c);
    CHECK(c.ffb == 1 && c.steer_lock == 0, "global defaults");
    d = xbox_JoyConfigAdd(&c, "046d_c294");
    CHECK(d->steer_mode == XBOX_JOY_STEER_AUTO && d->ffb.on && d->ffb.strength == 75
          && d->ffb.centring == 30 && d->ffb.rumble == 60, "device defaults");
    CHECK(xbox_JoyDevDegrees(d) == 270, "the table by key");
    d->wheel_degrees = 540;
    CHECK(xbox_JoyDevDegrees(d) == 540, "the key wins");
    d->wheel_degrees = 900;

    /* The steering axis (D1): full on left_x, else right_x. */
    CHECK(xbox_JoySteerAxis(d) == -1 && !xbox_JoyQualifies(NULL, d), "nothing bound");
    d->src[3] = bind(XBOX_JOY_T_RIGHT_X, XBOX_JOY_MODE_FULL, 0, 1, 0, 0);
    CHECK(xbox_JoySteerAxis(d) == 3, "right_x");
    d->src[1] = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_PEDAL, 0, 1, 0, 0);
    CHECK(xbox_JoySteerAxis(d) == 3, "a pedal on left_x does not steer");
    d->src[2] = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 1, 0, 0);
    CHECK(xbox_JoySteerAxis(d) == 2 && xbox_JoyQualifies(NULL, d), "left_x first");
    {
        struct xbox_joy_info in;
        memset(&in, 0, sizeof in);
        in.type = XBOX_JOY_TYPE_WHEEL;
        CHECK(xbox_JoyQualifies(&in, NULL), "SDL's wheel type, unbound");
        in.type = XBOX_JOY_TYPE_FLIGHT_STICK;
        CHECK(!xbox_JoyQualifies(&in, NULL), "a flight stick, unbound");
        /* A typed non-wheel stays a joystick bound on Left X (no forces,
         * no Wheel page); an untyped device is a wheel by its binding. */
        CHECK(!xbox_JoyQualifies(&in, d), "a flight stick bound on Left X");
        in.type = XBOX_JOY_TYPE_GAMEPAD;
        CHECK(!xbox_JoyQualifies(&in, d), "a gamepad moved across, on Left X");
        in.type = XBOX_JOY_TYPE_OTHER;
        CHECK(xbox_JoyQualifies(&in, d), "an untyped device steering");
        /* Forces wanted: both switches, each on when absent. */
        CHECK(xbox_JoyFfbWanted(&c, &in, d) && xbox_JoyFfbWanted(NULL, &in, NULL) == 0,
              "wanted: bound; an untyped unbound device is no wheel");
        c.ffb = 0;
        CHECK(!xbox_JoyFfbWanted(&c, &in, d), "input.ffb = false");
        c.ffb = 1;
        d->ffb.on = 0;
        CHECK(!xbox_JoyFfbWanted(&c, &in, d), "the device's ffb = false");
        d->ffb.on = 1;
        in.type = XBOX_JOY_TYPE_WHEEL;
        CHECK(xbox_JoyFfbWanted(&c, &in, NULL), "an unbound wheel, listened to");
    }
    d->src[1].target = 0;
    d->src[3].target = 0;

    /* Degrees (D2): the angle and steer at range 1 and 900 degrees. */
    xbox_JoyWheelAngle(&c, d, 32767, &ang, &st);
    CHECK(NEAR(ang, 32767.0f / 65535.0f * 900.0f) && NEAR(st, 1.0f), "right end: %f %f",
          (double)ang, (double)st);
    xbox_JoyWheelAngle(&c, d, 0, &ang, &st);
    CHECK(ang == 0.0f && st == 0.0f, "centre");
    CHECK(NEAR(xbox_JoyLockDeg(&c, d), 900.0f), "lock 900 at range 1");
    /* A lock of 360: 90 degrees is half of a side. */
    d->src[2].range = xbox_JoyRangeForLock(360.0f, 900, 0.0f);
    d->src[2].range_set = 1;
    CHECK(NEAR(d->src[2].range, 0.4f) && NEAR(xbox_JoyLockDeg(&c, d), 360.0f), "lock 360");
    xbox_JoyWheelAngle(&c, d, (int16_t)lroundf(90.0f / 900.0f * 65535.0f), &ang, &st);
    CHECK(fabsf(ang - 90.0f) < 0.02f && fabsf(st - 0.5f) < 0.001f, "90 degrees: %f %f",
          (double)ang, (double)st);
    d->src[2].invert = 1;
    xbox_JoyWheelAngle(&c, d, (int16_t)lroundf(90.0f / 900.0f * 65535.0f), &ang, &st);
    CHECK(ang < -89.9f && st < -0.49f, "invert turns both");
    d->src[2].invert = 0;
    /* The dead zone in degrees: 0.02 of a side of 900 is 9 degrees. */
    d->src[2].dead_zone = 0.02f;
    xbox_JoyWheelAngle(&c, d, (int16_t)lroundf(8.0f / 900.0f * 65535.0f), &ang, &st);
    CHECK(st == 0.0f, "inside the dead zone");
    xbox_JoyWheelAngle(&c, d, (int16_t)lroundf(180.0f / 900.0f * 65535.0f), &ang, &st);
    CHECK(NEAR(st, 1.0f), "full at half the lock");
    d->src[2].dead_zone = 0.0f;
    /* The centre moves the angle's zero. */
    d->src[2].centre = 655;
    xbox_JoyWheelAngle(&c, d, 655, &ang, &st);
    CHECK(ang == 0.0f, "the centre is straight ahead");
    d->src[2].centre = 0;
    /* Steer back to the axis, for a firmware spring (wheel-page-ffb D6):
     * a 900 degree rim with a 540 lock, a dead zone, a centre and the
     * bind's invert, each undone; the round trip lands where it began. */
    {
        struct xbox_joy_bind keep = d->src[2];
        float ax, gain;
        d->src[2].range = xbox_JoyRangeForLock(540.0f, 900, 0.0f);
        d->src[2].range_set = 1;
        xbox_JoySteerToAxis(&c, d, 0.5f, &ax, &gain);
        CHECK(NEAR(ax, 135.0f / 450.0f) && NEAR(gain, 450.0f / 270.0f),
              "540 of 900: half right is 135 degrees, 0.3 of the axis (%f), gain %f",
              (double)ax, (double)gain);
        for (int inv = 0; inv < 2; inv++)
            for (int dz = 0; dz < 2; dz++) {
                d->src[2].invert = inv;
                d->src[2].dead_zone = dz ? 0.02f : 0.0f;
                d->src[2].centre = 1500;
                d->src[2].range = xbox_JoyRangeForLock(540.0f, 900, d->src[2].dead_zone);
                for (float s0 = -1.0f; s0 <= 1.0f; s0 += 0.25f) {
                    float back = 9.0f;
                    if (s0 == 0.0f)
                        continue;
                    xbox_JoySteerToAxis(&c, d, s0, &ax, &gain);
                    xbox_JoyWheelAngle(&c, d, (int16_t)lroundf(ax * 32767.0f), &ang, &back);
                    CHECK(fabsf(back - s0) < 0.002f, "round trip inv %d dz %d: %f -> %f -> %f",
                          inv, dz, (double)s0, (double)ax, (double)back);
                }
                xbox_JoySteerToAxis(&c, d, 0.0f, &ax, &gain);
                CHECK(NEAR(ax * 32767.0f, 1500.0f), "steer 0 is the centre, not the axis' 0");
            }
        d->src[2].invert = 1;
        d->src[2].dead_zone = 0.0f;
        d->src[2].centre = 0;
        xbox_JoySteerToAxis(&c, d, 0.5f, &ax, &gain);
        CHECK(ax < -0.29f, "an inverted bind's spring centre is on the axis' other side");
        d->src[2] = keep;
        xbox_JoySteerToAxis(&c, NULL, 0.25f, &ax, &gain);
        CHECK(ax == 0.25f && gain == 1.0f, "no steering axis: as it is");
    }
    CHECK(xbox_JoyRangeForLock(10.0f, 900, 0.0f) >= 0.05f, "a lock under 40 is held");
    CHECK(NEAR(xbox_JoyRangeForLock(2000.0f, 900, 0.0f), 1.0f), "a lock past the wheel is 1");

    /* input.steer_lock stands in for an unset range only. */
    d->src[2].range_set = 0;
    d->src[2].range = 1.0f;
    c.steer_lock = 360;
    CHECK(NEAR(xbox_JoyRangeInForce(&c, d, 2), 0.4f), "steer_lock / degrees");
    CHECK(NEAR(xbox_JoyLockDeg(&c, d), 360.0f), "the lock follows it");
    d->src[2].range_set = 1;
    CHECK(NEAR(xbox_JoyRangeInForce(&c, d, 2), 1.0f), "a set range wins");
    d->src[2].range_set = 0;
    d->src[5] = bind(XBOX_JOY_T_LEFT_Y, XBOX_JOY_MODE_FULL, 0, 1, 0, 0);
    CHECK(NEAR(xbox_JoyRangeInForce(&c, d, 5), 1.0f), "only the steering axis");
    c.steer_lock = 5000;
    CHECK(NEAR(xbox_JoyRangeInForce(&c, d, 2), 1.0f), "clamped as range is");

    for (int m = 0; m < XBOX_JOY_STEER_COUNT; m++)
        CHECK(xbox_JoySteerModeFromName(xbox_JoySteerModeName(m)) == m, "steer mode %d", m);
    CHECK(xbox_JoySteerModeFromName("wheel") == -1, "unknown steer mode");
}

static void test_pedal_cal(void)
{
    struct xbox_joy_config c;
    struct xbox_joy_dev_cfg *d;
    struct xbox_joy_pcal p;
    struct xbox_joy_pcal_out o[2];
    struct xbox_joy_raw r;
    int axes[2] = { 1, 2 };
    uint64_t t = 1000;

    xbox_JoyConfigDefaults(&c);
    d = xbox_JoyConfigAdd(&c, "046d_c29a");
    d->src[1] = bind(XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER, XBOX_JOY_MODE_PEDAL, 1, 1, 0.02f, 0);
    d->src[2] = bind(XBOX_JOY_T_CONTROL + INPUT_LEFT_TRIGGER, XBOX_JOY_MODE_PEDAL, 1, 1, 0.02f, 0);
    CHECK(xbox_JoyPedalAxis(d, XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER) == 1
          && xbox_JoyPedalAxis(d, XBOX_JOY_T_CONTROL + INPUT_LEFT_TRIGGER) == 2, "pedal axes");
    memset(&r, 0, sizeof r);
    r.naxes = 3;
    xbox_JoyPedalCalStart(&p, axes, 2, t);
    /* Rest at +32767 with 200 counts of noise, the first 100 ms. */
    for (int i = 0; i < 10; i++, t += 10) {
        r.axis[1] = (int16_t)(32767 - (i & 1) * 200);
        r.axis[2] = 32767;
        CHECK(!xbox_JoyPedalCalStep(&p, d, &r, t), "running");
    }
    /* The throttle to 95% of its travel; the brake barely touched. */
    for (int i = 0; i < 100; i++, t += 10) {
        r.axis[1] = (int16_t)(32767 - (int)(65535 * 0.95 * (i < 50 ? i / 50.0 : 1.0)));
        r.axis[2] = 30000;
        xbox_JoyPedalCalStep(&p, d, &r, t);
    }
    CHECK(xbox_JoyPedalCalEnd(&p, o) == 2, "two pedals");
    CHECK(o[0].ok && o[0].axis == 1, "the throttle calibrated");
    CHECK(o[0].dead_zone > 0.01f && o[0].dead_zone < 0.02f, "dead zone from the noise: %f",
          (double)o[0].dead_zone);
    CHECK(fabsf(o[0].range - 0.98f * 0.95f) < 0.01f, "range 0.98 of the furthest: %f",
          (double)o[0].range);
    CHECK(!o[1].ok, "the brake was not pressed past a quarter");
    CHECK(xbox_JoyPedalCalStep(&p, d, &r, 1000 + XBOX_JOY_PCAL_MS), "ends after 8 s");
}

static int f_neutral_on;

static void test_wheel_snapshot(void)
{
    struct xbox_joy_config c;
    struct xbox_joy_dev_cfg *d;
    struct xbox_joy_wheel w;
    XBOX_INPUT_STATE st[2];
    DWORD rc[2];
    uint32_t seq;

    (void)f_neutral_on;
    xbox_InputSetBackend(&k_fake);
    xbox_JoyReset();
    memset(f_dev, 0, sizeof f_dev);
    memset(f_plugged, 0, sizeof f_plugged);
    snprintf(f_dev[0].key, sizeof f_dev[0].key, "046d_c29a");
    f_dev[0].naxes = 3;
    f_dev_on[0] = 1;
    f_dev_on[1] = 0;
    CHECK(xbox_JoyWheelRead(0, &w) == 0 && !w.present, "no wheel: present 0");
    CHECK(xbox_JoyWheelRead(4, &w) == -1, "player out of range");
    xbox_JoyConfigDefaults(&c);
    d = xbox_JoyConfigAdd(&c, "046d_c29a");
    d->src[0] = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 0.4f, 0, 0);
    d->src[0].range_set = 1;
    d->steer_mode = XBOX_JOY_STEER_DIRECT;
    xbox_JoySetConfig(&c);
    f_dev[0].axis[0] = (int16_t)lroundf(90.0f / 900.0f * 65535.0f);
    read_both(st, rc);
    CHECK(rc[0] == ERROR_SUCCESS, "the wheel feeds slot 0");
    CHECK(xbox_JoyWheelRead(0, &w) == 0 && w.present && fabsf(w.angle_deg - 90.0f) < 0.05f
          && fabsf(w.steer - 0.5f) < 0.002f && NEAR(w.lock_deg, 360.0f) && NEAR(w.wheel_deg, 900)
          && w.steer_mode == XBOX_JOY_STEER_DIRECT && !strcmp(w.key, "046d_c29a"),
          "snapshot: %d %f %f %f", w.present, (double)w.angle_deg, (double)w.steer,
          (double)w.lock_deg);
    seq = w.seq;
    /* 9 degrees in 10 ms is 900 a second; smoothed over 50 ms. */
    for (int i = 0; i < 10; i++) {
        f_now += 10;
        f_dev[0].axis[0] = (int16_t)lroundf((90.0f + 9.0f * (float)(i + 1)) / 900.0f * 65535.0f);
        read_both(st, rc);
    }
    xbox_JoyWheelRead(0, &w);
    CHECK(w.seq != seq && w.rate_dps > 700.0f && w.rate_dps < 1000.0f, "rate %f",
          (double)w.rate_dps);
    CHECK(xbox_JoyWheelRead(1, &w) == 0 && !w.present, "nothing on player 2");
    /* Unbound: the snapshot clears. */
    d->src[0].target = XBOX_JOY_T_NONE;
    d->src[1] = bind(XBOX_JOY_T_CONTROL + INPUT_A, XBOX_JOY_MODE_FULL, 0, 1, 0, 0);
    xbox_JoySetConfig(&c);
    f_now += XBOX_INPUT_PROBE_MS;
    read_both(st, rc);
    CHECK(xbox_JoyWheelRead(0, &w) == 0 && !w.present, "no steering axis: present 0");
    /* The hook taken away with the rim turned (joysticks off, the last
     * binding removed): no feed runs to clear it, so the swap does, and a
     * mod no longer steers from a frozen angle. */
    d->src[0] = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 0.4f, 0, 0);
    d->src[0].range_set = 1;
    d->src[1].target = XBOX_JOY_T_NONE;
    xbox_JoySetConfig(&c);
    f_now += XBOX_INPUT_PROBE_MS;
    read_both(st, rc);
    CHECK(xbox_JoyWheelRead(0, &w) == 0 && w.present && w.steer > 0.4f, "steering again");
    c.enabled = 0;
    xbox_JoySetConfig(&c);
    CHECK(xbox_JoyWheelRead(0, &w) == 0 && !w.present && w.steer == 0.0f,
          "input.joysticks off: cleared at once");
    c.enabled = 1;
    xbox_JoySetConfig(&c);
    f_now += XBOX_INPUT_PROBE_MS;
    read_both(st, rc);
    CHECK(xbox_JoyWheelRead(0, &w) == 0 && w.present, "on again");
    d->src[0].target = XBOX_JOY_T_NONE;
    xbox_JoySetConfig(&c);
    CHECK(xbox_JoyWheelRead(0, &w) == 0 && !w.present, "the last binding gone: cleared");
    xbox_JoyReset();
    xbox_InputSetBackend(NULL);
}

static int f_ffb_took;
static int f_ffb_hook(uint32_t port, uint16_t lo, uint16_t hi)
{
    (void)lo; (void)hi;
    return port == 1 && f_ffb_took;
}

static void test_wheel_rumble(void)
{
    struct xbox_joy_config c;
    struct xbox_joy_dev_cfg *d;
    XBOX_INPUT_STATE st[2];
    DWORD rc[2];
    XBOX_VIBRATION v = { 1000, 2000 };

    xbox_InputSetBackend(&k_fake);
    xbox_JoyReset();
    memset(f_plugged, 0, sizeof f_plugged);
    memset(f_dev, 0, sizeof f_dev);
    snprintf(f_dev[0].key, sizeof f_dev[0].key, "046d_c29a");
    f_dev[0].naxes = 3;
    f_dev_on[0] = 1;
    xbox_JoyConfigDefaults(&c);
    d = xbox_JoyConfigAdd(&c, "046d_c29a");
    d->player = 2;
    d->src[0] = bind(XBOX_JOY_T_LEFT_X, XBOX_JOY_MODE_FULL, 0, 1, 0, 0);
    xbox_JoySetConfig(&c);
    read_both(st, rc);
    CHECK(rc[1] == ERROR_SUCCESS, "slot 1 by the wheel");
    /* Today a wheel-only slot has no pad to rumble. */
    f_set_rc = ERROR_DEVICE_NOT_CONNECTED;
    CHECK(xbox_InputSetState(1, &v) == ERROR_DEVICE_NOT_CONNECTED, "no hook: not connected");
    xbox_InputSetFfbRumbleHook(f_ffb_hook);
    f_ffb_took = 1;
    CHECK(xbox_InputSetState(1, &v) == ERROR_SUCCESS, "the force device took it (D10)");
    f_ffb_took = 0;
    CHECK(xbox_InputSetState(1, &v) == ERROR_DEVICE_NOT_CONNECTED, "not taken");
    xbox_InputSetFfbRumbleHook(NULL);
    f_set_rc = ERROR_SUCCESS;
    xbox_JoyReset();
    xbox_InputSetBackend(NULL);
}

int main(void)
{
    test_names();
    test_axis();
    test_targets();
    test_capture();
    test_dinput();
    test_core();
    test_wheel_maths();
    test_pedal_cal();
    test_wheel_snapshot();
    test_wheel_rumble();
    printf("input_joy: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
