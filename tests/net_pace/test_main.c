/*
 * net_pace ctest: a netplay session's pacing math (openspec coop-pacing
 * D1, D3, D4).
 *
 *   - the trimmed mean ignores a hitch; the spread is p50 - p5 of the
 *     slacks' distances from their running mean, so a slow move is none;
 *   - a restart empties the windows but not the session's histogram;
 *   - the rate: sign, dead band, 1 x E, the cap;
 *   - the delay target from spread, round trip and poll; floor and cap;
 *   - hysteresis: up after 30 polls, down after 300 and only on an
 *     unchanged pad;
 *   - percentiles and the summary text;
 *   - two simulated peers 40 ms apart in phase with jittery arrivals:
 *     steered by the rate they end balanced, and the ahead one's waits
 *     stop; after a 250 ms hitch of B, A waits it out and is back to no
 *     waits within a few seconds; a B 3% slow is matched by A (the
 *     integral) instead of A waiting at every poll, and so is a B 15%
 *     slow; a B 40% slow is matched up to the 25% cap and waited for past
 *     it.
 */
#include "net_pace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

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

static struct net_pace P;

static void test_slack(void)
{
    int ok = 1;
    memset(&P, 0, sizeof P);
    CHECK(net_pace_slack(&P, NET_PACE_SYNC_N, &ok) == 0 && !ok, "empty: no slack");
    for (int i = 0; i < 11; i++)
        net_pace_add(&P, 33333, 0, 20000);
    net_pace_add(&P, 300000, 0, -280000);          /* a hitch */
    CHECK(net_pace_slack(&P, NET_PACE_SYNC_N, &ok) == 20000 && ok, "hitch trimmed: %d",
          net_pace_slack(&P, NET_PACE_SYNC_N, &ok));
    memset(&P, 0, sizeof P);
    for (int i = 0; i < 100; i++)
        net_pace_add(&P, 33333, 0, i * 100);        /* a slow move, 0 .. 9.9 ms */
    CHECK(net_pace_spread(&P, 100) == 0, "slow move: spread %d", net_pace_spread(&P, 100));
    memset(&P, 0, sizeof P);
    for (int i = 0; i < 120; i++)                   /* every 10th input 8 ms late */
        net_pace_add(&P, 33333, 0, 20000 + i * 50 - (i % 10 == 0 ? 8000 : 0));
    CHECK(net_pace_spread(&P, 120) > 7000 && net_pace_spread(&P, 120) < 9000, "jitter: spread %d",
          net_pace_spread(&P, 120));
    net_pace_restart(&P);
    CHECK(net_pace_window(&P) == 0 && net_pace_spread(&P, 100) == 0 && P.polls == 120,
          "restart: window %u polls %u", net_pace_window(&P), P.polls);
}

static void test_rate(void)
{
    CHECK(net_pace_rate_ppm(10000, 10500) == 0, "dead band");
    CHECK(net_pace_rate_ppm(0, 20000) == 10000, "ahead by 10 ms: %d",
          net_pace_rate_ppm(0, 20000));
    CHECK(net_pace_rate_ppm(20000, 0) == -10000, "behind: speeds up");
    CHECK(net_pace_rate_ppm(-300000, 100000) == NET_PACE_RATE_MAX, "cap");
    CHECK(net_pace_rate_ppm(100000, -300000) == -NET_PACE_RATE_MAX, "cap down");
}

static void test_delay(void)
{
    struct net_pace_delay h = { 2, 0, 0 };
    int steps = 0;

    /* A home Wi-Fi link: p95 33 ms round trip, 10 ms spread, 33 ms polls. */
    CHECK(net_pace_delay_target(10000, 33000, 33333, 2, 6) == 2, "LAN floor");
    CHECK(net_pace_delay_target(10000, 33000, 33333, 1, 6) == 1, "floor 1: %d",
          net_pace_delay_target(10000, 33000, 33333, 1, 6));
    CHECK(net_pace_delay_target(40000, 60000, 33333, 2, 6) == 3, "jittery: %d",
          net_pace_delay_target(40000, 60000, 33333, 2, 6));
    CHECK(net_pace_delay_target(400000, 300000, 33333, 2, 6) == 6, "cap");
    CHECK(net_pace_delay_target(0, 0, 1000, 1, 6) == 1, "poll clamped low");
    for (int i = 0; i < 29; i++)
        steps += net_pace_delay_step(&h, 3, 1);
    CHECK(steps == 0 && h.d == 2, "not yet up");
    CHECK(net_pace_delay_step(&h, 3, 1) == 1 && h.d == 3, "up after 30");
    for (int i = 0; i < 299; i++)
        steps += net_pace_delay_step(&h, 2, 1);
    CHECK(steps == 0 && h.d == 3, "not yet down");
    CHECK(net_pace_delay_step(&h, 2, 0) == 0 && h.d == 3, "down waits for an unchanged pad");
    CHECK(net_pace_delay_step(&h, 2, 0) == 0 && h.d == 3, "still waits");
    CHECK(net_pace_delay_step(&h, 2, 1) == -1 && h.d == 2, "down");
    for (int i = 0; i < 200; i++)
        net_pace_delay_step(&h, 3, 1), net_pace_delay_step(&h, 2, 1);
    CHECK(h.d == 2, "a flapping target moves nothing: %d", h.d);
}

static void test_summary(void)
{
    char line[256];
    memset(&P, 0, sizeof P);
    for (int i = 0; i < 1000; i++)
        net_pace_add(&P, i < 990 ? 33300 : 120000, i % 100 == 0 ? 60000 : 0, 10000);
    net_pace_add(&P, 400000, 300000, -300000);
    CHECK(net_pace_interval_pct(&P, 50) == 33350, "p50 %d", net_pace_interval_pct(&P, 50));
    CHECK(net_pace_interval_pct(&P, 99) == 120500, "p99 %d", net_pace_interval_pct(&P, 99));
    CHECK(P.max_interval_us == 400000 && P.stall50 == 11 && P.stall250 == 1 && P.waits == 11,
          "max %d stalls %u/%u waits %u", P.max_interval_us, P.stall50, P.stall250, P.waits);
    net_pace_summary(&P, line, sizeof line);
    CHECK(strstr(line, "interval p50 33.4") && strstr(line, "max 400 ms") &&
          strstr(line, ">250 ms 1"), "summary: %s", line);
}

/* Two peers at 30 polls/s, each with its own slack ring; B's polls start
 * 40 ms late and run slow_b times longer; one-way 8 ms with +-4 ms jitter,
 * delay 2. Each poll waits until the partner's input for it is in, and a
 * wait restarts the peer's schedule (the det pacer's rebase); the rate
 * stretches each peer's next interval. Returns A's waits in the last third. */
static int sim(double slow_b, int hitch_at, double *slack_a, double *slack_b, int *hitch_waits,
               int *settle_waits, int32_t *rate_a)
{
    static struct net_pace a, b;
    static double arr_a[4100], arr_b[4100];
    struct net_pace_sync ya = { 0 }, yb = { 0 };
    double ta = 0, tb = 40.0, P0 = 33.333;
    int D = 2, late_waits = 0;
    uint32_t rng = 7;
    int32_t ra = 0, rb = 0, sa = 0, sb = 0;
    int oka = 0, okb = 0;

    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    *hitch_waits = *settle_waits = 0;
    for (int g = 0; g < 3000; g++) {
        double ja, jb, wa = 0, wb = 0;
        rng = rng * 1103515245u + 12345u;
        ja = 8 + ((rng >> 16) % 9) - 4;
        rng = rng * 1103515245u + 12345u;
        jb = 8 + ((rng >> 16) % 9) - 4;
        arr_a[g + D] = ta + ja;             /* A's state for g+D reaches B */
        arr_b[g + D] = tb + jb;
        if (g >= D) {
            if (arr_b[g] > ta)
                wa = arr_b[g] - ta;
            if (arr_a[g] > tb)
                wb = arr_a[g] - tb;
            net_pace_add(&a, 33333, (int32_t)(wa * 1000), (int32_t)((ta - arr_b[g]) * 1000));
            net_pace_add(&b, 33333, (int32_t)(wb * 1000), (int32_t)((tb - arr_a[g]) * 1000));
            if (g > 2000 && wa > 1)
                late_waits++;
        }
        ta += wa;
        tb += wb;
        if (hitch_at && g == hitch_at)
            tb += 250;                      /* B hitches (a shader compile) */
        if (hitch_at && g > hitch_at && g < hitch_at + 200 && wa > 1)
            (*hitch_waits)++;
        if (hitch_at && g > hitch_at + 100 && g < hitch_at + 500 && wa > 1)
            (*settle_waits)++;
        sa = net_pace_slack(&a, NET_PACE_SYNC_N, &oka);
        sb = net_pace_slack(&b, NET_PACE_SYNC_N, &okb);
        ra = oka && okb ? net_pace_sync_step(&ya, sa, sb, 0) : 0;
        rb = oka && okb ? net_pace_sync_step(&yb, sb, sa, 0) : 0;
        /* B is slow: it cannot go faster than slow_b x the period. */
        ta += P0 * (1.0 + ra / 1e6);
        tb += P0 * (rb < 0 && slow_b > 1.0 ? slow_b : slow_b * (1.0 + rb / 1e6));
    }
    *slack_a = sa;
    *slack_b = sb;
    *rate_a = ra;
    return late_waits;
}

static void test_sync(void)
{
    double sa, sb;
    int hw, sw, late;
    int32_t ra;

    late = sim(1.0, 1500, &sa, &sb, &hw, &sw, &ra);
    CHECK(fabs(sa - sb) < 6000, "balanced: slack A %.0f B %.0f", sa, sb);
    CHECK(sa > 15000 && sb > 15000, "both keep slack: A %.0f B %.0f", sa, sb);
    CHECK(late == 0, "A still waited %d times after balancing", late);
    CHECK(ra > -NET_PACE_DEAD_US * 5 && ra < 10000, "balanced: no lasting rate, A %d", ra);
    /* The hitch: A waits it out once (a poll or two), then the slack comes
     * back within a few seconds instead of every jitter blip becoming a
     * wait. */
    CHECK(hw >= 1 && hw <= 12, "hitch: A waited %d polls", hw);
    CHECK(sw == 0, "A kept waiting after the hitch: %d", sw);
    /* B 3% slow (inside the speed-up B cannot give): A learns to match. */
    late = sim(1.03, 0, &sa, &sb, &hw, &sw, &ra);
    CHECK(late == 0 && ra > 20000, "B 3%% slow: A waits %d, rate %d", late, ra);
    /* B 15% slow (GPU-bound): A slows evenly instead of waiting at every
     * other poll. */
    late = sim(1.15, 0, &sa, &sb, &hw, &sw, &ra);
    CHECK(late < 20 && ra > 100000, "B 15%% slow: A waits %d, rate %d", late, ra);
    /* B 40% slow: past the cap, A slows to it and waits for the rest. */
    late = sim(1.40, 0, &sa, &sb, &hw, &sw, &ra);
    CHECK(late > 0 && ra == NET_PACE_SLOW_MAX, "B 40%% slow: A waits %d, rate %d", late, ra);
}

int main(void)
{
    test_slack();
    test_rate();
    test_delay();
    test_summary();
    test_sync();
    if (g_fail) {
        fprintf(stderr, "net_pace: %d of %d checks failed\n", g_fail, g_checks);
        return 1;
    }
    printf("net_pace: %d checks passed\n", g_checks);
    return 0;
}
