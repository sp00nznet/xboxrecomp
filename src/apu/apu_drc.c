/*
 * apu_drc.c - see apu_drc.h.
 */
#include "apu_drc.h"

#include <string.h>

/* The level's EMA over 64 periods (0.34 s): a device pulls in 512-frame
 * blocks, so the raw level saws by a block. The gain puts a 5% rate gap
 * at a third of the target below it; the ratio's own EMA over 16 periods
 * keeps the steps under what a resampler makes audible. */
#define DRC_Q_ALPHA     (1.0 / 64.0)
#define DRC_GAIN        0.15
#define DRC_R_ALPHA     (1.0 / 16.0)

double apu_drc_step(struct apu_drc *d, int queued, int target)
{
    double err, want;

    if (target < 1)
        target = 1;
    if (!d->init) {
        d->q = queued;
        d->ratio = 1.0;
        d->init = 1;
    }
    d->q += ((double)queued - d->q) * DRC_Q_ALPHA;
    err = (d->q - target) / target;
    want = 1.0 + DRC_GAIN * err;
    if (want > 1.0 + APU_DRC_MAX)
        want = 1.0 + APU_DRC_MAX;
    if (want < 1.0 - APU_DRC_MAX)
        want = 1.0 - APU_DRC_MAX;
    d->ratio += (want - d->ratio) * DRC_R_ALPHA;
    return d->ratio;
}

/* The input rate: frames per wall second over the last five 100 ms
 * windows (a vblank step brings 800 frames at once, six of them a
 * window). A heavy frame's stall and the burst after it cancel within the
 * span; a lasting change shows within about 300 ms. A stall over
 * TEMPO_GAP_US holds the rate for TEMPO_HOLD_US (below). Where a window
 * starts against the steps leaves the rate about 0.3% noisy, so it feeds
 * forward only once it is clearly off 48 kHz (TEMPO_FF_ON, until it is
 * back within TEMPO_FF_OFF): a game slowed to 70% then plays at 0.7 at
 * once, and one at its speed plays at exactly 1. On top, a PI on the
 * level's EMA: the integral (near the target only) learns a host's
 * lasting drift or a bias in the fed-forward rate, up to 10%; the
 * proportional part brings the level back after a wait or a burst. A
 * tempo within TEMPO_DEAD of 1 is 1. */
#define TEMPO_WIN_US    100000
#define TEMPO_WINS      5
#define TEMPO_FF_ON     0.01
#define TEMPO_FF_OFF    0.005
#define TEMPO_Q_ALPHA   (1.0 / 32.0)
#define TEMPO_KI        0.0005
#define TEMPO_I_MAX     0.1
#define TEMPO_DEAD      0.003
#define TEMPO_GAP_US    100000
#define TEMPO_HOLD_US   1000000
#define TEMPO_I_BAND    0.5

double apu_drc_tempo(struct apu_drc *d, int queued, int target, int frames_in, int64_t now_us)
{
    double err, want, off;

    if (target < 1)
        target = 1;
    if (!d->init) {
        d->q = queued;
        d->ratio = 1.0;
        d->rate = 48000.0;
        for (int i = 0; i < TEMPO_WINS; i++) {
            d->wins[i] = 4800.0;
            d->win_len[i] = TEMPO_WIN_US;
        }
        d->tempo = 1.0;
        d->win_us = now_us;
        d->win_frames = 0;
        d->last_us = now_us;
        d->init = 1;
    }
    /* A stall (a load, a wait for the partner) and the catch-up after it
     * are not the game's speed: the gap would read as a slow game, then
     * the burst as a fast one, each for the next 0.5 s, and the tempo
     * would follow both into an empty queue or the ceiling.
     * The rate keeps its value from before the stall until
     * the catch-up is over; the level's control plays the burst out. */
    if (now_us - d->last_us > TEMPO_GAP_US)
        d->hold_us = now_us + TEMPO_HOLD_US;
    d->last_us = now_us;
    if (now_us < d->hold_us) {
        d->win_us = now_us;
        d->win_frames = 0;
        frames_in = 0;
    }
    d->win_frames += frames_in;
    if (now_us - d->win_us >= TEMPO_WIN_US) {
        double frames = 0.0, us = 0.0;
        d->wins[d->win_at % TEMPO_WINS] = d->win_frames;
        d->win_len[d->win_at % TEMPO_WINS] = (double)(now_us - d->win_us);
        d->win_at++;
        for (int i = 0; i < TEMPO_WINS; i++) {
            frames += d->wins[i];
            us += d->win_len[i];
        }
        d->rate = frames * 1e6 / us;
        d->win_us = now_us;
        d->win_frames = 0;
    }
    off = d->rate / 48000.0 - 1.0;
    if (off > TEMPO_FF_ON || off < -TEMPO_FF_ON)
        d->ff = 1;
    else if (off < TEMPO_FF_OFF && off > -TEMPO_FF_OFF)
        d->ff = 0;
    d->q += ((double)queued - d->q) * TEMPO_Q_ALPHA;
    err = (d->q - target) / target;
    /* It grows only near the target: the empty queue after a stall and
     * the full one after its catch-up are the proportional part's, and
     * would wind it up for seconds after. It always shrinks back: held
     * only near the target, a part wound under the target during a
     * refill stayed while the queue sat at the ceiling above it, the
     * tempo 10% short. */
    if ((err < TEMPO_I_BAND && err > -TEMPO_I_BAND) || err * d->integ < 0)
        d->integ += TEMPO_KI * err;
    if (d->integ > TEMPO_I_MAX)
        d->integ = TEMPO_I_MAX;
    if (d->integ < -TEMPO_I_MAX)
        d->integ = -TEMPO_I_MAX;
    /* Below the target the device is closer to running dry than above it
     * to the ceiling: steer four times harder there. */
    want = (d->ff ? d->rate / 48000.0 : 1.0) + d->integ
         + (err < 0 ? 4 * APU_DRC_TEMPO_GAIN : APU_DRC_TEMPO_GAIN) * err;
    if (want < 0.5)
        want = 0.5;
    if (want > 1.5)
        want = 1.5;
    if (want > 1.0 - TEMPO_DEAD && want < 1.0 + TEMPO_DEAD)
        want = 1.0;
    d->tempo = want;
    return d->tempo;
}

int apu_drc_target(struct apu_drc *d, int base, unsigned starves, int frames)
{
    if (starves != d->starves) {
        d->starves = starves;
        d->calm = 0;
        d->extra += APU_DRC_STEP;
        if (d->extra > APU_DRC_EXTRA_MAX)
            d->extra = APU_DRC_EXTRA_MAX;
    } else if (frames > 0) {
        d->calm += frames;
        if (d->calm >= APU_DRC_CALM) {
            d->calm = 0;
            d->extra -= APU_DRC_STEP;
            if (d->extra < 0)
                d->extra = 0;
        }
    }
    return base + d->extra;
}

int apu_drc_follow(struct apu_drc *d, int *seen, int session, unsigned starves)
{
    if (session == *seen)
        return 0;
    *seen = session;
    memset(d, 0, sizeof *d);
    d->starves = starves;
    return 1;
}

int apu_drc_ceiling(struct apu_drc *d, int queued, int target, int cap)
{
    int ceil = target + APU_DRC_CEIL_OVER, resume;

    if (cap > 0 && ceil > cap)
        ceil = cap;
    resume = target + (ceil - target) / 3;
    if (resume >= ceil)             /* a ring smaller than the target */
        resume = ceil * 3 / 4;
    if (d->dropping) {
        if (queued > resume)
            return APU_DRC_DROP;
        d->dropping = 0;
        return APU_DRC_KEEP;
    }
    if (queued > ceil) {
        d->dropping = 1;
        return APU_DRC_FADE_OUT;
    }
    return APU_DRC_KEEP;
}
