/*
 * host_image: host images for guest textures (nv2a_host_image.h), the
 * glyph-page compositor (nv2a_glyph_pages.h) and the integer xBR
 * (nv2a_xbr.h).
 *
 *   providers  asked in order, a decline passes to the next, an answer of
 *              no size counts as a decline, the table holds 4; add and
 *              remove bump the pack generation, the first flip only
 *              records the scale and a new scale bumps it (with a provider)
 *   xbr        a flat image stays flat at 2, 3 and 4; a hard diagonal gets
 *              blended texels between its two colours and keeps its far
 *              corners; a scale outside 2..4 is refused; the shared
 *              vector (xbr_vector.h, the CLI's scaler.py output) within one
 *              level per channel at 2, 3 and 4
 *   load       a glyph file this test writes: count, cell, scales;
 *              refusals (magic, version, format, a cell past the page,
 *              scales out of order, a ramp index past the max, reserved
 *              bytes, an unsorted index, a payload past the end, an unused
 *              scale slot set, a cell past 64x64, a missing file), each with nothing loaded and no provider
 *   compose    a 256x256 P8 page swizzled into guest memory: two known
 *              glyphs, one unknown, the rest empty; at 2x and 3x the known
 *              cells match the ramp under the bound palette exactly
 *              (straight-alpha fringe on the border), the unknown cell's
 *              flat interior keeps its palette colour, empty cells stay the
 *              transparent entry; at 4x (not in the file) every cell takes
 *              xBR; at 1x, on another size or format, with an index above
 *              the max, a texel in a gutter or with no known glyph the page
 *              is declined; another palette recolours the same page
 *              from the kept composition, and a palette blinking between
 *              two styles for 20 uploads composes nothing new and matches
 *              the ramp under each palette
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_backend_common.h"
#include "nv2a_glyph_pages.h"
#include "nv2a_host_image.h"
#include "nv2a_tex_pack.h"
#include "nv2a_xbr.h"
#include "d3d8_swizzle.h"
#include "xbr_vector.h"

static int fails;

#define CHECK(cond, ...) do { \
    if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

/* ---- providers ---- */

static uint32_t s_img[4] = { 1, 2, 3, 4 };
static int s_calls[3];

static int prov_decline(const uint8_t *mem, const struct nv2a_stage *t, uint64_t hash,
                        unsigned scale, struct nv2a_host_image *out, void *user)
{
    (void)mem; (void)t; (void)hash; (void)scale; (void)out; (void)user;
    s_calls[0]++;
    return 0;
}

static int prov_empty(const uint8_t *mem, const struct nv2a_stage *t, uint64_t hash,
                      unsigned scale, struct nv2a_host_image *out, void *user)
{
    (void)mem; (void)t; (void)hash; (void)scale; (void)user;
    s_calls[1]++;
    out->width = 0;     /* "yes" with nothing: a decline */
    return 1;
}

static int prov_answer(const uint8_t *mem, const struct nv2a_stage *t, uint64_t hash,
                       unsigned scale, struct nv2a_host_image *out, void *user)
{
    (void)mem; (void)t; (void)hash; (void)user;
    s_calls[2]++;
    out->width = 2 * scale / 2;
    out->height = 2;
    out->texels = s_img;
    return 1;
}

static void test_providers(void)
{
    struct nv2a_stage st;
    struct nv2a_host_image hi;
    uint32_t g;
    uint8_t mem[16] = { 0 };
    memset(&st, 0, sizeof st);

    CHECK(nv2a_host_image_count() == 0, "count %u at start", nv2a_host_image_count());
    CHECK(!nv2a_host_image_get(mem, &st, 0, 2, &hi), "an answer with no provider");
    g = nv2a_tex_pack_gen();
    CHECK(nv2a_host_image_add(prov_decline, NULL), "add decline");
    CHECK(nv2a_tex_pack_gen() != g, "add did not bump the generation");
    CHECK(nv2a_host_image_add(prov_empty, NULL), "add empty");
    CHECK(nv2a_host_image_add(prov_answer, NULL), "add answer");
    CHECK(!nv2a_host_image_add(NULL, NULL), "a NULL provider added");
    CHECK(nv2a_host_image_add(prov_decline, &st), "add 4th");
    CHECK(!nv2a_host_image_add(prov_answer, &st), "a 5th provider added");
    CHECK(nv2a_host_image_count() == 4, "count %u", nv2a_host_image_count());
    CHECK(nv2a_host_image_get(mem, &st, 0, 2, &hi) && hi.texels == s_img && hi.width == 2,
          "the third provider's answer not returned");
    CHECK(s_calls[0] == 1 && s_calls[1] == 1 && s_calls[2] == 1, "calls %d %d %d", s_calls[0],
          s_calls[1], s_calls[2]);
    CHECK(nv2a_host_image_answers() == 1, "answers %llu",
          (unsigned long long)nv2a_host_image_answers());
    /* The bounds every provider gets: past the LOD key's scale
     * none is asked; an answer past the GPU's side is a decline. */
    CHECK(!nv2a_host_image_get(mem, &st, 0, NV2A_STAGE_LOD_SCALE_MAX + 1, &hi)
          && s_calls[2] == 1, "a provider asked past the LOD key's scale");
    nv2a_host_set_max_dim(8);
    CHECK(!nv2a_host_image_get(mem, &st, 0, 9, &hi) && s_calls[2] == 2,
          "a 9-wide answer taken on an 8-texel GPU");
    CHECK(nv2a_host_image_get(mem, &st, 0, 8, &hi) && hi.width == 8, "an 8-wide answer refused");
    nv2a_host_set_max_dim(0);
    CHECK(nv2a_host_image_answers() == 2, "answers %llu",
          (unsigned long long)nv2a_host_image_answers());

    g = nv2a_tex_pack_gen();
    nv2a_host_image_remove(prov_answer, &st);   /* never added: no change */
    CHECK(nv2a_tex_pack_gen() == g && nv2a_host_image_count() == 4, "remove of a stranger");
    nv2a_host_image_remove(prov_answer, NULL);
    CHECK(nv2a_tex_pack_gen() != g && nv2a_host_image_count() == 3, "remove");
    CHECK(!nv2a_host_image_get(mem, &st, 0, 2, &hi), "an answer after the remove");

    /* The flip: the first records, the same scale is quiet, a new one
     * bumps while a provider is registered. */
    g = nv2a_tex_pack_gen();
    nv2a_host_image_flip(3);
    CHECK(nv2a_tex_pack_gen() == g, "the first flip bumped");
    nv2a_host_image_flip(3);
    CHECK(nv2a_tex_pack_gen() == g, "the same scale bumped");
    nv2a_host_image_flip(2);
    CHECK(nv2a_tex_pack_gen() != g, "a new scale did not bump");
    nv2a_host_image_remove(prov_decline, NULL);
    nv2a_host_image_remove(prov_empty, NULL);
    nv2a_host_image_remove(prov_decline, &st);
    CHECK(nv2a_host_image_count() == 0, "count %u after removes", nv2a_host_image_count());
    g = nv2a_tex_pack_gen();
    nv2a_host_image_flip(4);
    CHECK(nv2a_tex_pack_gen() == g, "a new scale bumped with no provider");
}

/* A switched provider (a mod's, mod.h version 13): its want, from any
 * thread, reaches the table at the next flip, and only then. */
static void test_slots(void)
{
    struct nv2a_stage st;
    struct nv2a_host_image hi;
    uint8_t mem[16] = { 0 };
    uint32_t g;
    int slot;
    memset(&st, 0, sizeof st);

    CHECK(nv2a_host_image_slot(NULL, NULL) < 0, "a slot with no provider");
    slot = nv2a_host_image_slot(prov_answer, &st);
    CHECK(slot >= 0, "no slot");
    nv2a_host_image_flip(4);
    CHECK(nv2a_host_image_count() == 0, "a slot starts in the table");
    g = nv2a_tex_pack_gen();
    nv2a_host_image_want(slot, 1);
    CHECK(nv2a_host_image_count() == 0 && nv2a_tex_pack_gen() == g, "want applied before a flip");
    nv2a_host_image_flip(4);
    CHECK(nv2a_host_image_count() == 1 && nv2a_tex_pack_gen() != g, "want 1 not applied");
    CHECK(nv2a_host_image_get(mem, &st, 0, 4, &hi) && hi.texels == s_img, "no answer");
    g = nv2a_tex_pack_gen();
    nv2a_host_image_want(slot, 1);
    nv2a_host_image_flip(4);
    CHECK(nv2a_host_image_count() == 1 && nv2a_tex_pack_gen() == g, "a repeated want bumped");
    nv2a_host_image_want(slot, 0);
    nv2a_host_image_want(slot, 1);
    nv2a_host_image_want(slot, 0);      /* the last want before the flip wins */
    nv2a_host_image_flip(4);
    CHECK(nv2a_host_image_count() == 0 && nv2a_tex_pack_gen() != g, "want 0 not applied");
    CHECK(!nv2a_host_image_get(mem, &st, 0, 4, &hi), "an answer while unwanted");
    nv2a_host_image_want(slot + 99, 1);  /* no such slot: ignored */
    nv2a_host_image_flip(4);
    CHECK(nv2a_host_image_count() == 0, "a bad slot added something");
}

/* ---- xbr ---- */

static void test_xbr(void)
{
    uint32_t in[8 * 8], out[32 * 32];
    unsigned s, i, x, y, blended = 0;

    for (i = 0; i < 64; i++)
        in[i] = 0xFF336699u;
    for (s = 2; s <= 4; s++) {
        memset(out, 0, sizeof out);
        CHECK(nv2a_xbr_scale(in, 8, 8, s, 2, out, 32), "flat refused at %u", s);
        for (i = 0; i < 8 * s; i++)
            for (x = 0; x < 8 * s; x++)
                if (out[i * 32 + x] != 0xFF336699u) {
                    CHECK(0, "flat changed at %u (%u,%u)", s, x, i);
                    i = 99;
                    break;
                }
    }
    /* A hard staircase diagonal: white below-left, black above-right. */
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            in[y * 8 + x] = x <= y ? 0xFFFFFFFFu : 0xFF000000u;
    CHECK(nv2a_xbr_scale(in, 8, 8, 3, 2, out, 32), "diagonal refused");
    for (y = 0; y < 24; y++)
        for (x = 0; x < 24; x++) {
            uint32_t v = out[y * 32 + x];
            if (v != 0xFFFFFFFFu && v != 0xFF000000u)
                blended++;
        }
    CHECK(blended > 0, "no blended texel on the diagonal");
    CHECK(out[23 * 32 + 0] == 0xFFFFFFFFu && out[0 * 32 + 23] == 0xFF000000u,
          "far corners changed: %08X %08X", out[23 * 32], out[23]);
    CHECK(!nv2a_xbr_scale(in, 8, 8, 1, 2, out, 32) && !nv2a_xbr_scale(in, 8, 8, 5, 2, out, 32),
          "a scale outside 2..4 taken");
}

/* The port against scaler.py on the shared vector: every channel within
 * one level (nv2a_xbr.h: fixed-point areas, not rationals). */
static void test_xbr_vector(void)
{
    static const uint32_t *const want[3] = { k_xbr_vec_2, k_xbr_vec_3, k_xbr_vec_4 };
    uint32_t in[XBR_VEC_W * XBR_VEC_H], out[XBR_VEC_W * 4 * XBR_VEC_H * 4];
    unsigned s, i, c, worst = 0, off = 0;

    for (i = 0; i < XBR_VEC_W * XBR_VEC_H; i++)
        in[i] = k_xbr_vec_pal[k_xbr_vec_cell[i]];
    for (s = 2; s <= 4; s++) {
        uint32_t ow = XBR_VEC_W * s, n = ow * XBR_VEC_H * s;
        CHECK(nv2a_xbr_scale(in, XBR_VEC_W, XBR_VEC_H, s, 2, out, ow), "vector refused at %u", s);
        for (i = 0; i < n; i++)
            for (c = 0; c < 32; c += 8) {
                int a = (int)((out[i] >> c) & 255u), b = (int)((want[s - 2][i] >> c) & 255u);
                unsigned d = (unsigned)(a > b ? a - b : b - a);
                if (d > worst)
                    worst = d;
                if (d)
                    off++;
            }
    }
    CHECK(worst <= 1, "the port is %u levels from scaler.py", worst);
    printf("xbr vector: %u channel(s) one level off, worst %u\n", off, worst);
}

/* ---- the glyph file ---- */

#define PW 256u
#define CW 22u
#define GW 20u
#define NS 2u
static const unsigned k_scales[NS] = { 2, 3 };

/* Glyph bitmaps: A a box outline, B a filled bar; U (unknown) a block of
 * fill with a border. */
static void glyph_bits(int which, uint8_t g[GW * GW])
{
    unsigned x, y;
    memset(g, 0, GW * GW);
    for (y = 2; y < 18; y++)
        for (x = 2; x < 18; x++) {
            if (which == 0)
                g[y * GW + x] = (x == 2 || x == 17 || y == 2 || y == 17) ? 1 : (x + y) % 3 + 1;
            else if (which == 1)
                g[y * GW + x] = y < 6 ? 3 : y < 7 ? 2 : 0;
            else
                g[y * GW + x] = (x == 2 || x == 17 || y == 2 || y == 17) ? 1 : 3;
        }
}

/* The level of a glyph image at (x, y), scale s: every byte value occurs. */
static uint8_t level_at(int which, unsigned s, unsigned x, unsigned y)
{
    return (uint8_t)(x * 7 + y * 13 + s * 31 + (unsigned)which * 101);
}

static size_t per_glyph(void)
{
    size_t n = 0;
    unsigned k;
    for (k = 0; k < NS; k++)
        n += (size_t)CW * k_scales[k] * CW * k_scales[k];
    return n;
}

/* Write the two-glyph file; `bad` breaks one field (0: none). */
static int write_file(const char *path, int bad)
{
    size_t per = per_glyph(), len = NV2A_GLYPH_HDR + 2 * NV2A_GLYPH_ROW + 2 * per;
    uint8_t *d = (uint8_t *)calloc(1, len), g[GW * GW];
    uint64_t key[2];
    int order[2], i;
    unsigned k, x, y;
    FILE *f;

    memcpy(d, "XRGL", 4);
    wr32(d + 4, 1);
    wr32(d + 8, PW);
    wr32(d + 12, PW);
    wr32(d + 16, NV2A_TEX_P8);
    wr32(d + 20, CW);
    wr32(d + 24, CW);
    wr32(d + 28, GW);
    wr32(d + 32, GW);
    wr32(d + 36, 3);
    wr32(d + 40, NS);
    for (k = 0; k < NS; k++)
        wr32(d + 44 + 4 * k, k_scales[k]);
    wr32(d + 60, 2);
    d[64] = 0; d[65] = 1; d[66] = 2; d[67] = 3;
    for (i = 0; i < 2; i++) {
        glyph_bits(i, g);
        key[i] = nv2a_tex_hash(g, GW * GW, NV2A_TEX_HASH_SEED);
    }
    order[0] = key[0] < key[1] ? 0 : 1;
    order[1] = 1 - order[0];
    for (i = 0; i < 2; i++) {
        uint8_t *r = d + NV2A_GLYPH_HDR + i * NV2A_GLYPH_ROW;
        size_t off = NV2A_GLYPH_HDR + 2 * NV2A_GLYPH_ROW + (size_t)i * per;
        uint8_t *p = d + off;
        wr64(r, key[order[i]]);
        wr64(r + 8, off);
        for (k = 0; k < NS; k++)
            for (y = 0; y < CW * k_scales[k]; y++)
                for (x = 0; x < CW * k_scales[k]; x++)
                    *p++ = level_at(order[i], k_scales[k], x, y);
    }
    switch (bad) {
    case 1: d[0] = 'Y'; break;
    case 2: wr32(d + 4, 2); break;
    case 3: wr32(d + 16, 0x06); break;
    case 4: wr32(d + 20, 300); break;
    case 5: wr32(d + 44, 3); wr32(d + 48, 2); break;
    case 6: d[67] = 4; break;
    case 7: wr32(d + 72, 1); break;
    case 8: {   /* swap the rows: unsorted */
        uint8_t t[NV2A_GLYPH_ROW];
        memcpy(t, d + NV2A_GLYPH_HDR, NV2A_GLYPH_ROW);
        memcpy(d + NV2A_GLYPH_HDR, d + NV2A_GLYPH_HDR + NV2A_GLYPH_ROW, NV2A_GLYPH_ROW);
        memcpy(d + NV2A_GLYPH_HDR + NV2A_GLYPH_ROW, t, NV2A_GLYPH_ROW);
        break;
    }
    case 9: len -= 1; break;
    case 10: wr32(d + 52, 4); break;
    case 11: wr32(d + 20, 80); wr32(d + 24, 80); break;
    }
    f = fopen(path, "wb");
    if (!f || fwrite(d, 1, len, f) != len) {
        if (f)
            fclose(f);
        free(d);
        return 0;
    }
    fclose(f);
    free(d);
    return 1;
}

static void test_load(void)
{
    static const char *const why[] = { "", "magic", "version", "format", "cell", "scale order",
                                       "ramp", "reserved", "unsorted", "truncated",
                                       "unused scale slot", "cell past 64" };
    char err[128];
    unsigned sc[4], b;
    uint32_t cw, ch;
    int n;

    for (b = 1; b <= 11; b++) {
        CHECK(write_file("bad.xrgl", (int)b), "write %u", b);
        err[0] = 0;
        n = nv2a_glyph_pages_load("bad.xrgl", err, sizeof err);
        CHECK(n == -1 && err[0], "%s: loaded (%d)", why[b], n);
        CHECK(nv2a_glyph_pages_count() == 0 && nv2a_host_image_count() == 0,
              "%s: something left loaded", why[b]);
    }
    remove("bad.xrgl");
    CHECK(nv2a_glyph_pages_load("missing.xrgl", err, sizeof err) == -1, "a missing file loaded");
    CHECK(write_file("good.xrgl", 0), "write good");
    n = nv2a_glyph_pages_load("good.xrgl", err, sizeof err);
    CHECK(n == 2, "load: %d (%s)", n, err);
    CHECK(nv2a_host_image_count() == 1, "no provider after the load");
    nv2a_glyph_pages_geometry(&cw, &ch);
    CHECK(cw == CW && ch == CW, "cell %ux%u", cw, ch);
    CHECK(nv2a_glyph_pages_scales(sc, 4) == 2 && sc[0] == 2 && sc[1] == 3, "scales");
    /* A second load replaces the first: still one provider. */
    n = nv2a_glyph_pages_load("good.xrgl", err, sizeof err);
    CHECK(n == 2 && nv2a_host_image_count() == 1, "reload: %d, %u providers", n,
          nv2a_host_image_count());
}

/* ---- compose ---- */

#define MEM_SIZE 0x30000u
#define PAL_AT 0x1000u
#define PAGE_AT 0x10000u

static uint8_t s_mem[MEM_SIZE];
static uint8_t s_lin[PW * PW];

static void put_cell(unsigned cx, unsigned cy, const uint8_t *g)
{
    unsigned y;
    for (y = 0; y < GW; y++)
        memcpy(s_lin + (cy * CW + y) * PW + cx * CW, g + y * GW, GW);
}

static void page_build(void)
{
    uint8_t g[GW * GW];
    memset(s_lin, 0, sizeof s_lin);
    glyph_bits(0, g);
    put_cell(0, 0, g);
    glyph_bits(1, g);
    put_cell(1, 0, g);
    put_cell(3, 2, g);      /* B again: known, twice */
    glyph_bits(2, g);
    put_cell(2, 0, g);
}

static void page_commit(void)
{
    xbox_swizzle_rect(s_mem + PAGE_AT, s_lin, PW, PW, 1);
}

static void set_pal(uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3)
{
    uint32_t p[4] = { c0, c1, c2, c3 };
    memcpy(s_mem + PAL_AT, p, sizeof p);
}

static uint32_t lerp(uint32_t a, uint32_t b, unsigned w)
{
    uint32_t idx = 0u | (1u << 8) | ((uint32_t)w << 16), pal[2] = { a, b }, out;
    nv2a_tex_pack_recolour_texels(&idx, 1, pal, 2, &out);
    return out;
}

/* The documented ramp (glyph-pages.md) under pal. */
static uint32_t expect(const uint32_t *pal, uint8_t v)
{
    unsigned t2;
    if (v == 0)
        return pal[0];
    if (v < 128) {
        unsigned w = (v * 255u + 63u) / 127u;
        if (!(pal[0] >> 24))
            return (pal[1] & 0xFFFFFFu) | ((((pal[1] >> 24) * w + 127u) / 255u) << 24);
        return lerp(pal[0], pal[1], w);
    }
    t2 = 2u * (v - 128u);
    if (t2 < 127u)
        return lerp(pal[1], pal[2], (t2 * 255u + 63u) / 127u);
    return lerp(pal[2], pal[3], ((t2 - 127u) * 255u + 63u) / 127u);
}

static void check_page(const struct nv2a_host_image *hi, unsigned s, const uint32_t *pal,
                       int known_images)
{
    unsigned x, y, bad = 0;
    struct nv2a_glyph_pages_stats st;
    uint32_t ow = PW * s;

    CHECK(hi->width == ow && hi->height == ow, "size %ux%u at %u", hi->width, hi->height, s);
    nv2a_glyph_pages_stats(&st);
    CHECK(st.found == 3 && st.unknown == 1, "found %u unknown %u at %u", st.found, st.unknown, s);
    CHECK(st.empty == 11 * 11 - 4, "empty %u at %u", st.empty, s);
    if (known_images) {
        /* Cell (0,0) is A, (1,0) and (3,2) are B: exact against the ramp. */
        for (y = 0; y < CW * s && !bad; y++)
            for (x = 0; x < CW * s; x++) {
                uint32_t a = hi->texels[y * ow + x];
                uint32_t b = hi->texels[y * ow + CW * s + x];
                uint32_t b2 = hi->texels[(2 * CW * s + y) * ow + 3 * CW * s + x];
                if (a != expect(pal, level_at(0, s, x, y))
                        || b != expect(pal, level_at(1, s, x, y)) || b2 != b) {
                    CHECK(0, "known cell at %u (%u,%u): %08X %08X %08X", s, x, y, a, b, b2);
                    bad = 1;
                    break;
                }
            }
    }
    /* The unknown cell's middle is flat fill. */
    x = 2 * CW * s + 10 * s;
    y = 10 * s;
    CHECK(hi->texels[y * ow + x] == pal[3], "unknown cell middle %08X at %u",
          hi->texels[y * ow + x], s);
    /* An empty cell and the strip past the last full cell. */
    CHECK(hi->texels[(5 * CW * s + 3) * ow + 5 * CW * s + 3] == pal[0], "empty cell at %u", s);
    CHECK(hi->texels[(ow - 1) * ow + ow - 1] == pal[0], "the last texel at %u", s);
}

static void test_compose(void)
{
    struct nv2a_stage st;
    struct nv2a_host_image hi;
    struct nv2a_glyph_pages_stats gs;
    uint32_t pal[4] = { 0x00000000u, 0xFF5E6985u, 0xFFD7D9E0u, 0xFFFFFFFFu };
    uint32_t grey[4] = { 0x00000000u, 0xFFA1A1A1u, 0xFFD3D3D3u, 0xFFFFFFFFu };
    uint64_t declined;

    memset(&st, 0, sizeof st);
    st.offset = PAGE_AT;
    st.color = NV2A_TEX_P8;
    st.width = st.height = PW;
    st.pitch = PW;
    st.palette = PAL_AT;
    st.pal_len = 4;
    st.levels = 1;
    set_pal(pal[0], pal[1], pal[2], pal[3]);
    page_build();
    page_commit();

    CHECK(nv2a_host_image_get(s_mem, &st, 0, 2, &hi), "declined at 2");
    check_page(&hi, 2, pal, 1);
    CHECK(nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "declined at 3");
    check_page(&hi, 3, pal, 1);
    /* 4x is not in the file: every cell through xBR, known ones too. */
    CHECK(nv2a_host_image_get(s_mem, &st, 0, 4, &hi), "declined at 4");
    check_page(&hi, 4, pal, 0);
    /* Another style's palette recolours the same page. */
    set_pal(grey[0], grey[1], grey[2], grey[3]);
    CHECK(nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "declined under grey");
    check_page(&hi, 3, grey, 1);
    nv2a_glyph_pages_stats(&gs);
    CHECK(gs.pages == 3 && gs.recoloured == 1, "pages %llu recoloured %llu after grey",
          (unsigned long long)gs.pages, (unsigned long long)gs.recoloured);
    {   /* A blinking prompt: the same indices under two palettes, every
         * flip. Nothing is composed again; each answer is exact. */
        unsigned i;
        for (i = 0; i < 20; i++) {
            const uint32_t *p = i & 1 ? grey : pal;
            set_pal(p[0], p[1], p[2], p[3]);
            CHECK(nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "declined on blink %u", i);
            check_page(&hi, 3, p, 1);
        }
        nv2a_glyph_pages_stats(&gs);
        CHECK(gs.pages == 3 && gs.recoloured == 21, "pages %llu recoloured %llu after the blink",
              (unsigned long long)gs.pages, (unsigned long long)gs.recoloured);
    }
    set_pal(pal[0], pal[1], pal[2], pal[3]);

    nv2a_glyph_pages_stats(&gs);
    declined = gs.declined;
    CHECK(!nv2a_host_image_get(s_mem, &st, 0, 1, &hi), "taken at 1x");
    st.width = 128;
    CHECK(!nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "taken at another size");
    st.width = PW;
    st.color = 0x06;
    CHECK(!nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "taken in another format");
    st.color = NV2A_TEX_P8;
    st.levels = 2;
    CHECK(!nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "taken with mips");
    st.levels = 1;

    s_lin[100 * PW + 100] = 4;      /* above the max index */
    page_commit();
    CHECK(!nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "taken with index 4");
    page_build();
    s_lin[5 * PW + CW + 20] = 1;    /* cell (1,0)'s right gutter */
    page_commit();
    CHECK(!nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "taken with a dirty gutter");
    page_build();
    s_lin[250 * PW + 3] = 1;        /* past the last full row of cells */
    page_commit();
    CHECK(!nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "taken with a texel past the cells");
    {   /* Only the unknown glyph: not a page this file knows. */
        uint8_t g[GW * GW];
        memset(s_lin, 0, sizeof s_lin);
        glyph_bits(2, g);
        put_cell(0, 0, g);
        page_commit();
        CHECK(!nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "taken with no known glyph");
    }
    nv2a_glyph_pages_stats(&gs);
    CHECK(gs.declined == declined + 4, "declined %llu -> %llu", (unsigned long long)declined,
          (unsigned long long)gs.declined);

    nv2a_glyph_pages_unload();
    CHECK(nv2a_host_image_count() == 0 && nv2a_glyph_pages_count() == 0, "unload");
    page_build();
    page_commit();
    CHECK(!nv2a_host_image_get(s_mem, &st, 0, 3, &hi), "an answer after the unload");
    remove("good.xrgl");
}

int main(void)
{
    test_providers();
    test_slots();
    test_xbr();
    test_xbr_vector();
    test_load();
    test_compose();
    if (fails) {
        printf("host_image: %d failure(s)\n", fails);
        return 1;
    }
    printf("host_image: ok\n");
    return 0;
}
