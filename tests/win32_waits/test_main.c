/*
 * Waits that end on something other than one signalled object:
 *
 *   - a wait for all takes every object at once, or none
 *   - an event releases the threads that wait when it is set or pulsed, also
 *     if it is reset before they run
 *   - a semaphore refuses a release past its maximum
 */
#include "platform/xbox_winnt.h"

#include <stdio.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-64s %s\n", what, ok ? "PASS" : "FAIL");
    failures += !ok;
}

/* Threads that wait on `events` (any of them, or all) and count themselves. */
static struct { HANDLE h[2]; DWORD count; BOOL all; } job;
static volatile LONG woken, last;

static DWORD WINAPI waiter(LPVOID unused)
{
    DWORD r = job.count == 1 ? WaitForSingleObject(job.h[0], 3000)
                             : WaitForMultipleObjects(job.count, job.h, job.all, 3000);
    (void)unused;
    if (r < WAIT_OBJECT_0 + job.count) {
        InterlockedExchange(&last, (LONG)r);
        InterlockedIncrement(&woken);
    }
    return 0;
}

static HANDLE threads[2];

static void start(int n, DWORD count, BOOL all, HANDLE a, HANDLE b)
{
    int i;
    job.h[0] = a;
    job.h[1] = b;
    job.count = count;
    job.all = all;
    woken = 0;
    last = -1;
    for (i = 0; i < n; i++)
        threads[i] = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
    Sleep(200);                         /* until they wait */
}

static LONG finish(int n)
{
    int i;
    for (i = 0; i < n; i++) {
        WaitForSingleObject(threads[i], 10000);
        CloseHandle(threads[i]);
    }
    return woken;
}

int main(void)
{
    HANDLE a = CreateEventA(NULL, FALSE, FALSE, NULL);      /* auto-reset */
    HANDLE b = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE m = CreateEventA(NULL, TRUE, FALSE, NULL);       /* manual-reset */
    HANDLE both[2] = { a, b }, s;
    LONG before = -1;

    setvbuf(stdout, NULL, _IONBF, 0);

    start(1, 2, TRUE, a, b);
    SetEvent(a);
    Sleep(50);
    SetEvent(b);
    check(finish(1) == 1, "wait for all: events set one after the other");
    check(WaitForSingleObject(a, 0) == WAIT_TIMEOUT
              && WaitForSingleObject(b, 0) == WAIT_TIMEOUT,
          "wait for all: takes each of them");

    SetEvent(a);
    check(WaitForMultipleObjects(2, both, TRUE, 20) == WAIT_TIMEOUT,
          "wait for all: times out while one is not set");
    check(WaitForSingleObject(a, 0) == WAIT_OBJECT_0,
          "wait for all: leaves the other one set");

    start(2, 1, FALSE, m, NULL);
    SetEvent(m);
    ResetEvent(m);
    check(finish(2) == 2, "set, then reset: releases every waiting thread");
    start(2, 1, FALSE, m, NULL);
    PulseEvent(m);
    check(finish(2) == 2, "pulse, manual-reset: releases every waiting thread");
    check(WaitForSingleObject(m, 20) == WAIT_TIMEOUT, "pulse: leaves the event reset");

    start(2, 1, FALSE, a, NULL);
    PulseEvent(a);
    Sleep(100);
    check(woken == 1, "pulse, auto-reset: releases one waiting thread");
    SetEvent(a);
    PulseEvent(a);
    check(finish(2) == 2, "the set after it releases the other");
    check(WaitForSingleObject(a, 20) == WAIT_TIMEOUT, "and nothing is left over");

    start(1, 2, FALSE, a, m);
    PulseEvent(m);
    check(finish(1) == 1 && last == 1, "wait for any: ends on a pulse");

    s = CreateSemaphoreA(NULL, 1, 2, NULL);
    SetLastError(0);
    check(!ReleaseSemaphore(s, 2, &before) && GetLastError() == ERROR_TOO_MANY_POSTS,
          "semaphore: refuses a release past its maximum");
    check(ReleaseSemaphore(s, 1, &before) && before == 1,
          "semaphore: and keeps its count");

    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
