/*
 * RECOMP_GPU_REST=1: the GPU thread sleeps while the title gives it no work,
 * and a store to a register it answers wakes it (src/kernel/nv2a_gpu_rest.h).
 *
 *   steps    One thread, one call at a time, on a register file of its own:
 *            what closes the pages, what opens them, what needs no waking,
 *            and whose faults are whose.
 *   threads  A GPU thread against three threads that store at random moments,
 *            for two seconds and until it has slept often enough: some hosts
 *            take tens of milliseconds to wake a thread. A nap lasts a minute
 *            here, so a store that failed to wake the thread waits for its
 *            answer until the test gives up on it.
 *   runtime  The switch in the real memory layout, on the synthetic XBE from
 *            tools/conformance: an idle runtime uses next to no CPU, KeTickCount
 *            still counts, and the next kickoff is answered.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

static int s_nap_ms = 60000;
#define GPU_REST_NAP_MS   s_nap_ms
#define GPU_REST_START_NS 0ull
#include "nv2a_gpu_rest.h"

#include <time.h>

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#define FILE_SIZE  0x1000000u           /* the NV2A aperture */
#define DMA_PUT    0x800040u
#define DMA_GET    0x800044u
#define PFB_FLUSH  0x100410u
#define PGRAPH_INTR 0x400100u
/* Every word the GPU thread answers by clearing it. */
static const uint32_t ACKED[] = { 0x000100u, 0x001100u, 0x002100u, PFB_FLUSH,
                                  PGRAPH_INTR, 0x600100u };
#define N_ACKED (sizeof ACKED / sizeof ACKED[0])

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    fflush(stdout);
    if (!ok)
        failures++;
}

static void env(const char *name, const char *v)
{
#ifdef _WIN32
    _putenv_s(name, v ? v : "");
#else
    if (v) setenv(name, v, 1); else unsetenv(name);
#endif
}

static char *s_file;

static volatile LONG *reg(uint32_t off) { return (volatile LONG *)(s_file + off); }

/* ── steps ─────────────────────────────────────────────────── */

/* The title's own handler, there first: it gets what is not the doorbell's. */
static char *s_foreign;
static volatile int s_foreign_faults;

static void foreign_open(void)
{
    DWORD old;
    s_foreign_faults++;
    VirtualProtect(s_foreign, 0x10000, PAGE_READWRITE, &old);
}

#ifdef _WIN32
static LONG CALLBACK title_handler(PEXCEPTION_POINTERS ep)
{
    uintptr_t a = ep->ExceptionRecord->ExceptionInformation[1];
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION
            || a < (uintptr_t)s_foreign || a >= (uintptr_t)s_foreign + 0x10000)
        return EXCEPTION_CONTINUE_SEARCH;
    foreign_open();
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void title_installs_handler(void) { AddVectoredExceptionHandler(1, title_handler); }
#else
static void title_handler(int sig, siginfo_t *si, void *uc)
{
    uintptr_t a = (uintptr_t)si->si_addr;
    (void)uc;
    if (a < (uintptr_t)s_foreign || a >= (uintptr_t)s_foreign + 0x10000)
        signal(sig, SIG_DFL);
    else
        foreign_open();
}
static void title_installs_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = title_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}
#endif

/* Calls gpu_rest until the pages are closed, never once more: that call would
 * sleep. Returns the number of calls, 0 when it gives up. */
static int until_closed(void)
{
    uint64_t end = xbox_HostNowNs() + 5000000000ull;
    int n = 0;

    while (!s_rest.closed) {
        if (xbox_HostNowNs() > end)
            return 0;
        gpu_rest();
        n++;
    }
    s_rest.thread = 0;      /* what this thread stores next is the title's */
    return n;
}

static void steps(void)
{
    volatile char *cell;    /* or the compiler moves the store past the check */
    DWORD old;
    uint64_t t;
    size_t i;
    int ok;

    s_foreign = VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    title_installs_handler();

    env("RECOMP_GPU_REST", NULL);
    gpu_rest_init(s_file);
    gpu_rest();
    check(!s_rest.regs, "off by default");
    env("RECOMP_GPU_REST", "0");
    gpu_rest_init(s_file);
    check(!s_rest.regs, "RECOMP_GPU_REST=0 is off");
    env("RECOMP_GPU_REST", "1");
    env("RECOMP_WATCH", "0x80000");
    gpu_rest_init(s_file);
    check(!s_rest.regs, "off beside RECOMP_WATCH");
    env("RECOMP_WATCH", NULL);

    gpu_rest_init(s_file);
    check(s_rest.regs != NULL, "RECOMP_GPU_REST=1 is on");
#ifdef _WIN32
    /* Nothing here has raised the timer resolution, so a nap that went by the
     * system tick would take 15.6 ms and these 780. */
    s_nap_ms = 1;
    t = xbox_HostNowNs();
    for (i = 0; i < 50; i++)
        gpu_rest_nap(GPU_REST_NAP_MS);
    t = xbox_HostNowNs() - t;
    s_nap_ms = 60000;
    printf("  50 naps of 1 ms took %.0f ms\n", (double)t / 1e6);
    check(t < 400000000ull, "a nap keeps to its length at the default timer resolution");
    gpu_rest_init(s_file);                  /* the spin time starts again */
#endif
    check(until_closed() > 1, "closes the pages when nothing happens");
    *reg(DMA_PUT) = 0x1000;
    gpu_rest();
    t = xbox_HostNowNs();                   /* the GPU takes its time over it */
    while (xbox_HostNowNs() - t < 2 * GPU_REST_SPIN_NS)
        ;
    *reg(DMA_GET) = 0x1000;
    t = xbox_HostNowNs();
    check(until_closed() > 1 && xbox_HostNowNs() - t >= GPU_REST_SPIN_NS
              && *reg(DMA_PUT) == 0x1000,
          "a submission opens them, for the whole spin time after its end");
    for (ok = 1, i = 0; i < N_ACKED; i++)
        ok &= *reg(ACKED[i]) == 0;
    check(ok && *reg(DMA_PUT) == 0x1000 && s_rest.closed && !s_rest.rung,
          "reads of closed registers ring nothing");
    for (ok = 1, i = 0; i <= N_ACKED; i++) {
        uint32_t r = i < N_ACKED ? ACKED[i] : DMA_PUT;
        ok &= until_closed() > 0 || s_rest.closed;
        *reg(r) = 0x55;
        ok &= s_rest.rung == 1 && *reg(r) == 0x55;
        gpu_rest();
        ok &= !s_rest.closed && !s_rest.rung;
    }
    check(ok, "a store to each answered register rings, and is not lost");
    until_closed();
    *reg(0x600800) = 0x55;                  /* PCRTC_START: same page */
    *reg(0x009000) = 0x55;                  /* PTIMER: not one of the pages */
    check(s_rest.rung && *reg(0x600800) == 0x55 && *reg(0x009000) == 0x55,
          "other registers keep their stores");

    /* A kickoff as a title makes them while it waits for a flip. Both
     * registers are as the loop above left them. */
    gpu_rest();
    until_closed();
#ifdef GPU_REST_DECODE
    *reg(PFB_FLUSH) = 0x10055;
    ok = *reg(PFB_FLUSH) == 0x55;
#if defined(__linux__) && defined(__x86_64__)
    __asm__ ("orl $0x10000, %0" : "+m"(*reg(PFB_FLUSH)) : : "cc");  /* clang's */
    ok &= *reg(PFB_FLUSH) == 0x55;
#endif
    *reg(DMA_PUT) = 0x55;
    check(ok && *reg(DMA_PUT) == 0x55 && s_rest.closed && !s_rest.rung,
          "a kickoff without work is answered and rings nothing");
#endif
    *(volatile uint16_t *)reg(DMA_PUT) = 0x66;
    check(s_rest.rung && *reg(DMA_PUT) == 0x66, "a 16-bit store is not lost");
    s_rest.held = 1;
    gpu_rest();
    until_closed();
    *reg(PFB_FLUSH) = 0x10055;
    check(s_rest.rung && *reg(PFB_FLUSH) == 0x10055,
          "with a flip held, a flush stays unanswered");
    s_rest.held = 0;

    gpu_rest();
    until_closed();
    *reg(DMA_PUT) = 0x77;
    s_rest.ringing = 1;                     /* the GPU thread has its core */
    gpu_rest();
    check(s_rest.closed && !s_rest.rung, "while the title still rings, they close at once");
    s_rest.ringing = 0;

    *reg(0x600800) = 0x66;
    s_rest.waiting = 1;                     /* as if it had not run since */
    while (s_rest.waiting)
        gpu_rest();
    check(!s_rest.closed, "they stay open for a store that has yet to run");
    until_closed();
    check(s_rest.closed && *reg(0x600800) == 0x66, "and close after it");

    VirtualProtect(s_foreign, 0x10000, PAGE_NOACCESS, &old);
    cell = s_foreign + 0x1234;
    *cell = 1;
    check(s_foreign_faults == 1 && *cell == 1 && !s_rest.rung,
          "a fault elsewhere goes to the title's handler");

    *reg(DMA_PUT) = 0x2000;
    gpu_rest();
    env("RECOMP_PGRAPH_TRAP", "1");
    gpu_rest_init(s_file);
    until_closed();
    *reg(PGRAPH_INTR) = 1;
    ok = !s_rest.rung;
    *reg(PFB_FLUSH) = 1;
    check(ok && s_rest.rung, "RECOMP_PGRAPH_TRAP keeps PGRAPH's page to itself");
    env("RECOMP_PGRAPH_TRAP", NULL);

#ifndef _WIN32
    gpu_rest_init(s_file);
    until_closed();
    title_installs_handler();               /* over the doorbell's */
    gpu_rest();
    check(!s_rest.regs, "a handler installed over it switches it off");
    *reg(PFB_FLUSH) = 2;                    /* would end the process */
    check(*reg(PFB_FLUSH) == 2, "and leaves the pages open");
#endif
}

/* ── threads ───────────────────────────────────────────────── */

#define ENOUGH_CLOSINGS 20
static volatile LONG s_stop, s_closings, s_late;

static DWORD WINAPI gpu_thread(LPVOID unused)
{
    int was = 0;

    (void)unused;
    while (!s_stop) {
        LONG put;
        gpu_rest();
        if (s_rest.closed && !was)
            s_closings++;
        was = s_rest.closed;
        for (size_t i = 0; i < N_ACKED; i++) {
            LONG v = *reg(ACKED[i]);
            if (v)
                InterlockedAnd(reg(ACKED[i]), ~v);
        }
        put = *reg(DMA_PUT);
        if (*reg(DMA_GET) != put)
            *reg(DMA_GET) = put;
    }
    return 0;
}

/* Waits for an answer; a minute's nap makes a missed doorbell late. */
static int answered(volatile LONG *r, LONG mask, LONG want)
{
    uint64_t end = xbox_HostNowNs() + 20000000000ull;

    while ((*r & mask) != want)
        if (xbox_HostNowNs() > end)
            return 0;
    return 1;
}

static DWORD WINAPI title_thread(LPVOID arg)
{
    LONG bit = (LONG)1 << (int)(intptr_t)arg;
    uint32_t rnd = 0x9E3779B9u * (uint32_t)((intptr_t)arg + 1);
    uint64_t start = xbox_HostNowNs(), ran;

    while (!s_late && ((ran = xbox_HostNowNs() - start) < 2000000000ull
                       || (s_closings <= ENOUGH_CLOSINGS && ran < 60000000000ull))) {
        uint64_t gap;
        rnd = rnd * 1664525u + 1013904223u;
        /* From none to three spin times: before, just as and after it naps. */
        gap = xbox_HostNowNs() + (rnd >> 8) % (3u * (uint32_t)GPU_REST_SPIN_NS);
        while (xbox_HostNowNs() < gap)
            ;
        if (arg == 0 && (rnd & 1)) {        /* one thread owns the ring */
            LONG put = 0x1000 + (LONG)(rnd >> 12) * 4;
            *reg(PFB_FLUSH) |= 0x10000;
            if (!answered(reg(PFB_FLUSH), 0x10000, 0))
                s_late = 1;
            *reg(DMA_PUT) = put;
            if (!answered(reg(DMA_GET), -1, put))
                s_late = 1;
        } else {
            volatile LONG *r = reg(ACKED[(rnd >> 4) % N_ACKED]);
            InterlockedOr(r, bit);
            if (!answered(r, bit, 0))
                s_late = 1;
        }
    }
    return 0;
}

static void threads(void)
{
    HANDLE gpu, t[3];
    uint64_t end;

    env("RECOMP_GPU_REST", "1");
    gpu_rest_init(s_file);
    gpu = CreateThread(NULL, 0, gpu_thread, NULL, 0, NULL);
    end = xbox_HostNowNs() + 20000000000ull;
    while (!s_rest.asleep && xbox_HostNowNs() < end)
        Sleep(1);
    check(s_rest.asleep, "the GPU thread sleeps");
    for (int i = 0; i < 3; i++)
        t[i] = CreateThread(NULL, 0, title_thread, (LPVOID)(intptr_t)i, 0, NULL);
    for (int i = 0; i < 3; i++) {
        WaitForSingleObject(t[i], INFINITE);
        CloseHandle(t[i]);
    }
    printf("  it closed the pages %ld times\n", (long)s_closings);
    check(!s_late, "every store was answered");
    check(s_closings > ENOUGH_CLOSINGS, "and it slept in between");
    s_stop = 1;
    *reg(PFB_FLUSH) = 1;                    /* ends the last nap */
    WaitForSingleObject(gpu, INFINITE);
    CloseHandle(gpu);
}

/* ── runtime ───────────────────────────────────────────────── */

/* CPU time of the whole process in ms. This thread sleeps meanwhile. */
static double cpu_ms(void)
{
#ifdef _WIN32
    FILETIME c, e, k, u;
    ULARGE_INTEGER a, b;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    a.LowPart = k.dwLowDateTime; a.HighPart = k.dwHighDateTime;
    b.LowPart = u.dwLowDateTime; b.HighPart = u.dwHighDateTime;
    return (double)(a.QuadPart + b.QuadPart) / 1e4;
#else
    return clock() * 1000.0 / CLOCKS_PER_SEC;
#endif
}

/* As D3D does it: the flush, its answer, then DMA_PUT. */
static int kick(uint32_t put)
{
    volatile uint32_t *flush = xbox_Nv2aRegPtr(PFB_FLUSH);
    uint64_t end = xbox_HostNowNs() + 5000000000ull;

    *flush |= 0x10000u;
    while (*flush & 0x10000u)
        if (xbox_HostNowNs() > end)
            return 0;
    *xbox_Nv2aRegPtr(DMA_PUT) = put;
    while (*xbox_Nv2aRegPtr(DMA_GET) != put)
        if (xbox_HostNowNs() > end)
            return 0;
    return 1;
}

static void runtime(const char *xbe)
{
    FILE *f = fopen(xbe, "rb");
    volatile uint32_t *ticks;
    uint32_t t0;
    void *image;
    double cpu;
    long n;

    check(f != NULL, "the synthetic XBE is there");
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    image = malloc((size_t)n);
    if (fread(image, 1, (size_t)n, f) != (size_t)n)
        n = 0;
    fclose(f);
    env("RECOMP_GPU_REST", "1");
    if (!xbox_MemoryLayoutInit(image, (size_t)n)) {
        check(0, "memory layout");
        return;
    }
    check(kick(0x1000), "a kickoff is answered");
    Sleep(100);
    ticks = (volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                                  + xbox_GetMemoryOffset());
    t0 = *ticks;
    cpu = cpu_ms();
    Sleep(500);
    cpu = cpu_ms() - cpu;
    printf("  an idle runtime used %.0f ms of CPU in 500 ms\n", cpu);
    check(cpu < 250, "the GPU thread rests");
    check(*ticks - t0 > 300, "KeTickCount still counts");
    check(kick(0x1010), "and the next kickoff is answered");
    xbox_MemoryLayoutShutdown();
    free(image);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "steps";

    setvbuf(stdout, NULL, _IONBF, 0);
    s_file = VirtualAlloc(NULL, FILE_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!s_file)
        return 2;
    if (!strcmp(mode, "threads"))
        threads();
    else if (!strcmp(mode, "runtime"))
        runtime(argc > 2 ? argv[2] : "");
    else
        steps();
    printf(failures ? "nv2a_gpu_rest %s: %d FAILED\n" : "nv2a_gpu_rest %s: ok\n",
           mode, failures);
    return failures != 0;
}
