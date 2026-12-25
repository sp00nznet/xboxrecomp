/*
 * net_pace.c - see net_pace.h.
 */
#include "net_pace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hist_bin(int32_t us)
{
    if (us < 0)
        us = 0;
    if (us < 100000)
        return us / 100;
    us = 1000 + (us - 100000) / 1000;
    return us >= NET_PACE_HBINS ? NET_PACE_HBINS - 1 : us;
}

/* The bin's middle, in us. */
static int32_t bin_us(int b)
{
    if (b < 1000)
        return b * 100 + 50;
    return 100000 + (b - 1000) * 1000 + 500;
}

void net_pace_add(struct net_pace *p, int32_t interval_us, int32_t wait_us, int32_t slack_us)
{
    struct net_pace_sample *s = &p->s[p->total % NET_PACE_RING];

    s->interval_us = interval_us;
    s->wait_us = wait_us;
    s->slack_us = slack_us;
    p->total++;
    p->polls++;
    if (interval_us >= 0) {
        p->hist[hist_bin(interval_us)]++;
        if (interval_us > p->max_interval_us)
            p->max_interval_us = interval_us;
    }
    if (wait_us > 0)
        p->wait_us_total += (uint64_t)wait_us;
    /* Under a millisecond is scheduling, not a wait anyone sees. */
    if (wait_us >= 1000) {
        p->waits++;
        if (wait_us > p->max_wait_us)
            p->max_wait_us = wait_us;
        if (wait_us > 50000)
            p->stall50++;
        if (wait_us > 100000)
            p->stall100++;
        if (wait_us > 250000)
            p->stall250++;
    }
}

void net_pace_restart(struct net_pace *p)
{
    p->win0 = p->total;
}

uint32_t net_pace_window(const struct net_pace *p)
{
    uint32_t n = p->total - p->win0;
    return n > NET_PACE_RING ? NET_PACE_RING : n;
}

static int cmp_i32(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return x < y ? -1 : x > y;
}

/* The last n slacks of the window, sorted, into buf; returns how many. */
static uint32_t last_sorted(const struct net_pace *p, uint32_t n, int32_t *buf)
{
    uint32_t w = net_pace_window(p);
    if (n > w)
        n = w;
    for (uint32_t i = 0; i < n; i++)
        buf[i] = p->s[(p->total - 1 - i) % NET_PACE_RING].slack_us;
    qsort(buf, n, sizeof *buf, cmp_i32);
    return n;
}

int32_t net_pace_slack(const struct net_pace *p, uint32_t n, int *ok)
{
    int32_t buf[NET_PACE_RING];
    int64_t sum = 0;
    uint32_t lo, hi;

    n = last_sorted(p, n, buf);
    if (n < NET_PACE_MIN_N) {
        if (ok)
            *ok = 0;
        return 0;
    }
    lo = n / 4;
    hi = n - n / 4;
    for (uint32_t i = lo; i < hi; i++)
        sum += buf[i];
    if (ok)
        *ok = 1;
    return (int32_t)(sum / (int64_t)(hi - lo));
}

/* The jitter is taken from each slack's distance from the mean of the
 * SYNC_N slacks up to it, not from the slacks themselves: the time sync
 * and a delay step move the slack slowly by design, and counting that
 * as jitter raised the delay, which moved the slack more (the first
 * PC-Deck run went to delay 6 that way). */
int32_t net_pace_spread(const struct net_pace *p, uint32_t n)
{
    int32_t buf[NET_PACE_RING];
    uint32_t w = net_pace_window(p), m = 0;
    int32_t d;

    if (n > w)
        n = w;
    for (uint32_t i = 0; i + NET_PACE_SYNC_N <= n; i++) {
        int64_t sum = 0;
        for (uint32_t k = 0; k < NET_PACE_SYNC_N; k++)
            sum += p->s[(p->total - 1 - i - k) % NET_PACE_RING].slack_us;
        buf[m++] = (int32_t)(p->s[(p->total - 1 - i) % NET_PACE_RING].slack_us -
                             sum / NET_PACE_SYNC_N);
    }
    if (m < NET_PACE_MIN_N)
        return 0;
    qsort(buf, m, sizeof *buf, cmp_i32);
    d = buf[m / 2] - buf[m * 5 / 100];
    return d > 0 ? d : 0;
}

int32_t net_pace_rate_ppm(int32_t slack_me_us, int32_t slack_partner_us)
{
    int64_t e = ((int64_t)slack_partner_us - slack_me_us) / 2;
    int64_t r;

    if (e > -NET_PACE_DEAD_US && e < NET_PACE_DEAD_US)
        return 0;
    r = e;
    if (r > NET_PACE_RATE_MAX)
        r = NET_PACE_RATE_MAX;
    if (r < -NET_PACE_RATE_MAX)
        r = -NET_PACE_RATE_MAX;
    return (int32_t)r;
}

/* The integral learns a lasting speed gap: only the peer that is ahead
 * (e > 0) builds it, and a peer that is behind lets its own go, so the
 * pair cannot drift slower together (both integrals positive: the first
 * PC-Deck run sat at +15% on both and the sound starved). It builds
 * slowly beside the proportional part (its zero at a fifth of the
 * crossover), so the loop, which lags by the slack window and the round
 * trip, does not ring: 10 ms of lasting error adds 0.2% a second. It
 * lets go five times faster, so a partner over a heavy scene is not
 * left waiting for this peer for long after. Its ceiling is
 * NET_PACE_SLOW_MAX: a 5% cap (the sound's rate range) left the PC
 * waiting at a fifth of its polls beside the Deck, and a wait starves
 * the sound just as a slower pace does. */
#define SYNC_KI_DEN 150
#define SYNC_KR_DEN 30

int32_t net_pace_sync_step(struct net_pace_sync *y, int32_t slack_me_us,
                           int32_t slack_partner_us, int hold)
{
    int64_t e = ((int64_t)slack_partner_us - slack_me_us) / 2, r;

    if (!hold && (e <= -NET_PACE_DEAD_US || e >= NET_PACE_DEAD_US)) {
        y->integ += e / (e > 0 ? SYNC_KI_DEN : SYNC_KR_DEN);
        if (y->integ > NET_PACE_SLOW_MAX)
            y->integ = NET_PACE_SLOW_MAX;
        if (y->integ < 0)
            y->integ = 0;
    }
    r = y->integ + (hold ? 0 : net_pace_rate_ppm(slack_me_us, slack_partner_us));
    if (r > NET_PACE_SLOW_MAX)
        r = NET_PACE_SLOW_MAX;
    if (r < -NET_PACE_RATE_MAX)
        r = -NET_PACE_RATE_MAX;
    return (int32_t)r;
}

int net_pace_delay_target(int32_t spread_us, int32_t rtt_us, int32_t poll_us, int floor, int cap)
{
    int64_t need;
    int d;

    if (poll_us < 15000)
        poll_us = 15000;
    if (poll_us > 70000)
        poll_us = 70000;
    if (spread_us < 0)
        spread_us = 0;
    if (rtt_us < 0)
        rtt_us = 0;
    need = (int64_t)spread_us + NET_PACE_MARGIN_US + rtt_us / 2;
    d = (int)((need + poll_us - 1) / poll_us);
    if (d > cap)
        d = cap;
    if (d < floor)
        d = floor;
    return d;
}

int net_pace_delay_step(struct net_pace_delay *h, int target, int unchanged)
{
    if (target > h->d) {
        h->down_n = 0;
        if (++h->up_n >= NET_PACE_UP_POLLS) {
            h->up_n = 0;
            h->d++;
            return 1;
        }
    } else if (target < h->d) {
        h->up_n = 0;
        /* Held past its time, the step waits for a poll that loses nothing. */
        if (h->down_n < NET_PACE_DOWN_POLLS)
            h->down_n++;
        if (h->down_n >= NET_PACE_DOWN_POLLS && unchanged) {
            h->down_n = 0;
            h->d--;
            return -1;
        }
    } else {
        h->up_n = h->down_n = 0;
    }
    return 0;
}

int32_t net_pace_interval_pct(const struct net_pace *p, int pct)
{
    uint64_t n = 0, want, acc = 0;

    for (int b = 0; b < NET_PACE_HBINS; b++)
        n += p->hist[b];
    if (!n)
        return 0;
    want = (n * (uint64_t)pct + 99) / 100;
    if (want < 1)
        want = 1;
    for (int b = 0; b < NET_PACE_HBINS; b++) {
        acc += p->hist[b];
        if (acc >= want)
            return bin_us(b) < p->max_interval_us ? bin_us(b) : p->max_interval_us;
    }
    return p->max_interval_us;
}

int net_pace_summary(const struct net_pace *p, char *out, size_t n)
{
    return snprintf(out, n,
                    "interval p50 %.1f p95 %.1f p99 %.1f max %.0f ms; waits %u (%.1f s), "
                    ">50 ms %u, >100 ms %u, >250 ms %u",
                    net_pace_interval_pct(p, 50) / 1000.0, net_pace_interval_pct(p, 95) / 1000.0,
                    net_pace_interval_pct(p, 99) / 1000.0, p->max_interval_us / 1000.0,
                    p->waits, (double)p->wait_us_total / 1e6, p->stall50, p->stall100,
                    p->stall250);
}
