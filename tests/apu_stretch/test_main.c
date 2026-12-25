/*
 * apu_stretch ctest: the session's time stretch and its tempo control
 * (openspec coop-audio, in the BLiNX 2 repo).
 *
 *   - at tempo 1 the stretch is the input, delayed, sample for sample, and
 *     the flush at a session's end gives the rest of it;
 *   - at 0.7 and 1.3 a tone comes out 1/tempo as long at the same pitch,
 *     with no step above the tone's own, and a tempo moving every period
 *     adds none either;
 *   - the tempo control over a det producer and a 48 kHz device: a game
 *     at full speed keeps the tempo at 1 and never starves; at 70%, with
 *     heavy frames that bunch the sound, and through a speed change and a
 *     hitch or a 1 s stall with its catch-up (at once or at 2.5x), the device
 *     starves only in the stall itself
 *     and the queue stays under the ceiling.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apu_drc.h"
#include "apu_stretch.h"

static int g_fail;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) {                                                     \
            g_fail = 1;                                                 \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                 \
            printf(__VA_ARGS__);                                        \
            printf("\n");                                               \
        }                                                               \
    } while (0)

static struct apu_stretch g_st;

/* A tone with a harmonic, so the match has more than one shape to find. */
static int16_t tone(long i, double hz, int ch)
{
    double t = i / 48000.0;
    return (int16_t)(9000 * sin(2 * M_PI * hz * t + ch) + 3000 * sin(2 * M_PI * 3 * hz * t));
}

static void test_identity(void)
{
    static int16_t in[48000][2], out[60000][2];
    int got = 0;

    apu_stretch_reset(&g_st);
    for (int i = 0; i < 48000; i++) {
        in[i][0] = (int16_t)((rand() % 20000) - 10000);
        in[i][1] = tone(i, 440.0, 1);
    }
    for (int i = 0; i < 48000; i += 256) {
        apu_stretch_put(&g_st, in[i], 48000 - i < 256 ? 48000 - i : 256);
        got += apu_stretch_get(&g_st, out[got], 60000 - got);
    }
    CHECK(got > 48000 - 3 * APU_STRETCH_SEQ, "output %d", got);
    {
        int diff = 0;
        for (int i = 0; i < got; i++)
            diff |= in[i][0] != out[i][0] || in[i][1] != out[i][1];
        CHECK(!diff, "tempo 1 is the input sample for sample");
    }
    CHECK(g_st.splices == 0, "no splice at tempo 1 (%u)", g_st.splices);
    /* The session ends: the flush carries on to the input's end. */
    got += apu_stretch_flush(&g_st, out[got], 60000 - got);
    CHECK(got == 48000 && !memcmp(in, out, sizeof in), "flush: %d frames, the input's rest", got);
    CHECK(apu_stretch_pending(&g_st) == 0 && apu_stretch_get(&g_st, out[0], 16) == 0,
          "empty after the flush");

    /* A near-silent overlap before a loud onset of the same pitch: a
     * search could take the loud wave's better correlation over the
     * continuation; at tempo 1 none runs. */
    apu_stretch_reset(&g_st);
    for (int i = 0; i < 48000; i++) {
        int16_t v = i < 24000 ? (int16_t)(tone(i, 220.0, 0) / 4000) : tone(i, 220.0, 0);
        in[i][0] = in[i][1] = v;
    }
    got = 0;
    for (int i = 0; i < 48000; i += 256) {
        apu_stretch_put(&g_st, in[i], 48000 - i < 256 ? 48000 - i : 256);
        got += apu_stretch_get(&g_st, out[got], 60000 - got);
    }
    got += apu_stretch_flush(&g_st, out[got], 60000 - got);
    CHECK(got == 48000 && !memcmp(in, out, sizeof in) && g_st.splices == 0,
          "quiet then loud at tempo 1: %d frames, %u splices", got, g_st.splices);
}

/* Zero crossings (rising, left) per second of `n` frames. */
static double crossings(int16_t (*s)[2], int n)
{
    int c = 0;
    for (int i = 1; i < n; i++)
        c += s[i - 1][0] < 0 && s[i][0] >= 0;
    return c * 48000.0 / n;
}

static int max_step(int16_t (*s)[2], int n)
{
    int m = 0;
    for (int i = 1; i < n; i++)
        for (int ch = 0; ch < 2; ch++) {
            int d = abs(s[i][ch] - s[i - 1][ch]);
            if (d > m)
                m = d;
        }
    return m;
}

static void stretch_tone(double tempo, int wobble)
{
    static int16_t in[96000][2], out[200000][2];
    int got = 0, n_in = 96000;
    double hz = 220.0;

    apu_stretch_reset(&g_st);
    apu_stretch_set_tempo(&g_st, tempo);
    for (int i = 0; i < n_in; i++)
        for (int ch = 0; ch < 2; ch++)
            in[i][ch] = tone(i, hz, ch);
    for (int i = 0; i < n_in; i += 256) {
        if (wobble)
            apu_stretch_set_tempo(&g_st, tempo + 0.2 * sin(i / 4000.0));
        apu_stretch_put(&g_st, in[i], 256);
        got += apu_stretch_get(&g_st, out[got], 200000 - got);
    }
    {
        double want = n_in / tempo, cin = crossings(in, n_in), cout = crossings(out, got);
        int si = max_step(in, n_in), so = max_step(out, got);
        if (!wobble)
            CHECK(fabs(got - want) < want * 0.03 + 2 * APU_STRETCH_SEQ,
                  "tempo %.2f: %d frames out of %d, want %.0f", tempo, got, n_in, want);
        CHECK(fabs(cout - cin) < cin * 0.02, "tempo %.2f%s: pitch %.1f Hz vs %.1f", tempo,
              wobble ? " wobbling" : "", cout, cin);
        CHECK(so <= si + si / 4, "tempo %.2f%s: step %d over the tone's %d", tempo,
              wobble ? " wobbling" : "", so, si);
        printf("  tempo %.2f%s: %d -> %d frames, %.1f -> %.1f Hz, step %d (tone %d), %u splices\n",
               tempo, wobble ? " wobbling" : "", n_in, got, cin, cout, so, si, g_st.splices);
    }
}

static void test_tone(void)
{
    stretch_tone(0.7, 0);
    stretch_tone(1.3, 0);
    stretch_tone(0.95, 0);
    stretch_tone(0.8, 1);
}

/* The session pipeline on a 1 ms clock: a det producer (800 frames a
 * vblank step, handed over in 256-frame periods), the tempo control and
 * the stretch, and a device taking 512 frames every 10.67 ms. */
struct sim {
    const char *name;
    double (*speed)(double t_s);    /* game speed at t (1 = 60 vblanks/s) */
    int bunch;                      /* every Nth game frame stalls 50 ms (heavy), then catches up */
    double hitch_at, hitch_s;       /* no vblanks for hitch_s, then caught up */
    double catchup;                 /* the owed steps run at this speed at most (0: at once) */
    double every;                   /* the hitch comes back this often (0: once) */
};

static double speed_full(double t) { (void)t; return 1.0; }
static double speed_70(double t) { (void)t; return 0.7; }
static double speed_80(double t) { (void)t; return 0.8; }
static double speed_step(double t) { return t < 20 ? 1.0 : t < 40 ? 0.7 : 1.0; }
static double speed_ramp(double t)
{
    return t < 20 ? 1.0 : t < 21 ? 1.0 - 0.3 * (t - 20) : t < 40 ? 0.7
         : t < 41 ? 0.7 + 0.3 * (t - 40) : 1.0;
}

struct sim_out {
    double starved_ms, dropped_ms, qmax_ms, tmin, tmax;
    unsigned starves;
    double at1;                     /* the share of periods at tempo 1 */
};

static void run_sim(const struct sim *sc, double secs, struct sim_out *o)
{
    struct apu_drc d;
    static int16_t period[256][2], out[8192][2];
    double due = 0.0, dev_acc = 0.0, vbl_frac = 0.0;
    long q = 0, starved = 0, dropped = 0, prod = 0;
    int qmax = 0, frame = 0, vbl_in_frame = 0, stall_until = 0, dry = 0;
    double next_ok = 0.0;
    unsigned starves = 0;
    double lo = 9, hi = 0;
    long at1 = 0, calls = 0;

    memset(&d, 0, sizeof d);
    apu_stretch_reset(&g_st);
    for (int ms = 0; ms < secs * 1000; ms++) {
        double t = ms / 1000.0;
        double th = sc->every > 0 && t >= sc->hitch_at
                  ? sc->hitch_at + fmod(t - sc->hitch_at, sc->every) : t;
        int hitch = sc->hitch_s > 0 && th >= sc->hitch_at && th < sc->hitch_at + sc->hitch_s;
        /* Producer: vblank steps due by the det pacer at the game speed;
         * a stall (a heavy frame, a hitch) leaves the schedule behind, and
         * the steps it owes run at once after it (coop-pacing D2). */
        while (!hitch && ms >= stall_until && due <= ms && ms >= next_ok) {
            if (sc->catchup > 0)
                next_ok = (next_ok > ms - 16.667 / sc->catchup ? next_ok : ms)
                        + 16.667 / sc->catchup;
            due += 16.667 / sc->speed(t);
            if (vbl_in_frame == 0 && sc->bunch && ++frame % sc->bunch == 0)
                stall_until = ms + 50;
            vbl_in_frame ^= 1;
            vbl_frac += 800;
            while (vbl_frac >= 256) {
                int target = apu_drc_target(&d, APU_DRC_TARGET, starves, 256), n;
                double tempo = apu_drc_tempo(&d, (int)q + apu_stretch_pending(&g_st),
                                             target + APU_DRC_STRETCH_HELD, 256,
                                             (int64_t)ms * 1000);
                vbl_frac -= 256;
                for (int i = 0; i < 256; i++)
                    period[i][0] = period[i][1] = tone(prod + i, 330.0, 0);
                prod += 256;
                apu_stretch_set_tempo(&g_st, tempo);
                apu_stretch_put(&g_st, period[0], 256);
                while ((n = apu_stretch_get(&g_st, out[0], 256)) > 0) {
                    /* the session's ceiling on what goes out */
                    if (apu_drc_ceiling(&d, (int)q, target, 0) == APU_DRC_DROP)
                        dropped += t > 5 ? n : 0;
                    else
                        q += n;
                }
                if (t > 5) {
                    calls++;
                    at1 += tempo == 1.0;
                    if (tempo < lo) lo = tempo;
                    if (tempo > hi) hi = tempo;
                    if (getenv("SIM_TRACE") && (tempo > 1.01 || tempo < 0.99))
                        printf("    t %.3f tempo %.3f q %ld target %d rate %.0f\n", t, tempo, q,
                               target, d.rate);
                }
            }
        }
        /* Device */
        dev_acc += 48.0;
        while (dev_acc >= 512) {
            dev_acc -= 512;
            if (q >= 512) {
                q -= 512;
                dry = 0;
            } else {
                if (t > 5)
                    starved += 512 - q;
                q = 0;
                if (!dry)
                    starves++;      /* one tail per dry spell */
                dry = 1;
            }
        }
        if (t > 5 && q > qmax)
            qmax = (int)q;
    }
    o->starved_ms = starved / 48.0;
    o->dropped_ms = dropped / 48.0;
    o->qmax_ms = qmax / 48.0;
    o->tmin = lo;
    o->tmax = hi;
    o->starves = starves;
    o->at1 = calls ? (double)at1 / calls : 0.0;
}

static void test_control(void)
{
    static const struct sim cases[] = {
        { "full speed", speed_full, 0, 0, 0, 0, 0 },
        { "70%", speed_70, 0, 0, 0, 0, 0 },
        { "70%, heavy frames", speed_70, 4, 0, 0, 0, 0 },
        { "full, heavy frames", speed_full, 6, 0, 0, 0, 0 },
        { "100-70-100%, 1 s ramps", speed_ramp, 0, 0, 0, 0, 0 },
        { "100-70-100% at once", speed_step, 0, 0, 0, 0, 0 },
        { "full, 300 ms hitch at 30 s", speed_full, 0, 30, 0.3, 0, 0 },
        { "full, 1 s stall, 2.5x after", speed_full, 0, 30, 1.0, 2.5, 0 },
        { "70%, 300 ms hitch, 2.5x after", speed_70, 0, 30, 0.3, 2.5, 0 },
        { "70%, 1 s stall, 2.5x after", speed_70, 0, 30, 1.0, 2.5, 0 },
        { "80%, 400 ms stall every 4 s", speed_80, 0, 10, 0.4, 2.5, 4 },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct sim_out o;
        run_sim(&cases[i], 60, &o);
        printf("  %-28s starved %5.1f ms (%u), dropped %5.1f ms, queue max %5.1f ms,"
               " tempo %.3f-%.3f (%.0f%% at 1)\n", cases[i].name, o.starved_ms, o.starves,
               o.dropped_ms, o.qmax_ms, o.tmin, o.tmax, 100 * o.at1);
        CHECK(o.qmax_ms < (APU_DRC_TARGET + APU_DRC_EXTRA_MAX + APU_DRC_CEIL_OVER) / 48.0 + 30,
              "%s: queue max %.1f ms", cases[i].name, o.qmax_ms);
        if (cases[i].hitch_s > 0) {
            /* Only in the stall: the rate holds through it and its
             * catch-up (no dry queue after), and what the catch-up brings
             * past the ceiling is dropped. */
            int n = cases[i].every > 0 ? (int)((60 - cases[i].hitch_at) / cases[i].every) + 1 : 1;
            CHECK(o.starved_ms < n * cases[i].hitch_s * 1000 && o.starves <= (unsigned)n + 2,
                  "%s: starved %.1f ms (%u)", cases[i].name, o.starved_ms, o.starves);
        } else if (cases[i].speed == speed_step) {
            /* A 30% drop at once drains the cushion before a window can
             * see it: one short starvation, then the target grows. */
            CHECK(o.starved_ms < 60 && o.starves <= 4, "%s: starved %.1f ms (%u)",
                  cases[i].name, o.starved_ms, o.starves);
        } else {
            CHECK(o.starved_ms == 0, "%s: starved %.1f ms", cases[i].name, o.starved_ms);
            CHECK(o.dropped_ms == 0, "%s: dropped %.1f ms", cases[i].name, o.dropped_ms);
        }
        if (cases[i].speed == speed_full && !cases[i].hitch_s && !cases[i].bunch)
            CHECK(o.tmin > 0.97 && o.tmax < 1.03 && o.at1 > 0.8,
                  "%s: tempo %.3f-%.3f, %.0f%% at 1", cases[i].name, o.tmin, o.tmax,
                  100 * o.at1);
    }
}

int main(void)
{
    test_identity();
    test_tone();
    test_control();
    if (g_fail)
        return 1;
    printf("apu_stretch: all pass\n");
    return 0;
}
