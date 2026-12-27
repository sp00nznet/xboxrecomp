/*
 * nv2a_pipe_sync.c - see nv2a_pipe_sync.h.
 */
#include "nv2a_pipe_sync.h"

#ifdef _WIN32
#define PS_LOCK(s)      AcquireSRWLockExclusive(&(s)->lock)
#define PS_UNLOCK(s)    ReleaseSRWLockExclusive(&(s)->lock)
#define PS_WAIT(s)      SleepConditionVariableSRW(&(s)->cv, &(s)->lock, INFINITE, 0)
#define PS_WAKE(s)      WakeAllConditionVariable(&(s)->cv)
#else
#define PS_LOCK(s)      pthread_mutex_lock(&(s)->lock)
#define PS_UNLOCK(s)    pthread_mutex_unlock(&(s)->lock)
#define PS_WAIT(s)      pthread_cond_wait(&(s)->cv, &(s)->lock)
#define PS_WAKE(s)      pthread_cond_broadcast(&(s)->cv)
#endif

void nv2a_pipe_sync_init(Nv2aPipeSync *s)
{
#ifdef _WIN32
    InitializeSRWLock(&s->lock);
    InitializeConditionVariable(&s->cv);
#else
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cv, NULL);
#endif
    s->busy = s->draining = s->barrier_wait = s->stop = 0;
    s->barrier = NV2A_PIPE_NO_BARRIER;
    s->passed = 0;
    s->signal_at = UINT32_MAX;
    s->gated_barrier = s->gated_drain = 0;
}

void nv2a_pipe_sync_submit(Nv2aPipeSync *s, uint32_t barrier)
{
    PS_LOCK(s);
    if (s->stop) {          /* shut down: nothing would run it */
        PS_UNLOCK(s);
        return;
    }
    s->barrier = barrier;
    s->passed = 0;
    s->busy = 1;
    PS_WAKE(s);
    PS_UNLOCK(s);
}

int nv2a_pipe_sync_barrier(Nv2aPipeSync *s)
{
    int had;

    PS_LOCK(s);
    had = s->barrier != NV2A_PIPE_NO_BARRIER;
    if (had) {
        /* A gated write before the barrier may be waiting for this. */
        s->barrier_wait = 1;
        PS_WAKE(s);
        while (s->busy && s->passed < s->barrier)
            PS_WAIT(s);
        s->barrier_wait = 0;
    }
    PS_UNLOCK(s);
    return had;
}

void nv2a_pipe_sync_drain(Nv2aPipeSync *s)
{
    PS_LOCK(s);
    s->draining = 1;
    PS_WAKE(s);
    while (s->busy)
        PS_WAIT(s);
    s->draining = 0;
    PS_UNLOCK(s);
}

int nv2a_pipe_sync_busy(Nv2aPipeSync *s)
{
    return __atomic_load_n(&s->busy, __ATOMIC_ACQUIRE);
}

int nv2a_pipe_sync_take(Nv2aPipeSync *s)
{
    int got;

    PS_LOCK(s);
    while (!s->busy && !s->stop)
        PS_WAIT(s);
    got = s->busy;
    /* Read under the lock submit wrote it under. */
    s->signal_at = s->barrier != NV2A_PIPE_NO_BARRIER ? s->barrier : UINT32_MAX;
    PS_UNLOCK(s);
    return got;
}

void nv2a_pipe_sync_stop(Nv2aPipeSync *s)
{
    PS_LOCK(s);
    s->stop = 1;
    PS_WAKE(s);
    PS_UNLOCK(s);
}

void nv2a_pipe_sync_signal_(Nv2aPipeSync *s, uint32_t n)
{
    s->signal_at = UINT32_MAX;
    PS_LOCK(s);
    s->passed = n;
    PS_WAKE(s);
    PS_UNLOCK(s);
}

void nv2a_pipe_sync_done(Nv2aPipeSync *s)
{
    s->signal_at = UINT32_MAX;
    PS_LOCK(s);
    s->busy = 0;
    PS_WAKE(s);
    PS_UNLOCK(s);
}

int nv2a_pipe_sync_gate(Nv2aPipeSync *s, uint32_t pos)
{
    int in_barrier;

    PS_LOCK(s);
    /* A word before the barrier: its write lands in this grant's barrier
     * wait, as a stock walk's would in the same grant. Any later word's
     * waits for the next drain: never "whenever the ack thread happens to
     * still be in its wait", which would put it in either grant by timing. */
    for (;;) {
        in_barrier = s->barrier_wait && pos < s->barrier;
        if (in_barrier || s->draining || s->stop)
            break;
        PS_WAIT(s);
    }
    if (in_barrier)
        s->gated_barrier++;
    else if (s->draining)
        s->gated_drain++;
    else {
        PS_UNLOCK(s);
        return -1;
    }
    PS_UNLOCK(s);
    return in_barrier;
}
