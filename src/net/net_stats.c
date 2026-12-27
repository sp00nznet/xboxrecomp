/*
 * net_stats.c - see net_stats.h.
 */
#include "net_stats.h"
#include "net_pace.h"

#include <stdio.h>
#include <string.h>

#define DOT " \xC2\xB7 "    /* the stats strip's separator, U+00B7 */

/* The link went quiet: a second without a datagram is already more than
 * a dozen keepalive periods; five is the session's own lost note. */
#define QUIET_POOR_MS  1000u
#define QUIET_ALERT_MS 5000u

int net_stats_line(const struct net_status *cur, const struct net_status *old, uint32_t dt_ms,
                   int frame_ms, char *out, size_t n)
{
    int level = NET_Q_GOOD, pct = -1, need;
    uint32_t longw = 0;
    char ping[16];

    if (n)
        out[0] = '\0';
    switch (cur->state) {
    case NET_S_FROZEN:
        snprintf(out, n, "co-op" DOT "desync, game held%s%s", cur->why[0] ? ": " : "",
                 cur->why);
        return NET_Q_ALERT;
    case NET_S_FAILED:
        snprintf(out, n, "co-op" DOT "failed%s%s", cur->why[0] ? ": " : "", cur->why);
        return NET_Q_ALERT;
    case NET_S_ENDED:
        snprintf(out, n, "co-op ended%s%s", cur->why[0] ? ": " : "", cur->why);
        /* A partner who left or this side leaving is the session's own
         * end; only a lost link is a fault. */
        return cur->end_kind == NET_END_LOST ? NET_Q_ALERT : NET_Q_FAIR;
    case NET_S_RUNNING:
        break;
    default:
        return NET_Q_NONE;
    }

    if (cur->quiet_ms >= QUIET_ALERT_MS) {
        snprintf(out, n, "co-op" DOT "connection lost (%u s)", cur->quiet_ms / 1000);
        return NET_Q_ALERT;
    }
    if (cur->paused || cur->peer_paused) {
        snprintf(out, n, "co-op" DOT "%s", cur->paused ? "paused" : "partner paused");
        return NET_Q_FAIR;
    }

    /* The wait in flight counts as it goes: a poll blocked on a silent
     * partner adds to wait_ms only when it returns. */
    /* A pause blocks the poll too: its wait is no stall of the link. */
    if (old && dt_ms && !old->paused && !old->peer_paused) {
        uint64_t a = cur->wait_ms + cur->wait_now_ms, b = old->wait_ms + old->wait_now_ms;
        /* A wait that ended between the two adds to wait_ms what its last
         * loop measured, a few ms under what old's in-flight read saw. */
        uint64_t w = a > b ? a - b : 0;
        pct = (int)(w * 100 / dt_ms);
        if (pct > 100)
            pct = 100;      /* a wait that began before old was taken */
        longw = cur->waits >= old->waits ? cur->waits - old->waits : 0;
    }
    /* A quiet link's last round trip is stale: no ping has come back. */
    if (cur->quiet_ms >= QUIET_POOR_MS)
        snprintf(ping, sizeof ping, "-- ms");
    else if (cur->rtt_ms == 0)
        snprintf(ping, sizeof ping, "<1 ms");   /* the same machine, or a LAN */
    else if (cur->rtt_ms > 0)
        snprintf(ping, sizeof ping, "%d ms", cur->rtt_ms);
    else
        snprintf(ping, sizeof ping, "-- ms");
    if (pct >= 0)
        snprintf(out, n, "co-op" DOT "%s" DOT "delay %d" DOT "stall %d%%", ping, cur->delay,
                 pct);
    else
        snprintf(out, n, "co-op" DOT "%s" DOT "delay %d", ping, cur->delay);

    /* The spike's rule says which delay this round trip needs at this
     * frame: under it, every poll waits for the partner's late input. */
    need = cur->rtt_ms >= 0 ? net_delay_for_rtt(cur->rtt_ms, 0, frame_ms > 0 ? frame_ms : 33)
                            : 0;
    /* An adaptive delay (coop-pacing D4) raises itself: short of its cap,
     * a round trip it does not cover yet is not the player's to fix. */
    if (cur->delay_auto && cur->delay < NET_PACE_DELAY_CAP)
        need = 0;
    if (pct >= 5 || longw >= 1 || need > cur->delay || cur->rtt_ms >= 120)
        level = NET_Q_FAIR;
    if (pct >= 20 || longw >= 2 || cur->rtt_ms >= 250 || cur->quiet_ms >= QUIET_POOR_MS)
        level = NET_Q_POOR;
    return level;
}

int net_stats_meter_line(struct net_stats_meter *m, const struct net_status *cur, uint64_t now_ms,
                         int frame_ms, char *out, size_t n)
{
    const struct net_status *old = NULL;
    uint32_t dt = 0;
    int i, level;

    /* The oldest sample within the span, else the newest before it. */
    for (i = 0; i < m->n; i++) {
        int k = (m->head - 1 - i + NET_STATS_RING) % NET_STATS_RING;
        uint64_t age = now_ms >= m->t[k] ? now_ms - m->t[k] : 0;
        if (age == 0)
            continue;
        if (age <= NET_STATS_SPAN_MS || !old) {
            old = &m->s[k];
            dt = (uint32_t)age;
        }
        if (age > NET_STATS_SPAN_MS)
            break;
    }
    /* The span after a pause holds its blocked time: no share until the
     * span is clear of it. */
    if (cur->paused || cur->peer_paused)
        m->pause_t = now_ms ? now_ms : 1;
    if (m->pause_t && now_ms - m->pause_t <= NET_STATS_SPAN_MS)
        old = NULL;
    level = net_stats_line(cur, old, dt, frame_ms, out, n);

    m->s[m->head] = *cur;
    m->t[m->head] = now_ms;
    m->head = (m->head + 1) % NET_STATS_RING;
    if (m->n < NET_STATS_RING)
        m->n++;

    if (cur->state == NET_S_ENDED || cur->state == NET_S_FROZEN || cur->state == NET_S_FAILED) {
        if (!m->ended_t)
            m->ended_t = now_ms ? now_ms : 1;
        if (cur->state == NET_S_ENDED && now_ms - m->ended_t >= NET_STATS_ENDED_MS) {
            if (n)
                out[0] = '\0';
            return NET_Q_NONE;
        }
    } else {
        m->ended_t = 0;
    }
    return level;
}
