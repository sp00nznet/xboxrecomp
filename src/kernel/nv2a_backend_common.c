/**
 * NV2A state logic shared by the pushbuffer backends: the out-of-line half
 * of nv2a_backend_common.h. No OS or graphics headers.
 */
#include "nv2a_backend_common.h"
#include "nv2a_tex_pack.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

uint32_t nv2a_tex_extent(uint32_t fmt, uint32_t w, uint32_t h,
                         uint32_t pitch, uint32_t levels)
{
    uint32_t bb = d3d8_format_dxt_block_bytes(fmt), tb, l, n = 0;
    if (bb || d3d8_format_is_swizzled(fmt)) {
        tb = bb ? 0 : nv2a_tex_texel_bytes(nv2a_tex_linear_twin(fmt));
        if (!bb && !tb)
            return 0;
        for (l = 0; l < levels; l++) {
            n += bb ? ((w + 3u) / 4u) * ((h + 3u) / 4u) * bb : w * h * tb;
            w = w > 1 ? w / 2 : 1;
            h = h > 1 ? h / 2 : 1;
        }
        return n;
    }
    tb = nv2a_tex_texel_bytes(fmt);
    if (!tb || !pitch)
        return 0;
    return pitch * (h - 1u) + w * tb;
}

uint32_t nv2a_tex_face_stride(uint32_t fmt, uint32_t w, uint32_t h,
                              uint32_t pitch, uint32_t levels)
{
    uint32_t n = nv2a_tex_size_from_format(fmt)
               ? nv2a_tex_extent(fmt, w, h, pitch, levels ? levels : 1u)
               : pitch * h;
    return (n + 127u) & ~127u;
}

uint64_t nv2a_tex_hash(const uint8_t *p, uint32_t n, uint64_t h)
{
    uint64_t l[4] = { h, h ^ 1u, h ^ 2u, h ^ 3u };
    uint32_t i;
    for (i = 0; i + 32 <= n; i += 32) {
        uint64_t w[4];
        memcpy(w, p + i, 32);
        l[0] = (l[0] ^ w[0]) * 0x100000001B3ull;
        l[1] = (l[1] ^ w[1]) * 0x100000001B3ull;
        l[2] = (l[2] ^ w[2]) * 0x100000001B3ull;
        l[3] = (l[3] ^ w[3]) * 0x100000001B3ull;
    }
    for (; i < n; i++)
        l[0] = (l[0] ^ p[i]) * 0x100000001B3ull;
    return (l[0] ^ (l[1] << 1) ^ (l[2] << 2) ^ (l[3] << 3)) * 0x100000001B3ull;
}

static _Atomic uint64_t s_rt_hashes, s_rt_hash_bytes, s_rt_hash_ns;
/* Set by nv2a_pb_cost_init with RECOMP_TRACE=pb_cost. A flag here rather
 * than nv2a_pb_cost_on: the tests that link this file alone have no
 * nv2a_pb_cost.c. Off, a hash reads no clock; only the count (tests) moves. */
int nv2a_rt_own_cost_on;
/* Set by nv2a_census_init with RECOMP_TRACE=pb_census; a pointer for the
 * same reason (no nv2a_census.c in those tests). */
void (*nv2a_occ_census)(uint32_t count);

static uint64_t rt_own_now_ns(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t rt_own_hash(const uint8_t *mem, uint32_t addr, uint32_t pitch, uint32_t h)
{
    /* The end of the window addr lies in; an address in neither (a test's
     * own surface) is read as the seed and a write-back would read it. */
    uint64_t top = addr >= NV2A_RT_CONTIG_BASE
                       ? (uint64_t)NV2A_RT_CONTIG_BASE + NV2A_RT_CONTIG_SIZE
                 : addr < NV2A_RT_WINDOW ? NV2A_RT_WINDOW : 0x100000000ull;
    uint64_t n = (uint64_t)pitch * h, t0, r;
    if (n > top - addr)
        n = top - addr;
    atomic_fetch_add_explicit(&s_rt_hashes, 1, memory_order_relaxed);
    if (!nv2a_rt_own_cost_on)
        return nv2a_tex_hash(mem + addr, (uint32_t)n, NV2A_TEX_HASH_SEED);
    t0 = rt_own_now_ns();
    r = nv2a_tex_hash(mem + addr, (uint32_t)n, NV2A_TEX_HASH_SEED);
    atomic_fetch_add_explicit(&s_rt_hash_bytes, n, memory_order_relaxed);
    atomic_fetch_add_explicit(&s_rt_hash_ns, rt_own_now_ns() - t0, memory_order_relaxed);
    return r;
}

void nv2a_rt_own_reset(struct nv2a_rt_own *o, const uint8_t *mem, uint32_t addr,
                       uint32_t pitch, uint32_t h, uint32_t flip)
{
    o->mem_hash = rt_own_hash(mem, addr, pitch, h);
    /* Knowledge of this instant, not a check for the flip: a title write
     * later in the same flip (a CPU fill before its next draw) must still
     * be seen by the next check. */
    o->checked_flip = flip - 1u;
}

int nv2a_rt_own_stale(struct nv2a_rt_own *o, const uint8_t *mem, uint32_t addr,
                      uint32_t pitch, uint32_t h, uint32_t flip)
{
    if (o->draw_flip == flip || o->checked_flip == flip)
        return 0;
    o->checked_flip = flip;
    return rt_own_hash(mem, addr, pitch, h) != o->mem_hash;
}

uint64_t nv2a_rt_own_hashes(void)
{
    return atomic_load_explicit(&s_rt_hashes, memory_order_relaxed);
}

uint64_t nv2a_rt_own_hash_bytes(void)
{
    return atomic_load_explicit(&s_rt_hash_bytes, memory_order_relaxed);
}

uint64_t nv2a_rt_own_hash_ns(void)
{
    return atomic_load_explicit(&s_rt_hash_ns, memory_order_relaxed);
}

size_t nv2a_tex_texels(uint32_t w, uint32_t h, uint32_t levels)
{
    size_t n = 0;
    uint32_t l;
    for (l = 0; l < levels; l++)
        n += (size_t)nv2a_tex_level_dim(w, l) * nv2a_tex_level_dim(h, l);
    return n;
}

uint32_t nv2a_tex_decode_level(const uint8_t *mem, uint32_t fmt, uint32_t w,
                               uint32_t h, const uint32_t *pal,
                               uint32_t pal_len, uint32_t *out)
{
    uint32_t x, y, bb = d3d8_format_dxt_block_bytes(fmt);
    if (bb) {
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                uint32_t argb = 0;
                d3d8_dxt_decode_texel(mem, fmt, x, y, w, &argb);
                out[(size_t)y * w + x] = argb;
            }
        return ((w + 3u) / 4u) * ((h + 3u) / 4u) * bb;
    } else {
        uint32_t mx, my, lin = nv2a_tex_linear_twin(fmt);
        xbox_swizzle_masks(w, h, &mx, &my);
        for (y = 0; y < h; y++) {
            uint32_t oy = swizzle_deposit(y, my);
            for (x = 0; x < w; x++) {
                uint32_t argb = 0;
                nv2a_tex_decode_texel(lin, mem, swizzle_deposit(x, mx) | oy,
                                      pal, pal_len, &argb);
                out[(size_t)y * w + x] = argb;
            }
        }
        return w * h * nv2a_tex_texel_bytes(lin);
    }
}

void nv2a_tex_decode(const uint8_t *mem, uint32_t fmt, uint32_t w, uint32_t h,
                     uint32_t pitch, uint32_t levels, const uint32_t *pal,
                     uint32_t pal_len, uint32_t *out)
{
    uint32_t x, y, l;
    if (nv2a_tex_size_from_format(fmt)) {
        for (l = 0; l < levels; l++) {
            uint32_t lw = nv2a_tex_level_dim(w, l), lh = nv2a_tex_level_dim(h, l);
            mem += nv2a_tex_decode_level(mem, fmt, lw, lh, pal, pal_len, out);
            out += (size_t)lw * lh;
        }
        return;
    }
    for (y = 0; y < h; y++) {
        const uint8_t *row = mem + (size_t)y * pitch;
        for (x = 0; x < w; x++) {
            uint32_t argb = 0;
            nv2a_tex_decode_texel(fmt, row, x, pal, pal_len, &argb);
            out[(size_t)y * w + x] = argb;
        }
    }
}

void nv2a_stage_decode(int n, const uint32_t *r, const uint8_t *set,
                       int shader_set, uint32_t shader_prog,
                       nv2a_dma_resolve_fn resolve, unsigned flags,
                       struct nv2a_stage *t)
{
    uint32_t fmt = r[0x04 / 4], ctl0 = r[0x0C / 4];
    int on = (ctl0 >> 30) & 1, mode, from_fmt;

    memset(t, 0, sizeof *t);
    t->offset = r[0] ? resolve(r[0]) : 0;
    t->color = (fmt >> 8) & 0xFF;
    from_fmt = nv2a_tex_size_from_format(t->color);
    if (from_fmt) {
        t->width  = 1u << ((fmt >> 20) & 0xF);
        t->height = 1u << ((fmt >> 24) & 0xF);
    } else {
        t->width  = r[0x1C / 4] >> 16;
        t->height = r[0x1C / 4] & 0xFFFF;
    }
    /* CONTROL1's pitch means nothing to a swizzled or DXT texture, and
     * left in a cache key a stale one splits it in two. */
    t->pitch  = (from_fmt && (flags & NV2A_STAGE_PITCH_LINEAR))
              ? 0 : r[0x10 / 4] >> 16;
    t->addr_u =  r[0x08 / 4]       & 0xF;
    t->addr_v = (r[0x08 / 4] >> 8) & 0xF;
    /* BORDER reads SET_TEXTURE_BORDER_COLOR (0x1B24) when FORMAT's
     * BORDER_SOURCE (bit 3) says so, as xemu does: Burnout 3 samples its
     * full-screen passes that way on stages 0-3, border 0x00000000, so the
     * taps past the edge are transparent black, not the edge texel. With the
     * texture as the source the border texels would come from the image;
     * that stays a clamp to edge, an approximation no title of ours needs. */
    if (!((fmt >> 3) & 1u)) {
        if (t->addr_u == NV2A_ADDR_BORDER) t->addr_u = 3;
        if (t->addr_v == NV2A_ADDR_BORDER) t->addr_v = 3;
    }
    t->border = r[0x24 / 4];
    t->filter = r[0x14 / 4];
    t->cube = (int)((fmt >> 2) & 1u);
    t->dims = (fmt >> 4) & 0xFu;
    t->fmt_levels = (fmt >> 16) & 0xFu;
    if (!t->fmt_levels)
        t->fmt_levels = 1;
    /* P8: SET_TEXTURE_PALETTE (0x1B20). */
    if (t->color == NV2A_TEX_P8)
        nv2a_tex_palette_decode(r[0x20 / 4], resolve, &t->palette, &t->pal_len);
    t->levels = 1;
    if (from_fmt && (flags & NV2A_STAGE_MIPS)) {
        /* As xemu's pgraph_get_texture_shape: the format's count, no more
         * than MAX_LOD_CLAMP + 1, none smaller than 1x1. The clamps are
         * whole levels (xemu reads the 12-bit fields as is). */
        uint32_t lu = (fmt >> 20) & 0xF, lv = (fmt >> 24) & 0xF;
        uint32_t lmax = (ctl0 >> 6) & 0xFFF, lmin = (ctl0 >> 18) & 0xFFF;
        uint32_t lv_n = (fmt >> 16) & 0xF;
        if (lv_n > lmax + 1u) lv_n = lmax + 1u;
        if (lv_n > (lu > lv ? lu : lv) + 1u) lv_n = (lu > lv ? lu : lv) + 1u;
        t->levels = lv_n ? lv_n : 1u;
        t->lod_min = lmin < t->levels - 1u ? lmin : t->levels - 1u;
        t->lod_max = lmax < t->levels - 1u ? lmax : t->levels - 1u;
    }
    t->valid = t->offset && t->width && t->height
            && (from_fmt || t->pitch)
            && (!(flags & NV2A_STAGE_P8_PALETTE)
                || t->color != NV2A_TEX_P8 || t->palette);
    if (n == 0 && !set[0x0C / 4])
        on = 1;                         /* never configured: counts as on */
    if (shader_set)
        mode = (int)((shader_prog >> (5 * n)) & 0x1F);
    else
        mode = n == 0 ? 1 : 0;
    t->raw_mode = mode;
    t->on = on;
    memcpy(t->bump, &r[0x28 / 4], sizeof t->bump);
    memcpy(&t->bump_scale, &r[0x38 / 4], 4);
    memcpy(&t->bump_offset, &r[0x3C / 4], 4);
    /* PASSTHRU and CLIPPLANE have no texture to be valid: they stay. The
     * GPU backends bind CLIPPLANE as 0 (no texture) and kill its pixels from
     * nv2a_ps_consts.clip_mode instead. */
    if (mode != 4 && mode != 5 && (!on || !t->valid))
        mode = 0;
    t->mode = mode;
}

uint32_t nv2a_prim_to_list(uint32_t prim, const uint16_t *v, uint32_t n,
                           uint32_t base, uint32_t *out,
                           enum nv2a_topology *topo)
{
    uint32_t k = 0, i;

#define PUT(x) (out[k++] = (uint32_t)(x) - base)
    switch (prim) {
    case NV_PRIM_POINTS:
        *topo = NV2A_TOPO_POINTS;
        for (i = 0; i < n; i++) PUT(v[i]);
        break;
    case NV_PRIM_LINES:
        *topo = NV2A_TOPO_LINES;
        for (i = 0; i + 1 < n; i += 2) { PUT(v[i]); PUT(v[i + 1]); }
        break;
    case NV_PRIM_LINE_LOOP:
    case NV_PRIM_LINE_STRIP:
        *topo = NV2A_TOPO_LINES;
        for (i = 0; i + 1 < n; i++) { PUT(v[i]); PUT(v[i + 1]); }
        if (prim == NV_PRIM_LINE_LOOP && n > 2) { PUT(v[n - 1]); PUT(v[0]); }
        break;
    case NV_PRIM_TRIANGLES:
        *topo = NV2A_TOPO_TRIANGLES;
        for (i = 0; i + 2 < n; i += 3) { PUT(v[i]); PUT(v[i + 1]); PUT(v[i + 2]); }
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        *topo = NV2A_TOPO_TRIANGLES;
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) { PUT(v[i + 1]); PUT(v[i]); PUT(v[i + 2]); }
            else       { PUT(v[i]); PUT(v[i + 1]); PUT(v[i + 2]); }
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        *topo = NV2A_TOPO_TRIANGLES;
        for (i = 1; i + 1 < n; i++) { PUT(v[0]); PUT(v[i]); PUT(v[i + 1]); }
        break;
    case NV_PRIM_QUADS:
        *topo = NV2A_TOPO_TRIANGLES;
        for (i = 0; i + 3 < n; i += 4) {
            PUT(v[i]); PUT(v[i + 1]); PUT(v[i + 2]);
            PUT(v[i]); PUT(v[i + 2]); PUT(v[i + 3]);
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        *topo = NV2A_TOPO_TRIANGLES;
        for (i = 0; i + 3 < n; i += 2) {
            PUT(v[i]); PUT(v[i + 1]); PUT(v[i + 3]);
            PUT(v[i]); PUT(v[i + 3]); PUT(v[i + 2]);
        }
        break;
    default:
        *topo = NV2A_TOPO_NONE;
        return 0;
    }
#undef PUT
    return k;
}

int nv2a_merge_joinable(uint32_t prim, uint32_t n)
{
    return prim >= NV_PRIM_TRIANGLES && prim <= NV_PRIM_POLYGON
        && n >= 3 && n <= NV2A_MERGE_BATCH_MAX;
}

/* Append batch v's triangles to out at *at, room permitting; with flip,
 * each wound the other way by swapping its first two vertices. No backend
 * does flat shading today, so which vertex leads does not matter; flat
 * shading would need the provoking vertex (D3D8's is the first) kept here
 * and in nv2a_prim_to_list's odd strip triangles, which swap the same way. */
static int merge_put(uint16_t *out, uint32_t *at, uint32_t prim, const uint16_t *v, uint32_t n,
                     int flip)
{
    uint32_t tmp[NV2A_MERGE_BATCH_MAX * 3u], k, i;
    enum nv2a_topology topo;

    k = nv2a_prim_to_list(prim, v, n, 0, tmp, &topo);
    if (*at + k > NV2A_MERGE_LIST_MAX)
        return 0;
    for (i = 0; i < k; i++)
        out[*at + i] = (uint16_t)tmp[i];
    if (flip)
        for (i = 0; i + 2 < k; i += 3) {
            out[*at + i] = (uint16_t)tmp[i + 1];
            out[*at + i + 1] = (uint16_t)tmp[i];
        }
    *at += k;
    return 1;
}

int nv2a_merge_add(struct nv2a_merge *m, uint32_t prim, const uint16_t *v, uint32_t n,
                   int flip)
{
    uint16_t lo = v[0], hi = v[0];
    uint32_t i, at;

    for (i = 1; i < n; i++) {
        if (v[i] < lo) lo = v[i];
        if (v[i] > hi) hi = v[i];
    }
    if (!m->batches) {
        m->prim = prim;
        m->batches = 1;
        m->verts = n;
        m->raw_n = n;
        memcpy(m->raw, v, n * sizeof *v);
        m->n = 0;
        m->lo = lo;
        m->hi = hi;
        return 1;
    }
    if (prim != m->prim)
        return 0;
    if (lo > m->lo) lo = m->lo;
    if (hi < m->hi) hi = m->hi;
    if ((uint32_t)(hi - lo) >= NV2A_MERGE_SPAN_MAX)
        return 0;
    at = 0;
    if (m->batches == 1 && !merge_put(m->list, &at, prim, m->raw, m->raw_n, 0))
        return 0;
    if (m->batches > 1)
        at = m->n;
    if (!merge_put(m->list, &at, prim, v, n, flip))
        return 0;
    m->n = at;
    m->batches++;
    m->verts += n;
    m->lo = lo;
    m->hi = hi;
    return 1;
}

uint32_t nv2a_vsh_program_hash(const struct nv2a_pb_vsh *v, uint32_t *len)
{
    uint32_t h = 2166136261u, n = 0, pc, k;
    for (pc = v->start; pc < NV2A_VSH_SLOTS; pc++) {
        for (k = 0; k < 4; k++)
            h = (h ^ v->prog[pc][k]) * 16777619u;
        n++;
        if (v->prog[pc][3] & 1u)        /* FINAL */
            break;
    }
    if (len)
        *len = n;
    return h;
}

int nv2a_blend_constant(int enable, uint32_t sfactor, uint32_t dfactor,
                        uint32_t color, float bf[4], int *mixed)
{
    uint32_t s = nv2a_blend_from_gl(sfactor), d = nv2a_blend_from_gl(dfactor);
    int col = s == NV2A_BF_CONST_COLOR || s == NV2A_BF_INV_CONST_COLOR
           || d == NV2A_BF_CONST_COLOR || d == NV2A_BF_INV_CONST_COLOR;
    int alp = s == NV2A_BF_CONST_ALPHA || s == NV2A_BF_INV_CONST_ALPHA
           || d == NV2A_BF_CONST_ALPHA || d == NV2A_BF_INV_CONST_ALPHA;

    *mixed = 0;
    if (!enable || (!col && !alp)) {
        bf[0] = bf[1] = bf[2] = bf[3] = 1.0f;
        return 0;
    }
    bf[3] = (float)(color >> 24) / 255.0f;
    *mixed = col && alp;
    if (col) {
        bf[0] = (float)((color >> 16) & 0xFF) / 255.0f;
        bf[1] = (float)((color >>  8) & 0xFF) / 255.0f;
        bf[2] = (float)( color        & 0xFF) / 255.0f;
    } else {
        bf[0] = bf[1] = bf[2] = bf[3];
    }
    return 1;
}

float nv2a_uv_snap(const struct nv2a_stage *t, unsigned n, int flat2d)
{
    if (n <= 1 || !t->mode || t->mode == 4
            || !(nv2a_tex_filter_linear(t->filter, 0)
                 || nv2a_tex_filter_linear(t->filter, 1)))
        return 0.0f;
    if (flat2d)
        return -(float)n;
    return nv2a_tex_size_from_format(t->color) ? 0.0f : (float)n;
}

void nv2a_ps_consts_snap(struct nv2a_ps_consts *pc, const struct nv2a_stage st[4],
                         unsigned keep, unsigned n, int flat2d)
{
    int k;

    for (k = 0; k < 4; k++)
        if (!(keep >> k & 1u))
            pc->tex_scale[k][2] = nv2a_uv_snap(&st[k], n, flat2d);
}

void nv2a_ps_consts_fill(const struct nv2a_pb_vsh *v,
                         const struct nv2a_stage st[4],
                         struct nv2a_ps_consts *pc, unsigned scale)
{
    int n;

    memset(pc, 0, sizeof *pc);
    for (n = 0; n < 4; n++) {
        const struct nv2a_stage *t = &st[n];
        int scaled = nv2a_tex_size_from_format(t->color);
        pc->tex_mode[n] = (uint32_t)t->mode;
        pc->tex_scale[n][0] = scaled || !t->width ? 1.0f : 1.0f / (float)t->width;
        pc->tex_scale[n][1] = scaled || !t->height ? 1.0f : 1.0f / (float)t->height;
        pc->tex_scale[n][2] = nv2a_uv_snap(t, scale, 0);
        memcpy(pc->bump[n], t->bump, sizeof pc->bump[n]);
        pc->bumpls[n][0] = t->bump_scale;
        pc->bumpls[n][1] = t->bump_offset;
        /* raw_mode, not mode: the backends bind a CLIPPLANE stage as 0. */
        if (t->raw_mode == 5)
            pc->clip_mode[n] = 0x10u | ((v->clip_plane_mode >> (4 * n)) & 0xFu);
    }
    for (n = 0; n < 8; n++) {
        nv2a_argb_to_float4(v->rc_f0[n], pc->c0[n]);
        nv2a_argb_to_float4(v->rc_f1[n], pc->c1[n]);
    }
    nv2a_argb_to_float4(v->rc_sf[0], pc->fc0);
    nv2a_argb_to_float4(v->rc_sf[1], pc->fc1);
    nv2a_argb_to_float4(v->fog_color, pc->fog_color);
    {   /* the CPU path reads the fog colour register as RGBA, alpha 1 */
        float t = pc->fog_color[0];
        pc->fog_color[0] = pc->fog_color[2];
        pc->fog_color[2] = t;
        pc->fog_color[3] = 1.0f;
    }
    pc->alpha_ref = (float)v->atest_ref / 255.0f;
    pc->alpha_test_enable = v->atest_enable ? 1u : 0u;
    pc->alpha_func = nv2a_cmp_from_gl(v->atest_func) + 1;
}

void nv2a_ps_consts_rt(struct nv2a_ps_consts *pc, int n,
                       const struct nv2a_stage *t, uint32_t w, uint32_t h)
{
    if (!nv2a_tex_size_from_format(t->color)) {
        pc->tex_scale[n][0] = 1.0f / (float)w;
        pc->tex_scale[n][1] = 1.0f / (float)h;
    } else if (t->width && t->height) {
        /* Normalised coordinates span the texture's own size, of which the
         * target holds the top-left w x h. A swizzled surface is a power of
         * two drawn under a smaller clip: Shadow the Hedgehog draws its
         * 512x512 scene surface under a 512x384 clip and reads it back as a
         * 512x512 texture, v 0..0.75 for the frame. Spread over the target,
         * v 0.75 read row 288 and its heat haze showed a shifted, stretched
         * copy of the scene in a hard-edged box.
         * The same rule reads a target grown by a larger clip of its
         * surface (surface()) at its top-left, where the texture's texels
         * are. A texture larger than the target reads past its edge from
         * w/tw on; the host sampler's WRAP or MIRROR then repeats at the
         * target's edge, not at 1.0, but both readings land on memory the
         * clip never drew. */
        pc->tex_scale[n][0] = (float)t->width / (float)w;
        pc->tex_scale[n][1] = (float)t->height / (float)h;
    }
    pc->tex_scale[n][2] = 0.0f;
}

void nv2a_vp_consts_fill(const struct nv2a_pb_vsh *v, uint32_t surface_format,
                         uint32_t w, uint32_t h, uint32_t pad,
                         struct nv2a_vp_consts *o)
{
    uint32_t func, abs_, edge_one;
    float pw = (float)(w + 2u * pad);

    o->c[0] = 2.0f / pw;
    o->c[1] = -2.0f / (float)h;
    o->c[2] = 1.0f / nv2a_zmax(surface_format);
    o->c[3] = 0.0f;
    o->c[4] = -(float)w / pw;
    o->c[5] = 1.0f;
    o->c[6] = 0.0f;
    o->c[7] = 0.0f;
    /* Fog and specular, as the CPU path's vsh_fog_factor and vsh_transform
     * apply them (xemu vsh.c). */
    o->c[8] = v->fog_param[0];
    o->c[9] = v->fog_param[1];
    o->c[10] = v->fog_param[2];
    o->c[11] = 0.0f;
    memset(o->u, 0, sizeof o->u);
    if (nv2a_fog_mode(v->fog_mode, &func, &abs_, &edge_one)) {
        o->u[1] = func;
        o->u[2] = abs_;
        o->u[3] = edge_one;
        o->u[0] = v->fog_enable ? 1u : 0u;
    }
    o->u[4] = v->spec_enable ? 1u : 0u;
    o->u[5] = (v->light_ctl >> 17) & 1u;
    /* Depth test off: no far-plane clip (see the vertex program epilogue).
     * Test Drive: Eve of Destruction's 2D passes write z = 2^24 - 1 on a
     * Z16 surface (zmax 65535) with the depth test off; the NV2A draws
     * them, a far clip at zmax dropped every one and its Metal frames were
     * black. */
    o->u[6] = v->depth_enable ? 0u : 1u;
}

void nv2a_depth_bias(const struct nv2a_pb_vsh *v, uint32_t prim, uint32_t surface_format,
                     unsigned scale, float *bias, float *slope)
{
    *bias = 0.0f;
    *slope = 0.0f;
    if (!nv2a_poly_offset_on(v, prim))
        return;
    *bias = v->poly_bias * (16777216.0f / nv2a_zmax(surface_format));
    *slope = v->poly_factor * (float)(scale ? scale : 1u);
    {
        /* One line per run: says whether a title uses the offset at all,
         * which a stock-identical run (BLiNX 2's goldens) should not. */
        static int logged;
        if (!logged) {
            logged = 1;
            fprintf(stderr, "[NV2A] polygon offset: first batch (factor %g, units %g, prim %u)\n",
                    (double)v->poly_factor, (double)v->poly_bias, (unsigned)prim);
        }
    }
}

void nv2a_wdepth_consts_fill(const struct nv2a_pb_vsh *v, uint32_t prim,
                             uint32_t surface_format, unsigned scale,
                             struct nv2a_wdepth_consts *o)
{
    float zmax = nv2a_zmax(surface_format);

    memset(o, 0, sizeof *o);
    /* In W mode the offset is in w units, the stored value before the
     * divide by zmax (xemu psh.c: zvalue += depthOffset). */
    if (nv2a_poly_offset_on(v, prim)) {
        o->w0[0] = v->poly_bias;
        o->w0[1] = v->poly_factor * (float)(scale ? scale : 1u);
    }
    o->w0[2] = (v->clip_set & 1) ? v->clip_min : 0.0f;
    o->w0[3] = (v->clip_set & 2) ? v->clip_max : zmax;
    o->w1[0] = 1.0f / zmax;
    o->w1[1] = ((v->zminmax_ctl >> 4) & 0xFu) == 0u ? 1.0f : 0.0f;
    {
        static int logged;   /* one line per run, as nv2a_depth_bias */
        if (!logged) {
            logged = 1;
            fprintf(stderr, "[NV2A] W-buffer: first batch (clip %g..%g, %s, zmax %g)\n",
                    (double)o->w0[2], (double)o->w0[3], o->w1[1] != 0.0f ? "cull" : "clamp",
                    (double)zmax);
        }
    }
}

uint32_t (*volatile nv2a_report_hook)(uint32_t va, uint32_t count);
static atomic_int s_report_force_on;
static atomic_uint s_report_force_val;

void nv2a_report_force(int on, uint32_t value)
{
    atomic_store_explicit(&s_report_force_val, value, memory_order_relaxed);
    atomic_store_explicit(&s_report_force_on, on ? 1 : 0, memory_order_release);
}

int nv2a_report_forced(uint32_t *v)
{
    if (!atomic_load_explicit(&s_report_force_on, memory_order_acquire))
        return 0;
    *v = atomic_load_explicit(&s_report_force_val, memory_order_relaxed);
    return 1;
}

void nv2a_report_write(uint8_t *mem, uint32_t va, uint32_t count)
{
    volatile uint32_t *r = (volatile uint32_t *)(mem + va);
    uint32_t (*hook)(uint32_t, uint32_t) = nv2a_report_hook;
    if (hook)
        count = hook(va, count);
    r[0] = 0;                              /* timestamp */
    r[1] = 0;
    r[2] = count;
    /* status: done, as a release store, so the count (and the rest of the
     * report) is visible before it on any host, arm64 included. */
    atomic_store_explicit((_Atomic uint32_t *)(mem + va + 12), 0u,
                          memory_order_release);
}

void nv2a_report_set_pending(uint8_t *mem, uint32_t va)
{
    ((volatile uint32_t *)(mem + va))[3] = 0xFFFFFFFFu;
}

void nv2a_occ_init(struct nv2a_occ *o, const struct nv2a_occ_ops *ops,
                   uint8_t *mem)
{
    memset(o, 0, sizeof *o);
    o->ops = ops;
    o->mem = mem;
    o->scale = nv2a_host_render_scale();
    o->settle_us = NV2A_OCC_SETTLE_US;
    o->exact_us = NV2A_OCC_EXACT_US;
}

static void occ_put_all(struct nv2a_occ *o, struct nv2a_occ_report *p)
{
    int i;
    for (i = 0; i < p->n; i++)
        o->ops->put(o->ops->ctx, p->q[i]);
    p->n = 0;
}

void nv2a_occ_set_scale(struct nv2a_occ *o, unsigned scale)
{
    int i;
    for (i = 0; i < o->nret; i++)
        occ_put_all(o, &o->retired[i]);
    o->ret_drop += (uint64_t)o->nret;
    o->nret = 0;
    o->scale = scale;
    o->target = 0;
    if (o->settle_auto)
        o->settle_us = nv2a_occ_settle_for_scale(o->settle_base, scale);
}

void nv2a_occ_set_delay(struct nv2a_occ *o, uint64_t us)
{
    o->delay_us = us;
}

void nv2a_occ_set_settle(struct nv2a_occ *o, uint64_t us)
{
    o->settle_us = us;
    o->settle_auto = 0;
}

uint64_t nv2a_occ_settle_for_scale(uint64_t base, unsigned scale)
{
    uint64_t us;
    uint64_t cap = base > NV2A_OCC_SETTLE_US_MAX ? base : NV2A_OCC_SETTLE_US_MAX;
    if (scale <= 1)
        return base;
    us = base * scale;
    return us > cap ? cap : us;
}

void nv2a_occ_set_settle_auto(struct nv2a_occ *o, uint64_t base)
{
    o->settle_base = base;
    o->settle_auto = 1;
    o->settle_us = nv2a_occ_settle_for_scale(base, o->scale);
}

void nv2a_occ_set_trace(struct nv2a_occ *o, int on)
{
    o->trace = on;
}

void nv2a_occ_set_spin(struct nv2a_occ *o, int on)
{
    o->spin = on;
}

void nv2a_occ_set_boolean(struct nv2a_occ *o, int on)
{
    o->boolean = on;
}

void nv2a_occ_set_exact(struct nv2a_occ *o, int on)
{
    o->exact = on;
}

void nv2a_occ_set_pace(struct nv2a_occ *o, const char *det_pace)
{
    o->exact_us = det_pace && strcmp(det_pace, "net") == 0 ? NV2A_OCC_NET_EXACT_US
                                                           : NV2A_OCC_EXACT_US;
}

int nv2a_occ_boolean_pick(const char *value, int det)
{
    if (!value)
        return det != 0;
    return strcmp(value, "0") != 0 && strcmp(value, "off") != 0;
}

uint32_t nv2a_occ_scale_count(uint64_t samples, unsigned scale)
{
    if (scale > 1 && samples) {
        uint64_t d = (uint64_t)scale * scale;
        /* Rounded to nearest; a few samples of a sliver still mean
         * "visible", so a non-zero count never rounds to 0. */
        samples = (samples + d / 2) / d;
        if (!samples)
            samples = 1;
    }
    return samples > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)samples;
}

static void occ_begin(struct nv2a_occ *o)
{
    void *q;
    if (o->open)
        return;
    if (o->nseg >= NV2A_OCC_SEG || !(q = o->ops->get(o->ops->ctx))) {
        o->ovf = 1;
        return;
    }
    o->ops->begin(o->ops->ctx, q);
    o->seg_n[o->nseg] = o->target ? o->target : o->scale;
    o->seg[o->nseg++] = q;
    o->open = 1;
}

static void occ_end(struct nv2a_occ *o)
{
    if (!o->open)
        return;
    o->ops->end(o->ops->ctx, o->seg[o->nseg - 1]);
    o->open = 0;
}

void nv2a_occ_target_scale(struct nv2a_occ *o, unsigned n)
{
    o->target = n;
    /* With every segment taken the split could only end the open one and
     * fail to begin the next, dropping the rest of the report's draws.
     * The open one carries on instead, its later draws divided by the
     * scale it began at: a count off by the ratio beats one of zero. */
    if (o->open && o->nseg < NV2A_OCC_SEG && o->seg_n[o->nseg - 1] != (n ? n : o->scale)) {
        occ_end(o);
        occ_begin(o);
    }
}

int nv2a_occ_can_pause(const struct nv2a_occ *o)
{
    return o->ops && o->open && o->nseg < NV2A_OCC_SEG;
}

/* 1 when every query of the report has its result (summed into *count).
 * delay_us holds a result back as a slow host GPU would. */
static int occ_ready(struct nv2a_occ *o, const struct nv2a_occ_report *p,
                     int flush, uint64_t now, uint32_t *count)
{
    uint64_t sum = 0, guest = 0;
    int i, mixed = 0;
    if (o->delay_us && now - p->t0 < o->delay_us)
        return 0;
    for (i = 0; i < p->n; i++) {
        uint64_t v = 0;
        if (!o->ops->result(o->ops->ctx, p->q[i], flush, &v))
            return 0;
        sum += v;
        guest += nv2a_occ_scale_count(v, p->qn[i]);
        mixed |= p->qn[i] != p->qn[0];
    }
    /* Queries at one scale are summed, then divided (the rounding of one
     * count); a test drawn into targets of two scales, each divided by its
     * own. */
    *count = mixed ? (guest > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)guest)
                   : nv2a_occ_scale_count(sum, p->n ? p->qn[0] : o->scale);
    /* A boolean query (GLES's ANY_SAMPLES_PASSED) or its preview on a
     * counting backend: visible reads as NV2A_OCC_VISIBLE, as a fallback. */
    if (o->boolean && *count)
        *count = NV2A_OCC_VISIBLE;
    return 1;
}

/* A result taken at `now`: its age in the histogram, its count as the
 * address's last unless a newer report's is there already. */
static void occ_result_in(struct nv2a_occ *o, const struct nv2a_occ_report *p,
                          uint64_t now, uint32_t count)
{
    static const uint64_t edge[NV2A_OCC_AGES - 1] = {
        1000, 2000, 4000, 8000, 16000, 33000, 66000
    };
    uint64_t age = now - p->t0;
    struct nv2a_occ_last *l;
    int b, i;

    for (b = 0; b < NV2A_OCC_AGES - 1 && age >= edge[b]; b++)
        ;
    o->age[b]++;
    /* The ordinal's count, unless a later flip's is there already. */
    if (p->ord < NV2A_OCC_ORDS) {
        struct nv2a_occ_ord *d = &o->byord[p->ord];
        if (!d->have || d->flip <= p->flip) {
            d->count = count;
            d->t0 = p->t0;
            d->flip = p->flip;
            d->have = 1;
        }
    }
    for (i = 0; i < o->nlast; i++)
        if (o->last[i].va == p->va) {
            if (o->last[i].t0 <= p->t0) {
                o->last[i].count = count;
                o->last[i].t0 = p->t0;
                o->last[i].flip = p->flip;
            }
            return;
        }
    /* A fixed set of report slots per device (the XDK recycles them), so
     * this is a bound, not a model: the oldest entry goes when full. */
    if (o->nlast < NV2A_OCC_LAST) {
        l = &o->last[o->nlast++];
    } else {
        l = &o->last[o->last_next];
        o->last_next = (o->last_next + 1) % NV2A_OCC_LAST;
    }
    l->va = p->va;
    l->count = count;
    l->t0 = p->t0;
    l->flip = p->flip;
}

static void occ_finish(struct nv2a_occ *o, struct nv2a_occ_report *p,
                       uint32_t count)
{
    nv2a_report_write(o->mem, p->va, count);
    if (nv2a_occ_census)
        nv2a_occ_census(count);
    o->vis += count != 0;
    occ_put_all(o, p);
}

/* The late result of a settled report, written over the settled count only
 * while the slot still holds it with status 0: a title that reset the slot
 * (EndVisibilityTest writes status 0xFFFFFFFF) or read and reused it keeps
 * what it wrote. The compare-and-swap leaves the title's own stores alone. */
static int occ_amend(struct nv2a_occ *o, const struct nv2a_occ_report *p,
                     uint32_t count)
{
    _Atomic uint32_t *c = (_Atomic uint32_t *)(o->mem + p->va + 8);
    _Atomic uint32_t *st = (_Atomic uint32_t *)(o->mem + p->va + 12);
    uint32_t want = p->settled;
    if (atomic_load_explicit(st, memory_order_acquire) != 0)
        return 0;
    return atomic_compare_exchange_strong_explicit(c, &want, count,
                                                   memory_order_release,
                                                   memory_order_relaxed);
}

/* Settled reports: a result refreshes the last count, amends the report
 * (occ_amend) and frees the queries; one never answered within
 * NV2A_OCC_LATE_US is dropped. Never with a flush: nothing waits on these,
 * and every ack pass polls them (a flushing GetData, or a Metal commit, at
 * tens of kHz). */
static void occ_poll_retired(struct nv2a_occ *o, uint64_t now)
{
    int i, j;
    for (i = j = 0; i < o->nret; i++) {
        struct nv2a_occ_report *p = &o->retired[i];
        uint32_t count;
        if (occ_ready(o, p, 0, now, &count)) {
            occ_result_in(o, p, now, count);
            /* Not under a hook: the settled count in memory is the
             * hook's, and a raw late count would land on one peer only. */
            if (p->amend && !nv2a_report_hook && count != p->settled
                    && occ_amend(o, p, count))
                o->amended++;
            occ_put_all(o, p);
        } else if (now - p->t0 > NV2A_OCC_LATE_US) {
            o->ret_drop++;
            occ_put_all(o, p);
        } else {
            o->retired[j++] = *p;
        }
    }
    o->nret = j;
}

void nv2a_occ_poll(struct nv2a_occ *o, int flush)
{
    uint64_t now;
    int i, j;
    if (!o->npend && !o->nret)
        return;
    now = o->ops->now_us(o->ops->ctx);
    for (i = j = 0; i < o->npend; i++) {
        struct nv2a_occ_report *p = &o->pend[i];
        uint32_t count;
        if (p->overflow) {
            occ_finish(o, p, NV2A_OCC_VISIBLE);
        } else if (occ_ready(o, p, flush, now, &count)) {
            occ_result_in(o, p, now, count);
            occ_finish(o, p, count);
        } else if (!o->exact && now - p->t0 > NV2A_OCC_LATE_US) {
            o->late++;
            occ_finish(o, p, NV2A_OCC_VISIBLE);
        } else {
            o->pend[j++] = *p;
        }
    }
    o->npend = j;
    occ_poll_retired(o, now);
}

void nv2a_occ_flip(struct nv2a_occ *o)
{
    o->flips++;
    nv2a_occ_settle(o);
    o->frame_wait_us = 0;
}

static int occ_near(uint32_t a, uint32_t b)
{
    return a != b && (a > b ? a - b : b - a) < NV2A_OCC_NEAR;
}

/* Another report beside pend[i] from the same flip, pending, settled or
 * done: several objects tested at once, not one test rotating. */
static int occ_crowded(const struct nv2a_occ *o, int i)
{
    const struct nv2a_occ_report *p = &o->pend[i];
    int j;

    for (j = 0; j < o->npend; j++)
        if (j != i && occ_near(o->pend[j].va, p->va))
            return 1;
    for (j = 0; j < o->nret; j++)
        if (o->retired[j].flip == p->flip && occ_near(o->retired[j].va, p->va))
            return 1;
    for (j = 0; j < o->nlast; j++)
        if (o->last[j].flip == p->flip && occ_near(o->last[j].va, p->va))
            return 1;
    return 0;
}

uint64_t nv2a_occ_wait_us;
volatile uint32_t nv2a_occ_guesses;

void nv2a_occ_settle(struct nv2a_occ *o)
{
    uint64_t now;
    int i, k;

    if (!o->npend) {
        nv2a_occ_poll(o, 0);
        return;
    }
    nv2a_occ_poll(o, 1);
    /* One budget a frame, not a walk: a title testing a dozen times a frame
     * on a host far behind would otherwise wait a dozen times over. The
     * deterministic mode waits for every result instead (exact). */
    if (o->npend && (o->exact || o->frame_wait_us < o->settle_us)) {
        uint64_t left = o->exact ? o->exact_us : o->settle_us - o->frame_wait_us, w, el;
        uint64_t t = o->ops->now_us(o->ops->ctx);
        while (o->npend && (el = o->ops->now_us(o->ops->ctx) - t) < left) {
            /* Wait on the oldest report's last query: reports end in
             * stream order, so when it is in the others mostly are too,
             * and one poll after the wait takes them. Polling every query
             * in the loop instead cost a flushing GetData each on D3D11. */
            const struct nv2a_occ_report *p = &o->pend[0];
            if (o->ops->wait && !o->spin && p->n && !p->overflow
                    && o->ops->wait(o->ops->ctx, p->q[p->n - 1], left - el) >= 0)
                o->waits++;
            o->settle_polls++;
            nv2a_occ_poll(o, 1);
        }
        w = o->ops->now_us(o->ops->ctx) - t;
        o->frame_wait_us += w;
        o->settle_wait_us += w;
        nv2a_occ_wait_us += w;
    }
    if (!o->npend)
        return;
    if (o->exact) {
        fprintf(stderr, "[OCC] deterministic settle: %d result(s) not in after %u ms;"
                        " settled by guess, so this run is not exact\n",
                o->npend, o->exact_us / 1000u);
        __atomic_add_fetch(&nv2a_occ_guesses, 1u, __ATOMIC_RELAXED);
    }
    now = o->ops->now_us(o->ops->ctx);
    for (i = 0; i < o->npend; i++) {
        struct nv2a_occ_report *p = &o->pend[i];
        uint32_t count = NV2A_OCC_VISIBLE;
        /* have: 1 the address's own last count, 2 a lone test's slot
         * beside, 3 the ordinal's count from the frame before, 0 none. */
        int have = 0, kn = -1, lone = !occ_crowded(o, i);
        /* A last count older than NV2A_OCC_LATE_US belongs to another
         * screen (BLiNX 2's LOAD GAME reuses a slot its boot tested, with
         * count 0 then): no history, visible. */
        for (k = 0; k < o->nlast; k++) {
            if (now - o->last[k].t0 > NV2A_OCC_LATE_US)
                continue;
            if (o->last[k].va == p->va) {
                count = o->last[k].count;
                have = 1;
                break;
            }
            /* No count at va yet: the youngest from a slot beside it.
             * Burnout 3 rotates its one sun test a flip over ten slots, so
             * a GPU a frame behind leaves each slot without a count, and
             * a visible fallback drew the flare rings at full strength.
             * Only for a lone test: beside other tests of its flip it is
             * one object among several. */
            if (lone && occ_near(o->last[k].va, p->va)
                    && (kn < 0 || o->last[k].t0 > o->last[kn].t0))
                kn = k;
        }
        if (!have && kn >= 0) {
            count = o->last[kn].count;
            have = 2;
        }
        /* Still none: what the same ordinal got in the frame before (or
         * the one before that; Quantum Redshift's flares;
         * nv2a_backend_common.h). Older than two flips the index names an
         * unrelated object, and a screen change within NV2A_OCC_LATE_US
         * would hand down its zeros. */
        if (!have && p->ord < NV2A_OCC_ORDS) {
            const struct nv2a_occ_ord *d = &o->byord[p->ord];
            if (d->have && d->flip < p->flip && d->flip + 2 >= p->flip
                    && now - d->t0 <= NV2A_OCC_LATE_US) {
                count = d->count;
                have = 3;
            }
        }
        nv2a_report_write(o->mem, p->va, count);
        if (nv2a_occ_census)
            nv2a_occ_census(count);
        o->vis += count != 0;
        o->settled++;
        if (have == 1)
            o->stale++;
        else if (have == 3)
            o->ordinal++;
        else if (have)
            o->beside++;
        else
            o->first++;
        if (o->trace && o->trace_n < 64) {
            o->trace_n++;
            fprintf(stderr, "[OCC] settle (flip %llu) va 0x%08X ord %u count %u (%s) age %llu us\n",
                    (unsigned long long)o->flips, p->va, p->ord, count,
                    have == 1 ? "stale" : have == 3 ? "ordinal" : have ? "beside" : "first",
                    (unsigned long long)(now - p->t0));
        }
        if (o->nret >= NV2A_OCC_PENDING) {
            o->ret_drop++;
            occ_put_all(o, &o->retired[0]);
            memmove(&o->retired[0], &o->retired[1],
                    (size_t)(--o->nret) * sizeof o->retired[0]);
        }
        p->settled = count;
        p->amend = 1;
        o->retired[o->nret++] = *p;     /* the queries move with it */
        p->n = 0;
    }
    o->npend = 0;
}

void nv2a_occ_summary(const struct nv2a_occ *o, const char *tag)
{
    fprintf(stderr, "%s occ totals: %llu reports, %llu visible, %llu late,"
            " %llu superseded,"
            " settled %llu (stale %llu, ordinal %llu, beside %llu, first %llu),"
            " %llu amended,"
            " %llu retired dropped,"
            " settle wait %llu us (%llu waits, %llu polls),"
            " %llu host-pass pauses\n", tag,
            (unsigned long long)o->reports,
            (unsigned long long)o->vis,
            (unsigned long long)o->late,
            (unsigned long long)o->super,
            (unsigned long long)o->settled,
            (unsigned long long)o->stale,
            (unsigned long long)o->ordinal,
            (unsigned long long)o->beside,
            (unsigned long long)o->first,
            (unsigned long long)o->amended,
            (unsigned long long)o->ret_drop,
            (unsigned long long)o->settle_wait_us,
            (unsigned long long)o->waits,
            (unsigned long long)o->settle_polls,
            (unsigned long long)o->pauses);
    if (o->trace)
        fprintf(stderr, "%s occ result age: <1ms %llu <2 %llu <4 %llu <8 %llu"
                " <16 %llu <33 %llu <66 %llu >=66 %llu\n", tag,
                (unsigned long long)o->age[0], (unsigned long long)o->age[1],
                (unsigned long long)o->age[2], (unsigned long long)o->age[3],
                (unsigned long long)o->age[4], (unsigned long long)o->age[5],
                (unsigned long long)o->age[6], (unsigned long long)o->age[7]);
}

void nv2a_occ_zpass(struct nv2a_occ *o, int enable)
{
    o->en = enable;
    if (enable)
        occ_begin(o);
    else
        occ_end(o);
}

void nv2a_occ_pause(struct nv2a_occ *o)
{
    if (!o->open)
        return;
    occ_end(o);
    o->paused = 1;
    o->pauses++;
}

void nv2a_occ_resume(struct nv2a_occ *o)
{
    if (!o->paused)
        return;
    o->paused = 0;
    if (o->en)
        occ_begin(o);
}

void nv2a_occ_zpass_clear(struct nv2a_occ *o)
{
    int i;
    occ_end(o);
    for (i = 0; i < o->nseg; i++)
        o->ops->put(o->ops->ctx, o->seg[i]);   /* ended; Begin on reuse drops it */
    o->nseg = 0;
    o->ovf = 0;
    if (o->en)
        occ_begin(o);
}

void nv2a_occ_report(struct nv2a_occ *o, uint32_t va, int sync)
{
    struct nv2a_occ_report *p;
    int i;

    occ_end(o);
    /* Supersede a report still pending at this va before any poll: a poll
     * here could finish the old one over the title's reset. Since every walk
     * ends in a settle, this happens within a walk only. */
    for (i = 0; i < o->npend; i++)
        if (o->pend[i].va == va) {
            occ_put_all(o, &o->pend[i]);
            memmove(&o->pend[i], &o->pend[i + 1],
                    (size_t)(o->npend - i - 1) * sizeof o->pend[0]);
            o->npend--;
            o->super++;
            break;              /* at most one: each push supersedes */
        }
    /* The address is the new test's now: an older settled report's late
     * result must not land over it. */
    for (i = 0; i < o->nret; i++)
        if (o->retired[i].va == va)
            o->retired[i].amend = 0;
    nv2a_occ_poll(o, 0);
    if (o->npend >= NV2A_OCC_PENDING)
        nv2a_occ_poll(o, 1);
    if (o->npend >= NV2A_OCC_PENDING) {
        /* Still full: the oldest is answered as visible. */
        o->late++;
        occ_finish(o, &o->pend[0], NV2A_OCC_VISIBLE);
        memmove(&o->pend[0], &o->pend[1],
                (size_t)(--o->npend) * sizeof o->pend[0]);
    }
    /* Pending until done, whatever the title left in the status. */
    nv2a_report_set_pending(o->mem, va);
    p = &o->pend[o->npend++];
    p->va = va;
    p->n = o->nseg;
    p->overflow = o->ovf;
    p->t0 = o->ops->now_us(o->ops->ctx);
    p->flip = o->flips;
    if (o->ord_flip != o->flips) {
        o->ord_flip = o->flips;
        o->ord_next = 0;
    }
    p->ord = o->ord_next++;
    for (i = 0; i < o->nseg; i++) {
        p->q[i] = o->seg[i];
        p->qn[i] = o->seg_n[i];
    }
    /* The report owns them now; a report with no clear before the next one
     * counts from here (the XDK always clears first). */
    o->nseg = 0;
    o->ovf = 0;
    o->reports++;
    if (sync) {
        uint64_t t = o->ops->now_us(o->ops->ctx), now = t;
        uint32_t count;
        while (!occ_ready(o, p, 1, now, &count)
               && (now = o->ops->now_us(o->ops->ctx)) - t < NV2A_OCC_LATE_US)
            ;
        o->sync_us += o->ops->now_us(o->ops->ctx) - t;
        nv2a_occ_poll(o, 1);
    }
    if (o->en)
        occ_begin(o);
}

/* ---- Host options (enhancements) ------------------------------------------ */

static struct nv2a_host_opts s_host_opts;   /* zero: stock */

/* The request queue: one pending struct and mask, guarded by a spinlock (this
 * file has no OS headers, and the critical sections are a struct copy). The
 * flag is what the flip reads, so the stock cost is one atomic load. */
static struct nv2a_host_opts s_req_opts;
static unsigned s_req_mask;
static atomic_flag s_req_lock = ATOMIC_FLAG_INIT;
static atomic_uint s_req_pending;
static atomic_uint s_opts_gen;
/* NV2A_OPT_PACK_FILE: the pack to load at the flip, "" for none, and what
 * the last such load did, both under s_req_lock (the menu reads the one
 * and writes the other from its own thread). */
static char s_req_pack[1024];
static char s_pack_said[160];
static unsigned s_pack_seq;

/* The pack's enable bits from pack_off. A change of what the pack matches
 * bumps nv2a_tex_pack_gen() (in nv2a_tex_pack), which every backend's
 * tex_bind compares: one place, so the backends cannot disagree. */
static void pack_apply_off(unsigned off)
{
    nv2a_tex_pack_set_enabled(!(off & NV2A_PACK_OFF_ALL));
    nv2a_tex_pack_set_kind_enabled(XRTP_KIND_ART, !(off & NV2A_PACK_OFF_ART));
    nv2a_tex_pack_set_kind_enabled(XRTP_KIND_FONT, !(off & NV2A_PACK_OFF_FONT));
    nv2a_tex_pack_set_kind_enabled(XRTP_KIND_TEXT, !(off & NV2A_PACK_OFF_TEXT));
    nv2a_tex_pack_set_kind_enabled(XRTP_KIND_WORLD, !(off & NV2A_PACK_OFF_WORLD));
}

/* The device's largest texture side (nv2a_host_set_max_dim), 0 before a
 * backend sets it; and the render_scale last asked for, which a device
 * limit that arrives later fits again (the log names the player's value). */
static uint32_t s_host_max_dim;
static uint64_t s_host_mem_budget;      /* nv2a_host_set_mem_budget; 0 = none */
static unsigned s_scale_asked;
/* Rows of a target's texture per row of its frame (nv2a_host_set_view_band):
 * 2 with the own view's band below the frame, else 1. */
static atomic_uint s_host_band = 1;
/* The frame the scale is fitted to (nv2a_host_scale_frame): the largest
 * display mode seen, w << 16 | h, 0 before the first; and whether a flip
 * has run, after which targets may exist at the scale in use. */
static atomic_uint s_scale_wh;
static atomic_int s_scale_live;

/* render.scale lowered to what the frame takes on this device
 * (nv2a_host_scale_max), with one line when it is: a target past the GPU's
 * texture limit cannot be made, and the per-target fallback of
 * nv2a_host_size would leave the frame at one scale and its buffers at
 * another. Said again only for another value. */
static void scale_frame(uint32_t *w, uint32_t *h);

static unsigned scale_fit_device(unsigned asked)
{
    static unsigned said_asked, said_used;
    unsigned used, top;

    if (asked <= 1)
        return asked;
    top = nv2a_host_scale_max();
    used = asked > top ? top : asked;
    if (used != asked && (asked != said_asked || used != said_used)) {
        said_asked = asked;
        said_used = used;
        uint32_t w, h, fw;
        scale_frame(&w, &h);
        fw = nv2a_host_window_w(w, h, 1);
        if (nv2a_host_scale_fit(asked, fw, h, nv2a_host_max_dim()) > used)
            fprintf(stderr, "[ENHANCE] render.scale=%u: a %ux%u frame%s at that scale would"
                    " take more than this device's %llu MB for render targets; using %u\n",
                    asked, fw, h,
                    nv2a_host_view_band() > 1u ? " with the own view's band below" : "",
                    (unsigned long long)(s_host_mem_budget >> 20), used);
        else
            fprintf(stderr, "[ENHANCE] render.scale=%u: a %ux%u frame%s at that scale is past"
                    " this GPU's %u-texel texture limit; using %u\n", asked, fw, h,
                    nv2a_host_view_band() > 1u ? " with the own view's band below" : "",
                    nv2a_host_max_dim(), used);
    }
    return used;
}

void nv2a_host_opts_set(const struct nv2a_host_opts *o)
{
    s_host_opts = *o;
    s_scale_asked = o->render_scale;
    s_host_opts.render_scale = scale_fit_device(o->render_scale);
    pack_apply_off(o->pack_off);
}

static void req_lock(void);
static void req_unlock(void);

/* Fit the asked scale again after its top moved (a device limit, a larger
 * display mode). Before the first flip no target exists yet, so the
 * backend making its device takes the new scale as it is. After it, the
 * refit is a request like the menu's, applied at the next flip
 * (nv2a_host_opts_apply): the backends see NV2A_OPT_SCALE and drop every
 * target, depth buffer and depth-only surface made at the old scale
 * (scale_drop) and divide occlusion counts by the new one
 * (nv2a_occ_set_scale), so no buffer of one scale is attached with a
 * target of another. A request the player already has in flight is left
 * as it is: its apply fits it to the same top. */
static void scale_refit(void)
{
    unsigned want = scale_fit_device(s_scale_asked);

    if ((want > 1 ? want : 1) == nv2a_host_render_scale())
        return;
    if (!atomic_load_explicit(&s_scale_live, memory_order_acquire)) {
        s_host_opts.render_scale = want;
        atomic_fetch_add_explicit(&s_opts_gen, 1u, memory_order_release);
        return;
    }
    req_lock();
    if (!(s_req_mask & NV2A_OPT_SCALE)) {
        s_req_opts.render_scale = s_scale_asked;
        s_req_mask |= NV2A_OPT_SCALE;
    }
    req_unlock();
    atomic_store_explicit(&s_req_pending, 1u, memory_order_release);
}

void nv2a_host_set_max_dim(uint32_t max_dim)
{
    s_host_max_dim = max_dim;
    scale_refit();
}

void nv2a_host_set_mem_budget(uint64_t bytes)
{
    s_host_mem_budget = bytes;
    scale_refit();
}

uint64_t nv2a_host_mem_budget(void)
{
    return s_host_mem_budget;
}

uint32_t nv2a_host_max_dim(void)
{
    return s_host_max_dim ? s_host_max_dim : NV2A_HOST_MAX_DIM_DEFAULT;
}

int nv2a_host_scale_live(void)
{
    return atomic_load_explicit(&s_scale_live, memory_order_acquire);
}

static atomic_int s_scale_lock;

void nv2a_host_scale_lock(int on)
{
    atomic_store_explicit(&s_scale_lock, on ? 1 : 0, memory_order_release);
}

unsigned nv2a_host_render_scale_asked(void)
{
    return s_scale_asked;
}

/* The frame the scale is fitted to: the largest display mode the title
 * has set, never below 640x480 (the frame at boot, before a mode). Only
 * ever larger, so the top only comes down: the scale cannot swing between
 * two values with the modes a title alternates, each swing costing every
 * target. */
static void scale_frame(uint32_t *w, uint32_t *h)
{
    uint32_t v = atomic_load_explicit(&s_scale_wh, memory_order_relaxed);
    *w = v >> 16 > 640u ? v >> 16 : 640u;
    *h = (v & 0xFFFFu) > 480u ? v & 0xFFFFu : 480u;
}

void nv2a_host_scale_frame(uint32_t w, uint32_t h)
{
    uint32_t v = atomic_load_explicit(&s_scale_wh, memory_order_relaxed), nw, nh;

    atomic_store_explicit(&s_scale_live, 1, memory_order_release);
    if (!w || !h || w >= 65536u || h >= 65536u)
        return;
    nw = w > v >> 16 ? w : v >> 16;
    nh = h > (v & 0xFFFFu) ? h : v & 0xFFFFu;
    if ((nw << 16 | nh) == v)
        return;
    atomic_store_explicit(&s_scale_wh, nw << 16 | nh, memory_order_relaxed);
    scale_refit();
}

void nv2a_host_set_view_band(unsigned band)
{
    atomic_store_explicit(&s_host_band, band == 2u ? 2u : 1u, memory_order_release);
    /* Armed before the device exists, as today, nv2a_host_set_max_dim
     * fits the scale with the band; a later arm fits it again here. */
    if (s_host_max_dim)
        scale_refit();
}

unsigned nv2a_host_scale_max(void)
{
    uint32_t w, h, fw;
    unsigned n;
    scale_frame(&w, &h);
    fw = nv2a_host_window_w(w, h, 1);
    n = nv2a_host_scale_fit(NV2A_HOST_SCALE_LIMIT, fw, h, nv2a_host_max_dim());
    return nv2a_host_scale_fit_mem(n, fw, h, s_host_mem_budget);
}

void nv2a_host_target_fail(const char *what, uint32_t hw, uint32_t hh, unsigned n)
{
    static unsigned said_n;

    if (n <= 1 || said_n == n)
        return;
    said_n = n;
    fprintf(stderr, "[ENHANCE] render.scale=%u: a %ux%u host %s could not be made (out of"
            " video memory?); what is drawn to it is lost. A lower render.scale fits\n", n,
            hw, hh, what);
}

static void req_lock(void)
{
    while (atomic_flag_test_and_set_explicit(&s_req_lock, memory_order_acquire))
        ;
}

static void req_unlock(void)
{
    atomic_flag_clear_explicit(&s_req_lock, memory_order_release);
}

void nv2a_host_opts_request(const struct nv2a_host_opts *o, unsigned mask)
{
    if (!o || !mask)
        return;
    if ((mask & NV2A_OPT_SCALE) && atomic_load_explicit(&s_scale_lock, memory_order_acquire)) {
        fprintf(stderr, "[ENHANCE] render.scale=%u refused: the online session fixed the"
                " scale when it started\n", o->render_scale);
        mask &= ~NV2A_OPT_SCALE;
        if (!mask)
            return;
    }
    req_lock();
    if (mask & NV2A_OPT_SCALE)
        s_req_opts.render_scale = o->render_scale;
    if (mask & NV2A_OPT_FILTER)
        s_req_opts.present_filter = o->present_filter;
    if (mask & NV2A_OPT_FULLSCREEN)
        s_req_opts.fullscreen = o->fullscreen;
    if (mask & NV2A_OPT_PACK)
        s_req_opts.pack_off = o->pack_off;
    if (mask & NV2A_OPT_ANISO)
        s_req_opts.aniso = o->aniso;
    if (mask & NV2A_OPT_MOVIE)
        s_req_opts.movie_mode = o->movie_mode;
    if (mask & NV2A_OPT_OVERSCAN)
        s_req_opts.overscan = o->overscan;
    if (mask & NV2A_OPT_SNAP2D)
        s_req_opts.snap_2d = o->snap_2d;
    if (mask & NV2A_OPT_DETILE)
        s_req_opts.detile = o->detile;
    s_req_mask |= mask & ~NV2A_OPT_PACK_FILE;
    req_unlock();
    atomic_store_explicit(&s_req_pending, 1u, memory_order_release);
}

void nv2a_host_pack_request(const char *path)
{
    req_lock();
    snprintf(s_req_pack, sizeof s_req_pack, "%s", path ? path : "");
    s_req_mask |= NV2A_OPT_PACK_FILE;
    req_unlock();
    atomic_store_explicit(&s_req_pending, 1u, memory_order_release);
}

unsigned nv2a_host_pack_status(char *out, size_t n)
{
    unsigned seq;
    req_lock();
    seq = s_pack_seq;
    if (out && n)
        snprintf(out, n, "%s", s_pack_said);
    req_unlock();
    return seq;
}

/* The pack the menu picked, on the walker at the flip: the only thread that
 * uploads, so no draw holds an entry across the swap. The load bumps
 * nv2a_tex_pack_gen() and every cached texture uploads again. */
static void pack_apply_file(const char *path)
{
    char err[128], said[sizeof s_pack_said];
    int n;
    if (!*path) {
        nv2a_tex_pack_unload();
        snprintf(said, sizeof said, "none");
        fprintf(stderr, "[ENHANCE] textures.pack live: none\n");
    } else if ((n = nv2a_tex_pack_load(path, err, sizeof err)) < 0) {
        snprintf(said, sizeof said, "%s", err);
        fprintf(stderr, "[ENHANCE] textures.pack live: %s: %s; no pack\n", path, err);
    } else {
        snprintf(said, sizeof said, "%d entries", n);
        fprintf(stderr, "[ENHANCE] textures.pack live: %s (%d entries: %u ui, %u font,"
                " %u text, %u world; v%u; %u marked detile)\n", path, n,
                nv2a_tex_pack_kind_count(XRTP_KIND_ART), nv2a_tex_pack_kind_count(XRTP_KIND_FONT),
                nv2a_tex_pack_kind_count(XRTP_KIND_TEXT),
                nv2a_tex_pack_kind_count(XRTP_KIND_WORLD), nv2a_tex_pack_version(),
                nv2a_tex_pack_detile_count());
        if (nv2a_tex_pack_recolour_count())
            fprintf(stderr, "[ENHANCE] textures.pack live: %u recolour entries\n",
                    nv2a_tex_pack_recolour_count());
        /* textures.edits, kept from the start, layered over the pick. */
        if (nv2a_tex_pack_edits_loaded())
            fprintf(stderr, "[ENHANCE] textures.edits live: %s (%u entries: %u replace,"
                    " %u new)\n", nv2a_tex_pack_edits_path(), nv2a_tex_pack_edits_count(),
                    nv2a_tex_pack_edits_replaced(),
                    nv2a_tex_pack_edits_count() - nv2a_tex_pack_edits_replaced());
        else if (*nv2a_tex_pack_edits_path())
            fprintf(stderr, "[ENHANCE] textures.edits live: %s: %s; base pack alone\n",
                    nv2a_tex_pack_edits_path(), nv2a_tex_pack_edits_error());
    }
    req_lock();
    memcpy(s_pack_said, said, sizeof s_pack_said);
    s_pack_seq++;
    req_unlock();
}

unsigned nv2a_host_opts_apply(void)
{
    struct nv2a_host_opts r;
    unsigned mask, changed = 0;
    char pack[sizeof s_req_pack];

    if (!atomic_load_explicit(&s_req_pending, memory_order_acquire))
        return 0;
    req_lock();
    atomic_store_explicit(&s_req_pending, 0u, memory_order_relaxed);
    r = s_req_opts;
    mask = s_req_mask;
    s_req_mask = 0;
    memcpy(pack, s_req_pack, sizeof pack);
    req_unlock();

    if (mask & NV2A_OPT_PACK_FILE) {
        pack_apply_file(pack);
        changed |= NV2A_OPT_PACK_FILE;
    }

    /* Scale 0 and 1 both mean guest size: not a change. */
    if (mask & NV2A_OPT_SCALE) {
        s_scale_asked = r.render_scale;
        r.render_scale = scale_fit_device(r.render_scale);
    }
    if ((mask & NV2A_OPT_SCALE)
        && (r.render_scale > 1 ? r.render_scale : 1) != nv2a_host_render_scale()) {
        s_host_opts.render_scale = r.render_scale;
        changed |= NV2A_OPT_SCALE;
    }
    if ((mask & NV2A_OPT_FILTER) && r.present_filter != s_host_opts.present_filter) {
        s_host_opts.present_filter = r.present_filter;
        changed |= NV2A_OPT_FILTER;
    }
    if ((mask & NV2A_OPT_FULLSCREEN) && r.fullscreen != s_host_opts.fullscreen) {
        s_host_opts.fullscreen = r.fullscreen;
        changed |= NV2A_OPT_FULLSCREEN;
    }
    if ((mask & NV2A_OPT_PACK) && r.pack_off != s_host_opts.pack_off) {
        s_host_opts.pack_off = r.pack_off;
        pack_apply_off(r.pack_off);
        changed |= NV2A_OPT_PACK;
    }
    if (mask & NV2A_OPT_ANISO) {
        unsigned a = r.aniso < 2 ? 0 : r.aniso > 16 ? 16 : r.aniso;
        if (a != s_host_opts.aniso) {
            s_host_opts.aniso = a;
            changed |= NV2A_OPT_ANISO;
        }
    }
    if ((mask & NV2A_OPT_MOVIE) && (unsigned)r.movie_mode > NV2A_MOVIE_FILL) {
        fprintf(stderr, "[ENHANCE] display.movie=%d out of range; refused\n",
                (int)r.movie_mode);
    } else if ((mask & NV2A_OPT_MOVIE) && r.movie_mode != s_host_opts.movie_mode) {
        s_host_opts.movie_mode = r.movie_mode;
        changed |= NV2A_OPT_MOVIE;
    }
    if (mask & NV2A_OPT_OVERSCAN) {
        unsigned ov = r.overscan > NV2A_OVERSCAN_MAX ? NV2A_OVERSCAN_MAX : r.overscan;
        /* As at start (xbox_enhance_init): under hor+ the 4:3 edges sit
         * inside the padded frame, where no source rectangle can cut them. */
        if (ov && s_host_opts.aspect_w) {
            fprintf(stderr, "[ENHANCE] display.overscan=%u ignored with display.aspect=%u:%u:"
                    " the 4:3 edges are inside the padded frame\n", ov,
                    s_host_opts.aspect_w, s_host_opts.aspect_h);
            ov = s_host_opts.overscan;
        }
        if (ov != s_host_opts.overscan) {
            s_host_opts.overscan = ov;
            changed |= NV2A_OPT_OVERSCAN;
        }
    }
    if ((mask & NV2A_OPT_SNAP2D) && !r.snap_2d != !s_host_opts.snap_2d) {
        s_host_opts.snap_2d = r.snap_2d != 0;
        changed |= NV2A_OPT_SNAP2D;
    }
    if ((mask & NV2A_OPT_DETILE) && !r.detile != !s_host_opts.detile) {
        s_host_opts.detile = r.detile != 0;
        changed |= NV2A_OPT_DETILE;
    }
    if (changed)
        atomic_fetch_add_explicit(&s_opts_gen, 1u, memory_order_release);
    return changed;
}

uint32_t nv2a_host_opts_gen(void)
{
    return atomic_load_explicit(&s_opts_gen, memory_order_acquire);
}

/* present.vsync: written by the menu's thread, read at every present. */
static atomic_int s_vsync_mode;

void nv2a_host_vsync_set(int mode)
{
    if (mode != NV2A_VSYNC_ON && mode != NV2A_VSYNC_OFF)
        mode = NV2A_VSYNC_STOCK;
    atomic_store_explicit(&s_vsync_mode, mode, memory_order_relaxed);
}

int nv2a_host_vsync_mode(void)
{
    return atomic_load_explicit(&s_vsync_mode, memory_order_relaxed);
}

int nv2a_host_vsync(int stock)
{
    int m = nv2a_host_vsync_mode();
    return m == NV2A_VSYNC_ON ? 1 : m == NV2A_VSYNC_OFF ? 0 : stock != 0;
}

int nv2a_host_vsync_stock(const char *v, int dflt)
{
    if (!v || !strcmp(v, "stock"))
        return dflt != 0;
    if (!strcmp(v, "on"))
        return 1;
    if (!strcmp(v, "off"))
        return 0;
    return *v && *v != '0';
}

const struct nv2a_host_opts *nv2a_host_opts(void)
{
    return &s_host_opts;
}

unsigned nv2a_host_render_scale(void)
{
    return s_host_opts.render_scale > 1 ? s_host_opts.render_scale : 1;
}

unsigned nv2a_bump_sources(const struct nv2a_stage st[4], int combiner,
                           uint32_t other_stage_input)
{
    unsigned m = 0;
    int n;

    if (!combiner)
        return 0;
    for (n = 1; n < 4; n++) {
        uint32_t mode = nv2a_stage_ps_mode(&st[n], n);
        /* DOT_RFLCT_DIFF's third dot product is stage 3's, on its input */
        if (mode >= 6 || (n == 3 && nv2a_stage_ps_mode(&st[2], 2) == 0x0Bu))
            m |= 1u << nv2a_stage_input(n, other_stage_input);
    }
    return m;
}

uint64_t nv2a_stage_palette_hash(const uint8_t *mem, const struct nv2a_stage *t)
{
    return nv2a_tex_hash(mem + t->palette, t->pal_len * 4u, NV2A_TEX_HASH_SEED);
}

uint64_t nv2a_stage_hash(const uint8_t *mem, const struct nv2a_stage *t, uint32_t bytes)
{
    uint64_t h = nv2a_tex_hash(mem + t->offset, bytes, NV2A_TEX_HASH_SEED);
    if (t->color == NV2A_TEX_P8)
        h ^= nv2a_stage_palette_hash(mem, t) * 31u;
    return h;
}

uint64_t nv2a_stage_plane_hash(const uint8_t *mem, const struct nv2a_stage *t)
{
    return nv2a_tex_hash(mem + t->offset,
                         nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels),
                         NV2A_TEX_HASH_SEED);
}

uint64_t nv2a_stage_top_hash(const uint8_t *mem, const struct nv2a_stage *t)
{
    uint32_t top;
    /* A one-level upload's full hash is this one already; a cube map has
     * no pack entry; a linear texture's pitch-based bytes are one level. */
    if (t->levels < 2 || t->cube
            || !(d3d8_format_dxt_block_bytes(t->color) || d3d8_format_is_swizzled(t->color)))
        return 0;
    top = nv2a_tex_extent(t->color, t->width, t->height, t->pitch, 1);
    return top ? nv2a_stage_hash(mem, t, top) : 0;
}

struct nv2a_tex_pack_entry *nv2a_stage_pack_find(const uint8_t *mem, const struct nv2a_stage *t,
                                                 uint64_t hash)
{
    struct nv2a_tex_pack_entry *e = nv2a_tex_pack_find(hash, t->width, t->height);
    if (!e && t->color == NV2A_TEX_P8 && !t->cube && nv2a_tex_pack_recolour_count())
        e = nv2a_tex_pack_find_recolour(nv2a_stage_plane_hash(mem, t),
                                        nv2a_stage_palette_hash(mem, t), t->width, t->height);
    /* The full hash covers every level the stage binds, but a game's load
     * often rebuilds the small levels of a file's chain (re-encodes those
     * under 4x4, or generates the levels a short file lacks), and the LOD
     * clamp of each draw decides how many levels are hashed. Level 0 is the
     * file's own bytes in all of these, so on a miss the hash of level 0
     * alone names the file texture a pack keys from the disc. Only on an
     * exact miss, so a texture the pack already serves, and every stock
     * run, never pays for it. An exact entry of a class switched off is no
     * miss: the owner wants that texture stock, and its level-0 key may name
     * an entry of a class still on. */
    if (!e && !nv2a_tex_pack_exact_only() && !nv2a_tex_pack_holds(hash, t->width, t->height)) {
        uint64_t top = nv2a_stage_top_hash(mem, t);
        if (top && (e = nv2a_tex_pack_find(top, t->width, t->height)) != NULL)
            nv2a_tex_pack_count_top_hit();
    }
    return e;
}

struct nv2a_tex_pack_entry *nv2a_stage_stock_find(const uint8_t *mem, const struct nv2a_stage *t,
                                                  uint64_t hash)
{
    struct nv2a_tex_pack_entry *e;
    uint64_t top;
    if (!nv2a_tex_pack_stock_count() || t->cube || t->color == NV2A_TEX_P8
            || !(d3d8_format_dxt_block_bytes(t->color) || d3d8_format_is_swizzled(t->color)))
        return NULL;
    if ((e = nv2a_tex_pack_find_stock(hash, t->width, t->height, t->levels)) != NULL)
        return e;
    /* The cache is built from the game's files, so most of its keys are
     * level 0's: the rebuilt small levels are the same story as the pack's
     * (nv2a_stage_pack_find). */
    if (nv2a_tex_pack_exact_only() || !(top = nv2a_stage_top_hash(mem, t)))
        return NULL;
    if ((e = nv2a_tex_pack_find_stock(top, t->width, t->height, t->levels)) != NULL)
        nv2a_tex_pack_count_stock_top_hit();
    return e;
}

const uint32_t *nv2a_stage_pack_texels(const uint8_t *mem, const struct nv2a_stage *t,
                                       struct nv2a_tex_pack_entry *e)
{
    if (e && (e->flags & XRTP_FLAG_RECOLOUR))
        return nv2a_tex_pack_recolour(e, (const uint32_t *)(mem + t->palette), t->pal_len);
    return nv2a_tex_pack_texels(e);
}

unsigned nv2a_stage_aniso(const struct nv2a_stage *t, int mip, int min_linear,
                          int bump_source)
{
    if (!mip || !min_linear || t->cube || bump_source)
        return 0;
    return s_host_opts.aniso;
}

/* The width a w x h target widens to under display.aspect, or 0 when it
 * keeps its own. */
static double host_wide(uint32_t w, uint32_t h)
{
    unsigned aw = s_host_opts.aspect_w, ah = s_host_opts.aspect_h;
    double wide;

    if (!aw || !ah || !w || !h)
        return 0.0;
    /* Square: the title's screen-space reflections (BLiNX 2's hub pit and
     * stage 1-1 water) draw the mirrored 4:3 view into a 512 or 256 square
     * and sample it projected from the frame, u = screen x / 640. A wide
     * frame reads u past [0, 1] in its pads, which clamps to the square's
     * edge columns: a seam at the 4:3 boundary. Padded by the frame's
     * ratio, the square holds the wider view; batches sampling it through
     * rt_offset read the same texels in [0, 1] as stock. */
    if (w == h)
        wide = (double)w * 3.0 * aw / (4.0 * ah);
    /* 4:3 within 1%: 3w is 4h give or take 1% of 4h. */
    else if (3.0 * w < 4.0 * h * 0.99 || 3.0 * w > 4.0 * h * 1.01)
        return 0.0;
    else
        wide = (double)h * aw / ah;
    return wide > (double)w ? wide : 0.0;
}

uint32_t nv2a_host_pad_ratio(uint32_t w, uint32_t h)
{
    double wide = host_wide(w, h);

    return wide > 0.0 ? (uint32_t)((wide - (double)w) / 2.0 + 0.5) : 0u;
}

uint32_t nv2a_host_pad(uint32_t w, uint32_t h)
{
    double wide = host_wide(w, h);

    if (wide <= 0.0)
        return 0;
    /* Overscan, squares only: the water bumps its reflection read (1-1's
     * BUMPENVMAP matrices move u by up to 0.106 of the square's width at
     * full-scale du, dv), so at the frame's edge it reads past the ratio's
     * pad and the clamped edge column shows as the effect ending at the
     * viewport's edge. An eighth of the width a side covers that offset
     * with five texels of a 256 square to spare. The mirrored view is
     * drawn through the square's own pad, so the extra columns hold more
     * of it, and every read goes through nv2a_rt_guest_read, so the stock
     * columns stay where they were. A stretched pass keeps to the ratio's
     * pad (nv2a_host_pad_ratio), so a full-width copy between the frame and
     * a square lines up as before. */
    if (w == h)
        return (uint32_t)((wide - (double)w) / 2.0 + (double)w / 8.0 + 0.5);
    return (uint32_t)((wide - (double)w) / 2.0 + 0.5);
}

uint32_t nv2a_host_window_w(uint32_t w, uint32_t h, unsigned scale)
{
    return (w + 2u * nv2a_host_pad(w, h)) * scale;
}

/* The pad a stretch spans on a target padded by pad: the ratio's
 * (nv2a_host_pad_ratio), or pad itself when the ratio gives none, as for a
 * pad passed in under other options. */
static uint32_t stretch_pad(uint32_t w, uint32_t h, uint32_t pad)
{
    uint32_t r = nv2a_host_pad_ratio(w, h);

    return r && r < pad ? r : pad;
}

void nv2a_aspect_map(struct nv2a_vp_consts *o, uint32_t w, uint32_t h, uint32_t pad,
                     int place)
{
    float pw = (float)(w + 2u * pad), k;

    if (!pad)
        return;
    switch (place) {
    case NV2A_PLACE_STRETCH: {
        /* 0..w over the ratio's pad, r a side: the whole target unless a
         * square's overscan lies beyond it, which a stretch leaves alone
         * so the frame's picture is not zoomed into it. */
        uint32_t r = stretch_pad(w, h, pad);
        o->c[0] = 2.0f * (float)(w + 2u * r) / ((float)w * pw);
        o->c[4] = 2.0f * (float)(pad - r) / pw - 1.0f;
        break;
    }
    case NV2A_PLACE_COVER:
        k = pw / (float)w;
        o->c[0] = 2.0f / (float)w;
        o->c[4] = -1.0f;
        o->c[1] *= k;
        o->c[5] *= k;
        break;
    default:
        break;
    }
}

/* The tie shift (nv2a_backend_common.h) moves content, not only coverage:
 * a flat vertex carries its texcoords with it, so above 1.01 host pixels a
 * guest pixel every flat full-screen pass lands 0.5 - 0.25 / s guest pixels
 * up and left of its source (0.375 at 2x, about 0.29 under the 1x hor+
 * stretch). Chained bilinear passes (bloom, blur ping-pong) and frame
 * feedback can add that per pass. No vertex shift avoids it: covering host
 * pixel 0 takes at least 0.5 - 0.5 / s. The proper fix is a matching
 * texcoord correction, still to do. */
void nv2a_vp_tie_fill(struct nv2a_vp_consts *o, uint32_t hw, uint32_t hh)
{
    /* Host pixels a guest pixel: the NDC scale times half the viewport. */
    float sx = o->c[0] * (float)hw * 0.5f, sy = -o->c[1] * (float)hh * 0.5f;

    /* Scales within 1% of 1 are stock (rounding leaves 1x a hair off). */
    o->c[6] = sx > 1.01f ? 0.5f - 0.25f / sx : 0.0f;
    o->c[7] = sy > 1.01f ? 0.5f - 0.25f / sy : 0.0f;
}

int nv2a_occ_grid_pick(const char *value)
{
    return !value || (strcmp(value, "0") != 0 && strcmp(value, "off") != 0);
}

/* -1 untried, 0 failed, 1 built; written by the render thread, read by
 * the session's. */
static int s_occ_grid_built = -1;

void nv2a_occ_grid_built(int ok)
{
    __atomic_store_n(&s_occ_grid_built, ok ? 1 : 0, __ATOMIC_RELAXED);
}

int nv2a_occ_grid_ready(void)
{
    return __atomic_load_n(&s_occ_grid_built, __ATOMIC_RELAXED) != 0;
}

int nv2a_occ_grid_advertise(const char *value, int gles)
{
    return nv2a_occ_grid_pick(value) && nv2a_occ_grid_ready() && !gles;
}

/* One axis of nv2a_occ_grid_fit: s host pixels a guest pixel (whole), o the
 * host coordinate of guest 0. *shift (0 <= shift < 1 host pixel) puts guest
 * centres on host centres; *k is the centre's index in its block. */
static void occ_grid_axis(unsigned s, double o, double *shift, unsigned *k)
{
    double c = 0.5 * (double)s + o;           /* guest pixel 0's centre */
    double f = c - floor(c), d = 0.5 - f;
    long q;
    if (d < 0.0)
        d += 1.0;
    if (d < 1e-4 || d > 1.0 - 1e-4)
        d = 0.0;
    *shift = d;
    q = lround(c + d - 0.5);                  /* that centre's host pixel */
    *k = (unsigned)(((q % (long)s) + (long)s) % (long)s);
}

unsigned nv2a_occ_grid_fit(struct nv2a_vp_consts *o, uint32_t hw, uint32_t hh,
                           struct nv2a_occ_grid *g)
{
    /* Host pixels a guest pixel and guest 0's host position, from the
     * NDC map: x_host = (X c0 + c4 + 1) hw / 2, y_host = (1 - Y c1 - c5) hh / 2. */
    double sx = (double)o->c[0] * hw * 0.5, sy = -(double)o->c[1] * hh * 0.5;
    double ox = ((double)o->c[4] + 1.0) * hw * 0.5, oy = (1.0 - (double)o->c[5]) * hh * 0.5;
    double dx, dy;
    long n = lround(sx);

    /* At most 15: the alpha_lo variant's n is a key nibble
     * (nv2a_occ_grid_alpha_lo), and render.scale stops well below it. */
    if (n < 2 || n > 15 || fabs(sx - (double)n) > 1e-3 || fabs(sy - (double)n) > 1e-3)
        return 0;
    occ_grid_axis((unsigned)n, ox, &dx, &g->kx);
    occ_grid_axis((unsigned)n, oy, &dy, &g->ky);
    g->n = (unsigned)n;
    g->dx = (float)dx;
    g->dy = (float)dy;
    o->c[4] += (float)(2.0 * dx / hw);
    o->c[5] -= (float)(2.0 * dy / hh);
    return g->n;
}

/* The HUD layer's state (hud_anchor.h), for the backends: 0 while the
 * layer's active flag is clear, else bit 32 and the canvas's target size,
 * w << 16 | h. One word, so a backend never sees the flag with another
 * target's size. */
static uint64_t s_hud_state;
/* The last frame's guest size, w << 16 | h, as a backend presented it. */
static uint32_t s_frame_wh;

void nv2a_aspect_hud_set(int on, uint32_t tw, uint32_t th)
{
    uint64_t v = on && tw && th && tw < 65536u && th < 65536u
                 ? (uint64_t)1 << 32 | (uint64_t)tw << 16 | th : 0;
    __atomic_store_n(&s_hud_state, v, __ATOMIC_RELAXED);
}

int nv2a_aspect_hud_on(uint32_t w, uint32_t h)
{
    uint64_t v = __atomic_load_n(&s_hud_state, __ATOMIC_RELAXED);
    return v && (uint32_t)(v >> 16 & 0xFFFFu) == w && (uint32_t)(v & 0xFFFFu) == h;
}

int nv2a_aspect_hud_lift(uint32_t rt_w, uint32_t rt_h, int two_d, int flat, int full_w,
                         float x_lo, float x_hi)
{
    if (!two_d || flat || full_w || !nv2a_aspect_hud_on(rt_w, rt_h))
        return 0;
    /* Wholly inside the columns: the 4:3 box clips nothing, so the batch
     * keeps it and its trace line reads as without the layer. */
    return !(x_lo >= 0.0f && x_hi <= (float)rt_w);
}

void nv2a_aspect_frame_publish(uint32_t w, uint32_t h)
{
    if (w && h && w < 65536u && h < 65536u)
        __atomic_store_n(&s_frame_wh, w << 16 | h, __ATOMIC_RELAXED);
}

int nv2a_aspect_frame(uint32_t *w, uint32_t *h)
{
    uint32_t v = __atomic_load_n(&s_frame_wh, __ATOMIC_RELAXED);
    if (!v)
        return 0;
    *w = v >> 16;
    *h = v & 0xFFFFu;
    return 1;
}

void nv2a_aspect_box(const uint32_t box[4], uint32_t w, uint32_t h, uint32_t pad,
                     unsigned n, int place, int two_d, int lift, uint32_t out[4])
{
    uint32_t pw = w + 2u * pad;

    if (n < 1)
        n = 1;
    out[1] = box[1] * n;
    out[3] = box[3] * n;
    switch (pad ? place : NV2A_PLACE_STRETCH) {
    case NV2A_PLACE_STRETCH: {
        /* With the mapping: 0..w over the ratio's pad (nv2a_aspect_map). */
        uint32_t r = stretch_pad(w, h, pad);
        out[0] = (uint32_t)(((uint64_t)(pad - r) * w + (uint64_t)box[0] * (w + 2u * r)) * n / w);
        out[2] = (uint32_t)(((uint64_t)(pad - r) * w + (uint64_t)box[2] * (w + 2u * r)) * n / w);
        break;
    }
    case NV2A_PLACE_COVER:
        /* Scaled by pw / w with the mapping; COVER's y overflow is clipped by
         * the viewport, so its box is the stretched one. */
        out[0] = (uint32_t)((uint64_t)box[0] * pw * n / w);
        out[2] = (uint32_t)((uint64_t)box[2] * pw * n / w);
        break;
    default:
        out[0] = (box[0] + pad) * n;
        out[2] = (box[2] + pad) * n;
        /* Lifted 2D (nv2a_aspect_hud_lift) is boxed like the world: the
         * HUD layer clipped it in guest memory, and its moved elements
         * must reach the pads. */
        if (!two_d || lift) {
            if (box[0] == 0)
                out[0] = 0;
            if (box[2] >= w)
                out[2] = pw * n;
        }
        break;
    }
}

unsigned nv2a_host_view_band(void)
{
    return atomic_load_explicit(&s_host_band, memory_order_acquire);
}

unsigned nv2a_host_view_band_for(uint32_t w, uint32_t h)
{
    uint32_t fw = 640u, fh = 480u;

    if (nv2a_host_view_band() == 1u)
        return 1u;
    /* Only a target that can hold the shown frame gets the band: a split
     * screen is drawn into the frame, and the shadow, glow and copy targets
     * stay one frame tall (the Deck's VRAM). Before the first display mode,
     * 640x480. */
    nv2a_aspect_frame(&fw, &fh);
    return w >= fw && h >= fh ? 2u : 1u;
}

unsigned nv2a_host_scale_fit(unsigned scale, uint32_t w, uint32_t h, uint32_t max_dim)
{
    unsigned n = scale > 1 ? scale : 1;
    /* The own view's band doubles every texture's height: fitted with it,
     * a scale too large for the doubled target drops a step instead of
     * every target failing. */
    h *= nv2a_host_view_band();
    /* Divided, not stepped down: the scale has no fixed top, so a loop
     * from it could run for millions of steps. */
    if (w && max_dim / w < n)
        n = max_dim / w;
    if (h && max_dim / h < n)
        n = max_dim / h;
    return n > 1 ? n : 1;
}

unsigned nv2a_host_scale_fit_mem(unsigned scale, uint32_t w, uint32_t h, uint64_t budget)
{
    unsigned n = scale > 1 ? scale : 1;
    uint64_t per, top;

    if (!budget || !w || !h)
        return n;
    /* One pixel of the frame at 1x; at N it is N * N of them. */
    per = (uint64_t)w * h * nv2a_host_view_band() * NV2A_HOST_FRAME_BYTES_PER_PX;
    if (per >= budget)
        return 1;
    /* The largest N with N * N <= budget / per, by bits (no libm: the
     * test builds link none). */
    {
        uint64_t q = budget / per, bit = 1ull << 62;
        top = 0;
        while (bit > q)
            bit >>= 2;
        while (bit) {
            if (q >= top + bit) {
                q -= top + bit;
                top = (top >> 1) + bit;
            } else {
                top >>= 1;
            }
            bit >>= 2;
        }
    }
    return top < n ? (unsigned)(top > 1 ? top : 1) : n;
}

unsigned nv2a_host_size(uint32_t w, uint32_t h, unsigned scale, uint32_t max_dim,
                        uint32_t *hw, uint32_t *hh)
{
    unsigned n = nv2a_host_scale_fit(scale, w, h, max_dim);
    *hw = w * n;
    *hh = h * n;
    return n;
}

int nv2a_present_rect(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                      int filter, struct nv2a_rect *r)
{
    uint64_t fw, fh;

    r->x = r->y = r->w = r->h = 0;
    if (!src_w || !src_h || !dst_w || !dst_h)
        return 0;
    if (filter == NV2A_PRESENT_INTEGER) {
        uint32_t k = dst_w / src_w, kh = dst_h / src_h;
        if (kh < k)
            k = kh;
        if (k >= 1) {
            r->w = (int32_t)(src_w * k);
            r->h = (int32_t)(src_h * k);
            r->x = (int32_t)(dst_w - (uint32_t)r->w) / 2;
            r->y = (int32_t)(dst_h - (uint32_t)r->h) / 2;
            return 1;
        }
    }
    /* Fit: the axis that limits gets the whole output, the other the
     * frame's aspect, rounded to the nearest pixel. */
    if ((uint64_t)dst_w * src_h <= (uint64_t)dst_h * src_w) {
        fw = dst_w;
        fh = ((uint64_t)dst_w * src_h + src_w / 2) / src_w;
    } else {
        fh = dst_h;
        fw = ((uint64_t)dst_h * src_w + src_h / 2) / src_h;
    }
    /* A frame a hair off the output's shape fills it: hor+ pads by whole
     * guest columns, so a 16:9 frame is 854 x 480 (2562 x 1440 at scale 3),
     * and its fit in a 16:9 window came out a row short, the cleared row
     * left at the bottom. Under 1/256 of the axis the stretch is
     * invisible; a real letterbox or pillarbox is far wider. An axis
     * already at 1:1 keeps its size: a NEAREST 640 x 480 frame in a 642 x
     * 480 window stays crisp behind its two one-column bars. */
    if ((dst_h - fh) * 256u < dst_h && fh != src_h)
        fh = dst_h;
    if ((dst_w - fw) * 256u < dst_w && fw != src_w)
        fw = dst_w;
    r->w = (int32_t)fw;
    r->h = (int32_t)fh;
    r->x = (int32_t)((dst_w - fw) / 2);
    r->y = (int32_t)((dst_h - fh) / 2);
    return 0;
}

static unsigned down_taps(float src, int32_t dst)
{
    float k;
    unsigned t;

    /* src * 256 <= dst * 257: the 1/256 rule nv2a_present_rect stretches
     * by; a blur there would soften a frame that is really 1:1. */
    if (dst <= 0 || !(src > 0.0f) || src * 256.0f <= (float)dst * 257.0f)
        return 1;
    k = src / (float)dst;
    t = (unsigned)k;
    if ((float)t < k)
        t++;
    return t < NV2A_PRESENT_DOWN_TAPS_MAX ? t : NV2A_PRESENT_DOWN_TAPS_MAX;
}

void nv2a_present_down_taps(float src_w, float src_h, int32_t dst_w, int32_t dst_h,
                            unsigned n, unsigned *tx, unsigned *ty)
{
    *tx = *ty = 1;
    if (n <= 1)
        return;
    *tx = down_taps(src_w, dst_w);
    *ty = down_taps(src_h, dst_h);
}

int nv2a_present_chain_rect(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                            int filter, int surface_internal, struct nv2a_rect *r)
{
    if (surface_internal && filter == NV2A_PRESENT_INTEGER)
        filter = NV2A_PRESENT_LINEAR;
    return nv2a_present_rect(src_w, src_h, dst_w, dst_h, filter, r);
}

int nv2a_present_held_filter(int filter, int compositor, int down)
{
    if (!compositor && !down && filter == NV2A_PRESENT_NEAREST)
        return NV2A_PRESENT_NEAREST;
    return NV2A_PRESENT_LINEAR;
}

void nv2a_present_hold_size(int compositor, uint32_t cw, uint32_t ch, uint32_t mw, uint32_t mh,
                            uint32_t *w, uint32_t *h)
{
    *w = cw;
    *h = ch;
    if (!compositor || !mw || !mh)
        return;
    if (!cw || !ch) {
        *w = mw;
        *h = mh;
        return;
    }
    /* The largest cw:ch rectangle in the monitor, rounded to the nearest
     * pixel: the compositor fits it to its output exactly as it fitted
     * the client area. */
    if ((uint64_t)cw * mh > (uint64_t)ch * mw) {
        *w = mw;
        *h = (uint32_t)(((uint64_t)ch * mw * 2 + cw) / ((uint64_t)cw * 2));
    } else {
        *h = mh;
        *w = (uint32_t)(((uint64_t)cw * mh * 2 + ch) / ((uint64_t)ch * 2));
    }
    if (!*w)
        *w = 1;
    if (!*h)
        *h = 1;
}

void nv2a_present_chain_source(uint32_t hw, uint32_t hh, unsigned n, int lines,
                               uint32_t *sw, uint32_t *sh)
{
    *sw = hw;
    *sh = hh;
    if (lines && n > 1 && hh >= n && hh % n == 0)
        *sh = hh / n;
}

void nv2a_present_crop(uint32_t fw, uint32_t fh, uint32_t tw, uint32_t th, unsigned n,
                       unsigned pad, unsigned ov, int filter, struct nv2a_crop *c)
{
    float cx, cy;

    if (n < 1)
        n = 1;
    c->x = c->y = 0.0f;
    c->w = (float)fw;
    c->h = (float)fh;
    c->u_off = c->v_off = 0.0f;
    c->u_scale = tw ? (float)fw / (float)tw : 1.0f;
    c->v_scale = th ? (float)fh / (float)th : 1.0f;
    c->fit_w = fw;
    c->fit_h = fh;
    if (!ov || pad || !fw || !fh || !tw || !th || fw / n <= 2u * ov)
        return;
    cx = (float)(ov * n);
    cy = cx * (float)fh / (float)fw;
    if (filter == NV2A_PRESENT_INTEGER)
        cy = (float)(uint32_t)(cy + 0.5f);     /* positive: rounds */
    c->x = cx;
    c->y = cy;
    c->w = (float)fw - 2.0f * cx;
    c->h = (float)fh - 2.0f * cy;
    c->u_off = cx / (float)tw;
    c->v_off = cy / (float)th;
    c->u_scale = c->w / (float)tw;
    c->v_scale = c->h / (float)th;
    if (filter == NV2A_PRESENT_INTEGER) {
        c->fit_w = fw - 2u * ov * n;
        c->fit_h = fh - 2u * (uint32_t)cy;
    }
}

void nv2a_upscale_nearest32(const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                            unsigned n, uint8_t *dst, uint32_t dst_pitch)
{
    uint32_t x, y;
    unsigned i, j;
    for (y = 0; y < h; y++) {
        const uint32_t *s = (const uint32_t *)(const void *)(src + (size_t)y * src_pitch);
        uint32_t *d = (uint32_t *)(void *)(dst + (size_t)y * n * dst_pitch);
        for (x = 0; x < w; x++)
            for (i = 0; i < n; i++)
                d[(size_t)x * n + i] = s[x];
        for (j = 1; j < n; j++)
            memcpy(dst + ((size_t)y * n + j) * dst_pitch, d, (size_t)w * n * 4u);
    }
}

void nv2a_downscale_box32(const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                          unsigned n, uint8_t *dst, uint32_t dst_pitch)
{
    uint32_t x, y, nn = n * n, half = nn / 2;
    unsigned i, j, c;
    for (y = 0; y < h; y++) {
        uint8_t *d = dst + (size_t)y * dst_pitch;
        for (x = 0; x < w; x++) {
            uint32_t sum[4] = {0, 0, 0, 0};
            for (j = 0; j < n; j++) {
                const uint8_t *s = src + ((size_t)y * n + j) * src_pitch + (size_t)x * n * 4u;
                for (i = 0; i < n; i++, s += 4)
                    for (c = 0; c < 4; c++)
                        sum[c] += s[c];
            }
            for (c = 0; c < 4; c++)
                d[(size_t)x * 4u + c] = (uint8_t)((sum[c] + half) / nn);
        }
    }
}

void nv2a_downscale_box32_grid(const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                               unsigned n, float shift, uint32_t src_w, uint32_t src_h,
                               uint8_t *dst, uint32_t dst_pitch)
{
    uint32_t x, y, sum[4], wx, wy, lx, ly, last_x = src_w - 1u, last_y = src_h - 1u;
    unsigned i, j, c;

    if (shift < 0.25f) {
        nv2a_downscale_box32(src, src_pitch, w, h, n, dst, dst_pitch);
        return;
    }
    /* Guest pixel (x, y) is host [x n + 0.5, x n + n + 0.5) on each axis:
     * n + 1 host pixels, the two end ones half in. Weights in halves, so
     * 2n a row and 4 n^2 in all; past src_w x src_h (the far edge's half
     * pixel) reads the last host pixel again. */
    for (y = 0; y < h; y++) {
        uint8_t *d = dst + (size_t)y * dst_pitch;
        for (x = 0; x < w; x++) {
            sum[0] = sum[1] = sum[2] = sum[3] = 0;
            for (j = 0; j <= n; j++) {
                ly = y * n + j;
                if (ly > last_y)
                    ly = last_y;
                wy = j == 0 || j == n ? 1u : 2u;
                for (i = 0; i <= n; i++) {
                    const uint8_t *s;
                    lx = x * n + i;
                    if (lx > last_x)
                        lx = last_x;
                    wx = (i == 0 || i == n ? 1u : 2u) * wy;
                    s = src + (size_t)ly * src_pitch + (size_t)lx * 4u;
                    for (c = 0; c < 4; c++)
                        sum[c] += s[c] * wx;
                }
            }
            for (c = 0; c < 4; c++)
                d[(size_t)x * 4u + c] = (uint8_t)((sum[c] + 2u * n * n) / (4u * n * n));
        }
    }
}

uint32_t nv2a_surf_pack_row(uint32_t format, const uint8_t *in, uint32_t w, uint8_t *out)
{
    uint32_t f = format & 0xFu, x, c;

    switch (f) {
    case 0x1: case 0x2: case 0x3:
        for (x = 0; x < w; x++) {
            uint16_t p;
            memcpy(&c, in + (size_t)x * 4u, 4);
            p = f == 0x3
                ? (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x1F))
                : (uint16_t)((f == 0x2 ? 0x8000u : 0u) | ((c >> 9) & 0x7C00)
                             | ((c >> 6) & 0x03E0) | ((c >> 3) & 0x1F));
            memcpy(out + (size_t)x * 2u, &p, 2);
        }
        return 2;
    case 0x4: case 0x5: case 0x6: case 0x7:
        for (x = 0; x < w; x++) {
            uint32_t a;
            memcpy(&c, in + (size_t)x * 4u, 4);
            a = f == 0x4 ? 0u : f == 0x5 ? 0xFFu : (f == 0x7 ? 0x80u : 0u) | (c >> 25);
            c = (c & 0x00FFFFFFu) | (a << 24);
            memcpy(out + (size_t)x * 4u, &c, 4);
        }
        return 4;
    case 0x8: case 0xC:
        if (out != in)
            memcpy(out, in, (size_t)w * 4u);
        return 4;
    default:
        return 0;
    }
}

void nv2a_bump_trace(const struct nv2a_pb_vsh *v, const struct nv2a_stage st[4],
                     uint32_t flip)
{
    /* Distinct configurations, by FNV-1a of their fields; past the table's
     * end nothing more is printed (a title has a handful). */
    static uint32_t seen[512];
    static unsigned seen_n;
    int n;

    for (n = 1; n < 4; n++) {
        const struct nv2a_stage *t = &st[n], *in;
        uint32_t f[12], h = 0x811c9dc5u;
        unsigned i, k;
        int is;

        if (t->mode != 6 && t->mode != 7)
            continue;
        is = nv2a_stage_input(n, v->other_stage_input);
        in = &st[is];
        f[0] = (uint32_t)n | (uint32_t)t->mode << 4 | (uint32_t)is << 8;
        memcpy(&f[1], t->bump, 16);
        memcpy(&f[5], &t->bump_scale, 4);
        memcpy(&f[6], &t->bump_offset, 4);
        f[7] = t->color;
        f[8] = t->width | t->height << 16;
        f[9] = in->color;
        f[10] = in->width | in->height << 16;
        f[11] = (uint32_t)in->mode;
        for (i = 0; i < sizeof f; i++)
            h = (h ^ ((const uint8_t *)f)[i]) * 0x01000193u;
        for (k = 0; k < seen_n && seen[k] != h; k++)
            ;
        if (k < seen_n || seen_n == sizeof seen / sizeof seen[0])
            continue;
        seen[seen_n++] = h;
        /* As stored, slots 00 01 11 10; m01 != m10 with both non-zero is
         * what tells the transpose apart (a diagonal matrix only shows
         * that slot 2 is m11). */
        fprintf(stderr, "[BUMP] flip %u stage %d mode %d input %d (mode %d fmt 0x%02X %ux%u)"
                " slots %g %g %g %g (m00 %g m01 %g m10 %g m11 %g)%s scale %g offset %g"
                " fmt 0x%02X %ux%u\n", flip, n, t->mode, is, in->mode, in->color,
                in->width, in->height, t->bump[0], t->bump[1], t->bump[2], t->bump[3],
                t->bump[0], t->bump[1], t->bump[3], t->bump[2],
                t->bump[1] == 0.0f && t->bump[3] == 0.0f ? " diagonal"
                : t->bump[1] != t->bump[3] && t->bump[1] != 0.0f && t->bump[3] != 0.0f
                    ? " transpose-telling" : "",
                t->bump_scale, t->bump_offset, t->color, t->width, t->height);
    }
}

#ifdef XBOXRECOMP_ENHANCE
/* The HUD capture's requests (nv2a_backend_common.h). One guest thread
 * posts and polls, the walker takes; a slot's state is the handover. */
static struct {
    int state;                  /* atomic */
    uint32_t flip;
    char path[NV2A_CAP_PATH];
} s_cap[NV2A_CAP_SLOTS];
int nv2a_cap_live;
static uint32_t s_cap_flips;
static const struct nv2a_cap_kernel *s_cap_k;

void nv2a_cap_set_kernel(const struct nv2a_cap_kernel *k)
{
    __atomic_store_n(&s_cap_k, k, __ATOMIC_RELEASE);
}

const struct nv2a_cap_kernel *nv2a_cap_kernel(void)
{
    return __atomic_load_n(&s_cap_k, __ATOMIC_ACQUIRE);
}

void nv2a_cap_note_flip(uint32_t flip)
{
    __atomic_store_n(&s_cap_flips, flip, __ATOMIC_RELEASE);
}

uint32_t nv2a_cap_flips(void)
{
    return __atomic_load_n(&s_cap_flips, __ATOMIC_ACQUIRE);
}

int nv2a_cap_post(uint32_t flip, const char *path)
{
    size_t n = path ? strlen(path) : NV2A_CAP_PATH;

    if (n >= NV2A_CAP_PATH)
        return -1;
    for (unsigned i = 0; i < NV2A_CAP_SLOTS; i++) {
        if (__atomic_load_n(&s_cap[i].state, __ATOMIC_ACQUIRE) != NV2A_CAP_FREE)
            continue;
        s_cap[i].flip = flip;
        memcpy(s_cap[i].path, path, n + 1);
        __atomic_add_fetch(&nv2a_cap_live, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&s_cap[i].state, NV2A_CAP_LIVE, __ATOMIC_RELEASE);
        return (int)i;
    }
    return -1;
}

int nv2a_cap_poll(int slot, int retract)
{
    int st;

    if (slot < 0 || (unsigned)slot >= NV2A_CAP_SLOTS)
        return -1;
    st = __atomic_load_n(&s_cap[slot].state, __ATOMIC_ACQUIRE);
    if (st == NV2A_CAP_LIVE && retract) {
        int live = NV2A_CAP_LIVE;
        if (__atomic_compare_exchange_n(&s_cap[slot].state, &live, NV2A_CAP_FREE, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_sub_fetch(&nv2a_cap_live, 1, __ATOMIC_RELAXED);
            return NV2A_CAP_DEAD;
        }
        st = live;
    }
    if (st != NV2A_CAP_DONE && st != NV2A_CAP_FAILED && st != NV2A_CAP_DEAD)
        return -1;
    __atomic_store_n(&s_cap[slot].state, NV2A_CAP_FREE, __ATOMIC_RELEASE);
    return st;
}

int nv2a_cap_take(uint32_t flip, char *path, size_t len)
{
    int got = -1;

    for (unsigned i = 0; i < NV2A_CAP_SLOTS; i++) {
        int live = NV2A_CAP_LIVE;
        int32_t d;
        if (__atomic_load_n(&s_cap[i].state, __ATOMIC_ACQUIRE) != NV2A_CAP_LIVE)
            continue;
        d = (int32_t)(s_cap[i].flip - flip);
        if (d > 0 || (d == 0 && got >= 0))
            continue;
        if (!__atomic_compare_exchange_n(&s_cap[i].state, &live,
                                         d == 0 ? NV2A_CAP_TAKEN : NV2A_CAP_DEAD, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;           /* retracted meanwhile */
        __atomic_sub_fetch(&nv2a_cap_live, 1, __ATOMIC_RELAXED);
        if (d == 0) {
            snprintf(path, len, "%s", s_cap[i].path);
            got = (int)i;
        }
    }
    return got;
}

void nv2a_cap_done(int slot, int ok)
{
    if (slot >= 0 && (unsigned)slot < NV2A_CAP_SLOTS)
        __atomic_store_n(&s_cap[slot].state, ok ? NV2A_CAP_DONE : NV2A_CAP_FAILED,
                         __ATOMIC_RELEASE);
}

void nv2a_cap_reset(void)
{
    for (unsigned i = 0; i < NV2A_CAP_SLOTS; i++)
        __atomic_store_n(&s_cap[i].state, NV2A_CAP_FREE, __ATOMIC_RELEASE);
    __atomic_store_n(&nv2a_cap_live, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_cap_flips, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_cap_k, NULL, __ATOMIC_RELEASE);
}

nv2a_flip_hook_fn nv2a_flip_hook_installed;

void nv2a_flip_hook_set(nv2a_flip_hook_fn fn)
{
    __atomic_store_n(&nv2a_flip_hook_installed, fn, __ATOMIC_RELEASE);
}

nv2a_batch_filter_fn nv2a_batch_filter_installed;

void nv2a_batch_filter_set(nv2a_batch_filter_fn fn)
{
    __atomic_store_n(&nv2a_batch_filter_installed, fn, __ATOMIC_RELEASE);
}

int nv2a_batch_filter_ask(const struct nv2a_pb_draw *d, const struct nv2a_pb_gpu *g,
                          const struct nv2a_pb_vsh *v)
{
    /* The hash walks the whole program; programs only change by upload
     * (prog_dwords) or a new start slot, as the backends' shader caches
     * know. Ack thread only, like every caller of on_draw. */
    static struct { int valid; uint32_t dwords, start, hash; } memo;
    struct nv2a_batch_info b;
    nv2a_batch_filter_fn fn = __atomic_load_n(&nv2a_batch_filter_installed, __ATOMIC_ACQUIRE);

    if (!fn)
        return 0;
    memset(&b, 0, sizeof b);
    if (d->program) {
        if (!memo.valid || memo.dwords != v->prog_dwords || memo.start != v->start) {
            memo.hash = nv2a_vsh_program_hash(v, NULL);
            memo.dwords = v->prog_dwords;
            memo.start = v->start;
            memo.valid = 1;
        }
        b.program_hash = memo.hash;
        b.program = 1;
    }
    b.prim = d->prim;
    b.idx_count = d->idx_count;
    b.color_offset = g->color_offset;
    b.surface_w = g->clip_x + g->clip_w;
    b.surface_h = g->clip_y + g->clip_h;
    b.surface_format = g->format;
    b.depth_test = v->depth_enable;
    b.depth_write = v->depth_mask;
    b.stencil_test = v->stencil_enable;
    b.alpha_test = v->atest_enable;
    b.blend = g->blend_enable != 0;
    b.blend_sfactor = g->blend_sfactor;
    b.blend_dfactor = g->blend_dfactor;
    b.color_keep = g->color_keep;
    b.flip = g->flips;
    b.present_offset = nv2a_pb_present_state()->offset;
    b.draw = d;
    return fn(&b) != 0;
}
#endif

int nv2a_aspect_uv_tracks(const float (*xy)[2], const float (*uv)[2], uint32_t n, float su,
                          float sv, uint32_t w, uint32_t h)
{
    float lo[2], hi[2], dlo[2], dhi[2], sum[2] = {0, 0};
    uint32_t i, a;

    if (!n)
        return 0;
    for (i = 0; i < n; i++) {
        float d[2];
        d[0] = uv[i][0] * su - xy[i][0];
        d[1] = uv[i][1] * sv - xy[i][1];
        if (!isfinite(d[0]) || !isfinite(d[1]))
            return 0;
        for (a = 0; a < 2; a++) {
            if (!i || xy[i][a] < lo[a]) lo[a] = xy[i][a];
            if (!i || xy[i][a] > hi[a]) hi[a] = xy[i][a];
            if (!i || d[a] < dlo[a]) dlo[a] = d[a];
            if (!i || d[a] > dhi[a]) dhi[a] = d[a];
            sum[a] += d[a];
        }
    }
    for (a = 0; a < 2; a++) {
        float frame = (float)(a ? h : w);
        if (dhi[a] - dlo[a] > (hi[a] - lo[a]) / 8.0f + 2.0f)
            return 0;
        if (fabsf(sum[a] / (float)n) > frame / 16.0f)
            return 0;
    }
    return 1;
}

/* ---- native vertex streams (the stream planner) ------------------------ */

static uint32_t vs_swz(uint32_t c)
{
    return (c & 0xFF00FF00u) | (c >> 16 & 0xFFu) | (c & 0xFFu) << 16;
}

int nv2a_vstream_plan(const struct nv2a_pb_draw *d, const int *slot, uint32_t n,
                      const float (*inl)[4], const uint8_t *mem, uint32_t hi,
                      unsigned caps, struct nv2a_vstream_plan *p)
{
    uint32_t i, at = 0, key = 2166136261u, nlive = 0, nnat = 0, s = 0;
    uintptr_t base = UINTPTR_MAX;
    int block = 1;

    if (n > sizeof p->in / sizeof p->in[0])
        return 0;
    p->n = n;
    p->block = NULL;
    p->span = 0;
    p->gstride = 0;
    p->swz = 0;
    p->xmask = 0;
    for (i = 0; i < n; i++) {
        struct nv2a_vstream_in *q = &p->in[i];
        const VertexAttr *a = &d->attr[slot[i]];
        uint32_t comp = 4, bytes = 0, off = a->offset;
        int typed = a->type == NV2A_VTX_D3DCOLOR || a->type == NV2A_VTX_FLOAT
                    || a->type == NV2A_VTX_UBYTE || a->type == NV2A_VTX_S1
                    || a->type == NV2A_VTX_S32K || a->type == NV2A_VTX_CMP;

        memset(q, 0, sizeof *q);
        q->src = (uint32_t)slot[i];
        memcpy(q->value, inl[slot[i]], sizeof q->value);
        q->ilim = UINT32_MAX;
        /* fetch's "no value": the inline one for every vertex */
        if (!a->size || !typed || (!d->inline_data && !off))
            continue;
        bytes = nv2a_vtx_bytes(a->type, a->size, &comp);
        q->ptr = d->inline_data ? (const uint8_t *)d->inline_buf + off : mem + off;
        q->astride = a->stride;
        q->bytes = bytes;
        q->type = a->type;
        q->asize = a->size;
        if (d->inline_data) {
            if ((size_t)off + bytes > d->inline_bytes)
                continue;
            if (a->stride)
                q->ilim = (uint32_t)((d->inline_bytes - off - bytes) / a->stride);
        }
        if (!a->stride) {
            /* one element for every vertex (pb_stride0) */
            float f[4];
            if (nv2a_vtx_decode(a->type, a->size, q->ptr, f))
                memcpy(q->value, f, sizeof f);
            continue;
        }
        q->size = (uint8_t)(a->size < 4 ? a->size : 4);
        switch (a->type) {
        case NV2A_VTX_D3DCOLOR:
            q->fmt = caps & NV2A_VSTREAM_BGRA ? NV2A_VFMT_BGRA8N : NV2A_VFMT_RGBA8N;
            q->size = 4;
            break;
        case NV2A_VTX_FLOAT: q->fmt = NV2A_VFMT_F32; break;
        case NV2A_VTX_UBYTE: q->fmt = NV2A_VFMT_U8N; break;
        case NV2A_VTX_S1:    q->fmt = NV2A_VFMT_S16N; break;
        case NV2A_VTX_S32K:  q->fmt = NV2A_VFMT_S16; break;
        default:             q->fmt = NV2A_VFMT_F32X4; q->size = 4; break;
        }
        /* an inline payload shorter than the vertex range: per vertex, as
         * fetch, the inline value past its end */
        if (hi > q->ilim) {
            q->fmt = NV2A_VFMT_F32X4;
            q->size = 4;
        }
        nlive++;
        if (q->fmt == NV2A_VFMT_F32X4)
            continue;   /* decoded beside the block, not read from it */
        nnat++;
        if ((s && a->stride != s) || a->stride % 4u || a->stride > 2048u)
            block = 0;
        s = a->stride;
        if ((uintptr_t)q->ptr < base)
            base = (uintptr_t)q->ptr;
    }
    if (!nlive) {
        p->stride = 0;
        p->key = key ^ n;
        return 1;
    }
    /* One interleaved guest array: its vertex starts the host's when every
     * input the host reads lies inside one stride from the lowest and keeps
     * its own alignment there (the host vertex starts at a multiple of 4).
     * What the host cannot read (BLiNX 1's CMP normals inside its 28- and
     * 108-byte vertices) follows it as float4s. */
    if (!nnat)
        block = 0;
    for (i = 0; block && i < n; i++) {
        const struct nv2a_vstream_in *q = &p->in[i];
        uintptr_t rel;
        uint32_t al;
        if (q->fmt == NV2A_VFMT_CONST || q->fmt == NV2A_VFMT_F32X4)
            continue;
        rel = (uintptr_t)q->ptr - base;
        al = q->fmt == NV2A_VFMT_F32 ? 4u
           : (q->fmt == NV2A_VFMT_S16N || q->fmt == NV2A_VFMT_S16) ? 2u : 1u;
        if (rel + q->bytes > s || rel % al)
            block = 0;
        else if (rel + q->bytes > p->span)
            p->span = (uint32_t)(rel + q->bytes);
    }
    if (block)
        at = s;
    for (i = 0; i < n; i++) {
        struct nv2a_vstream_in *q = &p->in[i];
        if (q->fmt == NV2A_VFMT_CONST)
            continue;
        if (block && q->fmt != NV2A_VFMT_F32X4) {
            q->off = (uint16_t)((uintptr_t)q->ptr - base);
        } else {
            q->off = (uint16_t)at;
            switch (q->fmt) {
            case NV2A_VFMT_F32:   at += 4u * q->size; break;
            case NV2A_VFMT_S16N:
            case NV2A_VFMT_S16:   at += (2u * q->size + 3u) & ~3u; break;
            case NV2A_VFMT_F32X4: at += 16u; p->xmask |= 1u << i; break;
            default:              at += 4u; break;   /* U8N, RGBA8N, BGRA8N */
            }
        }
        if (q->fmt == NV2A_VFMT_RGBA8N)
            p->swz |= 1u << i;
    }
    if (block) {
        p->block = (const uint8_t *)base;
        p->gstride = s;
    } else {
        p->span = 0;
        p->xmask = 0;
    }
    p->stride = at;
    for (i = 0; i < n; i++) {
        const struct nv2a_vstream_in *q = &p->in[i];
        uint32_t w = (uint32_t)q->fmt | (uint32_t)q->size << 8 | (uint32_t)q->off << 16;
        key = (key ^ w) * 16777619u;
    }
    p->key = (key ^ p->stride) * 16777619u;
    return 1;
}

static void vs_x4(const struct nv2a_vstream_in *q, uint32_t idx, uint8_t *o)
{
    float f[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (idx > q->ilim || !nv2a_vtx_decode(q->type, q->asize, q->ptr + (size_t)idx * q->astride, f))
        memcpy(f, q->value, sizeof f);
    memcpy(o, f, sizeof f);
}

void nv2a_vstream_fill(const struct nv2a_vstream_plan *p, uint32_t lo, uint32_t count,
                       uint8_t *dst)
{
    uint32_t v, i;

    if (!p->stride || !count)
        return;
    if (p->block && p->stride == p->gstride) {
        const uint8_t *src = p->block + (size_t)lo * p->stride;
        memcpy(dst, src, (size_t)(count - 1u) * p->stride + p->span);
        if (p->swz)
            for (v = 0; v < count; v++)
                for (i = 0; i < p->n; i++)
                    if (p->swz >> i & 1u) {
                        uint32_t c;
                        size_t o = (size_t)v * p->stride + p->in[i].off;
                        memcpy(&c, src + o, 4);
                        c = vs_swz(c);
                        memcpy(dst + o, &c, 4);
                    }
        return;
    }
    if (p->block) {
        /* the guest vertex, then the float4s decoded after it */
        for (v = 0; v < count; v++) {
            const uint8_t *src = p->block + (size_t)(lo + v) * p->gstride;
            uint8_t *o = dst + (size_t)v * p->stride;
            memcpy(o, src, v + 1u < count ? p->gstride : p->span);
            for (i = 0; i < p->n; i++) {
                if (p->swz >> i & 1u) {
                    uint32_t c;
                    memcpy(&c, src + p->in[i].off, 4);
                    c = vs_swz(c);
                    memcpy(o + p->in[i].off, &c, 4);
                } else if (p->xmask >> i & 1u) {
                    vs_x4(&p->in[i], lo + v, o + p->in[i].off);
                }
            }
        }
        return;
    }
    /* Vertex by vertex, built on the stack and stored whole: dst may be
     * write-combined memory, where scattered stores cost. */
    for (v = 0; v < count; v++) {
        uint8_t t[16 * 16];
        uint32_t idx = lo + v;
        for (i = 0; i < p->n; i++) {
            const struct nv2a_vstream_in *q = &p->in[i];
            const uint8_t *s;
            uint8_t *o = t + q->off;
            if (q->fmt == NV2A_VFMT_CONST)
                continue;
            s = q->ptr + (size_t)idx * q->astride;
            switch (q->fmt) {
            case NV2A_VFMT_F32:
                memcpy(o, s, 4u * q->size);
                break;
            case NV2A_VFMT_U8N:
                memcpy(o, s, q->size);
                break;
            case NV2A_VFMT_BGRA8N:
                memcpy(o, s, 4);
                break;
            case NV2A_VFMT_RGBA8N: {
                uint32_t c;
                memcpy(&c, s, 4);
                c = vs_swz(c);
                memcpy(o, &c, 4);
                break;
            }
            case NV2A_VFMT_S16N:
            case NV2A_VFMT_S16:
                memcpy(o, s, 2u * q->size);
                break;
            default:   /* F32X4 */
                vs_x4(q, idx, o);
                break;
            }
        }
        memcpy(dst + (size_t)v * p->stride, t, p->stride);
    }
}

/* det.pipe from the config layer (enhance.c), for the walk
 * (nv2a_pb_scan.c) to take at its first deterministic pass. It lives here,
 * not with the walk, so the enhance layer links without the kernel (the
 * enhance and mod tests). -1: never set, RECOMP_DET_PIPE alone decides. */
static int s_det_pipe_cfg = -1;

void nv2a_pb_det_pipe_set(int on)
{
    s_det_pipe_cfg = on != 0;
}

int nv2a_pb_det_pipe_cfg(void)
{
    return s_det_pipe_cfg;
}
