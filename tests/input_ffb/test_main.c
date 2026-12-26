/*
 * input_ffb test: see CMakeLists.txt.
 *
 * The expected values are worked from the spec (openspec change
 * wheel-page-ffb D6 to D8, D10, D11), not read back from ffb.c.
 */
#include "ffb.h"
#include "input_backend.h"
#include "joy_vwheel.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* input_core.c's default backend; never called here. */
const xbox_input_backend xbox_input_host_backend;

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

#define NEAR(a, b) (fabsf((float)(a) - (float)(b)) < 1e-3f)

static const uint32_t ALL = XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_SPRING | XBOX_FFB_HW_DAMPER
                          | XBOX_FFB_HW_SINE | XBOX_FFB_HW_LEFTRIGHT | XBOX_FFB_HW_RUMBLE
                          | XBOX_FFB_HW_AUTOCENTRE | XBOX_FFB_HW_GAIN;

/* ── the recording device, its rows kept ────────────────────────────── */

static uint64_t g_now = 10000;
static uint64_t clock_fn(void) { return g_now; }

static struct xbox_ffb_tick_info g_last;
static char g_ops[4096];
static unsigned g_rows;
static void (*g_rec_record)(void *, const struct xbox_ffb_tick_info *);
static struct xbox_ffb_ops g_ops_t;

static void t_record(void *dev, const struct xbox_ffb_tick_info *t)
{
    g_last = *t;
    g_rows++;
    if (t->ops && *t->ops && strlen(g_ops) + strlen(t->ops) + 2 < sizeof g_ops) {
        if (g_ops[0])
            strcat(g_ops, ";");
        strcat(g_ops, t->ops);
    }
    g_rec_record(dev, t);
}

static void ops_init(void)
{
    g_ops_t = xbox_ffb_rec_ops;
    g_rec_record = g_ops_t.record;
    g_ops_t.record = t_record;
}

/* The position the model reads: a fixed steer, or the virtual wheel. */
static float g_steer, g_angle;
static int pos_fixed(void *ud, float *angle, float *steer)
{
    (void)ud;
    *angle = g_angle;
    *steer = g_steer;
    return 1;
}

static struct xbox_ffb_rec *g_rec;
static int g_h;

static void start(uint32_t caps, const char *path, int strength)
{
    struct xbox_ffb_cfg c;
    xbox_FfbReset();
    xbox_FfbSetClock(clock_fn);
    xbox_FfbCfgDefaults(&c);
    c.strength = strength;
    xbox_FfbSetConfig("046d_c29a", &c);
    g_rec = xbox_FfbRecOpen(path, caps);
    g_ops[0] = 0;
    g_rows = 0;
    g_steer = g_angle = 0.0f;
    g_h = xbox_FfbOpen(&g_ops_t, g_rec, 0, "046d_c29a", pos_fixed, NULL);
}

static void tick(int n)
{
    for (int i = 0; i < n; i++) {
        g_now += XBOX_FFB_TICK_MS;
        xbox_FfbTick(g_now);
    }
}

static struct xbox_ffb_rec_counts counts(void)
{
    struct xbox_ffb_rec_counts c;
    xbox_FfbRecCounts(g_rec, &c);
    return c;
}

static int count_of(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)); p++)
        n++;
    return n;
}

/* ── D6: the mapping, row by row ────────────────────────────────────── */

static void test_map(void)
{
    struct xbox_ffb_cfg c;
    struct xbox_ffb_out w, o;

    xbox_FfbCfgDefaults(&c);
    c.strength = 100;
    memset(&w, 0, sizeof w);

    w.constant = 0.5f;
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT, &c, &w, 0, 0, 0, &o);
    CHECK(NEAR(o.constant, 0.5f), "directional force on a constant");
    xbox_FfbMap(XBOX_FFB_HW_SINE, &c, &w, 0, 0, 0, &o);
    CHECK(o.constant == 0.0f, "no constant: dropped");

    memset(&w, 0, sizeof w);
    w.spring_k = 0.5f;
    w.spring_c = 0.1f;
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_SPRING, &c, &w, 0.3f, 0, 0, &o);
    CHECK(NEAR(o.spring_k, 0.5f) && NEAR(o.spring_c, 0.1f) && o.constant == 0.0f,
          "a hardware spring");
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT, &c, &w, 0.3f, 0, 0, &o);
    CHECK(NEAR(o.constant, -0.5f * (0.3f - 0.1f)) && o.spring_k == 0.0f,
          "an emulated spring: %f", (double)o.constant);
    w.spring_k = 1.0f;
    w.spring_c = 0.0f;
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT, &c, &w, 0.5f, 0, 0, &o);
    CHECK(NEAR(o.constant, -XBOX_FFB_EMU_SPRING_MAX * 0.5f), "the emulated spring's cap: %f",
          (double)o.constant);

    memset(&w, 0, sizeof w);
    w.damper_b = 0.4f;
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_DAMPER, &c, &w, 0, 1.0f, 0, &o);
    CHECK(NEAR(o.damper_b, 0.4f) && o.constant == 0.0f, "a hardware damper");
    w.damper_b = 0.9f;
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT, &c, &w, 0, 1.0f, 0, &o);
    CHECK(NEAR(o.constant, -XBOX_FFB_EMU_DAMPER_MAX), "the emulated damper's cap: %f",
          (double)o.constant);

    memset(&w, 0, sizeof w);
    w.vib_mag = 0.5f;
    w.vib_hz = 12.0f;
    w.lr_low = 0.5f;
    w.lr_high = 0.2f;
    xbox_FfbMap(XBOX_FFB_HW_LEFTRIGHT | XBOX_FFB_HW_SINE, &c, &w, 0, 0, 0, &o);
    CHECK(NEAR(o.lr_low, 0.5f) && NEAR(o.lr_high, 0.2f) && o.vib_mag == 0.0f,
          "left/right before a sine");
    xbox_FfbMap(XBOX_FFB_HW_SINE, &c, &w, 0, 0, 0, &o);
    CHECK(NEAR(o.vib_mag, 0.5f) && NEAR(o.vib_hz, 12.0f), "a sine");
    w.vib_hz = 40.0f;
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT, &c, &w, 0, 0, 0, &o);
    CHECK(NEAR(o.constant, 0.5f) && NEAR(o.vib_hz, XBOX_FFB_EMU_VIB_HZ_MAX),
          "an emulated square, held to 25 Hz: %f %f", (double)o.constant, (double)o.vib_hz);
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT, &c, &w, 0, 0, 20, &o);
    CHECK(NEAR(o.constant, -0.5f), "half a period later: %f", (double)o.constant);
    xbox_FfbMap(XBOX_FFB_HW_RUMBLE, &c, &w, 0, 0, 0, &o);
    CHECK(NEAR(o.rumble_low, 0.5f) && NEAR(o.rumble_high, 0.2f) && o.constant == 0.0f,
          "joystick rumble only");
    xbox_FfbMap(0, &c, &w, 0, 0, 0, &o);
    {
        static const struct xbox_ffb_out zero;
        CHECK(!memcmp(&o, &zero, sizeof o), "nothing: nothing");
    }

    /* The clamp, then the strength, then invert. */
    memset(&w, 0, sizeof w);
    w.constant = 3.0f;
    w.spring_k = 1.0f;
    w.spring_c = 0.4f;
    c.strength = 75;
    xbox_FfbMap(ALL, &c, &w, 0, 0, 0, &o);
    CHECK(NEAR(o.constant, 0.75f) && NEAR(o.spring_k, 0.75f) && NEAR(o.spring_c, 0.4f),
          "clamped, then 75%%: %f %f", (double)o.constant, (double)o.spring_k);
    c.invert = 1;
    xbox_FfbMap(ALL, &c, &w, 0, 0, 0, &o);
    /* A firmware spring's centre is a place on the axis: the motor's sign
     * does not move it. */
    CHECK(NEAR(o.constant, -0.75f) && NEAR(o.spring_c, 0.4f),
          "invert: the pull, not the hardware centre: %f", (double)o.spring_c);
    /* The emulated spring is in the constant, so invert flips all of it,
     * which keeps it a centring force on a reversed motor. */
    memset(&w, 0, sizeof w);
    w.spring_k = 0.5f;
    w.spring_c = 0.2f;
    c.strength = 100;
    xbox_FfbMap(XBOX_FFB_HW_CONSTANT, &c, &w, 0.6f, 0, 0, &o);
    CHECK(NEAR(o.constant, 0.5f * (0.6f - 0.2f)), "invert: the emulated spring flips: %f",
          (double)o.constant);
}

/* ── the model through the recording device ─────────────────────────── */

static void test_open_close(void)
{
    struct xbox_ffb_rec_counts n;
    char what[160];

    start(ALL, NULL, 75);
    CHECK(g_h >= 0, "opened");
    n = counts();
    /* constant, spring, damper and left/right: the sine waits behind them. */
    CHECK(n.create == 4 && n.run == 4 && n.autocentre == 1 && n.last_autocentre == 0,
          "created once, run at 0, autocentre off: %u %u %u", n.create, n.run, n.autocentre);
    tick(1);
    CHECK(strstr(g_ops, "create:constant") && strstr(g_ops, "run:leftright")
          && !strstr(g_ops, "create:sine"), "the first row's ops: %s", g_ops);
    CHECK(xbox_FfbHandleOf(0) == g_h && xbox_FfbHandleOf(1) == -1, "handles");
    xbox_FfbDescribe(0, what, sizeof what);
    CHECK(!strcmp(what, "constant force, spring, damper, vibration"), "describe: %s", what);
    CHECK(xbox_FfbCanMask(0) == (XBOX_FFB_CAN_FORCE | XBOX_FFB_CAN_SPRING | XBOX_FFB_CAN_DAMPER
                                 | XBOX_FFB_CAN_VIBRATE), "can mask");
    CHECK(xbox_FfbCanMask(1) == 0, "no device: 0");
    xbox_FfbShutdown();
    CHECK(xbox_FfbCount() == 0 && xbox_FfbCaps(0) == 0, "shut down");

    /* The in-kernel DFGT: constant force and autocentre only. */
    g_rec = NULL;
    start(XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_AUTOCENTRE, NULL, 75);
    xbox_FfbDescribe(0, what, sizeof what);
    CHECK(!strcmp(what, "constant force, spring (emulated), damper (emulated), vibration"
                        " (emulated)"), "describe: %s", what);
    n = counts();
    CHECK(n.create == 1, "one effect");
    {
        /* Shutdown: stopped, the autocentre given back at the centring. */
        struct xbox_ffb_rec *r = g_rec;
        struct xbox_ffb_rec_counts before;
        xbox_FfbRecCounts(r, &before);
        CHECK(before.stop_all == 0, "not stopped yet");
    }
    xbox_FfbClose(g_h, 1);
    start(XBOX_FFB_HW_RUMBLE, NULL, 75);
    xbox_FfbDescribe(0, what, sizeof what);
    CHECK(!strcmp(what, "rumble only"), "describe: %s", what);
    CHECK(xbox_FfbCanMask(0) == XBOX_FFB_CAN_VIBRATE, "rumble only: vibrate");
    CHECK(counts().create == 0, "no effects on a rumble-only device");
    xbox_FfbClose(g_h, 1);
    start(XBOX_FFB_HW_GAIN, NULL, 75);
    CHECK(g_h == -1, "a device with no output is no force device");
}

/* Every exit path stops the forces and leaves the wheel's own centring. */
static int g_stop, g_auto = -1, g_closed;
static uint32_t s_caps(void *d) { (void)d; return XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_AUTOCENTRE; }
static int s_create(void *d, int k) { (void)d; (void)k; return 0; }
static int s_stop(void *d) { (void)d; g_stop++; return 0; }
static int s_auto(void *d, int p) { (void)d; g_auto = p; return 0; }
static void s_close(void *d) { (void)d; g_closed++; }

static void test_shutdown(void)
{
    static const struct xbox_ffb_ops ops = { s_caps, s_create, NULL, NULL, s_stop, NULL, s_auto,
                                             s_close, NULL };
    struct xbox_ffb_cfg c;

    xbox_FfbReset();
    xbox_FfbCfgDefaults(&c);
    c.centring = 40;
    xbox_FfbSetConfig("046d_c29a", &c);
    CHECK(xbox_FfbOpen(&ops, NULL, 1, "046d_c29a", NULL, NULL) >= 0 && g_auto == 0, "open");
    xbox_FfbShutdown();
    CHECK(g_stop == 1 && g_auto == 40 && g_closed == 1, "shutdown: stop %d auto %d close %d",
          g_stop, g_auto, g_closed);
    g_auto = -1;
    CHECK(xbox_FfbOpen(&ops, NULL, 1, "046d_c29a", NULL, NULL) >= 0, "again");
    xbox_FfbClose(xbox_FfbHandleOf(1), 0);
    CHECK(g_stop == 2 && g_auto == 0 && g_closed == 2, "unplug: stopped and closed, autocentre"
          " untouched (the device is gone)");
    /* Any other close (forces off, listen over, unbound, a new player):
     * the wheel's own centring at the player's value, never left at 0. */
    CHECK(xbox_FfbOpen(&ops, NULL, 1, "046d_c29a", NULL, NULL) >= 0 && g_auto == 0, "a third");
    xbox_FfbClose(xbox_FfbHandleOf(1), 1);
    CHECK(g_stop == 3 && g_auto == 40 && g_closed == 3, "close: autocentre back at 40: %d",
          g_auto);
    /* The exit's try-lock path does the same with the locks free. */
    g_auto = -1;
    CHECK(xbox_FfbOpen(&ops, NULL, 1, "046d_c29a", NULL, NULL) >= 0, "a fourth");
    CHECK(xbox_FfbShutdownTry() == 0 && g_auto == 40 && g_closed == 4 && xbox_FfbCount() == 0,
          "shutdown at exit, locks tried: %d", g_auto);
}

/* A kind that will not create leaves the caps: emulated, not lost. */
static int fail_kind = -1;
static uint32_t f_caps(void *d)
{
    (void)d;
    return XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_SPRING | XBOX_FFB_HW_LEFTRIGHT | XBOX_FFB_HW_SINE;
}
static int f_create(void *d, int k) { (void)d; return k == fail_kind ? -1 : 0; }

static void test_create_fails(void)
{
    static const struct xbox_ffb_ops ops = { f_caps, f_create, NULL, NULL, NULL, NULL, NULL,
                                             NULL, NULL };
    char what[160];
    int h;

    xbox_FfbReset();
    fail_kind = XBOX_FFB_FX_SPRING;
    h = xbox_FfbOpen(&ops, NULL, 0, "046d_c29a", NULL, NULL);
    CHECK(h >= 0 && !(xbox_FfbCaps(0) & XBOX_FFB_HW_SPRING), "no spring effect: no spring cap");
    xbox_FfbDescribe(0, what, sizeof what);
    CHECK(strstr(what, "spring (emulated)") != NULL, "the spring emulated: %s", what);
    xbox_FfbClose(h, 0);
    fail_kind = XBOX_FFB_FX_LEFTRIGHT;
    h = xbox_FfbOpen(&ops, NULL, 0, "046d_c29a", NULL, NULL);
    CHECK(h >= 0 && (xbox_FfbCaps(0) & (XBOX_FFB_HW_LEFTRIGHT | XBOX_FFB_HW_SINE))
                        == XBOX_FFB_HW_SINE, "left/right failed: the sine takes the vibration");
    xbox_FfbClose(h, 0);
    fail_kind = -1;
}

static void test_sources(void)
{
    struct xbox_ffb_frame f;
    struct xbox_ffb_rec_counts n0, n1;

    ops_init();
    start(ALL, NULL, 75);
    /* No mod: the title's rumble at 60%, and the base spring at 30%. */
    CHECK(xbox_FfbPadRumble(0, 65535, 0) == 1, "a device on player 1 takes port 0's rumble");
    CHECK(xbox_FfbPadRumble(1, 65535, 0) == 0, "none on player 2");
    tick(1);
    CHECK(g_last.src == (XBOX_FFB_SRC_PAD | XBOX_FFB_SRC_BASE), "pad and base: %x", g_last.src);
    CHECK(NEAR(g_last.out.lr_low, 0.6f * 0.75f) && NEAR(g_last.out.spring_k, 0.3f * 0.75f)
          && g_last.out.spring_c == 0.0f, "levels: %f %f", (double)g_last.out.lr_low,
          (double)g_last.out.spring_k);
    xbox_FfbPadRumble(0, 0, 0);

    /* A claiming mod: its frame, no pad rumble, no base. */
    CHECK(xbox_FfbClaim() == 0 && xbox_FfbClaim() == -1, "one driver");
    memset(&f, 0, sizeof f);
    f.size = sizeof f;
    f.force = 0.5f;
    f.spring = 0.4f;
    f.spring_centre = -0.2f;
    f.damper = 2.0f;                    /* clamped to 1 */
    xbox_FfbPadRumble(0, 65535, 65535);
    xbox_FfbModFrame(0, &f, g_now);
    tick(1);
    CHECK(g_last.src == XBOX_FFB_SRC_MOD, "the mod alone: %x", g_last.src);
    CHECK(NEAR(g_last.out.constant, 0.375f) && NEAR(g_last.out.spring_k, 0.3f)
          && NEAR(g_last.out.spring_c, -0.2f) && NEAR(g_last.out.damper_b, 0.75f)
          && g_last.out.lr_low == 0.0f, "the mod's frame at 75%%: %f %f %f %f",
          (double)g_last.out.constant, (double)g_last.out.spring_k, (double)g_last.out.spring_c,
          (double)g_last.out.damper_b);
    f.flags = XBOX_FFB_PASS_PAD_RUMBLE;
    xbox_FfbModFrame(0, &f, g_now);
    tick(1);
    CHECK(g_last.src == (XBOX_FFB_SRC_MOD | XBOX_FFB_SRC_PAD) && g_last.out.lr_low > 0.4f,
          "PASS_PAD_RUMBLE lets the title's rumble through");
    xbox_FfbPadRumble(0, 0, 0);
    f.flags = 0;

    /* Stale: 200 ms of silence, then a 250 ms fade, the base coming in. */
    xbox_FfbModFrame(0, &f, g_now);
    tick(20);
    CHECK(!(g_last.mute & XBOX_FFB_MUTE_STALE) && NEAR(g_last.out.constant, 0.375f),
          "fresh for 200 ms");
    tick(13);                           /* 330 ms: past the line by 130 */
    CHECK((g_last.mute & XBOX_FFB_MUTE_STALE) && g_last.out.constant > 0.1f
          && g_last.out.constant < 0.375f && (g_last.src & XBOX_FFB_SRC_BASE),
          "fading: %f, src %x", (double)g_last.out.constant, g_last.src);
    tick(15);                           /* 480 ms */
    CHECK(g_last.out.constant == 0.0f && g_last.src == XBOX_FFB_SRC_BASE
          && NEAR(g_last.out.spring_k, 0.3f * 0.75f), "faded: the base alone");
    CHECK(xbox_FfbCanMask(0) != 0, "stale is not silence");
    xbox_FfbModFrame(0, &f, g_now);
    tick(1);
    CHECK(!(g_last.mute & XBOX_FFB_MUTE_STALE) && g_last.src == XBOX_FFB_SRC_MOD, "back");

    /* Each mute zeroes the output within a tick and leaves the effects. */
    n0 = counts();
    {
        static const unsigned bits[] = { XBOX_FFB_MUTE_MENU, XBOX_FFB_MUTE_FOCUS,
                                         XBOX_FFB_MUTE_SUSPEND };
        for (unsigned i = 0; i < 3; i++) {
            xbox_FfbModFrame(0, &f, g_now);
            xbox_FfbMute(bits[i], 1);
            tick(1);
            CHECK(g_last.out.constant == 0.0f && g_last.out.spring_k == 0.0f
                  && g_last.out.damper_b == 0.0f && (g_last.mute & bits[i]) && g_last.src == 0,
                  "mute %x: %f", bits[i], (double)g_last.out.constant);
            CHECK(xbox_FfbCanMask(0) == 0, "muted: nothing reaches the hands");
            xbox_FfbMute(bits[i], 0);
            xbox_FfbModFrame(0, &f, g_now);
            tick(1);
            CHECK(NEAR(g_last.out.constant, 0.375f), "unmuted %x", bits[i]);
        }
    }
    n1 = counts();
    CHECK(n1.create == n0.create && n1.stop_all == 0, "updated to 0, never stopped or destroyed");
    {
        struct xbox_ffb_cfg c;
        xbox_FfbCfgDefaults(&c);
        c.on = 0;
        xbox_FfbSetConfig("046d_c29a", &c);
        xbox_FfbModFrame(0, &f, g_now);
        tick(1);
        CHECK((g_last.mute & XBOX_FFB_MUTE_OFF) && g_last.out.constant == 0.0f, "ffb = false");
        c.on = 1;
        c.strength = 75;
        xbox_FfbSetConfig("046d_c29a", &c);
        xbox_FfbSetEnabled(0);
        xbox_FfbModFrame(0, &f, g_now);
        tick(1);
        CHECK((g_last.mute & XBOX_FFB_MUTE_OFF) && g_last.out.constant == 0.0f, "input.ffb off");
        xbox_FfbSetEnabled(1);
    }

    /* The test pulse survives MENU only. */
    xbox_FfbMute(XBOX_FFB_MUTE_MENU, 1);
    xbox_FfbTest(XBOX_FFB_TEST_LEFT, "046d_c29b", g_now);
    tick(1);
    CHECK(g_last.src == 0 && g_last.out.constant == 0.0f,
          "another wheel's test leaves this one alone");
    xbox_FfbTest(XBOX_FFB_TEST_LEFT, "046d_c29a", g_now);
    tick(1);
    CHECK(g_last.src == XBOX_FFB_SRC_TEST && NEAR(g_last.out.constant, -0.6f * 0.75f),
          "a left pull from the menu: %f", (double)g_last.out.constant);
    xbox_FfbMute(XBOX_FFB_MUTE_FOCUS, 1);
    tick(1);
    CHECK(g_last.out.constant == 0.0f, "focus lost: no test either");
    xbox_FfbMute(XBOX_FFB_MUTE_FOCUS, 0);
    tick(100);
    CHECK(g_last.src == 0 && g_last.out.constant == 0.0f, "the pulse ends after 1 s");
    xbox_FfbTest(XBOX_FFB_TEST_RUMBLE, NULL, g_now);
    tick(1);
    CHECK(g_last.out.lr_low > 0.5f, "a rumble test");
    tick(100);
    xbox_FfbMute(XBOX_FFB_MUTE_MENU, 0);

    /* Jolts: linear decay, 4 slots, the oldest dropped. */
    xbox_FfbModFrame(0, &f, g_now);
    f.force = 0.0f;
    f.spring = 0.0f;
    f.damper = 0.0f;
    xbox_FfbModFrame(0, &f, g_now);
    xbox_FfbJolt(0, 0.8f, 100, g_now);
    tick(5);
    CHECK(NEAR(g_last.jolt, 0.4f) && NEAR(g_last.out.constant, 0.3f), "half way: %f",
          (double)g_last.jolt);
    xbox_FfbModFrame(0, &f, g_now);
    tick(6);
    CHECK(g_last.jolt == 0.0f, "ended");
    for (int i = 0; i < 5; i++) {
        xbox_FfbJolt(0, 0.1f * (float)(i + 1), 1000, g_now);
        g_now += 1;
    }
    xbox_FfbModFrame(0, &f, g_now);
    g_now -= XBOX_FFB_TICK_MS;
    tick(1);
    /* 0.2 + 0.3 + 0.4 + 0.5, each about 1% decayed; the 0.1 dropped. */
    CHECK(g_last.jolt > 1.3f && g_last.jolt < 1.4f, "four slots: %f", (double)g_last.jolt);
    CHECK(xbox_FfbJolt(4, 1, 100, g_now) == -1 && xbox_FfbModFrame(4, &f, g_now) == -1,
          "player out of range");
    xbox_FfbUnclaim();
    xbox_FfbClose(g_h, 1);
}

/* D8: created once, updated only past a step, at most once a tick. */
static void test_diffing(void)
{
    struct xbox_ffb_frame f;
    struct xbox_ffb_rec_counts n0, n1;
    unsigned prev;
    int bad = 0;

    start(ALL, NULL, 100);
    xbox_FfbClaim();
    memset(&f, 0, sizeof f);
    f.size = sizeof f;
    f.force = 0.25f;
    xbox_FfbModFrame(0, &f, g_now);
    tick(1);
    n0 = counts();
    for (int i = 0; i < 50; i++) {
        xbox_FfbModFrame(0, &f, g_now);
        tick(1);
    }
    n1 = counts();
    CHECK(n1.update == n0.update, "a steady force sends nothing (%u updates)",
          n1.update - n0.update);
    f.force = 0.25f + 1.0f / 1024.0f;
    xbox_FfbModFrame(0, &f, g_now);
    tick(1);
    CHECK(counts().update == n1.update, "inside the constant's step (1/512)");
    f.force = 0.25f + 1.0f / 256.0f;
    xbox_FfbModFrame(0, &f, g_now);
    tick(1);
    CHECK(counts().update == n1.update + 1, "past it");
    f.spring = 0.5f;
    xbox_FfbModFrame(0, &f, g_now);
    tick(1);
    n1 = counts();
    f.spring = 0.5f + 1.0f / 512.0f;
    xbox_FfbModFrame(0, &f, g_now);
    tick(1);
    CHECK(counts().update == n1.update, "inside a coefficient's step (1/256)");

    /* 10 000 random ticks: never a create, at most one update per effect
     * per tick. */
    srand(7);
    prev = counts().update;
    for (int i = 0; i < 10000; i++) {
        f.force = (float)(rand() % 2001 - 1000) / 1000.0f;
        f.spring = (float)(rand() % 1001) / 1000.0f;
        f.spring_centre = (float)(rand() % 2001 - 1000) / 1000.0f;
        f.damper = (float)(rand() % 1001) / 1000.0f;
        f.vibrate = (float)(rand() % 1001) / 1000.0f;
        f.vibrate_hz = (float)(rand() % 60);
        if (rand() % 3)
            xbox_FfbModFrame(0, &f, g_now);
        if (rand() % 50 == 0)
            xbox_FfbMute(XBOX_FFB_MUTE_FOCUS, rand() & 1);
        if (rand() % 20 == 0)
            xbox_FfbPadRumble(0, (uint16_t)rand(), (uint16_t)rand());
        g_steer = (float)(rand() % 2001 - 1000) / 1000.0f;
        tick(1);
        if (counts().update - prev > 4)
            bad++;
        prev = counts().update;
    }
    xbox_FfbMute(XBOX_FFB_MUTE_FOCUS, 0);
    CHECK(counts().create == n0.create, "no create after open over 10 000 ticks");
    CHECK(bad == 0, "at most one update per effect per tick (%d ticks over)", bad);
    xbox_FfbUnclaim();
    xbox_FfbClose(g_h, 1);

    /* The vibration periods (D8): the low motor 12 Hz, the high one 40. */
    start(XBOX_FFB_HW_SINE, NULL, 100);
    g_ops[0] = 0;
    xbox_FfbPadRumble(0, 65535, 0);
    tick(1);
    CHECK(NEAR(g_last.out.vib_hz, 12.0f) && NEAR(g_last.out.vib_mag, 0.6f),
          "low: 12 Hz at 60%%: %f %f", (double)g_last.out.vib_hz, (double)g_last.out.vib_mag);
    xbox_FfbPadRumble(0, 0, 65535);
    tick(1);
    CHECK(NEAR(g_last.out.vib_hz, 40.0f) && NEAR(g_last.out.vib_mag, 0.36f),
          "high: 40 Hz at 0.6 of it: %f %f", (double)g_last.out.vib_hz,
          (double)g_last.out.vib_mag);
    xbox_FfbPadRumble(0, 0, 0);
    tick(1);
    CHECK(g_last.out.vib_mag == 0.0f && count_of(g_ops, "update:sine") == 1 + 3,
          "the open's update, then three changes, three updates: %s", g_ops);
    xbox_FfbClose(g_h, 1);

    /* Joystick rumble: renewed every 200 ms while held, 0 once. */
    start(XBOX_FFB_HW_RUMBLE, NULL, 100);
    xbox_FfbPadRumble(0, 32768, 0);
    tick(1);
    n0 = counts();
    CHECK(n0.rumble == 1 && n0.rumble_low > 0.29f, "rumble %u %f", n0.rumble,
          (double)n0.rumble_low);
    tick(20);
    CHECK(counts().rumble == 2, "renewed: %u", counts().rumble);
    xbox_FfbPadRumble(0, 0, 0);
    tick(5);
    CHECK(counts().rumble == 3 && counts().rumble_low == 0.0f, "stopped once");
    xbox_FfbClose(g_h, 1);
}

static void test_csv_scope(void)
{
    const char *path = "ffb_test.csv";
    struct xbox_ffb_scope_pt pts[XBOX_FFB_SCOPE];
    char line[1024];
    FILE *f;
    int rows = 0, cols = 1, have_create = 0;
    struct xbox_ffb_frame fr;

    start(XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_SPRING, path, 100);
    xbox_FfbClaim();
    memset(&fr, 0, sizeof fr);
    fr.size = sizeof fr;
    for (int i = 0; i < 450; i++) {
        fr.force = i < 400 ? 0.1f : 0.5f;
        xbox_FfbModFrame(0, &fr, g_now);
        g_steer = 0.25f;
        tick(1);
    }
    CHECK(xbox_FfbScope(0, pts, XBOX_FFB_SCOPE) == XBOX_FFB_SCOPE, "the ring holds 400");
    CHECK(NEAR(pts[XBOX_FFB_SCOPE - 1].force, 0.5f) && NEAR(pts[0].force, 0.1f)
          && NEAR(pts[10].angle, 0.25f), "oldest first: %f %f", (double)pts[0].force,
          (double)pts[XBOX_FFB_SCOPE - 1].force);
    CHECK(xbox_FfbScope(0, pts, 10) == 10 && NEAR(pts[9].force, 0.5f), "the last 10");
    CHECK(xbox_FfbScope(2, pts, 10) == 0, "an empty player");
    xbox_FfbUnclaim();
    xbox_FfbClose(g_h, 1);
    if (!(f = fopen(path, "r"))) {
        CHECK(0, "the CSV was written");
        return;
    }
    if (fgets(line, sizeof line, f))
        for (char *p = line; *p; p++)
            cols += *p == ',';
    CHECK(cols == 27 && !strncmp(line, "t_ms,player,src,mute,req_force", 30)
          && strstr(line, ",ops\n"), "the header: %d columns", cols);
    while (fgets(line, sizeof line, f)) {
        rows++;
        if (strstr(line, "create:constant;update:constant;run:constant"))
            have_create = 1;
    }
    fclose(f);
    CHECK(rows == 450, "a row a tick: %d", rows);
    CHECK(have_create, "the ops field");
    remove(path);
    {
        char p[64];
        uint32_t caps;
        int ph;
        CHECK(xbox_FfbFakeSpec("x.csv;caps=constant+rumble;phantom", p, sizeof p, &caps, &ph)
              && !strcmp(p, "x.csv") && caps == (XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_RUMBLE)
              && ph, "spec: %s %x %d", p, caps, ph);
        CHECK(xbox_FfbFakeSpec("y.csv", p, sizeof p, &caps, &ph) && caps == 0xFF && !ph,
              "default: every cap");
        CHECK(!xbox_FfbFakeSpec("", p, sizeof p, &caps, &ph), "empty");
    }
}

/* ── the virtual wheel ──────────────────────────────────────────────── */

static void test_vwheel_script(void)
{
    struct xbox_vwheel vw;
    char err[200];

    CHECK(xbox_VWheelPreset(&vw, "dfgt") == 0 && vw.vid == 0x046d && vw.pid == 0xc29a
          && vw.degrees == 900 && vw.naxes == 3 && vw.nbuttons == 25 && vw.nhats == 1,
          "the DFGT preset");
    CHECK(xbox_VWheelPreset(&vw, "g29") == 0 && vw.pid == 0xc24f, "the G29 preset");
    CHECK(xbox_VWheelLoad(&vw, "g27", err, sizeof err) == -1, "unknown preset: %s", err);
    CHECK(xbox_VWheelAxis(&vw, 1) == 32767 && xbox_VWheelAxis(&vw, 2) == 32767,
          "pedals rest at +32767");

    xbox_VWheelPreset(&vw, "dfgt");
    CHECK(xbox_VWheelParse(&vw,
                           "# a lap\n"
                           "device 046d:c29b \"G27 Racing Wheel\" degrees=540 buttons=20\n"
                           "physics inertia=0.03 friction=0.1 torque=3\n"
                           "0:steer=0\n"
                           "500:steer=-90~400   1000:throttle=1~200\n"
                           "1200:button3=1 1300:button3=0 1400:hat0=upleft\n"
                           "2000:hands=off\n"
                           "\n"
                           "3000:hands=on 4000:@end\n",
                           "t.joy", err, sizeof err) == 0, "parse: %s", err);
    CHECK(vw.pid == 0xc29b && !strcmp(vw.name, "G27 Racing Wheel") && vw.degrees == 540
          && vw.nbuttons == 20 && NEAR(vw.inertia, 0.03f) && NEAR(vw.torque, 3.0f),
          "device and physics lines");
    CHECK(vw.nsteps == 9 && vw.clock_g == 0, "steps: %d", vw.nsteps);
    xbox_VWheelStep(&vw, 1, 0, NULL, NULL);
    xbox_VWheelStep(&vw, 700, 0, NULL, NULL);
    CHECK(fabsf(vw.target + 45.0f) < 0.5f, "half the ramp: %f", (double)vw.target);
    xbox_VWheelStep(&vw, 1100, 0, NULL, NULL);
    CHECK(fabsf(vw.angle + 90.0f) < 0.5f && fabsf(vw.pedal[0] - 0.5f) < 0.01f,
          "the hand landed; the throttle half way: %f %f", (double)vw.angle,
          (double)vw.pedal[0]);
    CHECK(xbox_VWheelAxis(&vw, 0) < -10000 && xbox_VWheelAxis(&vw, 1) < 1000
          && xbox_VWheelAxis(&vw, 1) > -1000, "axes: %d %d", xbox_VWheelAxis(&vw, 0),
          xbox_VWheelAxis(&vw, 1));
    xbox_VWheelStep(&vw, 1250, 0, NULL, NULL);
    CHECK(vw.buttons == (1u << 3), "button3");
    xbox_VWheelStep(&vw, 1500, 0, NULL, NULL);
    CHECK(vw.buttons == 0 && vw.hat[0] == 9, "released; hat up-left");
    xbox_VWheelStep(&vw, 2500, 0, NULL, NULL);
    CHECK(!vw.hands_on, "hands off");
    xbox_VWheelStep(&vw, 4000, 0, NULL, NULL);
    CHECK(vw.hands_on && vw.ended, "hands on, @end");

    /* The poll clock, sorted, and the errors with their lines. */
    xbox_VWheelPreset(&vw, "dfgt");
    CHECK(xbox_VWheelParse(&vw, "g300:button0=1 g120:throttle=1\n", "g.joy", err, sizeof err)
          == 0 && vw.clock_g == 1 && vw.step[0].at == 120, "g clock, sorted");
    xbox_VWheelStep(&vw, 1, 0, NULL, NULL);
    xbox_VWheelStep(&vw, 50000, 200, NULL, NULL);
    CHECK(vw.pedal[0] == 1.0f && vw.buttons == 0, "by polls, not ms");
    xbox_VWheelStep(&vw, 50001, 300, NULL, NULL);
    CHECK(vw.buttons == 1, "poll 300");
    {
        static const struct { const char *text; const char *want; } bad[] = {
            { "0:steer=0\ng5:steer=1\n", "e.joy:2: 'g5': one clock" },
            { "\n\n0:wiggle=1\n", "e.joy:3:" },
            { "0:steer=x\n", "e.joy:1: 'x' is not a number" },
            { "0:throttle=2\n", "e.joy:1: throttle is 0 to 1" },
            { "0:button64=1\n", "e.joy:1:" },
            { "0:hat0=sideways\n", "e.joy:1:" },
            { "0:hands=maybe\n", "e.joy:1:" },
            { "steer=1\n", "e.joy:1:" },
            { "0:steer=1~x\n", "e.joy:1:" },
            { "device 046d\n", "e.joy:1: device wants" },
            { "physics mass=1\n", "e.joy:1: physics" },
        };
        for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            xbox_VWheelPreset(&vw, "dfgt");
            err[0] = 0;
            CHECK(xbox_VWheelParse(&vw, bad[i].text, "e.joy", err, sizeof err) == -1
                  && !strncmp(err, bad[i].want, strlen(bad[i].want)), "error %u: %s", i, err);
        }
    }
}

/* Closed loop: the model drives the virtual wheel through the recording
 * device's torque. Lock 360, so steer is the angle over 180. */
struct loop { struct xbox_vwheel vw; struct xbox_ffb_rec *rec; int reversed; };
static struct loop g_loop;

static int pos_vw(void *ud, float *angle, float *steer)
{
    struct loop *l = ud;
    float s = l->vw.angle / 180.0f;
    *angle = l->vw.angle;
    *steer = s > 1.0f ? 1.0f : s < -1.0f ? -1.0f : s;
    return 1;
}

static float torque_vw(void *ud, float angle, float rate)
{
    struct loop *l = ud;
    float s = angle / 180.0f;
    float t = xbox_FfbRecTorque(l->rec, s > 1.0f ? 1.0f : s < -1.0f ? -1.0f : s,
                                rate / 180.0f / 10.0f);
    /* A motor whose sign the driver reports the other way round. */
    return l->reversed ? -t : t;
}

/* From 90 degrees, hands off, for ms: the trajectory at each tick, the
 * peaks of |angle| after the first crossing. */
static void run_release(uint32_t caps, int centring, float mod_spring, int ms, float *traj,
                        float *peak_first, float *peak_last, float *at2s)
{
    struct xbox_ffb_cfg c;
    struct xbox_ffb_frame f;
    char err[120];
    float prev = 90.0f, pk = 0.0f;
    int crossings = 0, h;

    xbox_FfbReset();
    xbox_FfbSetClock(clock_fn);
    xbox_FfbCfgDefaults(&c);
    c.strength = 100;
    c.centring = centring;
    xbox_FfbSetConfig("046d_c29a", &c);
    xbox_VWheelPreset(&g_loop.vw, "dfgt");
    /* A light rim (0.008 kg m^2) rather than the default, a
     * DFGT with its motor: with the default J = 0.02 and b = 0.05 any
     * spring's swing decays as exp(-b t / 2J), about 7 degrees left of 90
     * after 2 s however stiff the spring, so D14's 2 s bound wants
     * b / 2J >= 2.25 (noted in the change's NOTES). */
    xbox_VWheelParse(&g_loop.vw, "physics inertia=0.008\n0:steer=90\n100:hands=off\n", "loop",
                     err, sizeof err);
    g_loop.rec = xbox_FfbRecOpen(NULL, caps);
    h = xbox_FfbOpen(&xbox_ffb_rec_ops, g_loop.rec, 0, "046d_c29a", pos_vw, &g_loop);
    if (mod_spring > 0.0f) {
        xbox_FfbClaim();
        memset(&f, 0, sizeof f);
        f.size = sizeof f;
        f.spring = mod_spring;
    }
    *peak_first = *peak_last = 0.0f;
    for (uint64_t t = 1; t <= (uint64_t)(ms + 100); t += XBOX_FFB_TICK_MS) {
        g_now += XBOX_FFB_TICK_MS;
        xbox_VWheelStep(&g_loop.vw, t, 0, torque_vw, &g_loop);
        if (mod_spring > 0.0f)
            xbox_FfbModFrame(0, &f, g_now);
        xbox_FfbTick(g_now);
        if (t > 100) {
            float a = g_loop.vw.angle;
            int idx = (int)((t - 101) / XBOX_FFB_TICK_MS);
            if (traj)
                traj[idx] = a;
            if (t >= 2100 && t < 2110)
                *at2s = a;
            if ((a > 0.0f) != (prev > 0.0f)) {
                if (crossings == 1)
                    *peak_first = pk;
                crossings++;
                pk = 0.0f;
            }
            if (fabsf(a) > pk)
                pk = fabsf(a);
            prev = a;
        }
    }
    *peak_last = pk;
    if (mod_spring > 0.0f)
        xbox_FfbUnclaim();
    xbox_FfbClose(h, 1);
}

static void test_closed_loop(void)
{
    static float a[1100], b[1100];
    float pf, pl, at2 = 999.0f, diff = 0.0f;

    /* The in-kernel DFGT: the centring spring emulated in the constant. */
    run_release(XBOX_FFB_HW_CONSTANT, 30, 0.0f, 3000, a, &pf, &pl, &at2);
    CHECK(fabsf(at2) < 1.0f, "a released wheel at 90 is within 1 degree in 2 s: %f",
          (double)at2);
    CHECK(pl <= pf + 0.01f, "no growing oscillation: %f then %f", (double)pf, (double)pl);
    /* With a hardware spring the wheel goes the same way, within a
     * tolerance (the emulation runs at 100 Hz, the firmware's does not). */
    run_release(XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_SPRING, 30, 0.0f, 3000, b, &pf, &pl, &at2);
    CHECK(fabsf(at2) < 1.0f, "hardware spring: %f", (double)at2);
    for (int i = 0; i < 300; i++)
        if (fabsf(a[i] - b[i]) > diff)
            diff = fabsf(a[i] - b[i]);
    CHECK(diff < 8.0f, "emulated and hardware springs agree within 8 degrees: %f",
          (double)diff);
    /* An emulated spring at its cap for 10 s does not grow. */
    run_release(XBOX_FFB_HW_CONSTANT, 0, 1.0f, 10000, NULL, &pf, &pl, &at2);
    CHECK(pl <= pf + 0.01f && pl < 1.0f, "at the cap: first peak %f, last %f", (double)pf,
          (double)pl);
}

/* The runaway guard: script on the virtual wheel (default DFGT physics)
 * with the emulated centring at 30, the motor reversed or not, for ms.
 * Returns 1 when the guard held the emulated terms; *torque_after is the
 * device's torque at the end, at the wheel's own position. */
static int run_guard(const char *script, int reversed, int ms, float *max_angle,
                     float *torque_after)
{
    struct xbox_ffb_cfg c;
    char err[120];
    int h, held = 0;

    xbox_FfbReset();
    xbox_FfbSetClock(clock_fn);
    xbox_FfbCfgDefaults(&c);
    c.strength = 100;
    c.centring = 30;
    xbox_FfbSetConfig("046d_c29a", &c);
    xbox_VWheelPreset(&g_loop.vw, "dfgt");
    err[0] = 0;
    CHECK(xbox_VWheelParse(&g_loop.vw, script, "guard", err, sizeof err) == 0, "script: %s", err);
    g_loop.rec = xbox_FfbRecOpen(NULL, XBOX_FFB_HW_CONSTANT);
    g_loop.reversed = reversed;
    h = xbox_FfbOpen(&xbox_ffb_rec_ops, g_loop.rec, 0, "046d_c29a", pos_vw, &g_loop);
    *max_angle = 0.0f;
    for (uint64_t t = 1; t <= (uint64_t)ms; t += XBOX_FFB_TICK_MS) {
        g_now += XBOX_FFB_TICK_MS;
        xbox_VWheelStep(&g_loop.vw, t, 0, torque_vw, &g_loop);
        xbox_FfbTick(g_now);
        held |= xbox_FfbEmuHeld(0);
        if (fabsf(g_loop.vw.angle) > *max_angle)
            *max_angle = fabsf(g_loop.vw.angle);
    }
    *torque_after = torque_vw(&g_loop, g_loop.vw.angle, 0.0f);
    if (held) {
        /* Invert force changing re-arms the emulation. */
        c.invert = 1;
        xbox_FfbSetConfig("046d_c29a", &c);
        g_now += XBOX_FFB_TICK_MS;
        xbox_FfbTick(g_now);
        CHECK(!xbox_FfbEmuHeld(0), "Invert force re-arms the emulated terms");
    }
    xbox_FfbClose(h, 1);
    g_loop.reversed = 0;
    return held;
}

static void test_runaway(void)
{
    static char crank[4096];
    float mx, after;
    size_t n = 0;

    /* Reversed: let go just off centre, the emulated spring pushes the rim
     * to the stop. The guard catches it and drops the push. */
    CHECK(run_guard("0:steer=10\n100:hands=off\n", 1, 3000, &mx, &after),
          "a reversed motor's runaway is caught (max %f deg)", (double)mx);
    CHECK(fabsf(after) < 0.01f, "then no emulated push: %f", (double)after);
    /* Right way round: released, it centres and the guard never fires. */
    CHECK(!run_guard("0:steer=90\n100:hands=off\n", 0, 3000, &mx, &after),
          "a correct wheel released: no hold");
    /* A hand cranking to near the lock and back, smoothly (accelerating
     * for 200 ms, then braking), against the spring: no hold. */
    n += (size_t)snprintf(crank + n, sizeof crank - n, "0:steer=0\n");
    for (int i = 1; i <= 40; i++) {
        float u = (float)i / 40.0f;
        float a = 170.0f * (u < 0.5f ? 2.0f * u * u : 1.0f - 2.0f * (1.0f - u) * (1.0f - u));
        n += (size_t)snprintf(crank + n, sizeof crank - n, "%d:steer=%.2f~10\n", 100 + i * 10,
                              (double)a);
    }
    n += (size_t)snprintf(crank + n, sizeof crank - n, "1000:steer=0~400\n");
    CHECK(!run_guard(crank, 0, 2000, &mx, &after) && mx > 160.0f,
          "a hand cranking to lock and back: no hold (max %f)", (double)mx);
    CHECK(!run_guard(crank, 1, 2000, &mx, &after),
          "nor on a reversed motor held by a hand");
}

int main(void)
{
    ops_init();
    test_map();
    test_open_close();
    test_shutdown();
    test_create_fails();
    test_sources();
    test_diffing();
    test_csv_scope();
    test_vwheel_script();
    test_closed_loop();
    test_runaway();
    printf("input_ffb: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
