/*
 * Kernel exports whose bridge answered "done" and did nothing.
 *
 * Each one had a bridge, so the log and the coverage tool called it routed,
 * but the bridge only read its arguments and returned 0. A list never held an
 * entry, a lock let everyone in, a signal-and-wait never signalled, a gather
 * write wrote nothing: the title carried on with a result that was not there.
 *
 * Driven through the thunk dispatcher, like a title's calls:
 *
 *   1. Interlocked lists (56, 57, 58): order, depth, sequence, flush, and four
 *      threads that push and pop at once.
 *   2. Read-write locks (12, 13, 18, 28): readers share, a writer is alone,
 *      and a waiting writer goes before a reader that came later.
 *   3. NtSignalAndWaitForSingleObjectEx (230) on an event, a semaphore and a
 *      mutant, on a mutant another thread owns, and on a handle that is none.
 *   4. KeGetCurrentIrql (103), KeRaiseIrqlToSynchLevel (130),
 *      KeIsExecutingDpc (121) and KeGetCurrentThread (104).
 *   5. NtWriteFileGather (237) and NtReadFileScatter (220): pages out of
 *      order, a part of a page at the end, a read past the end of the file.
 *   6. A call nothing implements fails instead of reporting success.
 *
 * Runs the real memory layout on the small synthetic XBE from
 * tools/conformance, so no title and no game files are needed.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;

/* The DPC routine is "generated code" looked up by its guest address. */
#define DPC_ROUTINE_VA 0x00001000u
static void dpc_routine(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    return xbox_va == DPC_ROUTINE_VA ? dpc_routine : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

enum {
    S_FLUSH, S_POP, S_PUSH, S_RWINIT, S_WRITE, S_READ, S_RELEASE, S_SIGWAIT,
    S_WAIT, S_NEWEVENT, S_NEWMUTANT, S_NEWSEM, S_IRQL, S_SYNCH, S_LOWER,
    S_INDPC, S_NEWDPC, S_QUEUEDPC, S_THREAD, S_OPEN, S_GATHER, S_SCATTER,
    S_NONE, N_SLOTS
};
static const uint32_t ORD[N_SLOTS] = {
    56, 57, 58, 18, 12, 13, 28, 230,
    233, 189, 192, 193, 103, 130, 161,
    121, 107, 119, 104, 190, 237, 220,
    191,    /* NtCreateIoCompletion */
};

static uint32_t scratch;                     /* guest VA of a 128 KB block */
#define THUNK_VA    (scratch)
#define STACK_VA(t) (scratch + 0x1000u * (1 + (t)))   /* one per thread */
#define LOCK_VA     (scratch + 0x8000)
#define LIST_VA     (scratch + 0x8100)
#define DPC_VA      (scratch + 0x8200)
#define OUT_VA      (scratch + 0x8300)       /* a handle comes back here */
#define TIME_VA     (scratch + 0x8400)       /* a timeout of 0 */
#define IOSB_VA     (scratch + 0x8500)
#define SEG_VA      (scratch + 0x8600)       /* FILE_SEGMENT_ELEMENTs */
#define NAME_VA     (scratch + 0x8700)       /* path, ANSI_STRING, attributes */
#define ENTRY_VA    (scratch + 0x9000)       /* list entries, 8 bytes each */
#define PAGE_VA(n)  (scratch + 0x10000u + 0x1000u * (n))

static uint32_t slot_va[N_SLOTS];
static volatile LONG failures;

static uint32_t *G(uint32_t va)
{
    return (uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

static void check(int ok, const char *what)
{
    printf("  %-68s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) InterlockedIncrement(&failures);
}

/* A kernel call from thread `t`; stdcall arguments, or ecx and edx. */
static uint32_t call(int t, int slot, int n, const uint32_t *args)
{
    uint32_t *sp = G(STACK_VA(t));

    sp[0] = 0xBEEF0001u;
    if (n)
        memcpy(sp + 1, args, 4 * n);
    g_esp = STACK_VA(t);
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(slot_va[slot])();
    if (g_esp != STACK_VA(t) + 4u + 4u * n)
        check(0, "a call left its arguments on the stack");
    return g_eax;
}
#define CALL(slot, ...) call(0, slot,                                         \
    (int)(sizeof((uint32_t[]){__VA_ARGS__}) / 4), (uint32_t[]){__VA_ARGS__})

static uint32_t fastcall(int t, int slot, uint32_t ecx, uint32_t edx)
{
    g_ecx = ecx;
    g_edx = edx;
    return call(t, slot, 0, NULL);
}

/* Until a guest counter another thread changes reads `want`, or 5 seconds. */
static int reaches(uint32_t va, uint32_t want)
{
    int ms;

    for (ms = 0; *(volatile uint32_t *)G(va) != want; ms++) {
        if (ms == 5000)
            return 0;
        Sleep(1);
    }
    return 1;
}

static HANDLE start(LPTHREAD_START_ROUTINE fn, int t)
{
    return CreateThread(NULL, 0, fn, (LPVOID)(uintptr_t)t, 0, NULL);
}

static void join(HANDLE h)
{
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
}

/* ── Interlocked lists ────────────────────────────────────────────── */

#define PER_THREAD 800
#define THREADS    4
#define ENTRY(i)   (ENTRY_VA + 8u * (i))     /* { Next, times popped } */
#define DEPTH      (G(LIST_VA)[1] & 0xFFFFu)
#define SEQUENCE   (G(LIST_VA)[1] >> 16)

static DWORD WINAPI list_thread(LPVOID p)
{
    int t = (int)(uintptr_t)p, i;

    for (i = 0; i < PER_THREAD; i++) {
        uint32_t e;

        fastcall(t, S_PUSH, LIST_VA, ENTRY((t - 1) * PER_THREAD + i));
        e = fastcall(t, S_POP, LIST_VA, 0);
        if (e)
            InterlockedIncrement((volatile LONG *)G(e + 4));
    }
    return 0;
}

static void lists(void)
{
    HANDLE h[THREADS];
    int i, once = 1;

    G(LIST_VA)[0] = G(LIST_VA)[1] = 0;
    check(fastcall(0, S_POP, LIST_VA, 0) == 0, "list: an empty list pops NULL");
    check(fastcall(0, S_PUSH, LIST_VA, ENTRY(0)) == 0
              && fastcall(0, S_PUSH, LIST_VA, ENTRY(1)) == ENTRY(0)
              && DEPTH == 2 && SEQUENCE == 2,
          "list: a push returns the entry that was on top, and counts");
    check(fastcall(0, S_POP, LIST_VA, 0) == ENTRY(1) && DEPTH == 1,
          "list: a pop returns the last entry pushed");
    fastcall(0, S_PUSH, LIST_VA, ENTRY(1));
    check(fastcall(0, S_FLUSH, LIST_VA, 0) == ENTRY(1) && *G(ENTRY(1)) == ENTRY(0)
              && *G(ENTRY(0)) == 0 && *G(LIST_VA) == 0 && DEPTH == 0
              && SEQUENCE == 3,
          "list: a flush returns the whole chain and empties the list");

    memset(G(ENTRY_VA), 0, 8 * THREADS * PER_THREAD);
    for (i = 0; i < THREADS; i++)
        h[i] = start(list_thread, i + 1);
    for (i = 0; i < THREADS; i++)
        join(h[i]);
    for (i = 0; i < THREADS * PER_THREAD; i++)
        once &= *G(ENTRY(i) + 4) == 1;
    check(once && DEPTH == 0 && *G(LIST_VA) == 0,
          "list: four threads at once, each entry comes back exactly once");
}

/* ── Read-write locks ─────────────────────────────────────────────── */

static volatile LONG turn, writer_turn, reader_turn;

static DWORD WINAPI lock_thread(LPVOID p)
{
    int t = (int)(uintptr_t)p, writer = t == 1;
    uint32_t lock = LOCK_VA;

    call(t, writer ? S_WRITE : S_READ, 1, &lock);
    *(writer ? &writer_turn : &reader_turn) = InterlockedIncrement(&turn);
    call(t, S_RELEASE, 1, &lock);
    return 0;
}

static void locks(void)
{
    HANDLE w, r;
    int waited;

    CALL(S_RWINIT, LOCK_VA);
    CALL(S_READ, LOCK_VA);
    CALL(S_READ, LOCK_VA);
    check(G(LOCK_VA)[0] == 1 && G(LOCK_VA)[3] == 2, "lock: two readers share it");
    CALL(S_RELEASE, LOCK_VA);

    /* One reader still inside: a writer waits, and then so does a reader. */
    w = start(lock_thread, 1);
    waited = reaches(LOCK_VA + 4, 1);
    r = start(lock_thread, 2);
    waited &= reaches(LOCK_VA + 8, 1);
    check(waited && turn == 0, "lock: a writer waits, and a reader behind it");
    CALL(S_RELEASE, LOCK_VA);
    join(w);
    join(r);
    check(writer_turn == 1 && reader_turn == 2,
          "lock: the waiting writer goes before the later reader");

    turn = 0;
    CALL(S_WRITE, LOCK_VA);
    r = start(lock_thread, 2);
    waited = reaches(LOCK_VA + 8, 1);
    check(waited && turn == 0, "lock: a reader waits for the writer inside");
    CALL(S_RELEASE, LOCK_VA);
    join(r);
    check(turn == 1 && G(LOCK_VA)[0] == 0xFFFFFFFFu && G(LOCK_VA)[1] == 0
              && G(LOCK_VA)[2] == 0 && G(LOCK_VA)[3] == 0,
          "lock: everyone out, the lock reads as free again");
}

/* ── Signal and wait ──────────────────────────────────────────────── */

static uint32_t make(int slot, uint32_t a, uint32_t b)
{
    if (slot == S_NEWMUTANT)
        CALL(slot, OUT_VA, 0, a);
    else
        CALL(slot, OUT_VA, 0, a, b);
    return *G(OUT_VA);
}

static uint32_t taken(uint32_t handle)       /* was it signalled? */
{
    return CALL(S_WAIT, handle, 0, TIME_VA) == 0;
}

static uint32_t foreign_mutant;

static DWORD WINAPI mutant_thread(LPVOID p)
{
    uint32_t args[5] = { foreign_mutant, *G(OUT_VA), 1, 0, TIME_VA };

    (void)p;
    return call(1, S_SIGWAIT, 5, args);
}

static void signal_and_wait(void)
{
    uint32_t done = make(S_NEWEVENT, 0, 1);  /* notification, set */
    uint32_t never = make(S_NEWEVENT, 1, 0); /* synchronization, not set */
    uint32_t event = make(S_NEWEVENT, 1, 0);
    uint32_t sem = make(S_NEWSEM, 0, 1);
    uint32_t mutant = make(S_NEWMUTANT, 1, 0);
    DWORD st = 0;
    HANDLE h;

    check(CALL(S_SIGWAIT, event, done, 1, 0, TIME_VA) == 0 && taken(event),
          "signal and wait: the event is set");
    check(CALL(S_SIGWAIT, sem, done, 1, 0, TIME_VA) == 0 && taken(sem),
          "signal and wait: the semaphore is released once");
    check(CALL(S_SIGWAIT, event, never, 1, 0, TIME_VA) == STATUS_TIMEOUT
              && taken(event),
          "signal and wait: a wait that runs out says so");

    foreign_mutant = mutant;                 /* this thread owns it */
    *G(OUT_VA) = done;
    h = start(mutant_thread, 1);
    WaitForSingleObject(h, INFINITE);
    GetExitCodeThread(h, &st);
    CloseHandle(h);
    check(st == (DWORD)STATUS_MUTANT_NOT_OWNED,
          "signal and wait: another thread's mutant is refused");
    check(CALL(S_SIGWAIT, mutant, done, 1, 0, TIME_VA) == 0
              && CALL(S_SIGWAIT, mutant, done, 1, 0, TIME_VA) != 0,
          "signal and wait: our own mutant is released");
    check((int32_t)CALL(S_SIGWAIT, 0x48003FFFu, done, 1, 0, TIME_VA) < 0,
          "signal and wait: a handle that names nothing fails");
}

/* ── IRQL, DPC, thread ────────────────────────────────────────────── */

static uint32_t in_dpc, irql_in_dpc;

static void dpc_routine(void)
{
    uint32_t esp = g_esp;

    in_dpc = call(1, S_INDPC, 0, NULL);
    irql_in_dpc = call(1, S_IRQL, 0, NULL);
    g_esp = esp + 20;                        /* ret 16, and the return address */
}

static void processor_state(void)
{
    uint32_t old, raised, thread;
    int ran = 0;

    old = call(0, S_SYNCH, 0, NULL) & 0xFF;
    raised = call(0, S_IRQL, 0, NULL) & 0xFF;
    fastcall(0, S_LOWER, old, 0);
    check(old == 0 && raised == DISPATCH_LEVEL
              && (call(0, S_IRQL, 0, NULL) & 0xFF) == 0,
          "irql: a raise shows in KeGetCurrentIrql until it is lowered");

    CALL(S_NEWDPC, DPC_VA, DPC_ROUTINE_VA, 0);
    CALL(S_QUEUEDPC, DPC_VA, 0, 0);
    g_esp = STACK_VA(0) + 0x800;
    xbox_DpcDrainTimer(&ran);
    check(ran == 1 && (in_dpc & 0xFF) && (irql_in_dpc & 0xFF) == DISPATCH_LEVEL
              && call(0, S_INDPC, 0, NULL) == 0,
          "dpc: KeIsExecutingDpc is true in the routine only");

    thread = call(0, S_THREAD, 0, NULL);
    check(thread && thread == call(0, S_THREAD, 0, NULL)
              && (*G(thread) & 0xFF) == 6,   /* ThreadObject */
          "thread: KeGetCurrentThread returns the thread's object");
}

/* ── Scatter and gather ───────────────────────────────────────────── */

static uint32_t transfer(int slot, uint32_t handle, uint32_t len, uint32_t off)
{
    G(TIME_VA)[2] = off;
    G(TIME_VA)[3] = 0;
    G(IOSB_VA)[0] = G(IOSB_VA)[1] = 0xCCCCCCCCu;
    return CALL(slot, handle, 0, 0, 0, IOSB_VA, SEG_VA, len, TIME_VA + 8);
}

static int page_is(uint32_t va, int byte, int from, int to)
{
    const uint8_t *p = (const uint8_t *)G(va);

    while (from < to)
        if (p[from++] != byte)
            return 0;
    return 1;
}

static void segments(void)
{
    static const char path[] = "\\Device\\Harddisk0\\Partition1\\TDATA\\pages.bin";
    char dir[MAX_PATH], file[MAX_PATH];
    uint32_t handle, st;

    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_segments");
    CreateDirectoryA(dir, NULL);
    snprintf(file, sizeof file, "%s/TitleData", dir);
    xbox_path_init(dir, dir);

    memcpy(G(NAME_VA + 0x20), path, sizeof path);
    G(NAME_VA)[0] = (uint32_t)(sizeof path - 1) | (uint32_t)sizeof path << 16;
    G(NAME_VA)[1] = NAME_VA + 0x20;
    G(NAME_VA)[2] = 0;                       /* OBJECT_ATTRIBUTES */
    G(NAME_VA)[3] = NAME_VA;
    G(NAME_VA)[4] = 0x40;                    /* OBJ_CASE_INSENSITIVE */
    st = CALL(S_OPEN, OUT_VA, 0xC0100000u, NAME_VA + 8, IOSB_VA, 0, 0x80, 0,
              5 /* FILE_OVERWRITE_IF */, 0x20);
    check(st == 0, "file: a file to write");
    handle = *G(OUT_VA);

    memset(G(PAGE_VA(0)), 'a', 0x1000);
    memset(G(PAGE_VA(1)), 'b', 0x1000);
    memset(G(PAGE_VA(2)), 'c', 0x1000);
    G(SEG_VA)[0] = PAGE_VA(2);
    G(SEG_VA)[1] = PAGE_VA(0);
    G(SEG_VA)[2] = PAGE_VA(1);
    check(transfer(S_GATHER, handle, 0x2800, 0) == 0
              && G(IOSB_VA)[0] == 0 && G(IOSB_VA)[1] == 0x2800,
          "file: a gather write takes the pages in the array's order");

    memset(G(PAGE_VA(0)), 0, 0x3000);
    G(SEG_VA)[0] = PAGE_VA(1);
    G(SEG_VA)[1] = PAGE_VA(2);
    check(transfer(S_SCATTER, handle, 0x2000, 0) == 0
              && G(IOSB_VA)[1] == 0x2000 && page_is(PAGE_VA(1), 'c', 0, 0x1000)
              && page_is(PAGE_VA(2), 'a', 0, 0x1000)
              && page_is(PAGE_VA(0), 0, 0, 0x1000),
          "file: a scatter read fills the pages in the array's order");
    check(transfer(S_SCATTER, handle, 0x2000, 0x2000) == 0
              && G(IOSB_VA)[1] == 0x800 && page_is(PAGE_VA(1), 'b', 0, 0x800)
              && page_is(PAGE_VA(1), 'c', 0x800, 0x1000)
              && page_is(PAGE_VA(2), 'a', 0, 0x1000),
          "file: a scatter read stops at the end of the file");
    check(transfer(S_SCATTER, handle, 0x1000, 0x4000)
              == (uint32_t)STATUS_END_OF_FILE,
          "file: a scatter read past the end says so");
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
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
    unsigned char *xbe = load_file(path, &xbe_len);
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }

    scratch = xbox_HeapAlloc(0x20000, 4096);
    for (i = 0; i < N_SLOTS; i++)
        *G(THUNK_VA + 4 * i) = 0x80000000u | ORD[i];
    xbox_kernel_set_thunk_address(THUNK_VA, N_SLOTS);
    xbox_kernel_init();
    xbox_kernel_bridge_init();
    for (i = 0; i < N_SLOTS; i++) {
        slot_va[i] = *G(THUNK_VA + 4 * i);
        if (!recomp_lookup_kernel(slot_va[i])) {
            printf("ordinal %u did not resolve to a bridge entry point\n", ORD[i]);
            return 2;
        }
    }
    G(TIME_VA)[0] = G(TIME_VA)[1] = 0;

    lists();
    locks();
    signal_and_wait();
    processor_state();
    segments();
    check(CALL(S_NONE, OUT_VA, 0x001F0003u, 0, 1)
              == (uint32_t)STATUS_NOT_IMPLEMENTED,
          "a call nothing implements fails");

    printf("\nkernel_stub_exports: %s (%ld failures)\n",
           failures ? "FAIL" : "PASS", (long)failures);
    return failures ? 1 : 0;
}
