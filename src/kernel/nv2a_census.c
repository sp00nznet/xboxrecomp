/* The renderer census (nv2a_census.h). */
#include "nv2a_census.h"
#include "nv2a_backend_common.h"
#include "nv2a_pb_state.h"
#include "recomp_env.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

int nv2a_census_on;
static int s_every_flip;
static int s_keys;   /* =keys: each new shader key's words, once */

#define CENSUS_WINDOW 300u

/* A distinct shader key: when it was last seen, so one table counts the
 * keys of the run, of the 300-flip window and of the flip. */
struct census_key {
    uint64_t hash;
    uint32_t flip, window;
    uint64_t batches;
};
#define KEYS_CAP 4096u
struct census_keys {
    struct census_key k[KEYS_CAP];
    uint32_t total, in_window, in_flip, full;
};
static struct census_keys s_vs, s_ps;

/* Batches (guest batches, as the flip log counts them) that use each
 * feature, since the start of the run. */
enum {
    F_PROGRAM, F_FIXED, F_RC, F_BASIC, F_SIGNED, F_YUV, F_HEX, F_W_DEPTH, F_SHADOW, F_CUBE,
    F_ATEST, F_FOG, F_STENCIL, F_BLEND, F_BLEND_SIGNED, F_BLEND_MINMAX, F_BLEND_SUB,
    F_BLEND_CONST, F_MASK_PARTIAL, F_MASK_NONE, F_DEPTH_TEST, F_DEPTH_WRITE, F_POLY_OFFSET,
    F_CLIP_KILL, F_CULL_BOTH, F_ZCLAMP, F_Z_FLOAT, F_SPECULAR, F_LIGHTING, F_POINTS, F_LINES,
    F_QUADS, F_POLYGON, F_INLINE, F_COUNTING, F_N
};
static const char *const k_feat[F_N] = {
    "program", "fixed", "combiners", "basic_ps", "signed_tex", "yuv_csc", "hex_detile",
    "w_depth", "shadow_cmp", "cube", "alpha_test", "fog", "stencil", "blend", "blend_signed",
    "blend_minmax", "blend_sub", "blend_const", "mask_partial", "mask_none", "depth_test",
    "depth_write", "poly_offset", "clip_kill", "cull_both", "zclamp", "z_float", "specular",
    "lighting", "points", "lines", "quads", "polygon", "inline", "occ_counting"
};
static uint64_t s_feat[F_N];
static uint64_t s_mode[32];      /* batches with a stage in each texture-shader mode */
static uint64_t s_rc_stages[9];  /* combiner batches by general-stage count */
static uint64_t s_tex_fmt[128];  /* textures decoded, by NV097 colour format */
static const char *const k_mode[19] = {
    "none", "2d", "3d", "cube", "passthru", "clipplane", "bumpenv", "bumpenv_lum", "brdf",
    "dot_st", "dot_zw", "dot_rflct_diff", "dot_rflct_spec", "dot_str_3d", "dot_str_cube",
    "dependent_ar", "dependent_gb", "dotproduct", "dot_rflct_spec_const"
};
static const char *const k_wb[NV2A_WB_N] = {
    "flip", "decode", "evict", "overlap", "grow", "free", "blit", "sync", "scale"
};
static const char *const k_ev[NV2A_EV_N] = {
    "rtt", "self_copy", "win_copy", "depth_tex", "blit_gpu", "blit_guest", "clear"
};

/* This flip's figures, and the window's sums and peaks over them. */
static struct {
    uint64_t batches, draws, tex_bytes, tex_n, wb_n, wb_bytes, occ;
} s_flip;
static struct {
    uint32_t flips;
    uint64_t batches, draws, tex_bytes, tex_n, wb_n, wb_bytes, occ, vs_flip, ps_flip;
    uint64_t batches_max, tex_bytes_max, vs_flip_max, ps_flip_max;
} s_win;
static uint64_t s_wb[NV2A_WB_N], s_wb_bytes[NV2A_WB_N], s_ev[NV2A_EV_N];
static uint64_t s_tex_bytes, s_tex_n;
/* Occlusion: reports, zero counts, and the non-zero counts' spread. A title
 * that only tests count != 0 sees the same with a boolean answer. */
static uint64_t s_occ, s_occ_zero;
static uint32_t s_occ_min = 0xFFFFFFFFu, s_occ_max;
#define OCC_VALS 64u
static uint32_t s_occ_val[OCC_VALS];
static uint32_t s_occ_nval, s_occ_more;
static uint32_t s_cur_flip = 1, s_cur_window = 1;

void nv2a_census_init(void)
{
    const char *e = recomp_env(RENV_PB_CENSUS);
    nv2a_census_on = e != NULL;
    s_every_flip = e && !strcmp(e, "all");
    s_keys = e && !strcmp(e, "keys");
    nv2a_occ_census = nv2a_census_on ? nv2a_census_occ : NULL;
}

static uint64_t fnv64(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0xCBF29CE484222325ull;
    while (n--) {
        h ^= *b++;
        h *= 0x100000001B3ull;
    }
    return h ? h : 1;
}

static void key_note(struct census_keys *t, uint64_t hash, uint32_t batches)
{
    uint32_t i = (uint32_t)(hash ^ hash >> 32) & (KEYS_CAP - 1u), n;
    for (n = 0; n < KEYS_CAP; n++, i = (i + 1u) & (KEYS_CAP - 1u)) {
        struct census_key *k = &t->k[i];
        if (!k->hash) {
            k->hash = hash;
            t->total++;
        } else if (k->hash != hash) {
            continue;
        }
        if (k->window != s_cur_window) {
            k->window = s_cur_window;
            t->in_window++;
        }
        if (k->flip != s_cur_flip) {
            k->flip = s_cur_flip;
            t->in_flip++;
        }
        k->batches += batches;
        return;
    }
    t->full++;
}

/* =keys: whether a key is new to t, noting it. The tables are their own,
 * so the window counts above are untouched. */
static int key_new(struct census_keys *t, uint64_t hash)
{
    uint32_t i = (uint32_t)(hash ^ hash >> 32) & (KEYS_CAP - 1u), n;
    for (n = 0; n < KEYS_CAP; n++, i = (i + 1u) & (KEYS_CAP - 1u)) {
        if (t->k[i].hash == hash)
            return 0;
        if (!t->k[i].hash) {
            t->k[i].hash = hash;
            return 1;
        }
    }
    return 0;
}

/* =keys: each distinct combiner key with the alpha test enable (the GLES
 * backend keys its discard on it, design D7) and each distinct vertex
 * program, once, as a `[PB-CENSUS] ps-key` or `vs-prog` line. The lines are
 * what tests/d3d8_glsl_split reads (GLSL_CENSUS_KEYS) to compile the GLSL
 * a game's scene needs on a host's real driver. They hold the game's
 * programs: keep such logs out of any public repo. */
static struct census_keys s_kps, s_kvs;
static void census_keys(const struct nv2a_pb_draw *d, const uint32_t *ps_key, uint32_t vs_hash,
                        const struct nv2a_pb_vsh *v)
{
    char line[NV2A_VSH_SLOTS * 4 * 9 + 64];
    int k, n, at;
    if (ps_key) {
        uint32_t w[40];
        w[0] = v->atest_enable != 0;
        memcpy(w + 1, ps_key, 39 * sizeof *ps_key);
        if (key_new(&s_kps, fnv64(w, sizeof w))) {
            at = snprintf(line, sizeof line, "[PB-CENSUS] ps-key %u", w[0]);
            for (k = 1; k < 40; k++)
                at += snprintf(line + at, sizeof line - (size_t)at, " %08X", w[k]);
            fprintf(stderr, "%s\n", line);
        }
    }
    if (d->program && vs_hash && key_new(&s_kvs, vs_hash)) {
        /* from the start slot to the one with the final flag (word 3 bit 0) */
        for (n = 0; v->start + (uint32_t)n < NV2A_VSH_SLOTS; )
            if (v->prog[v->start + (uint32_t)n++][3] & 1u)
                break;
        at = snprintf(line, sizeof line, "[PB-CENSUS] vs-prog %08X %d", vs_hash, n);
        for (k = 0; k < n * 4; k++)
            at += snprintf(line + at, sizeof line - (size_t)at, " %08X",
                           v->prog[v->start + (uint32_t)(k / 4)][k % 4]);
        fprintf(stderr, "%s\n", line);
    }
}

void nv2a_census_draw(const struct nv2a_pb_draw *d, const uint32_t *ps_key, uint32_t vs_hash,
                      int counting)
{
    const struct nv2a_pb_vsh *v;
    const struct nv2a_pb_gpu *g;
    uint32_t b, k;
    int f[F_N];

    if (!nv2a_census_on)
        return;
    v = nv2a_pb_vsh_state();
    g = nv2a_pb_gpu_state();
    b = d->batches ? d->batches : 1u;
    s_flip.batches += b;
    s_flip.draws++;
    key_note(&s_vs, d->program ? (vs_hash ? vs_hash : 1u) : 0x10000000000ull, b);
    key_note(&s_ps, ps_key ? fnv64(ps_key, 39 * sizeof *ps_key) : 0x20000000000ull, b);
    if (s_keys)
        census_keys(d, ps_key, vs_hash, v);

    memset(f, 0, sizeof f);
    f[F_PROGRAM] = d->program != 0;
    f[F_FIXED] = !d->program;
    f[F_RC] = ps_key != NULL;
    f[F_BASIC] = ps_key == NULL;
    if (ps_key) {
        /* The key's words (nv2a_pb_metal.m fs_select_body): 32 the control
         * word, 35 the stage modes, 36 the variant bits, 37 the inputs and
         * cube binds, 38 the shadow-map stages. */
        uint32_t stages = ps_key[32] & 0xFFu;
        s_rc_stages[stages > 8 ? 8 : stages] += b;
        for (k = 0; k < 4; k++)
            s_mode[ps_key[35] >> (5 * k) & 31u] += b;
        f[F_SIGNED] = (ps_key[36] >> 8 & 0xFFFFu) != 0;
        f[F_YUV] = (ps_key[36] >> 6 & 1u) != 0;
        f[F_HEX] = (ps_key[36] >> 5 & 1u) != 0;
        f[F_W_DEPTH] = (ps_key[36] >> 3 & 1u) != 0;
        f[F_SHADOW] = ps_key[38] != 0;
        f[F_CUBE] = (ps_key[37] >> 28) != 0;
    }
    f[F_ATEST] = v->atest_enable != 0;
    f[F_FOG] = v->fog_enable != 0;
    f[F_STENCIL] = v->stencil_enable != 0;
    f[F_BLEND] = g->blend_enable != 0;
    if (g->blend_enable) {
        f[F_BLEND_SIGNED] = g->blend_equation == 0xF005u || g->blend_equation == 0xF006u;
        f[F_BLEND_MINMAX] = g->blend_equation == 0x8007u || g->blend_equation == 0x8008u;
        f[F_BLEND_SUB] = g->blend_equation == 0x800Au || g->blend_equation == 0x800Bu;
        /* CONSTANT_COLOR .. ONE_MINUS_CONSTANT_ALPHA */
        f[F_BLEND_CONST] = (g->blend_sfactor >= 0x8001u && g->blend_sfactor <= 0x8004u)
                        || (g->blend_dfactor >= 0x8001u && g->blend_dfactor <= 0x8004u);
    }
    f[F_MASK_PARTIAL] = g->color_keep != 0 && g->color_keep != 0xFFFFFFFFu;
    f[F_MASK_NONE] = g->color_keep == 0xFFFFFFFFu;
    f[F_DEPTH_TEST] = v->depth_enable != 0;
    f[F_DEPTH_WRITE] = v->depth_enable && v->depth_mask;
    f[F_POLY_OFFSET] = v->poly_offset != 0;
    f[F_CLIP_KILL] = ps_key && v->clip_plane_mode != 0
                  && ((ps_key[35] & 31u) == 5u || (ps_key[35] >> 5 & 31u) == 5u
                      || (ps_key[35] >> 10 & 31u) == 5u || (ps_key[35] >> 15 & 31u) == 5u);
    f[F_CULL_BOTH] = v->cull_enable && v->cull_face == 0x408u;
    f[F_ZCLAMP] = (v->zminmax_ctl >> 4 & 0xFu) != 0;
    f[F_Z_FLOAT] = (v->control0 >> 12 & 1u) != 0;
    f[F_SPECULAR] = v->spec_enable != 0;
    f[F_LIGHTING] = !d->program && v->light_ctl != 0;
    f[F_POINTS] = d->prim == NV_PRIM_POINTS;
    f[F_LINES] = d->prim >= NV_PRIM_LINES && d->prim <= NV_PRIM_LINE_STRIP;
    f[F_QUADS] = d->prim == NV_PRIM_QUADS || d->prim == NV_PRIM_QUAD_STRIP;
    f[F_POLYGON] = d->prim == NV_PRIM_POLYGON;
    f[F_INLINE] = d->inline_data != 0;
    f[F_COUNTING] = counting != 0;
    for (k = 0; k < F_N; k++)
        if (f[k])
            s_feat[k] += b;
}

void nv2a_census_tex(uint32_t color, uint64_t bytes)
{
    if (!nv2a_census_on)
        return;
    s_flip.tex_bytes += bytes;
    s_flip.tex_n++;
    s_tex_bytes += bytes;
    s_tex_n++;
    s_tex_fmt[color & 127u]++;
}

void nv2a_census_wb(enum nv2a_census_wb why, uint64_t bytes)
{
    if (!nv2a_census_on || (unsigned)why >= NV2A_WB_N)
        return;
    s_wb[why]++;
    s_wb_bytes[why] += bytes;
    s_flip.wb_n++;
    s_flip.wb_bytes += bytes;
}

void nv2a_census_event(enum nv2a_census_ev ev)
{
    if (nv2a_census_on && (unsigned)ev < NV2A_EV_N)
        s_ev[ev]++;
}

void nv2a_census_occ(uint32_t count)
{
    uint32_t i;
    if (!nv2a_census_on)
        return;
    s_occ++;
    s_flip.occ++;
    if (!count) {
        s_occ_zero++;
        return;
    }
    if (count < s_occ_min)
        s_occ_min = count;
    if (count > s_occ_max)
        s_occ_max = count;
    for (i = 0; i < s_occ_nval; i++)
        if (s_occ_val[i] == count)
            return;
    if (s_occ_nval < OCC_VALS)
        s_occ_val[s_occ_nval++] = count;
    else
        s_occ_more++;
}

/* Appends to a line, which stops growing once full. */
static int put(char *line, int n, size_t cap, const char *fmt, ...)
{
    va_list ap;
    int k;
    if (n < 0 || (size_t)n >= cap)
        return n;
    va_start(ap, fmt);
    k = vsnprintf(line + n, cap - (size_t)n, fmt, ap);
    va_end(ap);
    return k < 0 ? n : n + k;
}

static void census_print(uint32_t flip)
{
    char line[4096];
    double fl = s_win.flips ? (double)s_win.flips : 1.0;
    uint32_t i;
    int n;

    fprintf(stderr, "[PB-CENSUS] flips %u-%u: batches/flip %.0f (max %llu), draws/flip %.0f;"
            " vs keys %u in window, %u in run, %.1f/flip (max %llu); ps keys %u in window,"
            " %u in run, %.1f/flip (max %llu)%s; tex decoded %.1f KB/flip (max %.1f KB),"
            " %.1f textures/flip; write-backs %.2f/flip %.1f KB/flip; occ reports %.2f/flip\n",
            flip + 1u - s_win.flips, flip, (double)s_win.batches / fl,
            (unsigned long long)s_win.batches_max, (double)s_win.draws / fl, s_vs.in_window,
            s_vs.total, (double)s_win.vs_flip / fl, (unsigned long long)s_win.vs_flip_max,
            s_ps.in_window, s_ps.total, (double)s_win.ps_flip / fl,
            (unsigned long long)s_win.ps_flip_max,
            s_vs.full || s_ps.full ? " (key table full)" : "",
            (double)s_win.tex_bytes / fl / 1024.0, (double)s_win.tex_bytes_max / 1024.0,
            (double)s_win.tex_n / fl, (double)s_win.wb_n / fl,
            (double)s_win.wb_bytes / fl / 1024.0, (double)s_win.occ / fl);

    n = snprintf(line, sizeof line, "[PB-CENSUS] run batches by feature:");
    for (i = 0; i < F_N; i++)
        if (s_feat[i])
            n = put(line, n, sizeof line, " %s %llu", k_feat[i], (unsigned long long)s_feat[i]);
    n = put(line, n, sizeof line, "; stage modes:");
    for (i = 0; i < 32; i++)
        if (s_mode[i])
            n = put(line, n, sizeof line, " %s %llu", i < 19 ? k_mode[i] : "?",
                    (unsigned long long)s_mode[i]);
    n = put(line, n, sizeof line, "; combiner stages:");
    for (i = 0; i < 9; i++)
        if (s_rc_stages[i])
            n = put(line, n, sizeof line, " %u:%llu", i, (unsigned long long)s_rc_stages[i]);
    fprintf(stderr, "%s\n", line);

    n = snprintf(line, sizeof line, "[PB-CENSUS] run targets:");
    for (i = 0; i < NV2A_EV_N; i++)
        n = put(line, n, sizeof line, " %s %llu", k_ev[i], (unsigned long long)s_ev[i]);
    n = put(line, n, sizeof line, "; write-backs:");
    for (i = 0; i < NV2A_WB_N; i++)
        if (s_wb[i])
            n = put(line, n, sizeof line, " %s %llu (%.1f MB)", k_wb[i],
                    (unsigned long long)s_wb[i], (double)s_wb_bytes[i] / 1048576.0);
    n = put(line, n, sizeof line, "; occ %llu reports, %llu zero", (unsigned long long)s_occ,
            (unsigned long long)s_occ_zero);
    if (s_occ > s_occ_zero)
        n = put(line, n, sizeof line, ", non-zero %u..%u in %u%s distinct values", s_occ_min,
                s_occ_max, s_occ_nval, s_occ_more ? "+" : "");
    fprintf(stderr, "%s\n", line);

    n = snprintf(line, sizeof line, "[PB-CENSUS] run textures: %llu decoded, %.1f MB; by format:",
                 (unsigned long long)s_tex_n, (double)s_tex_bytes / 1048576.0);
    for (i = 0; i < 128; i++)
        if (s_tex_fmt[i])
            n = put(line, n, sizeof line, " 0x%02X:%u", i, s_tex_fmt[i] > 0xFFFFFFFFu
                    ? 0xFFFFFFFFu : (unsigned)s_tex_fmt[i]);
    fprintf(stderr, "%s\n", line);
    memset(&s_win, 0, sizeof s_win);
    s_vs.in_window = s_ps.in_window = 0;
    s_cur_window++;
}

void nv2a_census_flip(uint32_t flip)
{
    if (!nv2a_census_on)
        return;
    if (s_every_flip)
        fprintf(stderr, "[PB-CENSUS] flip %u batches %llu draws %llu vs %u ps %u tex %llu"
                " (%llu bytes) wb %llu (%llu bytes) occ %llu\n", flip,
                (unsigned long long)s_flip.batches, (unsigned long long)s_flip.draws,
                s_vs.in_flip, s_ps.in_flip, (unsigned long long)s_flip.tex_n,
                (unsigned long long)s_flip.tex_bytes, (unsigned long long)s_flip.wb_n,
                (unsigned long long)s_flip.wb_bytes, (unsigned long long)s_flip.occ);
    s_win.flips++;
    s_win.batches += s_flip.batches;
    s_win.draws += s_flip.draws;
    s_win.tex_bytes += s_flip.tex_bytes;
    s_win.tex_n += s_flip.tex_n;
    s_win.wb_n += s_flip.wb_n;
    s_win.wb_bytes += s_flip.wb_bytes;
    s_win.occ += s_flip.occ;
    s_win.vs_flip += s_vs.in_flip;
    s_win.ps_flip += s_ps.in_flip;
    if (s_flip.batches > s_win.batches_max)
        s_win.batches_max = s_flip.batches;
    if (s_flip.tex_bytes > s_win.tex_bytes_max)
        s_win.tex_bytes_max = s_flip.tex_bytes;
    if (s_vs.in_flip > s_win.vs_flip_max)
        s_win.vs_flip_max = s_vs.in_flip;
    if (s_ps.in_flip > s_win.ps_flip_max)
        s_win.ps_flip_max = s_ps.in_flip;
    memset(&s_flip, 0, sizeof s_flip);
    s_vs.in_flip = s_ps.in_flip = 0;
    s_cur_flip++;
    if (s_win.flips >= CENSUS_WINDOW)
        census_print(flip);
}
