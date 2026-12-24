/*
 * recomp_icall_fail_log in templates/new-game/src/recomp_manual.c: the first
 * failure of an address prints the full report, later ones a line at 10, 100,
 * 1000 ...; an address that finds the table full is still named; and several
 * guest threads may fail at once.
 *
 * The argument picks the case, because the table lasts as long as the process.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
typedef HANDLE thread_t;
#define THREAD_FN DWORD WINAPI
static CRITICAL_SECTION gate;
static void gate_init(void)  { InitializeCriticalSection(&gate); }
static void gate_close(void) { EnterCriticalSection(&gate); }
static void gate_open(void)  { LeaveCriticalSection(&gate); }
static int thread_start(thread_t *t, LPTHREAD_START_ROUTINE fn, void *arg)
{
    *t = CreateThread(NULL, 0, fn, arg, 0, NULL);
    return *t != NULL;
}
static void thread_join(thread_t t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
#else
#include <pthread.h>
typedef pthread_t thread_t;
#define THREAD_FN void *
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static void gate_init(void)  { }
static void gate_close(void) { pthread_mutex_lock(&gate); }
static void gate_open(void)  { pthread_mutex_unlock(&gate); }
static int thread_start(thread_t *t, void *(*fn)(void *), void *arg)
{
    return pthread_create(t, NULL, fn, arg) == 0;
}
static void thread_join(thread_t t) { pthread_join(t, NULL); }
#endif

/* The runtime's side of the template file. */
volatile uint32_t g_icall_trace[16];
volatile uint32_t g_icall_trace_idx;
volatile uint64_t g_icall_count;

void recomp_icall_fail_log(uint32_t va);

enum {
    SLOTS = 32,             /* the table in recomp_icall_fail_log */
    REPORT = 18,            /* one line, one heading, 16 ring entries */
    THREADS = 8, OWN = 200, SHARED = 1250,
    ADDRS = 1 + THREADS * OWN
};
#define VA(i) (0x00100000u + (uint32_t)(i) * 16u)

static int failures;
static int lines, reports, broken;
static int named[ADDRS];    /* lines that name VA(i) */

static void check_eq(int got, int want, const char *what)
{
    printf("  %-52s %6d, want %6d  %s\n", what, got, want, got == want ? "PASS" : "FAIL");
    if (got != want) failures++;
}

/* Sorts every line the logger wrote; one that is none of the known kinds was
 * torn by another thread. */
static void read_log(const char *path)
{
    static const char fail[] = "[ICALL] Failed to resolve VA 0x";
    char line[256];
    FILE *f = fopen(path, "r");

    if (!f) { printf("cannot read %s\n", path); exit(2); }
    while (fgets(line, sizeof line, f)) {
        lines++;
        if (!strncmp(line, fail, sizeof fail - 1)) {
            uint32_t va = (uint32_t)strtoul(line + sizeof fail - 1, NULL, 16);
            uint32_t i = (va - VA(0)) / 16u;
            if (va == VA(i) && i < ADDRS) named[i]++;
            else if (va != 0) broken++;
        } else if (!strcmp(line, "  Recent ICALL targets:\n")) {
            reports++;
        } else if (strncmp(line, "    [", 5)) {
            broken++;
        }
    }
    fclose(f);
}

static THREAD_FN fail_many(void *arg)
{
    int t = (int)(intptr_t)arg;

    gate_close();           /* all start together */
    gate_open();
    for (int i = 0; i < SHARED; i++) {
        recomp_icall_fail_log(VA(0));
        if (i < OWN)
            recomp_icall_fail_log(VA(1 + t * OWN + i));
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *name = argc > 1 ? argv[1] : "";
    char path[80];
    int i, k;

    snprintf(path, sizeof path, "template_icall_log_%.32s.stderr", name);
    if (!freopen(path, "w", stderr)) { printf("cannot redirect stderr\n"); return 2; }
    for (i = 0; i < 16; i++)
        g_icall_trace[i] = 0x00200000u + (uint32_t)i;
    printf("%s\n", name);

    if (!strcmp(name, "one_address")) {
        for (i = 0; i < 1000; i++)
            recomp_icall_fail_log(VA(0));
        read_log(path);
        check_eq(lines, REPORT + 3, "lines for 1000 failures");
        check_eq(reports, 1, "full reports");
    } else if (!strcmp(name, "two_addresses")) {
        for (i = 0; i < 1000; i++) {
            recomp_icall_fail_log(VA(0));
            recomp_icall_fail_log(VA(1));
        }
        read_log(path);
        check_eq(lines, 2 * (REPORT + 3), "lines for 1000 failures of each");
        check_eq(named[0], 4, "lines naming the first");
        check_eq(named[1], 4, "lines naming the second");
    } else if (!strcmp(name, "null_address")) {
        /* RECOMP_ITAIL has no range check, so a null pointer gets this far. */
        for (i = 0; i < 1000; i++) {
            recomp_icall_fail_log(0);
            recomp_icall_fail_log(VA(0));
        }
        read_log(path);
        check_eq(lines, 2 * (REPORT + 3), "lines for 1000 failures of each");
        check_eq(reports, 2, "full reports");
    } else if (!strcmp(name, "full_table")) {
        for (k = 0; k < 10; k++)
            for (i = 0; i < SLOTS + 2; i++)
                recomp_icall_fail_log(VA(i));
        read_log(path);
        check_eq(reports, SLOTS, "full reports");
        check_eq(named[SLOTS - 1], 2, "lines naming the 32nd address (1st, 10th)");
        check_eq(named[SLOTS], 10, "lines naming the 33rd address");
        check_eq(named[SLOTS + 1], 10, "lines naming the 34th address");
    } else if (!strcmp(name, "threads")) {
        thread_t th[THREADS];
        int unseen = 0;

        gate_init();
        gate_close();
        for (i = 0; i < THREADS; i++)
            if (!thread_start(&th[i], fail_many, (void *)(intptr_t)i)) {
                printf("cannot start a thread\n");
                return 2;
            }
        gate_open();
        for (i = 0; i < THREADS; i++)
            thread_join(th[i]);
        read_log(path);
        for (i = 0; i < ADDRS; i++)
            unseen += named[i] == 0;
        check_eq(unseen, 0, "addresses never named");
        check_eq(broken, 0, "broken lines");
        check_eq(reports, SLOTS, "full reports");
        /* 10000 failures: the 1st, 10th, 100th, 1000th and 10000th. A counter
         * that lost one update never reaches the last. */
        check_eq(named[0], 5, "lines naming the address all threads share");
    } else {
        printf("unknown case\n");
        return 2;
    }
    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
