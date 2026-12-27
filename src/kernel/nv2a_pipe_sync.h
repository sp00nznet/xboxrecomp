/*
 * nv2a_pipe_sync.h - det_pipe's hand-off between the ack thread and the
 * pipe thread (openspec det-pipe; nv2a_pb_scan.c has the walk around it).
 *
 * In the deterministic mode with fixed visibility results the ack thread
 * walks a segment's visible half inside the grant and hands a copy of its
 * words to the pipe thread, which runs the render half while the guest runs
 * on. Three rules keep guest memory a function of guest progress only:
 *
 *   drain    the ack thread's next pass waits for the copy's end before it
 *            reads the executor or calls the backend (nv2a_pipe_sync_drain);
 *   barrier  the copy's last completion signal the guard tracks (a fence's
 *            semaphore release, by default): the ack thread waits inside the
 *            grant, every guest thread still parked, until the pipe has run
 *            every word up to it. A title that waits on that fence and then
 *            rewrites a buffer, or reads a surface back, finds the draws
 *            before it done, as on the console (nv2a_pipe_sync_barrier);
 *   gate     a backend write into guest memory on the pipe thread lands only
 *            while every guest thread is parked at a point fixed by the
 *            stream: during the barrier wait for a word before the barrier,
 *            else during the next drain (nv2a_pipe_sync_gate).
 *
 * No runtime dependency (pthreads, or Win32 on Windows), so the rules are
 * tested on their own (tests/pipe_sync).
 */
#ifndef NV2A_PIPE_SYNC_H
#define NV2A_PIPE_SYNC_H

#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* No barrier in the copy. */
#define NV2A_PIPE_NO_BARRIER 0u

typedef struct Nv2aPipeSync {
#ifdef _WIN32
    SRWLOCK lock;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t lock;
    pthread_cond_t cv;
#endif
    int busy;            /* a copy handed over and not yet run to its end */
    int draining;        /* the ack thread drains: every gated write may land */
    int stop;            /* shutdown: take returns 0, gates open */
    int barrier_wait;    /* the ack thread waits for `passed` to reach `barrier` */
    uint32_t barrier;    /* words the pipe runs before the guest may resume */
    uint32_t passed;     /* words of the copy run so far (pipe thread writes) */
    /* Pipe thread only: the barrier still to signal (UINT32_MAX: none). */
    uint32_t signal_at;
    /* Counters, under the lock. */
    uint32_t gated_barrier;   /* writes landed in a barrier wait */
    uint32_t gated_drain;     /* writes landed in a drain */
} Nv2aPipeSync;

void nv2a_pipe_sync_init(Nv2aPipeSync *s);

/* Ack thread. Hand a copy over (busy); `barrier` is the count of words the
 * pipe must run before nv2a_pipe_sync_barrier returns, or NO_BARRIER. */
void nv2a_pipe_sync_submit(Nv2aPipeSync *s, uint32_t barrier);
/* Ack thread, right after submit, still inside the grant: wait until the
 * pipe has run `barrier` words (or the whole copy). Lets the pipe's gated
 * writes before the barrier land meanwhile. 1 when there was a barrier. */
int nv2a_pipe_sync_barrier(Nv2aPipeSync *s);
/* Ack thread, at the top of a pass with every guest thread parked: let the
 * copy run to its end, its gated writes landing now. */
void nv2a_pipe_sync_drain(Nv2aPipeSync *s);
/* Ack thread or anyone: a copy is still running. */
int nv2a_pipe_sync_busy(Nv2aPipeSync *s);

/* Shutdown: the pipe thread's take returns 0, gates open, and later
 * submits are dropped. */
void nv2a_pipe_sync_stop(Nv2aPipeSync *s);

/* Pipe thread. Wait for a copy; 0 once stopped. */
int nv2a_pipe_sync_take(Nv2aPipeSync *s);
/* Pipe thread: `n` words of the copy run. Cheap until n reaches the
 * barrier, which it signals once. */
static inline void nv2a_pipe_sync_passed(Nv2aPipeSync *s, uint32_t n);
void nv2a_pipe_sync_signal_(Nv2aPipeSync *s, uint32_t n);
/* Pipe thread: the copy has run to its end. */
void nv2a_pipe_sync_done(Nv2aPipeSync *s);
/* Pipe thread: a write into (or a read of guest memory the copy does not
 * hold) while running word `pos` (0-based) of the copy; returns once it may
 * land, i.e. with every guest thread parked. 1 when it landed in a barrier
 * wait, 0 in a drain, -1 when the gate opened because of a stop: nothing is
 * parked then, so the caller drops the write (or reads what it reads at
 * exit, when nothing it draws matters). */
int nv2a_pipe_sync_gate(Nv2aPipeSync *s, uint32_t pos);

static inline void nv2a_pipe_sync_passed(Nv2aPipeSync *s, uint32_t n)
{
    if (n >= s->signal_at)
        nv2a_pipe_sync_signal_(s, n);
}

#ifdef __cplusplus
}
#endif

#endif /* NV2A_PIPE_SYNC_H */
