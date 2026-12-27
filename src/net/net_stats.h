/*
 * net_stats.h - the connection line of a netplay session: one short text
 * and a quality level for the overlay's stats corner (openspec
 * coop-net-stats, in the BLiNX 2 repo).
 *
 * Pure: it reads net_session_status snapshots and nothing else, so it
 * never touches the lockstep or the hashed state, and the ctest drives it
 * with made-up snapshots and times.
 *
 *   good   "co-op · 34 ms · delay 2 · stall 0%"
 *   fair   the round trip wants a larger delay than the session has, the
 *          game waited on the partner for 5% of the last seconds, or a
 *          poll waited past the session's note (250 ms)
 *   poor   20% waiting, two long waits, a 250 ms round trip, or a second
 *          with no datagram from the partner
 *   alert  the link quiet for 5 s (the session's lost note), a desync
 *          freeze, a lost connection or a failed start
 */
#ifndef XBOX_NET_STATS_H
#define XBOX_NET_STATS_H

#include <stddef.h>
#include <stdint.h>

#include "net_session.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { NET_Q_NONE = -1, NET_Q_GOOD = 0, NET_Q_FAIR, NET_Q_POOR, NET_Q_ALERT };

/* How long an ended session's last line stays up before the corner
 * clears: a clean end then plays alone (or relaunches), and a line that
 * never went away would sit over the game for the rest of the run. */
#define NET_STATS_ENDED_MS  10000u
/* The span the stall share is measured over, and the samples kept for it. */
#define NET_STATS_SPAN_MS   2000u
#define NET_STATS_RING      8

/* The line for snapshot cur against old, taken dt_ms before it (old NULL
 * or dt_ms 0: no stall share yet). frame_ms is the title's frame (33 at
 * 30 fps), for the delay a round trip needs (net_delay_for_rtt). Returns
 * the level, NET_Q_NONE (and "") for a session not worth a line. */
int net_stats_line(const struct net_status *cur, const struct net_status *old, uint32_t dt_ms,
                   int frame_ms, char *out, size_t n);

/* The samples behind the stall share: feed one per overlay compose (2 Hz)
 * from one thread. Zero it to start. */
struct net_stats_meter {
    struct net_status s[NET_STATS_RING];
    uint64_t t[NET_STATS_RING];
    int n, head;
    uint64_t ended_t;           /* when the state was first seen ENDED, FROZEN or FAILED */
    uint64_t pause_t;           /* the last sample paused (either side) */
};
/* Records cur at now_ms and returns net_stats_line against the oldest
 * sample at most NET_STATS_SPAN_MS old (the newest before it when none
 * is). An ENDED session's line goes to NET_Q_NONE NET_STATS_ENDED_MS after
 * the end was first seen; FROZEN and FAILED stay (the game is held, or
 * the player must read why). */
int net_stats_meter_line(struct net_stats_meter *m, const struct net_status *cur, uint64_t now_ms,
                         int frame_ms, char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_NET_STATS_H */
