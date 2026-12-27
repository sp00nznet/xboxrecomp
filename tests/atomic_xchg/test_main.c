/* RECOMP_ATOMIC_XCHG{8,16,32} as the lifter uses them for `xchg [mem], reg`:
 * a test-and-set spin lock, taken by two host threads at once.
 *
 * x86 locks xchg with a memory operand whether or not it has a prefix, so a
 * guest try-lock built on it (CRI's ADX library takes one this way) is only a
 * lock if the lifted exchange is atomic on the host. Lifted as a load then a
 * store, both threads can read the word free and both take it, and the
 * counter the lock guards loses increments. The counter here is updated with
 * a plain volatile read and write, so only the lock keeps it whole.
 *
 * The lock word sits in a fake guest memory block reached through XBOX_PTR,
 * the same way generated code reaches it.
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

#define RECOMP_GENERATED_CODE 1
#include "../../templates/runtime/recomp_types.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

ptrdiff_t g_xbox_mem_offset;

#define ITERS 200000u
#define LOCK_VA 0x2A1D30u   /* where BLiNX 2's CRI try-lock word lives */

/* Aligned so the lock word never straddles a 16-byte granule: arm64
 * atomics on a split word fault or lose atomicity. */
static _Alignas(16) uint8_t guest_mem[0x10];
static volatile uint32_t counter;
static int width;           /* 8, 16 or 32: which macro the threads use */

static uint32_t xchg(uint32_t va, uint32_t v)
{
    switch (width) {
    case 8:  return RECOMP_ATOMIC_XCHG8(XBOX_PTR(va), v);
    case 16: return RECOMP_ATOMIC_XCHG16(XBOX_PTR(va), v);
    default: return RECOMP_ATOMIC_XCHG32(XBOX_PTR(va), v);
    }
}

static void worker(void)
{
    uint32_t i;
    for (i = 0; i < ITERS; i++) {
        while (xchg(LOCK_VA, 1) != 0)
            ;
        counter = counter + 1;
        xchg(LOCK_VA, 0);       /* release, as the guest's unlock does */
    }
}

#if defined(_WIN32)
static DWORD WINAPI thread_main(LPVOID arg) { (void)arg; worker(); return 0; }
#else
static void *thread_main(void *arg) { (void)arg; worker(); return NULL; }
#endif

static int race(int w)
{
    width = w;
    counter = 0;
    MEM32(LOCK_VA) = 0;
#if defined(_WIN32)
    HANDLE t[2];
    int k;
    for (k = 0; k < 2; k++)
        t[k] = CreateThread(NULL, 0, thread_main, NULL, 0, NULL);
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    for (k = 0; k < 2; k++)
        CloseHandle(t[k]);
#else
    pthread_t t[2];
    int k;
    for (k = 0; k < 2; k++)
        pthread_create(&t[k], NULL, thread_main, NULL);
    for (k = 0; k < 2; k++)
        pthread_join(t[k], NULL);
#endif
    if (counter != 2 * ITERS) {
        printf("FAIL xchg%d: counter %u, want %u (the lock let both in)\n",
               w, (unsigned)counter, 2 * ITERS);
        return 1;
    }
    printf("ok   xchg%d: counter %u\n", w, (unsigned)counter);
    return 0;
}

/* The exchange itself: the old value back, the new one stored, and only
 * the operand's own bytes touched. */
static int semantics(void)
{
    int bad = 0;
    uint32_t base = 0x1000;
    g_xbox_mem_offset = (ptrdiff_t)((uintptr_t)guest_mem - base);
    MEM32(base) = 0x11223344u;
    MEM32(base + 4) = 0xA5A5A5A5u;
    bad |= RECOMP_ATOMIC_XCHG32(XBOX_PTR(base), 0xDEADBEEFu) != 0x11223344u;
    bad |= MEM32(base) != 0xDEADBEEFu;
    bad |= RECOMP_ATOMIC_XCHG16(XBOX_PTR(base + 4), 0x1234u) != 0xA5A5u;
    bad |= RECOMP_ATOMIC_XCHG8(XBOX_PTR(base + 6), 0x56u) != 0xA5u;
    bad |= MEM32(base + 4) != 0xA5561234u;
    printf("%s exchange semantics\n", bad ? "FAIL" : "ok  ");
    return bad;
}

int main(void)
{
    int fails = semantics();
    g_xbox_mem_offset = (ptrdiff_t)((uintptr_t)guest_mem - LOCK_VA);
    fails += race(32);
    fails += race(16);
    fails += race(8);
    return fails ? 1 : 0;
}
