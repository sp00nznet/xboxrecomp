/*
 * Read-only survey of the pushbuffer a title submits.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; nothing
 * here executes them, so the framebuffer stays black however far the game
 * gets. Before any of that can be made to draw, the question is what it
 * actually asks for -- which methods, on which object classes, how many of
 * them -- because that is the difference between "the existing PGRAPH
 * translator nearly covers this" and "this needs a real one".
 *
 * Purely a reader: it walks the buffer and counts, and never writes to guest
 * memory or to the GPU state. Enabled with RECOMP_PB_SCAN.
 *
 * Pushbuffer encoding (NV20/NV2A), one dword per command header:
 *   (w & 0xE0030003) == 0x00000000  increasing methods
 *   (w & 0xE0030003) == 0x40000000  non-increasing (same method, count params)
 *   (w & 0x00000003) == 0x00000001  jump
 *   (w & 0x00000003) == 0x00000002  call
 *   (w & 0xFFFF0003) == 0x00020000  return
 * For a method header: count = (w >> 18) & 0x7FF, subchannel = (w >> 13) & 7,
 * method = w & 0x1FFC.
 *
 * The walk goes from GET to PUT the way the DMA engine does: a jump moves
 * GET to its target (new style w & ~3, old style w & 0x1FFFFFFC), a call
 * does the same and keeps one return address, and a return goes back to it.
 * So a ring wrap is the title's own jump back to the start, and a segment
 * with a jump in it goes on after it to PUT.
 *
 * Anything else is a word the walk is out of step on, and it stops there
 * rather than guess: an unknown word, a call inside a call, or a word or
 * target outside the contiguous window (a parameter misread as a jump can
 * point anywhere in 256 MB, and only 64 MB is mapped).
 */
#include <stdio.h>
#include "recomp_env.h"
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include <stdlib.h>
#include <string.h>

#include "kernel.h"   /* XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE */
#include "xbox_memory_layout.h"   /* g_xbox_total_ram */
#include "nv2a_pb_state.h"
#include "nv2a_pb_cost.h"
#include "nv2a_pipe_sync.h"
#include "nv2a_pipe_track.h"
#include "platform/host_time.h"   /* xbox_HostNowNs: det_pipe's trace */

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define PB_MAX_METHODS 4096

static struct { uint32_t method, subch, count; } s_seen[PB_MAX_METHODS];
static int s_seen_count;

/* Parse health. An inventory is only worth reading if the walk stayed in step
 * with the command stream: a decoder that desynchronises produces plausible
 * looking method numbers out of parameter data, and the counts then describe
 * nothing. Unrecognised words are the tell. */
static uint32_t s_tot_words, s_tot_unknown, s_tot_jumps, s_tot_segments;

/* Walks that stopped short of PUT. Counted because after eight warning lines
 * a stop is otherwise silent. */
static uint32_t s_tot_stops, s_tot_salvaged, s_catchups;
uint32_t nv2a_pb_scan_stops(void) { return s_tot_stops; }

/* Executing is opt-in separately from surveying: a survey is read-only, while
 * the executor writes to guest memory. */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern uint32_t nv2a_pb_exec_run(uint32_t subch, uint32_t method, int noninc,
                                 const uint32_t *params, uint32_t n);
extern void nv2a_pb_exec_report(void);
extern uint32_t nv2a_pb_exec_semaphore_last_value(void);
extern uint32_t nv2a_pb_exec_semaphore_releases(void);
extern void nv2a_pb_perf_scan_begin(void);
extern void nv2a_pb_perf_scan_end(void);
static int s_exec_enabled = -1;
static int s_scan_enabled = -1;   /* RECOMP_PB_SCAN, read once */

/* s_seen's slot for each (subchannel, method), plus one (0: not seen yet).
 * The walker calls note() for every method in the stream, ~100,000 a frame in
 * a busy scene, and a linear search of a few hundred pairs there was
 * half the walker's time. s_seen keeps first-seen order for the report. */
static uint16_t s_seen_slot[8][0x2000 / 4];

static void note(uint32_t subch, uint32_t method)
{
    static uint16_t none;
    uint16_t *slot = &none;

    /* An incrementing run can carry the method past 0x1FFC; those (rare)
     * keep the linear search. */
    if (method < 0x2000 && !(method & 3)) {
        slot = &s_seen_slot[subch & 7][method >> 2];
        if (*slot) {
            s_seen[*slot - 1].count++;
            return;
        }
    } else {
        for (int i = 0; i < s_seen_count; i++) {
            if (s_seen[i].method == method && s_seen[i].subch == subch) {
                s_seen[i].count++;
                return;
            }
        }
    }
    if (s_seen_count >= PB_MAX_METHODS) {
        /* Silently dropping past the cap is how a truncated inventory reads as
         * "the title never does that" -- exactly the wrong conclusion when the
         * inventory is being used to decide what to implement. */
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "[PB] method table full at %d -- inventory is"
                            " truncated\n", PB_MAX_METHODS);
        }
    }
    if (s_seen_count < PB_MAX_METHODS) {
        s_seen[s_seen_count].method = method;
        s_seen[s_seen_count].subch  = subch;
        s_seen[s_seen_count].count  = 1;
        s_seen_count++;
        if (slot != &none)
            *slot = (uint16_t)s_seen_count;
    }
}

/* NV097 (Kelvin 3D class) methods worth naming. The point of the survey is to
 * decide what a translator has to implement, and a bare method number does not
 * answer that -- "0x1818 x412" only means something once it reads
 * INLINE_ARRAY. Unnamed ones still get counted. */
static const struct { uint32_t m; const char *name; } NV097_NAMES[] = {
    { 0x0000, "SET_OBJECT" },
    { 0x0100, "NO_OPERATION" },
    { 0x0104, "SET_WARNING_ENABLE" },
    { 0x0110, "WAIT_FOR_IDLE" },
    { 0x0120, "SET_FLIP_READ" },
    { 0x0124, "SET_FLIP_WRITE" },
    { 0x0128, "SET_FLIP_MODULO" },
    { 0x012C, "FLIP_INCREMENT_WRITE" },
    { 0x0130, "FLIP_STALL" },
    { 0x01A4, "SET_CONTEXT_DMA_SEMAPHORE" },
    { 0x0200, "SET_SURFACE_CLIP_HORIZONTAL" },
    { 0x0204, "SET_SURFACE_CLIP_VERTICAL" },
    { 0x0208, "SET_SURFACE_FORMAT" },
    { 0x020C, "SET_SURFACE_PITCH" },
    { 0x0210, "SET_SURFACE_COLOR_OFFSET" },
    { 0x0214, "SET_SURFACE_ZETA_OFFSET" },
    { 0x0300, "SET_ALPHA_TEST_ENABLE" },
    { 0x0304, "SET_BLEND_ENABLE" },
    { 0x030C, "SET_DEPTH_TEST_ENABLE" },
    { 0x0310, "SET_DITHER_ENABLE" },
    { 0x0314, "SET_LIGHTING_ENABLE" },
    { 0x033C, "SET_CULL_FACE_ENABLE" },
    { 0x0340, "SET_DEPTH_MASK" },
    { 0x0350, "SET_CLEAR_DEPTH_VALUE" },
    { 0x1D8C, "SET_ZSTENCIL_CLEAR_VALUE" },
    { 0x1D90, "SET_COLOR_CLEAR_VALUE" },
    { 0x1D94, "CLEAR_SURFACE" },
    { 0x1D6C, "SET_SEMAPHORE_OFFSET" },
    { 0x1D70, "BACK_END_WRITE_SEMAPHORE_RELEASE" },
    { 0x1D98, "SET_CLEAR_RECT_HORIZONTAL" },
    { 0x1D9C, "SET_CLEAR_RECT_VERTICAL" },
    { 0x0B00, "SET_TRANSFORM_PROGRAM" },
    { 0x0B80, "SET_TRANSFORM_CONSTANT" },
    { 0x1EA4, "SET_TRANSFORM_CONSTANT_LOAD" },
    { 0x1720, "SET_VERTEX_DATA_ARRAY_OFFSET" },
    { 0x1760, "SET_VERTEX_DATA_ARRAY_FORMAT" },
    { 0x17FC, "SET_BEGIN_END" },
    { 0x1800, "ARRAY_ELEMENT16" },
    { 0x1808, "ARRAY_ELEMENT32" },
    { 0x1810, "DRAW_ARRAYS" },
    { 0x1818, "INLINE_ARRAY" },
    { 0x1B00, "SET_TEXTURE_OFFSET" },
    { 0x1B04, "SET_TEXTURE_FORMAT" },
    { 0x1B08, "SET_TEXTURE_ADDRESS" },
    { 0x1B0C, "SET_TEXTURE_CONTROL0" },
    { 0x1B10, "SET_TEXTURE_CONTROL1" },
    { 0x1B14, "SET_TEXTURE_FILTER" },
    { 0x1B1C, "SET_TEXTURE_IMAGE_RECT" },
    { 0x0FD8, "SET_COMBINER_*" },
    { 0x0000, NULL },
};

static const char *nv097_name(uint32_t m)
{
    int i;
    for (i = 0; NV097_NAMES[i].name; i++)
        if (NV097_NAMES[i].m == m)
            return NV097_NAMES[i].name;
    return "";
}

void nv2a_pb_scan_report(void)
{
    int i;

    if (s_exec_enabled > 0)
        nv2a_pb_exec_report();
    if (!s_seen_count || !recomp_env(RENV_PB_SCAN))
        return;
    fprintf(stderr, "[PB] %u segments, %u words, %u jumps, %u unrecognised,"
                    " %u stopped (%u with a fence release salvaged, %u catch-ups)"
                    " -- %d distinct (subchannel, method) pairs\n",
            s_tot_segments, s_tot_words, s_tot_jumps, s_tot_unknown,
            s_tot_stops, s_tot_salvaged, s_catchups, s_seen_count);
    for (i = 0; i < s_seen_count; i++)
        fprintf(stderr, "  [PB]   subch %u  method 0x%04X  x%-6u %s\n",
                s_seen[i].subch, s_seen[i].method, s_seen[i].count,
                nv097_name(s_seen[i].method));
    fflush(stderr);
}

/* Once per pass of the ack thread's loop: the backend's on_poll, so the
 * queries of reports already settled can come back to the pool while no
 * pushbuffer comes. The walk itself settles its reports
 * (nv2a_pb_exec_walk_end). */
void nv2a_pb_poll(void)
{
    const struct nv2a_pb_backend *b;
    if (s_exec_enabled <= 0)
        return;
    b = nv2a_pb_get_backend();
    if (b && b->on_poll)
        b->on_poll();
}

static int pb_in_window(uint32_t va)
{
    return (va & 3u) == 0 && va - XBOX_CONTIG_BASE <= XBOX_CONTIG_SIZE - 4u;
}

/* The words from a stop to PUT are never executed, and they may hold the
 * semaphore release the title's next fence wait spins on. stop_salvage
 * runs that release itself. When it cannot search the span, or finds
 * releases there but none it trusts, it asks for a catch-up instead: the
 * fence mirror then writes the title's submitted count once
 * (fence_mirrors_tick). */
uint32_t nv2a_pb_scan_catchups(void) { return s_catchups; }

/* The XDK writes a fence as the pair (BACK_END_WRITE_SEMAPHORE_RELEASE,
 * count 1, subchannel 0) and its value. Run the last such release found in
 * [from, to): releasing that one marks all the earlier ones done too, and
 * none beyond PUT. Mirroring the submitted count would also pass fences
 * the title has not yet handed over, and a resource it is still using
 * could then be freed.
 *
 * The pair can also be data: ARRAY_ELEMENT16 indices 7536, 4 read as
 * 0x00041D70. A value taken from data could jump the fence far ahead,
 * which would turn fences off for the rest of the run. So a candidate
 * counts only if it looks like the next fence: odd (the XDK's fence values
 * are), after the last release, and at most 128 past it. Returns how the
 * fence was handled, for the log. */
static const char *stop_salvage(const uint8_t *mem, uint32_t from, uint32_t to,
                                uint32_t *value)
{
    uint32_t va, last, rel;
    int found = 0, seen = 0;

    if (!s_exec_enabled)
        return "not executing";
    if (from >= to || !pb_in_window(from) || !pb_in_window(to - 4)) {
        s_catchups++;
        return "span wraps or is unreadable; fence catch-up requested";
    }
    last = nv2a_pb_exec_semaphore_last_value();
    for (va = from; va + 4 < to; va += 4) {
        if (*(const uint32_t *)(mem + va) == 0x00041D70u) {
            uint32_t v = *(const uint32_t *)(mem + va + 4);
            seen++;
            if ((v & 1u) && (int32_t)(v - last) > 0 && v - last <= 128u) {
                last = v;
                found = 1;
            }
        }
    }
    if (!found && seen) {
        /* Data, or a real release the check turned down (an even value,
         * or one far past a stale last value): not running it could leave
         * the title waiting for ever, so fall back to the mirror. */
        s_catchups++;
        return "release(s) in the rest but none plausible; catch-up requested";
    }
    if (!found)
        return "no fence release in the rest";
    rel = nv2a_pb_exec_semaphore_releases();
    nv2a_pb_exec_method(0, 0x1D70u, last);
    *value = last;
    if (nv2a_pb_exec_semaphore_releases() == rel)
        return "fence release found but refused by the executor";
    s_tot_salvaged++;
    return "fence release salvaged";
}

/* A method header's parameters can go past PUT: the title may submit
 * the header and some of its data now and the rest with the next PUT. So
 * the method in progress outlives one walk. */
static uint32_t s_left, s_subch, s_method;
static int s_noninc;

/* Whether the walk is inside a pushbuffer CALL, for the executor: a flip
 * hold can only resume a walk at the top level, since the return address
 * lives in this walk alone. */
static int s_in_call;
int nv2a_pb_scan_in_call(void) { return s_in_call; }
/* The top-level word the walk last started on, a method header or a call:
 * all before it has been executed, so GET may stand there. The executor
 * keeps the one of its oldest owed report, where a checkpoint that defers
 * on it stops GET. */
static uint32_t s_top_va;
uint32_t nv2a_pb_scan_top_va(void) { return s_top_va; }

/* RECOMP_DEBUG=run_ahead (xbox_memory_layout.c): called at a method header
 * of the top level every NV2A_PB_CHECKPOINT_WORDS words or more, with the
 * header's address. Everything before it has been executed, so GET may say
 * so and the title may reuse that part of the ring. 4 KB, under the 8 KB
 * at which BlockOnTime stops spinning and sleeps on the notify (1 KB cost
 * one host's walk ~0.5 ms more a heavy frame for no fewer notifies). */
#define NV2A_PB_CHECKPOINT_WORDS 1024u
static void (*s_checkpoint)(uint32_t va);
void nv2a_pb_scan_set_checkpoint(void (*fn)(uint32_t va)) { s_checkpoint = fn; }

/* det.pipe (openspec det-pipe; nv2a_pb_scan_det below): while set, the walk is the
 * visible half. The executor runs only what the title can see (PIPE_LIGHT)
 * and every header and parameter word goes into s_pipe_buf, jumps, calls
 * and returns left out, for the render half to run in order. */
static int s_light;
extern void nv2a_pb_exec_pipe_role(int role);
extern int nv2a_pb_exec_pipe_ok(void);
extern void nv2a_pb_exec_light(uint32_t subch, uint32_t method, uint32_t param);
static uint32_t *s_pipe_buf;
static uint32_t s_pipe_n, s_pipe_cap;
static void pipe_push(uint32_t w);
static void pipe_push_n(const uint32_t *w, uint32_t n);
/* det_pipe_guard=copy (the default) or verify: the visible half lists the
 * bytes the segment's draws read (nv2a_pipe_track.h) and the hand-off
 * copies them into s_shadow. */
static int s_pipe_copy, s_pipe_verify;
static Nv2aPipeTrack s_track;
/* The segment's vertex-array ranges, copied at every hand-off. */
static Nv2aPipeRanges s_ranges;
/* Texture and palette ranges: the segment's (s_tex_seg), and those already
 * in the shadow since the walk's last flip (s_tex_flip). A backend reads a
 * texture's bytes at its first bind in a flip and serves the rest of the
 * flip from its cache, so one copy a flip is what it reads; a later read in
 * the flip still gets bytes the guest held at a hand-off. */
static Nv2aPipeRanges s_tex_seg, s_tex_flip;
/* The segment's texture ranges listed before its flip: copied, but not
 * kept for the new flip, whose first binds read their own hand-off's
 * bytes as a stock walk's would. */
static Nv2aPipeRanges s_tex_pre;
/* The contiguous arena's high-water mark at the hand-off: the render half
 * resolves offsets (dma_resolve) with it, as a stock walk would in the
 * grant, never with what the running guest has allocated since. */
static uint32_t s_pipe_contig;
static HANDLE s_pipe_thread_h;

void nv2a_pb_scan(uint32_t start_va, uint32_t end_va)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t va = start_va, ret_va = 0, at = start_va, w = 0;
    uint32_t words = 0, jumps = 0, unknown = 0, ckpt_words = 0;
    static int inject = -1;
    const char *why = NULL;
    int in_call = 0;

    if (s_exec_enabled < 0)
        s_exec_enabled = recomp_env(RENV_PB_EXEC) != NULL;
    if (s_scan_enabled < 0)
        s_scan_enabled = recomp_env(RENV_PB_SCAN) != NULL;
    if (!(s_scan_enabled || s_exec_enabled) || end_va == start_va)
        return;
    /* GET as the title holds it: a GET_REPORT that a method carried over
     * from the last walk runs first must not latch that walk's header,
     * behind the GET its end stored. */
    s_top_va = start_va;
    if (s_exec_enabled) {
        extern void nv2a_pb_exec_walk_begin(void);
        uint64_t t;
        if (!s_light)
            nv2a_pb_perf_scan_begin();
        t = nv2a_pb_cost_start();
        nv2a_pb_exec_walk_begin();      /* the flip hold's vblank */
        nv2a_pb_cost_add(t, NV2A_COST_D_WALK);
    }
    /* Test hook: RECOMP_PB_INJECT_STOP=N stops every Nth walk at its first
     * word, so the recovery from a stop can be seen without a real desync.
     * Never the first walk: it sets up the semaphore, and without that the
     * executor never takes the fence over and there is nothing to recover. */
    if (inject < 0)
        inject = recomp_env(RENV_PB_INJECT_STOP)
               ? atoi(recomp_env(RENV_PB_INJECT_STOP)) : 0;
    if (inject > 0 && s_tot_segments && s_tot_segments % (uint32_t)inject == 0)
        why = "injected (RECOMP_DEBUG=pb_inject_stop)";

    /* The header in progress and the two switches in locals for the walk:
     * as statics, every word reloads them after the executor's call, which
     * the compiler must assume can change them. The header
     * carries over to the next walk through the statics. */
    uint32_t left = s_left, subch = s_subch, method = s_method;
    int noninc = s_noninc, exec_on = s_exec_enabled, scan_on = s_scan_enabled;
    /* Bounded at 4 MB of words, a sane single-frame amount: GET that never
     * reaches PUT is a stream this walk is out of step with. */
    while (!why && va != end_va) {
        uint32_t tgt;

        at = va;
        w = 0;
        if (words >= 0x100000u) { why = "word limit"; break; }
        if (!pb_in_window(va)) { why = "outside the contiguous window"; break; }
        w = *(const uint32_t *)(mem + va);
        va += 4;
        words++;

        if (left) {                           /* a parameter */
            /* The visible half takes a run of words it has nothing to do
             * with whole (det-pipe-speed D2): the transform program and
             * constant windows, and the index, draw-arrays and inline
             * vertex words. One executor call stands for the run (it only
             * ends a fence pairing), the words go into the copy in one
             * move and the tracker reads them in one pass. Bounded as the
             * stock run below. */
            if (s_light && left > 1 && subch == 0
                && ((method >= 0x0B00 && method < 0x0C00)
                    || (noninc && (method == 0x1800 || method == 0x1808
                                   || method == 0x1810 || method == 0x1818)))) {
                uint32_t n = left, room;
                if (end_va > at && n > (end_va - at) / 4)
                    n = (end_va - at) / 4;
                room = (XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE - at) / 4;
                if (n > room)
                    n = room;
                if (n > 0x100000u - words + 1u)
                    n = 0x100000u - words + 1u;
                if (!noninc && n > (0x0C00u - method) / 4u)
                    n = (0x0C00u - method) / 4u;
                if (n > 1) {
                    const uint32_t *run = (const uint32_t *)(mem + at);
                    nv2a_pb_exec_light(subch, method, w);
                    pipe_push_n(run, n);
                    if (s_pipe_copy)
                        nv2a_pipe_track_run(&s_track, &s_ranges, method, noninc, run, n);
                    va = at + 4 * n;
                    words += n - 1;
                    if (!noninc)
                        method += 4 * n;
                    left -= n;
                    continue;
                }
            }
            if (s_light) {
                pipe_push(w);
                if (s_pipe_copy && subch == 0 && nv2a_pipe_track_wants(method))
                    nv2a_pipe_track_method(&s_track, &s_ranges, method, w);
            }
            /* Same walk, two consumers: the survey counts, the executor
             * acts. Keeping them on one decode means they can never
             * disagree about what the stream said. Only the survey reads
             * the counts (nv2a_pb_scan_report), and under Wine the count
             * costs ~1 ms of a 10k-batch frame, so it runs only then. */
            if (scan_on)
                note(subch, method);
            /* The rest of the header's words in one call where the
             * executor can take them as a run (nv2a_pb_exec_run), bounded
             * as the word-by-word walk would stop: at PUT when it lies
             * ahead, at the window's end and at the word limit. Not for a
             * survey, which counts every word. Only Kelvin's transform
             * program and constant windows (0x0B00-0x0BFF) and the
             * non-incrementing ARRAY_ELEMENT16 index words (0x1800) run,
             * so the inline arrays and vertex data skip the call per word. */
            else if (exec_on && !s_light && left > 1 && subch == 0
                     && ((method >= 0x0B00 && method < 0x0C00)
                         || (method == 0x1800 && noninc))) {
                uint32_t n = left, room, done;
                uint64_t t;
                if (end_va > at && n > (end_va - at) / 4)
                    n = (end_va - at) / 4;
                room = (XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE - at) / 4;
                if (n > room)
                    n = room;
                if (n > 0x100000u - words + 1u)
                    n = 0x100000u - words + 1u;
                t = nv2a_pb_cost_start();
                done = nv2a_pb_exec_run(subch, method, noninc,
                                        (const uint32_t *)(mem + at), n);
                if (done) {
                    if (t) {
                        nv2a_pb_cost_add(t, NV2A_COST_D_EXEC);
                        nv2a_pb_cost_method(subch, method, t);
                    }
                    va = at + 4 * done;
                    words += done - 1;
                    if (!noninc)
                        method += 4 * done;
                    left -= done;
                    continue;
                }
            }
            if (exec_on && s_light)
                nv2a_pb_exec_light(subch, method, w);
            else if (exec_on) {
                uint64_t t = nv2a_pb_cost_start();
                nv2a_pb_exec_method(subch, method, w);
                if (t) {
                    nv2a_pb_cost_add(t, NV2A_COST_D_EXEC);
                    nv2a_pb_cost_method(subch, method, t);
                }
            }
            if (!noninc)
                method += 4;
            left--;
            continue;
        }
        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {
            jumps++;
            tgt = (w & 3u) == 1u ? w & ~3u : w & 0x1FFFFFFCu;
            if (tgt >= XBOX_CONTIG_SIZE) { why = "jump outside the window"; break; }
            va = XBOX_CONTIG_BASE | tgt;
            continue;
        }
        if ((w & 3u) == 2u) {                 /* call */
            jumps++;
            tgt = w & ~3u;
            if (in_call) { why = "call inside a call"; break; }
            if (tgt >= XBOX_CONTIG_SIZE) { why = "call outside the window"; break; }
            s_top_va = at;
            ret_va = va;
            in_call = s_in_call = 1;
            va = XBOX_CONTIG_BASE | tgt;
            continue;
        }
        if (w == 0x00020000u) {               /* return */
            if (!in_call) { why = "return outside a call"; break; }
            va = ret_va;
            in_call = s_in_call = 0;
            continue;
        }
        if ((w & 0xE0030003u) == 0u || (w & 0xE0030003u) == 0x40000000u) {
            /* Only when the walk executes: a survey (RECOMP_PB_SCAN alone)
             * has drawn nothing for GET or an ack to stand for. */
            if (s_checkpoint && exec_on > 0 && !in_call
                && words - ckpt_words >= NV2A_PB_CHECKPOINT_WORDS) {
                uint64_t t = nv2a_pb_cost_start();
                ckpt_words = words;
                s_checkpoint(at);
                nv2a_pb_cost_add(t, NV2A_COST_D_CKPT);
            }
            if (!in_call)
                s_top_va = at;
            if (s_light)
                pipe_push(w);
            left   = (w >> 18) & 0x7FFu;
            subch  = (w >> 13) & 7u;
            method =  w & 0x1FFCu;
            noninc = (w & 0xE0000000u) == 0x40000000u;
            continue;
        }
        unknown++;
        why = "unknown word";
        break;
    }
    s_left = left;
    s_subch = subch;
    s_method = method;
    s_noninc = noninc;
    s_in_call = 0;
    /* The walk's reports, before GET moves or a stop's salvage releases a
     * semaphore: the title may read them once either happens. */
    if (s_exec_enabled) {
        extern void nv2a_pb_exec_walk_end(void);
        uint64_t t = nv2a_pb_cost_start();
        nv2a_pb_exec_walk_end();
        nv2a_pb_cost_add(t, NV2A_COST_D_WALK);
    }
    if (why) {
        static unsigned said;
        extern void nv2a_pb_exec_flip_cancel(void);
        extern void nv2a_pb_exec_fence_ref_forget(void);
        s_left = 0;                 /* out of step: drop the method in progress */
        if (s_exec_enabled) {
            nv2a_pb_exec_flip_cancel();
            /* The salvaged release below is not the partner of a fence word
             * the walk stopped after; pairing them can move 0x400B10's
             * fence field and hang the next wait-for-idle. */
            nv2a_pb_exec_fence_ref_forget();
        }
        uint32_t v = 0;
        const char *fence = stop_salvage(mem, at, end_va, &v);
        s_tot_stops++;
        if (said++ < 8)
            fprintf(stderr, "[PB] walk 0x%08X -> 0x%08X stopped at 0x%08X"
                    " (word 0x%08X) after %u words without reaching PUT (%s);"
                    " %s 0x%08X\n",
                    start_va, end_va, at, w, words, why, fence, v);
    }

    if (s_exec_enabled && !s_light)
        nv2a_pb_perf_scan_end();
    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;
}


/* ---- det_pipe: the render half on its own thread (openspec det-pipe) ----
 *
 * det.pipe (RECOMP_DET_PIPE). In the deterministic mode a walk runs while
 * every guest thread is parked, so a frame costs the title's time plus the
 * walk's plus the backend's submit, one after the other (~54 ms a
 * split screen frame on the Deck, no thread above 53% busy). With the
 * visibility results fixed, nothing a draw does reaches the title: the
 * report values are written at GET_REPORT with no query. So the walk in the
 * grant does only the visible half (s_light) and copies the segment; the
 * pipe thread runs the copy through the full executor (the draws, the
 * present) while the guest runs on. What the title sees -- GET, the kick
 * ack, the semaphores, reports, mirrors, frame counters and the flip hold --
 * lands at the same point of its progress as in a stock walk.
 *
 * nv2a_pipe_sync.h has the three rules that keep it so: the next pass
 * drains the pipe first; the guard's barrier holds the grant until the pipe
 * has drawn everything before the segment's last fence (a title that waits
 * on the fence and then rewrites a vertex buffer or reads a surface back
 * finds those draws done, as on the console); and a backend's write into
 * guest memory (Metal's write-back, D3D11's blit write-back, a blit into
 * guest memory) lands only with every guest thread parked, in the barrier
 * wait for a word before the barrier and at the next drain otherwise. */
/* det.pipe, read once; shutdown clears it from another thread (atomics). */
static int s_pipe_mode = -1;
/* No pipe thread could be made: the render half runs on the ack thread at
 * the next drain instead, the point a pipe thread's would have finished by
 * at the latest, with the same reads and write-backs, so guest state stays
 * that of det.pipe (and a session's handshake stays true; det-pipe-speed
 * D6). */
static int s_pipe_inline;
/* 1 while the ack thread is inside pipe_run_inline (shutdown, which may run
 * before that thread stopped, then leaves guest memory mapped); -1 once
 * shutdown closed it, so a late drain runs nothing. */
static int s_inline_running;
static int s_pipe_guard = -1;           /* det_pipe_guard: PIPE_MARK_* mask */
static Nv2aPipeSync s_pipe;
static volatile LONG s_pipe_started;
static XBOX_THREAD_LOCAL int t_on_pipe;
/* The pipe thread's word being run: where a gated write sits in the copy. */
static uint32_t s_pipe_pos;
/* The header in progress where the copy starts (the visible half's
 * decoder state at its walk's start): the render half's decoder takes it. */
static uint32_t s_pipe_left, s_pipe_subch, s_pipe_method;
static int s_pipe_noninc;
/* The light walk's guard barrier: copy words up to and including the last
 * guarded mark (NV2A_PIPE_NO_BARRIER: none). */
static uint32_t s_pipe_barrier;
/* RECOMP_TRACE=flip: per 60 flips of the visible half. */
static uint64_t s_pipe_light_ns, s_pipe_drain_ns, s_pipe_barrier_ns;
static uint64_t s_pipe_words, s_pipe_barrier_words;
static uint32_t s_pipe_segs, s_pipe_stock_segs, s_pipe_barrier_segs, s_pipe_flips;
static uint32_t s_pipe_marks[NV2A_PIPE_MARK_KINDS];

/* An unset det.pipe outside the enhance layer: the variable alone. */
static int pipe_env_on(void)
{
    const char *v = recomp_env(RENV_DET_PIPE);
    if (!v || !*v)
        return 0;
    return !(*v == '0' || !strcmp(v, "false") || !strcmp(v, "no") || !strcmp(v, "off"));
}


static int pipe_guard(void)
{
    if (s_pipe_guard < 0) {
        const char *v = recomp_env(RENV_DET_PIPE_GUARD);
        s_pipe_guard = 0;
        if (!v || !*v || !strcmp(v, "copy"))
            s_pipe_copy = 1;
        else if (!strcmp(v, "verify"))
            s_pipe_copy = s_pipe_verify = 1;
        else if (!strcmp(v, "fence"))
            s_pipe_guard = 1 << NV2A_PIPE_MARK_FENCE;
        else if (!strcmp(v, "all"))
            s_pipe_guard = (1 << NV2A_PIPE_MARK_KINDS) - 1;
        else if (!(*v == '0' || !strcmp(v, "off"))) {
            fprintf(stderr, "[NV2A] det_pipe_guard=%s: not copy, fence, all, verify or"
                    " off; the copy guard stays\n", v);
            s_pipe_copy = 1;
        }
    }
    return s_pipe_guard;
}

static const char *pipe_guard_name(void)
{
    int g = pipe_guard();
    return s_pipe_verify ? "verify" : s_pipe_copy ? "copy" : g == 0 ? "off"
         : g == (1 << NV2A_PIPE_MARK_FENCE) ? "fence" : "all";
}

static int pipe_mode(void)
{
    static int said;

    int m = __atomic_load_n(&s_pipe_mode, __ATOMIC_ACQUIRE);

    if (m < 0) {
        int cfg = nv2a_pb_det_pipe_cfg();
        m = cfg >= 0 ? cfg : pipe_env_on();
        /* Only from unset: a shutdown's 0 stays. */
        if (!__atomic_compare_exchange_n(&s_pipe_mode, &(int){-1}, m, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE))
            m = __atomic_load_n(&s_pipe_mode, __ATOMIC_ACQUIRE);
    }
    if (m > 0 && !said++)
        fprintf(stderr, "  [NV2A] det.pipe: with fixed visibility results the walk's"
                " render half runs on its own thread (guard: %s)\n", pipe_guard_name());
    return m > 0;
}

static void pipe_reserve(uint32_t n)
{
    uint64_t want = (uint64_t)s_pipe_n + n;
    uint32_t cap = s_pipe_cap ? s_pipe_cap : 65536;
    uint32_t *nb;

    if (want <= s_pipe_cap)
        return;
    while (cap < want)
        cap *= 2;
    nb = (uint32_t *)realloc(s_pipe_buf, (size_t)cap * 4);
    if (!nb) {
        fprintf(stderr, "[NV2A] det_pipe: out of memory for the copy\n");
        abort();
    }
    s_pipe_buf = nb;
    s_pipe_cap = cap;
}

static void pipe_push(uint32_t w)
{
    if (s_pipe_n == s_pipe_cap)
        pipe_reserve(1);
    s_pipe_buf[s_pipe_n++] = w;
}

static void pipe_push_n(const uint32_t *w, uint32_t n)
{
    pipe_reserve(n);
    memcpy(s_pipe_buf + s_pipe_n, w, (size_t)n * 4);
    s_pipe_n += n;
}

/* The visible half ran a method the title can take as "the GPU got here"
 * (nv2a_pb_exec.c, pipe_light_method). The parameter word is already in the
 * copy, so the barrier is the copy's length now. */
void nv2a_pb_pipe_mark(int kind)
{
    if (!s_light || kind < 0 || kind >= NV2A_PIPE_MARK_KINDS)
        return;
    s_pipe_marks[kind]++;
    if (pipe_guard() & (1 << kind))
        s_pipe_barrier = s_pipe_n;
    if (kind == NV2A_PIPE_MARK_FLIP) {
        uint32_t i;
        for (i = 0; i < s_tex_seg.n; i++)
            nv2a_pipe_ranges_add(&s_tex_pre, s_tex_seg.r[i].lo, s_tex_seg.r[i].hi);
        nv2a_pipe_ranges_clear(&s_tex_seg);
        nv2a_pipe_ranges_clear(&s_tex_flip);
    }
}

/* The copy guard's shadow of guest memory: a 4 GB reservation at the same
 * offsets as guest memory (xbox_GetMemoryOffset), committed 64 KB at a time
 * as ranges land in it, so a backend reads shadow + address exactly as it
 * reads guest memory + address. Pages a segment copies stay committed. */
#define SHADOW_CHUNK_SHIFT 16
static uint8_t *s_shadow;
static uint8_t s_shadow_committed[(1u << (32 - SHADOW_CHUNK_SHIFT)) / 8];
static int s_shadow_failed;
/* Pipe thread: a gated write landed this copy and its bytes could not be
 * taken into the shadow (no memory to commit): the rest of the copy reads
 * guest memory, every guest thread parked. */
static int s_shadow_off;
/* Pipe thread: the bytes of the last gated write, taken into the shadow
 * before the render half reads again (pipe_take_written): later draws read
 * the hand-off's bytes with the write-back over them, as a stock walk's
 * draws after it read guest memory (det-pipe-speed D5). */
static int s_wrote;
static uint32_t s_wrote_lo, s_wrote_pitch, s_wrote_row, s_wrote_rows;
/* RECOMP_TRACE=flip: per 60 flips. */
static uint64_t s_copy_bytes, s_copy_ns, s_merge_ns, s_copy_listed, s_copy_ranges;
static uint32_t s_copy_hits, s_copy_misses, s_read_gates, s_alias_skips;
/* det_pipe_guard=verify: copied ranges the guest rewrote while the render
 * half ran (run totals). */
static uint32_t s_verify_ranges, s_verify_segs, s_verify_said;

static int shadow_commit(uint32_t lo, uint32_t hi)
{
    uint32_t c, c0 = lo >> SHADOW_CHUNK_SHIFT, c1 = (hi - 1) >> SHADOW_CHUNK_SHIFT;

    for (c = c0; c <= c1; c++) {
        if (s_shadow_committed[c >> 3] & (1u << (c & 7)))
            continue;
        if (!VirtualAlloc(s_shadow + ((size_t)c << SHADOW_CHUNK_SHIFT),
                          (SIZE_T)1 << SHADOW_CHUNK_SHIFT, MEM_COMMIT, PAGE_READWRITE))
            return 0;
        s_shadow_committed[c >> 3] |= (uint8_t)(1u << (c & 7));
    }
    return 1;
}

/* Guest addresses a copy may read: the contiguous window and the RAM view
 * at zero. The tracker over-lists (stale offsets of arrays the program does
 * not read, whole mip chains), and a stock walk never touches those bytes,
 * so a range outside is left out, not read. */
static int pipe_range_ok(Nv2aPipeRange r)
{
    if (r.lo >= XBOX_CONTIG_BASE)
        return r.hi <= XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
    return r.hi <= g_xbox_total_ram;
}

/* The ranges one hand-off copies, gathered once each is committed: the
 * bytes move after, split with the copy helper when there are enough. */
static Nv2aPipeRange *s_jobs;
static uint32_t s_jobs_n, s_jobs_cap;
static uint64_t s_jobs_bytes;

/* Range r into the shadow's job list, its chunks committed. 0 when it is
 * outside guest memory or cannot be committed (left to guest memory). */
static int pipe_copy_range(Nv2aPipeRange r)
{
    if (!pipe_range_ok(r) || !shadow_commit(r.lo, r.hi))
        return 0;
    if (s_jobs_n == s_jobs_cap) {
        uint32_t cap = s_jobs_cap ? s_jobs_cap * 2u : 1024u;
        Nv2aPipeRange *j = (Nv2aPipeRange *)realloc(s_jobs, cap * sizeof *j);
        if (!j)
            return 0;
        s_jobs = j;
        s_jobs_cap = cap;
    }
    s_jobs[s_jobs_n++] = r;
    s_jobs_bytes += r.hi - r.lo;
    return 1;
}

/* The copy helper: a second core for the hand-off's bytes. One core's
 * memcpy reached about a third of the Deck's memory bandwidth, and the
 * copy is serial time with every guest thread parked (det-pipe-speed D3).
 * Below PIPE_SPLIT_MIN the helper's wake costs more than it saves. */
#define PIPE_SPLIT_MIN (512u << 10)
static HANDLE s_help_h;
static CRITICAL_SECTION s_help_lock;
static CONDITION_VARIABLE s_help_cv;
static int s_help_state;                /* 0 idle, 1 job posted, 2 done, -1 stop */
static const Nv2aPipeRange *s_help_job;
static const uint8_t *s_help_mem;
static uint32_t s_help_n;
static uint32_t s_help_splits;          /* stats counter */

static int job_cmp(const void *a, const void *b)
{
    uint32_t x = ((const Nv2aPipeRange *)a)->lo, y = ((const Nv2aPipeRange *)b)->lo;
    return x < y ? -1 : x > y;
}

static void pipe_copy_jobs(const uint8_t *mem, const Nv2aPipeRange *j, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        memcpy(s_shadow + j[i].lo, mem + j[i].lo, j[i].hi - j[i].lo);
}

static DWORD WINAPI pipe_help_thread(LPVOID arg)
{
    (void)arg;
    xbox_log_thread_role("nv2a-copy", 0);
    EnterCriticalSection(&s_help_lock);
    for (;;) {
        while (s_help_state != 1 && s_help_state != -1)
            SleepConditionVariableCS(&s_help_cv, &s_help_lock, INFINITE);
        if (s_help_state < 0)
            break;
        LeaveCriticalSection(&s_help_lock);
        pipe_copy_jobs(s_help_mem, s_help_job, s_help_n);
        EnterCriticalSection(&s_help_lock);
        if (s_help_state == 1)          /* a stop that came meanwhile stays */
            s_help_state = 2;
        WakeAllConditionVariable(&s_help_cv);
    }
    LeaveCriticalSection(&s_help_lock);
    return 0;
}

/* The job list's bytes into the shadow, the guest parked: the second half by
 * bytes to the helper when the list is large, the first here. */
static void pipe_copy_run(const uint8_t *mem)
{
    uint32_t i, mine = s_jobs_n;
    uint64_t half, acc = 0;

    /* The array, flip and segment lists can share bytes: one sorted,
     * coalesced list copies each byte once, and the two halves never write
     * the same shadow bytes. */
    if (s_jobs_n > 1) {
        uint32_t k = 0;
        qsort(s_jobs, s_jobs_n, sizeof *s_jobs, job_cmp);
        s_jobs_bytes = 0;
        for (i = 0; i < s_jobs_n; i++) {
            if (k && s_jobs[i].lo <= s_jobs[k - 1].hi) {
                if (s_jobs[i].hi > s_jobs[k - 1].hi)
                    s_jobs[k - 1].hi = s_jobs[i].hi;
            } else
                s_jobs[k++] = s_jobs[i];
        }
        s_jobs_n = k;
        for (i = 0; i < k; i++)
            s_jobs_bytes += s_jobs[i].hi - s_jobs[i].lo;
    }
    s_copy_bytes += s_jobs_bytes;
    if (s_jobs_bytes >= PIPE_SPLIT_MIN && s_help_h) {
        half = s_jobs_bytes / 2u;
        for (i = 0; i < s_jobs_n; i++) {
            uint64_t len = s_jobs[i].hi - s_jobs[i].lo;
            if (acc + len >= half) {
                /* Split range i at the half: [lo, cut) here, [cut, hi) there. */
                uint32_t cut = s_jobs[i].lo + (uint32_t)(half - acc);
                if (s_jobs_n == s_jobs_cap) {
                    mine = i + 1;           /* no room to split: whole ranges */
                    break;
                }
                memmove(&s_jobs[i + 2], &s_jobs[i + 1], (s_jobs_n - i - 1) * sizeof *s_jobs);
                s_jobs[i + 1].lo = cut;
                s_jobs[i + 1].hi = s_jobs[i].hi;
                s_jobs[i].hi = cut;
                s_jobs_n++;
                mine = i + 1;
                break;
            }
            acc += len;
        }
    }
    if (mine < s_jobs_n) {
        EnterCriticalSection(&s_help_lock);
        if (s_help_state < 0) {         /* stopped under a late ack thread */
            LeaveCriticalSection(&s_help_lock);
            pipe_copy_jobs(mem, s_jobs, s_jobs_n);
            s_jobs_n = 0;
            s_jobs_bytes = 0;
            return;
        }
        s_help_mem = mem;
        s_help_job = s_jobs + mine;
        s_help_n = s_jobs_n - mine;
        s_help_state = 1;
        WakeAllConditionVariable(&s_help_cv);
        LeaveCriticalSection(&s_help_lock);
        pipe_copy_jobs(mem, s_jobs, mine);
        EnterCriticalSection(&s_help_lock);
        while (s_help_state == 1)
            SleepConditionVariableCS(&s_help_cv, &s_help_lock, INFINITE);
        if (s_help_state == 2)
            s_help_state = 0;
        LeaveCriticalSection(&s_help_lock);
        s_help_splits++;
    } else
        pipe_copy_jobs(mem, s_jobs, s_jobs_n);
    s_jobs_n = 0;
    s_jobs_bytes = 0;
}

/* The ack thread, every guest thread parked: the listed bytes into the
 * shadow. A range that cannot be copied is dropped from the list, so a read
 * of it waits for the next grant (nv2a_pb_pipe_read_base). */
static void pipe_copy(void)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint64_t t0 = xbox_HostNowNs();
    uint32_t i, k, nflip;

    if (!s_shadow && !s_shadow_failed) {
        s_shadow = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)1 << 32, MEM_RESERVE, PAGE_NOACCESS);
        if (!s_shadow) {
            s_shadow_failed = 1;
            fprintf(stderr, "[NV2A] det.pipe: no room for the copy guard's shadow;"
                    " the render half's reads wait for the next grant\n");
        }
    }
    s_copy_listed += s_ranges.n + s_tex_seg.n + s_tex_pre.n;
    nv2a_pipe_ranges_merge(&s_ranges);
    nv2a_pipe_ranges_merge(&s_tex_seg);
    nv2a_pipe_ranges_merge(&s_tex_pre);
    s_merge_ns += xbox_HostNowNs() - t0;
    if (!s_shadow) {
        nv2a_pipe_ranges_clear(&s_ranges);
        nv2a_pipe_ranges_clear(&s_tex_pre);
        nv2a_pipe_ranges_clear(&s_tex_flip);
        return;
    }
    for (i = k = 0; i < s_ranges.n; i++)
        if (pipe_copy_range(s_ranges.r[i]))
            s_ranges.r[k++] = s_ranges.r[i];
    s_ranges.n = k;
    for (i = k = 0; i < s_tex_pre.n; i++)
        if (pipe_copy_range(s_tex_pre.r[i]))
            s_tex_pre.r[k++] = s_tex_pre.r[i];
    s_tex_pre.n = k;
    nflip = s_tex_flip.n;
    for (i = 0; i < s_tex_seg.n; i++) {
        Nv2aPipeRange r = s_tex_seg.r[i];
        if (nv2a_pipe_ranges_contains(&s_tex_flip, r.lo, r.hi))
            continue;
        if (pipe_copy_range(r))
            nv2a_pipe_ranges_add(&s_tex_flip, r.lo, r.hi);
    }
    pipe_copy_run(mem);
    if (s_tex_flip.n != nflip)
        nv2a_pipe_ranges_merge(&s_tex_flip);
    s_copy_ranges += s_ranges.n + s_tex_seg.n + s_tex_pre.n;
    s_copy_ns += xbox_HostNowNs() - t0;
}

/* The pipe thread, at the copy's end (the guest still running): which
 * copied ranges the guest has rewritten meanwhile, i.e. what the guard kept
 * a draw from reading new. A rewrite after the draw counts too. */
static void pipe_verify_check(void)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t i, hit = 0;

    for (i = 0; i < s_ranges.n; i++) {
        Nv2aPipeRange r = s_ranges.r[i];
        if (memcmp(mem + r.lo, s_shadow + r.lo, r.hi - r.lo)) {
            hit++;
            if (s_verify_said++ < 16)
                fprintf(stderr, "[DET-PIPE] verify: the guest rewrote 0x%08X-0x%08X while"
                        " the render half drew from it\n", r.lo, r.hi);
        }
    }
    for (i = 0; i < s_tex_flip.n; i++) {
        Nv2aPipeRange r = s_tex_flip.r[i];
        if (memcmp(mem + r.lo, s_shadow + r.lo, r.hi - r.lo))
            hit++;
    }
    s_verify_ranges += hit;
    s_verify_segs += hit != 0;
}

/* Any listed byte in [lo, lo + len). */
static int pipe_overlaps(uint32_t lo, uint32_t len)
{
    uint32_t hi = (uint64_t)lo + len > 0xFFFFFFFFull ? 0xFFFFFFFFu : lo + len;
    return nv2a_pipe_ranges_overlaps(&s_ranges, lo, hi)
        || nv2a_pipe_ranges_overlaps(&s_tex_flip, lo, hi)
        || nv2a_pipe_ranges_overlaps(&s_tex_pre, lo, hi);
}

/* Pipe thread, every guest thread parked (under copy and verify a gate
 * opens only in a drain, which lasts to the copy's end): the last gated
 * write's bytes into the shadow. */
static void pipe_take_written(void)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    Nv2aPipeRange r;
    uint64_t end;
    uint32_t y;

    if (!s_wrote)
        return;
    s_wrote = 0;
    /* Only the rows' written bytes: the rest of each pitch keeps the
     * hand-off's bytes, which the guest may have rewritten since. */
    end = (uint64_t)s_wrote_lo + (uint64_t)(s_wrote_rows - 1u) * s_wrote_pitch + s_wrote_row;
    r.lo = s_wrote_lo;
    r.hi = (uint32_t)end;
    if (end > 0xFFFFFFFFull || !pipe_range_ok(r) || !shadow_commit(r.lo, r.hi)) {
        s_shadow_off = 1;
        return;
    }
    for (y = 0; y < s_wrote_rows; y++) {
        uint32_t a = s_wrote_lo + y * s_wrote_pitch;
        memcpy(s_shadow + a, mem + a, s_wrote_row);
    }
}

static int pipe_holds(uint32_t lo, uint32_t len)
{
    return s_shadow && (uint64_t)lo + len <= 0xFFFFFFFFull
        && (nv2a_pipe_ranges_contains(&s_ranges, lo, lo + len)
            || nv2a_pipe_ranges_contains(&s_tex_flip, lo, lo + len)
            || nv2a_pipe_ranges_contains(&s_tex_pre, lo, lo + len));
}

/* A backend about to read guest bytes [lo, lo + len) on behalf of a draw:
 * the base to add the address to (shadow or guest memory). */
const uint8_t *nv2a_pb_pipe_read_base(uint32_t lo, uint32_t len)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();

    if (!t_on_pipe || !s_pipe_copy)
        return mem;
    pipe_take_written();
    if (s_shadow_off)
        return mem;
    if (pipe_holds(lo, len)) {
        s_copy_hits++;
        return s_shadow;
    }
    /* Bytes the copy does not hold: read them once every guest thread is
     * parked, at the next grant, which the stream fixes; never what the
     * running guest holds at whatever moment this thread gets here. The
     * copy still serves the reads it holds: it has the bytes a stock walk
     * would read, guest memory by then may not. */
    s_copy_misses++;
    s_read_gates++;
    {
        static int said;
        if (said < 12 && recomp_env(RENV_FLIP_LOG)) {
            said++;
            fprintf(stderr, "[DET-PIPE] a read the copy lacks waits for the next grant:"
                    " 0x%08X+%u (from %p)\n", lo, len, __builtin_return_address(0));
        }
    }
    (void)nv2a_pipe_sync_gate(&s_pipe, s_pipe_pos);
    return mem;
}

/* The same question without the wait: NULL when this is the render half
 * and the copy lacks the bytes. For the render-target alias check, which
 * would otherwise wait at every flip for the frame buffers' bytes. */
const uint8_t *nv2a_pb_pipe_held_base(uint32_t lo, uint32_t len)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();

    if (!t_on_pipe || !s_pipe_copy)
        return mem;
    pipe_take_written();
    if (s_shadow_off)
        return mem;
    if (pipe_holds(lo, len))
        return s_shadow;
    s_alias_skips++;
    return NULL;
}

/* Two ranges (a texture and its palette) from one base. When the copy holds
 * one and lacks the other, the lacking one is read at the next grant, as any
 * read the copy lacks, into the shadow beside the held one (unless it shares
 * bytes with a listed range), so the held one still comes from the hand-off
 * rather than from guest memory a grant later. */
const uint8_t *nv2a_pb_pipe_read_base2(uint32_t lo, uint32_t len, uint32_t lo2,
                                       uint32_t len2)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    int h1, h2;

    if (!len2 || !t_on_pipe || !s_pipe_copy)
        return nv2a_pb_pipe_read_base(lo, len);
    pipe_take_written();
    if (s_shadow_off)
        return mem;
    h1 = pipe_holds(lo, len);
    h2 = pipe_holds(lo2, len2);
    if (h1 && h2) {
        s_copy_hits++;
        return s_shadow;
    }
    s_copy_misses++;
    s_read_gates++;
    if (nv2a_pipe_sync_gate(&s_pipe, s_pipe_pos) < 0)
        return mem;                         /* stopping: nothing drawn matters */
    if (h1 || h2) {
        Nv2aPipeRange r;
        r.lo = h1 ? lo2 : lo;
        r.hi = h1 ? lo2 + len2 : lo + len;
        if (r.hi > r.lo && pipe_range_ok(r) && !pipe_overlaps(r.lo, r.hi - r.lo)
                && shadow_commit(r.lo, r.hi)) {
            memcpy(s_shadow + r.lo, mem + r.lo, r.hi - r.lo);
            return s_shadow;
        }
    }
    return mem;
}

/* The render half: the copy, decoded as nv2a_pb_scan decodes guest words
 * (no jumps: the copy has none). */
static void pipe_run(void)
{
    extern void nv2a_pb_exec_walk_begin(void);
    extern void nv2a_pb_exec_walk_end(void);
    const uint32_t *b = s_pipe_buf;
    uint32_t i = 0, n = s_pipe_n;
    uint32_t left = s_pipe_left, subch = s_pipe_subch, method = s_pipe_method;
    int noninc = s_pipe_noninc;

    nv2a_pb_perf_scan_begin();
    nv2a_pb_exec_walk_begin();
    while (i < n) {
        uint32_t w = b[i];
        s_pipe_pos = i;
        if (left) {
            if (left > 1 && subch == 0
                && ((method >= 0x0B00 && method < 0x0C00) || (method == 0x1800 && noninc))) {
                uint32_t k = left < n - i ? left : n - i;
                uint64_t t = nv2a_pb_cost_start();
                uint32_t done = nv2a_pb_exec_run(subch, method, noninc, b + i, k);
                if (done) {
                    if (t) {
                        nv2a_pb_cost_add(t, NV2A_COST_D_EXEC);
                        nv2a_pb_cost_method(subch, method, t);
                    }
                    i += done;
                    if (!noninc)
                        method += 4 * done;
                    left -= done;
                    nv2a_pipe_sync_passed(&s_pipe, i);
                    continue;
                }
            }
            {
                uint64_t t = nv2a_pb_cost_start();
                nv2a_pb_exec_method(subch, method, w);
                if (t) {
                    nv2a_pb_cost_add(t, NV2A_COST_D_EXEC);
                    nv2a_pb_cost_method(subch, method, t);
                }
            }
            if (!noninc)
                method += 4;
            left--;
            i++;
            /* After the method: a fence's release flushed the merged
             * batch before it, so every draw before the barrier is the
             * backend's (its vertex and texture bytes read) by now. */
            nv2a_pipe_sync_passed(&s_pipe, i);
            continue;
        }
        left   = (w >> 18) & 0x7FFu;
        subch  = (w >> 13) & 7u;
        method =  w & 0x1FFCu;
        noninc = (w & 0xE0000000u) == 0x40000000u;
        i++;
    }
    s_pipe_pos = n;
    nv2a_pb_exec_walk_end();
    nv2a_pb_perf_scan_end();
    pipe_take_written();
    if (s_pipe_verify && s_shadow)
        pipe_verify_check();
}

static DWORD WINAPI pipe_thread(LPVOID arg)
{
    (void)arg;
    xbox_log_thread_role("nv2a-pipe", 0);
    t_on_pipe = 1;
    nv2a_pb_exec_pipe_role(2 /* PIPE_FULL */);
    while (nv2a_pipe_sync_take(&s_pipe)) {
        s_shadow_off = s_wrote = 0;
        pipe_run();
        nv2a_pipe_sync_done(&s_pipe);
    }
    return 0;
}

/* No pipe thread (s_pipe_inline): the ack thread at the drain, every guest
 * thread parked, runs the copy as the pipe thread would have, its gates open
 * (a drain). The pipe thread's state is this thread's for the run. */
static void pipe_run_inline(void)
{
    /* -1: shutdown closed it, so the held copy is dropped. */
    if (!__atomic_compare_exchange_n(&s_inline_running, &(int){0}, 1, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
        return;
    t_on_pipe = 1;
    nv2a_pb_exec_pipe_role(2 /* PIPE_FULL */);
    (void)nv2a_pipe_sync_take(&s_pipe);
    s_pipe.draining = 1;            /* no other thread: the lock is not needed */
    s_shadow_off = s_wrote = 0;
    pipe_run();
    s_pipe.draining = 0;
    nv2a_pipe_sync_done(&s_pipe);
    nv2a_pb_exec_pipe_role(0 /* PIPE_STOCK */);
    t_on_pipe = 0;
    __atomic_store_n(&s_inline_running, 0, __ATOMIC_RELEASE);
}

int nv2a_pb_pipe_busy(void)
{
    return s_pipe_started && nv2a_pipe_sync_busy(&s_pipe);
}

/* At the top of every deterministic pass of the ack thread, while every
 * guest thread is parked: the render half of the last segment finishes,
 * its gated writes land here, and the backend and the executor's state are
 * the ack thread's again until it hands the next copy over. */
void nv2a_pb_pipe_drain(void)
{
    uint64_t t0;

    if (!s_pipe_started)
        return;
    t0 = xbox_HostNowNs();
    if (s_pipe_inline) {
        if (nv2a_pipe_sync_busy(&s_pipe))
            pipe_run_inline();
    } else
        nv2a_pipe_sync_drain(&s_pipe);
    s_pipe_drain_ns += xbox_HostNowNs() - t0;
}

/* Shutdown, the ack thread stopped: let the pipe run out (its gated writes
 * land now) and end its thread before guest memory goes away. */
int nv2a_pb_pipe_shutdown(void)
{
    if (!s_pipe_started)
        return 1;
    /* Stop first: it opens the gates and ends take, so a pipe stuck behind
     * something the quitting thread holds cannot hang the quit; then a
     * bounded wait. A later walk stays stock (s_pipe_mode), and submit
     * refuses once stopped, so a slow ack thread hands over nothing more. */
    __atomic_store_n(&s_pipe_mode, 0, __ATOMIC_RELEASE);
    nv2a_pipe_sync_stop(&s_pipe);
    if (s_help_h) {
        /* It copies only while the ack thread waits on it; that thread may
         * not have stopped (its stop wait is bounded), so a job in flight
         * ends first, then the stop. A helper that does not end leaves
         * guest memory mapped, as the pipe thread's would. */
        int i;
        EnterCriticalSection(&s_help_lock);
        for (i = 0; s_help_state == 1 && i < 20; i++)
            SleepConditionVariableCS(&s_help_cv, &s_help_lock, 100);
        s_help_state = -1;
        WakeAllConditionVariable(&s_help_cv);
        LeaveCriticalSection(&s_help_lock);
        if (WaitForSingleObject(s_help_h, 2000) != WAIT_OBJECT_0) {
            fprintf(stderr, "[NV2A] det.pipe: the copy helper did not end; guest memory"
                    " stays mapped\n");
            return 0;
        }
        CloseHandle(s_help_h);
        s_help_h = NULL;
    }
    if (s_pipe_inline)              /* a held copy is dropped with its writes */
        return __atomic_compare_exchange_n(&s_inline_running, &(int){0}, -1, 0,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (WaitForSingleObject(s_pipe_thread_h, 2000) != WAIT_OBJECT_0) {
        fprintf(stderr, "[NV2A] det.pipe: the pipe thread did not end; guest memory"
                " stays mapped\n");
        return 0;
    }
    CloseHandle(s_pipe_thread_h);
    s_pipe_thread_h = NULL;
    return 1;
}

/* The render half's contiguous high-water mark (dma_resolve). */
uint32_t nv2a_pb_pipe_contig(void)
{
    return s_pipe_contig;
}

/* A backend about to write `rows` rows of `row` bytes, `pitch` apart, from
 * guest address lo: on the pipe thread,
 * not before every guest thread is parked at the point the stream fixes (the
 * barrier wait, or the next drain); the shadow takes the bytes before the
 * render half reads again. 0 when the gate opened for a stop: nothing is
 * parked, so the write is dropped. Elsewhere a no-op. */
int nv2a_pb_pipe_guest_write(uint32_t lo, uint32_t pitch, uint32_t row, uint32_t rows)
{
    if (!t_on_pipe)
        return 1;
    pipe_take_written();
    if (nv2a_pipe_sync_gate(&s_pipe, s_pipe_pos) < 0)
        return 0;
    if (s_pipe_copy && s_shadow && row && rows) {
        s_wrote = 1;
        s_wrote_lo = lo;
        s_wrote_pitch = pitch;
        s_wrote_row = row;
        s_wrote_rows = rows;
    }
    return 1;
}

/* The visible half's flip (pipe_light_method): the RECOMP_TRACE=flip line. */
void nv2a_pb_pipe_note_flip(void)
{
    static int on = -1;
    uint32_t gb, gd, k;

    if (on < 0)
        on = recomp_env(RENV_FLIP_LOG) != NULL;
    s_pipe_flips++;
    if (!on || s_pipe_flips % 60u)
        return;
    /* The counters are the lock's; the pipe is idle here (drained). */
    gb = s_pipe.gated_barrier;
    gd = s_pipe.gated_drain;
    s_pipe.gated_barrier = s_pipe.gated_drain = 0;
    fprintf(stderr, "[DET-PIPE] flips %u: per flip light %.2f ms barrier %.2f ms"
            " drain %.2f ms; segments %u stock %u barriers %u (%.0f%% of words);"
            " gated %u in barriers %u at drains; marks fence %u flip %u notify %u"
            " report %u\n", s_pipe_flips,
            s_pipe_light_ns / 60e6, s_pipe_barrier_ns / 60e6, s_pipe_drain_ns / 60e6,
            s_pipe_segs, s_pipe_stock_segs, s_pipe_barrier_segs,
            s_pipe_words ? 100.0 * (double)s_pipe_barrier_words / (double)s_pipe_words : 0.0,
            gb, gd, s_pipe_marks[NV2A_PIPE_MARK_FENCE], s_pipe_marks[NV2A_PIPE_MARK_FLIP],
            s_pipe_marks[NV2A_PIPE_MARK_NOTIFY], s_pipe_marks[NV2A_PIPE_MARK_REPORT]);
    if (s_pipe_copy)
        fprintf(stderr, "[DET-PIPE] copy: per flip %.2f ms (merge %.2f) %.0f KB in %.0f ranges"
                " (%.0f listed); reads from the copy %u, from guest memory %u (%u waited"
                " for the next grant); alias checks skipped %u; split with the helper %u\n",
                s_copy_ns / 60e6, s_merge_ns / 60e6, s_copy_bytes / 60.0 / 1024.0,
                s_copy_ranges / 60.0, s_copy_listed / 60.0, s_copy_hits, s_copy_misses,
                s_read_gates, s_alias_skips, s_help_splits);
    if (s_pipe_verify)
        fprintf(stderr, "[DET-PIPE] verify: run total, copied ranges the guest rewrote while"
                " drawn %u in %u segments\n", s_verify_ranges, s_verify_segs);
    s_copy_bytes = s_copy_ns = s_merge_ns = s_copy_listed = s_copy_ranges = 0;
    s_copy_hits = s_copy_misses = s_read_gates = s_alias_skips = s_help_splits = 0;
    s_pipe_light_ns = s_pipe_drain_ns = s_pipe_barrier_ns = 0;
    s_pipe_words = s_pipe_barrier_words = 0;
    s_pipe_segs = s_pipe_stock_segs = s_pipe_barrier_segs = 0;
    for (k = 0; k < NV2A_PIPE_MARK_KINDS; k++)
        s_pipe_marks[k] = 0;
}

/* The ack thread's walk in the deterministic mode: split when det.pipe
 * is on and the executor allows it (nv2a_pb_exec_pipe_ok), else stock.
 * The pipe is idle here: every pass drains it first. */
void nv2a_pb_scan_det(uint32_t start_va, uint32_t end_va)
{
    uint64_t t0, t1;

    if (s_exec_enabled < 0)
        s_exec_enabled = recomp_env(RENV_PB_EXEC) != NULL;
    if (s_scan_enabled < 0)
        s_scan_enabled = recomp_env(RENV_PB_SCAN) != NULL;
    if (!pipe_mode() || s_exec_enabled <= 0 || s_scan_enabled || s_checkpoint
        || end_va == start_va || !nv2a_pb_exec_pipe_ok()) {
        if (s_pipe_started && end_va != start_va)
            s_pipe_stock_segs++;
        nv2a_pb_scan(start_va, end_va);
        return;
    }
    if (!s_pipe_started) {
        (void)pipe_guard();
        nv2a_pipe_sync_init(&s_pipe);
        nv2a_pipe_track_init(&s_track, nv2a_pb_dma_resolve);
        s_track.tex_out = &s_tex_seg;
        s_pipe_thread_h = CreateThread(NULL, 0, pipe_thread, NULL, 0, NULL);
        if (!s_pipe_thread_h) {
            fprintf(stderr, "[NV2A] det.pipe: no pipe thread; the render half runs on"
                    " this thread at the next drain\n");
            s_pipe_inline = 1;
        }
        if (s_pipe_copy) {
            InitializeCriticalSection(&s_help_lock);
            InitializeConditionVariable(&s_help_cv);
            s_help_h = CreateThread(NULL, 0, pipe_help_thread, NULL, 0, NULL);
        }
        s_pipe_started = 1;
    }
    t0 = xbox_HostNowNs();
    s_pipe_n = 0;
    nv2a_pipe_ranges_clear(&s_ranges);
    nv2a_pipe_ranges_clear(&s_tex_seg);
    nv2a_pipe_ranges_clear(&s_tex_pre);
    nv2a_pipe_track_segment(&s_track);
    s_pipe_barrier = NV2A_PIPE_NO_BARRIER;
    s_pipe_left = s_left;
    s_pipe_subch = s_subch;
    s_pipe_method = s_method;
    s_pipe_noninc = s_noninc;
    nv2a_pb_exec_pipe_role(1 /* PIPE_LIGHT */);
    s_light = 1;
    nv2a_pb_scan(start_va, end_va);
    s_light = 0;
    nv2a_pb_exec_pipe_role(0 /* PIPE_STOCK */);
    s_pipe_segs++;
    s_pipe_words += s_pipe_n;
    t1 = xbox_HostNowNs();
    s_pipe_light_ns += t1 - t0;
    if (s_pipe_copy)
        pipe_copy();
    {
        extern uint32_t xbox_ContiguousAllocatedBytes(void);
        s_pipe_contig = xbox_ContiguousAllocatedBytes();
    }
    nv2a_pipe_sync_submit(&s_pipe, s_pipe_barrier);
    if (s_pipe_inline) {
        /* A barrier guard (fence, all: A/B only) has no thread to wait
         * for: the copy runs whole in this grant, so its write-backs past
         * the barrier land a grant earlier than a pipe thread's would. The
         * handshake does not carry the guard; these arms are never in a
         * session. */
        if (s_pipe_barrier != NV2A_PIPE_NO_BARRIER)
            pipe_run_inline();
        return;
    }
    if (nv2a_pipe_sync_barrier(&s_pipe)) {
        s_pipe_barrier_segs++;
        s_pipe_barrier_words += s_pipe_barrier;
        s_pipe_barrier_ns += xbox_HostNowNs() - t1;
    }
}
