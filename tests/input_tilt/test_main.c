/*
 * input_tilt test: see CMakeLists.txt.
 *
 * The expected values are worked from the spec (openspec change
 * tilt-steering D1 to D6), not read back from tilt.c.
 */
#include "tilt.h"
#include "pad_map.h"
#include "input_backend.h"
#include "host_pad.h"
#include "touch.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

#define G 9.80665f
#define RAD (3.14159265358979f / 180.0f)

/* The accelerometer of a phone whose in-plane gravity angle is theta
 * (D1: 0 upright in portrait, +90 right edge up) and whose screen is
 * tilted back toward the face by pitch degrees. */
static void pose(float theta, float pitch, float a[3])
{
    a[0] = G * cosf(pitch * RAD) * sinf(theta * RAD);
    a[1] = G * cosf(pitch * RAD) * cosf(theta * RAD);
    a[2] = G * sinf(pitch * RAD);
}

static uint64_t s_t = 1000000000ull;

/* n accelerometer samples of a pose at 60 Hz. */
static void hold(float theta, float pitch, int n)
{
    float a[3];
    pose(theta, pitch, a);
    for (int i = 0; i < n; i++) {
        s_t += 16666667ull;
        xbox_TiltAccel(a, s_t);
    }
}

static void on_config(struct xbox_tilt_config *c, int axis)
{
    xbox_TiltConfigDefaults(c);
    c->axis = axis;
    c->enabled = 1;
}

static float steer(void)
{
    float d = -999;
    if (!xbox_TiltSteer(&d))
        return -999;
    return d;
}

/* ── the angle (D1) ──────────────────────────────────────────────────── */

static void test_theta(void)
{
    static const float k[] = { 0, 90, -90, 30, -150, 179 };
    float a[3];
    int v;

    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++)
        for (int p = 0; p <= 60; p += 30) {
            float t;
            pose(k[i], (float)p, a);
            t = xbox_TiltTheta(a, &v);
            CHECK(v && fabsf(xbox_TiltWrap(t - k[i])) < 0.01f, "theta %g pitch %d: %g valid %d",
                  (double)k[i], p, (double)t, v);
        }
    /* Near flat (in-plane part under 0.35 g) and a throw are no pose. */
    pose(90, 75, a);
    xbox_TiltTheta(a, &v);
    CHECK(!v, "pitch 75 is near flat");
    pose(90, 65, a);
    xbox_TiltTheta(a, &v);
    CHECK(v, "pitch 65 still steers");
    a[0] = 1;
    a[1] = 1;
    a[2] = 0;
    xbox_TiltTheta(a, &v);
    CHECK(!v, "a short vector is not gravity");
    CHECK(xbox_TiltWrap(190) == -170 && xbox_TiltWrap(-180) == 180 && xbox_TiltWrap(540) == 180,
          "wrap");
}

/* ── the axis value (D4) ─────────────────────────────────────────────── */

static void test_axis(void)
{
    struct xbox_tilt_config c;
    int cl;

    xbox_TiltConfigDefaults(&c);   /* range 30, dead zone 2 */
    CHECK(c.axis == XBOX_TILT_AXIS_NONE && !c.enabled && c.range == 30 && c.dead_zone == 2
              && c.smoothing == 0.5f && !c.invert, "defaults");
    CHECK(xbox_TiltAxisValue(0, &c) == 0 && xbox_TiltAxisValue(2, &c) == 0
              && xbox_TiltAxisValue(-2, &c) == 0, "inside the dead zone");
    CHECK(xbox_TiltAxisValue(16, &c) == 16384, "half way: %d", xbox_TiltAxisValue(16, &c));
    CHECK(xbox_TiltAxisValue(-16, &c) == -16384, "half way left");
    CHECK(xbox_TiltAxisValue(30, &c) == 32767 && xbox_TiltAxisValue(80, &c) == 32767
              && xbox_TiltAxisValue(-80, &c) == -32767, "full lock and past it");
    CHECK(xbox_TiltAxisValue(2.28f, &c) > 0 && xbox_TiltAxisValue(2.28f, &c) < 400,
          "just past the dead zone is a little: %d", xbox_TiltAxisValue(2.28f, &c));
    c.invert = 1;
    CHECK(xbox_TiltAxisValue(16, &c) == -16384 && xbox_TiltAxisValue(-30, &c) == 32767,
          "invert");
    c.invert = 0;
    c.range = 10;
    c.dead_zone = 0;
    CHECK(xbox_TiltAxisValue(5, &c) == 16384, "range 10, no dead zone");

    CHECK(xbox_TiltClampRange(5, &cl) == 10 && cl, "range low");
    CHECK(xbox_TiltClampRange(120, &cl) == 90 && cl, "range high");
    CHECK(xbox_TiltClampRange(45, &cl) == 45 && !cl, "range in");
    CHECK(xbox_TiltClampRange(NAN, &cl) == 30 && cl, "range NaN");
    CHECK(xbox_TiltClampDeadZone(12, 30, &cl) == 10 && cl, "dead zone high");
    CHECK(xbox_TiltClampDeadZone(8, 10, &cl) == 5 && cl, "dead zone under the range - 5");
    CHECK(xbox_TiltClampDeadZone(-1, 30, &cl) == 0 && cl, "dead zone low");
    CHECK(xbox_TiltClampSmoothing(1.5, &cl) == 1 && cl, "smoothing high");

    CHECK(xbox_TiltAxisFromName("left_x") == XBOX_TILT_AXIS_LEFT_X
              && xbox_TiltAxisFromName("right_y") == XBOX_TILT_AXIS_RIGHT_Y
              && xbox_TiltAxisFromName("none") == XBOX_TILT_AXIS_NONE
              && xbox_TiltAxisFromName("wheel") == -1, "axis names");
    CHECK(!strcmp(xbox_TiltAxisName(XBOX_TILT_AXIS_LEFT_Y), "left_y"), "axis name");
}

/* ── the centre (D3) ─────────────────────────────────────────────────── */

static void test_centre_at(void)
{
    float off;
    /* The pose held is the centre, exactly; the offset from the nearer
     * landscape is only reported. */
    CHECK(xbox_TiltCentreAt(97, &off) == 97 && off == 7, "grip kept: %g", (double)off);
    CHECK(xbox_TiltCentreAt(-88, &off) == -88 && off == 2, "flipped grip");
    CHECK(xbox_TiltCentreAt(130, &off) == 130 && off == 40, "40 off: still the pose held");
    CHECK(xbox_TiltCentreAt(-176, &off) == -176 && off == -86, "upside down portrait: %g",
          (double)off);
}

static void test_landscapes(void)
{
    struct xbox_tilt_config c;
    float s;

    /* Right edge up (+90), held tilted back 40 degrees. */
    xbox_TiltReset();
    on_config(&c, XBOX_TILT_AXIS_LEFT_X);
    xbox_TiltSetConfig(&c);
    CHECK(steer() == -999, "no steer before a sample");
    hold(90, 40, 1);
    CHECK(fabsf(steer()) < 0.01f, "centred at the first sample: %g", (double)steer());
    /* Turned clockwise as the player sees it: theta drops, steers right. */
    hold(75, 40, 90);
    s = steer();
    CHECK(fabsf(s - 15) < 0.3f, "landscape: clockwise 15 steers right 15: %g", (double)s);
    hold(105, 40, 90);
    CHECK(fabsf(steer() + 15) < 0.3f, "landscape: anticlockwise steers left: %g",
          (double)steer());
    /* Pitching the grip changes nothing. */
    hold(105, 10, 90);
    CHECK(fabsf(steer() + 15) < 0.3f, "pitch does not steer: %g", (double)steer());

    /* Left edge up (-90): clockwise is theta from -90 toward -105. */
    xbox_TiltReset();
    xbox_TiltSetConfig(&c);
    hold(-90, 30, 1);
    hold(-105, 30, 90);
    CHECK(fabsf(steer() - 15) < 0.3f, "flipped landscape: clockwise steers right: %g",
          (double)steer());
    hold(-80, 30, 90);
    CHECK(fabsf(steer() + 10) < 0.3f, "flipped landscape: left: %g", (double)steer());

    /* Near flat: no value, then back when lifted. */
    hold(-80, 85, 120);
    CHECK(steer() == -999, "flat: no steer");
    hold(-90, 30, 120);
    CHECK(fabsf(steer()) < 0.3f, "lifted again: %g", (double)steer());
}

static void test_recentre(void)
{
    struct xbox_tilt_config c;

    xbox_TiltReset();
    on_config(&c, XBOX_TILT_AXIS_LEFT_X);
    /* Off: a re-centre asks nothing. */
    xbox_TiltRecentre();
    hold(90, 30, 1);
    CHECK(steer() == -999, "off: no centre");
    /* Off, the sensors are closed: turning on starts from a fresh sample. */
    xbox_TiltStale();
    xbox_TiltSetConfig(&c);
    /* Held with a 5 degree grip. */
    hold(95, 30, 1);
    CHECK(fabsf(steer()) < 0.01f, "centred on the grip");
    hold(90, 30, 120);
    CHECK(fabsf(steer() - 5) < 0.3f, "the quadrant is 5 right of the grip: %g", (double)steer());
    xbox_TiltRecentre();
    hold(90, 30, 1);
    CHECK(fabsf(steer()) < 0.3f, "re-centred: %g", (double)steer());
    /* Back to the 5 degree grip, then the phone turned round: the other
     * landscape, the same grip as the player holds it (-90 + 5). */
    hold(95, 30, 120);
    xbox_TiltRecentre();
    hold(95, 30, 1);
    xbox_TiltOrientationChanged();
    hold(-85, 30, 2);
    CHECK(steer() == -999, "orientation: nothing while the estimate turns");
    hold(-85, 30, 120);
    CHECK(fabsf(steer()) < 0.3f, "orientation: the grip kept: %g", (double)steer());
    /* A turn back through portrait, with the event early: no stop at
     * portrait's quadrant on the way. */
    xbox_TiltOrientationChanged();
    for (float t = -85; t <= 95; t += 3)
        hold(t, 30, 2);
    hold(95, 30, 120);
    CHECK(fabsf(steer()) < 0.3f, "turned back through portrait: %g", (double)steer());
    xbox_TiltOrientationChanged();
    hold(-85, 30, 120);
    /* A rotation event with no turn: given up after a second, the centre
     * kept. */
    xbox_TiltOrientationChanged();
    hold(-85, 30, 30);
    CHECK(steer() == -999, "the event: waiting for the turn");
    hold(-85, 30, 40);
    CHECK(fabsf(steer()) < 0.3f, "orientation with no turn: %g", (double)steer());
    /* A hard turn past 90 is steering, not a new orientation. */
    hold(-85 - 92, 30, 120);
    CHECK(steer() > 90, "a hard turn: %g", (double)steer());
    /* The opposite landscape with no event: followed. */
    hold(95, 30, 60);
    CHECK(fabsf(steer()) < 0.3f, "turned round with no event: %g", (double)steer());
    hold(80, 30, 120);
    CHECK(fabsf(steer() - 15) < 0.3f, "and steers: %g", (double)steer());
    hold(-85, 30, 60);
    hold(-100, 30, 120);
    CHECK(fabsf(steer() - 15) < 0.3f, "orientation: clockwise steers right: %g",
          (double)steer());
    /* Stale, then samples again: no value until one comes. */
    xbox_TiltStale();
    CHECK(steer() == -999, "stale");
    hold(-100, 30, 1);
    CHECK(fabsf(steer() - 15) < 0.3f, "fresh sample, same centre: %g", (double)steer());
}

/* The other landscape is timed by the accelerometer's clock: the same
 * hold settles in the same time at any sensor rate, gyroscope samples in
 * between or not, and never on portrait. */
static float flip_time(int hz, int gyro_per_acc)
{
    struct xbox_tilt_config c;
    float a[3], w[3] = { 0, 0, 0 };
    uint64_t step = 1000000000ull / (uint64_t)hz;

    xbox_TiltReset();
    on_config(&c, XBOX_TILT_AXIS_LEFT_X);
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    hold(90, 30, 60);
    pose(-90, 30, a);
    int turned = 0;
    for (int i = 1; i <= hz * 3; i++) {
        s_t += step;
        xbox_TiltAccel(a, s_t);
        for (int k = 0; k < gyro_per_acc; k++)
            xbox_TiltGyro(w, s_t + (uint64_t)(k + 1) * step / (uint64_t)(gyro_per_acc + 1));
        if (fabsf(steer()) > 170.0f)
            turned = 1;
        else if (turned && fabsf(steer()) < 1.0f)
            return (float)i / (float)hz;
    }
    return -1;
}

static void test_orientation_rate(void)
{
    struct xbox_tilt_config c;
    float t50 = flip_time(50, 0), t100 = flip_time(100, 0), t200 = flip_time(200, 0);
    /* With a gyroscope the accelerometer's filter is slower (D2), but the
     * gyroscope's samples, one or four per accelerometer sample, add no
     * time to the hold. */
    float g1 = flip_time(100, 1), g4 = flip_time(100, 4);

    CHECK(t50 > 0.4f && t50 < 1.0f, "50 Hz flip: %g s", (double)t50);
    CHECK(t100 > 0.4f && t100 < 1.0f, "100 Hz flip: %g s", (double)t100);
    CHECK(fabsf(t50 - t100) < 0.1f && fabsf(t100 - t200) < 0.1f, "rate-free: %g %g %g",
          (double)t50, (double)t100, (double)t200);
    CHECK(g1 > 0.4f && g1 < 1.5f && fabsf(g1 - g4) < 0.05f, "gyroscope samples: %g %g",
          (double)g1, (double)g4);

    /* A landscape flip with the event: the turn stops at portrait for a
     * second on the way; portrait is never the new centre (it would be
     * full lock). */
    xbox_TiltReset();
    on_config(&c, XBOX_TILT_AXIS_LEFT_X);
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    hold(90, 30, 60);
    xbox_TiltOrientationChanged();
    hold(0, 30, 90);
    CHECK(steer() == -999, "paused at portrait: no steer, no portrait centre");
    hold(-90, 30, 60);
    CHECK(fabsf(steer()) < 0.5f, "then the other landscape: %g", (double)steer());
    /* With no event, portrait held is steering (full lock), not a centre. */
    hold(0, 30, 240);
    CHECK(fabsf(steer()) > 80, "portrait with no event steers: %g", (double)steer());
}

/* ── the filter (D2) ─────────────────────────────────────────────────── */

static void test_filter(void)
{
    struct xbox_tilt_config c;
    float a[3], w[3], u[3], n;

    xbox_TiltReset();
    on_config(&c, XBOX_TILT_AXIS_LEFT_X);
    xbox_TiltSetConfig(&c);
    hold(90, 0, 1);
    CHECK(!xbox_TiltGyroSeen(), "no gyroscope yet");
    /* Anticlockwise (positive z) at 60 deg/s for 0.25 s, the gyroscope
     * alone: theta rises 15, which steers left 15. */
    w[0] = w[1] = 0;
    w[2] = 60 * RAD;
    for (int i = 0; i < 15; i++) {
        s_t += 16666667ull;
        xbox_TiltGyro(w, s_t);
    }
    CHECK(xbox_TiltGyroSeen(), "gyroscope seen");
    CHECK(fabsf(steer() + 15) < 0.5f, "gyroscope alone: %g", (double)steer());
    /* The accelerometer agrees: still -15. */
    hold(105, 0, 60);
    CHECK(fabsf(steer() + 15) < 0.3f, "accelerometer agrees: %g", (double)steer());

    /* A yaw about the world's vertical with the phone pitched back puts
     * rate on the device's z, but must not steer. */
    xbox_TiltReset();
    xbox_TiltSetConfig(&c);
    hold(90, 40, 1);
    pose(90, 40, a);
    n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    for (int i = 0; i < 3; i++)
        u[i] = a[i] / n;
    for (int i = 0; i < 3; i++)
        w[i] = 90 * RAD * u[i];
    CHECK(fabsf(w[2]) > 0.5f, "the yaw shows on z: %g", (double)w[2]);
    for (int i = 0; i < 60; i++) {
        s_t += 16666667ull;
        xbox_TiltGyro(w, s_t);
    }
    CHECK(fabsf(steer()) < 0.5f, "yaw does not steer: %g", (double)steer());

    /* Without a gyroscope a step settles within about five time constants
     * (0.145 s at the default smoothing). */
    xbox_TiltReset();
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    hold(70, 30, 3);
    CHECK(steer() > 0.5f && steer() < 19, "the step is on its way: %g", (double)steer());
    hold(70, 30, 45);
    CHECK(fabsf(steer() - 20) < 0.3f, "settled in 0.75 s: %g", (double)steer());
    /* More smoothing is slower. */
    xbox_TiltReset();
    c.smoothing = 1;
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    hold(70, 30, 3);
    {
        float slow = steer();
        xbox_TiltReset();
        c.smoothing = 0;
        xbox_TiltSetConfig(&c);
        hold(90, 30, 1);
        hold(70, 30, 3);
        CHECK(steer() > slow + 2, "smoothing 0 answers sooner: %g vs %g", (double)steer(),
              (double)slow);
    }
}

/* Samples that are not numbers, time that stands still or runs back,
 * and the near-flat band. */
static void test_robust(void)
{
    struct xbox_tilt_config c;
    float bad[3], a[3], w[3] = { 0, 0, 0 };

    xbox_TiltReset();
    on_config(&c, XBOX_TILT_AXIS_LEFT_X);
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    hold(75, 30, 90);
    CHECK(fabsf(steer() - 15) < 0.3f, "steering 15: %g", (double)steer());
    /* NaN and infinity in any component are dropped, on both sensors. */
    for (int k = 0; k < 3; k++) {
        pose(75, 30, bad);
        bad[k] = NAN;
        s_t += 16666667ull;
        xbox_TiltAccel(bad, s_t);
        bad[k] = INFINITY;
        xbox_TiltAccel(bad, s_t);
        w[0] = w[1] = w[2] = 0;
        w[k] = NAN;
        xbox_TiltGyro(w, s_t);
        w[k] = -INFINITY;
        xbox_TiltGyro(w, s_t);
    }
    CHECK(fabsf(steer() - 15) < 0.3f, "non-finite samples dropped: %g", (double)steer());
    hold(60, 30, 90);
    CHECK(fabsf(steer() - 30) < 0.3f, "and it still steers: %g", (double)steer());
    /* A rate too large to integrate (finite in, infinite out): the estimate
     * starts again at the next accelerometer sample. */
    w[0] = w[1] = 0;
    w[2] = 3e38f;
    s_t += 16666667ull;
    xbox_TiltGyro(w, s_t);
    hold(60, 30, 1);
    CHECK(fabsf(steer() - 30) < 0.3f, "an overflow starts afresh: %g", (double)steer());

    /* Time: a repeat and a sample out of order move nothing (dt 0); a
     * long gap counts as 0.1 s; 30 Hz and 120 Hz settle alike. */
    xbox_TiltReset();
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    pose(70, 30, a);
    xbox_TiltAccel(a, s_t);                 /* the same time again */
    xbox_TiltAccel(a, s_t - 5000000ull);    /* 5 ms back */
    CHECK(fabsf(steer()) < 0.01f, "no time passed: no move: %g", (double)steer());
    s_t += 16666667ull;
    xbox_TiltAccel(a, s_t);
    CHECK(steer() > 0.5f && steer() < 19, "the next sample moves: %g", (double)steer());
    s_t += 5000000000ull;                   /* 5 s away */
    xbox_TiltAccel(a, s_t);
    CHECK(steer() < 19.9f, "a gap counts as 0.1 s: %g", (double)steer());
    /* A clock that jumps back over 1 s (a sensor reopened on a new base)
     * is taken up from there: the samples after it move the estimate. */
    xbox_TiltReset();
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    s_t -= 3000000000ull;                   /* 3 s back */
    xbox_TiltAccel(a, s_t);
    hold(70, 30, 5);
    CHECK(steer() > 0.5f, "a clock reset is taken up: %g", (double)steer());
    {
        float at30, at120;
        xbox_TiltReset();
        xbox_TiltSetConfig(&c);
        hold(90, 30, 1);
        for (int i = 0; i < 3; i++) {
            s_t += 33333333ull;
            xbox_TiltAccel(a, s_t);
        }
        at30 = steer();
        xbox_TiltReset();
        xbox_TiltSetConfig(&c);
        hold(90, 30, 1);
        for (int i = 0; i < 12; i++) {
            s_t += 8333333ull;
            xbox_TiltAccel(a, s_t);
        }
        at120 = steer();
        CHECK(fabsf(at30 - at120) < 1.5f, "0.1 s at 30 or 120 Hz: %g %g", (double)at30,
              (double)at120);
    }

    /* The flat band: under 0.30 of g in the plane goes flat (pitch 73:
     * 0.29), but only after 0.1 s; back only past 0.40 (pitch 66: 0.41),
     * not at 0.35 (pitch 69.5). */
    xbox_TiltReset();
    c.smoothing = 0;
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    hold(80, 30, 60);
    CHECK(fabsf(steer() - 10) < 0.3f, "steering 10: %g", (double)steer());
    hold(80, 74, 4);
    CHECK(fabsf(steer() - 10) < 0.5f, "a jolt flat keeps the last steer: %g", (double)steer());
    hold(80, 74, 20);
    CHECK(steer() == -999, "flat for a while: no steer");
    hold(80, 69.5f, 30);
    CHECK(steer() == -999, "0.35 is inside the band: still flat");
    hold(80, 66, 30);
    CHECK(fabsf(steer() - 10) < 0.5f, "past 0.40: steers again: %g", (double)steer());
    hold(80, 69.5f, 30);
    CHECK(fabsf(steer() - 10) < 0.5f, "0.35 from above: still steers: %g", (double)steer());
}

/* ── the arbiter (D6) ────────────────────────────────────────────────── */

static void test_arbiter(void)
{
    struct xbox_tilt_config c;
    struct xbox_tilt_arb a;
    uint64_t ms = 1000;
    int16_t v;

#define ARB(pad, held, have, st) xbox_tilt_arbitrate(&a, (pad), (held), (have), (st), &c, ms += 10)
    xbox_TiltConfigDefaults(&c);
    memset(&a, 0, sizeof a);
    CHECK(a.owner == XBOX_TILT_OWNER_TILT, "tilt starts with the axis");
    v = ARB(0, 0, 1, 16);
    CHECK(v == 16384, "tilt steers: %d", v);
    /* A stick resting under 0.2 does not take it. */
    v = ARB(6000, 0, 1, 16);
    CHECK(v == 16384 && a.owner == XBOX_TILT_OWNER_TILT, "a drifting stick: %d", v);
    /* The stick moves: it has the axis at once. */
    v = ARB(-20000, 0, 1, 16);
    CHECK(v == -20000 && a.owner == XBOX_TILT_OWNER_PAD, "the pad takes over: %d", v);
    /* While held, a turn of the phone does not take it back. */
    v = ARB(-20000, 0, 1, 30);
    CHECK(v == -20000 && a.owner == XBOX_TILT_OWNER_PAD, "held: the pad keeps it");
    /* Let go: the pad's value (rest) passes until tilt moves from where
     * it was at the pad's last active probe (30). */
    v = ARB(0, 0, 1, 30.5f);
    CHECK(v == 0 && a.owner == XBOX_TILT_OWNER_PAD, "released, tilt still: %d", v);
    for (int i = 0; i < 30; i++)
        v = ARB(0, 0, 1, 31.9f);
    CHECK(v == 0 && a.owner == XBOX_TILT_OWNER_PAD, "under 2 degrees of movement: %d", v);
    v = ARB(0, 0, 1, 33);
    CHECK(a.owner == XBOX_TILT_OWNER_TILT && v == xbox_TiltAxisValue(33, &c),
          "tilt moved 3: it takes back: %d", v);
    /* No steer (flat, stale): the pad passes, tilt keeps the axis. */
    v = ARB(3000, 0, 0, 0);
    CHECK(v == 3000 && a.owner == XBOX_TILT_OWNER_TILT, "no steer: the pad passes");

    /* A stick swung from full left to full right passes its centre for a
     * probe; the phone drifted 10 degrees while the stick steered. Tilt
     * must not grab the axis on the way through. */
    memset(&a, 0, sizeof a);
    ARB(0, 0, 1, 0);
    ARB(-32000, 0, 1, 0);
    for (int i = 1; i <= 10; i++)
        ARB(-32000, 0, 1, (float)i);   /* the phone drifts to 10 */
    v = ARB(0, 0, 1, 10);              /* through the centre */
    CHECK(v == 0 && a.owner == XBOX_TILT_OWNER_PAD, "through the centre: the pad's 0");
    v = ARB(32000, 0, 1, 10);
    CHECK(v == 32000 && a.owner == XBOX_TILT_OWNER_PAD, "and on to the right");
    /* Released at a drifted 10: still no turn of the phone, so no take. */
    for (int i = 0; i < 60; i++)
        v = ARB(0, 0, 1, 10.5f);
    CHECK(v == 0 && a.owner == XBOX_TILT_OWNER_PAD, "drift is not a turn: %d", v);
    /* A turn inside the rest time waits for it. */
    memset(&a, 0, sizeof a);
    ARB(-32000, 0, 1, 0);
    v = xbox_tilt_arbitrate(&a, 0, 0, 1, 0, &c, ms += 10);
    v = xbox_tilt_arbitrate(&a, 0, 0, 1, 8, &c, ms += 100);
    CHECK(a.owner == XBOX_TILT_OWNER_PAD, "a turn 100 ms after the release waits");
    v = xbox_tilt_arbitrate(&a, 0, 0, 1, 8, &c, ms += 100);
    CHECK(a.owner == XBOX_TILT_OWNER_TILT && v == xbox_TiltAxisValue(8, &c),
          "at 200 ms it takes: %d", v);

    /* A finger on the touch stick holds the axis even at its centre. */
    memset(&a, 0, sizeof a);
    v = ARB(0, 1, 1, 12);
    CHECK(v == 0 && a.owner == XBOX_TILT_OWNER_PAD, "a finger on the stick: %d", v);
    for (int i = 0; i < 60; i++)
        v = ARB(0, 1, 1, 12 + (float)i);
    CHECK(v == 0 && a.owner == XBOX_TILT_OWNER_PAD, "held at centre, the phone turning");
    for (int i = 0; i < 30; i++)
        v = ARB(0, 0, 1, 71);
    CHECK(v == 0 && a.owner == XBOX_TILT_OWNER_PAD, "lifted, the phone still");
    v = ARB(0, 0, 1, 75);
    CHECK(a.owner == XBOX_TILT_OWNER_TILT, "lifted, then a turn: tilt");

    /* A phone lying on a table beside a pad never takes the axis back. */
    memset(&a, 0, sizeof a);
    ARB(32767, 0, 1, 0.1f);
    for (int i = 0; i < 1000; i++) {
        float jitter = (float)((i * 7919) % 100) / 100.0f - 0.5f;   /* +-0.5 */
        v = ARB((int16_t)(i % 50 < 25 ? 0 : 25000), 0, 1, jitter);
    }
    CHECK(a.owner == XBOX_TILT_OWNER_PAD, "a still phone never takes over");

    /* A larger dead zone is the bar to take back. */
    c.dead_zone = 6;
    memset(&a, 0, sizeof a);
    ARB(32767, 0, 1, 0);
    for (int i = 0; i < 30; i++)
        ARB(0, 0, 1, 5);
    CHECK(a.owner == XBOX_TILT_OWNER_PAD, "under the dead zone's 6");
    ARB(0, 0, 1, 7);
    CHECK(a.owner == XBOX_TILT_OWNER_TILT, "past it");
    /* The pad took over while tilt had no value: the first value is kept. */
    memset(&a, 0, sizeof a);
    ARB(32767, 0, 0, 0);
    for (int i = 0; i < 30; i++)
        ARB(0, 0, 1, 20);
    CHECK(a.owner == XBOX_TILT_OWNER_PAD, "no kept value: the first one is");
    ARB(0, 0, 1, 27);
    CHECK(a.owner == XBOX_TILT_OWNER_TILT, "then the move from it");
#undef ARB
}

/* ── through the input core (D5) ─────────────────────────────────────── */

static uint64_t f_now = 5000;
static int f_plugged[2];
static XBOX_GAMEPAD f_pad[2];
static DWORD f_packet[2];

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
static DWORD f_set(DWORD p, const XBOX_VIBRATION *v) { (void)p; (void)v; return ERROR_SUCCESS; }
static int f_kb(XBOX_INPUT_STATE *s) { (void)s; return 0; }
static uint64_t f_clock(void) { return f_now; }

static const xbox_input_backend k_fake = { f_init, f_get_raw, f_set, f_kb, f_clock, NULL, NULL,
                                           NULL };
/* input_core.c's default; never called here. */
const xbox_input_backend xbox_input_host_backend = { NULL, f_get_raw, f_set, NULL, f_clock, NULL,
                                                     NULL, NULL };

/* The touch controls as input_core.c sees them (touch.h's source): live,
 * a pad, a packet and the sticks a finger holds. */
static int t_live, t_held;
static XBOX_GAMEPAD t_pad;
static DWORD t_packet = 100;

static int t_src(DWORD slot, InputRaw *raw, DWORD *packet)
{
    if (slot != 0 || !t_live)
        return 0;
    if (raw)
        xbox_PadRawFromGamepad(&t_pad, 0, raw);
    if (packet)
        *packet = t_packet;
    return XBOX_TOUCH_SRC_LIVE | t_held;
}

static void test_core(void)
{
    struct xbox_tilt_config c;
    XBOX_INPUT_STATE st;
    DWORD p0;

    xbox_TiltReset();
    memset(f_pad, 0, sizeof f_pad);
    memset(&t_pad, 0, sizeof t_pad);
    f_plugged[0] = 0;
    f_plugged[1] = 1;
    f_packet[0] = 10;
    f_packet[1] = 20;
    f_pad[1].sThumbLX = 1234;
    t_live = 1;
    t_held = 0;
    xbox_InputSetBackend(&k_fake);
    xbox_InputSetTouchSource(t_src);
    xbox_InputInit();

    /* Off: the touch pad's state as it is. */
    hold(90, 30, 1);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 0
              && st.dwPacketNumber == 100, "off: stock (%d, %lu)", st.Gamepad.sThumbLX,
          (unsigned long)st.dwPacketNumber);

    on_config(&c, XBOX_TILT_AXIS_LEFT_X);
    xbox_TiltSetConfig(&c);
    hold(90, 30, 1);
    hold(74, 30, 120);   /* 16 right */
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS
              && abs(st.Gamepad.sThumbLX - 16384) < 300 && st.Gamepad.sThumbLY == 0,
          "tilt on port 0's left X: %d", st.Gamepad.sThumbLX);
    p0 = st.dwPacketNumber;
    CHECK(p0 > 100, "the packet moved: %lu", (unsigned long)p0);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.dwPacketNumber == p0,
          "no change, same packet");
    CHECK(xbox_InputGetPadState(0, &st) == ERROR_SUCCESS
              && abs(st.Gamepad.sThumbLX - 16384) < 300, "GetPadState sees it");
    CHECK(xbox_InputGetState(1, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 1234
              && st.dwPacketNumber == 20, "port 1 untouched");
    hold(60, 30, 120);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 32767
              && st.dwPacketNumber > p0, "full lock, the packet moved again");

    /* A finger on the touch stick has the axis, even at its centre. */
    t_held = XBOX_TOUCH_SRC_LEFT;
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 0
              && xbox_TiltOwner() == XBOX_TILT_OWNER_PAD, "a finger on the stick: %d",
          st.Gamepad.sThumbLX);
    t_pad.sThumbLX = -30000;
    t_packet++;
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == -30000,
          "the touch stick steers");
    /* A finger on the other stick is no hold on this axis. */
    t_pad.sThumbLX = 0;
    t_held = XBOX_TOUCH_SRC_RIGHT;
    f_now += 300;
    xbox_InputGetState(0, &st);
    hold(80, 30, 120);
    f_now += 300;
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX > 8000
              && xbox_TiltOwner() == XBOX_TILT_OWNER_TILT, "lifted, rested, turned: tilt (%d)",
          st.Gamepad.sThumbLX);

    /* A real pad on port 0 always has the axis, at rest or not, and the
     * phone turning does not take it. */
    f_plugged[0] = 1;
    hold(60, 30, 120);
    for (int i = 0; i < 5; i++) {
        f_now += 300;
        CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 0
                  && xbox_TiltOwner() == XBOX_TILT_OWNER_PAD, "a real pad wins: %d",
              st.Gamepad.sThumbLX);
        hold(i % 2 ? 60 : 100, 30, 60);
    }
    xbox_InputGetState(0, &st);   /* the pad's last read, the phone at 100 */
    /* Unplugged: the touch controls again, and tilt at the next turn. */
    f_plugged[0] = 0;
    xbox_InputTouchChanged();
    xbox_InputGetState(0, &st);
    f_now += 300;
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 0,
          "unplugged, phone still: the touch pad's 0 (%d)", st.Gamepad.sThumbLX);
    hold(80, 30, 120);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX > 8000,
          "then a turn: tilt (%d)", st.Gamepad.sThumbLX);

    /* A game's gate shut (its menus read the stick): the touch pad passes
     * as it is; open, tilt again. */
    xbox_TiltGate(0);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 0,
          "gate shut: the touch pad's 0 (%d)", st.Gamepad.sThumbLX);
    t_pad.sThumbLX = 5000;
    t_packet++;
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 5000,
          "gate shut: the touch pad's value (%d)", st.Gamepad.sThumbLX);
    t_pad.sThumbLX = 0;
    t_packet++;
    xbox_TiltGate(1);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX > 8000
              && xbox_TiltOwner() == XBOX_TILT_OWNER_TILT, "gate open: tilt (%d)",
          st.Gamepad.sThumbLX);

    /* Another axis: a finger on the right stick now holds it. */
    c.axis = XBOX_TILT_AXIS_RIGHT_Y;
    xbox_TiltSetConfig(&c);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbRY == 0,
          "right Y, a finger on the right stick: %d", st.Gamepad.sThumbRY);
    t_held = 0;
    f_now += 300;
    xbox_InputGetState(0, &st);
    hold(70, 30, 120);
    f_now += 300;
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbLX == 0
              && st.Gamepad.sThumbRY > 8000, "right Y: (%d, %d)", st.Gamepad.sThumbLX,
          st.Gamepad.sThumbRY);

    /* Off again: the hook is gone. */
    c.enabled = 0;
    xbox_TiltSetConfig(&c);
    CHECK(xbox_InputGetState(0, &st) == ERROR_SUCCESS && st.Gamepad.sThumbRY == 0
              && st.dwPacketNumber == t_packet, "off: the touch pad's state and packet");
    /* No opt-in: on is still off. */
    c.enabled = 1;
    c.axis = XBOX_TILT_AXIS_NONE;
    xbox_TiltSetConfig(&c);
    CHECK(!xbox_TiltOn(), "axis none is off");
    CHECK(!xbox_TiltOffered(), "not offered with no axis");
    c.axis = XBOX_TILT_AXIS_LEFT_X;
    xbox_TiltSetConfig(&c);
    CHECK(!xbox_TiltOffered(), "not offered before the sensors answer");
    xbox_TiltNoteSensors(1, 0);
    CHECK(xbox_TiltOffered() && !xbox_TiltHasGyro(), "offered with an accelerometer");
    CHECK(!xbox_TiltSensorsFailed(), "no failure yet");
    xbox_TiltNoteOpenFailed();
    CHECK(xbox_TiltOffered() && xbox_TiltSensorsFailed(),
          "an accelerometer that would not open: still offered, the failure noted");
    xbox_InputSetTouchSource(NULL);
    xbox_InputSetBackend(NULL);
    xbox_TiltReset();
}

int main(void)
{
    test_theta();
    test_axis();
    test_centre_at();
    test_landscapes();
    test_recentre();
    test_orientation_rate();
    test_filter();
    test_robust();
    test_arbiter();
    test_core();
    printf("input_tilt: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
