/*
 * det.pipe's hand-off (nv2a_pipe_sync.c, openspec det-pipe).
 *
 * The ack thread hands the pipe thread a copy of a segment and, when the
 * copy holds a guarded fence, waits inside the grant until the pipe has run
 * every word up to it; the next pass drains the rest. A backend write into
 * guest memory from the pipe thread (the gate) must land with every guest
 * thread parked, at a point the stream fixes: in the barrier wait for a word
 * before the barrier, in the next drain for any other. Which of the two
 * must never depend on timing, or two hosts' RAM hashes part.
 *
 *   order      no barrier: barrier() returns at once, drain() waits for the
 *              copy's end
 *   barrier    barrier() returns only once the pipe has passed the barrier
 *              word, and before the copy's end (the pipe then waits on a
 *              flag the ack thread sets after barrier() returns)
 *   gates      a write before the barrier lands in the barrier wait, one at
 *              or after it waits for the drain (not "while the ack thread
 *              still happens to be in its wait"), one with no barrier in the
 *              drain
 *   stop       shutdown: a pipe thread waiting for a copy returns 0 from
 *              take, and a write waiting at the gate is let go with -1 (the
 *              guest is not parked: the caller drops the write)
 *   stress     20000 copies with random lengths, barriers, gates and
 *              jitter on both threads: every write lands in the phase its
 *              position says, and the barrier never returns before the
 *              pipe passed it
 */
#include "nv2a_pipe_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- threads ----------------------------------------------------------- */

#ifdef _WIN32
typedef HANDLE test_thread;
typedef struct { void *(*fn)(void *); void *arg; } thunk;
static DWORD WINAPI thread_thunk(LPVOID p)
{
    thunk t = *(thunk *)p;
    free(p);
    t.fn(t.arg);
    return 0;
}
static void thread_start(test_thread *t, void *(*fn)(void *), void *arg)
{
    thunk *p = (thunk *)malloc(sizeof *p);
    p->fn = fn;
    p->arg = arg;
    *t = CreateThread(NULL, 0, thread_thunk, p, 0, NULL);
}
static void thread_join(test_thread t)
{
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
static void sleep_ms(unsigned ms) { Sleep(ms); }
#else
typedef pthread_t test_thread;
static void thread_start(test_thread *t, void *(*fn)(void *), void *arg)
{
    pthread_create(t, NULL, fn, arg);
}
static void thread_join(test_thread t) { pthread_join(t, NULL); }
static void sleep_ms(unsigned ms)
{
    struct timespec ts = { 0, (long)ms * 1000000L };
    nanosleep(&ts, NULL);
}
#endif


static void spin_jitter(unsigned r)
{
    volatile unsigned k;
    for (k = 0; k < (r & 255u) * 8u; k++)
        ;
}

/* The ack thread's phase, as a gated write sees it when it lands. */
enum { PH_IDLE, PH_BARRIER, PH_RUN, PH_DRAIN };
static int s_phase;
static void phase_set(int p) { __atomic_store_n(&s_phase, p, __ATOMIC_SEQ_CST); }
static int phase_get(void) { return __atomic_load_n(&s_phase, __ATOMIC_SEQ_CST); }

#define MAX_GATES 8
typedef struct {
    Nv2aPipeSync sync;
    /* The copy the pipe runs next, written before submit. */
    uint32_t n, barrier;
    uint32_t gate_pos[MAX_GATES];
    int ngates;
    int landed_phase[MAX_GATES];
    uint32_t passed_max;          /* words passed when the barrier returned */
    volatile uint32_t pipe_at;    /* the pipe's word, for the barrier check */
    int hold_after_barrier;       /* the pipe waits on `released` past it */
    volatile int released;
    int rounds;                   /* copies to run, then the thread exits */
    unsigned seed;
} Rig;

static unsigned rnd(unsigned *s)
{
    *s = *s * 1103515245u + 12345u;
    return *s >> 8;
}

static void *pipe_fn(void *arg)
{
    Rig *r = (Rig *)arg;
    unsigned seed = r->seed ^ 0x9E3779B9u;
    int round;

    for (round = 0; round < r->rounds; round++) {
        uint32_t i;
        int g;
        nv2a_pipe_sync_take(&r->sync);
        for (i = 0; i < r->n; i++) {
            for (g = 0; g < r->ngates; g++)
                if (r->gate_pos[g] == i) {
                    nv2a_pipe_sync_gate(&r->sync, i);
                    r->landed_phase[g] = phase_get();
                }
            spin_jitter(rnd(&seed));
            __atomic_store_n(&r->pipe_at, i + 1, __ATOMIC_SEQ_CST);
            nv2a_pipe_sync_passed(&r->sync, i + 1);
            if (r->hold_after_barrier && i + 1 == r->barrier)
                while (!__atomic_load_n(&r->released, __ATOMIC_SEQ_CST))
                    sleep_ms(1);
        }
        for (g = 0; g < r->ngates; g++)
            if (r->gate_pos[g] >= r->n) {      /* walk_end's flush */
                nv2a_pipe_sync_gate(&r->sync, r->n);
                r->landed_phase[g] = phase_get();
            }
        nv2a_pipe_sync_done(&r->sync);
    }
    return NULL;
}

/* One copy, the ack thread's side: submit, barrier, guest time, drain. */
static void ack_round(Rig *r, unsigned guest_spin)
{
    phase_set(PH_BARRIER);
    nv2a_pipe_sync_submit(&r->sync, r->barrier);
    nv2a_pipe_sync_barrier(&r->sync);
    r->passed_max = __atomic_load_n(&r->pipe_at, __ATOMIC_SEQ_CST);
    phase_set(PH_RUN);
    __atomic_store_n(&r->released, 1, __ATOMIC_SEQ_CST);
    spin_jitter(guest_spin);
    phase_set(PH_DRAIN);
    nv2a_pipe_sync_drain(&r->sync);
    phase_set(PH_IDLE);
}

static void rig_init(Rig *r, int rounds)
{
    memset(r, 0, sizeof *r);
    nv2a_pipe_sync_init(&r->sync);
    r->rounds = rounds;
}

static void case_order(void)
{
    Rig r;
    test_thread t;

    rig_init(&r, 1);
    r.n = 64;
    r.barrier = NV2A_PIPE_NO_BARRIER;
    thread_start(&t, pipe_fn, &r);
    phase_set(PH_BARRIER);
    nv2a_pipe_sync_submit(&r.sync, r.barrier);
    CHECK(nv2a_pipe_sync_barrier(&r.sync) == 0, "no barrier, yet barrier() waited");
    nv2a_pipe_sync_drain(&r.sync);
    CHECK(r.pipe_at == 64, "drain returned at word %u of 64", r.pipe_at);
    CHECK(!nv2a_pipe_sync_busy(&r.sync), "busy after the drain");
    thread_join(t);
}

static void case_barrier(void)
{
    Rig r;
    test_thread t;

    rig_init(&r, 1);
    r.n = 100;
    r.barrier = 40;
    r.hold_after_barrier = 1;
    thread_start(&t, pipe_fn, &r);
    ack_round(&r, 0);
    CHECK(r.passed_max >= 40, "barrier returned at word %u, before 40", r.passed_max);
    CHECK(r.passed_max < 100 || r.passed_max == 40,
          "barrier waited for the copy's end (%u)", r.passed_max);
    thread_join(t);
}

static void case_gates(void)
{
    Rig r;
    test_thread t;

    rig_init(&r, 3);
    thread_start(&t, pipe_fn, &r);
    /* Before, at and after the barrier, and walk_end's. */
    r.n = 50;
    r.barrier = 20;
    r.ngates = 4;
    r.gate_pos[0] = 5;
    r.gate_pos[1] = 19;
    r.gate_pos[2] = 20;
    r.gate_pos[3] = 50;
    r.hold_after_barrier = 0;
    ack_round(&r, 100000);
    CHECK(r.landed_phase[0] == PH_BARRIER, "word 5 landed in phase %d", r.landed_phase[0]);
    CHECK(r.landed_phase[1] == PH_BARRIER, "word 19 landed in phase %d", r.landed_phase[1]);
    CHECK(r.landed_phase[2] == PH_DRAIN, "word 20 landed in phase %d", r.landed_phase[2]);
    CHECK(r.landed_phase[3] == PH_DRAIN, "walk end landed in phase %d", r.landed_phase[3]);
    /* No barrier: the drain. */
    r.barrier = NV2A_PIPE_NO_BARRIER;
    r.ngates = 1;
    r.gate_pos[0] = 3;
    ack_round(&r, 1000);
    CHECK(r.landed_phase[0] == PH_DRAIN, "no barrier: landed in phase %d", r.landed_phase[0]);
    /* A barrier on the last word: a write at the end waits for the drain. */
    r.barrier = 50;
    r.gate_pos[0] = 50;
    ack_round(&r, 1000);
    CHECK(r.landed_phase[0] == PH_DRAIN, "end write landed in phase %d", r.landed_phase[0]);
    CHECK(r.sync.gated_barrier == 2 && r.sync.gated_drain == 4,
          "counters %u in barriers, %u at drains (2, 4)", r.sync.gated_barrier,
          r.sync.gated_drain);
    thread_join(t);
}

static void case_stress(void)
{
    enum { ROUNDS = 20000 };
    Rig r;
    test_thread t;
    unsigned seed = 12345;
    int round, bad = 0, early = 0;

    rig_init(&r, ROUNDS);
    r.seed = seed;
    thread_start(&t, pipe_fn, &r);
    for (round = 0; round < ROUNDS; round++) {
        int g;
        r.n = 1 + rnd(&seed) % 200;
        r.barrier = rnd(&seed) % 3 ? 1 + rnd(&seed) % r.n : NV2A_PIPE_NO_BARRIER;
        r.ngates = (int)(rnd(&seed) % (MAX_GATES + 1));
        for (g = 0; g < r.ngates; g++) {
            r.gate_pos[g] = rnd(&seed) % (r.n + 1);
            r.landed_phase[g] = -1;
        }
        r.pipe_at = 0;
        ack_round(&r, rnd(&seed));
        if (r.barrier != NV2A_PIPE_NO_BARRIER && r.passed_max < r.barrier)
            early++;
        for (g = 0; g < r.ngates; g++) {
            int want = r.barrier != NV2A_PIPE_NO_BARRIER && r.gate_pos[g] < r.barrier
                     ? PH_BARRIER : PH_DRAIN;
            if (r.landed_phase[g] != want && bad++ < 5)
                printf("  round %d: write at %u (barrier %u, n %u) landed in %d, want %d\n",
                       round, r.gate_pos[g], r.barrier, r.n, r.landed_phase[g], want);
        }
    }
    thread_join(t);
    CHECK(bad == 0, "%d writes landed in the wrong phase", bad);
    CHECK(early == 0, "%d barriers returned before the pipe passed them", early);
}

static Nv2aPipeSync s_stop_sync;
static int s_stop_took = -1;
static void *stop_take_fn(void *arg)
{
    (void)arg;
    __atomic_store_n(&s_stop_took, nv2a_pipe_sync_take(&s_stop_sync), __ATOMIC_SEQ_CST);
    return NULL;
}
static void *stop_gate_fn(void *arg)
{
    (void)arg;
    /* -1: stopped, so the caller drops its write (the guest is not parked). */
    __atomic_store_n(&s_stop_took, nv2a_pipe_sync_gate(&s_stop_sync, 5) == -1 ? 2 : 3,
                     __ATOMIC_SEQ_CST);
    return NULL;
}

static void case_stop(void)
{
    test_thread t;

    nv2a_pipe_sync_init(&s_stop_sync);
    thread_start(&t, stop_take_fn, NULL);
    sleep_ms(20);
    CHECK(__atomic_load_n(&s_stop_took, __ATOMIC_SEQ_CST) == -1, "take returned with no copy");
    nv2a_pipe_sync_stop(&s_stop_sync);
    thread_join(t);
    CHECK(s_stop_took == 0, "take after stop: %d", s_stop_took);
    /* A gated write with no drain coming (the ack thread is gone). */
    nv2a_pipe_sync_init(&s_stop_sync);
    s_stop_took = -1;
    nv2a_pipe_sync_submit(&s_stop_sync, NV2A_PIPE_NO_BARRIER);
    thread_start(&t, stop_gate_fn, NULL);
    sleep_ms(20);
    CHECK(__atomic_load_n(&s_stop_took, __ATOMIC_SEQ_CST) == -1, "gate opened early");
    nv2a_pipe_sync_stop(&s_stop_sync);
    thread_join(t);
    CHECK(s_stop_took == 2, "gate after stop: %d", s_stop_took);
}

int main(void)
{
    case_order();
    case_barrier();
    case_gates();
    case_stop();
    case_stress();
    printf("%s\n", s_fail ? "pipe_sync: FAIL" : "pipe_sync: ok");
    return s_fail != 0;
}
