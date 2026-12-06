/* thread_place_pick on the core layouts phones ship: the Android default
 * with the guest CPU lock gives guest-main and the workers the first big
 * core and the APU frame thread the second, and on a SoC with one prime
 * core (1+3+4) the APU frame thread must stay unplaced rather than share
 * the prime core with the guest threads. */
#include <stdio.h>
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

    printf("%s\n", fails ? "thread_place: FAIL" : "thread_place: ok");
    return fails != 0;
}
