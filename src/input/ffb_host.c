/**
 * xbox_input ffb_host -- the host side of force feedback (openspec
 * change wheel-page-ffb D7, D8, D11.2): the force thread, the attach the
 * SDL backend calls, the recording devices of RECOMP_FFB_FAKE, the phantom
 * wheel and the stop at exit.
 *
 * Every host builds it: the thread is pthreads or a Win32 thread, so the
 * phantom (a recording device that follows the title's own steering
 * stick) runs in the Windows build too, where no wheel attaches yet. That
 * is the no-wheel run: a game mod's forces recorded with nothing plugged
 * in.
 *
 * The thread runs at 100 Hz while any device is open and sleeps 100 ms at
 * a time otherwise; it is started at the first attach, never at a start
 * with no wheel, so a stock run has no extra thread.
 */
#include "ffb.h"
#include "../platform/host_thread.h"
#include "joy.h"
#include "recomp_env.h"
#include "recomp_exit_hook.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

uint64_t xbox_FfbHostNowMs(void)
{
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static void sleep_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

/* ── the thread ──────────────────────────────────────────────────────── */

static int g_run;                       /* atomic: the thread keeps going */
static int g_thread_up;                 /* atomic: started (once per start) */
static void (*g_tick_hook)(uint64_t);   /* atomic */
#ifdef _WIN32
static HANDLE g_thread;
#else
static pthread_t g_thread;
#endif

static int g_in_hook;                   /* atomic: the hook is running */

static void tick_once(void)
{
    uint64_t now = xbox_FfbHostNowMs();
    void (*hook)(uint64_t);

    __atomic_store_n(&g_in_hook, 1, __ATOMIC_SEQ_CST);
    if ((hook = __atomic_load_n(&g_tick_hook, __ATOMIC_SEQ_CST)))
        hook(now);
    __atomic_store_n(&g_in_hook, 0, __ATOMIC_RELEASE);
    xbox_FfbTick(now);
}

#ifdef _WIN32
static DWORD WINAPI force_thread(LPVOID ud)
#else
static void *force_thread(void *ud)
#endif
{
    uint64_t next = xbox_FfbHostNowMs();

    (void)ud;
    xbox_HostThreadStart();   /* not its creator's CPUs (host_thread.h) */
    while (__atomic_load_n(&g_run, __ATOMIC_ACQUIRE)) {
        uint64_t now;
        if (!xbox_FfbCount() && !__atomic_load_n(&g_tick_hook, __ATOMIC_ACQUIRE)) {
            sleep_ms(100);
            next = xbox_FfbHostNowMs();
            continue;
        }
        tick_once();
        /* A fixed 10 ms grid, not 10 ms after the work: an emulated
         * spring's stiffness depends on the rate (D6). A late tick runs at
         * once and the grid restarts from it. */
        next += XBOX_FFB_TICK_MS;
        now = xbox_FfbHostNowMs();
        if (next > now)
            sleep_ms((unsigned)(next - now));
        else
            next = now;
    }
    return 0;
}

static void thread_start(void)
{
    int ok;

    if (__atomic_exchange_n(&g_thread_up, 1, __ATOMIC_ACQ_REL))
        return;
    __atomic_store_n(&g_run, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    g_thread = CreateThread(NULL, 0, force_thread, NULL, 0, NULL);
    ok = g_thread != NULL;
#else
    ok = pthread_create(&g_thread, NULL, force_thread, NULL) == 0;
#endif
    if (!ok) {
        fprintf(stderr, "[FFB] the force thread would not start; no forces this run\n");
        __atomic_store_n(&g_run, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_thread_up, 0, __ATOMIC_RELEASE);
    }
}

int xbox_FfbHostRunning(void)
{
    return __atomic_load_n(&g_thread_up, __ATOMIC_ACQUIRE);
}

/* Clearing it waits out a hook already running, so its owner may free
 * what the hook reads once this returns. */
void xbox_FfbHostSetTickHook(void (*fn)(uint64_t now_ms))
{
    __atomic_store_n(&g_tick_hook, fn, __ATOMIC_SEQ_CST);
    if (fn) {
        xbox_FfbHostStart();
        thread_start();
        return;
    }
    for (int i = 0; i < 100 && __atomic_load_n(&g_in_hook, __ATOMIC_SEQ_CST); i++)
        sleep_ms(1);
}

/* ── the recording devices (RECOMP_FFB_FAKE) ─────────────────────────── */

static int g_fake_read, g_fake_on, g_fake_phantom;
static char g_fake_path[512];
static uint32_t g_fake_caps;
static struct { char key[XBOX_JOY_KEY_LEN]; struct xbox_ffb_rec *rec; } g_recs[XBOX_FFB_MAX_DEV];

static void fake_read(void)
{
    const char *v;

    if (g_fake_read)
        return;
    g_fake_read = 1;
    v = recomp_env(RENV_FFB_FAKE);
    if (!v || !xbox_FfbFakeSpec(v, g_fake_path, sizeof g_fake_path, &g_fake_caps,
                                &g_fake_phantom))
        return;
    /* The key alone ("ffb_fake" in the list) reads as 1: the default
     * file beside the log. */
    if (!g_fake_path[0] || !strcmp(g_fake_path, "1"))
        snprintf(g_fake_path, sizeof g_fake_path, "ffb.csv");
    g_fake_on = 1;
    fprintf(stderr, "[FFB] recording device: %s (caps 0x%02x%s)\n", g_fake_path,
            (unsigned)g_fake_caps, g_fake_phantom ? ", phantom on player 1" : "");
    fflush(stderr);
}

int xbox_FfbHostFake(char *path, size_t n, uint32_t *caps)
{
    fake_read();
    if (!g_fake_on)
        return 0;
    if (path && n)
        snprintf(path, n, "%s", g_fake_path);
    if (caps)
        *caps = g_fake_caps;
    return 1;
}

struct xbox_ffb_rec *xbox_FfbHostRecOf(const char *key)
{
    for (int i = 0; i < XBOX_FFB_MAX_DEV; i++)
        if (g_recs[i].rec && !strcmp(g_recs[i].key, key))
            return g_recs[i].rec;
    return NULL;
}

/* The recording device closes through its ops; the table forgets it in
 * xbox_FfbHostDetach (the virtual wheel then reads no torque). */
struct xbox_ffb_rec *xbox_FfbHostRecFor(const char *key)
{
    struct xbox_ffb_rec *r;

    if (!xbox_FfbHostFake(NULL, 0, NULL) || !key)
        return NULL;
    if ((r = xbox_FfbHostRecOf(key)))
        return r;
    for (int i = 0; i < XBOX_FFB_MAX_DEV; i++)
        if (!g_recs[i].rec) {
            if (!(r = xbox_FfbRecOpen(g_fake_path, g_fake_caps)))
                return NULL;
            snprintf(g_recs[i].key, sizeof g_recs[i].key, "%s", key);
            g_recs[i].rec = r;
            return r;
        }
    return NULL;
}

/* ── attach ──────────────────────────────────────────────────────────── */

static int g_started;
static int g_handle_rec[XBOX_FFB_MAX_DEV * 4];   /* handle -> g_recs index + 1 */

int xbox_FfbHostAttach(const struct xbox_ffb_ops *ops, void *dev, int player, const char *key,
                       xbox_ffb_pos_fn pos, void *pos_ud)
{
    int h;

    xbox_FfbHostStart();
    h = xbox_FfbOpen(ops, dev, player, key, pos, pos_ud);
    if (h < 0) {
        /* A recording device is the host's own: released here. Any other
         * stays the caller's. */
        if (ops == &xbox_ffb_rec_ops) {
            for (int i = 0; i < XBOX_FFB_MAX_DEV; i++)
                if (g_recs[i].rec == dev)
                    memset(&g_recs[i], 0, sizeof g_recs[i]);
            ops->close(dev);
        }
        return -1;
    }
    if (ops == &xbox_ffb_rec_ops && h < (int)(sizeof g_handle_rec / sizeof g_handle_rec[0]))
        for (int i = 0; i < XBOX_FFB_MAX_DEV; i++)
            if (g_recs[i].rec == dev)
                g_handle_rec[h] = i + 1;
    thread_start();
    return h;
}

void xbox_FfbHostDetach(int h, int restore)
{
    if (h < 0)
        return;
    /* The tick holds the device lock across its ops, so once Close
     * returns no tick reads the device or its position. */
    xbox_FfbClose(h, restore);
    if (h < (int)(sizeof g_handle_rec / sizeof g_handle_rec[0]) && g_handle_rec[h]) {
        memset(&g_recs[g_handle_rec[h] - 1], 0, sizeof g_recs[0]);
        g_handle_rec[h] = 0;
    }
}

/* ── the phantom (D11.2) ─────────────────────────────────────────────── */

/* A wheel nobody holds: its angle is the title's own left stick X (pad
 * scripts included), over a 900 degree rim with a 540 degree lock, and it
 * publishes player 1's wheel snapshot from that, so a mod's wheel_read
 * sees a wheel and its forces flow into the recording. */
#define PHANTOM_WHEEL_DEG 900.0f
#define PHANTOM_LOCK_DEG  540.0f

static float g_ph_angle;
static uint64_t g_ph_t;
static uint32_t g_ph_seq;

static int phantom_pos(void *ud, float *angle_deg, float *steer)
{
    struct xbox_joy_wheel w;
    float s = (float)xbox_InputTitleStickX(0) / 32767.0f;
    uint64_t now = xbox_FfbHostNowMs();
    float a;

    (void)ud;
    if (s < -1.0f)
        s = -1.0f;
    a = s * PHANTOM_LOCK_DEG * 0.5f;
    memset(&w, 0, sizeof w);
    w.present = 1;
    w.steer_mode = XBOX_JOY_STEER_AUTO;
    w.angle_deg = a;
    w.steer = xbox_InputPortNeutral(0) ? 0.0f : s;
    w.lock_deg = PHANTOM_LOCK_DEG;
    w.wheel_deg = PHANTOM_WHEEL_DEG;
    w.rate_dps = now > g_ph_t && g_ph_t ? (a - g_ph_angle) * 1000.0f / (float)(now - g_ph_t) : 0;
    w.seq = ++g_ph_seq;
    snprintf(w.key, sizeof w.key, "phantom");
    xbox_JoyWheelPublish(0, &w);
    g_ph_angle = a;
    g_ph_t = now;
    *angle_deg = a;
    *steer = s;
    return 1;
}

/* ── start and stop ──────────────────────────────────────────────────── */

static void stop_hook(const char *why)
{
    (void)why;
    xbox_FfbHostStop();
}

static void stop_atexit(void)
{
    xbox_FfbHostStop();
}

void xbox_FfbHostStart(void)
{
    static int exit_done;
    struct xbox_ffb_rec *r;

    if (__atomic_exchange_n(&g_started, 1, __ATOMIC_ACQ_REL))
        return;
    xbox_FfbSetClock(xbox_FfbHostNowMs);
    /* The title's motors go to a wheel on that player first (D8); the
     * input core asks the hook, which answers 0 with no wheel there. */
    xbox_InputSetFfbRumbleHook(xbox_FfbPadRumble);
    /* A crash or an exit with a force running must not leave the rim
     * pulling: stop it and hand the wheel its own centring back (D7). */
    if (!exit_done) {
        exit_done = 1;
        recomp_exit_hook_add(stop_hook);
        atexit(stop_atexit);
    }
    fake_read();
    if (g_fake_on && g_fake_phantom && (r = xbox_FfbHostRecFor("phantom"))) {
        if (xbox_FfbHostAttach(&xbox_ffb_rec_ops, r, 0, "phantom", phantom_pos, NULL) < 0)
            fprintf(stderr, "[FFB] the phantom wheel would not open\n");
        else
            fprintf(stderr, "[FFB] phantom wheel on player 1 (follows the title's left stick)\n");
        fflush(stderr);
    }
}

void xbox_FfbHostStop(void)
{
    int stopped = 1;

    if (__atomic_exchange_n(&g_run, 0, __ATOMIC_ACQ_REL)) {
#ifdef _WIN32
        /* ExitProcess's hooks run with other threads frozen or killed:
         * never wait long, and a thread that did not stop may have died
         * mid-tick holding the device lock. */
        if (g_thread)
            stopped = WaitForSingleObject(g_thread, 200) == WAIT_OBJECT_0;
#else
        pthread_join(g_thread, NULL);
#endif
    }
    __atomic_store_n(&g_thread_up, 0, __ATOMIC_RELEASE);
    /* A lock that stays held is left to the OS, which releases the device
     * at process exit, rather than an exit that hangs. If SDL has already
     * quit, the autocentre given back fails quietly: SDL checks the
     * haptic before it uses it. */
    if (stopped)
        xbox_FfbShutdown();
    else if (xbox_FfbShutdownTry() != 0)
        fprintf(stderr, "[FFB] the force thread did not stop; the wheel is left to the OS\n");
    memset(g_recs, 0, sizeof g_recs);
    memset(g_handle_rec, 0, sizeof g_handle_rec);
    xbox_FfbRecFlush();
}
