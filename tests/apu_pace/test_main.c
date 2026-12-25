/*
 * apu_pace ctest: the netplay audio output (openspec coop-pacing D7).
 *
 *   - rate control: a producer 3% slow, 3% fast or stopping for 200 ms
 *     against a 48 kHz device; the queue settles near the target, the
 *     ratio stays inside APU_DRC_MAX, and a stall recovers;
 *   - the tail: a 440 Hz tone fed in periods, a gap (the device starves:
 *     tail), then the tone again at another phase (fade-in); the stream
 *     the device plays has no sample step above 1.5x the tone's own and
 *     no run of silence before the tail has faded;
 *   - a session ending on another thread: the frame thread sees the flag
 *     change (apu_drc_follow) and puts the ratio back to 1;
 *   - the ceiling: a second of catch-up after a 500 ms hitch is cut down
 *     to target + 150 ms at most, faded out and back in, with no step.
 */
#include "apu_drc.h"
#include "apu_guard.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(c, ...)                                                       \
    do {                                                                    \
        g_checks++;                                                         \
        if (!(c)) {                                                         \
            g_fail++;                                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fputc('\n', stderr);                                            \
        }                                                                   \
    } while (0)

/* A device pulling 48 frames a ms at the ratio, a producer adding 256 a
 * period at its own rate; ms steps. Returns the queue at the end. */
static double run_drc(double prod_rate, int stall_from_ms, int stall_ms, int total_ms,
                      double *rmin, double *rmax, double *qmin_after)
{
    struct apu_drc d;
    double q = APU_DRC_TARGET, prod_acc = 0, ratio = 1.0;

    memset(&d, 0, sizeof d);
    *rmin = 2;
    *rmax = 0;
    *qmin_after = 1e9;
    for (int t = 0; t < total_ms; t++) {
        int stalled = t >= stall_from_ms && t < stall_from_ms + stall_ms;
        if (!stalled) {
            prod_acc += 48.0 * prod_rate;
            while (prod_acc >= 256) {
                prod_acc -= 256;
                q += 256;
                ratio = apu_drc_step(&d, (int)q, APU_DRC_TARGET);
                if (ratio < *rmin)
                    *rmin = ratio;
                if (ratio > *rmax)
                    *rmax = ratio;
            }
        }
        q -= 48.0 * ratio;
        if (q < 0)
            q = 0;
        if (t > total_ms - 2000 && q < *qmin_after)
            *qmin_after = q;
    }
    return q;
}

static void test_drc(void)
{
    double rmin, rmax, qmin, q;

    q = run_drc(1.0, 0, 0, 20000, &rmin, &rmax, &qmin);
    CHECK(fabs(q - APU_DRC_TARGET) < 600 && rmax < 1.01 && rmin > 0.99,
          "steady: q %.0f ratio %.4f..%.4f", q, rmin, rmax);
    q = run_drc(0.97, 0, 0, 30000, &rmin, &rmax, &qmin);
    CHECK(q > APU_DRC_TARGET * 0.5 && qmin > 0 && rmin >= 1.0 - APU_DRC_MAX - 1e-9,
          "3%% slow: q %.0f (min %.0f) ratio min %.4f", q, qmin, rmin);
    q = run_drc(1.03, 0, 0, 30000, &rmin, &rmax, &qmin);
    CHECK(q < APU_DRC_TARGET * 1.5 && rmax <= 1.0 + APU_DRC_MAX + 1e-9,
          "3%% fast: q %.0f ratio max %.4f", q, rmax);
    q = run_drc(1.0, 5000, 200, 20000, &rmin, &rmax, &qmin);
    CHECK(fabs(q - APU_DRC_TARGET) < 700 && qmin > 0, "200 ms stall: q %.0f after, min %.0f",
          q, qmin);
}

/* The target learns from starvation and forgets in calm. */
static void test_target(void)
{
    struct apu_drc d = { 0 };
    int t = apu_drc_target(&d, APU_DRC_TARGET, 0, 512);
    CHECK(t == APU_DRC_TARGET, "no starvation: %d", t);
    t = apu_drc_target(&d, APU_DRC_TARGET, 1, 512);
    CHECK(t == APU_DRC_TARGET + APU_DRC_STEP, "one starvation: %d", t);
    for (unsigned k = 2; k < 40; k++)
        t = apu_drc_target(&d, APU_DRC_TARGET, k, 512);
    CHECK(t == APU_DRC_TARGET + APU_DRC_EXTRA_MAX, "capped: %d", t);
    for (int i = 0; i < APU_DRC_CALM / 512 - 1; i++)
        t = apu_drc_target(&d, APU_DRC_TARGET, 39, 512);
    CHECK(t == APU_DRC_TARGET + APU_DRC_EXTRA_MAX, "not calm yet: %d", t);
    t = apu_drc_target(&d, APU_DRC_TARGET, 39, 1024);
    CHECK(t == APU_DRC_TARGET + APU_DRC_EXTRA_MAX - APU_DRC_STEP, "calm: a step down: %d", t);
}

#define RATE 48000.0

static void tone(int16_t *s, int frames, double *phase, double amp)
{
    for (int i = 0; i < frames; i++) {
        int16_t v = (int16_t)(sin(*phase) * amp);
        s[2 * i] = v;
        s[2 * i + 1] = (int16_t)(v / 2);
        *phase += 2 * M_PI * 440.0 / RATE;
    }
}

static void test_tail(void)
{
    static struct apu_guard g;
    static int16_t out[48000 * 2], buf[256 * 2], tail[APU_GUARD_TAIL * 2];
    double phase = 0, amp = 12000, sig_step = 2 * M_PI * 440.0 / RATE * amp;
    int n = 0, maxstep = 0, tlen, zeros = 0, maxzeros = 0, tail_at;

    memset(&g, 0, sizeof g);
    for (int p = 0; p < 40; p++) {          /* 213 ms of tone */
        tone(buf, 256, &phase, amp);
        apu_guard_feed(&g, buf, 256);
        memcpy(out + 2 * n, buf, sizeof buf);
        n += 256;
    }
    tail_at = n;
    tlen = apu_guard_tail(&g, tail, APU_GUARD_TAIL);
    CHECK(tlen > APU_GUARD_TAIL / 2, "tail of %d frames", tlen);
    CHECK(apu_guard_tail(&g, tail + 0, 16) == 0, "one tail per dry spell");
    memcpy(out + 2 * n, tail, (size_t)tlen * 4);
    n += tlen;
    /* The device then pads silence until the producer returns, at another
     * phase of the tone. */
    for (int i = 0; i < 2400; i++, n++)
        out[2 * n] = out[2 * n + 1] = 0;
    phase += 1.7;
    for (int p = 0; p < 20; p++) {
        tone(buf, 256, &phase, amp);
        apu_guard_feed(&g, buf, 256);
        memcpy(out + 2 * n, buf, sizeof buf);
        n += 256;
    }
    for (int i = 1; i < n; i++) {
        int d = abs(out[2 * i] - out[2 * i - 2]);
        if (d > maxstep)
            maxstep = d;
        if (i < tail_at + tlen) {
            zeros = out[2 * i] == 0 ? zeros + 1 : 0;
            if (zeros > maxzeros)
                maxzeros = zeros;
        }
    }
    CHECK(maxstep <= (int)(1.5 * sig_step) + 2, "largest step %d, the tone's %.0f", maxstep,
          sig_step);
    CHECK(maxzeros < 8, "a run of %d zero samples before the tail faded", maxzeros);
    CHECK(!g.dry, "the fade-in finished");
}

/* The frame thread owns the drc and the ratio; the flag is all another
 * thread changes. */
static void test_follow(void)
{
    struct apu_drc d = { 0 };
    int seen = 0, reset = 0;
    double ratio = 1.0;

    for (int i = 0; i < 200; i++) {
        if (apu_drc_follow(&d, &seen, 1, 3))
            reset = 1;
        ratio = apu_drc_step(&d, APU_DRC_TARGET * 3, APU_DRC_TARGET);
    }
    /* NET_EV_ENDED on the receive thread clears the flag; the frame thread
     * may be mid-step, and sees it at its next submit. */
    CHECK(reset && seen == 1, "the session start was seen");
    CHECK(ratio > 1.0 + APU_DRC_MAX * 0.9, "a full queue pitched the session up: %.4f", ratio);
    CHECK(apu_drc_follow(&d, &seen, 0, 3) == 1 && !d.init && d.ratio == 0,
          "the end is seen at the next submit, and the drc starts over");
    CHECK(apu_drc_follow(&d, &seen, 0, 3) == 0, "once");
    CHECK(apu_drc_follow(&d, &seen, 1, 7) == 1 && d.starves == 7
              && apu_drc_target(&d, APU_DRC_TARGET, 7, 256) == APU_DRC_TARGET,
          "a new session takes the device's starvation count as it is");
}

/* A 500 ms hitch (the device starves, the producer stops), then the det
 * pacer's catch-up: 500 ms of periods at once. With the ceiling the queue
 * stays under target + APU_DRC_CEIL_OVER and two periods, the excess goes,
 * and the stream the device plays has no step. */
static void test_ceiling(void)
{
    static struct apu_guard g;
    static int16_t out[48000 * 8 * 2];
    struct apu_drc d = { 0 };
    int16_t buf[256 * 2];
    double phase = 0, amp = 12000, sig_step = 2 * M_PI * 440.0 / RATE * amp;
    double q = APU_DRC_TARGET, ratio = 1.0, acc = 0;
    int n = 0, qmax = 0, maxstep = 0, fades = 0, drops = 0, catchup = 0;
    double q_after = 0;

    memset(&g, 0, sizeof g);
    for (int t = 0; t < 6000; t++) {
        int periods = 0;
        if (t < 1000 || t >= 1500) {
            acc += 48.0;
            while (acc >= 256)
                acc -= 256, periods++;
        }
        if (t == 1500)
            catchup = periods += (int)(500 * 48 / 256);
        for (int k = 0; k < periods; k++) {
            int act = apu_drc_ceiling(&d, (int)q, APU_DRC_TARGET, 0);
            tone(buf, 256, &phase, amp);
            if (act == APU_DRC_DROP) {
                drops++;
                continue;
            }
            if (act == APU_DRC_FADE_OUT) {
                fades++;
                apu_guard_ramp_out(buf, 128, 0, 256);
                apu_guard_ramp_out(buf + 256, 128, 128, 256);
            }
            apu_guard_feed(&g, buf, 256);
            if (act == APU_DRC_FADE_OUT)
                apu_guard_faded(&g);
            if (n + 256 <= (int)(sizeof out / 4)) {
                memcpy(out + 2 * n, buf, sizeof buf);
                n += 256;
            }
            q += 256;
            if ((int)q > qmax)
                qmax = (int)q;
            ratio = apu_drc_step(&d, (int)q, APU_DRC_TARGET);
        }
        q -= 48.0 * ratio;
        if (q < 0)
            q = 0;
        if (t == 2500)
            q_after = q;
    }
    for (int i = 1; i < n; i++) {
        int dv = abs(out[2 * i] - out[2 * i - 2]);
        if (dv > maxstep)
            maxstep = dv;
    }
    CHECK(catchup > 90, "the catch-up came: %d periods", catchup);
    /* The period that crosses the ceiling, and the one that fades out. */
    CHECK(qmax <= APU_DRC_TARGET + APU_DRC_CEIL_OVER + 512, "queue max %d (ceiling %d)", qmax,
          APU_DRC_TARGET + APU_DRC_CEIL_OVER);
    CHECK(fades == 1 && drops > 10, "one fade-out, then drops: %d, %d", fades, drops);
    CHECK(q_after < APU_DRC_TARGET + APU_DRC_CEIL_OVER / 2,
          "a second later the queue is near the target: %.0f", q_after);
    CHECK(maxstep <= (int)(1.5 * sig_step) + 2, "largest step %d, the tone's %.0f", maxstep,
          sig_step);
    {
        struct apu_drc e = { 0 };
        int a = apu_drc_ceiling(&e, 7000, 6000, 7424);
        CHECK(a == APU_DRC_KEEP, "under a cap: kept");
        a = apu_drc_ceiling(&e, 7500, 6000, 7424);
        CHECK(a == APU_DRC_FADE_OUT, "over a backend's cap: faded out");
        a = apu_drc_ceiling(&e, 6800, 6000, 7424);
        CHECK(a == APU_DRC_DROP, "dropped down to a third of the way to the target");
        a = apu_drc_ceiling(&e, 6400, 6000, 7424);
        CHECK(a == APU_DRC_KEEP && !e.dropping, "then kept");
    }
    {
        /* The first solo period after a session that ended mid-drop. */
        int16_t r[256 * 2];
        for (int i = 0; i < 512; i++)
            r[i] = 10000;
        apu_guard_ramp_in(r, 100, 0, 256);
        apu_guard_ramp_in(r + 200, 156, 100, 256);
        CHECK(r[0] == 0 && r[2 * 128] > 4900 && r[2 * 128] < 5100 && r[2 * 255] > 9900,
              "ramp in: %d %d %d", r[0], r[2 * 128], r[2 * 255]);
    }
}

/* openspec coop-audio D5: a pass's request is a starvation only when
 * what is queued behind the playing buffer does not cover it. */
static void test_starving(void)
{
    /* Wine (FAudio): asks for a 480-frame pass with 20 512-frame buffers
     * still on the voice; not a starvation. */
    CHECK(!apu_guard_starving(20, 512, 480), "Wine's request with 20 buffers queued");
    /* Native, default buffers: asks only with the last one playing, or
     * after it ended. */
    CHECK(apu_guard_starving(1, 512, 480) && apu_guard_starving(0, 512, 480),
          "the last buffer playing, or none");
    CHECK(!apu_guard_starving(2, 512, 480), "one full buffer behind the playing one");
    /* Native, buffers shorter than a pass (RECOMP_AUDIO_BUF_SAMPLES=128):
     * two or three queued do not cover it, four do. */
    CHECK(apu_guard_starving(3, 128, 480), "two 128-frame buffers behind: short");
    CHECK(!apu_guard_starving(5, 128, 480), "four 128-frame buffers behind: covered");
    CHECK(!apu_guard_starving(1, 512, 0), "no request");
}

int main(void)
{
    test_drc();
    test_target();
    test_tail();
    test_follow();
    test_ceiling();
    test_starving();
    if (g_fail) {
        fprintf(stderr, "apu_pace: %d of %d checks failed\n", g_fail, g_checks);
        return 1;
    }
    printf("apu_pace: %d checks passed\n", g_checks);
    return 0;
}
