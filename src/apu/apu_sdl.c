/**
 * SDL3 Audio Output Backend (POSIX hosts)
 *
 * The xa2_* contract of apu_xaudio2.h on macOS and Linux: the APU frame
 * thread hands over one EP period (256 stereo frames) at a time, and the
 * device queue paces it (mcpx_apu_pace_step reads xa2_queued_samples).
 * An SDL audio stream bound to the default device is the queue, fed with
 * SDL_PutAudioStreamData (push, not a callback: the pacer owns the timing);
 * the device thread pulls one device buffer at a time and pads a short pull
 * with silence, which is why the pacing marks keep at least one device
 * buffer queued.
 *
 * Headless runs (RECOMP_HEADLESS=1) use SDL's "dummy" driver unless
 * SDL_AUDIO_DRIVER is already set, so nothing reaches the speakers.
 * SDL_AUDIO_DRIVER=coreaudio (or pulseaudio, pipewire) with RECOMP_HEADLESS=1
 * is the way to hear a headless run. The dummy driver's own drain is a sleep
 * loop that runs 1-7% off 48 kHz and moves with load, and the
 * pacing would make that the guest's audio clock; on it the queue is a
 * virtual device clocked by CLOCK_MONOTONIC instead (apu_vclock.h), and the
 * SDL stream stays paused and empty.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apu_xaudio2.h"
#include "apu_vclock.h"
#include "apu_drc.h"
#include "apu_guard.h"
#include "apu_stretch.h"
#include "recomp_env.h"

#if !defined(_WIN32)

#include <SDL3/SDL.h>
#include <time.h>
#include "platform/sdl_env.h"
#include "host_mobile.h"
#if XBOX_HOST_MOBILE
#include "host_lifecycle.h"
#endif

#define SDLA_SAMPLE_RATE   48000
#define SDLA_CHANNELS      2
/* Device buffer size and count: the same defaults (apu_xaudio2.h) and knobs
 * as the XAudio2 backend, with no Wine case. The count is a pacing mark
 * here, not a slot limit: the stream is unbounded. */
#define SDLA_BUF_SAMPLES_MIN     128
#define SDLA_BUF_SAMPLES_MAX     4096
#define SDLA_NUM_BUFS_MIN        2
#define SDLA_NUM_BUFS_MAX        8

static SDL_AudioStream *g_dev;
static int       g_buf_samples = XA2_BUF_SAMPLES_DEFAULT;
static int       g_num_bufs    = XA2_NUM_BUFS_DEFAULT;
static int       g_initialized;
static int       g_audio_opened;    /* this backend brought SDL audio up */
static int       g_frames_written;  /* periods handed to the queue */
static uint64_t  g_samples_queued;  /* samples handed to the queue, ever */
static unsigned  g_underruns;
static int       g_dry;
static int64_t   g_underrun_logged_ms;
/* The dummy driver: the virtual device replaces SDL's queue. Only the APU
 * frame thread submits and queries, so it needs no lock. */
static int        g_virtual;
static apu_vclock g_vclock;
/* A netplay session's output (xa2_session; openspec coop-pacing D7). The
 * guard and the counters below it are touched under the stream's lock
 * (the get callback holds it; submit takes it). The frame thread alone
 * owns the drc, the ratio and the flag it last saw (apu_drc_follow);
 * xa2_session only sets g_session. The queue marks and the drop count
 * are written by the frame thread and read anywhere (__atomic). */
static int              g_session;          /* __atomic */
static int              g_session_seen;
static struct apu_drc   g_drc;
static double           g_ratio = 1.0;      /* __atomic: xa2_get_stats */
static unsigned         g_dropped;          /* __atomic */
static int              g_q_max, g_q_peak;  /* __atomic */
static struct apu_guard g_guard;
/* The session's time stretch (openspec coop-audio): the frame thread's.
 * It plays det mode's sound at the game's speed without changing its
 * pitch; audio_stretch=0 (debug) steers the playback ratio instead, as
 * before it. */
static struct apu_stretch g_stretch;
static int              g_stretch_on = -1;
static double           g_tempo = 1.0;      /* __atomic: xa2_get_stats */
static unsigned         g_splices;          /* __atomic */
static int16_t          g_tail[APU_GUARD_TAIL * SDLA_CHANNELS];
static unsigned         g_tails;
static uint64_t         g_starved;

#if XBOX_HOST_MOBILE
/* The app going to the background (host_lifecycle.h): the device stops
 * pulling, so the queue holds at the high mark and the pacer's stall rule
 * takes over until it plays again. A phone call or Siri is SDL's own
 * interruption path, which stops and restarts the same device. The
 * virtual clock (dummy driver) has nothing to pause. */
static void audio_lifecycle(int suspend, uint64_t deadline_ns)
{
    (void)deadline_ns;
    if (!g_dev || g_virtual)
        return;
    if (suspend ? !SDL_PauseAudioStreamDevice(g_dev) : !SDL_ResumeAudioStreamDevice(g_dev))
        fprintf(stderr, "[SDL3] audio %s failed: %s\n", suspend ? "pause" : "resume",
                SDL_GetError());
}
#endif

static int env_int(recomp_env_id id, int def, int lo, int hi)
{
    int v = recomp_env_int(id, def);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int64_t now_ms(void)
{
    return now_ns() / 1000000;
}

/* Frames queued and not yet played, from SDL or the virtual device. */
static uint64_t queued_frames(void)
{
    if (!g_virtual)
        return (uint64_t)SDL_GetAudioStreamQueued(g_dev) / (SDLA_CHANNELS * sizeof(int16_t));
    return apu_vclock_queued(&g_vclock, now_ns());
}

/* The device thread asks for more than the stream holds: it is starving
 * now. In a session, the guard's tail goes in first (it fades the last
 * sound out), and the shortfall is counted. */
static void SDLCALL on_get(void *user, SDL_AudioStream *stream, int additional, int total)
{
    int frames = additional / (SDLA_CHANNELS * (int)sizeof(int16_t));

    (void)user;
    (void)total;
    if (frames <= 0 || !__atomic_load_n(&g_frames_written, __ATOMIC_RELAXED)
            || !__atomic_load_n(&g_session, __ATOMIC_ACQUIRE))
        return;
    {
        int n = apu_guard_tail(&g_guard, g_tail, APU_GUARD_TAIL);
        if (n > 0) {
            SDL_PutAudioStreamData(stream, g_tail, n * SDLA_CHANNELS * (int)sizeof(int16_t));
            g_tails++;
            frames -= n;
        }
    }
    if (frames > 0)
        g_starved += (uint64_t)frames;
}

int xa2_init(void)
{
    const SDL_AudioSpec want = { SDL_AUDIO_S16, SDLA_CHANNELS, SDLA_SAMPLE_RATE };
    SDL_AudioSpec have;
    const char *driver;
    char frames_hint[16];
    int frames = 0;

    if (g_initialized) return 1;
    /* Before SDL reads its environment: the old driver names still work. */
    xbox_sdl_env_compat();

    g_buf_samples = env_int(RENV_AUDIO_BUF_SAMPLES, XA2_BUF_SAMPLES_DEFAULT,
                            SDLA_BUF_SAMPLES_MIN, SDLA_BUF_SAMPLES_MAX);
    g_num_bufs = env_int(RENV_AUDIO_BUF_COUNT, XA2_NUM_BUFS_DEFAULT,
                         SDLA_NUM_BUFS_MIN, SDLA_NUM_BUFS_MAX);

    /* Headless: no speakers unless the caller names a driver. Must be set
     * before the audio subsystem starts; 0 keeps an existing value.
     * SDL_AUDIO_DRIVER is SDL's own variable, not one of ours. */
    if (recomp_env_on(RENV_HEADLESS))
        SDL_setenv_unsafe("SDL_AUDIO_DRIVER", "dummy", 0);

    /* Audio pulls in SDL's event subsystem, which would trap SIGINT and
     * SIGTERM into SDL_EVENT_QUIT; nothing pumps events in a headless run, so
     * Ctrl-C would be swallowed. Keep the process defaults. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
#if XBOX_HOST_IOS
    /* The default (soloambient) is muted by the silent switch and stops
     * other apps' audio anyway; a game plays like a media app. Read when
     * the device opens. */
    SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
#endif
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            fprintf(stderr, "[SDL3] audio init failed: %s\n", SDL_GetError());
            return 0;
        }
        g_audio_opened = 1;
    }

    /* The device buffer is a hint in SDL3, read when the device opens. */
    snprintf(frames_hint, sizeof frames_hint, "%d", g_buf_samples);
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, frames_hint);

    /* The stream's input is the mixer's 48 kHz s16 stereo, so the queued
     * byte count stays in that format; SDL converts for the device (often
     * F32) on its side. The bound device starts paused. */
    g_dev = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want, NULL, NULL);
    if (!g_dev) {
        fprintf(stderr, "[SDL3] SDL_OpenAudioDeviceStream failed: %s\n", SDL_GetError());
        if (g_audio_opened) { SDL_QuitSubSystem(SDL_INIT_AUDIO); g_audio_opened = 0; }
        return 0;
    }
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(g_dev), &have, &frames))
    {
        have.freq = 0;
        frames = 0;
    }
    if (frames > 0 && frames != g_buf_samples) {
        fprintf(stderr, "[SDL3] device buffer is %d samples (asked %d)\n",
                frames, g_buf_samples);
        g_buf_samples = frames;
        /* The queue marks and the pacer's stall window assume buffers no
         * larger than the env limit. A driver that grants more is still
         * fed, against marks sized for the limit, and may underrun. */
        if (g_buf_samples > SDLA_BUF_SAMPLES_MAX)
            g_buf_samples = SDLA_BUF_SAMPLES_MAX;
    }

    g_frames_written = 0;
    g_samples_queued = 0;
    g_dry = 0;
    driver = SDL_GetCurrentAudioDriver();
    g_virtual = driver && !strcmp(driver, "dummy");
    /* The dummy device stays paused: the virtual one plays instead. A
     * device that will not resume never drains, and pacing by its queue
     * depth would stall the guest with no word why, so it goes silent on
     * the virtual clock instead. */
    if (!g_virtual && !SDL_ResumeAudioStreamDevice(g_dev)) {
        fprintf(stderr, "[SDL3] audio device resume failed: %s; silent on the virtual clock\n",
                SDL_GetError());
        g_virtual = 1;
    }
    if (g_virtual)
        apu_vclock_init(&g_vclock, SDLA_SAMPLE_RATE);
    else
        SDL_SetAudioStreamGetCallback(g_dev, on_get, NULL);
    g_initialized = 1;
#if XBOX_HOST_MOBILE
    xbox_HostLifecycleHook(audio_lifecycle);
#endif

    /* The device rate tells whether SDL resamples: its resampler holds
     * look-ahead frames that SDL_GetAudioStreamQueued still counts, so the
     * queue marks read high off 48 kHz. */
    fprintf(stderr, "[SDL3] audio initialized: driver %s (%d Hz stereo 16-bit, device %d Hz, %d x %d-sample buffers, %.1f ms queued max)%s\n",
            driver ? driver : "?", SDLA_SAMPLE_RATE, have.freq, g_num_bufs, g_buf_samples,
            1000.0 * g_num_bufs * g_buf_samples / SDLA_SAMPLE_RATE,
            g_virtual ? " [silent: no device output, virtual 48 kHz clock]" : "");
    return 1;
}

void xa2_shutdown(void)
{
    if (g_dev) {
        SDL_PauseAudioStreamDevice(g_dev);
        SDL_ClearAudioStream(g_dev);
        SDL_DestroyAudioStream(g_dev);
        g_dev = NULL;
    }
    if (g_audio_opened) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        g_audio_opened = 0;
    }
    if (g_initialized)
        fprintf(stderr, "[SDL3] shut down (%d periods written, %u underruns)\n",
                g_frames_written, g_underruns);
    g_initialized = 0;
}

int xa2_is_active(void)
{
    return g_initialized;
}

/* The highest queue level since the mark was last cleared. */
static void note_peak(int *mark, int q)
{
    int c = __atomic_load_n(mark, __ATOMIC_RELAXED);
    while (q > c && !__atomic_compare_exchange_n(mark, &c, q, 1, __ATOMIC_RELAXED,
                                                 __ATOMIC_RELAXED))
        ;
}

static void set_ratio(double r)
{
    __atomic_store(&g_ratio, &r, __ATOMIC_RELAXED);
    if (!g_virtual)
        SDL_SetAudioStreamFrequencyRatio(g_dev, (float)r);
}

/* A session's period: the queue ceiling (apu_drc_ceiling), the guard (it
 * sees, and after a tail fades in, what goes out, under the lock the get
 * callback holds), then the rate. Returns 0 if SDL refused the data. */
static int submit_session(const int16_t *samples, int num_samples)
{
    unsigned tails = __atomic_load_n(&g_tails, __ATOMIC_RELAXED);
    int target = apu_drc_target(&g_drc, APU_DRC_TARGET, tails, num_samples);
    int queued = (int)queued_frames();
    int act = apu_drc_ceiling(&g_drc, queued, target, 0);
    double r;

    if (act == APU_DRC_DROP) {
        __atomic_fetch_add(&g_dropped, 1, __ATOMIC_RELAXED);
    } else {
        int16_t buf[256 * SDLA_CHANNELS];
        for (int done = 0; done < num_samples;) {
            int n = num_samples - done < 256 ? num_samples - done : 256, ok;
            memcpy(buf, samples + done * SDLA_CHANNELS,
                   (size_t)n * SDLA_CHANNELS * sizeof(int16_t));
            if (act == APU_DRC_FADE_OUT)
                apu_guard_ramp_out(buf, n, done, num_samples);
            SDL_LockAudioStream(g_dev);
            apu_guard_feed(&g_guard, buf, n);
            ok = SDL_PutAudioStreamData(g_dev, buf, n * SDLA_CHANNELS * (int)sizeof(int16_t));
            if (act == APU_DRC_FADE_OUT && done + n >= num_samples)
                apu_guard_faded(&g_guard);
            SDL_UnlockAudioStream(g_dev);
            if (!ok) {
                fprintf(stderr, "[SDL3] SDL_PutAudioStreamData failed: %s\n", SDL_GetError());
                return 0;
            }
            done += n;
        }
        g_samples_queued += (uint64_t)num_samples;
        queued += num_samples;
    }
    note_peak(&g_q_max, queued);
    note_peak(&g_q_peak, queued);
    if (g_stretch_on)
        return 1;
    r = apu_drc_step(&g_drc, (int)queued_frames(), target);
    if (r > g_ratio + 0.0005 || r < g_ratio - 0.0005)
        set_ratio(r);
    return 1;
}

/* A session's period through the time stretch: the tempo from the input's
 * rate and the level (apu_drc_tempo), then whatever the stretch gives
 * goes out as submit_session's periods, under the same ceiling and guard.
 * The playback ratio stays 1. */
static int submit_stretched(const int16_t *samples, int num_samples)
{
    int16_t buf[256 * SDLA_CHANNELS];
    unsigned tails = __atomic_load_n(&g_tails, __ATOMIC_RELAXED);
    int target = apu_drc_target(&g_drc, APU_DRC_TARGET, tails, 0), n, ok = 1;
    double tempo = apu_drc_tempo(&g_drc, (int)queued_frames() + apu_stretch_pending(&g_stretch),
                                 target + APU_DRC_STRETCH_HELD, num_samples, now_ns() / 1000);

    apu_stretch_set_tempo(&g_stretch, tempo);
    __atomic_store(&g_tempo, &tempo, __ATOMIC_RELAXED);
    for (int done = 0; done < num_samples;) {
        done += apu_stretch_put(&g_stretch, samples + done * SDLA_CHANNELS, num_samples - done);
        /* A refused piece is lost, but the rest of the period still goes
         * into the stretch, so the sound after it stays in order. */
        while ((n = apu_stretch_get(&g_stretch, buf, 256)) > 0)
            ok &= submit_session(buf, n);
    }
    __atomic_store_n(&g_splices, g_stretch.splices, __ATOMIC_RELAXED);
    return ok;
}

/* The session ended (or the stretch is reset): what the stretch still
 * holds goes out unstretched, so the sound carries on from its last
 * sequence. Not while the ceiling drops: that output is faded to zero. */
static void stretch_flush(int dropping)
{
    static int16_t buf[(APU_STRETCH_CAP + APU_STRETCH_SEQ) * SDLA_CHANNELS];
    int n = apu_stretch_flush(&g_stretch, buf, APU_STRETCH_CAP + APU_STRETCH_SEQ);
    if (n > 0 && !dropping && !g_virtual
            && SDL_PutAudioStreamData(g_dev, buf, n * SDLA_CHANNELS * (int)sizeof(int16_t)))
        g_samples_queued += (uint64_t)n;
}

/* Hand one EP period to the queue. SDL copies the samples, so the caller's
 * buffer is free on return. Nothing is ever refused by depth: the stream is
 * unbounded and pacing by queue depth holds it at the marks; a session has
 * its own ceiling, which drops with a fade. */
int xa2_submit_samples(const int16_t *samples, int num_samples)
{
    int session, ramp_in;

    if (!g_initialized || !g_dev || num_samples <= 0) return 0;
    session = __atomic_load_n(&g_session, __ATOMIC_ACQUIRE);
    if (g_stretch_on < 0) {
        const char *v = recomp_env(RENV_AUDIO_STRETCH);
        g_stretch_on = !(v && (v[0] == '0' || !strcmp(v, "off")));
        apu_stretch_reset(&g_stretch);
    }
    /* A session that ended while the ceiling was dropping. */
    ramp_in = !session && g_drc.dropping && g_session_seen;
    {
        int dropping = g_drc.dropping;
        if (apu_drc_follow(&g_drc, &g_session_seen, session,
                           __atomic_load_n(&g_tails, __ATOMIC_RELAXED))) {
            double one = 1.0;
            stretch_flush(dropping || session);
            __atomic_store(&g_tempo, &one, __ATOMIC_RELAXED);
            if (session) {
                __atomic_store_n(&g_q_max, 0, __ATOMIC_RELAXED);
                __atomic_store_n(&g_q_peak, 0, __ATOMIC_RELAXED);
            }
            fprintf(stderr, "[SDL3] session audio %s: rate 1.0000 (was %.4f), %s\n",
                    session ? "on" : "off", g_ratio,
                    g_stretch_on ? "time stretch" : "rate control");
            if (g_ratio != 1.0)
                set_ratio(1.0);
        }
    }
    if (g_virtual) {
        apu_vclock_submit(&g_vclock, (uint32_t)num_samples, now_ns());
        g_samples_queued += (uint64_t)num_samples;
    } else if (session) {
        if (!(g_stretch_on ? submit_stretched : submit_session)(samples, num_samples))
            return 0;
    } else if (ramp_in) {
        /* The output was faded to zero for the ceiling; outside a session
         * no guard fades it back in, so this first period does. */
        int16_t buf[256 * SDLA_CHANNELS];
        for (int done = 0; done < num_samples;) {
            int n = num_samples - done < 256 ? num_samples - done : 256;
            memcpy(buf, samples + done * SDLA_CHANNELS,
                   (size_t)n * SDLA_CHANNELS * sizeof(int16_t));
            apu_guard_ramp_in(buf, n, done, num_samples);
            if (!SDL_PutAudioStreamData(g_dev, buf, n * SDLA_CHANNELS * (int)sizeof(int16_t))) {
                fprintf(stderr, "[SDL3] SDL_PutAudioStreamData failed: %s\n", SDL_GetError());
                return 0;
            }
            done += n;
        }
        g_samples_queued += (uint64_t)num_samples;
    } else if (!SDL_PutAudioStreamData(g_dev, samples,
                                       num_samples * SDLA_CHANNELS * (int)sizeof(int16_t))) {
        fprintf(stderr, "[SDL3] SDL_PutAudioStreamData failed: %s\n", SDL_GetError());
        return 0;
    } else {
        g_samples_queued += (uint64_t)num_samples;
    }
    __atomic_store_n(&g_frames_written, g_frames_written + 1, __ATOMIC_RELAXED);
    return 1;
}

int xa2_get_buffer_size(void)
{
    return g_buf_samples;
}

int xa2_get_buffer_count(void)
{
    return g_num_bufs;
}

/* Samples queued and not yet pulled by the device thread. The device holds
 * up to one more buffer in flight, which this does not count, the same way
 * XAudio2's BuffersQueued does not count the one playing. On the dummy
 * driver the virtual clock drains continuously instead, so nothing is in
 * flight and this is exactly what is left to play. Also the underrun
 * detector: an empty queue after audio has started means the device's last
 * pull was short and padded with silence; counted once per dry spell and
 * reported at most once a second. A drain announced by xa2_expect_drain
 * (the frame thread pausing) is not one. */
int xa2_queued_samples(void)
{
    uint64_t frames;

    if (!g_initialized || !g_dev) return 0;
    frames = queued_frames();
    if (frames == 0 && g_frames_written > 0) {
        if (!g_dry) {
            int64_t now = now_ms();
            g_dry = 1;
            g_underruns++;
            if (now - g_underrun_logged_ms >= 1000) {
                g_underrun_logged_ms = now;
                fprintf(stderr, "[SDL3] underrun x%u\n", g_underruns);
            }
        }
    } else {
        g_dry = 0;
    }
    return (int)frames;
}

void xa2_expect_drain(void)
{
    g_dry = 1;
}

unsigned xa2_underruns(void)
{
    return g_underruns;
}

/* May come before xa2_init (a session starts before the APU does): the
 * flag holds, and the first submit finds it. Called from the netplay
 * threads, so it only sets the flag (and clears the guard under the
 * stream's lock); the frame thread resets the rate when it sees the
 * change (apu_drc_follow). */
void xa2_session(int on)
{
    int up = g_initialized && g_dev;
    if (up)
        SDL_LockAudioStream(g_dev);
    memset(&g_guard, 0, sizeof g_guard);
    __atomic_store_n(&g_session, on ? 1 : 0, __ATOMIC_RELEASE);
    if (up)
        SDL_UnlockAudioStream(g_dev);
}

int xa2_queue_peak(void)
{
    return __atomic_exchange_n(&g_q_peak, 0, __ATOMIC_RELAXED);
}

void xa2_get_stats(struct xa2_stats *out)
{
    memset(out, 0, sizeof *out);
    out->ratio = 1.0;
    out->tempo = 1.0;
    if (!g_initialized || !g_dev)
        return;
    out->underruns = g_underruns;
    out->queued = (int)queued_frames();
    out->queued_max = __atomic_load_n(&g_q_max, __ATOMIC_RELAXED);
    out->dropped = __atomic_load_n(&g_dropped, __ATOMIC_RELAXED);
    __atomic_load(&g_ratio, &out->ratio, __ATOMIC_RELAXED);
    __atomic_load(&g_tempo, &out->tempo, __ATOMIC_RELAXED);
    out->splices = __atomic_load_n(&g_splices, __ATOMIC_RELAXED);
    SDL_LockAudioStream(g_dev);
    out->tails = g_tails;
    out->starved_frames = g_starved;
    SDL_UnlockAudioStream(g_dev);
}

/* What the device thread has pulled off the queue; it pulls one device
 * buffer per callback, so this leads the speaker by up to one buffer. On
 * the dummy driver it is the virtual clock's play position, which drains
 * continuously and so has no such lead. */
uint64_t xa2_samples_played(void)
{
    uint64_t queued;

    if (!g_initialized || !g_dev) return 0;
    queued = queued_frames();
    return g_samples_queued > queued ? g_samples_queued - queued : 0;
}

#endif /* !_WIN32 */
