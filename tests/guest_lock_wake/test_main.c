/*
 * One wake per guest CPU hand-off (kernel_guest_cpu.c).
 *
 * Each waiter for the guest CPU sleeps on its own condition variable, and a
 * hand-off, a blocking release, a block or a priority change wakes only the
 * waiter that can take the CPU. The cases:
 *  - the FIFO (lock on, guest_sched off): a hand-off to a queue of four
 *    wakes them one at a time, none in vain;
 *  - guest_sched: a holder that raises and lowers its own priority inside
 *    short calls (CRI ADX's pattern) with a lower waiter queued wakes
 *    nobody, and the hand-off after it wakes the waiter once;
 *  - the hammer, both queues: six guest threads take turns through every
 *    kind of let-go (spin pass, NtYieldExecution, a back edge, a short call,
 *    a blocking call, a wait that blocks, a host wait), with a host thread
 *    changing their priorities and suspending and resuming them. Guest code
 *    never runs on two threads at once and every thread finishes. It runs
 *    twice: at the 2 ms poll, where waits time out all the time, and with a
 *    30 s poll, where a wake the change should have sent and did not is a
 *    hang the watchdog fails.
 * tests/posix_ctest.sh also builds this under ThreadSanitizer
 * (guest_lock_wake_tsan).
 */
#include "kernel.h"
#include "recomp_env.h"
#include "xbox_memory_layout.h"
#include "platform/host_time.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define GLW_TSAN 1
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#define GLW_TSAN 1
#endif
#ifdef GLW_TSAN
/* The compat CreateThread makes joinable pthreads that nothing joins: a
 * handle's pthread_t must stay valid for SetThreadPriority or
 * TerminateThread after the thread ends, and Win32 has no join. TSan reports each
 * one as a leak, and on macOS any report aborts at exit, so only races
 * fail this build. */
const char *__tsan_default_options(void);
const char *__tsan_default_options(void) { return "report_thread_leaks=0"; }
#endif

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#define OBJ_MAIN 0x80010000u
#define OBJ(i)   (0x80020000u + (uint32_t)(i) * 0x200u)
#define WORKERS  6

static int failures;
static volatile LONG s_watch_ms = 120000;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    fflush(stdout);
    if (!ok) failures++;
}

static int32_t preempt_flag(void)
{
    return (int32_t)InterlockedCompareExchange(
        (volatile LONG *)&g_xbox_guest_cpu_preempt, 0, 0);
}

static void config(const char *lock, const char *sched)
{
    recomp_env_set(RENV_GUEST_LOCK, lock);
    recomp_env_set(RENV_GUEST_SCHED, sched);
    recomp_env_set(RENV_GUEST_QUANTUM, NULL);
    xbox_GuestCpuReloadConfig();
}

static int waiters(void)
{
    return (int)InterlockedCompareExchange((volatile LONG *)&g_xbox_guest_cpu_waiters, 0, 0);
}

static int wait_waiters(int n, int ms)
{
    uint64_t t0 = xbox_HostNowNs();
    while (waiters() != n) {
        if (xbox_HostNowNs() - t0 > (uint64_t)ms * 1000000ull)
            return 0;
        Sleep(1);
    }
    return 1;
}

static void join(HANDLE t)
{
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}

static DWORD WINAPI watchdog(LPVOID unused)
{
    (void)unused;
    for (;;) {
        Sleep(1000);
        if (InterlockedExchangeAdd(&s_watch_ms, -1000) <= 1000)
            break;
    }
    fprintf(stderr, "guest_lock_wake: watchdog: a case hung (a lost wake?)\n");
    fflush(stderr);
    _Exit(1);
    return 0;
}

static void watch(int ms)
{
    InterlockedExchange(&s_watch_ms, ms);
}

/* ── One wake per hand-off ────────────────────────────────────────── */

static volatile LONG s_ran[WORKERS + 1];

static DWORD WINAPI queued(LPVOID p)
{
    int id = (int)(intptr_t)p;

    if (xbox_GuestSchedOn())
        xbox_GuestSchedBind(OBJ(id));
    xbox_GuestCpuJoin();
    InterlockedExchange(&s_ran[id], 1);
    xbox_GuestCpuPart();
    return 0;
}

static void fifo_one_wake(void)
{
    HANDLE t[4];
    long sent0, vain0, sent1, vain1;
    int i, ok = 1;

    config("1", NULL);
    memset((void *)s_ran, 0, sizeof s_ran);
    xbox_GuestCpuJoin();
    for (i = 0; i < 4; i++) {
        t[i] = CreateThread(NULL, 0, queued, (LPVOID)(intptr_t)(i + 1), 0, NULL);
        ok &= wait_waiters(i + 1, 5000);     /* in ticket order */
    }
    check(ok, "fifo: four threads queue");
    xbox_GuestCpuWakeStats(&sent0, &vain0, NULL);
    /* The holder hands over and queues behind the four; each of them runs
     * once and parts, handing over to the next. */
    xbox_GuestCpuYield(0x1000);
    for (i = 0; i < 4; i++)
        join(t[i]);
    xbox_GuestCpuWakeStats(&sent1, &vain1, NULL);
    check(s_ran[1] && s_ran[2] && s_ran[3] && s_ran[4] && xbox_GuestCpuHeld(),
          "fifo: all four ran and the holder has the CPU back");
    printf("    wakes sent %ld, in vain %ld\n", sent1 - sent0, vain1 - vain0);
    check(sent1 - sent0 == 5, "fifo: five hand-offs, five wakes (one each)");
    /* A broadcast woke 4+3+2+1 = 10 waiters to five hand-offs: five in vain.
     * A spurious wake of the host's own condition variable is allowed. */
    check(vain1 - vain0 <= 1, "fifo: no waiter woken for a CPU it could not take");
    xbox_GuestCpuPart();
}

static void sched_kick_kept(void)
{
    HANDLE t;
    long sent0, kept0, sent1, kept1, vain0, vain1;
    int i;

    config("1", "1");
    memset((void *)s_ran, 0, sizeof s_ran);
    /* A short call stays short however slow the host. */
    xbox_GuestSchedTestWindows(10000000000ull, 0);
    xbox_GuestSchedThreadNew(OBJ_MAIN);
    xbox_GuestSchedSetBase(OBJ_MAIN, 1);            /* 9, ADX's worker */
    xbox_GuestSchedBind(OBJ_MAIN);
    xbox_GuestCpuJoin();
    xbox_GuestSchedThreadNew(OBJ(1));               /* a waiter at 8 */
    t = CreateThread(NULL, 0, queued, (LPVOID)(intptr_t)1, 0, NULL);
    check(wait_waiters(1, 5000), "kick: a waiter at 8 queues behind a holder at 9");
    xbox_GuestCpuWakeStats(&sent0, &vain0, &kept0);
    for (i = 0; i < 200; i++) {
        /* KeSetBasePriorityThread on itself: up to 15, back to 9. */
        xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 143);
        xbox_GuestSchedSetBase(OBJ_MAIN, 16);
        xbox_GuestCpuAcquire();
        xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, 143);
        xbox_GuestSchedSetBase(OBJ_MAIN, 1);
        xbox_GuestCpuAcquire();
    }
    xbox_GuestCpuWakeStats(&sent1, &vain1, &kept1);
    printf("    wakes sent %ld, in vain %ld, kicks kept %ld\n",
           sent1 - sent0, vain1 - vain0, kept1 - kept0);
    check(sent1 == sent0 && kept1 - kept0 == 400 && !s_ran[1],
          "kick: 400 raises and lowers inside short calls wake nobody");
    check(vain1 - vain0 <= 1, "kick: the waiter was not woken for nothing");
    xbox_GuestSchedSetBase(OBJ_MAIN, 0);
    check(xbox_GuestCpuYield(0x2000) == 1 && s_ran[1], "kick: the hand-off after it runs the waiter");
    xbox_GuestCpuWakeStats(&sent1, NULL, NULL);
    check(sent1 - sent0 >= 1 && sent1 - sent0 <= 2,
          "kick: with a wake for it (and one back for the holder)");
    join(t);
    xbox_GuestCpuPart();
    xbox_GuestSchedTestWindows(0, 0);
}

/* ── The hammer ───────────────────────────────────────────────────── */

#if defined(__SANITIZE_THREAD__)
#define ITERS 800
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define ITERS 800
#endif
#endif
#ifndef ITERS
#define ITERS 4000
#endif

static volatile LONG s_in_guest, s_overlap, s_done, s_work[WORKERS];
static volatile LONG s_stop_meddler;
static int s_sched_on;

/* Guest code: no other guest thread may be inside at the same time. */
static void guest_code(int id)
{
    if (InterlockedIncrement(&s_in_guest) != 1)
        InterlockedIncrement(&s_overlap);
    InterlockedIncrement(&s_work[id]);
    InterlockedDecrement(&s_in_guest);
}

static uint32_t rnd(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

static void kernel_call(uint32_t ordinal)
{
    xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, ordinal);
}

static DWORD WINAPI hammer_worker(LPVOID p)
{
    int id = (int)(intptr_t)p, i;
    uint32_t r = 0x9E3779B9u * (uint32_t)(id + 1);

    if (s_sched_on)
        xbox_GuestSchedBind(OBJ(id));
    xbox_GuestCpuJoin();
    for (i = 0; i < ITERS; i++) {
        guest_code(id);
        switch (rnd(&r) % 9) {
        case 0:                                     /* a lowered spin pass */
            xbox_GuestCpuYield(0x10000 + (uint32_t)id);
            break;
        case 1:                                     /* NtYieldExecution */
            kernel_call(238);
            xbox_GuestCpuAcquire();
            break;
        case 2:                                     /* a back edge */
            if (preempt_flag())
                xbox_GuestCpuPreempt(0x20000 + (uint32_t)id);
            break;
        case 3:                                     /* KfLowerIrql: returns at once */
            kernel_call(161);
            xbox_GuestCpuAcquire();
            break;
        case 4:                                     /* NtReadFile: may block */
            kernel_call(219);
            if (rnd(&r) & 1)
                SwitchToThread();
            xbox_GuestCpuAcquire();
            break;
        case 5:                                     /* a wait that blocks */
            kernel_call(159);
            xbox_GuestCpuBlocked();
            SwitchToThread();
            xbox_GuestCpuAcquire();
            break;
        case 6:                                     /* a host wait (a vblank) */
            xbox_GuestCpuRelease(XBOX_GUEST_CPU_HOST, 0x30000);
            xbox_GuestCpuAcquire();
            break;
        case 7:                                     /* ADX: raise, then lower */
            kernel_call(143);
            if (s_sched_on)
                xbox_GuestSchedSetBase(OBJ(id), 16);
            xbox_GuestCpuAcquire();
            guest_code(id);
            kernel_call(143);
            if (s_sched_on)
                xbox_GuestSchedSetBase(OBJ(id), (LONG)(id % 3) - 1);
            xbox_GuestCpuAcquire();
            break;
        default:                                    /* KeDelayExecutionThread(0) */
            kernel_call(99);
            xbox_GuestCpuAcquire();
            break;
        }
    }
    InterlockedIncrement(&s_done);
    xbox_GuestCpuPart();
    return 0;
}

/* A host thread (a bridge on another thread, the way a guest thread's
 * kernel call reaches another's priority and suspend count): changes the
 * workers' priorities and suspends and resumes them, never leaving one
 * suspended. It is not a guest thread, so it never waits for the CPU and
 * a suspend never chains into a deadlock the title made. */
static DWORD WINAPI meddler(LPVOID unused)
{
    uint32_t r = 0x12345678u;
    static const LONG incs[] = { -2, 0, 1, 2, 16 };

    (void)unused;
    while (!InterlockedCompareExchange(&s_stop_meddler, 0, 0)) {
        int id = (int)(rnd(&r) % WORKERS);
        if (rnd(&r) & 1) {
            xbox_GuestSchedSetBase(OBJ(id), incs[rnd(&r) % 5]);
        } else {
            xbox_GuestSchedSuspend(OBJ(id), 1, NULL);
            if (rnd(&r) & 1)
                SwitchToThread();
            xbox_GuestSchedSuspend(OBJ(id), -1, NULL);
        }
        if ((rnd(&r) & 7) == 0)
            Sleep(0);
    }
    return 0;
}

static void hammer(const char *what, int sched, DWORD poll_ms)
{
    HANDLE t[WORKERS], m = NULL;
    char line[120];
    long sent0, vain0, sent1, vain1;
    uint64_t t0;
    int i, all = 1;

    config("1", sched ? "1" : NULL);
    s_sched_on = sched;
    xbox_GuestCpuTestPoll(poll_ms);
    xbox_GuestSchedTestWindows(0, poll_ms > 100 ? 3600000000000ull : 0);
    s_overlap = s_done = s_stop_meddler = 0;
    memset((void *)s_work, 0, sizeof s_work);
    xbox_GuestCpuWakeStats(&sent0, &vain0, NULL);
    t0 = xbox_HostNowNs();
    for (i = 0; i < WORKERS; i++) {
        if (sched) {
            xbox_GuestSchedThreadNew(OBJ(i));
            xbox_GuestSchedSetBase(OBJ(i), (LONG)(i % 3) - 1);
        }
        t[i] = CreateThread(NULL, 0, hammer_worker, (LPVOID)(intptr_t)i, 0, NULL);
    }
    if (sched)
        m = CreateThread(NULL, 0, meddler, NULL, 0, NULL);
    for (i = 0; i < WORKERS; i++)
        join(t[i]);
    InterlockedExchange(&s_stop_meddler, 1);
    if (m)
        join(m);
    xbox_GuestCpuWakeStats(&sent1, &vain1, NULL);
    for (i = 0; i < WORKERS; i++)
        all &= s_work[i] >= ITERS;
    printf("    %s: %.2f s, wakes sent %ld, in vain %ld\n", what,
           (xbox_HostNowNs() - t0) / 1e9, sent1 - sent0, vain1 - vain0);
    snprintf(line, sizeof line, "%s: every thread finished its turns", what);
    check(s_done == WORKERS && all, line);
    snprintf(line, sizeof line, "%s: guest code never ran on two threads", what);
    check(s_overlap == 0, line);
    snprintf(line, sizeof line, "%s: no thread holds or waits for the CPU after", what);
    check(waiters() == 0 && xbox_GuestCpuOwner() == 0, line);
    xbox_GuestCpuTestPoll(0);
    xbox_GuestSchedTestWindows(0, 0);
    if (sched)
        for (i = 0; i < WORKERS; i++)
            xbox_GuestSchedThreadGone(OBJ(i));
}

int main(int argc, char **argv)
{
    HANDLE wd;
    int rounds = argc > 1 ? atoi(argv[1]) : 1, r;

    wd = CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    CloseHandle(wd);

    printf("guest_lock_wake\n");
    watch(60000);
    fifo_one_wake();
    watch(60000);
    sched_kick_kept();
    for (r = 0; r < rounds; r++) {
        /* At the 2 ms poll a slow host (TSan) takes a while; with the long
         * poll a lost wake stalls a thread for 30 s and the watchdog
         * fires first. */
        watch(240000);
        hammer("hammer fifo, 2 ms poll", 0, 0);
        watch(240000);
        hammer("hammer sched, 2 ms poll", 1, 0);
        watch(25000);
        hammer("hammer fifo, 30 s poll", 0, 30000);
        watch(25000);
        hammer("hammer sched, 30 s poll", 1, 30000);
    }
    watch(60000);
    xbox_GuestCpuReport();
    config(NULL, NULL);

    if (failures) {
        printf("guest_lock_wake: %d failure(s)\n", failures);
        return 1;
    }
    printf("guest_lock_wake: ok\n");
    return 0;
}
