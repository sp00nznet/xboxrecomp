/*
 * nv2a_glyph_pages.c - glyph-cache pages at the render scale
 * (nv2a_glyph_pages.h).
 */
#include "nv2a_glyph_pages.h"
#include "nv2a_backend_common.h"
#include "nv2a_host_image.h"
#include "nv2a_tex_pack.h"
#include "nv2a_xbr.h"
#include "../d3d/d3d8_swizzle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct glyph_row {
    uint64_t key;
    const uint8_t *img;     /* the first scale's image; the others follow */
};

static uint8_t *s_file;
static struct glyph_row *s_rows;
static unsigned s_count;
static uint32_t s_page_w, s_page_h, s_fmt, s_cell_w, s_cell_h, s_gw, s_gh, s_max;
static unsigned s_nscales, s_scales[NV2A_GLYPH_SCALES];
static uint8_t s_ramp[4];
static int s_registered, s_trace;
static struct nv2a_glyph_pages_stats s_stats;

/* A page's composition under any palette, keyed by its swizzled index
 * bytes and the scale. A palette animation (a blinking prompt, a fade)
 * re-uploads the same indices every flip; with the levels kept it costs
 * one LUT pass instead of an unswizzle, a shape check, a lookup per cell
 * and the copy (the pack's recolour cache keeps its planes for the same
 * reason). A declined page is kept too, so a P8 texture of the page's size
 * that is not a glyph page is not unswizzled again on every palette. A few
 * slots: AM's text uses two pages. */
#define GLYPH_SLOTS 4
enum { CELL_EMPTY, CELL_FOUND, CELL_XBR };
struct glyph_slot {
    uint64_t key;           /* nv2a_tex_hash of the swizzled page */
    unsigned scale, stamp;  /* stamp: last use, 0 = free */
    int declined;
    unsigned found, unknown, empty;
    uint8_t *idx;           /* unswizzled indices, for the xBR cells */
    uint8_t *lv;            /* ramp levels at scale, CELL_FOUND cells only */
    uint8_t *cell;          /* CELL_* per cell, row-major */
    size_t idx_cap, lv_cap, cell_cap;
};
static struct glyph_slot s_slots[GLYPH_SLOTS];
static unsigned s_stamp;
static uint32_t *s_out;
static size_t s_out_cap;

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16)
           | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int pow2(uint32_t v)
{
    return v && !(v & (v - 1));
}

static int provide(const uint8_t *mem, const struct nv2a_stage *t, uint64_t hash,
                   unsigned scale, struct nv2a_host_image *out, void *user);

void nv2a_glyph_pages_unload(void)
{
    unsigned k;
    if (s_registered) {
        nv2a_host_image_remove(provide, NULL);
        s_registered = 0;
    }
    for (k = 0; k < GLYPH_SLOTS; k++) {
        free(s_slots[k].idx);
        free(s_slots[k].lv);
        free(s_slots[k].cell);
    }
    memset(s_slots, 0, sizeof s_slots);
    s_stamp = 0;
    free(s_out);
    s_out = NULL;
    s_out_cap = 0;
    free(s_file);
    free(s_rows);
    s_file = NULL;
    s_rows = NULL;
    s_count = 0;
    s_nscales = 0;
    memset(&s_stats, 0, sizeof s_stats);
}

#define FAIL(...) do { snprintf(err, errlen, __VA_ARGS__); goto fail; } while (0)

int nv2a_glyph_pages_load(const char *path, char *err, size_t errlen)
{
    FILE *f;
    uint8_t *d = NULL;
    struct glyph_row *rows = NULL;
    long len;
    uint32_t ver, n, i, k, fmt, pw, ph, cw, ch, gw, gh, mx, ns;
    unsigned sc[NV2A_GLYPH_SCALES];
    size_t per = 0;

    nv2a_glyph_pages_unload();
    f = path && *path ? nv2a_tex_pack_fopen(path) : NULL;
    if (!f) {
        snprintf(err, errlen, "cannot open");
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < (long)NV2A_GLYPH_HDR
            || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        snprintf(err, errlen, "too short");
        return -1;
    }
    d = (uint8_t *)malloc((size_t)len);
    if (!d || fread(d, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        free(d);
        snprintf(err, errlen, "cannot read");
        return -1;
    }
    fclose(f);
    if (memcmp(d, NV2A_GLYPH_MAGIC, 4) != 0)
        FAIL("not a glyph file");
    ver = rd32(d + 4);
    if (ver != NV2A_GLYPH_VERSION)
        FAIL("version %u (this runtime reads %u)", ver, NV2A_GLYPH_VERSION);
    pw = rd32(d + 8);
    ph = rd32(d + 12);
    fmt = rd32(d + 16);
    cw = rd32(d + 20);
    ch = rd32(d + 24);
    gw = rd32(d + 28);
    gh = rd32(d + 32);
    mx = rd32(d + 36);
    ns = rd32(d + 40);
    n = rd32(d + 60);
    /* P8 is the one format whose texels are indices: what a glyph cache
     * of palette levels needs. */
    if (fmt != NV2A_TEX_P8)
        FAIL("format 0x%02X (P8, 0x0B, only)", fmt);
    if (!pow2(pw) || !pow2(ph) || pw > 4096 || ph > 4096)
        FAIL("page %ux%u (powers of two up to 4096)", pw, ph);
    if (!cw || !ch || cw > pw || ch > ph || !gw || !gh || gw > cw || gh > ch)
        FAIL("cell %ux%u, glyph %ux%u on a %ux%u page", cw, ch, gw, gh, pw, ph);
    /* The compositor's per-cell buffers hold 64x64. */
    if (cw > 64 || ch > 64)
        FAIL("cell %ux%u (64x64 at most)", cw, ch);
    if (mx > 255)
        FAIL("max index %u", mx);
    if (!ns || ns > NV2A_GLYPH_SCALES)
        FAIL("%u scales (1 to %u)", ns, NV2A_GLYPH_SCALES);
    for (k = 0; k < ns; k++) {
        sc[k] = rd32(d + 44 + 4 * k);
        if (sc[k] < 2 || sc[k] > 16 || (k && sc[k] <= sc[k - 1]))
            FAIL("scales must rise within 2..16");
        per += (size_t)cw * sc[k] * ch * sc[k];
    }
    for (k = ns; k < NV2A_GLYPH_SCALES; k++)
        if (rd32(d + 44 + 4 * k))
            FAIL("unused scale slot set");
    for (k = 0; k < 4; k++)
        if (d[64 + k] > mx)
            FAIL("ramp index %u past the max %u", d[64 + k], mx);
    if (rd32(d + 68) || rd32(d + 72) || rd32(d + 76))
        FAIL("reserved header bytes set");
    if (!n || n > NV2A_GLYPH_MAX)
        FAIL("%u glyphs (1 to %u)", n, NV2A_GLYPH_MAX);
    if ((size_t)len < NV2A_GLYPH_HDR + (size_t)n * NV2A_GLYPH_ROW)
        FAIL("index past the end");
    rows = (struct glyph_row *)malloc(sizeof *rows * n);
    if (!rows)
        FAIL("out of memory");
    for (i = 0; i < n; i++) {
        const uint8_t *r = d + NV2A_GLYPH_HDR + (size_t)i * NV2A_GLYPH_ROW;
        uint64_t off = rd64(r + 8);
        rows[i].key = rd64(r);
        if (i && rows[i].key <= rows[i - 1].key)
            FAIL("index not sorted at row %u", i);
        if (off < NV2A_GLYPH_HDR + (uint64_t)n * NV2A_GLYPH_ROW || off > (uint64_t)len
                || (uint64_t)len - off < per)
            FAIL("glyph %u past the end", i);
        rows[i].img = d + off;
    }
    s_file = d;
    s_rows = rows;
    s_count = n;
    s_page_w = pw;
    s_page_h = ph;
    s_fmt = fmt;
    s_cell_w = cw;
    s_cell_h = ch;
    s_gw = gw;
    s_gh = gh;
    s_max = mx;
    s_nscales = ns;
    memcpy(s_scales, sc, sizeof sc);
    memcpy(s_ramp, d + 64, 4);
    s_registered = nv2a_host_image_add(provide, NULL);
    if (!s_registered) {
        nv2a_glyph_pages_unload();
        snprintf(err, errlen, "no free provider slot");
        return -1;
    }
    return (int)n;
fail:
    free(d);
    free(rows);
    return -1;
}

unsigned nv2a_glyph_pages_count(void)
{
    return s_count;
}

void nv2a_glyph_pages_geometry(uint32_t *cell_w, uint32_t *cell_h)
{
    *cell_w = s_count ? s_cell_w : 0;
    *cell_h = s_count ? s_cell_h : 0;
}

unsigned nv2a_glyph_pages_scales(unsigned *out, unsigned n)
{
    unsigned k;
    for (k = 0; k < s_nscales && k < n; k++)
        out[k] = s_scales[k];
    return k;
}

void nv2a_glyph_pages_set_trace(int on)
{
    s_trace = on;
}

void nv2a_glyph_pages_stats(struct nv2a_glyph_pages_stats *out)
{
    *out = s_stats;
}

static const struct glyph_row *find(uint64_t key)
{
    unsigned lo = 0, hi = s_count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (s_rows[mid].key < key)
            lo = mid + 1;
        else if (s_rows[mid].key > key)
            hi = mid;
        else
            return &s_rows[mid];
    }
    return NULL;
}

/* The level LUT under palette pal: v -> (i0, i1, w) on the ramp, coloured
 * with the recolour entries' blend. */
static void level_lut(const uint32_t *pal, uint32_t pal_len, uint32_t lut[256])
{
    uint32_t idx[256];
    unsigned v;
    idx[0] = (uint32_t)s_ramp[0] | ((uint32_t)s_ramp[0] << 8);
    for (v = 1; v < 128; v++)
        idx[v] = (uint32_t)s_ramp[0] | ((uint32_t)s_ramp[1] << 8)
                 | ((uint32_t)((v * 255u + 63u) / 127u) << 16);
    for (v = 128; v < 256; v++) {
        uint32_t u2 = 2u * (v - 128u);   /* 2t in 127ths */
        if (u2 < 127u)
            idx[v] = (uint32_t)s_ramp[1] | ((uint32_t)s_ramp[2] << 8)
                     | ((u2 * 255u + 63u) / 127u) << 16;
        else
            idx[v] = (uint32_t)s_ramp[2] | ((uint32_t)s_ramp[3] << 8)
                     | (((u2 - 127u) * 255u + 63u) / 127u) << 16;
    }
    nv2a_tex_pack_recolour_texels(idx, 256, pal, pal_len, lut);
    /* The border's edge over a transparent first index: the blend runs on
     * straight alpha, so lerping the colour too would darken the fringe
     * towards the transparent entry's (usually black) RGB. Keep the
     * border's colour and fade its alpha alone. */
    if (s_ramp[0] < pal_len && s_ramp[1] < pal_len && !(pal[s_ramp[0]] >> 24)) {
        uint32_t c = pal[s_ramp[1]], a = c >> 24;
        for (v = 1; v < 128; v++)
            lut[v] = (c & 0xFFFFFFu) | (((a * ((v * 255u + 63u) / 127u) + 127u) / 255u) << 24);
    }
}

static uint32_t pal_at(const uint32_t *pal, uint32_t pal_len, uint8_t i)
{
    /* The decode's magenta for an index past the palette. */
    return i < pal_len ? pal[i] : 0xFFFF00FFu;
}

/* An unknown cell: its texels through the palette at 1x, then the integer
 * xBR at s (nearest on top past 4x). */
static void cell_xbr(const uint8_t *idx, uint32_t cx, uint32_t cy, unsigned s,
                     const uint32_t *pal, uint32_t pal_len, uint32_t ow)
{
    /* Static: the upload thread's stack is not ours to size. */
    static uint32_t in[64 * 64], tmp[256 * 256];
    uint32_t x, y, cw = s_cell_w, ch = s_cell_h;
    unsigned base = s <= 4 ? s : s % 4 == 0 ? 4 : s % 3 == 0 ? 3 : s % 2 == 0 ? 2 : 1;
    unsigned rest = s / base;
    uint32_t *o = s_out + (size_t)cy * ch * s * ow + (size_t)cx * cw * s;

    for (y = 0; y < ch; y++)
        for (x = 0; x < cw; x++)
            in[y * cw + x] = pal_at(pal, pal_len, idx[(cy * ch + y) * s_page_w + cx * cw + x]);
    if (base > 1 && cw * base <= 256 && ch * base <= 256
            && nv2a_xbr_scale(in, cw, ch, base, 2, tmp, cw * base)) {
        for (y = 0; y < ch * s; y++)
            for (x = 0; x < cw * s; x++)
                o[(size_t)y * ow + x] = tmp[(y / rest) * cw * base + x / rest];
        return;
    }
    for (y = 0; y < ch * s; y++)
        for (x = 0; x < cw * s; x++)
            o[(size_t)y * ow + x] = in[(y / s) * cw + x / s];
}

static int grow(void **p, size_t *cap, size_t n)
{
    void *q;
    if (n <= *cap)
        return 1;
    q = realloc(*p, n);
    if (!q)
        return 0;
    *p = q;
    *cap = n;
    return 1;
}

/* The page at mem+t->offset into slot g at scale: its shape checked, each
 * cell sorted, the known cells' levels copied. 0 when declined. */
static int compose(struct glyph_slot *g, const uint8_t *mem, const struct nv2a_stage *t,
                   unsigned scale)
{
    uint32_t cols = s_page_w / s_cell_w, rows = s_page_h / s_cell_h, x, y, cx, cy;
    uint32_t ow = s_page_w * scale;
    unsigned si;
    uint8_t gbuf[64 * 64];

    xbox_unswizzle_rect(g->idx, mem + t->offset, s_page_w, s_page_h, 1);
    g->found = g->unknown = g->empty = 0;
    /* The shape: indices within the levels, nothing in a gutter or past
     * the last full cell. */
    for (y = 0; y < s_page_h; y++) {
        const uint8_t *r = g->idx + (size_t)y * s_page_w;
        uint32_t ly = y % s_cell_h, in_rows = y / s_cell_h < rows;
        for (x = 0; x < s_page_w; x++) {
            uint8_t v = r[x];
            if (!v)
                continue;
            if (v > s_max || !in_rows || x / s_cell_w >= cols || x % s_cell_w >= s_gw
                    || ly >= s_gh)
                return 0;
        }
    }
    for (si = 0; si < s_nscales && s_scales[si] != scale; si++)
        ;
    for (cy = 0; cy < rows; cy++) {
        for (cx = 0; cx < cols; cx++) {
            const struct glyph_row *row;
            uint8_t *c = &g->cell[cy * cols + cx];
            int any = 0;
            for (y = 0; y < s_gh; y++) {
                const uint8_t *r = g->idx + (size_t)(cy * s_cell_h + y) * s_page_w
                                   + cx * s_cell_w;
                memcpy(gbuf + y * s_gw, r, s_gw);
                for (x = 0; x < s_gw && !any; x++)
                    any = r[x] != 0;
            }
            if (!any) {
                *c = CELL_EMPTY;
                g->empty++;
                continue;
            }
            row = find(nv2a_tex_hash(gbuf, s_gw * s_gh, NV2A_TEX_HASH_SEED));
            if (row && si < s_nscales) {
                const uint8_t *img = row->img;
                uint32_t cw = s_cell_w * scale, chh = s_cell_h * scale;
                unsigned k;
                for (k = 0; k < si; k++)
                    img += (size_t)s_cell_w * s_scales[k] * s_cell_h * s_scales[k];
                for (y = 0; y < chh; y++)
                    memcpy(g->lv + (size_t)(cy * chh + y) * ow + (size_t)cx * cw,
                           img + (size_t)y * cw, cw);
                *c = CELL_FOUND;
                g->found++;
            } else {
                *c = CELL_XBR;
                if (row)
                    g->found++;
                else
                    g->unknown++;
            }
        }
    }
    if (!g->found)
        return 0;
    if (s_trace)
        fprintf(stderr, "[GLYPHS] page 0x%08X %ux%u at %ux: %u found, %u unknown (xbr),"
                " %u empty%s\n", t->offset, s_page_w, s_page_h, scale, g->found, g->unknown,
                g->empty, si < s_nscales ? "" : "; no images at this scale (all xbr)");
    return 1;
}

static int provide(const uint8_t *mem, const struct nv2a_stage *t, uint64_t hash,
                   unsigned scale, struct nv2a_host_image *out, void *user)
{
    uint32_t cols, rows, x, y, cx, cy, ow, oh, pal_len, lut[256], bg;
    const uint32_t *pal;
    struct glyph_slot *g = NULL;
    size_t texels;
    uint64_t key;
    unsigned k;

    (void)hash;
    (void)user;
    if (!s_count || scale < 2 || t->color != s_fmt || t->width != s_page_w
            || t->height != s_page_h || t->levels != 1 || !t->pal_len || t->cube)
        return 0;
    /* nv2a_host_image_get would refuse a page past the GPU's side: not
     * composed at all, as a page of that size can be most of a gigabyte. */
    if ((uint64_t)s_page_w * scale > nv2a_host_max_dim()
            || (uint64_t)s_page_h * scale > nv2a_host_max_dim())
        return 0;
    texels = (size_t)s_page_w * s_page_h;
    cols = s_page_w / s_cell_w;
    rows = s_page_h / s_cell_h;
    ow = s_page_w * scale;
    oh = s_page_h * scale;
    /* The caller's hash covers the palette; the slot's key is the indices
     * alone. A decline holds at any scale. */
    key = nv2a_tex_hash(mem + t->offset, (uint32_t)texels, NV2A_TEX_HASH_SEED);
    for (k = 0; k < GLYPH_SLOTS; k++)
        if (s_slots[k].stamp && s_slots[k].key == key
                && (s_slots[k].declined || s_slots[k].scale == scale)) {
            g = &s_slots[k];
            break;
        }
    if (g && g->declined) {
        g->stamp = ++s_stamp;
        s_stats.declined++;
        return 0;
    }
    if (!grow((void **)&s_out, &s_out_cap, (size_t)ow * oh * 4))
        return 0;
    if (g) {
        s_stats.recoloured++;
    } else {
        g = &s_slots[0];
        for (k = 1; k < GLYPH_SLOTS; k++)
            if (s_slots[k].stamp < g->stamp)
                g = &s_slots[k];
        g->stamp = 0;
        if (!grow((void **)&g->idx, &g->idx_cap, texels)
                || !grow((void **)&g->lv, &g->lv_cap, (size_t)ow * oh)
                || !grow((void **)&g->cell, &g->cell_cap, (size_t)cols * rows))
            return 0;
        g->key = key;
        g->scale = scale;
        g->declined = !compose(g, mem, t, scale);
        g->stamp = ++s_stamp;
        if (g->declined) {
            s_stats.declined++;
            return 0;
        }
        s_stats.pages++;
    }
    g->stamp = ++s_stamp;
    pal = (const uint32_t *)(mem + t->palette);
    pal_len = t->pal_len;
    level_lut(pal, pal_len, lut);
    bg = pal_at(pal, pal_len, 0);
    {
        uint32_t *p = s_out, *e = s_out + (size_t)ow * oh;
        while (p < e)
            *p++ = bg;
    }
    for (cy = 0; cy < rows; cy++)
        for (cx = 0; cx < cols; cx++) {
            uint32_t cw = s_cell_w * scale, chh = s_cell_h * scale;
            uint8_t c = g->cell[cy * cols + cx];
            if (c == CELL_XBR) {
                cell_xbr(g->idx, cx, cy, scale, pal, pal_len, ow);
            } else if (c == CELL_FOUND) {
                for (y = 0; y < chh; y++) {
                    size_t at = (size_t)(cy * chh + y) * ow + (size_t)cx * cw;
                    uint32_t *o = s_out + at;
                    const uint8_t *r = g->lv + at;
                    for (x = 0; x < cw; x++)
                        o[x] = lut[r[x]];
                }
            }
        }
    s_stats.found = g->found;
    s_stats.unknown = g->unknown;
    s_stats.empty = g->empty;
    out->width = ow;
    out->height = oh;
    out->texels = s_out;
    return 1;
}
