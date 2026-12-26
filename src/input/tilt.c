/**
 * xbox_input tilt -- the tilt steering model (tilt.h): the filter, the
 * centre, the axis maths and the arbiter. No SDL, no clock: tilt_sdl.c
 * feeds it, input_core.c calls its filter.
 */
#include "tilt.h"
#include "recomp_env.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define spin_yield() SwitchToThread()
#else
#include <sched.h>
#define spin_yield() sched_yield()
#endif

#define G_STD 9.80665f
#define DEG (180.0f / 3.14159265358979f)
#define FLAT 0.30f              /* the in-plane part of g under this: near flat */
#define FLAT_BACK 0.40f         /* ... and over this to steer again */
#define FLAT_HOLD_S 0.1f        /* the last steer held this long going flat */
#define DT_MAX 0.1f             /* a gap longer than this counts as this */
#define DT_BACK_RESET_NS 1000000000ull  /* 1 s back: a new clock base */
#define DT_NOMINAL (1.0f / 60.0f)
#define RECLAIM_MIN 2.0f        /* degrees tilt moves to take back (D6) */
/* The other landscape (D3), timed by the accelerometer's own clock so the
 * sensors' rates do not matter: */
#define SETTLE_DEG 15.0f        /* the new pose is held within this ... */
#define SETTLE_S 0.5f           /* ... for this long */
#define OLD_POSE_DEG 45.0f      /* after the display's event, the old pose */
#define OLD_POSE_S 1.0f         /* held this long gives up the wait ... */
#define REQUADRANT_S 10.0f      /* ... as does this long with no turn */

/* ── the config ──────────────────────────────────────────────────────── */

static const char *const k_axes[XBOX_TILT_AXIS_COUNT] = {
    "none", "left_x", "left_y", "right_x", "right_y",
};

const char *xbox_TiltAxisName(int axis)
{
    return axis >= 0 && axis < XBOX_TILT_AXIS_COUNT ? k_axes[axis] : "none";
}

int xbox_TiltAxisFromName(const char *name)
{
    for (int i = 0; name && i < XBOX_TILT_AXIS_COUNT; i++)
        if (!strcmp(name, k_axes[i]))
            return i;
    return -1;
}

void xbox_TiltConfigDefaults(struct xbox_tilt_config *c)
{
    memset(c, 0, sizeof *c);
    c->axis = XBOX_TILT_AXIS_NONE;
    c->range = XBOX_TILT_RANGE_DEF;
    c->dead_zone = XBOX_TILT_DEAD_DEF;
    c->smoothing = XBOX_TILT_SMOOTH_DEF;
}

static float clamp_to(double v, float lo, float hi, float def, int *clamped)
{
    *clamped = 0;
    if (!(v == v)) {   /* NaN */
        *clamped = 1;
        return def;
    }
    if (v < lo) {
        *clamped = 1;
        return lo;
    }
    if (v > hi) {
        *clamped = 1;
        return hi;
    }
    return (float)v;
}

float xbox_TiltClampRange(double v, int *clamped)
{
    return clamp_to(v, XBOX_TILT_RANGE_MIN, XBOX_TILT_RANGE_MAX, XBOX_TILT_RANGE_DEF, clamped);
}

float xbox_TiltClampDeadZone(double v, float range, int *clamped)
{
    /* Held under the range, or the rescale in xbox_TiltAxisValue would
     * divide by nothing and full lock would sit at the dead zone's edge. */
    float hi = range - 5.0f < XBOX_TILT_DEAD_MAX ? range - 5.0f : XBOX_TILT_DEAD_MAX;
    return clamp_to(v, 0.0f, hi, XBOX_TILT_DEAD_DEF < hi ? XBOX_TILT_DEAD_DEF : hi, clamped);
}

float xbox_TiltClampSmoothing(double v, int *clamped)
{
    return clamp_to(v, 0.0f, 1.0f, XBOX_TILT_SMOOTH_DEF, clamped);
}

/* ── shared state ────────────────────────────────────────────────────── */

static void spin_lock(unsigned char *l)
{
    unsigned spins = 0;
    while (__atomic_test_and_set(l, __ATOMIC_ACQUIRE))
        if (++spins >= 64) {
            spins = 0;
            spin_yield();
        }
}

static void spin_unlock(unsigned char *l)
{
    __atomic_clear(l, __ATOMIC_RELEASE);
}

static const struct xbox_tilt_config *s_cfg;      /* atomic; never freed */
static int s_recentre;                            /* atomic: asked for */
static int s_gyro_seen;                           /* atomic */
static int s_sensors;                             /* atomic: 1 accel, 2 gyro, 4 failed */
static int s_gate = 1;                            /* atomic: a game's tilt_gate */

/* The window thread's filter and centre. */
static float s_g[3];
static int s_have_g;
static uint64_t s_t_acc, s_t_gyro;
static float s_centre, s_offset;
static int s_have_centre;
static float s_requadrant;    /* seconds left for a turn to arrive */
static float s_settled;       /* seconds the other landscape was held */
static float s_old_held;      /* seconds the old pose was held, waiting */
static int s_flat;            /* near flat: steers again past FLAT_BACK */
static float s_flat_s;        /* seconds since it went flat */

/* The published steer: one copy under a spin lock. */
static float s_steer;
static int s_steer_ok;
static unsigned char s_pub_lock;

/* The arbiter (the poll thread's; a lock because IsConnected may probe
 * from another). */
static struct xbox_tilt_arb s_arb;
static int16_t s_last_out;
static DWORD s_changes;
static int s_arb_reset;                           /* atomic: turned on */
static unsigned char s_arb_lock;

static int trace_on(void)
{
    return recomp_env(RENV_TILT_TRACE) != NULL;
}

static int on(const struct xbox_tilt_config *c)
{
    return c && c->enabled && c->axis != XBOX_TILT_AXIS_NONE;
}

void xbox_TiltSetConfig(const struct xbox_tilt_config *c)
{
    const struct xbox_tilt_config *old = xbox_TiltConfig();
    struct xbox_tilt_config *n = NULL;
    int was = on(old);

    if (c && (n = malloc(sizeof *n)) != NULL)
        *n = *c;
    __atomic_store_n(&s_cfg, n, __ATOMIC_RELEASE);
    if (on(n) && !was) {
        /* Turned on: the pose the player holds now is straight ahead,
         * and tilt starts with the axis (D3, D6). */
        __atomic_store_n(&s_arb_reset, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s_recentre, 1, __ATOMIC_RELEASE);
    }
    xbox_InputSetTiltFilter(on(n) ? xbox_TiltFilter : NULL);
}

const struct xbox_tilt_config *xbox_TiltConfig(void)
{
    return __atomic_load_n(&s_cfg, __ATOMIC_ACQUIRE);
}

int xbox_TiltOn(void)
{
    return on(xbox_TiltConfig());
}

void xbox_TiltNoteSensors(int accel, int gyro)
{
    __atomic_store_n(&s_sensors, (accel ? 1 : 0) | (gyro ? 2 : 0), __ATOMIC_RELEASE);
}

int xbox_TiltOffered(void)
{
    const struct xbox_tilt_config *c = xbox_TiltConfig();
    return c && c->axis != XBOX_TILT_AXIS_NONE
        && (__atomic_load_n(&s_sensors, __ATOMIC_ACQUIRE) & 1);
}

int xbox_TiltHasGyro(void)
{
    return (__atomic_load_n(&s_sensors, __ATOMIC_ACQUIRE) & 2) != 0;
}

void xbox_TiltNoteOpenFailed(void)
{
    __atomic_or_fetch(&s_sensors, 4, __ATOMIC_ACQ_REL);
}

int xbox_TiltSensorsFailed(void)
{
    return (__atomic_load_n(&s_sensors, __ATOMIC_ACQUIRE) & 4) != 0;
}

/* ── the maths ───────────────────────────────────────────────────────── */

float xbox_TiltWrap(float d)
{
    d = fmodf(d, 360.0f);
    if (d > 180.0f)
        d -= 360.0f;
    else if (d <= -180.0f)
        d += 360.0f;
    return d;
}

float xbox_TiltTheta(const float g[3], int *valid)
{
    float m2 = g[0] * g[0] + g[1] * g[1];
    float n2 = m2 + g[2] * g[2];
    /* Near flat the in-plane direction is noise; a vector far shorter
     * than gravity is a fall or a throw, not a pose. */
    *valid = n2 > (0.5f * G_STD) * (0.5f * G_STD) && m2 >= FLAT * FLAT * n2;
    return atan2f(g[0], g[1]) * DEG;
}

int16_t xbox_TiltAxisValue(float steer, const struct xbox_tilt_config *c)
{
    float d = c->dead_zone, r = c->range, a = fabsf(steer), v;
    if (a <= d || r <= d)
        return 0;
    v = (a - d) / (r - d);
    if (v > 1.0f)
        v = 1.0f;
    if ((steer < 0) != (c->invert != 0))
        v = -v;
    return (int16_t)lrintf(v * 32767.0f);
}

float xbox_TiltCentreAt(float theta, float *offset)
{
    /* The pose the player holds is straight ahead, as it is: what the
     * menu's Re-centre and the CENTRE button promise. The offset from the
     * nearer landscape is only reported. */
    *offset = xbox_TiltWrap(theta - (theta >= 0.0f ? 90.0f : -90.0f));
    return xbox_TiltWrap(theta);
}

/* ── the filter ──────────────────────────────────────────────────────── */

/* A sample's step from the last one on its sensor's clock: nominal for
 * the first or with no time, 0 for a repeat or one a little out of order
 * (which leaves the clock where it was), at most DT_MAX. A clock that
 * went back further than DT_BACK_RESET_NS was reset (a sensor reopened
 * on a new base): it is taken up from there, or every sample would give
 * 0 and the estimate stand still until the old time came round again. */
static float step_dt(uint64_t *prev, uint64_t t)
{
    float dt;
    if (!t)
        return DT_NOMINAL;
    if (!*prev) {
        *prev = t;
        return DT_NOMINAL;
    }
    if (t <= *prev) {
        if (*prev - t > DT_BACK_RESET_NS) {
            *prev = t;
            return DT_NOMINAL;
        }
        return 0.0f;
    }
    dt = (float)((double)(t - *prev) * 1e-9);
    *prev = t;
    return dt > DT_MAX ? DT_MAX : dt;
}

static int finite3(const float v[3])
{
    return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}

/* Near flat, with a band: the angle goes under FLAT and comes back only
 * over FLAT_BACK, so a grip near the edge does not flicker between
 * steering and the pad (D1). 1 while flat. */
static int flat_now(void)
{
    float m2 = s_g[0] * s_g[0] + s_g[1] * s_g[1];
    float n2 = m2 + s_g[2] * s_g[2];
    float lim = s_flat ? FLAT_BACK : FLAT;
    s_flat = n2 <= (0.5f * G_STD) * (0.5f * G_STD) || m2 < lim * lim * n2;
    return s_flat;
}

/* The accelerometer's time constant (D2): with a gyroscope it only takes
 * out drift and shake, without one it is the whole smoothing. */
static float tau(const struct xbox_tilt_config *c)
{
    float s = c ? c->smoothing : XBOX_TILT_SMOOTH_DEF;
    return __atomic_load_n(&s_gyro_seen, __ATOMIC_RELAXED) ? 0.05f + 0.75f * s
                                                           : 0.02f + 0.25f * s;
}

static void publish(float steer, int ok)
{
    spin_lock(&s_pub_lock);
    s_steer = steer;
    s_steer_ok = ok;
    spin_unlock(&s_pub_lock);
}

/* The estimate into the centre and the published steer; dt is the
 * accelerometer's step (0 for a gyroscope sample), the clock of every
 * hold below. */
static void update(float dt)
{
    int valid;   /* flat_now's band decides, not Theta's single line */
    float theta = xbox_TiltTheta(s_g, &valid);

    (void)valid;
    if (flat_now()) {
        /* A moment flat (a jolt) keeps the last steer; longer, none. */
        s_flat_s += dt;
        if (s_flat_s >= FLAT_HOLD_S)
            publish(0.0f, 0);
        return;
    }
    s_flat_s = 0.0f;
    if (__atomic_exchange_n(&s_recentre, 0, __ATOMIC_ACQ_REL)) {
        s_centre = xbox_TiltCentreAt(theta, &s_offset);
        s_have_centre = 1;
        s_requadrant = s_settled = s_old_held = 0.0f;
        fprintf(stderr, "[TILT] centre %.1f (%+.1f from landscape)\n", (double)s_centre,
                (double)s_offset);
    } else if (s_have_centre) {
        /* The phone turned round to the other landscape (D3): the centre
         * follows once the estimate has held near the opposite pose a
         * moment. Only the opposite: a game played in landscape never
         * takes a portrait centre, which would read as full lock, and a
         * turn through portrait does not stop there. After the display's
         * orientation event nothing steers until the turn arrives (the
         * event may come before the filter catches up); the wait is given
         * up once the old pose was held a second (the system rotated with
         * the phone still), or after REQUADRANT_S. No one steers 180
         * degrees, so with no event the opposite pose is followed too. */
        float target = xbox_TiltWrap(s_centre + 180.0f);
        if (fabsf(xbox_TiltWrap(theta - target)) < SETTLE_DEG)
            s_settled += dt;
        else
            s_settled = 0.0f;
        if (s_settled >= SETTLE_S) {
            s_centre = target;
            s_requadrant = s_settled = s_old_held = 0.0f;
            fprintf(stderr, "[TILT] orientation: centre %.1f\n", (double)s_centre);
        } else if (s_requadrant > 0.0f) {
            if (fabsf(xbox_TiltWrap(theta - s_centre)) < OLD_POSE_DEG)
                s_old_held += dt;
            else
                s_old_held = 0.0f;
            s_requadrant -= dt;
            if (s_old_held >= OLD_POSE_S || s_requadrant <= 0.0f) {
                s_requadrant = s_old_held = 0.0f;
            } else {
                publish(0.0f, 0);
                return;
            }
        }
    }
    if (!s_have_centre) {
        publish(0.0f, 0);
        return;
    }
    /* Clockwise, as the player sees it, lowers theta and steers right. */
    publish(xbox_TiltWrap(s_centre - theta), 1);
}

void xbox_TiltAccel(const float a[3], uint64_t t_ns)
{
    const struct xbox_tilt_config *c = xbox_TiltConfig();
    float dt;

    /* A NaN or an infinity would stay in the estimate for good. */
    if (!finite3(a))
        return;
    dt = step_dt(&s_t_acc, t_ns);

    if (!s_have_g) {
        memcpy(s_g, a, sizeof s_g);
        s_have_g = 1;
    } else {
        float t = tau(c), k = dt / (t + dt);
        for (int i = 0; i < 3; i++)
            s_g[i] += k * (a[i] - s_g[i]);
    }
    update(dt);
}

void xbox_TiltGyro(const float w[3], uint64_t t_ns)
{
    float dt, g0, g1, g2;

    if (!finite3(w))
        return;
    dt = step_dt(&s_t_gyro, t_ns);
    __atomic_store_n(&s_gyro_seen, 1, __ATOMIC_RELAXED);
    if (!s_have_g)
        return;
    /* A vector fixed in the world, seen from a device turning at w, moves
     * by -w x g = g x w. Yaw about the vertical leaves g where it is, so
     * it never steers (D2). */
    g0 = s_g[0];
    g1 = s_g[1];
    g2 = s_g[2];
    s_g[0] += dt * (g1 * w[2] - g2 * w[1]);
    s_g[1] += dt * (g2 * w[0] - g0 * w[2]);
    s_g[2] += dt * (g0 * w[1] - g1 * w[0]);
    if (!finite3(s_g)) {
        /* A rate too large to integrate: start again at the next
         * accelerometer sample. */
        xbox_TiltStale();
        return;
    }
    update(0.0f);
}

void xbox_TiltOrientationChanged(void)
{
    s_requadrant = REQUADRANT_S;
    s_settled = s_old_held = 0.0f;
}

void xbox_TiltStale(void)
{
    /* The next accelerometer sample starts the estimate afresh. */
    s_have_g = 0;
    s_t_acc = s_t_gyro = 0;
    s_flat = 0;
    s_flat_s = 0.0f;
    publish(0.0f, 0);
}

void xbox_TiltGate(int open)
{
    __atomic_store_n(&s_gate, open ? 1 : 0, __ATOMIC_RELEASE);
}

void xbox_TiltRecentre(void)
{
    if (xbox_TiltOn())
        __atomic_store_n(&s_recentre, 1, __ATOMIC_RELEASE);
}

int xbox_TiltSteer(float *deg)
{
    int ok;
    spin_lock(&s_pub_lock);
    ok = s_steer_ok;
    if (deg)
        *deg = s_steer;
    spin_unlock(&s_pub_lock);
    return ok;
}

int xbox_TiltGyroSeen(void)
{
    return __atomic_load_n(&s_gyro_seen, __ATOMIC_RELAXED);
}

/* ── the arbiter ─────────────────────────────────────────────────────── */

int16_t xbox_tilt_arbitrate(struct xbox_tilt_arb *a, int16_t pad, int held, int have,
                            float steer, const struct xbox_tilt_config *c, uint64_t now_ms)
{
    int active = held || pad > XBOX_TILT_PAD_ACTIVE || pad < -XBOX_TILT_PAD_ACTIVE;

    if (active) {
        /* The pad or the touch stick moved, or a finger holds the stick:
         * it has the axis at once. The steer is taken again every probe,
         * so a phone that drifted while the stick steered does not count
         * as a turn once the stick is let go. */
        a->owner = XBOX_TILT_OWNER_PAD;
        a->kept = steer;
        a->kept_valid = have;
        a->resting = 0;
    } else if (a->owner == XBOX_TILT_OWNER_PAD) {
        /* Back only once the pad has rested a moment (a stick swung
         * through its centre is not let go) and the phone turns: one
         * lying beside a pad never moves, so it never takes the axis
         * (D6). */
        float need = c->dead_zone > RECLAIM_MIN ? c->dead_zone : RECLAIM_MIN;
        if (!a->resting) {
            a->resting = 1;
            a->rest_ms = now_ms;
        }
        if (!have)
            ;
        else if (!a->kept_valid) {
            a->kept = steer;
            a->kept_valid = 1;
        } else if (now_ms - a->rest_ms >= XBOX_TILT_REST_MS
                   && fabsf(xbox_TiltWrap(steer - a->kept)) > need) {
            a->owner = XBOX_TILT_OWNER_TILT;
        }
    }
    if (a->owner == XBOX_TILT_OWNER_TILT && have)
        return xbox_TiltAxisValue(steer, c);
    return pad;
}

int xbox_TiltOwner(void)
{
    int o;
    spin_lock(&s_arb_lock);
    o = s_arb.owner;
    spin_unlock(&s_arb_lock);
    return o;
}

static int16_t *axis_field(XBOX_GAMEPAD *g, int axis)
{
    switch (axis) {
    case XBOX_TILT_AXIS_LEFT_X:  return &g->sThumbLX;
    case XBOX_TILT_AXIS_LEFT_Y:  return &g->sThumbLY;
    case XBOX_TILT_AXIS_RIGHT_X: return &g->sThumbRX;
    case XBOX_TILT_AXIS_RIGHT_Y: return &g->sThumbRY;
    default:                     return NULL;
    }
}

/* Whether src has a finger on the touch stick that carries axis. */
static int held_on(unsigned src, int axis)
{
    if (axis == XBOX_TILT_AXIS_LEFT_X || axis == XBOX_TILT_AXIS_LEFT_Y)
        return (src & XBOX_TILT_SRC_TOUCH_LEFT) != 0;
    return (src & XBOX_TILT_SRC_TOUCH_RIGHT) != 0;
}

DWORD xbox_TiltFilter(DWORD port, XBOX_GAMEPAD *g, unsigned src, uint64_t now_ms)
{
    const struct xbox_tilt_config *c = xbox_TiltConfig();
    int16_t *f;
    float steer = 0.0f;
    int have, owner;
    DWORD n;

    if (port != 0 || !g || !on(c) || !(f = axis_field(g, c->axis))) {
        spin_lock(&s_arb_lock);
        n = s_changes;
        spin_unlock(&s_arb_lock);
        return n;
    }
    /* A shut gate: tilt has no value, so the pad passes and the owner
     * stays as it was. */
    have = __atomic_load_n(&s_gate, __ATOMIC_ACQUIRE) && xbox_TiltSteer(&steer);
    spin_lock(&s_arb_lock);
    if (__atomic_exchange_n(&s_arb_reset, 0, __ATOMIC_ACQ_REL))
        memset(&s_arb, 0, sizeof s_arb);   /* OWNER_TILT */
    owner = s_arb.owner;
    if (!(src & XBOX_TILT_SRC_TOUCH)) {
        /* A real pad: it has the axis whatever it reads. Once it goes,
         * the touch controls are back and tilt takes over at the phone's
         * next turn, as after the touch stick. */
        s_arb.owner = XBOX_TILT_OWNER_PAD;
        s_arb.kept = steer;
        s_arb.kept_valid = have;
        s_arb.resting = 0;
    } else {
        *f = xbox_tilt_arbitrate(&s_arb, *f, held_on(src, c->axis), have, steer, c, now_ms);
    }
    if (*f != s_last_out) {
        s_last_out = *f;
        s_changes++;
    }
    n = s_changes;
    if (owner == s_arb.owner)
        owner = -1;
    else
        owner = s_arb.owner;
    spin_unlock(&s_arb_lock);
    if (owner >= 0 && trace_on())
        fprintf(stderr, "[TILT] %s has the axis\n",
                owner == XBOX_TILT_OWNER_TILT ? "tilt" : "the pad");
    return n;
}

void xbox_TiltReset(void)
{
    __atomic_store_n(&s_cfg, NULL, __ATOMIC_RELEASE);
    xbox_InputSetTiltFilter(NULL);
    __atomic_store_n(&s_recentre, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_gyro_seen, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_sensors, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_gate, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_arb_reset, 0, __ATOMIC_RELEASE);
    memset(s_g, 0, sizeof s_g);
    s_have_g = 0;
    s_t_acc = s_t_gyro = 0;
    s_centre = s_offset = 0.0f;
    s_have_centre = 0;
    s_requadrant = s_settled = s_old_held = 0.0f;
    s_flat = 0;
    s_flat_s = 0.0f;
    publish(0.0f, 0);
    spin_lock(&s_arb_lock);
    memset(&s_arb, 0, sizeof s_arb);
    s_last_out = 0;
    s_changes = 0;
    spin_unlock(&s_arb_lock);
}
