/*
 * apu_stretch.c - see apu_stretch.h.
 */
#include "apu_stretch.h"

#include <math.h>
#include <string.h>

/* A sequence that continues the last one exactly is kept unless another
 * start matches this much better (normalized correlation, 1 = the same
 * wave): a splice is the only place the stretch can be heard. */
#define CONTINUE_BIAS   0.02
#define COARSE          4           /* the search's first pass, every 4th frame */

void apu_stretch_reset(struct apu_stretch *s)
{
    memset(s, 0, sizeof *s);
    s->tempo = 1.0;
}

void apu_stretch_set_tempo(struct apu_stretch *s, double tempo)
{
    if (tempo < APU_STRETCH_MIN)
        tempo = APU_STRETCH_MIN;
    if (tempo > APU_STRETCH_MAX)
        tempo = APU_STRETCH_MAX;
    s->tempo = tempo;
}

int apu_stretch_put(struct apu_stretch *s, const int16_t *in, int frames)
{
    int room = APU_STRETCH_CAP - s->n;
    if (frames > room)
        frames = room;
    for (int i = 0; i < frames; i++) {
        s->in[s->n + i][0] = in[2 * i];
        s->in[s->n + i][1] = in[2 * i + 1];
    }
    s->n += frames;
    return frames;
}

/* How well the input at `at` continues the held crossfade (mid): the
 * normalized correlation over the overlap. */
static double match(const struct apu_stretch *s, int at)
{
    double xy = 0.0, xx = 0.0, mm = 0.0;
    for (int i = 0; i < APU_STRETCH_OVL; i++) {
        for (int ch = 0; ch < 2; ch++) {
            double m = s->mid[i][ch], x = s->in[at + i][ch];
            xy += m * x;
            xx += x * x;
            mm += m * m;
        }
    }
    /* Silence on either side matches anything equally; the floor keeps
     * the division finite and steers it to the continuation. */
    return xy / sqrt((xx + 1.0) * (mm + 1.0));
}

static int16_t to16(float v)
{
    long r = lrintf(v);
    return (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
}

/* One sequence into out[]: SEQ - OVL frames. */
static void step(struct apu_stretch *s)
{
    int base = (int)s->pos, best = 0, cont = s->next - APU_STRETCH_OVL - base, k;
    double best_c = -2.0;
    const float (*x)[2];

    /* At tempo 1 the sequence that continues the last one is the input
     * itself: no search, so the identity does not hang on a correlation
     * (a quiet overlap against a loud, similar candidate) and costs
     * nothing at the common tempo. */
    if (s->tempo == 1.0 && cont >= 0 && cont < APU_STRETCH_SEEK) {
        best = cont;
        goto splice;
    }
    for (k = 0; k < APU_STRETCH_SEEK; k += COARSE) {
        double c = match(s, base + k);
        if (c > best_c) {
            best_c = c;
            best = k;
        }
    }
    {
        int lo = best - COARSE + 1, hi = best + COARSE - 1;
        if (lo < 0)
            lo = 0;
        if (hi > APU_STRETCH_SEEK - 1)
            hi = APU_STRETCH_SEEK - 1;
        for (k = lo; k <= hi; k++) {
            double c;
            if (k == best)
                continue;
            c = match(s, base + k);
            if (c > best_c) {
                best_c = c;
                best = k;
            }
        }
    }
    if (cont >= 0 && cont < APU_STRETCH_SEEK) {
        if (cont != best && match(s, base + cont) >= best_c - CONTINUE_BIAS)
            best = cont;
    }
    if (best != cont)
        s->splices++;

splice:
    x = (const float (*)[2])s->in[base + best];
    for (int i = 0; i < APU_STRETCH_OVL; i++) {
        float w = (i + 0.5f) / APU_STRETCH_OVL;
        for (int ch = 0; ch < 2; ch++)
            s->out[i][ch] = to16(s->mid[i][ch] * (1.0f - w) + x[i][ch] * w);
    }
    for (int i = APU_STRETCH_OVL; i < APU_STRETCH_SEQ - APU_STRETCH_OVL; i++) {
        s->out[i][0] = to16(x[i][0]);
        s->out[i][1] = to16(x[i][1]);
    }
    memcpy(s->mid, x[APU_STRETCH_SEQ - APU_STRETCH_OVL], sizeof s->mid);
    s->next = base + best + APU_STRETCH_SEQ;
    s->pos += s->tempo * (APU_STRETCH_SEQ - APU_STRETCH_OVL);
    s->out_n = APU_STRETCH_SEQ - APU_STRETCH_OVL;
    s->out_at = 0;

    /* Keep in[] from the next nominal start on. */
    {
        int drop = (int)s->pos;
        if (drop > APU_STRETCH_CAP / 4) {
            memmove(s->in, s->in[drop], (size_t)(s->n - drop) * sizeof s->in[0]);
            s->n -= drop;
            s->pos -= drop;
            s->next -= drop;
        }
    }
}

int apu_stretch_get(struct apu_stretch *s, int16_t *out, int max)
{
    int done = 0;

    while (done < max) {
        int n;
        if (s->out_at >= s->out_n) {
            if (!s->primed) {
                if (s->n < APU_STRETCH_OVL)
                    break;
                /* The first sequence crossfades from the input's own start,
                 * so it continues it exactly. */
                memcpy(s->mid, s->in, sizeof s->mid);
                s->next = APU_STRETCH_OVL;
                s->pos = 0.0;
                s->primed = 1;
            }
            if ((int)s->pos + APU_STRETCH_SEEK + APU_STRETCH_SEQ > s->n)
                break;
            step(s);
        }
        n = s->out_n - s->out_at;
        if (n > max - done)
            n = max - done;
        memcpy(out + 2 * done, s->out[s->out_at], (size_t)n * sizeof s->out[0]);
        s->out_at += n;
        done += n;
    }
    return done;
}

int apu_stretch_pending(const struct apu_stretch *s)
{
    int in = s->n - (int)s->pos;
    return (in > 0 ? in : 0) + (s->out_n - s->out_at);
}

int apu_stretch_flush(struct apu_stretch *s, int16_t *out, int max)
{
    int done = apu_stretch_get(s, out, max), from;

    if (s->primed) {
        for (int i = 0; i < APU_STRETCH_OVL && done < max; i++, done++) {
            out[2 * done] = to16(s->mid[i][0]);
            out[2 * done + 1] = to16(s->mid[i][1]);
        }
        /* The input after the crossfade; a tempo over 1 may have moved
         * the nominal start past it. */
        from = s->next > (int)s->pos ? s->next : (int)s->pos;
        for (int i = from; i < s->n && done < max; i++, done++) {
            out[2 * done] = to16(s->in[i][0]);
            out[2 * done + 1] = to16(s->in[i][1]);
        }
    }
    apu_stretch_reset(s);
    return done;
}
