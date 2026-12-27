/* The visibility-test tracker (nv2a_occ, nv2a_backend_common.h) against fake
 * query ops: a query's result is in once the fake clock reaches the time set
 * when it began, and the pool counts gets and puts. The report words are read
 * back from a guest-memory array. One "[occ_reports] name: PASS|FAIL" line a
 * case. The settle is the fix: a report still pending at the end
 * of a walk, a semaphore release or the flip reads its address's last count
 * (or visible the first time), never TESTINCOMPLETE. The cases run with no
 * settle wait unless they set one; "the bound" covers the default. */
#include <stdio.h>
#include <string.h>
#include "nv2a_backend_common.h"

#define CHECK(x) \
    do { if (!(x)) { printf("  line %d: %s\n", __LINE__, #x); return 1; } } while (0)

#define NQ 2048
struct fq {
    uint64_t ready_at, value;
    int out;
};
static struct fq s_q[NQ];
static int s_qn;
static uint64_t s_clock, s_tick;    /* s_tick: added on every now_us call */
static uint64_t s_lat, s_val;       /* the next query begun: latency, samples */
static unsigned s_gets, s_puts, s_bad;
static uint32_t s_mem[1024];        /* 4 KiB of "guest memory" */

static void *q_get(void *c)
{
    int i;
    (void)c;
    for (i = 0; i < NQ; i++) {
        int k = (s_qn + i) % NQ;
        if (!s_q[k].out) {
            s_q[k].out = 1;
            s_qn = (k + 1) % NQ;
            s_gets++;
            return &s_q[k];
        }
    }
    return NULL;
}

static void q_put(void *c, void *q)
{
    (void)c;
    if (!((struct fq *)q)->out)
        s_bad++;                    /* put twice */
    ((struct fq *)q)->out = 0;
    s_puts++;
}

static struct fq *s_open;           /* the query begun and not ended */

static void q_begin(void *c, void *q)
{
    (void)c;
    ((struct fq *)q)->ready_at = s_clock + s_lat;
    ((struct fq *)q)->value = s_val;
    s_open = (struct fq *)q;
}

static void q_end(void *c, void *q) { (void)c; (void)q; s_open = NULL; }

/* A draw of n samples: the open query, if any, counts them. */
static void draw(uint64_t n)
{
    if (s_open)
        s_open->value += n;
}

static int q_result(void *c, void *q, int flush, uint64_t *n)
{
    (void)c;
    (void)flush;
    if (s_clock < ((struct fq *)q)->ready_at)
        return 0;
    *n = ((struct fq *)q)->value;
    return 1;
}

static uint64_t q_now(void *c)
{
    (void)c;
    s_clock += s_tick;
    return s_clock;
}

/* The backend's blocking wait, as a fence or a completed handler would do
 * it: the clock jumps to when q's result is in, or by the whole timeout.
 * s_wait_can 0 is a backend that cannot wait (no fence): it returns -1 at
 * once, the settle polls and counts no wait. */
static unsigned s_waits;
static int s_wait_can;

static int q_wait(void *c, void *q, uint64_t us)
{
    const struct fq *f = (const struct fq *)q;
    (void)c;
    s_waits++;
    if (!s_wait_can)
        return -1;
    if (s_clock >= f->ready_at)
        return 1;
    if (f->ready_at - s_clock <= us) {
        s_clock = f->ready_at;
        return 1;
    }
    s_clock += us;
    return 0;
}

static const struct nv2a_occ_ops s_ops = { q_get, q_put, q_begin, q_end, q_result, q_now, NULL, NULL };
static const struct nv2a_occ_ops s_ops_wait = {
    q_get, q_put, q_begin, q_end, q_result, q_now, NULL, q_wait
};
static struct nv2a_occ s_o;

static void fresh(void)
{
    memset(s_q, 0, sizeof s_q);
    memset(s_mem, 0, sizeof s_mem);
    s_qn = 0;
    s_open = NULL;
    s_clock = 1000000;
    s_tick = 0;
    s_lat = 0;
    s_val = 0;
    s_gets = s_puts = s_bad = 0;
    s_waits = 0;
    s_wait_can = 1;
    nv2a_occ_init(&s_o, &s_ops, (uint8_t *)s_mem);
    nv2a_occ_set_scale(&s_o, 1);
    nv2a_occ_set_settle(&s_o, 0);       /* the fake clock stands still */
}

/* BeginVisibilityTest / EndVisibilityTest at va: one stretch counting
 * `val` samples, its result in `lat` us after it began. */
static void vtest(uint32_t va, uint64_t lat, uint64_t val)
{
    s_lat = lat;
    s_val = val;
    s_mem[va / 4 + 3] = 0xFFFFFFFFu;   /* what EndVisibilityTest writes */
    nv2a_occ_zpass_clear(&s_o);
    nv2a_occ_zpass(&s_o, 1);
    nv2a_occ_zpass(&s_o, 0);
    nv2a_occ_report(&s_o, va, 0);
}

static uint32_t count_at(uint32_t va) { return s_mem[va / 4 + 2]; }
static uint32_t status_at(uint32_t va) { return s_mem[va / 4 + 3]; }

static int last_of(uint32_t va, uint32_t *c)
{
    int i;
    for (i = 0; i < s_o.nlast; i++)
        if (s_o.last[i].va == va) {
            *c = s_o.last[i].count;
            return 1;
        }
    return 0;
}

/* Case 9, for every case: once every result is in or too old, every query
 * the tracker took has gone back, once. */
static int drained(void)
{
    s_clock += 10 * NV2A_OCC_LATE_US;
    nv2a_occ_poll(&s_o, 1);
    nv2a_occ_flip(&s_o);
    return s_o.npend == 0 && s_o.nret == 0 && s_gets == s_puts && !s_bad;
}

enum { A = 0x100, B = 0x200, C = 0x300, D = 0x400 };

static int case_ready(void)
{
    uint32_t c;
    fresh();
    vtest(A, 0, 500);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 500 && status_at(A) == 0);
    CHECK(s_o.settled == 0);
    CHECK(last_of(A, &c) && c == 500);
    CHECK(drained());
    return 0;
}

static int case_stale(void)
{
    uint32_t c;
    fresh();
    vtest(A, 0, 500);
    nv2a_occ_flip(&s_o);
    vtest(A, 5000, 700);
    CHECK(status_at(A) == 0xFFFFFFFFu);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 500 && status_at(A) == 0);
    CHECK(s_o.settled == 1 && s_o.stale == 1 && s_o.first == 0);
    /* The late result amends the settled report... */
    s_clock += 6000;
    nv2a_occ_poll(&s_o, 0);
    CHECK(count_at(A) == 700 && status_at(A) == 0);
    CHECK(s_o.amended == 1);
    CHECK(last_of(A, &c) && c == 700);
    CHECK(s_o.nret == 0);
    /* The next pending test at A reads the late count: one frame stale. */
    vtest(A, 5000, 900);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 700 && status_at(A) == 0);
    CHECK(s_o.stale == 2);
    CHECK(drained());
    return 0;
}

/* A slot the title has reset before the late result stays reset, and a
 * slot a later GET_REPORT named keeps that test's count even when the
 * words match what the settle wrote. */
static int case_amend_guard(void)
{
    uint32_t c;
    fresh();
    vtest(A, 0, 500);
    nv2a_occ_flip(&s_o);
    vtest(A, 5000, 700);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 500 && status_at(A) == 0);
    s_mem[A / 4 + 3] = 0xFFFFFFFFu;
    s_clock += 6000;
    nv2a_occ_poll(&s_o, 0);
    CHECK(status_at(A) == 0xFFFFFFFFu && count_at(A) == 500);
    CHECK(last_of(A, &c) && c == 700 && s_o.amended == 0);
    CHECK(drained());

    fresh();
    vtest(B, 5000, 300);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(B) == NV2A_OCC_VISIBLE && s_o.first == 1);
    /* The next test at B is in before the old result, with the visible
     * count again: the old 300 must not land over it. */
    vtest(B, 0, NV2A_OCC_VISIBLE);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(B) == NV2A_OCC_VISIBLE && status_at(B) == 0);
    s_clock += 6000;
    nv2a_occ_poll(&s_o, 0);
    CHECK(count_at(B) == NV2A_OCC_VISIBLE && s_o.amended == 0);
    CHECK(drained());
    return 0;
}

/* Burnout 3's sun test: ten report slots in rotation, one a
 * frame, each read nine frames after its GET_REPORT, results 12 ms late.
 * Every report settles, the first ten as visible, but each read sees the
 * true count. */
static int case_rotation(void)
{
    enum { SLOTS = 10, SLOT0 = 0x800 };
    int f;
    fresh();
    nv2a_occ_set_delay(&s_o, 12000);
    for (f = 0; f < 40; f++) {
        uint32_t va = SLOT0 + 16 * (uint32_t)(f % SLOTS);
        if (f >= SLOTS) {
            CHECK(status_at(va) == 0);
            CHECK(count_at(va) == 200 + (uint32_t)(f - SLOTS));
        }
        vtest(va, 0, 200 + (uint64_t)f);
        s_clock += 100;
        nv2a_occ_flip(&s_o);
        s_clock += 16600;
        nv2a_occ_poll(&s_o, 0);
    }
    /* Only slot 0 has no count beside it; the rest settle beside (a lone
     * test a flip: the ordinal is never asked). */
    CHECK(s_o.settled == 40 && s_o.first == 1 && s_o.beside == SLOTS - 1
          && s_o.ordinal == 0);
    CHECK(s_o.amended == 40);
    CHECK(drained());
    return 0;
}

/* A slot with no count of its own reads the youngest count beside it
 * before its result is in, never visible; a slot far away still does. */
static int case_near(void)
{
    enum { S0 = 0x800 };
    fresh();
    vtest(S0, 0, 300);
    nv2a_occ_flip(&s_o);
    s_clock += 16600;
    vtest(S0 + 16, 0, 310);
    nv2a_occ_flip(&s_o);
    s_clock += 16600;
    vtest(S0 + 32, 5000, 320);
    vtest(S0 + 0x400, 5000, 330);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(S0 + 32) == 310 && status_at(S0 + 32) == 0);
    CHECK(count_at(S0 + 0x400) == NV2A_OCC_VISIBLE);
    CHECK(s_o.beside == 1 && s_o.first == 1 && s_o.stale == 0 && s_o.ordinal == 0);
    s_clock += 5000;
    nv2a_occ_poll(&s_o, 0);
    CHECK(count_at(S0 + 32) == 320 && count_at(S0 + 0x400) == 330);
    CHECK(drained());
    return 0;
}

/* A borrowed 0 is a count like any other: the sun hidden last flip stays
 * hidden, and the late result still amends it. */
static int case_near_zero(void)
{
    enum { S0 = 0x800 };
    fresh();
    vtest(S0, 0, 0);
    nv2a_occ_flip(&s_o);
    s_clock += 16600;
    vtest(S0 + 16, 5000, 40);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(S0 + 16) == 0 && status_at(S0 + 16) == 0);
    CHECK(s_o.beside == 1 && s_o.first == 0 && s_o.ordinal == 0);
    s_clock += 5000;
    nv2a_occ_poll(&s_o, 0);
    CHECK(count_at(S0 + 16) == 40 && s_o.amended == 1);
    CHECK(drained());
    return 0;
}

/* Several objects tested beside each other every flip (JSRF's lights,
 * SSX 3's flares): a new slot among them borrows from none of them, whether
 * their counts are in or still pending: a new ordinal settles to
 * visible, one the frame before had takes that frame's count. */
static int case_crowd(void)
{
    enum { S0 = 0x800 };
    int f;
    fresh();
    for (f = 0; f < 4; f++) {
        vtest(S0, 0, 400);
        vtest(S0 + 16, 0, 0);           /* hidden */
        nv2a_occ_flip(&s_o);
        s_clock += 16600;
    }
    vtest(S0, 0, 400);
    vtest(S0 + 16, 0, 0);
    vtest(S0 + 32, 5000, 50);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(S0 + 32) == NV2A_OCC_VISIBLE && s_o.beside == 0);
    s_clock += 16600;
    /* The same with the neighbours' results still out. */
    vtest(S0, 5000, 400);
    vtest(S0 + 16, 5000, 0);
    vtest(S0 + 48, 5000, 60);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(S0 + 48) == 50 && s_o.beside == 0 && s_o.ordinal == 1);
    CHECK(count_at(S0 + 16) == 0 && s_o.stale == 2);
    CHECK(drained());
    return 0;
}

/* Quantum Redshift's flares: N tests a frame in one order, each
 * in a fresh slot, every result past the budget. Each settles to the count
 * its ordinal got the frame before, never visible, and the amend brings
 * the true count when it lands; only the first frame has no history. */
static int case_ordinal(void)
{
    enum { N = 6, SLOT0 = 0x800 };
    uint32_t va = SLOT0;
    int f, k;
    fresh();
    for (f = 0; f < 5; f++) {
        for (k = 0; k < N; k++) {
            vtest(va, 9500, (uint64_t)(100 * (k + 1) + f));
            va += 16;
        }
        nv2a_occ_flip(&s_o);
        for (k = 0; k < N; k++) {
            uint32_t at = va - 16 * (uint32_t)(N - k);
            CHECK(status_at(at) == 0);
            CHECK(count_at(at) == (f ? (uint32_t)(100 * (k + 1) + f - 1)
                                     : NV2A_OCC_VISIBLE));
        }
        s_clock += 16600;               /* the results land */
        nv2a_occ_poll(&s_o, 0);
        for (k = 0; k < N; k++)
            CHECK(count_at(va - 16 * (uint32_t)(N - k)) == (uint32_t)(100 * (k + 1) + f));
    }
    CHECK(s_o.settled == 5 * N && s_o.first == N && s_o.ordinal == 4 * N
          && s_o.beside == 0 && s_o.stale == 0 && s_o.amended == 5 * N);
    /* An ordinal's count from another screen is no history: visible. */
    s_clock += 10 * NV2A_OCC_LATE_US;
    nv2a_occ_poll(&s_o, 1);
    vtest(va, 9500, 7);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(va) == NV2A_OCC_VISIBLE && s_o.first == N + 1);
    CHECK(drained());
    return 0;
}

/* The ordinal's history reaches two flips back, no further: an index
 * present three flips ago but absent since names another object (or
 * another screen's zeros, well within NV2A_OCC_LATE_US), so it settles
 * visible; one from the flip before last is still taken. */
static int case_ordinal_bound(void)
{
    enum { SLOT0 = 0x400, STEP = 0x110 };    /* over NV2A_OCC_NEAR apart: no slot beside */
    uint32_t va = SLOT0;
    int f;
    fresh();
    /* Two tests a frame, late, for one frame: ordinals 0 and 1 have counts. */
    vtest(va, 9500, 70); va += STEP;
    vtest(va, 9500, 71); va += STEP;
    nv2a_occ_flip(&s_o);
    s_clock += 16600;
    nv2a_occ_poll(&s_o, 0);
    /* One test a frame for two frames: ordinal 1 goes unused. */
    for (f = 0; f < 2; f++) {
        vtest(va, 9500, 80 + f); va += STEP;
        nv2a_occ_flip(&s_o);
        s_clock += 16600;
        nv2a_occ_poll(&s_o, 0);
    }
    /* Ordinal 1 is back after three flips: no history. Ordinal 0's count
     * from the flip before is taken. */
    vtest(va, 9500, 90); va += STEP;
    vtest(va, 9500, 91);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(va - STEP) == 81 && count_at(va) == NV2A_OCC_VISIBLE);
    CHECK(s_o.first == 3 && s_o.ordinal == 3 && s_o.beside == 0);
    s_clock += 16600;
    nv2a_occ_poll(&s_o, 0);
    CHECK(count_at(va - STEP) == 90 && count_at(va) == 91);
    /* Two flips back is still history: skip one frame, test again. */
    nv2a_occ_flip(&s_o);
    s_clock += 16600;
    va += STEP;
    vtest(va, 9500, 92);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(va) == 90 && s_o.ordinal == 4);
    s_clock += 16600;
    nv2a_occ_poll(&s_o, 0);
    CHECK(drained());
    return 0;
}

/* retired[] full: the oldest settled report goes, and its late result
 * never amends the slot. */
static int case_retired_full(void)
{
    enum { S0 = 0x100 };
    int k;
    fresh();
    for (k = 0; k <= NV2A_OCC_PENDING; k++) {
        vtest(S0 + 16 * (uint32_t)k, 5000, 70);
        nv2a_occ_flip(&s_o);
    }
    CHECK(s_o.ret_drop == 1 && s_o.nret == NV2A_OCC_PENDING);
    CHECK(count_at(S0) == NV2A_OCC_VISIBLE);
    s_clock += 5000;
    nv2a_occ_poll(&s_o, 0);
    CHECK(count_at(S0) == NV2A_OCC_VISIBLE);
    CHECK(count_at(S0 + 16) == 70 && count_at(S0 + 16 * NV2A_OCC_PENDING) == 70);
    CHECK(s_o.amended == NV2A_OCC_PENDING);
    CHECK(drained());
    return 0;
}

static int case_first(void)
{
    fresh();
    vtest(B, 5000, 300);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(B) == NV2A_OCC_VISIBLE && status_at(B) == 0);
    CHECK(s_o.settled == 1 && s_o.first == 1 && s_o.stale == 0);
    CHECK(drained());
    return 0;
}

/* The settle after a walk (on_poll) is the flip's without the flip count:
 * the title reads within the frame, before the flip. */
static int case_walk(void)
{
    fresh();
    vtest(A, 0, 500);
    nv2a_occ_settle(&s_o);
    vtest(A, 5000, 700);
    nv2a_occ_settle(&s_o);
    CHECK(count_at(A) == 500 && status_at(A) == 0);
    CHECK(s_o.settled == 1 && s_o.stale == 1 && s_o.flips == 0);
    /* A last count from another screen is no history: visible. */
    s_clock += 10 * NV2A_OCC_LATE_US;
    nv2a_occ_poll(&s_o, 1);
    vtest(A, 5000, 0);
    nv2a_occ_settle(&s_o);
    CHECK(count_at(A) == NV2A_OCC_VISIBLE && s_o.first == 1);
    CHECK(drained());
    return 0;
}

static int case_supersede(void)
{
    fresh();
    vtest(C, 5000, 10);
    CHECK(s_puts == 0);
    vtest(C, 5000, 20);
    CHECK(s_o.super == 1 && s_puts == 1 && s_o.npend == 1);
    /* The first was never written: the status is the second's pending. */
    CHECK(status_at(C) == 0xFFFFFFFFu);
    nv2a_occ_flip(&s_o);
    CHECK(s_o.settled == 1 && count_at(C) == NV2A_OCC_VISIBLE);
    CHECK(drained());
    return 0;
}

static int case_overflow_late(void)
{
    int i;
    fresh();
    s_lat = 1000000000ull;
    nv2a_occ_zpass_clear(&s_o);
    for (i = 0; i < NV2A_OCC_SEG + 1; i++) {
        nv2a_occ_zpass(&s_o, 1);
        nv2a_occ_zpass(&s_o, 0);
    }
    nv2a_occ_report(&s_o, A, 0);
    nv2a_occ_poll(&s_o, 0);
    CHECK(count_at(A) == NV2A_OCC_VISIBLE && status_at(A) == 0);
    CHECK(s_o.npend == 0 && s_o.settled == 0);
    /* No flip at all: visible after NV2A_OCC_LATE_US, as before. */
    vtest(D, 1000000000ull, 5);
    s_clock += NV2A_OCC_LATE_US / 2;
    nv2a_occ_poll(&s_o, 0);
    CHECK(status_at(D) == 0xFFFFFFFFu);
    s_clock += NV2A_OCC_LATE_US;
    nv2a_occ_poll(&s_o, 0);
    CHECK(count_at(D) == NV2A_OCC_VISIBLE && status_at(D) == 0);
    CHECK(s_o.late == 1 && s_o.settled == 0);
    CHECK(drained());
    return 0;
}

/* The harness case in miniature: results 16 ms late, a 16.7 ms frame, the
 * test pushed just before the flip as BLiNX 2 does. */
static int case_delay(void)
{
    int f;
    fresh();
    nv2a_occ_set_delay(&s_o, 16000);
    for (f = 0; f < 20; f++) {
        vtest(A, 0, 100 + (uint64_t)f);
        s_clock += 100;
        nv2a_occ_flip(&s_o);
        CHECK(status_at(A) == 0);
        if (f == 0)
            CHECK(count_at(A) == NV2A_OCC_VISIBLE);
        else
            CHECK(count_at(A) == 100 + (uint32_t)f - 1);
        s_clock += 16600;
    }
    CHECK(s_o.settled == 20 && s_o.first == 1 && s_o.stale == 19);
    CHECK(s_o.settled == s_o.reports);
    CHECK(drained());
    return 0;
}

static int case_bound(void)
{
    fresh();
    nv2a_occ_init(&s_o, &s_ops, (uint8_t *)s_mem);
    CHECK(s_o.settle_us == NV2A_OCC_SETTLE_US);     /* the default */
    nv2a_occ_set_scale(&s_o, 1);
    s_tick = 10;                        /* the clock runs while the flip spins */
    vtest(A, 1000, 11);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 11 && s_o.settled == 0);
    vtest(B, NV2A_OCC_SETTLE_US + 1000, 22);    /* later than the budget */
    nv2a_occ_flip(&s_o);
    CHECK(count_at(B) == 11 && s_o.settled == 1 && s_o.ordinal == 1);  /* A's, the same ordinal */
    CHECK(s_o.settle_wait_us >= NV2A_OCC_SETTLE_US);
    CHECK(drained());

    fresh();
    s_tick = 10;
    vtest(A, 1000, 11);
    nv2a_occ_flip(&s_o);
    vtest(B, 3000, 22);
    nv2a_occ_flip(&s_o);
    CHECK(s_o.settled == 2 && s_o.settle_wait_us == 0);
    CHECK(count_at(A) == NV2A_OCC_VISIBLE && count_at(B) == NV2A_OCC_VISIBLE);
    CHECK(drained());
    return 0;
}

/* The budget a backend starts from with occ_settle_us unset: none on
 * Android, where a result still on the GPU at the
 * flip is settled at once; the full 8 ms elsewhere, where it is waited for. */
static int case_host_default(void)
{
    fresh();
    nv2a_occ_init(&s_o, &s_ops, (uint8_t *)s_mem);
    nv2a_occ_set_scale(&s_o, 1);
    nv2a_occ_set_settle(&s_o, NV2A_OCC_SETTLE_US_HOST);
    s_tick = 10;
    vtest(A, 1000, 11);
    nv2a_occ_flip(&s_o);
#if defined(__ANDROID__)
    CHECK(NV2A_OCC_SETTLE_US_HOST == 0);
    CHECK(s_o.settled == 1 && s_o.settle_wait_us == 0);
    CHECK(count_at(A) == NV2A_OCC_VISIBLE);     /* no history: visible */
#else
    CHECK(NV2A_OCC_SETTLE_US_HOST == NV2A_OCC_SETTLE_US);
    CHECK(s_o.settled == 0 && count_at(A) == 11);
#endif
    CHECK(drained());
    return 0;
}

/* The wait is a budget a frame: once a walk has spent it, the frame's later
 * settles take what is in; the flip starts a new one. */
static int case_budget(void)
{
    uint64_t w, all;
    fresh();
    all = nv2a_occ_wait_us;
    s_tick = 10;
    nv2a_occ_set_settle(&s_o, 2000);
    vtest(A, 3000, 1);
    nv2a_occ_settle(&s_o);
    CHECK(count_at(A) == NV2A_OCC_VISIBLE && s_o.settled == 1);
    w = s_o.settle_wait_us;
    CHECK(w >= 2000 && w < 2100);
    vtest(B, 1000, 2);
    nv2a_occ_settle(&s_o);
    CHECK(count_at(B) == NV2A_OCC_VISIBLE && s_o.settled == 2);
    CHECK(s_o.settle_wait_us == w);
    nv2a_occ_flip(&s_o);
    CHECK(s_o.frame_wait_us == 0);
    vtest(C, 1000, 3);
    nv2a_occ_settle(&s_o);
    CHECK(count_at(C) == 3 && s_o.settled == 2);
    CHECK(s_o.settle_wait_us > w && s_o.settle_wait_us < w + 1100);
    /* The walker's [PB-PERF] settle reads the shared total: it moves by
     * exactly what this tracker waited. */
    CHECK(nv2a_occ_wait_us - all == s_o.settle_wait_us);
    CHECK(drained());
    return 0;
}

/* A settled report's late result never replaces the count of a newer report
 * at the same address that came in first (the t0 guard in occ_result_in). */
static int case_order(void)
{
    uint32_t c;
    fresh();
    vtest(A, 0, 100);
    nv2a_occ_flip(&s_o);
    vtest(A, 5000, 500);                /* r1: settled stale, then late */
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 100 && s_o.stale == 1 && s_o.nret == 1);
    s_clock += 10;
    vtest(A, 0, 700);                   /* r2: exact */
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 700 && last_of(A, &c) && c == 700);
    s_clock += 6000;
    nv2a_occ_poll(&s_o, 0);             /* r1's 500 arrives */
    CHECK(s_o.nret == 0);
    CHECK(last_of(A, &c) && c == 700 && count_at(A) == 700);
    CHECK(drained());
    return 0;
}

static int case_scale(void)
{
    uint32_t c;
    fresh();
    vtest(A, 0, 500);
    nv2a_occ_flip(&s_o);
    vtest(A, 5000, 900);
    nv2a_occ_flip(&s_o);
    CHECK(s_o.nret == 1);
    /* The scale-change path: a settle, then the new scale. */
    nv2a_occ_settle(&s_o);
    nv2a_occ_set_scale(&s_o, 2);
    CHECK(s_o.nret == 0 && s_o.ret_drop == 1);
    s_clock += 10000;
    nv2a_occ_poll(&s_o, 1);
    CHECK(last_of(A, &c) && c == 500);
    /* The armed report went with its queries: no amend over the settle. */
    CHECK(count_at(A) == 500 && s_o.amended == 0);
    CHECK(drained());
    return 0;
}

static int case_accounting(void)
{
    uint32_t i;
    fresh();
    /* A result that never comes, one new address a frame: retired[] fills,
     * then drops its oldest unread with a put each. */
    for (i = 0; i < NV2A_OCC_PENDING + 2; i++) {
        vtest(16 * (i + 1), 1000000000ull, 1);
        s_clock += 10;
        nv2a_occ_flip(&s_o);
    }
    CHECK(s_o.nret == NV2A_OCC_PENDING && s_o.ret_drop == 2);
    CHECK(s_puts == 2 && s_gets == NV2A_OCC_PENDING + 2);
    CHECK(s_o.first == NV2A_OCC_PENDING + 2);
    CHECK(drained());
    CHECK(s_o.ret_drop == NV2A_OCC_PENDING + 2);
    return 0;
}

/* The settle blocks on the backend's wait instead of polling in a
 * loop, and the title reads the same. One script, the default budget, a
 * clock that runs 10 us a poll: results in time (exact), one later than the
 * budget (settled stale, then amended by its late result), one never in
 * (settled by ordinal, retired, dropped), and walk-end settles beside flips. */
struct occ_run {
    uint32_t mem[16];
    uint64_t settled, stale, first, amended, vis, wait_us, polls, owaits;
    unsigned waits;
};

static void wait_script(const struct nv2a_occ_ops *ops, int spin, int can,
                        struct occ_run *r)
{
    int i;
    fresh();
    nv2a_occ_init(&s_o, ops, (uint8_t *)s_mem);
    nv2a_occ_set_scale(&s_o, 1);
    nv2a_occ_set_spin(&s_o, spin);
    s_wait_can = can;
    s_tick = 10;
    vtest(A, 1000, 11);                 /* exact */
    vtest(B, 3000, 22);                 /* exact, one poll after A's wake */
    nv2a_occ_settle(&s_o);              /* a walk end */
    nv2a_occ_flip(&s_o);
    s_clock += 16600;
    vtest(A, 20000, 33);                /* past the budget: stale 11 */
    vtest(C, 500, 0);                   /* hidden, in time */
    nv2a_occ_flip(&s_o);
    s_clock += 16600;
    vtest(D, 1000000000ull, 44);        /* never: the ordinal's count, A's 33 */
    nv2a_occ_flip(&s_o);
    s_clock += 16600;                   /* A's 33 is in */
    vtest(B, 100, 55);
    nv2a_occ_settle(&s_o);              /* polls retired[]: the amend */
    nv2a_occ_flip(&s_o);
    for (i = 0; i < 4; i++) {
        r->mem[i * 4 + 0] = count_at(A + (uint32_t)i * 0x100);
        r->mem[i * 4 + 1] = status_at(A + (uint32_t)i * 0x100);
        r->mem[i * 4 + 2] = s_mem[(A + (uint32_t)i * 0x100) / 4];
        r->mem[i * 4 + 3] = s_mem[(A + (uint32_t)i * 0x100) / 4 + 1];
    }
    r->settled = s_o.settled;
    r->stale = s_o.stale;
    r->first = s_o.first;
    r->amended = s_o.amended;
    r->vis = s_o.vis;
    r->wait_us = s_o.settle_wait_us;
    r->polls = s_o.settle_polls;
    r->waits = s_waits;
    r->owaits = s_o.waits;
}

static int case_wait(void)
{
    struct occ_run spin, wait, none, cant;
    wait_script(&s_ops_wait, 1, 1, &spin);  /* occ_settle_spin */
    CHECK(drained());
    wait_script(&s_ops_wait, 0, 1, &wait);
    CHECK(drained());
    wait_script(&s_ops, 0, 1, &none);       /* no wait op */
    CHECK(drained());
    wait_script(&s_ops_wait, 0, 0, &cant);  /* a wait op with no fence */
    CHECK(drained());
    /* What the title reads, and the settle's outcome, are the same. */
    CHECK(!memcmp(spin.mem, wait.mem, sizeof spin.mem));
    CHECK(!memcmp(spin.mem, none.mem, sizeof spin.mem));
    CHECK(!memcmp(spin.mem, cant.mem, sizeof spin.mem));
    CHECK(spin.mem[0] == 33 && spin.mem[1] == 0);           /* A amended */
    CHECK(spin.mem[4] == 55 && spin.mem[8] == 0);           /* B, C exact */
    CHECK(spin.mem[12] == 33);                              /* D by ordinal */
    CHECK(wait.settled == spin.settled && wait.stale == spin.stale
          && wait.first == spin.first && wait.amended == spin.amended
          && wait.vis == spin.vis);
    CHECK(spin.settled == 2 && spin.stale == 1 && spin.first == 0
          && spin.amended == 1);
    /* The spin polls every 10 us of the wait; the wait polls once a wake. */
    CHECK(spin.waits == 0 && none.waits == 0);
    CHECK(spin.polls > 500 && none.polls == spin.polls);
    CHECK(wait.waits > 0 && wait.polls == wait.waits && wait.polls < 10);
    CHECK(cant.polls == spin.polls);
    /* The totals line counts only waits a backend made: one with no fence
     * reads as the spin did. */
    CHECK(wait.owaits == wait.waits && cant.waits > 0 && cant.owaits == 0);
    /* The same budget is spent: the late frames wait it out either way. */
    CHECK(wait.wait_us >= 2 * NV2A_OCC_SETTLE_US
          && wait.wait_us <= spin.wait_us + 100);
    return 0;
}

/* occ_ckpt_defer: a run-ahead checkpoint asks with an
 * unflushed poll, which waits for nothing and leaves a report still on the
 * GPU pending (the checkpoint then defers). The walk decodes on while the
 * GPU counts, and the walk end's settle completes the report within its
 * budget, waiting only the latency the walk did not already cover. */
static int case_ckpt_defer(void)
{
    uint64_t t0;
    fresh();
    nv2a_occ_init(&s_o, &s_ops_wait, (uint8_t *)s_mem);
    nv2a_occ_set_scale(&s_o, 1);
    nv2a_occ_set_settle(&s_o, NV2A_OCC_SETTLE_US);
    s_tick = 10;
    vtest(A, 3000, 7);
    nv2a_occ_poll(&s_o, 0);             /* the checkpoint's ask */
    CHECK(s_o.npend == 1 && status_at(A) == 0xFFFFFFFFu);
    CHECK(s_o.settle_wait_us == 0 && s_waits == 0);
    s_clock += 2000;                    /* the rest of the walk */
    t0 = s_clock;
    nv2a_occ_settle(&s_o);              /* the walk end */
    CHECK(count_at(A) == 7 && s_o.settled == 0 && s_o.npend == 0);
    CHECK(s_clock - t0 <= 1100 && s_o.settle_wait_us <= 1100);
    CHECK(s_o.settle_wait_us < NV2A_OCC_SETTLE_US);
    CHECK(drained());
    return 0;
}

/* A host pass (D3D11 AO) between pause and resume, inside a
 * test, adds none of its samples; the test's own draws either side do.
 * With ZPASS off, resume begins nothing. */
static int case_pause(void)
{
    fresh();
    s_val = 0;
    s_mem[A / 4 + 3] = 0xFFFFFFFFu;
    nv2a_occ_zpass_clear(&s_o);
    nv2a_occ_zpass(&s_o, 1);
    draw(40);
    nv2a_occ_pause(&s_o);
    CHECK(!s_o.open && s_o.pauses == 1);
    draw(640 * 480);                    /* the fullscreen pass */
    nv2a_occ_resume(&s_o);
    CHECK(s_o.open);
    draw(10);
    nv2a_occ_zpass(&s_o, 0);
    nv2a_occ_report(&s_o, A, 0);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 50 && status_at(A) == 0);
    /* Off: pause closes nothing, resume opens nothing. */
    nv2a_occ_pause(&s_o);
    nv2a_occ_resume(&s_o);
    CHECK(!s_o.open && s_o.pauses == 1 && !s_open);
    CHECK(drained());
    return 0;
}

/* render.scale 2 with one target lowered to 1 (past the GPU's limit at 2):
 * each query is divided by its own target's N*N, and a target of the same
 * scale opens no new query. */
static int case_target_scale(void)
{
    fresh();
    nv2a_occ_set_scale(&s_o, 2);
    s_val = 0;
    s_mem[A / 4 + 3] = 0xFFFFFFFFu;
    nv2a_occ_zpass_clear(&s_o);
    nv2a_occ_zpass(&s_o, 1);
    nv2a_occ_target_scale(&s_o, 2);
    CHECK(s_o.nseg == 1);
    draw(400);                          /* 100 guest pixels at 2x */
    nv2a_occ_target_scale(&s_o, 1);
    CHECK(s_o.nseg == 2 && s_o.open);
    draw(30);                           /* 30 at 1x */
    nv2a_occ_target_scale(&s_o, 1);
    CHECK(s_o.nseg == 2);
    nv2a_occ_zpass(&s_o, 0);
    nv2a_occ_report(&s_o, A, 0);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 130 && status_at(A) == 0);
    /* One scale: summed then divided, as before. */
    nv2a_occ_target_scale(&s_o, 2);
    vtest(B, 0, 6);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(B) == 2);
    CHECK(drained());
    return 0;
}

/* Targets of two scales alternating past NV2A_OCC_SEG stretches: the
 * split stops at the last segment, which counts on, so the report keeps
 * its draws rather than ending in an overflow. */
static int case_target_scale_full(void)
{
    int i;
    fresh();
    nv2a_occ_set_scale(&s_o, 2);
    s_val = 0;
    s_mem[A / 4 + 3] = 0xFFFFFFFFu;
    nv2a_occ_zpass_clear(&s_o);
    nv2a_occ_zpass(&s_o, 1);
    for (i = 0; i < NV2A_OCC_SEG; i++) {
        nv2a_occ_target_scale(&s_o, i & 1 ? 1 : 2);
        draw(i & 1 ? 30 : 400);         /* 30 or 100 guest pixels */
    }
    CHECK(s_o.nseg == NV2A_OCC_SEG && s_o.open && !s_o.ovf);
    nv2a_occ_target_scale(&s_o, 2);     /* the last segment is at 1x */
    CHECK(s_o.nseg == NV2A_OCC_SEG && s_o.open && !s_o.ovf);
    draw(40);
    nv2a_occ_target_scale(&s_o, 1);
    draw(5);
    nv2a_occ_zpass(&s_o, 0);
    nv2a_occ_report(&s_o, A, 0);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == NV2A_OCC_SEG / 2 * 130 + 45 && status_at(A) == 0);
    CHECK(drained());
    return 0;
}

/* occ_grid's stencil writers: the grid's draw counts in guest
 * pixels, the stencil's own draw after it is paused out. can_pause says
 * whether a stretch is left for the resume: off with ZPASS off, and with
 * every stretch taken. */
static int case_grid_split(void)
{
    int i, n0;
    fresh();
    nv2a_occ_set_scale(&s_o, 2);
    s_val = 0;
    s_mem[A / 4 + 3] = 0xFFFFFFFFu;
    CHECK(!nv2a_occ_can_pause(&s_o));
    nv2a_occ_zpass_clear(&s_o);
    nv2a_occ_zpass(&s_o, 1);
    nv2a_occ_target_scale(&s_o, 1);     /* the grid's draw: guest pixels */
    CHECK(nv2a_occ_can_pause(&s_o));
    draw(25);
    n0 = s_o.nseg;
    nv2a_occ_pause(&s_o);
    draw(100);                          /* the stencil's draw, whole */
    nv2a_occ_resume(&s_o);
    CHECK(s_o.open && s_o.nseg == n0 + 1);
    draw(5);
    nv2a_occ_zpass(&s_o, 0);
    CHECK(!nv2a_occ_can_pause(&s_o));
    nv2a_occ_report(&s_o, A, 0);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 30 && status_at(A) == 0);
    nv2a_occ_zpass_clear(&s_o);
    nv2a_occ_zpass(&s_o, 1);
    for (i = 1; i < NV2A_OCC_SEG; i++) {
        nv2a_occ_pause(&s_o);
        nv2a_occ_resume(&s_o);
    }
    CHECK(s_o.nseg == NV2A_OCC_SEG && s_o.open && !nv2a_occ_can_pause(&s_o));
    nv2a_occ_zpass(&s_o, 0);
    nv2a_occ_report(&s_o, B, 0);
    nv2a_occ_flip(&s_o);
    CHECK(drained());
    return 0;
}

/* RECOMP_DEBUG=occ_bool, and a GLES backend's any-samples queries: a
 * visible result reads as NV2A_OCC_VISIBLE, a hidden one as 0, and the
 * settle's history holds the same boolean. */
static int case_boolean(void)
{
    uint32_t c;
    fresh();
    nv2a_occ_set_boolean(&s_o, 1);
    vtest(A, 0, 37);
    vtest(B, 0, 0);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == NV2A_OCC_VISIBLE && status_at(A) == 0);
    CHECK(count_at(B) == 0 && status_at(B) == 0);
    CHECK(last_of(A, &c) && c == NV2A_OCC_VISIBLE);
    vtest(A, 5000, 12);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == NV2A_OCC_VISIBLE && s_o.stale == 1);
    CHECK(drained());
    return 0;
}

/* The deterministic mode settles exactly. A result later than
 * the frame's budget, and later than NV2A_OCC_LATE_US, is waited for and
 * written as counted: no stale count, no guess, no amend afterwards, so
 * what the title reads does not depend on how far behind the GPU is. */
static int case_exact(void)
{
    fresh();
    nv2a_occ_init(&s_o, &s_ops_wait, (uint8_t *)s_mem);
    nv2a_occ_set_scale(&s_o, 1);
    nv2a_occ_set_settle(&s_o, NV2A_OCC_SETTLE_US);
    nv2a_occ_set_exact(&s_o, 1);
    vtest(A, 0, 500);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(A) == 500);
    vtest(A, 3 * NV2A_OCC_SETTLE_US, 700);      /* past the frame budget */
    nv2a_occ_settle(&s_o);
    CHECK(count_at(A) == 700 && status_at(A) == 0);
    vtest(B, NV2A_OCC_LATE_US + 1000, 9);       /* past "late" too */
    nv2a_occ_poll(&s_o, 0);
    s_clock += NV2A_OCC_LATE_US + 10;           /* a poll after LATE_US */
    nv2a_occ_poll(&s_o, 0);
    CHECK(s_o.npend == 1 && s_o.late == 0);
    nv2a_occ_flip(&s_o);
    CHECK(count_at(B) == 9 && status_at(B) == 0);
    CHECK(s_o.settled == 0 && s_o.stale == 0 && s_o.first == 0 && s_o.amended == 0);
    CHECK(drained());
    return 0;
}

/* With occ_settle_us unset the budget grows with render.scale
 * (base * n, at most NV2A_OCC_SETTLE_US_MAX) and follows a live scale
 * change; 1x and a zero base keep theirs, and an explicit budget stays put.
 * At 6x a result 20 ms late is waited for where 8 ms would guess. */
static int case_settle_scale(void)
{
    CHECK(nv2a_occ_settle_for_scale(8000, 0) == 8000);
    CHECK(nv2a_occ_settle_for_scale(8000, 1) == 8000);
    CHECK(nv2a_occ_settle_for_scale(8000, 2) == 16000);
    CHECK(nv2a_occ_settle_for_scale(8000, 3) == 24000);
    CHECK(nv2a_occ_settle_for_scale(8000, 6) == NV2A_OCC_SETTLE_US_MAX);
    CHECK(nv2a_occ_settle_for_scale(0, 6) == 0);                    /* Android */
    CHECK(nv2a_occ_settle_for_scale(50000, 2) == 50000);           /* never below base */

    fresh();
    s_wait_can = 1;
    nv2a_occ_init(&s_o, &s_ops_wait, (uint8_t *)s_mem);
    nv2a_occ_set_scale(&s_o, 1);
    nv2a_occ_set_settle_auto(&s_o, NV2A_OCC_SETTLE_US);
    CHECK(s_o.settle_us == NV2A_OCC_SETTLE_US);
    nv2a_occ_set_scale(&s_o, 6);
    CHECK(s_o.settle_us == NV2A_OCC_SETTLE_US_MAX);
    vtest(A, 20000, 11 * 36);           /* 11 guest samples at 6x, 20 ms late */
    nv2a_occ_flip(&s_o);
    CHECK(s_o.settled == 0 && count_at(A) == 11);
    nv2a_occ_set_scale(&s_o, 1);
    CHECK(s_o.settle_us == NV2A_OCC_SETTLE_US);
    vtest(B, 20000, 7);                 /* the same lag at 1x: guessed */
    nv2a_occ_flip(&s_o);
    CHECK(s_o.settled == 1);
    nv2a_occ_set_settle(&s_o, 5000);    /* named: no longer follows */
    nv2a_occ_set_scale(&s_o, 4);
    CHECK(s_o.settle_us == 5000);
    nv2a_occ_set_settle(&s_o, 0);       /* a named 0 (no wait) stays 0 */
    nv2a_occ_set_scale(&s_o, 6);
    CHECK(s_o.settle_us == 0);
    s_wait_can = 0;
    CHECK(drained());
    return 0;
}

/* occ_bool unset follows the deterministic mode; =0/off keeps
 * counts in the mode, any other value forces visible/hidden outside it. */
static int case_boolean_pick(void)
{
    CHECK(nv2a_occ_boolean_pick(NULL, 0) == 0);
    CHECK(nv2a_occ_boolean_pick(NULL, 1) == 1);
    CHECK(nv2a_occ_boolean_pick("0", 1) == 0);
    CHECK(nv2a_occ_boolean_pick("off", 1) == 0);
    CHECK(nv2a_occ_boolean_pick("1", 0) == 1);
    CHECK(nv2a_occ_boolean_pick("", 0) == 1);
    return 0;
}

int main(void)
{
    static const struct {
        const char *name;
        int (*fn)(void);
    } cases[] = {
        { "ready at the flip", case_ready },
        { "pending at the flip, with history", case_stale },
        { "pending, no history", case_first },
        { "the amend keeps a reset or reused slot", case_amend_guard },
        { "rotating slots read late", case_rotation },
        { "a count from the slot beside", case_near },
        { "a borrowed count of 0", case_near_zero },
        { "no borrow among tests beside each other", case_crowd },
        { "fresh slots every frame settle by ordinal", case_ordinal },
        { "the ordinal's history reaches two flips back", case_ordinal_bound },
        { "retired full drops an armed report", case_retired_full },
        { "settled after a walk", case_walk },
        { "superseded within a frame", case_supersede },
        { "overflow and late", case_overflow_late },
        { "injected delay", case_delay },
        { "the bound", case_bound },
        { "the host's default budget (Android: none)", case_host_default },
        { "a budget a frame", case_budget },
        { "a late result never replaces a newer count", case_order },
        { "scale change", case_scale },
        { "accounting", case_accounting },
        { "the settle waits, not spins", case_wait },
        { "a checkpoint's ask defers, the walk end settles", case_ckpt_defer },
        { "a host pass inside a test is not counted", case_pause },
        { "boolean results (occ_bool, gles any-samples)", case_boolean },
        { "each query divided by its target's scale", case_target_scale },
        { "alternating scales past the segments keep counting", case_target_scale_full },
        { "occ_grid's stencil writers: the second draw is not counted", case_grid_split },
        { "the deterministic mode settles exactly", case_exact },
        { "occ_bool follows the deterministic mode", case_boolean_pick },
        { "the default budget follows render.scale", case_settle_scale },
    };
    unsigned i, fail = 0;
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int r = cases[i].fn();
        printf("[occ_reports] %s: %s\n", cases[i].name, r ? "FAIL" : "PASS");
        fail += r != 0;
    }
    return fail ? 1 : 0;
}
