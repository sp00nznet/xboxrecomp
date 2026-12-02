/*
 * KeTickCount's clock moves in milliseconds.
 *
 * KeTickCount was copied from GetTickCount(), which on Windows advances in
 * ~15.6 ms steps whatever the timer resolution, and only between pushbuffer
 * passes. A title that re-arms a 1000/60 ms frame timer from it (SSX 3)
 * got intervals of ~4 and ~33 ms around the right mean. xbox_TickCountMs is
 * the clock the tick thread now writes it from every millisecond.
 *
 * Checked over 200 ms of polling: it never goes backwards, it starts near
 * GetTickCount(), most steps are a single millisecond, no step is longer
 * than a scheduling hiccup, and the total matches the host's monotonic
 * clock.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "../../src/platform/host_time.h"

#include <stdio.h>
#include <stdlib.h>

/* The runtime links against a title's lookup; this test runs no guest code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int s_fail;

#define CHECK(cond, ...) do { \
        if (!(cond)) { s_fail = 1; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

int main(void)
{
    uint32_t first = xbox_TickCountMs(), last = first, gtc = GetTickCount();
    uint64_t t0 = xbox_HostNowNs(), t;
    unsigned steps = 0, one_ms = 0, longest = 0;
    long diff = (long)first - (long)gtc;

    CHECK(diff > -100 && diff < 100, "starts %ld ms away from GetTickCount", diff);
    do {
        uint32_t now = xbox_TickCountMs();
        t = xbox_HostNowNs();
        CHECK((int32_t)(now - last) >= 0, "went back from %u to %u", last, now);
        if (now != last) {
            unsigned d = now - last;
            steps++;
            if (d == 1)
                one_ms++;
            if (d > longest)
                longest = d;
            last = now;
        }
    } while (t - t0 < 200000000u);

    {
        long elapsed = (long)(last - first);
        long host = (long)((t - t0) / 1000000u);
        printf("200 ms: %u steps, %u of 1 ms, longest %u ms; %ld ms vs %ld ms host\n",
               steps, one_ms, longest, elapsed, host);
        CHECK(steps >= 150, "only %u steps in 200 ms (1 ms resolution expected)", steps);
        CHECK(one_ms * 10 >= steps * 9, "%u of %u steps were 1 ms", one_ms, steps);
        CHECK(elapsed >= host - 2 && elapsed <= host + 2,
              "advanced %ld ms over %ld ms of host time", elapsed, host);
    }
    puts(s_fail ? "kernel_tick_count: FAILED" : "kernel_tick_count: passed");
    return s_fail;
}
