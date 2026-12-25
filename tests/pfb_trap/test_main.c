/*
 * The PFB flush trap and the GPU thread's idle wait (RECOMP_NV2A_PFB_TRAP=1).
 *
 * XDK D3D's KickOff sets 0x100410 bit 16, spins until it clears, then writes
 * DMA_PUT. Played here by the test's main thread against the real memory
 * layout, on the synthetic XBE from tools/conformance. No title and no game
 * files.
 *
 * One process per mode, because the switches are read once:
 *
 *   on         1. The flush reads back clear at once, and the page's other
 *                 registers keep what is written.
 *              2. With nothing submitted, the process uses little CPU time.
 *              3. A DMA_PUT nobody announced is taken when the idle wait ends.
 *              4. A kickoff wakes the thread, so it is taken sooner. This
 *                 one needs a free core.
 *   held       RECOMP_FLIP_PACING=1 with vblanks: flips are held to the
 *              vblank count as without the trap, and a KickOff that meets a
 *              held flip reads the flush bit a few times, not millions.
 *   undecoded  An access the decoder does not cover (a 16-byte store) goes
 *              through, the trap goes off, and the thread answers the flush.
 *              Threads that read the page at that moment go on.
 *   off        No switch: the thread answers the flush in plain memory. Its
 *              CPU time is printed for comparison.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <emmintrin.h>
#endif

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_esp;

#define PFB_CFG0   0x100200u
#define PFB_WBC    0x100410u
#define FLUSH      0x00010000u
#define DMA_PUT    0x800040u
#define DMA_GET    0x800044u
#define RING       0x00200000u              /* physical; the CPU's view is below */

/* Zero bytes in the stand-in XBE's header page: a TLS directory with no data,
 * so that the kernel's timer thread gets a TIB (as in tests/kernel_thread_tib). */
#define TLS_DIR_VA          0x00010F00u
#define XBE_TLS_ADDR_OFFSET 0x012C

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        failures++;
}

static volatile uint32_t *reg(uint32_t off) { return xbox_Nv2aRegPtr(off); }

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

#ifdef _WIN32
static double now_ms(void)
{
    LARGE_INTEGER f, c;

    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static double cpu_ms(void)
{
    FILETIME created, exited, kernel, user;

    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    return ((double)kernel.dwLowDateTime + (double)user.dwLowDateTime
            + ((double)kernel.dwHighDateTime + (double)user.dwHighDateTime) * 4294967296.0)
           / 10000.0;
}

/* Cores the process uses while the title submits nothing. */
static double idle_cores(void)
{
    double wall = now_ms(), cpu = cpu_ms();

    Sleep(600);
    cpu = cpu_ms() - cpu;
    return cpu / (now_ms() - wall);
}

/* KickOff's first half. Returns how often the bit was read as set. */
static unsigned long flush(void)
{
    unsigned long busy = 0;
    double t0 = now_ms();

    *reg(PFB_WBC) |= FLUSH;
    while ((*reg(PFB_WBC) & FLUSH) && now_ms() - t0 < 1000.0)
        busy++;
    return busy;
}

/* Until the thread has taken everything up to `put`. */
static double wait_get(uint32_t put)
{
    double t0 = now_ms();

    while (*reg(DMA_GET) != put && now_ms() - t0 < 1000.0)
        YieldProcessor();
    return now_ms() - t0;
}

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/* The median time from a DMA_PUT write to DMA_GET, over submissions that each
 * find the thread idle. Sleep ends on the timer interrupt that ends the
 * thread's wait too, so the rounds are spread over the 1 ms that follows. */
enum { ROUNDS = 100 };
static double submit_rounds(int with_flush)
{
    static uint32_t put = RING;
    double ms[ROUNDS], t0;
    int i;

    for (i = 0; i < ROUNDS; i++) {
        Sleep(2);
        t0 = now_ms();
        while (now_ms() - t0 < (double)i / ROUNDS)
            YieldProcessor();
        put += 16;
        if (with_flush)
            flush();
        *reg(DMA_PUT) = put;
        ms[i] = wait_get(put);
    }
    qsort(ms, ROUNDS, sizeof ms[0], cmp);
    return ms[ROUNDS / 2];
}

static void run_on(void)
{
    double cores, unannounced, kickoff;

    check(xbox_Nv2aPfbTrapOn() == 1, "the trap is on");

    *reg(PFB_WBC) |= FLUSH;
    check(!(*reg(PFB_WBC) & FLUSH), "1. the flush reads back clear at once");
    *reg(PFB_CFG0) = 0x12345678u;
    check(*reg(PFB_CFG0) == 0x12345678u, "   another PFB register keeps what is written");

    cores = idle_cores();
    printf("   idle: %.2f cores\n", cores);
    check(cores < 0.25, "2. idle, the process uses under a quarter of a core");

    unannounced = submit_rounds(0);
    kickoff = submit_rounds(1);
    printf("   DMA_PUT to DMA_GET, median: %.3f ms, after a flush %.3f ms\n",
           unannounced, kickoff);
    check(unannounced < 500.0, "3. a DMA_PUT without a flush is taken");
    check(kickoff < unannounced / 2, "4. a kickoff wakes the thread and is taken sooner");
}

static uint32_t *guest(uint32_t va)
{
    return (uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

/* The kernel's timer thread raises the vblanks, and the title's first
 * KeSetTimer starts it. */
static int start_vblanks(void)
{
    enum { ORD_KE_SET_TIMER = 149, TIMER = 0x1000, STACK = 0x2000 };
    uint32_t block = xbox_HeapAlloc(0x4000, 4096), *sp;
    recomp_func_t set_timer;
    uint32_t vbl;
    double t0;

    if (!block)
        return 0;
    *guest(block) = 0x80000000u | ORD_KE_SET_TIMER;
    xbox_kernel_set_thunk_address(block, 1);
    xbox_kernel_bridge_init();
    set_timer = recomp_lookup_kernel(*guest(block));
    if (!set_timer)
        return 0;
    sp = guest(block + STACK);
    sp[0] = 0;                              /* return address */
    sp[1] = block + TIMER;
    sp[2] = 0;                              /* due in about 7 minutes */
    sp[3] = 0xFFFFFFFFu;
    sp[4] = 0;                              /* no DPC */
    g_esp = block + STACK;
    set_timer();

    vbl = xbox_VblankCount();
    t0 = now_ms();
    while (xbox_VblankCount() - vbl < 3 && now_ms() - t0 < 2000.0)
        Sleep(1);
    return xbox_VblankCount() - vbl >= 3;
}

/* Flips one after the other, each as soon as KickOff lets the title go on. */
static void run_held(void)
{
    enum { FLIPS = 12 };
    uint32_t *ring = guest(0x80000000u + RING);
    uint32_t vbl, put = RING;
    unsigned long busy = 0;
    double t0;
    int i;

    check(xbox_Nv2aPfbTrapOn() == 1, "the trap is on");
    check(start_vblanks(), "vblanks run");

    flush();
    *reg(DMA_PUT) = put;
    wait_get(put);
    vbl = xbox_VblankCount();
    t0 = now_ms();
    for (i = 0; i < FLIPS; i++) {
        *ring++ = (1u << 18) | 0x0130u;     /* FLIP_STALL */
        *ring++ = 0;
        put += 8;
        busy += flush();
        *reg(DMA_PUT) = put;
        wait_get(put);
    }
    vbl = xbox_VblankCount() - vbl;
    printf("   %d flips in %u vblanks, %.0f ms; the flush read busy %lu times\n",
           FLIPS, vbl, now_ms() - t0, busy);
    check(vbl >= FLIPS - 2, "each flip waited for its vblank");
    /* On a busy host every flip can be late, and then none is held. */
    check(busy > 0 || vbl > FLIPS, "a KickOff meets the held flip");
    check(busy < 100ul * FLIPS, "  and waits for it instead of spinning");
}

static volatile LONG s_stop_readers;

static DWORD WINAPI reader(LPVOID reads)
{
    while (!s_stop_readers) {
        (void)*reg(PFB_CFG0 + 32);
        InterlockedIncrement((volatile LONG *)reads);
    }
    return 0;
}

static void run_undecoded(void)
{
    enum { READERS = 4 };
    __m128i v = _mm_set_epi32(4, 3, 2, 1);
    volatile LONG reads[READERS] = { 0 };
    HANDLE t[READERS];
    int i;

    check(xbox_Nv2aPfbTrapOn() == 1, "the trap is on");
    for (i = 0; i < READERS; i++) {
        t[i] = CreateThread(NULL, 0, reader, (LPVOID)&reads[i], 0, NULL);
        while (!reads[i])
            Sleep(0);
    }
    *reg(PFB_CFG0 + 16) = 0x55u;
    _mm_storeu_si128((__m128i *)(uintptr_t)reg(PFB_CFG0), v);
    check(xbox_Nv2aPfbTrapOn() == 0, "a store the decoder does not cover ends the trap");
    check(*reg(PFB_CFG0) == 1 && *reg(PFB_CFG0 + 12) == 4, "  and lands");
    check(*reg(PFB_CFG0 + 16) == 0x55u, "  beside what was written before");
    Sleep(20);
    s_stop_readers = 1;
    check(WaitForMultipleObjects(READERS, t, TRUE, 5000) == WAIT_OBJECT_0,
          "  and the threads reading the page meanwhile go on");
    for (i = 0; i < READERS; i++)
        CloseHandle(t[i]);
    flush();
    check(!(*reg(PFB_WBC) & FLUSH), "the thread answers the flush again");
}

static void run_off(void)
{
    check(xbox_Nv2aPfbTrapOn() == 0, "the trap is off");
    flush();
    check(!(*reg(PFB_WBC) & FLUSH), "the thread answers the flush");
    printf("   idle: %.2f cores\n", idle_cores());
}
#endif

static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "on";
    const char *path = argc > 2 ? argv[2] : "tools/conformance/test.xbe";
    int held = !strcmp(mode, "held"), undecoded = !strcmp(mode, "undecoded");
    int off = !strcmp(mode, "off");
    size_t xbe_len = 0;
    unsigned char *xbe;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (strcmp(mode, "on") && !held && !undecoded && !off) {
        printf("unknown mode '%s'\n", mode);
        return 2;
    }
    if (!off)
        set_env("RECOMP_NV2A_PFB_TRAP", "1");
    if (held) {
        set_env("RECOMP_PB_EXEC", "1");
        set_env("RECOMP_FLIP_PACING", "1");
        set_env("RECOMP_VBLANK", "1");
    }

    xbe = load_file(path, &xbe_len);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    *(uint32_t *)(xbe + XBE_TLS_ADDR_OFFSET) = TLS_DIR_VA;
    if (!xbox_MemoryLayoutInit(xbe, xbe_len) || !reg(PFB_WBC)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }
    printf("mode: %s\n", mode);

#ifdef _WIN32
    if (held)
        run_held();
    else if (undecoded)
        run_undecoded();
    else if (off)
        run_off();
    else
        run_on();
#else
    check(xbox_Nv2aPfbTrapOn() == 0, "the trap is off on this host");
#endif

    xbox_MemoryLayoutShutdown();
    free(xbe);
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
