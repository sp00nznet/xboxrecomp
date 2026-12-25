/*
 * net_pace.h - the timing of a netplay session's polls: what each poll
 * cost, how long it waited and how early the partner's input came, and the
 * two decisions taken from that (openspec coop-pacing, in the BLiNX 2
 * repo):
 *
 *   - the det pacer's rate (time sync): the peer with less slack than its
 *     partner is ahead, and slows; the other speeds up; both by at most
 *     NET_PACE_RATE_MAX ppm;
 *   - the input delay of this peer's own inputs, from the round trip and
 *     the larger slack spread of the two peers, with hysteresis.
 *
 * Slack is the time between the partner's input for a poll arriving and
 * the poll asking for it: positive when it was early, minus the wait when
 * the poll blocked. At balance both peers hold the same slack (D3).
 *
 * Pure: no clock, no sockets, no threads. The session feeds it one sample
 * per poll; the ctest feeds it made-up ones.
 */
#ifndef XBOX_NET_PACE_H
#define XBOX_NET_PACE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NET_PACE_RING        512    /* samples kept: the spread's 300 and more */
#define NET_PACE_SYNC_N      12     /* polls in the slack's trimmed mean: short, so
                                     * the time sync's loop lags little (D3) */
#define NET_PACE_SPREAD_N    300    /* polls in the spread (10 s at 30 fps) */
#define NET_PACE_MIN_N       10     /* samples before a slack counts */
#define NET_PACE_RATE_MAX    50000  /* ppm: 5% faster than 60 Hz at most */
#define NET_PACE_SLOW_MAX    250000 /* ppm: 25% slower at most: a partner
                                     * that cannot hold the speed is matched
                                     * evenly rather than waited for at every
                                     * other poll; the sound runs short
                                     * either way, the frames do not */
#define NET_PACE_DEAD_US     1000   /* |E| under 1 ms steers nothing */
#define NET_PACE_MARGIN_US   4000   /* slack each side keeps over its spread */
#define NET_PACE_DELAY_CAP   6      /* the adaptive delay's ceiling */
#define NET_PACE_UP_POLLS    30     /* a higher target held this long raises D */
#define NET_PACE_DOWN_POLLS  300    /* a lower one held this long lowers it */

/* The whole session's interval histogram: 0.1 ms bins to 100 ms, then 1 ms
 * bins to 1100 ms; longer intervals go in the last bin (max keeps them). */
#define NET_PACE_HBINS       2000

struct net_pace_sample {
    int32_t interval_us;
    int32_t wait_us;
    int32_t slack_us;
};

struct net_pace {
    struct net_pace_sample s[NET_PACE_RING];
    uint32_t total;             /* samples ever added */
    uint32_t win0;              /* total at the last window restart */
    /* Since the session started. */
    uint32_t hist[NET_PACE_HBINS];
    uint32_t polls, waits;      /* waits: polls that blocked 1 ms or more */
    uint32_t stall50, stall100, stall250;
    uint64_t wait_us_total;
    int32_t max_interval_us, max_wait_us;
};

/* Zeroed is empty. interval_us < 0: the first poll (no interval). */
void net_pace_add(struct net_pace *p, int32_t interval_us, int32_t wait_us, int32_t slack_us);
/* The slack windows start again from the next sample (a long wait, a
 * pause): what came before no longer steers. The session histogram stays. */
void net_pace_restart(struct net_pace *p);
/* Samples in the current window (since the restart, at most the ring). */
uint32_t net_pace_window(const struct net_pace *p);

/* The mean of the last n slacks (at most the window) without their top
 * and bottom quarters. 0 with *ok = 0 under NET_PACE_MIN_N samples. */
int32_t net_pace_slack(const struct net_pace *p, uint32_t n, int *ok);
/* The jitter: p50 - p5 of the last n slacks' distances from the mean of
 * the NET_PACE_SYNC_N slacks up to each (slow moves of the slack are the
 * time sync's, not jitter), at least 0; 0 under NET_PACE_MIN_N. */
int32_t net_pace_spread(const struct net_pace *p, uint32_t n);

/* The pacer's rate from this peer's and the partner's slack (us):
 * positive slows this peer (a longer period). 1 x E (ppm per us), E =
 * (theirs - mine) / 2, within the dead band 0, clamped to
 * NET_PACE_RATE_MAX. With both peers steering an offset shrinks with a
 * time constant of about a second, slow against the slack window's and
 * the round trip's lag, so the loop does not overshoot. */
int32_t net_pace_rate_ppm(int32_t slack_me_us, int32_t slack_partner_us);

/* The time sync's controller: the proportional rate above plus an
 * integral, held by the peer that is ahead, that learns a lasting speed
 * difference of up to NET_PACE_SLOW_MAX (a partner that runs slow, as a
 * Steam Deck at render scale 2 does in split screen), so the faster peer
 * matches it evenly instead of waiting at every other poll; it lets go
 * five times faster than it learns once the partner speeds up again.
 * Zeroed to start. */
struct net_pace_sync {
    int64_t integ;              /* ppm */
};
/* One poll: hold (a pause, the seconds after a long wait) keeps the
 * learned speed but adds nothing. Returns the rate, within
 * [-NET_PACE_RATE_MAX, NET_PACE_SLOW_MAX]. */
int32_t net_pace_sync_step(struct net_pace_sync *y, int32_t slack_me_us,
                           int32_t slack_partner_us, int hold);

/* The input delay the link wants, in polls of poll_us: enough for each
 * side to keep NET_PACE_MARGIN_US over spread_us after half the round
 * trip; within [floor, cap]. */
int net_pace_delay_target(int32_t spread_us, int32_t rtt_us, int32_t poll_us, int floor, int cap);

/* The delay's hysteresis. d is the delay in force; feed one target per
 * poll. unchanged: this poll's local state equals the last one queued (a
 * step down drops this poll's input). Returns the step to take now: +1,
 * -1 or 0, and moves d. */
struct net_pace_delay {
    int d;
    int up_n, down_n;
};
int net_pace_delay_step(struct net_pace_delay *h, int target, int unchanged);

/* Percentile (0-100) of the session's intervals, in us; 0 with no data. */
int32_t net_pace_interval_pct(const struct net_pace *p, int pct);

/* "interval p50 33.3 p95 35.1 p99 41.0 max 312 ms; waits 812 (2.1 s),
 * >50 ms 6, >100 ms 4, >250 ms 1". Returns snprintf's count. */
int net_pace_summary(const struct net_pace *p, char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_NET_PACE_H */
