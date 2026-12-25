/*
 * apu_guard.c - see apu_guard.h.
 */
#include "apu_guard.h"

#include <stdlib.h>

static int clamp16(int32_t v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : v;
}

void apu_guard_feed(struct apu_guard *g, int16_t *s, int frames)
{
    for (int i = 0; i < frames; i++) {
        if (g->dry) {
            int32_t w = g->fade * 32768 / APU_GUARD_FADEIN;
            s[2 * i] = (int16_t)((s[2 * i] * w) >> 15);
            s[2 * i + 1] = (int16_t)((s[2 * i + 1] * w) >> 15);
            if (++g->fade >= APU_GUARD_FADEIN) {
                g->dry = 0;
                g->fade = 0;
            }
        }
        g->hist[g->pos][0] = s[2 * i];
        g->hist[g->pos][1] = s[2 * i + 1];
        g->pos = (g->pos + 1) % APU_GUARD_HIST;
        if (g->n < APU_GUARD_HIST)
            g->n++;
    }
}

/* Frame k of the history, 0 the oldest held. */
static const int16_t *at(const struct apu_guard *g, int k)
{
    return g->hist[(g->pos - g->n + k + 2 * APU_GUARD_HIST) % APU_GUARD_HIST];
}

int apu_guard_tail(struct apu_guard *g, int16_t *out, int max)
{
    const int16_t *last, *prev;
    int start = 0, len, best = -1;
    int64_t best_cost = 0;

    if (g->dry || g->n < APU_GUARD_XFADE * 4 || max <= 0)
        return 0;
    last = at(g, g->n - 1);
    prev = at(g, g->n - 2);
    /* Where in the older half does the signal pass the last sample's
     * value with its slope? Replaying from the frame after that point
     * continues the wave, for a pitched sound to the period. */
    for (int k = 1; k + 1 < g->n / 2; k++) {
        const int16_t *a = at(g, k), *b = at(g, k - 1);
        int64_t c = 0;
        for (int ch = 0; ch < 2; ch++) {
            int64_t dv = (int64_t)a[ch] - last[ch];
            int64_t ds = ((int64_t)a[ch] - b[ch]) - ((int64_t)last[ch] - prev[ch]);
            c += llabs(dv) + 4 * llabs(ds);
        }
        if (best < 0 || c < best_cost) {
            best = k;
            best_cost = c;
        }
    }
    start = best + 1;
    len = g->n - start;
    if (len > APU_GUARD_TAIL)
        len = APU_GUARD_TAIL;
    if (len > max)
        len = max;
    for (int i = 0; i < len; i++) {
        const int16_t *src = at(g, start + i);
        /* Faded to zero over the tail; the first 2 ms crossfade from the
         * last sample held, so even a poor match has no step. */
        int64_t gain = (int64_t)(len - i) * 32768 / len;
        int64_t w = i < APU_GUARD_XFADE ? (int64_t)i * 32768 / APU_GUARD_XFADE : 32768;
        for (int ch = 0; ch < 2; ch++) {
            int64_t v = ((int64_t)last[ch] * (32768 - w) + (int64_t)src[ch] * w) >> 15;
            out[2 * i + ch] = (int16_t)clamp16((int32_t)((v * gain) >> 15));
        }
    }
    g->dry = 1;
    g->fade = 0;
    return len;
}

int apu_guard_starving(int inflight, int buf_frames, int frames)
{
    if (frames <= 0)
        return 0;
    return inflight <= 1 || (int64_t)(inflight - 1) * buf_frames < frames;
}

void apu_guard_ramp_out(int16_t *s, int n, int at, int total)
{
    if (total < 1)
        return;
    for (int i = 0; i < n; i++) {
        int32_t w = (int32_t)((int64_t)(total - 1 - (at + i)) * 32768 / total);
        if (w < 0)
            w = 0;
        s[2 * i] = (int16_t)((s[2 * i] * w) >> 15);
        s[2 * i + 1] = (int16_t)((s[2 * i + 1] * w) >> 15);
    }
}

void apu_guard_faded(struct apu_guard *g)
{
    g->dry = 1;
    g->fade = 0;
}

void apu_guard_ramp_in(int16_t *s, int n, int at, int total)
{
    if (total < 1)
        return;
    for (int i = 0; i < n; i++) {
        int32_t w = (int32_t)((int64_t)(at + i) * 32768 / total);
        s[2 * i] = (int16_t)((s[2 * i] * w) >> 15);
        s[2 * i + 1] = (int16_t)((s[2 * i + 1] * w) >> 15);
    }
}
