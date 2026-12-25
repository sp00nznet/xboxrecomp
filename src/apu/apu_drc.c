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
