/*
 * The lifecycle gate (host_lifecycle.c): what an iOS app runs on its way to
 * the background and back. Hooks run in order on the way out, with the
 * deadline, and in reverse on the way back; a second Suspend or a stray
 * Resume runs nothing; a thread at the gate is held until Resume and no
 * longer; the time away is measured; a counted submitter never commits
 * after a hook found the count drained; the hook table refuses a ninth hook.
 */
#include "host_lifecycle.h"
#include "host_time.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#define MS 1000000ull

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-58s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static char s_trail[64];
static uint64_t s_deadline_a;

static void note(char c)
{
    size_t n = strlen(s_trail);
    if (n + 1 < sizeof s_trail)
        s_trail[n] = c, s_trail[n + 1] = 0;
}

static void hook_a(int suspend, uint64_t deadline_ns)
{
    note(suspend ? 'A' : 'a');
    if (suspend)
        s_deadline_a = deadline_ns;
}

static void hook_b(int suspend, uint64_t deadline_ns)
{
    (void)deadline_ns;
    note(suspend ? 'B' : 'b');
}

static int s_through;   /* the submitting thread got past the gate */

static void *submitter(void *arg)
{
    (void)arg;
    xbox_HostGate();
    __atomic_store_n(&s_through, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

/* A loop that passes the gate each round, as Android's vblank timer and the
 * guest's present do: it stops within a round of Suspend and goes on after
 * Resume. */
static int s_rounds, s_loop_stop;

static void *looper(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&s_loop_stop, __ATOMIC_SEQ_CST)) {
        xbox_HostGate();
        __atomic_add_fetch(&s_rounds, 1, __ATOMIC_SEQ_CST);
        xbox_HostSleepNs(1000000ull);
    }
    return NULL;
}

/* xbox_HostGateCount against Suspend: once the main thread has seen the
 * count at 0 after Suspend, no submitter may be between its gate and its
 * completion until Resume. */
static int s_count, s_drained, s_violations, s_stop;

static void *counted_submitter(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&s_stop, __ATOMIC_SEQ_CST)) {
        xbox_HostGateCount(&s_count);
        if (__atomic_load_n(&s_drained, __ATOMIC_SEQ_CST))
            __atomic_add_fetch(&s_violations, 1, __ATOMIC_SEQ_CST);
        __atomic_sub_fetch(&s_count, 1, __ATOMIC_SEQ_CST);
    }
    return NULL;
}

static void filler(int suspend, uint64_t deadline_ns) { (void)suspend; (void)deadline_ns; }
static void f1(int s, uint64_t d) { filler(s, d); }
static void f2(int s, uint64_t d) { filler(s, d); }
static void f3(int s, uint64_t d) { filler(s, d); }
static void f4(int s, uint64_t d) { filler(s, d); }
static void f5(int s, uint64_t d) { filler(s, d); }
static void f6(int s, uint64_t d) { filler(s, d); }
static void f7(int s, uint64_t d) { filler(s, d); }

int main(void)
{
    pthread_t th;
    uint64_t t0;
    int i;

    printf("host_lifecycle:\n");
    setvbuf(stdout, NULL, _IONBF, 0);

    /* Foreground: the gate is a no-op and nothing is counted. */
    check(!xbox_HostSuspended(), "starts in the foreground");
    xbox_HostGate();
    check(1, "the gate returns at once in the foreground");
    xbox_HostResume();
    check(xbox_HostResumes() == 0 && s_trail[0] == 0,
          "a Resume with no Suspend runs nothing");

    check(xbox_HostLifecycleHook(hook_a) && xbox_HostLifecycleHook(hook_b)
          && xbox_HostLifecycleHook(hook_a), "two hooks, one registered twice");

    t0 = xbox_HostNowNs();
    xbox_HostSuspend();
    check(xbox_HostSuspended(), "Suspend closes the gate");
    check(strcmp(s_trail, "AB") == 0, "hooks run once each, in order, on the way out");
    check(s_deadline_a >= t0 + XBOX_HOST_SUSPEND_WAIT_NS
          && s_deadline_a <= xbox_HostNowNs() + XBOX_HOST_SUSPEND_WAIT_NS,
          "the hooks get the suspend deadline");
    xbox_HostSuspend();
    check(strcmp(s_trail, "AB") == 0, "a second Suspend runs nothing");

    /* A thread about to submit GPU work waits at the gate. */
    pthread_create(&th, NULL, submitter, NULL);
    xbox_HostSleepNs(60 * MS);
    check(!__atomic_load_n(&s_through, __ATOMIC_SEQ_CST),
          "a submitter is held at the gate while away");

    xbox_HostResume();
    pthread_join(th, NULL);
    check(__atomic_load_n(&s_through, __ATOMIC_SEQ_CST), "Resume lets it through");
    check(!xbox_HostSuspended(), "Resume opens the gate");
    check(strcmp(s_trail, "ABba") == 0, "hooks run in reverse on the way back");
    check(xbox_HostResumes() == 1, "one round counted");
    check(xbox_HostLastAwayNs() >= 60 * MS && xbox_HostLastAwayNs() < 10000 * MS,
          "the time away is measured");
    xbox_HostResume();
    check(xbox_HostResumes() == 1 && strcmp(s_trail, "ABba") == 0,
          "a second Resume runs nothing");

    /* A looping thread (the Android timer and present gates) parks across
     * a whole Suspend and Resume. */
    {
        pthread_t lt;
        int r0, r1, r2;
        pthread_create(&lt, NULL, looper, NULL);
        xbox_HostSleepNs(30 * MS);
        r0 = __atomic_load_n(&s_rounds, __ATOMIC_SEQ_CST);
        xbox_HostSuspend();
        xbox_HostSleepNs(10 * MS);             /* the round in flight ends */
        r1 = __atomic_load_n(&s_rounds, __ATOMIC_SEQ_CST);
        xbox_HostSleepNs(60 * MS);
        r2 = __atomic_load_n(&s_rounds, __ATOMIC_SEQ_CST);
        check(r0 > 0 && r1 == r2, "a looping thread stops at the gate while away");
        xbox_HostResume();
        xbox_HostSleepNs(30 * MS);
        check(__atomic_load_n(&s_rounds, __ATOMIC_SEQ_CST) > r2,
              "...and loops again after Resume");
        __atomic_store_n(&s_loop_stop, 1, __ATOMIC_SEQ_CST);
        pthread_join(lt, NULL);
    }

    {
        pthread_t ct[2];
        for (i = 0; i < 2; i++)
            pthread_create(&ct[i], NULL, counted_submitter, NULL);
        for (i = 0; i < 40; i++) {
            xbox_HostSuspend();
            while (__atomic_load_n(&s_count, __ATOMIC_SEQ_CST) > 0)
                ;
            __atomic_store_n(&s_drained, 1, __ATOMIC_SEQ_CST);
            xbox_HostSleepNs(MS);
            __atomic_store_n(&s_drained, 0, __ATOMIC_SEQ_CST);
            xbox_HostResume();
            xbox_HostSleepNs(MS);
        }
        __atomic_store_n(&s_stop, 1, __ATOMIC_SEQ_CST);
        for (i = 0; i < 2; i++)
            pthread_join(ct[i], NULL);
        check(__atomic_load_n(&s_violations, __ATOMIC_SEQ_CST) == 0
              && __atomic_load_n(&s_count, __ATOMIC_SEQ_CST) == 0,
              "a counted submitter never commits past a drained count");
    }

    /* Two hooks in; six more fill the table and the ninth is refused. */
    {
        xbox_host_hook more[] = { f1, f2, f3, f4, f5, f6, f7 };
        int ok = 1;
        for (i = 0; i < 6; i++)
            ok &= xbox_HostLifecycleHook(more[i]);
        check(ok && !xbox_HostLifecycleHook(more[6]), "the ninth hook is refused");
    }

    printf(failures ? "FAILED (%d)\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
