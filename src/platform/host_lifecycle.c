/*
 * host_lifecycle.c - the gate and hooks for an app going to the background
 * (host_lifecycle.h).
 */
#include "host_lifecycle.h"

#include <pthread.h>
#include <stdio.h>

#include "host_time.h"
#include "mem_stats.h"
#include "recomp_stdio.h"

#define MAX_HOOKS 8

static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;
static xbox_host_hook s_hooks[MAX_HOOKS];
static int s_nhooks;
static int s_suspended;            /* written under s_mu, read relaxed */
static uint64_t s_since_ns;        /* when the last Suspend closed the gate */
static uint64_t s_last_away_ns;
static unsigned s_resumes;

int xbox_HostLifecycleHook(xbox_host_hook fn)
{
    int i, ok = 1;

    pthread_mutex_lock(&s_mu);
    for (i = 0; i < s_nhooks && s_hooks[i] != fn; i++)
        ;
    if (i == s_nhooks) {
        if (s_nhooks < MAX_HOOKS)
            s_hooks[s_nhooks++] = fn;
        else
            ok = 0;
    }
    pthread_mutex_unlock(&s_mu);
    return ok;
}

void xbox_HostSuspend(void)
{
    xbox_host_hook hooks[MAX_HOOKS];
    uint64_t t0, deadline;
    int i, n;

    pthread_mutex_lock(&s_mu);
    if (s_suspended) {
        pthread_mutex_unlock(&s_mu);
        return;
    }
    t0 = xbox_HostNowNs();
    __atomic_store_n(&s_suspended, 1, __ATOMIC_SEQ_CST);
    s_since_ns = t0;
    n = s_nhooks;
    for (i = 0; i < n; i++)
        hooks[i] = s_hooks[i];
    pthread_mutex_unlock(&s_mu);

    /* Outside the lock: a hook waits for GPU work that a gated thread
     * must not need s_mu to finish. */
    deadline = t0 + XBOX_HOST_SUSPEND_WAIT_NS;
    for (i = 0; i < n; i++)
        hooks[i](1, deadline);
    fprintf(stderr, "[HOST] background: GPU submits gated, %d hook%s done in %.1f ms\n",
            n, n == 1 ? "" : "s", (double)(xbox_HostNowNs() - t0) / 1e6);
    /* iOS may end a suspended app without another word: the log so far
     * must already be on disk. */
    recomp_stdio_flush();
    fflush(stdout);
    fflush(stderr);
}

void xbox_HostResume(void)
{
    xbox_host_hook hooks[MAX_HOOKS];
    uint64_t away;
    unsigned nth;
    int i, n;

    pthread_mutex_lock(&s_mu);
    if (!s_suspended) {
        pthread_mutex_unlock(&s_mu);
        return;
    }
    away = xbox_HostNowNs() - s_since_ns;
    s_last_away_ns = away;
    nth = ++s_resumes;
    n = s_nhooks;
    for (i = 0; i < n; i++)
        hooks[i] = s_hooks[i];
    __atomic_store_n(&s_suspended, 0, __ATOMIC_SEQ_CST);
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mu);

    for (i = n - 1; i >= 0; i--)
        hooks[i](0, 0);
    fprintf(stderr, "[HOST] foreground after %.1f s away (resume %u)\n",
            (double)away / 1e9, nth);
}

int xbox_HostSuspended(void)
{
    return __atomic_load_n(&s_suspended, __ATOMIC_RELAXED);
}

void xbox_HostGate(void)
{
    if (!__atomic_load_n(&s_suspended, __ATOMIC_ACQUIRE))
        return;
    pthread_mutex_lock(&s_mu);
    while (s_suspended)
        pthread_cond_wait(&s_cv, &s_mu);
    pthread_mutex_unlock(&s_mu);
}

void xbox_HostGateCount(int *in_flight)
{
    for (;;) {
        __atomic_add_fetch(in_flight, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&s_suspended, __ATOMIC_SEQ_CST))
            return;
        __atomic_sub_fetch(in_flight, 1, __ATOMIC_SEQ_CST);
        xbox_HostGate();
    }
}

unsigned xbox_HostResumes(void)
{
    unsigned n;

    pthread_mutex_lock(&s_mu);
    n = s_resumes;
    pthread_mutex_unlock(&s_mu);
    return n;
}

uint64_t xbox_HostLastAwayNs(void)
{
    uint64_t v;

    pthread_mutex_lock(&s_mu);
    v = s_last_away_ns;
    pthread_mutex_unlock(&s_mu);
    return v;
}

void xbox_HostLowMemory(void)
{
    struct mem_stats m;
    char line[512];

    mem_stats_read(&m);
    mem_stats_format(line, sizeof line, "lowmem", -1, &m, "system warning");
    fprintf(stderr, "[MEM] %s\n", line);
    recomp_stdio_flush();
    fflush(stderr);
}

void xbox_HostTerminating(void)
{
    mem_stats_exit_line("terminating");
    recomp_stdio_flush();
    fflush(stdout);
    fflush(stderr);
}
