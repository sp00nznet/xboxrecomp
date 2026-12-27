/**
 * pb_idx_run: the ARRAY_ELEMENT16 index words as one run.
 *
 * nv2a_pb_scan hands the rest of a non-incrementing ARRAY_ELEMENT16 header
 * to nv2a_pb_exec_run, which stores its words' indices in one call instead
 * of one nv2a_pb_exec_method each. It must draw exactly what the
 * word-by-word path draws. Each case is a method stream fed twice, once word
 * by word and once as a pushbuffer through the walk, to a stub backend that
 * merges and records every draw (primitive, batches, indices); the two
 * records, the methods counted and the index overflow counters must match.
 * Cases: one long batch; chains of small batches that merge, with runs that
 * cross the merge cap, some after an ARRAY_ELEMENT32 (an odd count); two headers in one batch; PUT inside a run; index
 * words outside a batch; a batch past NV_MAX_INDICES. No GPU, so it runs on
 * every POSIX host.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_pb_state.h"
#include "xbox_memory_layout.h"

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
uint32_t nv2a_pb_exec_run(uint32_t subch, uint32_t method, int noninc,
                          const uint32_t *params, uint32_t n);
void nv2a_pb_scan(uint32_t start_va, uint32_t end_va);
void nv2a_pb_exec_prologue_state(uint32_t *methods, int *batch_pure,
                                 int *fence_ref_next, uint32_t *held);
void nv2a_pb_scan_set_checkpoint(void (*fn)(uint32_t va));

/* The kernel library expects these from the title's generated code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define M(method, param) nv2a_pb_exec_method(0, (method), (param))
#define BEGIN_END  0x17FCu    /* SET_BEGIN_END */
#define AE16       0x1800u    /* ARRAY_ELEMENT16: two indices a word */
#define AE32       0x1808u    /* ARRAY_ELEMENT32 */
#define BLEND_EN   0x0304u    /* SET_BLEND_ENABLE: ends a held chain */
#define PRIM_TRIS  5u
#define PRIM_STRIP 6u
/* 2 MB into the contiguous window (kernel.h XBOX_CONTIG_BASE 0x80000000). */
#define PB_VA      0x80200000u
#define PB_WORDS   (0x180000u / 4u)

static int s_fail;

static void expect(const char *what, int ok)
{
    fprintf(stderr, "[pb_idx_run] %-58s %s\n", what, ok ? "PASS" : "FAIL");
    s_fail += !ok;
}

static void build_xbe(uint8_t *xbe, size_t n)
{
    uint32_t v;
    memset(xbe, 0, n);
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);   /* base address */
    v = (uint32_t)n; memcpy(xbe + 0x108, &v, 4);    /* header size */
    v = 0;           memcpy(xbe + 0x11C, &v, 4);    /* no sections */
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);    /* section headers */
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4); /* empty thunks */
}

/* What the draws were: each one's primitive, batches, index count and an
 * FNV of its indices, folded into one running hash, and the count. */
static uint64_t s_hash;
static uint32_t s_draws, s_merged;   /* draws, and those standing for >1 batch */

static void mix(uint64_t v)
{
    s_hash = (s_hash ^ v) * 0x100000001B3ull;
}

static void stub_draw(const struct nv2a_pb_draw *d)
{
    uint32_t i;
    s_draws++;
    s_merged += d->batches > 1;
    mix(d->prim);
    mix(d->batches);
    mix(d->idx_count);
    for (i = 0; i < d->idx_count; i++)
        mix(d->idx[i]);
}

static const struct nv2a_pb_backend s_stub = {
    .on_draw = stub_draw,
    .merge_draws = 1,
};

/* A method stream: (method, param) pairs, with a mark where an
 * ARRAY_ELEMENT16 header starts and how many words it has. */
#define OPS_MAX 300000u
static struct { uint32_t method, param, run; } s_ops[OPS_MAX];
static uint32_t s_nops;

static void op(uint32_t method, uint32_t param)
{
    s_ops[s_nops].method = method;
    s_ops[s_nops].param = param;
    s_ops[s_nops].run = 0;
    s_nops++;
}

/* One ARRAY_ELEMENT16 header of n words, indices from `first` up. */
static void idx_run(uint32_t first, uint32_t n)
{
    uint32_t i, at = s_nops;
    for (i = 0; i < n; i++) {
        uint32_t a = (first + 2 * i) & 0xFFFFu, b = (first + 2 * i + 1) & 0xFFFFu;
        op(AE16, a | b << 16);
    }
    if (n)
        s_ops[at].run = n;
}

/* head32: one ARRAY_ELEMENT32 index before the run, so the run starts at an
 * odd index count (and, in a held chain, takes the floor of the room left
 * for two-index words); tail32: one after it. */
static void batch(uint32_t prim, uint32_t first, uint32_t words, int head32, int tail32)
{
    op(BEGIN_END, prim);
    if (head32)
        op(AE32, (first + 0x7FFFu) & 0xFFFFu);
    idx_run(first, words);
    if (tail32)
        op(AE32, first + 2 * words);
    op(BEGIN_END, 0);
}

struct result {
    uint64_t hash;
    uint32_t draws, merged, methods, overflowed;
};

/* The stream as a pushbuffer at PB_VA: one header per method or index run
 * (the run's words non-incrementing). Returns its words; wpos[i] is op i's
 * word. */
static uint32_t s_wpos[OPS_MAX];

static uint32_t build_pb(void)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t *pb = (uint32_t *)(mem + PB_VA);
    uint32_t i, w = 0, k;

    for (i = 0; i < s_nops; ) {
        uint32_t n = s_ops[i].run;
        if (n) {
            while (n) {
                uint32_t h = n > 2047u ? 2047u : n;
                pb[w++] = 0x40000000u | (h << 18) | AE16;
                for (k = 0; k < h; k++) {
                    s_wpos[i + k] = w;
                    pb[w++] = s_ops[i + k].param;
                }
                i += h;
                n -= h;
            }
        } else {
            pb[w++] = (1u << 18) | s_ops[i].method;
            s_wpos[i] = w;
            pb[w++] = s_ops[i].param;
            i++;
        }
        if (w + 4100u > PB_WORDS) {
            fprintf(stderr, "[pb_idx_run] FAIL: stream too long\n");
            exit(1);
        }
    }
    return w;
}

void nv2a_pb_exec_walk_begin(void);
void nv2a_pb_exec_walk_end(void);

/* The stream, ended by a method that flushes a held chain. Word by word:
 * one nv2a_pb_exec_method each. Walk: the pushbuffer, walked in one go, or
 * as two walks with PUT before op `cut` (inside a run), whose first end
 * draws a held chain: the word-by-word reference ends a walk there too. */
static void play(int walk, uint32_t cut, struct result *r)
{
    uint32_t i, w, m0, over0, held;
    int pure, fence;

    w = build_pb();
    nv2a_pb_exec_prologue_state(&m0, &pure, &fence, &held);
    nv2a_pb_exec_idx_stats(NULL, &over0, NULL);
    s_hash = 0xCBF29CE484222325ull;
    s_draws = 0;
    s_merged = 0;
    if (!walk) {
        for (i = 0; i < s_nops; i++) {
            if (cut && i == cut) {
                nv2a_pb_exec_walk_end();
                nv2a_pb_exec_walk_begin();
            }
            M(s_ops[i].method, s_ops[i].param);
        }
    } else if (cut) {
        nv2a_pb_scan(PB_VA, PB_VA + 4 * s_wpos[cut]);
        nv2a_pb_scan(PB_VA + 4 * s_wpos[cut], PB_VA + 4 * w);
    } else {
        nv2a_pb_scan(PB_VA, PB_VA + 4 * w);
    }
    M(BLEND_EN, 1);
    M(BLEND_EN, 0);
    r->hash = s_hash;
    r->draws = s_draws;
    r->merged = s_merged;
    nv2a_pb_exec_prologue_state(&r->methods, &pure, &fence, &held);
    r->methods -= m0;
    nv2a_pb_exec_idx_stats(NULL, &r->overflowed, NULL);
    r->overflowed -= over0;
}

static void check(const char *name, uint32_t cut, uint32_t min_draws, uint32_t min_merged)
{
    struct result ref, run;
    char what[96];

    play(0, cut, &ref);
    play(1, cut, &run);
    snprintf(what, sizeof what, "%s: %u draws, same draws", name, ref.draws);
    expect(what, ref.draws == run.draws && ref.hash == run.hash && ref.draws >= min_draws);
    snprintf(what, sizeof what, "%s: %u merged draws alike", name, ref.merged);
    expect(what, ref.merged == run.merged && ref.merged >= min_merged);
    snprintf(what, sizeof what, "%s: methods counted alike", name);
    /* The walk's own two flush methods are word by word in both. */
    expect(what, ref.methods == run.methods);
    snprintf(what, sizeof what, "%s: index overflow alike", name);
    expect(what, ref.overflowed == run.overflowed);
}

static uint32_t s_rng = 0x2468ACEu;
static uint32_t rnd(uint32_t n)
{
    s_rng = s_rng * 1103515245u + 12345u;
    return (s_rng >> 8) % n;
}

int main(void)
{
    static uint8_t xbe[0x1000];
    uint32_t p[4] = { 0x00010000u, 0x00030002u, 0, 0 }, i;

    setvbuf(stderr, NULL, _IONBF, 0);
    setenv("RECOMP_PB_EXEC", "1", 1);
    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe)) {
        fprintf(stderr, "[pb_idx_run] FAIL: guest memory init\n");
        return 1;
    }
    nv2a_pb_set_backend(&s_stub);
    /* The run-ahead checkpoint (every ~4 KB of a walk) ends a held chain
     * where the word-by-word reference has none: off, so the two compare
     * the index path alone. */
    nv2a_pb_scan_set_checkpoint(NULL);

    expect("before the first method: left to exec_method",
           nv2a_pb_exec_run(0, AE16, 1, p, 2) == 0);
    M(BLEND_EN, 0);                        /* first call */
    expect("outside a batch: left to exec_method",
           nv2a_pb_exec_run(0, AE16, 1, p, 2) == 0);
    M(BEGIN_END, PRIM_TRIS);
    expect("incrementing header: left to exec_method",
           nv2a_pb_exec_run(0, AE16, 0, p, 2) == 0);
    expect("one word: left to exec_method", nv2a_pb_exec_run(0, AE16, 1, p, 1) == 0);
    expect("another subchannel: left to exec_method",
           nv2a_pb_exec_run(1, AE16, 1, p, 2) == 0);
    expect("in a batch: taken", nv2a_pb_exec_run(0, AE16, 1, p, 2) == 2);
    M(BEGIN_END, 0);
    M(BLEND_EN, 1);

    s_nops = 0;
    batch(PRIM_TRIS, 0, 600, 0, 0);
    check("one long batch", 0, 1, 0);

    /* Small triangle batches back to back merge; a strip in between and
     * the odd ARRAY_ELEMENT32 tail end chains, and runs of up to 90 words
     * cross the 256-index merge cap inside a run. Some batches open with
     * an ARRAY_ELEMENT32, so a run meets the cap at an odd count. */
    s_nops = 0;
    for (i = 0; i < 400; i++) {
        uint32_t words = 3u * (1 + rnd(30));
        if (rnd(9) == 0)
            batch(PRIM_STRIP, rnd(1000), 2 + rnd(40), 0, 0);
        else
            batch(PRIM_TRIS, rnd(1000), words, rnd(4) == 0, rnd(7) == 0);
    }
    check("merging chains", 0, 50, 20);
    for (i = s_nops / 2; i < s_nops && !(s_ops[i].method == AE16 && !s_ops[i].run
                                         && s_ops[i - 1].method == AE16); i++)
        ;
    check("merging chains, PUT inside a run", i, 50, 20);

    /* A held chain, then a batch that opens with one ARRAY_ELEMENT32 (an
     * odd count, 1) and a 140-word run: the run takes the floor of the 255
     * indices left under the cap, 127 words, and the 128th goes word by
     * word, ending the chain there. */
    s_nops = 0;
    batch(PRIM_TRIS, 0, 3, 0, 0);
    batch(PRIM_TRIS, 300, 140, 1, 0);
    check("odd count at the merge cap", 0, 1, 0);

    /* Two headers in one batch, the second after a held chain's batch. */
    s_nops = 0;
    batch(PRIM_TRIS, 0, 3, 0, 0);
    op(BEGIN_END, PRIM_TRIS);
    idx_run(10, 6);
    idx_run(30, 9);
    op(BEGIN_END, 0);
    batch(PRIM_TRIS, 40, 120, 0, 0);
    check("two headers in one batch", 0, 1, 0);

    /* Index words outside a batch store nothing. */
    s_nops = 0;
    idx_run(0, 12);
    batch(PRIM_TRIS, 0, 3, 0, 0);
    check("index words outside a batch", 0, 1, 0);

    /* Past NV_MAX_INDICES the rest is dropped, counted at END. */
    s_nops = 0;
    batch(PRIM_TRIS, 0, NV_MAX_INDICES / 2u + 300u, 0, 0);
    check("past NV_MAX_INDICES", 0, 1, 0);

    nv2a_pb_set_backend(NULL);
    if (s_fail) {
        fprintf(stderr, "[pb_idx_run] FAIL: %d check(s)\n", s_fail);
        return 1;
    }
    fprintf(stderr, "[pb_idx_run] done: all checks pass\n");
    return 0;
}
