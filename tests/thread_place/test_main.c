/* thread_place_pick on the core layouts phones ship: the Android default
 * with the guest CPU lock gives guest-main and the workers the first big
 * core and the APU frame thread the second, and on a SoC with one prime
 * core (1+3+4) the APU frame thread must stay unplaced rather than share
 * the prime core with the guest threads. Refused placements
 * are kept and tried again at resume (thread_place_retry). */
#include <stdio.h>
#include <string.h>
#include "platform/thread_place.h"

#define LOCKED "guest-main:big0+guest-worker:big0+apu-frame:big1"

static int fails;

static void expect(const char *what, const char *spec, const char *role, uintptr_t big,
                   uintptr_t little, int want, uintptr_t want_set)
{
    uintptr_t set;
    int is_big, got = thread_place_pick(spec, role, big, little, &set, &is_big);
    if (got != want || set != want_set) {
        printf("FAIL %s: %s in \"%s\": got %d set 0x%lx, want %d set 0x%lx\n", what, role,
               spec, got, (unsigned long)set, want, (unsigned long)want_set);
        fails++;
    }
}

/* thread_place_retry_all with a fake host: tid 2 refused again, tid 3
 * gone, the rest placed. */
static int fake_apply(long tid, uintptr_t set, const char *name, void *user)
{
    int *calls = user;
    (void)set;
    (void)name;
    (*calls)++;
    return tid == 2 ? THREAD_PLACE_KEEP : tid == 3 ? THREAD_PLACE_GONE : THREAD_PLACE_DONE;
}

static int prune_odd(long tid, uintptr_t set, const char *name, void *user)
{
    (void)set;
    (void)name;
    (void)user;
    return tid & 1 ? THREAD_PLACE_GONE : THREAD_PLACE_KEEP;
}

static void check(const char *what, int ok)
{
    if (!ok) {
        printf("FAIL retry: %s\n", what);
        fails++;
    }
}

static void retry_tests(void)
{
    static struct thread_place_retry r;
    int calls = 0, i, placed;

    check("defer 1", thread_place_defer(&r, 1, 0x40, "guest-main"));
    check("defer 2", thread_place_defer(&r, 2, 0x40, "guest-w-1234"));
    check("defer 3", thread_place_defer(&r, 3, 0x80, "apu-frame"));
    /* The same thread again: one row, the newer set. */
    check("defer 2 again", thread_place_defer(&r, 2, 0xC0, "guest-w-1234"));
    check("one row a thread", r.n == 3 && r.row[1].set == 0xC0);
    /* A name past 15 characters is cut as the kernel's comm is. */
    check("defer 4 long", thread_place_defer(&r, 4, 0x40, "a-name-longer-than-fifteen"));
    check("name cut", strlen(r.row[3].name) == 15);

    placed = thread_place_retry_all(&r, fake_apply, &calls);
    check("placed two", placed == 2 && calls == 4);
    check("kept the refused one", r.n == 1 && r.row[0].tid == 2 && r.row[0].set == 0xC0
                                      && !strcmp(r.row[0].name, "guest-w-1234"));
    placed = thread_place_retry_all(&r, fake_apply, &calls);
    check("refused again, kept", placed == 0 && r.n == 1);

    /* A thread id back under another name (the old thread ended): the row
     * takes the new name and set. */
    check("same tid, new name", thread_place_defer(&r, 2, 0x80, "apu-frame")
                                    && r.n == 1 && !strcmp(r.row[0].name, "apu-frame")
                                    && r.row[0].set == 0x80);

    r.n = 0;
    for (i = 0; i < THREAD_PLACE_RETRY_MAX; i++)
        thread_place_defer(&r, 100 + i, 1, "w");
    check("full", !thread_place_defer(&r, 9999, 1, "w") && r.n == THREAD_PLACE_RETRY_MAX);
    check("full, known thread still updates", thread_place_defer(&r, 100, 2, "w"));
    /* A full table pruned of ended threads (the apply says gone for every
     * odd tid, as kernel_bridge.c's place_prune does for a dead thread)
     * takes the new row. */
    thread_place_retry_all(&r, prune_odd, NULL);
    check("pruned", r.n == THREAD_PLACE_RETRY_MAX / 2);
    check("full, pruned, then recorded", thread_place_defer(&r, 9999, 1, "w"));
}

int main(void)
{
    /* Moto Edge 20 Lite: 2x A76 (cpus 6-7) + 6x A55. */
    const uintptr_t moto_big = 0xC0, moto_little = 0x3F;
    /* One prime core (cpu 7), three mid and four little ones: big is only
     * the top capacity, so the mid cores count as little. */
    const uintptr_t one_big = 0x80, one_little = 0x7F;

    expect("moto guest-main", LOCKED, "guest-main", moto_big, moto_little, THREAD_PLACE_SET, 0x40);
    expect("moto worker", LOCKED, "guest-worker", moto_big, moto_little, THREAD_PLACE_SET, 0x40);
    expect("moto apu", LOCKED, "apu-frame", moto_big, moto_little, THREAD_PLACE_SET, 0x80);
    expect("moto walker", LOCKED, "nv2a-ack", moto_big, moto_little, THREAD_PLACE_NONE, 0);

    expect("prime guest-main", LOCKED, "guest-main", one_big, one_little, THREAD_PLACE_SET, 0x80);
    expect("prime apu", LOCKED, "apu-frame", one_big, one_little, THREAD_PLACE_NO_NTH, 0);

    expect("all big", "guest-worker:big", "guest-worker", moto_big, moto_little,
           THREAD_PLACE_SET, 0xC0);
    expect("little", "guest-worker:little", "guest-worker", moto_big, moto_little,
           THREAD_PLACE_SET, 0x3F);
    expect("big12", "apu-frame:big12", "apu-frame", 0xF000, 0x0FFF, THREAD_PLACE_NO_NTH, 0);
    expect("big2 of 3", "apu-frame:big2", "apu-frame", 0x7000, 0x0FFF, THREAD_PLACE_SET, 0x4000);
    /* Cores all alike: xbox_host_cpus_by_capacity gives 0 for both. */
    expect("uniform", LOCKED, "apu-frame", 0, 0, THREAD_PLACE_NO_CORES, 0);
    /* A role is matched whole: guest-main is not main, nor a prefix. */
    expect("whole role", "xguest-main:big0", "guest-main", moto_big, moto_little,
           THREAD_PLACE_NONE, 0);
    expect("suffix", LOCKED, "main", moto_big, moto_little, THREAD_PLACE_NONE, 0);

    retry_tests();

    printf("%s\n", fails ? "thread_place: FAIL" : "thread_place: ok");
    return fails != 0;
}
