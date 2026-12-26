/**
 * xbox_input tilt, SDL side (POSIX): SDL3's device sensors into the tilt
 * model (tilt.h, openspec change tilt-steering D7, D8).
 *
 * Only Android and iOS: a desktop never starts SDL's sensor subsystem, so
 * tilt is never offered there and a stock run is unchanged. On a phone the
 * subsystem starts only for a game that set tilt.axis, and the sensors
 * are open only while tilt is on: their samples wake the window's loop at
 * the sensor's rate, and an open sensor costs battery.
 */
#include "tilt_sdl.h"
#include "host_mobile.h"
#include "recomp_env.h"

#include <stdio.h>

#if XBOX_HOST_MOBILE

#define STALE_NS 250000000ull   /* no sample for this long: the feed stopped */

static int s_checked;           /* the sensors were asked for */
static SDL_SensorID s_accel_id, s_gyro_id;
static SDL_Sensor *s_accel, *s_gyro;
static uint64_t s_last_ns;      /* SDL_GetTicksNS of the last sample */
static int s_stale;
static uint64_t s_trace_ns;
static int s_away;              /* atomic: the app is in the background */
/* open_all and close_all, from the window's thread and from the lifecycle
 * watch (Android's lifecycle thread). */
static SDL_SpinLock s_sens_lock;

static bool SDLCALL lifecycle(void *user, SDL_Event *ev);

static int trace_on(void)
{
    return recomp_env(RENV_TILT_TRACE) != NULL;
}

/* Asked once, on the window's thread: SDL's sensor calls belong to the
 * thread that pumps its events. */
static void check(void)
{
    SDL_SensorID *ids;
    int n = 0;

    s_checked = 1;
    /* Before the sensors open, so a background never finds them open
     * without the watch in place. */
    SDL_AddEventWatch(lifecycle, NULL);
    if (!SDL_InitSubSystem(SDL_INIT_SENSOR)) {
        fprintf(stderr, "[TILT] no sensors: %s\n", SDL_GetError());
        return;
    }
    ids = SDL_GetSensors(&n);
    for (int i = 0; ids && i < n; i++) {
        SDL_SensorType t = SDL_GetSensorTypeForID(ids[i]);
        if (t == SDL_SENSOR_ACCEL && !s_accel_id)
            s_accel_id = ids[i];
        else if (t == SDL_SENSOR_GYRO && !s_gyro_id)
            s_gyro_id = ids[i];
    }
    SDL_free(ids);
    xbox_TiltNoteSensors(s_accel_id != 0, s_gyro_id != 0);
    fprintf(stderr, "[TILT] sensors: %s%s\n", s_accel_id ? "accelerometer" : "no accelerometer",
            s_gyro_id ? " + gyroscope" : "");
}

/* 1 when it closed something. The estimate is left to the caller: the
 * lifecycle watch must not touch the window thread's filter. */
static int close_sensors(const char *why)
{
    SDL_Sensor *a, *g;
    SDL_LockSpinlock(&s_sens_lock);
    a = s_accel;
    g = s_gyro;
    __atomic_store_n(&s_accel, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_gyro, NULL, __ATOMIC_RELEASE);
    if (a)
        SDL_CloseSensor(a);
    if (g)
        SDL_CloseSensor(g);
    SDL_UnlockSpinlock(&s_sens_lock);
    if (a || g)
        fprintf(stderr, "[TILT] off: sensors closed%s\n", why);
    return a || g;
}

static void close_all(void)
{
    if (close_sensors(""))
        xbox_TiltStale();
}

static void open_all(void)
{
    SDL_Sensor *a, *g = NULL;

    if (__atomic_load_n(&s_accel, __ATOMIC_ACQUIRE) || !s_accel_id)
        return;
    SDL_LockSpinlock(&s_sens_lock);
    /* The watch may have sent the app away since the caller looked. */
    if (__atomic_load_n(&s_away, __ATOMIC_ACQUIRE)) {
        SDL_UnlockSpinlock(&s_sens_lock);
        return;
    }
    a = SDL_OpenSensor(s_accel_id);
    /* RECOMP_DEBUG=tilt_nogyro: the accelerometer alone (D2). */
    if (a && s_gyro_id && !recomp_env_on(RENV_TILT_NOGYRO))
        g = SDL_OpenSensor(s_gyro_id);
    __atomic_store_n(&s_gyro, g, __ATOMIC_RELEASE);
    __atomic_store_n(&s_accel, a, __ATOMIC_RELEASE);
    SDL_UnlockSpinlock(&s_sens_lock);
    if (!a) {
        fprintf(stderr, "[TILT] the accelerometer did not open: %s\n", SDL_GetError());
        s_accel_id = 0;   /* not asked again every pass */
        xbox_TiltNoteOpenFailed();
        return;
    }
    s_last_ns = SDL_GetTicksNS();
    s_stale = 0;
    fprintf(stderr, "[TILT] on: accelerometer%s\n", g ? " + gyroscope" : "");
}

/* The app's lifecycle, as SDL sends it: on Android from its lifecycle
 * thread, before the window's thread blocks in the event pump for the
 * whole pause (a queued event would be read only after the resume, so
 * the sensors would stay on in the background); on iOS from the main
 * thread's app delegate. The sensors close at once and the window's
 * thread opens them again at its first sync after the foreground. */
static bool SDLCALL lifecycle(void *user, SDL_Event *ev)
{
    (void)user;
    switch (ev->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND:
        __atomic_store_n(&s_away, 1, __ATOMIC_RELEASE);
        close_sensors(" (background)");
        break;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        __atomic_store_n(&s_away, 0, __ATOMIC_RELEASE);
        break;
    default:
        break;
    }
    return true;
}

void xbox_TiltSdlEvent(const SDL_Event *ev)
{
    /* The background itself is the lifecycle watch's (above); the queued
     * copy of its event comes after the resume and is ignored. */
    if (ev->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        /* Back from the background: the player holds the phone anew, so
         * the estimate starts afresh and the centre is taken again (D3).
         * Here, on the window's thread, which owns the filter. */
        xbox_TiltStale();
        xbox_TiltRecentre();
        return;
    }
    if (!__atomic_load_n(&s_accel, __ATOMIC_ACQUIRE))
        return;
    switch (ev->type) {
    case SDL_EVENT_SENSOR_UPDATE: {
        /* The sensor's own clock when it has one, so a late event does
         * not stretch dt; both sensors share it on every platform SDL
         * reads. */
        uint64_t t = ev->sensor.sensor_timestamp ? ev->sensor.sensor_timestamp
                                                 : SDL_GetTicksNS();
        if (ev->sensor.which == s_accel_id)
            xbox_TiltAccel(ev->sensor.data, t);
        else if (__atomic_load_n(&s_gyro, __ATOMIC_ACQUIRE) && ev->sensor.which == s_gyro_id)
            xbox_TiltGyro(ev->sensor.data, t);
        else
            return;
        s_last_ns = SDL_GetTicksNS();
        s_stale = 0;
        break;
    }
    case SDL_EVENT_DISPLAY_ORIENTATION:
        xbox_TiltOrientationChanged();
        break;
    default:
        break;
    }
}

void xbox_TiltSdlSync(void)
{
    const struct xbox_tilt_config *c = xbox_TiltConfig();
    uint64_t now;

    /* No opt-in: nothing asked, nothing opened. */
    if (!c || c->axis == XBOX_TILT_AXIS_NONE) {
        close_all();
        return;
    }
    if (!s_checked)
        check();
    if (!xbox_TiltOn() || __atomic_load_n(&s_away, __ATOMIC_ACQUIRE)) {
        close_all();
        return;
    }
    open_all();
    if (!__atomic_load_n(&s_accel, __ATOMIC_ACQUIRE))
        return;
    now = SDL_GetTicksNS();
    /* Paused samples (the app away, a sensor that stopped): the pad
     * passes through until they come back. */
    if (!s_stale && now - s_last_ns > STALE_NS) {
        s_stale = 1;
        xbox_TiltStale();
        fprintf(stderr, "[TILT] no samples for 250 ms: tilt holds off\n");
    }
    if (trace_on() && now - s_trace_ns >= 1000000000ull) {
        float deg = 0;
        int ok = xbox_TiltSteer(&deg);
        s_trace_ns = now;
        fprintf(stderr, "[TILT] steer %s%.1f, %s has the axis\n", ok ? "" : "(none) ",
                (double)deg, xbox_TiltOwner() == XBOX_TILT_OWNER_TILT ? "tilt" : "the pad");
    }
}

#else /* a desktop: no sensors, nothing offered */

void xbox_TiltSdlEvent(const SDL_Event *ev)
{
    (void)ev;
}

void xbox_TiltSdlSync(void)
{
}

#endif
