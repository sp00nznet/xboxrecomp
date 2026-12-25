/*
 * net_stats ctest: the netplay connection line (openspec coop-net-stats,
 * in the BLiNX 2 repo).
 *
 *   - a quiet LAN session reads good, with its round trip and delay;
 *   - a round trip the delay cannot cover, a 5% stall share or one long
 *     wait read fair; 20%, two long waits, 250 ms or a silent second poor;
 *   - five silent seconds, a desync, a failed start and a lost link alert;
 *   - a clean end is fair and clears after NET_STATS_ENDED_MS; a freeze
 *     stays;
 *   - the meter measures the stall share over the last two seconds, not
 *     the whole session.
 */
#include "net_stats.h"

#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(c, ...)                                                       \
    do {                                                                    \
        g_checks++;                                                         \
        if (!(c)) {                                                         \
            g_fail++;                                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fputc('\n', stderr);                                            \
        }                                                                   \
    } while (0)

static struct net_status running(int rtt, int delay)
{
    struct net_status s;
    memset(&s, 0, sizeof s);
    s.state = NET_S_RUNNING;
    s.rtt_ms = rtt;
    s.delay = delay;
    s.quiet_ms = 30;
    return s;
}

static void test_levels(void)
{
    char t[128];
    struct net_status a = running(1, 2), b;
    int q;

    q = net_stats_line(&a, NULL, 0, 33, t, sizeof t);
    CHECK(q == NET_Q_GOOD, "LAN: %d", q);
    CHECK(!strcmp(t, "co-op \xC2\xB7 1 ms \xC2\xB7 delay 2"), "LAN text: %s", t);
    a.rtt_ms = 0;
    net_stats_line(&a, NULL, 0, 33, t, sizeof t);
    CHECK(strstr(t, "<1 ms") != NULL, "loopback text: %s", t);
    a.rtt_ms = 1;

    b = a;
    a.wait_ms = 40;                     /* 40 ms of 2000: 2% */
    q = net_stats_line(&a, &b, 2000, 33, t, sizeof t);
    CHECK(q == NET_Q_GOOD, "2%% stall: %d", q);
    CHECK(strstr(t, "stall 2%") != NULL, "stall text: %s", t);

    a.wait_ms = 100;                    /* 5% */
    q = net_stats_line(&a, &b, 2000, 33, t, sizeof t);
    CHECK(q == NET_Q_FAIR, "5%% stall: %d", q);
    a.wait_ms = 400;                    /* 20% */
    q = net_stats_line(&a, &b, 2000, 33, t, sizeof t);
    CHECK(q == NET_Q_POOR, "20%% stall: %d", q);

    a = running(1, 2);
    b = a;
    a.waits = 1;
    CHECK(net_stats_line(&a, &b, 2000, 33, t, sizeof t) == NET_Q_FAIR, "one long wait");
    a.waits = 2;
    CHECK(net_stats_line(&a, &b, 2000, 33, t, sizeof t) == NET_Q_POOR, "two long waits");

    /* 67 ms needs delay 2 at 33 ms frames, 68 needs 3. */
    a = running(67, 2);
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_GOOD, "67 ms, delay 2");
    a = running(68, 2);
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_FAIR, "68 ms, delay 2");
    a = running(70, 2);
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_FAIR, "70 ms, delay 2");
    a = running(70, 3);
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_GOOD, "70 ms, delay 3");
    a = running(120, 8);
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_FAIR, "120 ms");
    a = running(250, 8);
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_POOR, "250 ms");

    a = running(-1, 2);
    q = net_stats_line(&a, NULL, 0, 33, t, sizeof t);
    CHECK(q == NET_Q_GOOD && strstr(t, "-- ms"), "unknown rtt: %d %s", q, t);

    a = running(1, 2);
    a.quiet_ms = 1500;
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_POOR, "a silent second");
    CHECK(strstr(t, "-- ms") != NULL, "a quiet link's round trip is stale: %s", t);
    a.quiet_ms = 7200;
    q = net_stats_line(&a, NULL, 0, 33, t, sizeof t);
    CHECK(q == NET_Q_ALERT && strstr(t, "connection lost (7 s)"), "lost: %d %s", q, t);

    a = running(1, 2);
    a.peer_paused = 1;
    q = net_stats_line(&a, NULL, 0, 33, t, sizeof t);
    CHECK(q == NET_Q_FAIR && strstr(t, "partner paused"), "paused: %d %s", q, t);
}

static void test_states(void)
{
    char t[128];
    struct net_status a = running(1, 2);
    int q;

    a.state = NET_S_FROZEN;
    snprintf(a.why, sizeof a.why, "hash window 12 differs");
    q = net_stats_line(&a, NULL, 0, 33, t, sizeof t);
    CHECK(q == NET_Q_ALERT && strstr(t, "desync") && strstr(t, "window 12"), "frozen: %s", t);

    a.state = NET_S_FAILED;
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_ALERT, "failed");

    a.state = NET_S_ENDED;
    a.end_kind = NET_END_LOST;
    snprintf(a.why, sizeof a.why, "connection lost");
    CHECK(net_stats_line(&a, NULL, 0, 33, t, sizeof t) == NET_Q_ALERT, "ended lost");
    a.end_kind = NET_END_BYE;
    snprintf(a.why, sizeof a.why, "the partner left");
    q = net_stats_line(&a, NULL, 0, 33, t, sizeof t);
    CHECK(q == NET_Q_FAIR && !strcmp(t, "co-op ended: the partner left"), "bye: %s", t);

    a.state = 99;
    q = net_stats_line(&a, NULL, 0, 33, t, sizeof t);
    CHECK(q == NET_Q_NONE && !t[0], "unknown state");

    /* A small buffer cuts, never overruns. */
    a = running(1, 2);
    {
        char small[8];
        memset(small, 'x', sizeof small);
        net_stats_line(&a, NULL, 0, 33, small, sizeof small);
        CHECK(memchr(small, '\0', sizeof small) != NULL, "cut");
    }
}

static void test_meter(void)
{
    struct net_stats_meter m;
    struct net_status a = running(1, 2);
    char t[128];
    uint64_t now = 100000;
    int q, i;

    memset(&m, 0, sizeof m);
    q = net_stats_meter_line(&m, &a, now, 33, t, sizeof t);
    CHECK(q == NET_Q_GOOD && !strstr(t, "stall"), "first sample: %s", t);

    /* A 30 s old 1500 ms stall must not count after the span. */
    a.wait_ms = 1500;
    a.waits = 3;
    for (i = 0; i < 12; i++) {
        now += 500;
        q = net_stats_meter_line(&m, &a, now, 33, t, sizeof t);
    }
    CHECK(q == NET_Q_GOOD && strstr(t, "stall 0%"), "old stall gone: %d %s", q, t);

    /* 600 ms of waiting in the last 2 s: 30%, poor. */
    now += 500;
    a.wait_ms += 300;
    net_stats_meter_line(&m, &a, now, 33, t, sizeof t);
    now += 500;
    a.wait_ms += 300;
    q = net_stats_meter_line(&m, &a, now, 33, t, sizeof t);
    CHECK(q == NET_Q_POOR && strstr(t, "stall 30%"), "recent stall: %d %s", q, t);

    /* A poll blocked now counts as it goes (wait_now_ms), and its end
     * moving the time into wait_ms a little short never reads negative. */
    a.wait_now_ms = 1500;
    q = net_stats_meter_line(&m, &a, now += 500, 33, t, sizeof t);
    CHECK(q == NET_Q_POOR && strstr(t, "stall"), "in flight: %d %s", q, t);
    a.wait_ms += 1490;
    a.wait_now_ms = 0;
    q = net_stats_meter_line(&m, &a, now += 10, 33, t, sizeof t);
    CHECK(strstr(t, "stall") != NULL, "ended short: %s", t);

    /* A pause blocks the poll as a stall does: no share for a span after
     * the last paused sample, then measured again. */
    {
        struct net_stats_meter pm;
        struct net_status p = running(1, 2);
        uint64_t pt = 5000;
        memset(&pm, 0, sizeof pm);
        net_stats_meter_line(&pm, &p, pt, 33, t, sizeof t);
        p.paused = 1;
        q = net_stats_meter_line(&pm, &p, pt += 500, 33, t, sizeof t);
        CHECK(q == NET_Q_FAIR && strstr(t, "paused"), "paused: %s", t);
        p.paused = 0;
        p.wait_ms = 3000;               /* the paused poll returns */
        q = net_stats_meter_line(&pm, &p, pt += 500, 33, t, sizeof t);
        CHECK(q == NET_Q_GOOD && !strstr(t, "stall"), "after a pause: %d %s", q, t);
        for (i = 0; i < 5; i++)
            q = net_stats_meter_line(&pm, &p, pt += 500, 33, t, sizeof t);
        CHECK(q == NET_Q_GOOD && strstr(t, "stall 0%"), "measured again: %d %s", q, t);
    }

    /* A long gap between composes uses the newest older sample. */
    now += 60000;
    q = net_stats_meter_line(&m, &a, now, 33, t, sizeof t);
    CHECK(q == NET_Q_GOOD && strstr(t, "stall 0%"), "gap: %d %s", q, t);

    /* A clean end shows, then clears. */
    a.state = NET_S_ENDED;
    a.end_kind = NET_END_LEFT;
    snprintf(a.why, sizeof a.why, "you left");
    q = net_stats_meter_line(&m, &a, now += 500, 33, t, sizeof t);
    CHECK(q == NET_Q_FAIR && strstr(t, "you left"), "ended: %s", t);
    q = net_stats_meter_line(&m, &a, now + NET_STATS_ENDED_MS - 1, 33, t, sizeof t);
    CHECK(q == NET_Q_FAIR, "ended still up");
    q = net_stats_meter_line(&m, &a, now + NET_STATS_ENDED_MS, 33, t, sizeof t);
    CHECK(q == NET_Q_NONE && !t[0], "ended cleared");

    /* A freeze stays. */
    memset(&m, 0, sizeof m);
    a.state = NET_S_FROZEN;
    net_stats_meter_line(&m, &a, now, 33, t, sizeof t);
    q = net_stats_meter_line(&m, &a, now + 10 * NET_STATS_ENDED_MS, 33, t, sizeof t);
    CHECK(q == NET_Q_ALERT, "frozen stays");
}

int main(void)
{
    test_levels();
    test_states();
    test_meter();
    printf("net_stats_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
