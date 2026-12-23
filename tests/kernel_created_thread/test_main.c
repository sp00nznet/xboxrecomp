/*
 * A created thread waits for its creator (RECOMP_GUEST_LOCK=1).
 *
 * PsCreateSystemThreadEx makes the new thread ready; on the console's one CPU
 * the creator goes on until it blocks or its quantum ends. The bridge lets the
 * guest CPU go for the length of the call, so the new thread could take it
 * and run first. A title that creates a thread and then sets the flag the
 * thread checks on entry saw the thread end at once.
 *
 * Each round goes through the kernel thunks as a title does: create a thread,
 * set the flag, sleep until the thread has run. The thread records the flag it
 * saw. It must be set in every round.
 *
 * The new host thread needs some 0.1 ms to start, and with a fast log the
 * creator is usually back from the call by then: the order looks right by
 * luck. The bridge logs a line after it starts the thread, so the test makes
 * the log slow (stderr is a small pipe with a slow reader; a console window can
 * be as slow), and the thread is ready long before the call returns.
 */
#ifndef _WIN32
#define _GNU_SOURCE     /* pipe2, O_DIRECT, F_SETPIPE_SZ under -std=c11 */
#endif
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#define pipe_read  _read
#else
#include <unistd.h>
#define pipe_read  read
#endif

typedef void (*recomp_func_t)(void);

extern RECOMP_TLS uint32_t g_eax, g_esp;
recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

#define CHILD_VA  0x00012340u       /* any address: the lookup below names it */
#define ROUNDS    20

/* Zero bytes in the stand-in XBE's header page: a TLS directory with no data,
 * so the threads get a TIB of their own and log nothing about it. */
#define TLS_DIR_VA          0x00010F00u
#define XBE_TLS_ADDR_OFFSET 0x012C

static volatile LONG s_flag, s_saw;

static void child(void)
{
    InterlockedExchange(&s_saw, s_flag);
}

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { return xbox_va == CHILD_VA ? child : NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static uint32_t *G(uint32_t va) { return (uint32_t *)(xbox_GetMemoryOffset() + (ptrdiff_t)va); }

static uint32_t s_thunks, s_stack_top;

/* stderr as a small pipe, drained slowly. */
static int s_log[2];

static DWORD WINAPI slow_reader(LPVOID unused)
{
    char buf[64];
    (void)unused;
    while (pipe_read(s_log[0], buf, sizeof buf) > 0)
        Sleep(1);
    return 0;
}

static int slow_log(void)
{
    HANDLE th;

#ifdef _WIN32
    if (_pipe(s_log, 256, _O_BINARY) != 0 || _dup2(s_log[1], 2) != 0)
        return 0;
#elif defined(__linux__)
    /* One page and packet mode: a write waits until the last one is read. */
    if (pipe2(s_log, O_DIRECT) != 0 || fcntl(s_log[1], F_SETPIPE_SZ, 4096) < 0
            || dup2(s_log[1], 2) != 2)
        return 0;
#else
    if (pipe(s_log) != 0 || dup2(s_log[1], 2) != 2)
        return 0;
#endif
    th = CreateThread(NULL, 0, slow_reader, NULL, 0, NULL);
    if (!th)
        return 0;
    CloseHandle(th);
    return 1;
}

/* Call import `slot` with stdcall arguments, as lifted code does. */
static uint32_t call(int slot, const uint32_t *args, int n)
{
    uint32_t ordinal = G(s_thunks)[slot];
    recomp_func_t fn = recomp_lookup_kernel(ordinal);
    int i;

    if (!fn) {
        printf("no kernel function for import %d\n", slot);
        exit(2);
    }
    g_esp = s_stack_top;
    for (i = n - 1; i >= 0; i--) {
        g_esp -= 4;
        *G(g_esp) = args[i];
    }
    g_esp -= 4;
    *G(g_esp) = 0;                  /* the return address */
    fn();
    return g_eax;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "test.xbe";
    uint32_t block, interval;
    int round, clear = 0;
    uint8_t *xbe;
    long len;
    FILE *f;

    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
    _putenv_s("RECOMP_GUEST_LOCK", "1");
#else
    setenv("RECOMP_GUEST_LOCK", "1", 1);
#endif
    f = fopen(path, "rb");
    if (!f) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    xbe = malloc((size_t)len);
    if (!xbe || fread(xbe, 1, (size_t)len, f) != (size_t)len) {
        printf("cannot read %s\n", path);
        return 2;
    }
    fclose(f);
    *(uint32_t *)(xbe + XBE_TLS_ADDR_OFFSET) = TLS_DIR_VA;
    if (!xbox_MemoryLayoutInit(xbe, (size_t)len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }

    block = xbox_HeapAlloc(0x10000, 4096);
    if (!block) {
        puts("xbox_HeapAlloc failed");
        return 2;
    }
    s_thunks = block;
    interval = block + 0x100;
    s_stack_top = block + 0xFF00;
    G(s_thunks)[0] = 0x80000000u | 255;     /* PsCreateSystemThreadEx */
    G(s_thunks)[1] = 0x80000000u | 99;      /* KeDelayExecutionThread */
    G(interval)[0] = (uint32_t)-10000;      /* 1 ms from now */
    G(interval)[1] = 0xFFFFFFFFu;
    xbox_kernel_set_thunk_address(s_thunks, 2);
    xbox_kernel_bridge_init();
    xbox_SetThreadMode(XBOX_THREAD_MODE_SPAWN);     /* no call runs inline */
    xbox_GuestCpuReloadConfig();
    if (!slow_log()) {
        puts("cannot make stderr a pipe");
        return 2;
    }
    xbox_GuestCpuJoin();

    for (round = 0; round < ROUNDS; round++) {
        const uint32_t create[10] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, CHILD_VA };
        const uint32_t sleep[3] = { 0, 0, interval };
        int waits;

        s_flag = 0;
        s_saw = -1;
        call(0, create, 10);
        if (!xbox_GuestCpuHeld()) {
            puts("FAIL: the creator does not hold the guest CPU after the call");
            return 1;
        }
        InterlockedExchange(&s_flag, 1);
        for (waits = 0; s_saw == -1 && waits < 5000; waits++)
            call(1, sleep, 3);
        if (s_saw == -1) {
            printf("FAIL: round %d: the created thread never ran\n", round);
            return 1;
        }
        if (s_saw == 0)
            clear++;
    }
    xbox_GuestCpuPart();

    printf("%s: %d of %d created threads ran before their creator went on\n",
           clear ? "FAIL" : "PASS", clear, ROUNDS);
    return clear ? 1 : 0;
}
