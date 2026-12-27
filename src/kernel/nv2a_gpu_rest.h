/*
 * nv2a_gpu_rest.h - let the GPU thread sleep while the title gives it nothing
 * to do (RECOMP_GPU_REST=1).
 *
 * The thread in xbox_memory_layout.c that plays the GPU's side of the register
 * handshakes polls the register file without a pause. It has to: a register is
 * plain memory, a store to it wakes nobody, and the title spins until the bit
 * it set is cleared. The price is one host core for as long as the title runs,
 * through menus, loading screens and every wait for a vblank.
 *
 * With the switch on, a store does wake it. After GPU_REST_SPIN_NS without GPU
 * work the register pages the title's requests go to are made read-only and
 * the thread sleeps. The next store to one of them faults on the thread that
 * made it. The fault handler opens the pages, wakes the GPU thread, waits
 * until it is up and lets the store run again. So one store takes some tens of
 * microseconds, and between a store and its answer nothing has changed: the
 * thread is polling by then, as it always was. The interrupt words need that.
 * They are write-1-to-clear, and a service routine reads them straight back.
 *
 * Reads never fault, the pages stay readable. A title that polls a word in RAM
 * instead (a fence or counter mirror, a DSP ack) waits at most one nap.
 *
 * Included by xbox_memory_layout.c, and by tests/nv2a_gpu_rest with a register
 * file and a GPU thread of its own.
 */
#ifndef NV2A_GPU_REST_H
#define NV2A_GPU_REST_H

#include "platform/host_time.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <signal.h>
#endif

/* Keep polling this long after the last work. Nearly every wait for the next
 * submission is either under 50 us or over 1 ms (ten titles, in play), so a
 * longer time would poll more and save hardly any wake. */
#ifndef GPU_REST_SPIN_NS
#define GPU_REST_SPIN_NS 200000ll
#endif
/* A store that submits nothing, to an interrupt word say, keeps it up for this
 * long: the vblank alone makes sixty a second. */
#ifndef GPU_REST_RING_NS
#define GPU_REST_RING_NS 100000ll
#endif
/* One nap. The pass after it moves KeTickCount, which counts milliseconds, and
 * the counters and mirrors that are polled in RAM. */
#ifndef GPU_REST_NAP_MS
#define GPU_REST_NAP_MS 1
#endif
/* No sleep this soon after start: a title puts its own fault handlers in place
 * then, and the one here has to be installed on top of them. */
#ifndef GPU_REST_START_NS
#define GPU_REST_START_NS 1000000000ull
#endif

#define GPU_REST_DMA_GET  0x800044u
#define GPU_REST_PGRAPH   0x400000u
#define GPU_REST_LEN      0x4000u   /* one page on a host with 16 KB pages */

/* Where the title's requests go: every register the GPU thread answers
 * (NV2A_ACK, NV2A_IDLE) and DMA_PUT. */
static const uint32_t GPU_REST_PAGES[] = {
    0x000000u,          /* PMC, PBUS, PFIFO */
    0x100000u,          /* PFB, the flush kick */
    GPU_REST_PGRAPH,
    0x600000u,          /* PCRTC */
    0x800000u,          /* USER, DMA_PUT */
};

static struct {
    char    *regs;              /* the register file; NULL while switched off */
    int      pgraph_trapped;    /* RECOMP_PGRAPH_TRAP owns PGRAPH's page */
    HANDLE   bell;              /* auto-reset, rung by the fault handler */
    HANDLE   timer;             /* Windows: keeps a nap to its 1 ms */
    DWORD    thread;            /* the GPU thread */
    int      handler;           /* the fault handler is installed */
    int      closed;            /* the pages are read-only */
    uint32_t get;               /* DMA_GET at the last pass */
    uint64_t busy_ns;           /* the last sign of GPU work */
    volatile LONG rung;         /* a store has opened the pages */
    volatile LONG asleep;
} s_rest;

static int gpu_rest_protect(DWORD prot)
{
    int ok = 1;

    for (size_t i = 0; i < sizeof GPU_REST_PAGES / sizeof GPU_REST_PAGES[0]; i++) {
        DWORD old;
        if (GPU_REST_PAGES[i] == GPU_REST_PGRAPH && s_rest.pgraph_trapped)
            continue;
        if (!VirtualProtect(s_rest.regs + GPU_REST_PAGES[i], GPU_REST_LEN, prot, &old))
            ok = 0;
    }
    return ok;
}

/* A store faulted at `addr`. Returns 1 when that was the doorbell and the
 * store can run again, 0 when the fault is somebody else's.
 *
 * The pages are opened before the bell is rung. The other way round a thread
 * held up in between could open them after the GPU thread had closed them
 * again, and nobody would know. */
static int gpu_rest_fault(uintptr_t addr)
{
    uintptr_t off = addr - (uintptr_t)s_rest.regs;
    uint64_t start;
    size_t i = 0;

    if (!s_rest.regs)
        return 0;
    while (off - GPU_REST_PAGES[i] >= GPU_REST_LEN)
        if (++i == sizeof GPU_REST_PAGES / sizeof GPU_REST_PAGES[0])
            return 0;
    if (!gpu_rest_protect(PAGE_READWRITE))
        return 0;
    InterlockedExchange(&s_rest.rung, 1);
    if (GetCurrentThreadId() == s_rest.thread)
        return 1;                       /* its own store: it is awake */
    SetEvent(s_rest.bell);
    /* Bounded, so a GPU thread the host does not schedule holds nothing up
     * for longer than it would hold up the title's own spin. It must not yield:
     * with every core busy that let the other threads go first for as long as
     * 0.4 s (Linux 6.18). */
    start = xbox_HostNowNs();
    while (s_rest.asleep && xbox_HostNowNs() - start < 2000000u)
        ;
    return 1;
}

#if defined(_WIN32)
static LONG CALLBACK gpu_rest_veh(PEXCEPTION_POINTERS ep)
{
    const EXCEPTION_RECORD *r = ep->ExceptionRecord;

    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION
            && r->ExceptionInformation[0] == 1      /* a write */
            && gpu_rest_fault((uintptr_t)r->ExceptionInformation[1]))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}

/* The handler is in place, first in the chain. */
static int gpu_rest_handler(void)
{
    if (!s_rest.handler)
        s_rest.handler = AddVectoredExceptionHandler(1, gpu_rest_veh) != NULL;
    return s_rest.handler;
}
#else
static struct sigaction s_rest_prev_segv, s_rest_prev_bus;

static void gpu_rest_signal(int sig, siginfo_t *si, void *ucv)
{
    const struct sigaction *prev =
        sig == SIGBUS ? &s_rest_prev_bus : &s_rest_prev_segv;

    if (gpu_rest_fault((uintptr_t)si->si_addr))
        return;
    if (prev->sa_handler == SIG_DFL || prev->sa_handler == SIG_IGN)
        signal(sig, SIG_DFL);   /* returning re-faults and dies by the signal */
    else if (prev->sa_flags & SA_SIGINFO)
        prev->sa_sigaction(sig, si, ucv);
    else
        prev->sa_handler(sig);
}

/* The handler is in place, on top of the title's. Asked before every nap: one
 * installed over it since knows nothing of the closed pages. */
static int gpu_rest_handler(void)
{
    struct sigaction sa, segv, bus;

    if (!s_rest.handler) {
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = gpu_rest_signal;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        s_rest.handler = sigaction(SIGSEGV, &sa, &s_rest_prev_segv) == 0
                      && sigaction(SIGBUS, &sa, &s_rest_prev_bus) == 0;
    }
    return s_rest.handler
        && sigaction(SIGSEGV, NULL, &segv) == 0 && segv.sa_sigaction == gpu_rest_signal
        && sigaction(SIGBUS, NULL, &bus) == 0 && bus.sa_sigaction == gpu_rest_signal;
}
#endif

static void gpu_rest_nap(void)
{
#if defined(_WIN32)
    /* A timeout of 1 ms lasts up to 15.6 ms unless the process has raised the
     * timer resolution, which only some vblank modes do. A high-resolution
     * timer keeps to it either way. */
    HANDLE any[2] = { s_rest.bell, s_rest.timer };
    LARGE_INTEGER due;

    due.QuadPart = -10000ll * GPU_REST_NAP_MS;
    if (SetWaitableTimer(s_rest.timer, &due, 0, NULL, NULL, FALSE))
        WaitForMultipleObjects(2, any, FALSE, INFINITE);
#else
    WaitForSingleObject(s_rest.bell, GPU_REST_NAP_MS);
#endif
}

/* Before the GPU thread starts. */
static void gpu_rest_init(void *regs)
{
    const char *on = getenv("RECOMP_GPU_REST");
    const char *watch = getenv("RECOMP_WATCH");
    const char *trap = getenv("RECOMP_PGRAPH_TRAP");

    s_rest.regs = NULL;
    if (!regs || !on || !*on || *on == '0')
        return;
    if (watch && *watch) {
        fprintf(stderr, "  GPU rest: off, RECOMP_WATCH protects pages of its own\n");
        return;
    }
    if (!s_rest.bell)
        s_rest.bell = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!s_rest.bell)
        return;
#if defined(_WIN32)
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    if (!s_rest.timer)
        s_rest.timer = CreateWaitableTimerExW(NULL, NULL,
                                              CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                              TIMER_ALL_ACCESS);
    if (!s_rest.timer) {
        /* Windows before 10 1803. Naps of 15.6 ms would show in the title. */
        fprintf(stderr, "  GPU rest: off, this Windows has no high-resolution"
                        " timer\n");
        return;
    }
#endif
    s_rest.pgraph_trapped = trap && *trap == '1';
    s_rest.closed = 0;
    s_rest.rung = 0;
    s_rest.get = 0;
    s_rest.busy_ns = xbox_HostNowNs() + GPU_REST_START_NS;
    s_rest.regs = (char *)regs;
    fprintf(stderr, "  GPU rest: the GPU thread sleeps while the title gives it"
                    " no work (RECOMP_GPU_REST)\n");
}

/* Once per pass of the GPU thread, before it looks at anything. */
static void gpu_rest(void)
{
    uint64_t now;
    uint32_t get;

    if (!s_rest.regs)
        return;
    now = xbox_HostNowNs();
    get = *(volatile uint32_t *)(s_rest.regs + GPU_REST_DMA_GET);
    if (s_rest.rung) {
        InterlockedExchange(&s_rest.rung, 0);
        s_rest.closed = 0;
        s_rest.busy_ns = now - GPU_REST_SPIN_NS + GPU_REST_RING_NS;
    }
    if (get != s_rest.get) {    /* the last pass did some, and may have been long */
        s_rest.get = get;
        s_rest.busy_ns = now;
    }
    if ((int64_t)(now - s_rest.busy_ns) < GPU_REST_SPIN_NS)
        return;
    if (!gpu_rest_handler()) {
        gpu_rest_protect(PAGE_READWRITE);
        s_rest.regs = NULL;
        fprintf(stderr, "  GPU rest: off, another fault handler was installed"
                        " after it\n");
        return;
    }
    if (!s_rest.closed) {
        s_rest.thread = GetCurrentThreadId();
        s_rest.closed = 1;
        gpu_rest_protect(PAGE_READONLY);
        return;     /* one more pass, for what was stored before they closed */
    }
    InterlockedExchange(&s_rest.asleep, 1);
    gpu_rest_nap();
    InterlockedExchange(&s_rest.asleep, 0);
}

#endif /* NV2A_GPU_REST_H */
