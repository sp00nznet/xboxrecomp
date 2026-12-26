/*
 * nv2a_pipe_track.c - see nv2a_pipe_track.h.
 */
#include "nv2a_pipe_track.h"

#include <stdlib.h>
#include <string.h>

#include "nv2a_backend_common.h"

#define M_ARRAY_OFFSET   0x1720u   /* SET_VERTEX_DATA_ARRAY_OFFSET + 4i */
#define M_ARRAY_FORMAT   0x1760u   /* SET_VERTEX_DATA_ARRAY_FORMAT + 4i */
#define M_BEGIN_END      0x17FCu
#define M_ELEMENT16      0x1800u
#define M_ELEMENT32      0x1808u
#define M_DRAW_ARRAYS    0x1810u
#define M_INLINE_ARRAY   0x1818u
#define M_TEXTURE        0x1B00u   /* + 0x40 * stage, 16 registers */
#define M_SHADER_PROGRAM 0x1E70u

void nv2a_pipe_ranges_clear(Nv2aPipeRanges *s)
{
    s->n = 0;
    s->merged = 1;
    if (++s->gen == 0) {              /* the memory's generations wrapped */
        memset(s->seen_gen, 0, sizeof s->seen_gen);
        s->gen = 1;
    }
}

void nv2a_pipe_ranges_free(Nv2aPipeRanges *s)
{
    free(s->r);
    s->r = NULL;
    s->n = s->cap = 0;
    s->merged = 1;
}

int nv2a_pipe_ranges_add(Nv2aPipeRanges *s, uint32_t lo, uint32_t hi)
{
    if (hi <= lo)
        return 1;
    /* The draws of one segment bind the same arrays and textures over and
     * over: a range already listed since the last clear (a direct-mapped
     * memory of them by start) is not listed again. */
    Nv2aPipeRange *seen = &s->seen[(lo >> 4) % NV2A_PIPE_SEEN];
    uint32_t *gen = &s->seen_gen[(lo >> 4) % NV2A_PIPE_SEEN];
    if (seen->lo == lo && seen->hi >= hi && *gen == s->gen)
        return 1;
    if (s->n == s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 256;
        Nv2aPipeRange *r = (Nv2aPipeRange *)realloc(s->r, (size_t)cap * sizeof *r);
        if (!r)
            return 0;
        s->r = r;
        s->cap = cap;
    }
    s->r[s->n].lo = lo;
    s->r[s->n].hi = hi;
    s->n++;
    s->merged = 0;
    /* Only once it is listed: a range marked seen but never listed would
     * drop its later repeats too. */
    seen->lo = lo;
    seen->hi = hi;
    *gen = s->gen;
    return 1;
}

static int cmp_lo(const void *a, const void *b)
{
    uint32_t x = ((const Nv2aPipeRange *)a)->lo, y = ((const Nv2aPipeRange *)b)->lo;
    return x < y ? -1 : x > y;
}

void nv2a_pipe_ranges_merge(Nv2aPipeRanges *s)
{
    uint32_t i, k;

    if (s->merged)
        return;
    qsort(s->r, s->n, sizeof s->r[0], cmp_lo);
    for (i = 1, k = 0; i < s->n; i++) {
        if (s->r[i].lo <= s->r[k].hi) {
            if (s->r[i].hi > s->r[k].hi)
                s->r[k].hi = s->r[i].hi;
        } else
            s->r[++k] = s->r[i];
    }
    if (s->n)
        s->n = k + 1;
    s->merged = 1;
}

int nv2a_pipe_ranges_contains(const Nv2aPipeRanges *s, uint32_t lo, uint32_t hi)
{
    uint32_t a = 0, b = s->n;

    if (!s->merged || hi < lo)
        return 0;
    /* The last range whose lo <= lo. */
    while (a < b) {
        uint32_t m = a + (b - a) / 2;
        if (s->r[m].lo <= lo)
            a = m + 1;
        else
            b = m;
    }
    return a > 0 && hi <= s->r[a - 1].hi;
}

uint64_t nv2a_pipe_ranges_bytes(const Nv2aPipeRanges *s)
{
    uint64_t n = 0;
    uint32_t i;

    for (i = 0; i < s->n; i++)
        n += s->r[i].hi - s->r[i].lo;
    return n;
}

void nv2a_pipe_track_init(Nv2aPipeTrack *t, nv2a_pipe_resolve_fn resolve)
{
    memset(t, 0, sizeof *t);
    t->resolve = resolve;
}

static void add_span(Nv2aPipeTrack *t, Nv2aPipeRanges *out, uint32_t lo, uint64_t len)
{
    if (!len)
        return;
    if (len > NV2A_PIPE_RANGE_MAX || (uint64_t)lo + len > 0xFFFFFFFFull) {
        t->skipped++;
        return;
    }
    nv2a_pipe_ranges_add(out, lo, lo + (uint32_t)len);
}

/* The draw that just ended: its vertex arrays over [idx_min, idx_max] and
 * its enabled textures, as the executor and the backends will read them. */
static void draw_end(Nv2aPipeTrack *t, Nv2aPipeRanges *out)
{
    Nv2aPipeRanges *tex_out = t->tex_out ? t->tex_out : out;
    int i;

    t->draws++;
    if (t->have_idx && !t->inline_vtx)
        for (i = 0; i < NV2A_PIPE_ATTRS; i++) {
            uint32_t fmt = t->attr_fmt[i], type = fmt & 0xFu, size = (fmt >> 4) & 0xFu;
            uint32_t stride = (fmt >> 8) & 0xFFu, comp, base;
            uint64_t first, last;
            if (!size || !t->attr_off[i])
                continue;
            base = t->resolve(t->attr_off[i]);
            if (!t->span_on[i]) {
                t->span_on[i] = 1;
                t->span_min[i] = t->idx_min;
                t->span_max[i] = t->idx_max;
            } else {
                uint32_t lo = t->idx_min < t->span_min[i] ? t->idx_min : t->span_min[i];
                uint32_t hi = t->idx_max > t->span_max[i] ? t->idx_max : t->span_max[i];
                /* Draws far apart in one buffer: a span past RANGE_MAX would
                 * list nothing, so start again at this draw (a batch over
                 * both then waits for the next grant). */
                if (stride && (uint64_t)(hi - lo) * stride > NV2A_PIPE_RANGE_MAX)
                    lo = t->idx_min, hi = t->idx_max;
                t->span_min[i] = lo;
                t->span_max[i] = hi;
            }
            /* Stride 0 is an array of one element (fetch_attr). */
            first = stride ? (uint64_t)t->span_min[i] * stride : 0;
            last = stride ? (uint64_t)t->span_max[i] * stride : 0;
            if ((uint64_t)base + first > 0xFFFFFFFFull) {
                t->skipped++;
                continue;
            }
            add_span(t, out, base + (uint32_t)first,
                     last - first + nv2a_vtx_bytes(type, size, &comp));
        }
    for (i = 0; i < NV2A_PIPE_STAGES; i++) {
        if (t->tex_dirty[i]) {
            struct nv2a_stage s;
            uint64_t bytes = 0;
            t->tex_dirty[i] = 0;
            t->tex_r[i].lo = t->tex_r[i].hi = 0;
            t->pal_r[i].lo = t->pal_r[i].hi = 0;
            if (!((t->tex[i][0x0C / 4] >> 30) & 1u))
                continue;                   /* CONTROL0's enable */
            nv2a_stage_decode(i, t->tex[i], t->tex_set[i], t->shader_set, t->shader_prog,
                              t->resolve, NV2A_STAGE_MIPS, &s);
            if (s.offset && s.width && s.height)
                bytes = s.cube ? nv2a_stage_cube_extent(&s)
                               : nv2a_tex_extent(s.color, s.width, s.height, s.pitch,
                                                 s.levels);
            if (bytes && bytes <= NV2A_PIPE_RANGE_MAX
                    && (uint64_t)s.offset + bytes <= 0xFFFFFFFFull) {
                t->tex_r[i].lo = s.offset;
                t->tex_r[i].hi = s.offset + (uint32_t)bytes;
            } else if (bytes)
                t->skipped++;
            if (s.color == NV2A_TEX_P8 && s.palette
                    && (uint64_t)s.palette + s.pal_len * 4u <= 0xFFFFFFFFull) {
                t->pal_r[i].lo = s.palette;
                t->pal_r[i].hi = s.palette + s.pal_len * 4u;
            }
        }
        nv2a_pipe_ranges_add(tex_out, t->tex_r[i].lo, t->tex_r[i].hi);
        nv2a_pipe_ranges_add(tex_out, t->pal_r[i].lo, t->pal_r[i].hi);
    }
}

static void note_idx(Nv2aPipeTrack *t, uint32_t i)
{
    if (!t->have_idx) {
        t->idx_min = t->idx_max = i;
        t->have_idx = 1;
        return;
    }
    if (i < t->idx_min)
        t->idx_min = i;
    if (i > t->idx_max)
        t->idx_max = i;
}

void nv2a_pipe_track_segment(Nv2aPipeTrack *t)
{
    memset(t->span_on, 0, sizeof t->span_on);
}

void nv2a_pipe_track_method(Nv2aPipeTrack *t, Nv2aPipeRanges *out, uint32_t method,
                            uint32_t param)
{
    if (method == M_ELEMENT16) {            /* the hot one: two indices a word */
        if (t->in_begin) {
            note_idx(t, param & 0xFFFFu);
            note_idx(t, param >> 16);
        }
        return;
    }
    if (method == M_ELEMENT32) {
        if (t->in_begin)
            note_idx(t, param);
        return;
    }
    if (method == M_DRAW_ARRAYS) {
        if (t->in_begin) {
            uint32_t start = param & 0xFFFFFFu, count = (param >> 24) + 1u;
            note_idx(t, start);
            note_idx(t, start + count - 1u);
        }
        return;
    }
    if (method == M_INLINE_ARRAY) {
        if (t->in_begin)
            t->inline_vtx = 1;
        return;
    }
    if (method == M_BEGIN_END) {
        if (param) {
            t->in_begin = 1;
            t->inline_vtx = 0;
            t->have_idx = 0;
        } else if (t->in_begin) {
            draw_end(t, out);
            t->in_begin = 0;
        }
        return;
    }
    if (method >= M_ARRAY_OFFSET && method < M_ARRAY_OFFSET + 4u * NV2A_PIPE_ATTRS) {
        uint32_t i = (method - M_ARRAY_OFFSET) / 4u;
        if (t->attr_off[i] != param)
            t->span_on[i] = 0;
        t->attr_off[i] = param;
        return;
    }
    if (method >= M_ARRAY_FORMAT && method < M_ARRAY_FORMAT + 4u * NV2A_PIPE_ATTRS) {
        uint32_t i = (method - M_ARRAY_FORMAT) / 4u;
        if (t->attr_fmt[i] != param)
            t->span_on[i] = 0;
        t->attr_fmt[i] = param;
        return;
    }
    if (method >= M_TEXTURE && method < M_TEXTURE + 0x40u * NV2A_PIPE_STAGES) {
        uint32_t n = (method - M_TEXTURE) / 0x40u, r = ((method - M_TEXTURE) & 0x3Fu) / 4u;
        t->tex[n][r] = param;
        t->tex_set[n][r] = 1;
        t->tex_dirty[n] = 1;
        return;
    }
    if (method == M_SHADER_PROGRAM) {
        int n;
        t->shader_prog = param;
        t->shader_set = 1;
        for (n = 0; n < NV2A_PIPE_STAGES; n++)
            t->tex_dirty[n] = 1;
    }
}
