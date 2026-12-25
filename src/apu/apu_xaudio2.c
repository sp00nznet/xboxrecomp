/**
 * XAudio2 Audio Output Backend
 *
 * Provides low-latency audio output via XAudio2 (Win7+).
 * Called from the APU monitor frame to submit mixed samples.
 * Falls back gracefully if XAudio2 is unavailable.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apu_xaudio2.h"
#include "apu_drc.h"
#include "apu_guard.h"
#include "apu_stretch.h"
#include "recomp_env.h"
#include "host_time.h"

/* The XAudio2 backend is Windows-only. On POSIX hosts apu_sdl.c provides
 * the same xa2_* functions over SDL3. */
#if defined(_WIN32)

#define COBJMACROS
#include <windows.h>
#include <xaudio2.h>

#pragma comment(lib, "xaudio2.lib")
#pragma comment(lib, "ole32.lib")

#define XA2_SAMPLE_RATE   48000
#define XA2_CHANNELS      2
/* Device buffer size and count: defaults in apu_xaudio2.h, deeper under
 * Wine; RECOMP_AUDIO_BUF_SAMPLES and RECOMP_AUDIO_BUF_COUNT override them at
 * xa2_init, clamped to the static storage below. */
#define XA2_BUF_SAMPLES_MIN     128
#define XA2_BUF_SAMPLES_MAX     4096
#define XA2_NUM_BUFS_MIN        2
#define XA2_NUM_BUFS_STOCK_MAX  8       /* RECOMP_AUDIO_BUF_COUNT's clamp */
/* A session's voice: 341 ms, room for the rate target (up to 128 ms) and
 * the queue ceiling's 150 ms over it (apu_drc_ceiling). At 16 the ceiling
 * sat at the ring's end once the target had grown, and a Steam Deck whose
 * frames bunch dropped ~2000 periods a session. */
#define XA2_NUM_BUFS_MAX        32

/* g_xa2_num_bufs is how many buffers the voice may hold, g_xa2_ring the
 * slots in use. A session raises both to XA2_NUM_BUFS_MAX; after it the
 * limit goes back to the stock count once the voice holds no more than
 * that (g_xa2_shrink), and the ring stays: a slot may still be in flight.
 * Both are the frame thread's once xa2_init has run. */
static int g_xa2_buf_samples = XA2_BUF_SAMPLES_DEFAULT;
static int g_xa2_num_bufs    = XA2_NUM_BUFS_DEFAULT;
static int g_xa2_stock_bufs  = XA2_NUM_BUFS_DEFAULT;
static int g_xa2_ring_slots  = XA2_NUM_BUFS_DEFAULT + 1;
static int g_xa2_shrink;
static int g_xa2_ramp_in;       /* a session ended mid-drop: fade the next period in */
#define XA2_BUF_SAMPLES g_xa2_buf_samples
#define XA2_NUM_BUFS    g_xa2_num_bufs

static int xa2_env_int(recomp_env_id id, int def, int lo, int hi)
{
    const char *e = recomp_env(id);
    int v;
    if (!e || !*e) return def;
    v = atoi(e);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

static IXAudio2               *g_xa2 = NULL;
static IXAudio2MasteringVoice *g_xa2_master = NULL;
static IXAudio2SourceVoice    *g_xa2_source = NULL;
/* One slot more than can be queued: with every buffer on the voice, the
 * next one is staged in a slot the voice does not hold. With only
 * XA2_NUM_BUFS slots the staging buffer was the oldest queued one, and
 * filling it overwrote audio the device had not played yet. */
#define XA2_RING g_xa2_ring_slots
static int16_t                 g_xa2_bufs[XA2_NUM_BUFS_MAX + 1][XA2_BUF_SAMPLES_MAX][2];
static int                     g_xa2_next_buf = 0;
static int                     g_xa2_fill = 0;  /* samples staged in bufs[next_buf] */
static unsigned  g_xa2_underruns;
static int       g_xa2_dry;
static ULONGLONG g_xa2_underrun_logged;
static int                     g_xa2_initialized = 0;
static int                     g_xa2_frames_written = 0;

/* A netplay session's output (xa2_session; openspec coop-pacing D7): rate
 * control on the source voice, and the starvation tail, which the voice's
 * pass-start callback (the XAudio2 thread) submits when the voice is about
 * to run dry. g_xa2_cs guards the guard and the counters it touches. The
 * frame thread alone owns the drc, the ratio, the voice's size and the
 * flag it last saw (apu_drc_follow); xa2_session only sets the flag. The
 * queue marks and the drop count are the frame thread's, read anywhere. */
static int              g_xa2_session;      /* __atomic */
static int              g_xa2_session_seen;
static CRITICAL_SECTION g_xa2_cs;
static int              g_xa2_cs_up;
static struct apu_drc   g_xa2_drc;
static double           g_xa2_ratio = 1.0;  /* __atomic: xa2_get_stats */
static unsigned         g_xa2_dropped;      /* __atomic */
static int              g_xa2_q_max, g_xa2_q_peak; /* __atomic */
static struct apu_guard g_xa2_guard;
/* The session's time stretch (openspec coop-audio), the frame thread's;
 * audio_stretch=0 (debug) steers the voice's ratio instead. */
static struct apu_stretch g_xa2_stretch;
static int              g_xa2_stretch_on = -1;
static double           g_xa2_tempo = 1.0;  /* __atomic: xa2_get_stats */
static unsigned         g_xa2_splices;      /* __atomic */
static int16_t          g_xa2_tail[APU_GUARD_TAIL][2];
static unsigned         g_xa2_tails, g_xa2_refused;
/* Buffers on the voice, the playing one included: each submit adds one,
 * OnBufferEnd takes one off. The pass-start callback's BytesRequired is
 * not enough to call a starvation: Wine's XAudio2 (FAudio) reports bytes
 * at passes where the voice still holds 20 buffers (the Steam Deck's
 * sessions), and a tail queued there lands after them, a fade
 * out and back in heard in the middle of the sound. */
static int              g_xa2_inflight;     /* __atomic */
/* audio_out_raw (debug): what goes to the voice, in order; the frame
 * thread's buffers and the callback's tails, under g_xa2_cs. */
static FILE            *g_xa2_out_raw;

static void out_raw(const void *p, int frames)
{
    if (g_xa2_out_raw) {
        fwrite(p, (size_t)frames * XA2_CHANNELS * sizeof(int16_t), 1, g_xa2_out_raw);
        fflush(g_xa2_out_raw);
    }
}
static uint64_t         g_xa2_starved;

static void STDMETHODCALLTYPE cb_pass_start(IXAudio2VoiceCallback *This, UINT32 bytes)
{
    int frames = (int)(bytes / (XA2_CHANNELS * sizeof(int16_t)));
    (void)This;
    /* The frame thread counts a buffer just before it submits it, so a
     * pass in that window with the voice really dry skips one tail: one
     * pass of silence, then the buffer lands. */
    if (frames <= 0 || !__atomic_load_n(&g_xa2_frames_written, __ATOMIC_RELAXED) || !g_xa2_source
            || !__atomic_load_n(&g_xa2_session, __ATOMIC_ACQUIRE)
            || !apu_guard_starving(__atomic_load_n(&g_xa2_inflight, __ATOMIC_ACQUIRE),
                                   XA2_BUF_SAMPLES, frames))
        return;
    EnterCriticalSection(&g_xa2_cs);
    {
        int n = apu_guard_tail(&g_xa2_guard, &g_xa2_tail[0][0], APU_GUARD_TAIL);
        if (n > 0) {
            XAUDIO2_BUFFER xbuf;
            memset(&xbuf, 0, sizeof xbuf);
            xbuf.AudioBytes = (UINT32)(n * XA2_CHANNELS * sizeof(int16_t));
            xbuf.pAudioData = (const BYTE *)g_xa2_tail;
            __atomic_fetch_add(&g_xa2_inflight, 1, __ATOMIC_ACQ_REL);
            if (SUCCEEDED(IXAudio2SourceVoice_SubmitSourceBuffer(g_xa2_source, &xbuf, NULL))) {
                out_raw(g_xa2_tail, n);
                g_xa2_tails++;
                frames -= n;
            } else {
                __atomic_fetch_sub(&g_xa2_inflight, 1, __ATOMIC_ACQ_REL);
            }
        }
        if (frames > 0)
            g_xa2_starved += (uint64_t)frames;
    }
    LeaveCriticalSection(&g_xa2_cs);
}
static void STDMETHODCALLTYPE cb_void(IXAudio2VoiceCallback *This) { (void)This; }
static void STDMETHODCALLTYPE cb_ptr(IXAudio2VoiceCallback *This, void *ctx)
{
    (void)This;
    (void)ctx;
}
static void STDMETHODCALLTYPE cb_err(IXAudio2VoiceCallback *This, void *ctx, HRESULT hr)
{
    (void)This;
    (void)ctx;
    (void)hr;
}
static void STDMETHODCALLTYPE cb_buffer_end(IXAudio2VoiceCallback *This, void *ctx)
{
    (void)This;
    (void)ctx;
    __atomic_fetch_sub(&g_xa2_inflight, 1, __ATOMIC_ACQ_REL);
}
static IXAudio2VoiceCallbackVtbl g_xa2_cb_vtbl = {
    cb_pass_start, cb_void, cb_void, cb_ptr, cb_buffer_end, cb_ptr, cb_err
};
static IXAudio2VoiceCallback g_xa2_cb = { &g_xa2_cb_vtbl };

int xa2_init(void)
{
    HRESULT hr;
    int com_initialized;
    int under_wine, wine_default;
    WAVEFORMATEX wfx = { 0 };

    if (g_xa2_initialized) return 1;

    g_xa2_buf_samples = xa2_env_int(RENV_AUDIO_BUF_SAMPLES,
                                    XA2_BUF_SAMPLES_DEFAULT,
                                    XA2_BUF_SAMPLES_MIN, XA2_BUF_SAMPLES_MAX);
    under_wine = xbox_HostUnderWine();
    g_xa2_stock_bufs = xa2_env_int(RENV_AUDIO_BUF_COUNT,
                                   xa2_default_buf_count(under_wine),
                                   XA2_NUM_BUFS_MIN, XA2_NUM_BUFS_STOCK_MAX);
    g_xa2_num_bufs = g_xa2_stock_bufs;
    g_xa2_shrink = 0;
    if (__atomic_load_n(&g_xa2_session, __ATOMIC_ACQUIRE))
        g_xa2_num_bufs = XA2_NUM_BUFS_MAX;      /* xa2_session came first */
    g_xa2_ring_slots = g_xa2_num_bufs + 1;
    wine_default = under_wine && !(recomp_env(RENV_AUDIO_BUF_COUNT) &&
                                   *recomp_env(RENV_AUDIO_BUF_COUNT));

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        fprintf(stderr, "[XA2] CoInitializeEx failed: 0x%08lX\n", hr);
        return 0;
    }
    com_initialized = SUCCEEDED(hr);

    hr = XAudio2Create(&g_xa2, 0, XAUDIO2_DEFAULT_PROCESSOR);
    if (FAILED(hr) || !g_xa2) {
        fprintf(stderr, "[XA2] XAudio2Create failed: 0x%08lX\n", hr);
        goto fail;
    }

    hr = IXAudio2_CreateMasteringVoice(g_xa2, &g_xa2_master,
        XA2_CHANNELS, XA2_SAMPLE_RATE, 0, NULL, NULL, 0);
    if (FAILED(hr)) {
        fprintf(stderr, "[XA2] CreateMasteringVoice failed: 0x%08lX\n", hr);
        goto fail;
    }

    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = XA2_CHANNELS;
    wfx.nSamplesPerSec  = XA2_SAMPLE_RATE;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = XA2_CHANNELS * 2;
    wfx.nAvgBytesPerSec = XA2_SAMPLE_RATE * wfx.nBlockAlign;

    if (!g_xa2_cs_up) {
        InitializeCriticalSection(&g_xa2_cs);
        g_xa2_cs_up = 1;
    }
    __atomic_store_n(&g_xa2_inflight, 0, __ATOMIC_RELEASE);
    if (!g_xa2_out_raw && recomp_env(RENV_AUDIO_OUT_RAW) && *recomp_env(RENV_AUDIO_OUT_RAW))
        g_xa2_out_raw = fopen(recomp_env(RENV_AUDIO_OUT_RAW), "wb");
    /* The callback does nothing outside a session (xa2_session). */
    hr = IXAudio2_CreateSourceVoice(g_xa2, &g_xa2_source,
        &wfx, 0, XAUDIO2_DEFAULT_FREQ_RATIO, &g_xa2_cb, NULL, NULL);
    if (FAILED(hr)) {
        fprintf(stderr, "[XA2] CreateSourceVoice failed: 0x%08lX\n", hr);
        goto fail;
    }

    hr = IXAudio2SourceVoice_Start(g_xa2_source, 0, XAUDIO2_COMMIT_NOW);
    if (FAILED(hr)) {
        fprintf(stderr, "[XA2] Start failed: 0x%08lX\n", hr);
        goto fail;
    }

    g_xa2_next_buf = 0;
    g_xa2_fill = 0;
    g_xa2_dry = 0;
    g_xa2_initialized = 1;
    g_xa2_frames_written = 0;

    fprintf(stderr, "[XA2] XAudio2 initialized (%d Hz stereo 16-bit, %d x %d-sample buffers, %.1f ms queued max)%s\n",
            XA2_SAMPLE_RATE, XA2_NUM_BUFS, XA2_BUF_SAMPLES,
            1000.0 * XA2_NUM_BUFS * XA2_BUF_SAMPLES / XA2_SAMPLE_RATE,
            wine_default ? " (wine default)" : "");
    return 1;

fail:
    xa2_shutdown();
    /* Failed initialization still runs on the COM-initializing thread. */
    if (com_initialized) CoUninitialize();
    return 0;
}

void xa2_shutdown(void)
{
    if (g_xa2_source) {
        IXAudio2SourceVoice_Stop(g_xa2_source, 0, XAUDIO2_COMMIT_NOW);
        IXAudio2SourceVoice_FlushSourceBuffers(g_xa2_source);
        g_xa2_source->lpVtbl->DestroyVoice(g_xa2_source);
        g_xa2_source = NULL;
    }
    if (g_xa2_master) {
        g_xa2_master->lpVtbl->DestroyVoice(g_xa2_master);
        g_xa2_master = NULL;
    }
    if (g_xa2) {
        IXAudio2_Release(g_xa2);
        g_xa2 = NULL;
    }

    if (g_xa2_initialized)
        fprintf(stderr, "[XA2] Shut down (%d frames written)\n", g_xa2_frames_written);
    g_xa2_initialized = 0;
}

int xa2_is_active(void)
{
    return g_xa2_initialized;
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
    __atomic_store(&g_xa2_ratio, &r, __ATOMIC_RELAXED);
    IXAudio2SourceVoice_SetFrequencyRatio(g_xa2_source, (float)r, XAUDIO2_COMMIT_NOW);
}

/* The frame thread sees a session start or end (apu_drc_follow): the
 * drc starts over and the ratio goes back to 1; a session's voice takes
 * up to XA2_NUM_BUFS_MAX buffers, and after it the stock count again. */
static int submit_frames(const int16_t *samples, int num_samples, int session);

static void follow_session(int session)
{
    int dropping = g_xa2_drc.dropping;
    double one = 1.0;
    if (!apu_drc_follow(&g_xa2_drc, &g_xa2_session_seen, session,
                        __atomic_load_n(&g_xa2_tails, __ATOMIC_RELAXED)))
        return;
    {
        /* What the stretch still holds goes out unstretched, so the sound
         * carries on from its last sequence; not while the ceiling drops
         * (that output is faded to zero, and ramp_in fades back in). The
         * stock path refuses a buffer once the voice is full, and a
         * session's queue can sit at its ceiling: the flush takes only
         * the room left, a buffer kept free, and a cut end fades out. */
        static int16_t buf[APU_STRETCH_CAP + APU_STRETCH_SEQ][2];
        int n = apu_stretch_flush(&g_xa2_stretch, buf[0], APU_STRETCH_CAP + APU_STRETCH_SEQ);
        if (n > 0 && !dropping && !session) {
            XAUDIO2_VOICE_STATE state;
            int room;
            IXAudio2SourceVoice_GetState(g_xa2_source, &state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
            room = (XA2_NUM_BUFS - 1 - (int)state.BuffersQueued) * XA2_BUF_SAMPLES - g_xa2_fill;
            if (room < 0)
                room = 0;
            if (n > room) {
                int fade = room < APU_GUARD_FADEIN ? room : APU_GUARD_FADEIN;
                n = room;
                apu_guard_ramp_out(buf[n - fade], fade, 0, fade);
            }
            if (n > 0)
                submit_frames(buf[0], n, 0);
        }
        __atomic_store(&g_xa2_tempo, &one, __ATOMIC_RELAXED);
    }
    if (session) {
        __atomic_store_n(&g_xa2_q_max, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_xa2_q_peak, 0, __ATOMIC_RELAXED);
        g_xa2_num_bufs = XA2_NUM_BUFS_MAX;
        if (g_xa2_ring_slots < XA2_NUM_BUFS_MAX + 1)
            g_xa2_ring_slots = XA2_NUM_BUFS_MAX + 1;
        g_xa2_shrink = 0;
    } else {
        /* The output was faded to zero for the ceiling; outside a session
         * no guard fades it back in. */
        g_xa2_ramp_in = dropping;
        if (g_xa2_num_bufs > g_xa2_stock_bufs)
            g_xa2_shrink = 1;
    }
    {
        /* The own count against the voice's: only init resets the count,
         * so a drift would hide starvations (apu_guard_starving) without
         * a trace. They may differ by the one buffer a submit is between
         * its count and the voice. */
        XAUDIO2_VOICE_STATE state;
        int own = __atomic_load_n(&g_xa2_inflight, __ATOMIC_ACQUIRE);
        IXAudio2SourceVoice_GetState(g_xa2_source, &state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        fprintf(stderr, "[XA2] session audio %s: rate 1.0000 (was %.4f), %d buffers, %s;"
                " on the voice %d (own count %d%s)\n",
                session ? "on" : "off", g_xa2_ratio, g_xa2_num_bufs,
                g_xa2_stretch_on ? "time stretch" : "rate control",
                (int)state.BuffersQueued, own,
                own - (int)state.BuffersQueued > 1 || (int)state.BuffersQueued - own > 1
                    ? ", DRIFT" : "");
    }
    if (g_xa2_ratio != 1.0)
        set_ratio(1.0);
}

/* Hand mixed samples to XAudio2. Called from the APU frame thread with one
 * EP period (256 samples) at a time. Samples accumulate in the current device
 * buffer, which is submitted when full, so a call shorter than a buffer is
 * kept, not padded or dropped. Returns 1 if every sample was accepted; 0 if
 * the voice already had every buffer queued when one filled, in which case
 * that buffer is discarded (pacing by queue depth is what prevents it). In
 * a session the queue ceiling (apu_drc_ceiling) drops whole periods with a
 * fade before the voice can fill: its cap leaves a buffer free after the
 * period, so nothing is refused. */
static int submit_frames(const int16_t *samples, int num_samples, int session)
{
    XAUDIO2_VOICE_STATE state;
    XAUDIO2_BUFFER xbuf;
    int idx, n, ok = 1, num_samples_in = num_samples, target = 0;
    int act = APU_DRC_KEEP;
    HRESULT hr;

    if (session) {
        int queued;
        target = apu_drc_target(&g_xa2_drc, APU_DRC_TARGET,
                                __atomic_load_n(&g_xa2_tails, __ATOMIC_RELAXED),
                                num_samples_in);
        IXAudio2SourceVoice_GetState(g_xa2_source, &state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        queued = (int)state.BuffersQueued * XA2_BUF_SAMPLES + g_xa2_fill;
        /* Twice the period: the period that crosses the ceiling and the
         * one that fades out both land, and a buffer must stay free even
         * with RECOMP_AUDIO_BUF_SAMPLES under a period. */
        act = apu_drc_ceiling(&g_xa2_drc, queued, target,
                              (XA2_NUM_BUFS - 1) * XA2_BUF_SAMPLES - 2 * num_samples_in);
        if (act == APU_DRC_DROP) {
            __atomic_fetch_add(&g_xa2_dropped, 1, __ATOMIC_RELAXED);
            num_samples = 0;
        } else {
            queued += num_samples_in;
        }
        note_peak(&g_xa2_q_max, queued);
        note_peak(&g_xa2_q_peak, queued);
    }

    while (num_samples > 0) {
        idx = g_xa2_next_buf;
        n = XA2_BUF_SAMPLES - g_xa2_fill;
        if (n > num_samples) n = num_samples;
        memcpy(g_xa2_bufs[idx][g_xa2_fill], samples,
               n * XA2_CHANNELS * sizeof(int16_t));
        if (session) {
            /* The guard sees what goes out, and fades it in after a tail;
             * a period the ceiling ends on fades out first. */
            if (act == APU_DRC_FADE_OUT)
                apu_guard_ramp_out(g_xa2_bufs[idx][g_xa2_fill], n,
                                   num_samples_in - num_samples, num_samples_in);
            EnterCriticalSection(&g_xa2_cs);
            apu_guard_feed(&g_xa2_guard, g_xa2_bufs[idx][g_xa2_fill], n);
            if (act == APU_DRC_FADE_OUT && n == num_samples)
                apu_guard_faded(&g_xa2_guard);
            LeaveCriticalSection(&g_xa2_cs);
        } else if (g_xa2_ramp_in) {
            apu_guard_ramp_in(g_xa2_bufs[idx][g_xa2_fill], n,
                              num_samples_in - num_samples, num_samples_in);
        }
        g_xa2_fill += n;
        samples += n * XA2_CHANNELS;
        num_samples -= n;
        if (g_xa2_fill < XA2_BUF_SAMPLES)
            break;

        g_xa2_fill = 0;
        IXAudio2SourceVoice_GetState(g_xa2_source, &state,
                                     XAUDIO2_VOICE_NOSAMPLESPLAYED);
        /* Under, not at: at the stock count the lower limit would refuse
         * the very buffer that brought the voice there. */
        if (g_xa2_shrink && (int)state.BuffersQueued < g_xa2_stock_bufs) {
            g_xa2_num_bufs = g_xa2_stock_bufs;
            g_xa2_shrink = 0;
        }
        if ((int)state.BuffersQueued >= XA2_NUM_BUFS) {
            g_xa2_refused++;
            ok = 0;
            continue;
        }

        memset(&xbuf, 0, sizeof(xbuf));
        xbuf.AudioBytes = XA2_BUF_SAMPLES * XA2_CHANNELS * sizeof(int16_t);
        xbuf.pAudioData = (const BYTE *)g_xa2_bufs[idx];
        __atomic_fetch_add(&g_xa2_inflight, 1, __ATOMIC_ACQ_REL);
        hr = IXAudio2SourceVoice_SubmitSourceBuffer(g_xa2_source, &xbuf, NULL);
        if (FAILED(hr)) {
            __atomic_fetch_sub(&g_xa2_inflight, 1, __ATOMIC_ACQ_REL);
            ok = 0;
            continue;
        }
        if (g_xa2_out_raw) {
            EnterCriticalSection(&g_xa2_cs);
            out_raw(g_xa2_bufs[idx], XA2_BUF_SAMPLES);
            LeaveCriticalSection(&g_xa2_cs);
        }

        g_xa2_next_buf = (idx + 1) % XA2_RING;
        __atomic_store_n(&g_xa2_frames_written, g_xa2_frames_written + 1, __ATOMIC_RELAXED);
    }
    if (!session)
        g_xa2_ramp_in = 0;
    if (session && !g_xa2_stretch_on) {
        double r;
        IXAudio2SourceVoice_GetState(g_xa2_source, &state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        r = apu_drc_step(&g_xa2_drc, (int)state.BuffersQueued * XA2_BUF_SAMPLES + g_xa2_fill,
                         target);
        if (r > g_xa2_ratio + 0.0005 || r < g_xa2_ratio - 0.0005)
            set_ratio(r);
    }
    return ok;
}

/* The voice's queue: whole buffers plus the staged fill (apu_drc.h). */
static int voice_queued(void)
{
    XAUDIO2_VOICE_STATE state;
    IXAudio2SourceVoice_GetState(g_xa2_source, &state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
    return (int)state.BuffersQueued * XA2_BUF_SAMPLES + g_xa2_fill;
}

int xa2_submit_samples(const int16_t *samples, int num_samples)
{
    int session = __atomic_load_n(&g_xa2_session, __ATOMIC_ACQUIRE);

    if (!g_xa2_initialized || !g_xa2_source) return 0;
    if (g_xa2_stretch_on < 0) {
        const char *v = recomp_env(RENV_AUDIO_STRETCH);
        g_xa2_stretch_on = !(v && (v[0] == '0' || !strcmp(v, "off")));
        apu_stretch_reset(&g_xa2_stretch);
    }
    follow_session(session);
    if (session && g_xa2_stretch_on) {
        /* Through the time stretch: the tempo from the input's rate and
         * the level (apu_drc_tempo), then what the stretch gives goes out
         * in periods under the session's ceiling and guard. The voice's
         * ratio stays 1. */
        int16_t buf[256][2];
        int target = apu_drc_target(&g_xa2_drc, APU_DRC_TARGET,
                                    __atomic_load_n(&g_xa2_tails, __ATOMIC_RELAXED), 0);
        double tempo = apu_drc_tempo(&g_xa2_drc, voice_queued() + apu_stretch_pending(&g_xa2_stretch),
                                     target + APU_DRC_STRETCH_HELD, num_samples,
                                     (int64_t)(xbox_HostNowNs() / 1000));
        int ok = 1, n;
        apu_stretch_set_tempo(&g_xa2_stretch, tempo);
        __atomic_store(&g_xa2_tempo, &tempo, __ATOMIC_RELAXED);
        for (int done = 0; done < num_samples;) {
            done += apu_stretch_put(&g_xa2_stretch, samples + done * XA2_CHANNELS,
                                    num_samples - done);
            while ((n = apu_stretch_get(&g_xa2_stretch, buf[0], 256)) > 0)
                ok &= submit_frames(buf[0], n, 1);
        }
        __atomic_store_n(&g_xa2_splices, g_xa2_stretch.splices, __ATOMIC_RELAXED);
        return ok;
    }
    return submit_frames(samples, num_samples, session);
}

int xa2_get_buffer_size(void)
{
    return XA2_BUF_SAMPLES;
}

int xa2_get_buffer_count(void)
{
    return XA2_NUM_BUFS;
}

/* Samples handed over and not yet played: the buffers the voice still
 * holds plus what is staged in the next one. Also the underrun detector:
 * the voice running dry after audio has started is one underrun, counted
 * once per dry spell and reported at most once a second. A drain announced
 * by xa2_expect_drain (the frame thread pausing) is not one. */

int xa2_queued_samples(void)
{
    XAUDIO2_VOICE_STATE state;

    if (!g_xa2_initialized || !g_xa2_source) return 0;
    IXAudio2SourceVoice_GetState(g_xa2_source, &state,
                                 XAUDIO2_VOICE_NOSAMPLESPLAYED);
    if (state.BuffersQueued == 0 && g_xa2_frames_written > 0) {
        if (!g_xa2_dry) {
            ULONGLONG now = GetTickCount64();
            g_xa2_dry = 1;
            g_xa2_underruns++;
            if (now - g_xa2_underrun_logged >= 1000) {
                g_xa2_underrun_logged = now;
                fprintf(stderr, "[XA2] underrun x%u\n", g_xa2_underruns);
            }
        }
    } else {
        g_xa2_dry = 0;
    }
    return (int)state.BuffersQueued * XA2_BUF_SAMPLES + g_xa2_fill;
}

/* Mark the coming dry spell as already seen; the first call that finds
 * buffers queued again clears it, so later dry spells count as before. */
void xa2_expect_drain(void)
{
    g_xa2_dry = 1;
}

unsigned xa2_underruns(void)
{
    return g_xa2_underruns;
}

/* May come before xa2_init: the flag holds, and xa2_init sizes the voice
 * for the session. Called from the netplay threads, so it only sets the
 * flag (and clears the guard under g_xa2_cs); the frame thread resizes
 * the voice and resets the rate when it sees the change (follow_session).
 * A session's voice may queue up to XA2_NUM_BUFS_MAX buffers, so the rate
 * target (APU_DRC_TARGET) has room above it for a catch-up. */
void xa2_session(int on)
{
    if (g_xa2_cs_up)
        EnterCriticalSection(&g_xa2_cs);
    memset(&g_xa2_guard, 0, sizeof g_xa2_guard);
    __atomic_store_n(&g_xa2_session, on ? 1 : 0, __ATOMIC_RELEASE);
    if (g_xa2_cs_up)
        LeaveCriticalSection(&g_xa2_cs);
}

int xa2_queue_peak(void)
{
    return __atomic_exchange_n(&g_xa2_q_peak, 0, __ATOMIC_RELAXED);
}

void xa2_get_stats(struct xa2_stats *out)
{
    memset(out, 0, sizeof *out);
    out->ratio = 1.0;
    out->tempo = 1.0;
    if (!g_xa2_initialized || !g_xa2_source)
        return;
    out->underruns = g_xa2_underruns;
    out->refused = g_xa2_refused;
    {
        /* Not xa2_queued_samples: its underrun detector is the frame
         * thread's. */
        XAUDIO2_VOICE_STATE st;
        IXAudio2SourceVoice_GetState(g_xa2_source, &st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        out->queued = (int)st.BuffersQueued * XA2_BUF_SAMPLES;
    }
    out->queued_max = __atomic_load_n(&g_xa2_q_max, __ATOMIC_RELAXED);
    out->dropped = __atomic_load_n(&g_xa2_dropped, __ATOMIC_RELAXED);
    __atomic_load(&g_xa2_ratio, &out->ratio, __ATOMIC_RELAXED);
    __atomic_load(&g_xa2_tempo, &out->tempo, __ATOMIC_RELAXED);
    out->splices = __atomic_load_n(&g_xa2_splices, __ATOMIC_RELAXED);
    EnterCriticalSection(&g_xa2_cs);
    out->tails = g_xa2_tails;
    out->starved_frames = g_xa2_starved;
    LeaveCriticalSection(&g_xa2_cs);
}

uint64_t xa2_samples_played(void)
{
    XAUDIO2_VOICE_STATE state;

    if (!g_xa2_initialized || !g_xa2_source) return 0;
    IXAudio2SourceVoice_GetState(g_xa2_source, &state, 0);
    return state.SamplesPlayed;
}

#else /* !_WIN32: apu_sdl.c implements the same contract over SDL3 */

/* ISO C wants at least one declaration in a translation unit. */
typedef int apu_xaudio2_posix_unused;

#endif /* _WIN32 */
