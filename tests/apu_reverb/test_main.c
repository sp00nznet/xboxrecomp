/* apu_reverb: the host model of the XDK effects image's I3DL2 reverb.
 *
 * The parameter block is the one Jet Set Radio Future's DirectSound writes
 * for its Sewer Pipe listener (decay 2.81 s, reflections 14 ms, reverb
 * delay 21 ms), as captured from GP scratch. The reference energies come from
 * an independent float model of the same signal flow (double precision), so
 * these checks pin the C to that description.
 *
 * Run with: ctest --test-dir <build> */
#include "apu_reverb.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sewer_words.inc"

#define RATE    48000
#define FRAMES  (3 * RATE / APU_REVERB_FRAME)

static int failures;

static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

/* Impulse of 1.0 into bin 10 at sample 0; three seconds of bins 6..9. */
static float *run_impulse(const uint32_t *words, unsigned nwords)
{
    ApuReverb *r = apu_reverb_new();
    float *outs = (float *)calloc((size_t)4 * FRAMES * APU_REVERB_FRAME,
                                  sizeof(float));
    float in[APU_REVERB_FRAME];
    int f, c;

    if (!r || !outs) { fprintf(stderr, "out of memory\n"); exit(2); }
    apu_reverb_write_words(r, 0, words, nwords);
    for (f = 0; f < FRAMES; f++) {
        float *out[4];
        memset(in, 0, sizeof in);
        if (f == 0)
            in[0] = 1.0f;
        for (c = 0; c < 4; c++)
            out[c] = outs + ((size_t)c * FRAMES + f) * APU_REVERB_FRAME;
        apu_reverb_frame(r, in, out);
    }
    apu_reverb_free(r);
    return outs;
}

static const float *chan(const float *outs, int c)
{
    return outs + (size_t)c * FRAMES * APU_REVERB_FRAME;
}

static double energy(const float *x, double t0, double t1)
{
    int i, a = (int)(t0 * RATE), b = (int)(t1 * RATE);
    double e = 0.0;
    for (i = a; i < b; i++)
        e += (double)x[i] * x[i];
    return e;
}

static int first_nonzero(const float *x)
{
    int i;
    for (i = 0; i < FRAMES * APU_REVERB_FRAME; i++)
        if (x[i] != 0.0f)
            return i;
    return -1;
}

static int close_to(double got, double want, double rel)
{
    return fabs(got - want) <= rel * want;
}

static void test_signature(void)
{
    static uint32_t code[APU_REVERB_CODE_WORDS];
    check(!apu_reverb_code_matches(code, APU_REVERB_CODE_WORDS),
          "an all-zero program is not taken for the effects image");
    check(!apu_reverb_code_matches(code, APU_REVERB_CODE_WORDS - 1),
          "a short program is refused");
}

static void test_not_loaded(void)
{
    ApuReverb *r = apu_reverb_new();
    float in[APU_REVERB_FRAME], o[4][APU_REVERB_FRAME];
    float *out[4] = { o[0], o[1], o[2], o[3] };
    int i, quiet = 1;
    for (i = 0; i < APU_REVERB_FRAME; i++) in[i] = 0.5f;
    memset(o, 0, sizeof o);
    apu_reverb_write_words(r, 4, k_sewer + 4, 100);    /* partial: not a load */
    for (i = 0; i < 100; i++)
        apu_reverb_frame(r, in, out);
    for (i = 0; i < APU_REVERB_FRAME; i++)
        if (o[0][i] != 0.0f) quiet = 0;
    check(!apu_reverb_loaded(r) && quiet,
          "nothing is added before a full state block arrives");
    apu_reverb_free(r);
}

/* Reference: [0, 0.1) [0.1, 1) [1, 2) [2, 3) seconds, bins 6..9. */
static const double k_ref4[4][4] = {
    { 3.962902e-02, 2.411599e-02, 2.439703e-02, 2.591608e-02 },
    { 6.826813e-02, 7.950920e-02, 7.286524e-02, 6.692167e-02 },
    { 1.716347e-02, 1.705164e-02, 1.595075e-02, 1.525472e-02 },
    { 4.123056e-03, 3.996812e-03, 3.797439e-03, 3.615381e-03 },
};
static const double k_ref2[4][2] = {
    { 6.921353e-02, 5.590163e-02 },
    { 1.443308e-01, 1.478379e-01 },
    { 3.307900e-02, 3.364445e-02 },
    { 7.967882e-03, 8.068969e-03 },
};
static const double k_win[5] = { 0.0, 0.1, 1.0, 2.0, 3.0 };

static void test_sewer(int channels)
{
    uint32_t w[159];
    float *outs;
    int c, k, first_ok = 1, energy_ok = 1, quiet_ok = 1;
    char msg[160];

    memcpy(w, k_sewer, sizeof w);
    w[105] = (uint32_t)channels;
    outs = run_impulse(w, 159);

    for (c = 0; c < 4; c++) {
        const float *x = chan(outs, c);
        if (c >= channels) {
            if (first_nonzero(x) != -1) quiet_ok = 0;
            continue;
        }
        /* first reflection: 1344 bytes = 336 samples at 24 kHz = 14 ms */
        if (first_nonzero(x) != 672) first_ok = 0;
        for (k = 0; k < 4; k++) {
            double want = channels == 4 ? k_ref4[k][c] : k_ref2[k][c];
            double got = energy(x, k_win[k], k_win[k + 1]);
            if (!close_to(got, want, k < 2 ? 0.01 : 0.05)) {
                printf("  ch %d window %d: energy %.6e, want %.6e\n",
                       c, k, got, want);
                energy_ok = 0;
            }
        }
    }
    snprintf(msg, sizeof msg, "%d ch: first output at 14.0 ms (sample 672)",
             channels);
    check(first_ok, msg);
    snprintf(msg, sizeof msg, "%d ch: energy in each window matches the "
             "reference model", channels);
    check(energy_ok, msg);
    if (channels == 2)
        check(quiet_ok, "2 ch: bins 8 and 9 stay untouched");
    if (channels == 4) {
        /* The four feedback lines ring: about 6 dB a second, an RT60 near
         * 10 s. That is longer than the preset's 2.81 s decay time, but it
         * is what the GP program itself does with the words DirectSound
         * writes (checked against the program on a DSP56300 emulator).
         * With the feedback gains at zero this is about -23 dB. */
        double e1 = energy(chan(outs, 0), 1.0, 2.0);
        double e2 = energy(chan(outs, 0), 2.0, 3.0);
        double db = 10.0 * log10(e2 / e1);
        snprintf(msg, sizeof msg, "4 ch: second 2..3 is %.1f dB under 1..2 "
                 "(feedback lines on: about -6)", db);
        check(db < -4.0 && db > -9.0, msg);
    }
    free(outs);
}

/* A parameter change (flag word 4 = 5: initialised, parameters changed,
 * as DirectSound writes it after reading the word back) ramps the gains
 * and walks the taps: each fades out and back in over 17 frames, 19 taps
 * in all. With a steady (DC) input every frame carries the same
 * energy, so the walk shows as dips, and the level comes back after it. */
#define WALK_FRAMES (19 * 17)
/* The feedback lines ring for about 10 s: give the level 8 s to settle
 * before the change and 6 s after the walk. */
#define SETTLE_FRAMES (8 * RATE / APU_REVERB_FRAME)
#define AFTER_FRAMES  (6 * RATE / APU_REVERB_FRAME)

static void test_param_change(void)
{
    ApuReverb *r = apu_reverb_new();
    uint32_t w[159];
    float in[APU_REVERB_FRAME], o[4][APU_REVERB_FRAME];
    float *out[4] = { o[0], o[1], o[2], o[3] };
    double before = 0.0, low = 1e30, after = 0.0, last_dip = -1;
    int f, i;

    memcpy(w, k_sewer, sizeof w);
    apu_reverb_write_words(r, 0, w, 159);
    for (i = 0; i < APU_REVERB_FRAME; i++)
        in[i] = 0.25f;
    for (f = 0; f < SETTLE_FRAMES + WALK_FRAMES + AFTER_FRAMES; f++) {
        double e = 0.0;
        if (f == SETTLE_FRAMES) {
            w[4] = apu_reverb_word(r, 4) | 4; /* as DirectSound sends it */
            if (!(w[4] & 1))
                check(0, "the reverb reports itself initialised (flag bit 0)");
            apu_reverb_write_words(r, 4, w + 4, 132);
        }
        memset(o, 0, sizeof o);
        apu_reverb_frame(r, in, out);
        for (i = 0; i < APU_REVERB_FRAME; i++)
            e += (double)o[0][i] * o[0][i];
        if (f == SETTLE_FRAMES - 1)
            before = e;
        if (f >= SETTLE_FRAMES && f < SETTLE_FRAMES + WALK_FRAMES + 50) {
            if (e < low) low = e;
            if (e < 0.98 * before) last_dip = f - SETTLE_FRAMES;
        }
        if (f == SETTLE_FRAMES + WALK_FRAMES + AFTER_FRAMES - 1)
            after = e;
    }
    printf("  frame energy: before %.4g, lowest in the walk %.4g, last dip at"
           " frame %.0f of %d, after %.4g\n", before, low, last_dip,
           WALK_FRAMES, after);
    check(low < 0.8 * before, "the tap walk dips the output");
    /* The last taps moved are the long loop's; their dips go on round the
     * loop for a while after the walk itself ends. */
    check(last_dip > WALK_FRAMES - 40,
          "the walk goes on to the last taps (17 frames a tap, 19 taps)");
    check(close_to(after, before, 0.01), "the level comes back after the walk");
    apu_reverb_free(r);
}

/* The DSP lays the delay lines out back to back from word 0 (the delay
 * memory's scratch offset) and writes each base into the even words 42..68,
 * where the title reads them back. */
static void test_bases(void)
{
    ApuReverb *r = apu_reverb_new();
    float in[APU_REVERB_FRAME] = { 0 }, o[4][APU_REVERB_FRAME];
    float *out[4] = { o[0], o[1], o[2], o[3] };
    uint32_t want = k_sewer[0];
    int L, ok = 1;

    apu_reverb_write_words(r, 0, k_sewer, 159);
    apu_reverb_frame(r, in, out);
    for (L = 0; L < 14; L++) {
        if (apu_reverb_word(r, 42 + 2 * L) != want) ok = 0;
        want += (k_sewer[43 + 2 * L] & 0xFFFFFF) + 1;
    }
    check(ok, "line bases are written back after set-up");
    check(apu_reverb_word(r, 4) & 1, "flag bit 0 is set after set-up");
    apu_reverb_free(r);
}

int main(void)
{
    test_bases();
    test_signature();
    test_not_loaded();
    test_sewer(4);
    test_sewer(2);
    test_param_change();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    puts("all apu_reverb checks passed");
    return 0;
}
