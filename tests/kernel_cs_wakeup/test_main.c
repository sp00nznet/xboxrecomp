/*
 * RECOMP_CS_MODE=guest: a release does not lose a waiter's wakeup.
 *
 * A contended waiter counts itself into LockCount, then makes the section's
 * semaphore and sleeps on it. A Leave in between saw the waiter, found no
 * semaphore yet and signalled nothing; the waiter then slept forever with
 * the section free.
 *
 * The race is made every time here: this thread holds the section, counts a
 * waiter into LockCount by hand (the waiter's first step, with its second
 * not yet run), and leaves. The other thread then enters and must get the
 * section. Without the fix it sleeps on a semaphore nobody signals.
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
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp, g_fs_base;

enum { S_INIT, S_ENTER, S_LEAVE, N_SLOTS };
static const uint32_t ORD[N_SLOTS] = {
    291,   /* RtlInitializeCriticalSection */
    277,   /* RtlEnterCriticalSection */
    294,   /* RtlLeaveCriticalSection */
};

static uint32_t scratch;                 /* guest VA of a 64 KB block */
#define THUNK_VA  (scratch)
#define STACK_A   (scratch + 0x1000)     /* this thread's guest stack */
#define STACK_B   (scratch + 0x2000)     /* the other thread's */
#define CS_VA     (scratch + 0x3000)
#define TIB_B     (scratch + 0x4000)     /* the other thread's TIB address */
#define LOCK_COUNT(cs) ((volatile LONG *)G((cs) + 0x10))

static uint32_t slot_va[N_SLOTS];
static int failures;

static uint32_t *G(uint32_t va)
{
    return (uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* One stdcall argument, the section; the stack is the calling thread's. */
static void call(int slot, uint32_t stack)
{
    uint32_t *sp = G(stack);

    sp[0] = 0xBEEF0001u;
    sp[1] = CS_VA;
    g_esp = stack;
    recomp_lookup_kernel(slot_va[slot])();
}

static volatile LONG b_holding, b_release;

static DWORD WINAPI thread_b(LPVOID arg)
{
    (void)arg;
    /* Guest-mode locks tell threads apart by their TIB; a new host thread
     * starts with the main thread's. */
    g_fs_base = TIB_B;
    call(S_ENTER, STACK_B);
    b_holding = 1;
    while (!b_release)
        Sleep(1);
    call(S_LEAVE, STACK_B);
    return 0;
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
    HANDLE t;
    char d[64];
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
    _putenv_s("RECOMP_CS_MODE", "guest");
#else
    setenv("RECOMP_CS_MODE", "guest", 1);
#endif

    xbe = load_file(path, &xbe_len);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }

    scratch = xbox_HeapAlloc(0x10000, 4096);
    for (i = 0; i < N_SLOTS; i++)
        *G(THUNK_VA + 4 * i) = 0x80000000u | ORD[i];
    xbox_kernel_set_thunk_address(THUNK_VA, N_SLOTS);
    xbox_kernel_bridge_init();
    for (i = 0; i < N_SLOTS; i++)
        slot_va[i] = *G(THUNK_VA + 4 * i);

    puts("A release between a waiter counting itself in and sleeping");
    /* The first call reads RECOMP_CS_MODE; the second writes the guest
     * header, as the XDK's initialiser leaves it. */
    call(S_INIT, STACK_A);
    call(S_INIT, STACK_A);
    snprintf(d, sizeof d, "LockCount %ld", (long)*LOCK_COUNT(CS_VA));
    check(*LOCK_COUNT(CS_VA) == -1, "1. the section starts free", d);

    call(S_ENTER, STACK_A);
    InterlockedIncrement(LOCK_COUNT(CS_VA));     /* a waiter counts itself in */
    call(S_LEAVE, STACK_A);                      /* before it has a semaphore */

    t = CreateThread(NULL, 0, thread_b, NULL, 0, NULL);
    {
        DWORD start = GetTickCount();
        while (!b_holding && GetTickCount() - start < 5000)
            Sleep(1);
    }
    check(b_holding, "2. the waiter gets the section after the release",
          "it sleeps on a semaphore nobody signalled");
    if (!b_holding) {
        printf("\n%d failure(s)\n", failures);
        return 1;                                /* thread B never returns */
    }

    InterlockedDecrement(LOCK_COUNT(CS_VA));     /* the hand-counted waiter */
    b_release = 1;
    check(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0,
          "   the waiter releases it", NULL);
    CloseHandle(t);
    snprintf(d, sizeof d, "LockCount %ld", (long)*LOCK_COUNT(CS_VA));
    check(*LOCK_COUNT(CS_VA) == -1, "3. the section is free again", d);

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
