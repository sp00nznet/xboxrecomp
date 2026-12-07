/* Exercise the real notification primitive, including check-to-sleep races. */
#include "kernel/xbox_memory_layout.h"
#include "kernel/kernel.h"
#include <stdio.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

extern LONG xbox_Nv2aProgressParkedForTest(void);
static volatile LONG woken;
static uint32_t epoch;
static DWORD WINAPI waiter(void *unused)
{
    (void)unused;
    xbox_GuestCpuJoin();
    int changed = xbox_Nv2aProgressWait(epoch, 10000);
    if (!xbox_GuestCpuHeld()) changed = 0;
    xbox_GuestCpuPart();
    if (changed) InterlockedIncrement(&woken);
    return 0;
}

int main(void)
{
    HANDLE threads[2];
    LARGE_INTEGER a, b, frequency;
    unsigned i;
    int failures = 0;
    QueryPerformanceFrequency(&frequency);
    /* A completion after the predicate but before parking is remembered. */
    for (i = 0; i < 100; i++) {
        epoch = xbox_Nv2aProgressEpoch();
        xbox_Nv2aProgressNotify();
        if (!xbox_Nv2aProgressWait(epoch, 100)) failures++;
    }
    epoch = xbox_Nv2aProgressEpoch();
    QueryPerformanceCounter(&a);
    if (xbox_Nv2aProgressWait(epoch, 10)) failures++;
    QueryPerformanceCounter(&b);
    if ((double)(b.QuadPart - a.QuadPart) / frequency.QuadPart > 0.5 ||
        (double)(b.QuadPart - a.QuadPart) / frequency.QuadPart < 0.005) failures++;
    threads[0] = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
    threads[1] = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
    for (i = 0; i < 1000 && xbox_Nv2aProgressParkedForTest() != 2; ++i)
        Sleep(1);
    if (xbox_Nv2aProgressParkedForTest() != 2) return 1;
    xbox_Nv2aProgressNotify();
    for (i = 0; i < 2; i++) {
        if (WaitForSingleObject(threads[i], 2000) != WAIT_OBJECT_0) failures++;
        CloseHandle(threads[i]);
    }
    if (woken != 2) failures++;
    printf("nv2a_progress: %d FAILURE(S)\n", failures);
    return failures ? 1 : 0;
}
