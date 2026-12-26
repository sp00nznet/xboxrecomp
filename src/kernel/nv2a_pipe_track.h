/*
 * nv2a_pipe_track.h - det.pipe's copy guard: the guest bytes a segment's
 * draws will read (openspec det-pipe D3).
 *
 * det.pipe's render half draws a segment after the guest has resumed, and
 * the guest has already seen the segment's fences pass. A title that waits
 * on a fence and then rewrites a vertex buffer or a texture (D3D's resource
 * Lock does exactly that: it blocks only while the resource's fence is
 * pending) would have its new bytes drawn. The copy guard keeps the bytes
 * of the hand-off: while every guest thread is still parked, the visible
 * half's tracker lists the ranges each draw reads (its vertex arrays over
 * the draw's index range, its enabled textures and palettes), and the ack
 * thread copies them into a shadow of guest memory at the same addresses.
 * The render half then reads a vertex array or a texture from the shadow
 * when the whole of it was copied, else from guest memory as before.
 *
 * The tracker reads only the method stream: its own copy of the vertex
 * array and texture registers, decoded as the executor decodes them
 * (nv2a_stage_decode, nv2a_vtx_bytes), so it may list more than a draw
 * reads, never a different address. Anything it misses reads guest memory,
 * as with no guard.
 */
#ifndef NV2A_PIPE_TRACK_H
#define NV2A_PIPE_TRACK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Byte ranges [lo, hi) of guest addresses. */
typedef struct {
    uint32_t lo, hi;
} Nv2aPipeRange;

#define NV2A_PIPE_SEEN 256

typedef struct {
    Nv2aPipeRange *r;
    uint32_t n, cap;
    int merged;          /* sorted and merged since the last add */
    /* Ranges listed since the last clear, by start (gen tells this
     * segment's from older ones). */
    uint32_t gen;
    Nv2aPipeRange seen[NV2A_PIPE_SEEN];
    uint32_t seen_gen[NV2A_PIPE_SEEN];
} Nv2aPipeRanges;

void nv2a_pipe_ranges_clear(Nv2aPipeRanges *s);
void nv2a_pipe_ranges_free(Nv2aPipeRanges *s);
/* Empty or wrapping ranges are dropped; 0 when out of memory. */
int nv2a_pipe_ranges_add(Nv2aPipeRanges *s, uint32_t lo, uint32_t hi);
/* Sort and merge touching ranges (contains needs it). */
void nv2a_pipe_ranges_merge(Nv2aPipeRanges *s);
/* [lo, hi) lies inside one merged range. */
int nv2a_pipe_ranges_contains(const Nv2aPipeRanges *s, uint32_t lo, uint32_t hi);
/* Bytes covered (after merge). */
uint64_t nv2a_pipe_ranges_bytes(const Nv2aPipeRanges *s);

typedef uint32_t (*nv2a_pipe_resolve_fn)(uint32_t offset);

#define NV2A_PIPE_ATTRS   16
#define NV2A_PIPE_STAGES  4
/* A single range past this is a decode the tracker does not trust: left
 * to guest memory. */
#define NV2A_PIPE_RANGE_MAX (16u << 20)

typedef struct {
    uint32_t attr_off[NV2A_PIPE_ATTRS];     /* SET_VERTEX_DATA_ARRAY_OFFSET */
    uint32_t attr_fmt[NV2A_PIPE_ATTRS];     /* SET_VERTEX_DATA_ARRAY_FORMAT */
    /* Each array's index span over the segment's draws since its registers
     * last changed: the executor merges consecutive draws into one batch
     * and asks for the copy over the whole batch's span. */
    uint8_t  span_on[NV2A_PIPE_ATTRS];
    uint32_t span_min[NV2A_PIPE_ATTRS], span_max[NV2A_PIPE_ATTRS];
    uint32_t tex[NV2A_PIPE_STAGES][16];     /* 0x1B00 + 0x40 * stage onwards */
    uint8_t  tex_set[NV2A_PIPE_STAGES][16];
    uint32_t shader_prog;                   /* SET_SHADER_STAGE_PROGRAM */
    int      shader_set;
    /* Each stage's ranges as last decoded; redone only after one of its
     * registers (or the program) is written. A segment draws thousands of
     * batches over a handful of textures. */
    uint8_t  tex_dirty[NV2A_PIPE_STAGES];
    Nv2aPipeRange tex_r[NV2A_PIPE_STAGES], pal_r[NV2A_PIPE_STAGES];
    /* The draw between BEGIN_END(prim) and BEGIN_END(0). */
    int      in_begin;
    int      inline_vtx;                    /* INLINE_ARRAY: vertices in the stream */
    int      have_idx;
    uint32_t idx_min, idx_max;
    nv2a_pipe_resolve_fn resolve;
    /* Where texture and palette ranges go (NULL: with the arrays). */
    Nv2aPipeRanges *tex_out;
    /* Counters. */
    uint32_t draws, skipped;
} Nv2aPipeTrack;

/* The registers start as zero (no array, no texture); they persist across
 * segments, as the GPU's do. */
void nv2a_pipe_track_init(Nv2aPipeTrack *t, nv2a_pipe_resolve_fn resolve);
/* A new segment: the array spans start again (the ranges were cleared). */
void nv2a_pipe_track_segment(Nv2aPipeTrack *t);
/* One Kelvin (subchannel 0) method word, in stream order; a draw's end adds
 * the ranges it reads to `out` (textures to t->tex_out when set). */
void nv2a_pipe_track_method(Nv2aPipeTrack *t, Nv2aPipeRanges *out, uint32_t method,
                            uint32_t param);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_PIPE_TRACK_H */
