/*
 * The watchdog's guest thread dump (xbox_GuestThreadsDump).
 *
 * Starts 70 workers that return at once, one after another, then one that
 * idles. The dump must list the idle worker and none of the 70: a worker's
 * slot is freed when it ends, so an ended thread's thread-local memory is
 * never read, and more than 64 workers over a run (the table's size) still
 * leaves room for the live ones.
 *
 * Runs the real memory layout on the small synthetic XBE from
 * tools/conformance, so no title and no game files are needed.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#define idle_ms(ms) Sleep(ms)
#define dup_fd _dup
#define dup2_fd _dup2
#define close_fd _close
#define fileno_fd _fileno
#else
#include <unistd.h>
#define idle_ms(ms) usleep((ms) * 1000)
#define dup_fd dup
#define dup2_fd dup2
#define close_fd close
#define fileno_fd fileno
#endif

typedef void (*recomp_func_t)(void);
static void worker_returns(void);
static void worker_idles(void);
recomp_func_t recomp_lookup(uint32_t va);
recomp_func_t recomp_lookup(uint32_t va)
{
    if (va == 0x00010000u) return worker_returns;
    if (va == 0x00010010u) return worker_idles;
    return NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t va);
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern void xbox_GuestThreadsDump(void);

#define ORD_PSCREATE 255u
#define ENDED 70
#define IDLE_CTX1 0x1D1E0001u

static uint32_t g_thunk, g_stack, g_handle;

static uint32_t *G(uint32_t va)
{
    return (uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

static void worker_returns(void)
{
    g_eax = 0;
}

/* Never returns, like a worker waiting for requests that never come. */
static void worker_idles(void)
{
    for (;;)
        idle_ms(1000);
}

/* PsCreateSystemThreadEx(ThreadHandle, ExtraSize, KStack, Tls, ThreadId,
 * ctx1, ctx2, CreateSuspended, DebugStack, StartRoutine), stdcall. */
static uint32_t spawn(uint32_t routine, uint32_t ctx1)
{
    uint32_t args[10] = { g_handle, 0, 0, 0, 0, ctx1, 0, 0, 0, routine };
    uint32_t *sp = G(g_stack);
    int i;

    *G(g_handle) = 0;
    sp[0] = 0xBEEF0001u;
    for (i = 0; i < 10; i++)
        sp[1 + i] = args[i];
    g_esp = g_stack;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(*G(g_thunk))();
    return *G(g_handle);
}

/* Wait until exactly `want` worker stacks are live: a worker frees its stack
 * after it leaves the table, so this also says its slot is free. */
static int wait_live(int want)
{
    int i, live, cap;

    for (i = 0; i < 400; i++) {
        xbox_ThreadStackCounts(&live, &cap);
        if (live == want)
            return 1;
        idle_ms(5);
    }
    return 0;
}

/* The dump's [THREAD] lines, captured from stderr. */
static char s_dump[16384];

static void capture_dump(void)
{
    FILE *tf = tmpfile();
    int saved;
    size_t n;

    s_dump[0] = 0;
    if (!tf)
        return;
    fflush(stderr);
    saved = dup_fd(2);
    dup2_fd(fileno_fd(tf), 2);
    xbox_GuestThreadsDump();
    fflush(stderr);
    dup2_fd(saved, 2);
    close_fd(saved);
    rewind(tf);
    n = fread(s_dump, 1, sizeof(s_dump) - 1, tf);
    s_dump[n] = 0;
    fclose(tf);
}

/* How many [THREAD] lines name ctx1 (0: count every [THREAD] line). */
static int thread_lines(uint32_t ctx1)
{
    char want[32];
    const char *p = s_dump;
    int n = 0;

    snprintf(want, sizeof(want), "ctx1=0x%08X", ctx1);
    while ((p = strstr(p, "[THREAD]")) != NULL) {
        const char *eol = strchr(p, '\n');
        const char *hit = strstr(p, want);
        if (!ctx1 || (hit && (!eol || hit < eol)))
            n++;
        p += 8;
    }
    return n;
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc((size_t)n);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    size_t xbe_len = 0;
    unsigned char *xbe;
    int i, failures = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    xbe = load_file(path, &xbe_len);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }

    g_thunk  = xbox_HeapAlloc(0x1000, 4096);
    g_stack  = xbox_HeapAlloc(0x1000, 4096);
    g_handle = xbox_HeapAlloc(0x1000, 4096);
    *G(g_thunk) = 0x80000000u | ORD_PSCREATE;
    *G(g_thunk + 4) = 0;
    xbox_kernel_set_thunk_address(g_thunk, 2);
    xbox_kernel_bridge_init();
    xbox_SetThreadMode(XBOX_THREAD_MODE_SPAWN);

    capture_dump();
    if (thread_lines(0) != 0) {
        puts("dump lists a thread before any was started FAIL");
        failures++;
    }

    for (i = 0; i < ENDED; i++) {
        if (!spawn(0x00010000u, 0x00005100u + (uint32_t)i)) {
            printf("worker %d: no handle FAIL\n", i + 1);
            return 1;
        }
        if (!wait_live(0)) {
            printf("worker %d never ended FAIL\n", i + 1);
            return 1;
        }
    }
    capture_dump();
    if (thread_lines(0) != 0) {
        printf("dump lists %d ended worker(s) FAIL\n", thread_lines(0));
        failures++;
    }

    if (!spawn(0x00010010u, IDLE_CTX1)) {
        puts("idle worker: no handle FAIL");
        return 1;
    }
    for (i = 0; i < 400; i++) {
        capture_dump();
        if (thread_lines(IDLE_CTX1))
            break;
        idle_ms(5);
    }
    if (thread_lines(IDLE_CTX1) != 1) {
        puts("dump does not list the live worker after 70 ended ones FAIL");
        failures++;
    }
    if (thread_lines(0) != 1) {
        printf("dump lists %d threads, want 1 FAIL\n", thread_lines(0));
        failures++;
    }
    fputs(s_dump, stdout);
    if (failures)
        return 1;
    puts("guest thread dump lists only live workers: ok");
    fflush(stdout);
    /* The idle worker never ends; leave without joining it. */
    _exit(0);
}
