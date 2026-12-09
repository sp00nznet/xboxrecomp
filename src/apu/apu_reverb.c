/*
 * I3DL2 reverb of the XDK DirectSound effects image, as a host-side model.
 * See apu_reverb.h for what this is and where its parameters come from.
 *
 * Signal flow, per APU frame (32 samples in, 16 at the inner 24 kHz rate):
 *
 *   in   = one-pole(bin10 * 0.5) at 48 kHz, then every other sample
 *   T[k] = 16 samples read from tap k (31 taps on 14 delay lines)
 *   reflections   T1..T4 += T0;  T1..T4 += T21..T24 * comb gain
 *                 (lines 4..7 hold T1..T4: four short combs)
 *   short reverb  T25..T28 += pairs of the eight taps T5..T12 * gain
 *   long reverb   T9  = T14+T15+T17+T20,  T10 = T13+T16+T18+T19
 *                 T11 = (T9+T10) * cross;  T9,T10 *= in gain
 *                 T9 += T29, T10 += T30 (lines 12, 13 read back)
 *                 T29,T30 = copies;  T9,T10 = one-pole (decay per pass)
 *   chain         T14, T16, T18 = one-pole  (feed lines 1, 2, 3)
 *   matrix        T5..T8 = 4x4 Toeplitz(T25..T28) + T11, then one-pole
 *   output        ch c = 128 * (T[1+c]*g[c] + T[25+c]*g4 + T29|T30 * g5/2)
 *                 (2 channels: L = T1,T2,T25,T26,T29; R = T3,T4,T27,T28,T30)
 *                 each sample repeated twice, added to bins 6..9
 *   write         line 0 <- in, 1..3 <- T14 T16 T18, 4..11 <- T1..T8,
 *                 12, 13 <- T9, T10
 *
 * Stores saturate to [-1, 1] as the DSP's do. A tap reads (write position -
 * delay) rounded down to 4 samples, wrapped by the line length. Lines and
 * taps advance 16 samples a frame.
 *
 * SPDX-License-Identifier: MIT
 */
#include "apu_reverb.h"

#include <stdlib.h>
#include <string.h>

#define IN_N    APU_REVERB_FRAME
#define N       (APU_REVERB_FRAME / 2)      /* inner block, 24 kHz */
#define NTAPS   31
#define NLINES  14
#define NW      APU_REVERB_WORDS
#define MAX_DELAY_SAMPLES (4u << 20)       /* sanity cap: 16 MB of floats */

/* State word indices (word N = X:0x80+N). */
enum {
    W_FLAGS = 4,           /* bit 0 initialised, bit 2 parameters changed */
    W_LINES = 42,          /* 14 x (base, length-1), bytes */
    W_REFL_TAP = 70,       /* 5 tap delays on line 0, bytes */
    W_SHORT_DELAY = 75,    /* added to W_SHORT_OFFS */
    W_CHAIN_TAP = 76,      /* 2 taps each on lines 0..3 */
    W_COMB_TAP = 84,       /* 1 tap each on lines 4..7 */
    W_LONG_TAP = 88,       /* lines 12, 13 */
    W_SHORT_GAIN = 89,     /* 8 */
    W_LONG_IN = 97,
    W_CROSS = 98,
    W_OUT_GAIN = 99,       /* 6: 4 reflections, short reverb, long reverb */
    W_CHANNELS = 105,
    W_LP_IN = 106,         /* one-pole: state, feedback, gain */
    W_LP_CHAIN = 109,      /* 3 one-poles */
    W_LP_MATRIX = 118,     /* 4 one-poles */
    W_LP_LONG = 130,       /* 2 one-poles */
    W_MATRIX = 136,        /* 7 */
    W_COMB_GAIN = 143,     /* 4 */
    W_SHORT_OFFS = 147,    /* 8 */
    W_MATRIX_LEN = 155,    /* 4 read delays of lines 8..11 */
    W_LOADED_MIN = 159     /* a write reaching this far is a full block */
};

/* The program ramps its output gains and moves its taps one at a time when
 * the parameters change. These hold that state (the DSP's words 504..526). */
#define RAMP_FRAMES   0x150
#define RAMP_KEEP     0.9709885f           /* 0x7C49BA */
#define FADE_STEP     (1.0f / 128.0f)

struct ApuReverb {
    uint32_t w[NW];
    float f[NW];             /* w as fractions; one-pole states live here */
    int loaded;

    /* delay memory */
    float *mem;
    unsigned mem_size;
    unsigned base[NLINES], len[NLINES];  /* samples */
    unsigned wp[NLINES];                 /* write position, samples */
    unsigned rp[NTAPS];                  /* read position, samples */

    float g[6];              /* live output gains (ramped) */
    int ramp;                /* frames into the ramp, -1 idle */

    uint32_t fade_bits;      /* one bit per step, 0 idle */
    int fade_pos;            /* samples into the current tap's fade */
    int fade_tap;            /* tap being moved */
    float fade_gain, fade_inc;

    float T[NTAPS][N];

    double in_sq, out_sq;    /* level meter, see apu_reverb_take_levels */
    unsigned meter_frames;
};

static float frac24(uint32_t w)
{
    int32_t s = (int32_t)(w << 8) >> 8;
    return (float)s * (1.0f / 8388608.0f);
}

static int32_t int24(uint32_t w)
{
    return (int32_t)(w << 8) >> 8;
}

static float sat(float x)
{
    return x > 1.0f ? 1.0f : (x < -1.0f ? -1.0f : x);
}

/* ── signature ──────────────────────────────────────────────────────────── */

#define CODE_FNV1A 0x9DAC0CD8u

int apu_reverb_code_matches(const uint32_t *code, unsigned nwords)
{
    uint32_t h = 0x811C9DC5u;
    unsigned i;
    if (!code || nwords < APU_REVERB_CODE_WORDS)
        return 0;
    for (i = 0; i < APU_REVERB_CODE_WORDS; i++) {
        uint32_t v = code[i] & 0xFFFFFF;
        h = (h ^ (v & 0xFF)) * 0x01000193u;
        h = (h ^ ((v >> 8) & 0xFF)) * 0x01000193u;
        h = (h ^ (v >> 16)) * 0x01000193u;
    }
    return h == CODE_FNV1A;
}

/* ── state ──────────────────────────────────────────────────────────────── */

ApuReverb *apu_reverb_new(void)
{
    return (ApuReverb *)calloc(1, sizeof(ApuReverb));
}

void apu_reverb_free(ApuReverb *r)
{
    if (!r)
        return;
    free(r->mem);
    free(r);
}

void apu_reverb_write_words(ApuReverb *r, unsigned first,
                            const uint32_t *words, unsigned n)
{
    unsigned i;
    for (i = 0; i < n && first + i < NW; i++) {
        r->w[first + i] = words[i] & 0xFFFFFF;
        r->f[first + i] = frac24(words[i]);
    }
    if (first == 0 && n >= W_LOADED_MIN)
        r->loaded = 1;
}

int apu_reverb_loaded(const ApuReverb *r)
{
    return r && r->loaded;
}

uint32_t apu_reverb_word(const ApuReverb *r, unsigned n)
{
    return (r && n < NW) ? r->w[n] : 0;
}

void apu_reverb_gains(const ApuReverb *r, float *reflections, float *reverb)
{
    float a = 0.0f, b = 0.0f;
    int k;
    for (k = 0; k < 4; k++) {
        float g = 128.0f * r->f[W_OUT_GAIN + k];
        if (g < 0) g = -g;
        if (g > a) a = g;
    }
    for (k = 4; k < 6; k++) {
        float g = 128.0f * r->f[W_OUT_GAIN + k];
        if (g < 0) g = -g;
        if (g > b) b = g;
    }
    *reflections = a;
    *reverb = b;
}

void apu_reverb_take_levels(ApuReverb *r, double *in_sq, double *out_sq,
                            unsigned *frames)
{
    *in_sq = r->in_sq;
    *out_sq = r->out_sq;
    *frames = r->meter_frames;
    r->in_sq = r->out_sq = 0.0;
    r->meter_frames = 0;
}

/* Tap k: its line and its delay in bytes, from the current words. */
static unsigned tap_line(int k)
{
    if (k <= 12) return 0;
    if (k <= 20) return (unsigned)(k - 13) / 2;
    if (k <= 24) return 4 + (unsigned)(k - 21);
    if (k <= 28) return 8 + (unsigned)(k - 25);
    return 12 + (unsigned)(k - 29);
}

static int32_t tap_delay(const ApuReverb *r, int k)
{
    const uint32_t *w = r->w;
    if (k <= 4)  return int24(w[W_REFL_TAP + k]);
    if (k <= 12) return int24(w[W_SHORT_DELAY]) + int24(w[W_SHORT_OFFS + k - 5]);
    if (k <= 20) return int24(w[W_CHAIN_TAP + k - 13]);
    if (k <= 24) return int24(w[W_COMB_TAP + k - 21]);
    if (k <= 28) return int24(w[W_MATRIX_LEN + k - 25]);
    return int24(w[W_LONG_TAP]);
}

/* Read position = (write position - delay) rounded down to 16 bytes, then
 * wrapped into the line: a delay longer than the line wraps. */
static void set_read(ApuReverb *r, int k, int32_t delay)
{
    unsigned L = tap_line(k);
    int64_t len = (int64_t)r->len[L] * 4;
    int64_t b = (int64_t)r->wp[L] * 4 - delay;
    b &= ~(int64_t)15;
    if (len <= 0) { r->rp[k] = 0; return; }
    while (b < 0) b += len;
    while (b >= len) b -= len;
    r->rp[k] = (unsigned)(b / 4);
}

/* Flag bit 0 clear: lay out the lines, reset write positions, place every
 * tap, take the output gains as they are. Returns 0 if the layout is unusable. */
static int reverb_init(ApuReverb *r)
{
    unsigned total = 0, L;
    uint32_t scratch = r->w[0];          /* where the delay memory starts */
    int k;
    for (L = 0; L < NLINES; L++) {
        uint32_t bytes = (r->w[W_LINES + 2 * L + 1] & 0xFFFFFF) + 1;
        /* The DSP writes each line's base back into its state, where the
         * title reads it (apu_reverb_word). */
        r->w[W_LINES + 2 * L] = scratch & 0xFFFFFF;
        r->f[W_LINES + 2 * L] = frac24(scratch);
        scratch += bytes;
        r->len[L] = bytes / 4;
        r->base[L] = total;
        r->wp[L] = 0;
        total += r->len[L];
        if (!r->len[L] || total > MAX_DELAY_SAMPLES)
            return 0;
    }
    if (total != r->mem_size) {
        float *m = (float *)calloc(total, sizeof(float));
        if (!m)
            return 0;
        free(r->mem);
        r->mem = m;
        r->mem_size = total;
    }
    /* The DSP does not clear the delay memory on a re-init; neither do we. */
    for (k = 0; k < NTAPS; k++)
        set_read(r, k, tap_delay(r, k));
    for (k = 0; k < 6; k++)
        r->g[k] = r->f[W_OUT_GAIN + k];
    r->ramp = -1;
    r->fade_bits = 0;
    r->fade_pos = 0;
    return 1;
}

/* Flag bit 2: start the gain ramp and the tap mover; the chain and matrix
 * taps move at once. */
static void reverb_params_changed(ApuReverb *r)
{
    int k;
    r->ramp = 0;
    r->fade_bits = 1;
    r->fade_pos = 0;
    for (k = 13; k <= 20; k++)
        set_read(r, k, tap_delay(r, k));
    for (k = 25; k <= 28; k++)
        set_read(r, k, tap_delay(r, k));
}

static void ramp_gains(ApuReverb *r)
{
    int k;
    if (r->ramp < 0)
        return;
    if (r->ramp == RAMP_FRAMES) {
        for (k = 0; k < 6; k++)
            r->g[k] = r->f[W_OUT_GAIN + k];
        r->ramp = -1;
        return;
    }
    r->ramp++;
    for (k = 0; k < 6; k++) {
        float t = r->f[W_OUT_GAIN + k];
        r->g[k] = t + (r->g[k] - t) * RAMP_KEEP;
    }
}

/* Moves taps 0..12, 21..24, 29, 30 one at a time: fade the tap out over 128
 * samples, move it, fade it back in over 128, one frame at full level. A
 * group starts on its bit (0 reflections, 5 short reverb, 13 combs, 17 long
 * reverb); bit 19 ends the walk and stops the gain ramp where it is. */
static void move_taps(ApuReverb *r)
{
    int j;
    float *t;
    if (!r->fade_bits)
        return;
    if (r->fade_pos == 0) {
        uint32_t b = r->fade_bits;
        if (b & (1u << 0))       { r->fade_tap = 0; }
        else if (b & (1u << 5))  { r->fade_tap = 5; }
        else if (b & (1u << 13)) { r->fade_tap = 21; }
        else if (b & (1u << 17)) { r->fade_tap = 29; }
        else if (b & (1u << 19)) {
            r->ramp = -1;
            r->fade_bits = 0;
            return;
        } else {
            r->fade_tap++;
        }
        r->fade_inc = -FADE_STEP;
        r->fade_gain = 127.0f / 128.0f;
    } else if (r->fade_pos == 0x80) {
        /* Set in the middle of a frame: the next read must land at the
         * delay, hence never closer than one block. */
        int32_t d = tap_delay(r, r->fade_tap);
        set_read(r, r->fade_tap, d < 64 ? 64 : d);
        r->fade_inc = FADE_STEP;
    } else if (r->fade_pos == 0x100) {
        r->fade_pos = 0;
        r->fade_bits <<= 1;
        return;
    }
    t = r->T[r->fade_tap];
    for (j = 0; j < N; j++) {
        t[j] = sat(t[j] * r->fade_gain);
        r->fade_gain += r->fade_inc;
    }
    r->fade_pos += N;
}

static void one_pole(ApuReverb *r, unsigned wi, float *x, int n)
{
    float s = r->f[wi], fb = r->f[wi + 1], g = r->f[wi + 2];
    int j;
    for (j = 0; j < n; j++) {
        s = sat(s * fb + x[j] * g);
        x[j] = s;
    }
    r->f[wi] = s;
}

/* dst += src * g, saturating */
static void mac16(float *dst, const float *src, float g)
{
    int j;
    for (j = 0; j < N; j++)
        dst[j] = sat(dst[j] + src[j] * g);
}

static void add16(float *dst, const float *src)
{
    int j;
    for (j = 0; j < N; j++)
        dst[j] = sat(dst[j] + src[j]);
}

void apu_reverb_frame(ApuReverb *r, const float *in, float *const out[4])
{
    float x[IN_N], y[APU_REVERB_OUT_CHANNELS][N];
    float (*T)[N];
    const float *f;
    unsigned L;
    int j, k, i, c, nch;

    if (!r || !r->loaded)
        return;
    if (!(r->w[W_FLAGS] & 1)) {
        if (!reverb_init(r)) {
            r->loaded = 0;              /* unusable layout: stay silent */
            return;
        }
        r->w[W_FLAGS] |= 1;
    }
    if (r->w[W_FLAGS] & 4) {
        r->w[W_FLAGS] &= ~4u;
        reverb_params_changed(r);
    }
    T = r->T;
    f = r->f;

    /* read taps */
    for (k = 0; k < NTAPS; k++) {
        L = tap_line(k);
        for (j = 0; j < N; j++)
            T[k][j] = r->mem[r->base[L] + (r->rp[k] + j) % r->len[L]];
    }

    /* input: half level, Room HF one-pole at 48 kHz, drop every other sample */
    for (j = 0; j < IN_N; j++)
        x[j] = sat(in[j] * 0.5f);
    one_pole(r, W_LP_IN, x, IN_N);
    for (j = 0; j < N; j++)
        x[j] = x[2 * j];

    ramp_gains(r);
    move_taps(r);

    /* reflections and combs */
    for (i = 0; i < 4; i++)
        add16(T[1 + i], T[0]);
    for (i = 0; i < 4; i++)
        mac16(T[1 + i], T[21 + i], f[W_COMB_GAIN + i]);

    /* short reverb: pairs of the eight input taps into the matrix reads */
    for (i = 0; i < 4; i++) {
        mac16(T[25 + i], T[5 + 2 * i], f[W_SHORT_GAIN + 2 * i]);
        mac16(T[25 + i], T[6 + 2 * i], f[W_SHORT_GAIN + 2 * i + 1]);
    }

    /* long reverb */
    for (j = 0; j < N; j++) {
        T[9][j] = sat(T[14][j] + T[15][j]);
        T[10][j] = sat(T[13][j] + T[16][j]);
    }
    add16(T[9], T[17]);
    add16(T[10], T[18]);
    add16(T[9], T[20]);
    add16(T[10], T[19]);
    for (j = 0; j < N; j++) {
        T[11][j] = sat(T[9][j] + T[10][j]);
        T[11][j] = sat(T[11][j] * f[W_CROSS]);
        T[9][j] = sat(T[9][j] * f[W_LONG_IN]);
        T[10][j] = sat(T[10][j] * f[W_LONG_IN]);
    }
    add16(T[9], T[29]);
    add16(T[10], T[30]);
    memcpy(T[29], T[9], sizeof T[9]);
    memcpy(T[30], T[10], sizeof T[10]);
    one_pole(r, W_LP_LONG, T[9], N);
    one_pole(r, W_LP_LONG + 3, T[10], N);

    /* chain feeding lines 1..3 */
    one_pole(r, W_LP_CHAIN, T[14], N);
    one_pole(r, W_LP_CHAIN + 3, T[16], N);
    one_pole(r, W_LP_CHAIN + 6, T[18], N);

    /* 4x4 Toeplitz matrix over lines 8..11 */
    for (i = 0; i < 4; i++) {
        for (j = 0; j < N; j++) {
            float a = 0.0f;
            for (k = 0; k < 4; k++)
                a += T[25 + k][j] * f[W_MATRIX + 3 - i + k];
            y[i][j] = sat(a);
        }
    }
    for (i = 0; i < 4; i++) {
        memcpy(T[5 + i], y[i], sizeof y[i]);
        add16(T[5 + i], T[11]);
        one_pole(r, W_LP_MATRIX + 3 * i, T[5 + i], N);
    }

    memcpy(T[0], x, sizeof T[0]);

    /* output stage */
    nch = (r->w[W_CHANNELS] & 0xFFFFFF) == 4 ? 4 : 2;
    if (nch == 4) {
        for (c = 0; c < 4; c++) {
            const float *lng = c < 2 ? T[29] : T[30];
            for (j = 0; j < N; j++)
                y[c][j] = sat(128.0f * (T[1 + c][j] * r->g[c] +
                                        T[25 + c][j] * r->g[4] +
                                        lng[j] * (r->g[5] * 0.5f)));
        }
    } else {
        for (c = 0; c < 2; c++) {
            for (j = 0; j < N; j++)
                y[c][j] = sat(128.0f * (T[1 + 2 * c][j] * r->g[2 * c] +
                                        T[2 + 2 * c][j] * r->g[2 * c + 1] +
                                        (T[25 + 2 * c][j] + T[26 + 2 * c][j]) * r->g[4] +
                                        T[29 + c][j] * r->g[5]));
        }
    }
    for (c = 0; c < nch; c++) {
        float *o = out[c];
        for (j = 0; j < N; j++)
            r->out_sq += 2.0 * (double)y[c][j] * y[c][j];
        if (!o)
            continue;
        for (j = 0; j < N; j++) {
            o[2 * j] += y[c][j];
            o[2 * j + 1] += y[c][j];
        }
    }
    for (j = 0; j < IN_N; j++)
        r->in_sq += (double)in[j] * in[j];
    r->meter_frames++;

    /* write lines, advance */
    {
        static const unsigned char src[NLINES] = {
            0, 14, 16, 18, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10
        };
        for (L = 0; L < NLINES; L++) {
            for (j = 0; j < N; j++)
                r->mem[r->base[L] + (r->wp[L] + j) % r->len[L]] = T[src[L]][j];
            r->wp[L] = (r->wp[L] + N) % r->len[L];
        }
        for (k = 0; k < NTAPS; k++)
            r->rp[k] = (r->rp[k] + N) % r->len[tap_line(k)];
    }
}
