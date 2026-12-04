/*
 * nv2a_overlay_font.c - the overlay's text: Atkinson Hyperlegible Regular
 * and Bold baked by stb_truetype into one atlas at the text slots' em
 * sizes (R7, R8; overlay-menu-rework D2), and the metrics microui asks
 * for. Bold is the display face (D8): the title and the section headers,
 * each slot baked from its own face (nv2a_ovl_slot_face).
 *
 * Sizes are ems (stb_truetype's negative size), so a role's number is the
 * type size a designer means, and each slot keeps the face's own ascent,
 * descent and line gap: a role's line box and baseline come from them
 * (nv2a_overlay_role.h), never from a hard-coded ratio.
 *
 * The atlas is coverage expanded to premultiplied white, so a glyph quad
 * takes its colour from the vertex. Rows 0..3 hold a white block whose
 * centre texel is the solid fill of every rect, so a whole layer draws
 * from one texture. Row 4 stays empty, so a glyph on the first packed row
 * sampled bilinearly (scaled text) never picks up the block's white.
 *
 * The bake is in display pixels: a size drawn at other than its
 * baked size (a window smaller than the display, render.scale's larger
 * back buffer) is the baked glyphs scaled, which the presenters' linear
 * sampler keeps legible. A change of overlay.ui_scale or ui_fit bakes
 * again (nv2a_overlay_rebake).
 *
 * Two symbol faces share the atlas (overlay-revamp D7, D8): the Lucide
 * icon subset at the three text sizes, and the input-prompt font made by
 * tools/overlay/glyphs_to_ttf.py at small, body and twice body (the
 * rebinding prompt). Both keep their glyphs in the private use area and
 * pack only the code points they have. Only the menu draws them, so they
 * are baked only for an overlay with the menu layer: the stats strip and
 * the toasts alone keep the text-only atlas and its bake time. They pack
 * without oversampling: a symbol is drawn on whole pixels at its baked
 * size, and the atlas at effective scale 3.0 must still fit 2048x2048
 * with the text in it. Near that scale it fits only once large text drops
 * its oversampling too, which the third 2048 try does; at 3.0 the last try
 * also drops the input face's twice-body size, so the rebinding prompt
 * draws the body glyph grown (tests/overlay pins the fit).
 *
 * Each try only places the glyph boxes, which takes microseconds; the
 * glyphs are rendered once, into the first size where every box fits.
 * A try that does not fit so costs no rendering.
 */
#include "nv2a_overlay_int.h"
#include "stb_truetype.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const unsigned char nv2a_ovl_font_regular[];
extern const unsigned char nv2a_ovl_font_bold[];
extern const unsigned char nv2a_ovl_font_icons[];
extern const unsigned char nv2a_ovl_font_input[];

/* nv2a_overlay_stb.c: stbrp_rect is an incomplete type outside it. */
stbrp_rect *nv2a_ovl_stb_rects(int n);
stbrp_rect *nv2a_ovl_stb_rect_at(stbrp_rect *base, int i);
int nv2a_ovl_stb_all_packed(const stbrp_rect *r, int n);
void nv2a_ovl_stb_rect_size(stbrp_rect *r, int w, int h);
void nv2a_ovl_stb_rect_pos(const stbrp_rect *r, int *x, int *y);

/* The baked code points (R7): Basic Latin, Latin-1 and Latin Extended-A,
 * the dashes, quotes and the single guillemets of General Punctuation (the
 * breadcrumb's ›), the arrows. U+FFFF is no
 * character and so maps to .notdef, the box drawn for anything else. It
 * goes first: stb_truetype packs the missing glyph once per call, for the
 * first code point that lacks one, and leaves the later ones empty. */
static const struct { int first, n; } s_ranges[] = {
    { 0xFFFF, 1 }, { 0x20, 95 }, { 0xA0, 224 }, { 0x2010, 43 }, { 0x2190, 6 },
};
#define NRANGES ((int)(sizeof s_ranges / sizeof s_ranges[0]))
#define WHITE_ROWS 4
#define GLYPH_ROW0 (WHITE_ROWS + 1)  /* one empty row of padding */

struct slot {
    int px;                                   /* the baked em */
    stbtt_packedchar *ch[NRANGES];
    float tab_adv;                            /* the widest digit, baked px */
    /* The tabular digits' zero (D2): Atkinson's own is slashed, which in a
     * column of numbers reads as an 8 or a 0 crossed out; the bake draws
     * it plain, beside the face's glyphs. Empty when the face's zero is
     * not the outer ring and counters the plain one is made from. */
    stbtt_packedchar zero;
};

/* A face's vertical metrics in its own units, per em (D2). */
struct face_metrics {
    float asc, desc, gap;                     /* desc negative */
    float per_em;                             /* units to an em of 1 */
};

/* A symbol face: the code points it has in the private use area, sorted,
 * and its glyphs packed at OVL_SYM_SIZES sizes. */
#define PUA_FIRST 0xE000
#define PUA_LAST 0xF8FF
struct sym_face {
    stbtt_fontinfo info;
    int loaded;                               /* atomic: 0, 1 loading, 2 valid, -1 bad */
    int n;
    int *cps;
    int px[OVL_SYM_SIZES];
    stbtt_packedchar *ch[OVL_SYM_SIZES];
};

static struct {
    stbtt_fontinfo text[OVL_TEXT_FACES];      /* nv2a_ovl_slot_face's faces */
    struct slot slot[OVL_FONT_SLOTS];
    stbtt_packedchar *store;
    struct sym_face sym[OVL_FACES];
    stbtt_packedchar *sym_store;
    int symbols;                              /* the bake packed the symbol faces */
    uint32_t *px;
    struct nv2a_ovl_atlas atlas;
    uint64_t gen;
} s_font;

/* The plain zeros' outlines in font units (make_zero), one per text face,
 * and each slot's box for its face's at the slot's em: the pixel bounds
 * stb_truetype's own glyph boxes use, so it sits on the baseline as the
 * face's zero does. A slot whose face has none has an empty box. */
static struct {
    stbtt_vertex *v[OVL_TEXT_FACES];
    int nv[OVL_TEXT_FACES];
    float adv[OVL_TEXT_FACES];                /* the face's zero's advance, units */
    int ix0[OVL_FONT_SLOTS], iy0[OVL_FONT_SLOTS], ix1[OVL_FONT_SLOTS], iy1[OVL_FONT_SLOTS];
} s_zero;

static const unsigned char *text_data(int face)
{
    return face == OVL_TEXT_BOLD ? nv2a_ovl_font_bold : nv2a_ovl_font_regular;
}

static int text_face(int slot)
{
    return slot >= 0 && slot < OVL_FONT_SLOTS ? nv2a_ovl_slot_face[slot] : OVL_TEXT_REGULAR;
}

/* The display slots (Bold, D8) bake only Latin-1, U+00A0..U+00FF, of the
 * Latin range. Latin Extended-A at the two Bold sizes left no room in a
 * 2048x2048 atlas at OVL_UI_SCALE_MAX for the rebinding prompt's twice-body
 * input glyph (the bake fell to mode 2). lookup draws a code point the Bold
 * slots leave out from a Regular slot. */
#define LATIN_RANGE 2
#define BOLD_LATIN_N 96
static int range_n(int slot, int i)
{
    return i == LATIN_RANGE && text_face(slot) == OVL_TEXT_BOLD ? BOLD_LATIN_N : s_ranges[i].n;
}

/* A slot's face's metrics, read once per face: a role's line box is asked
 * for before any bake (the menu's layout, the ctests) and from the
 * writers' threads, as the symbol faces are. */
static const struct face_metrics *face_of(int slot)
{
    static struct face_metrics m[OVL_TEXT_FACES];
    static int loaded[OVL_TEXT_FACES];        /* atomic: 0, 1 loading, 2 valid, -1 bad */
    int face = text_face(slot), st = 0;
    if (__atomic_compare_exchange_n(&loaded[face], &st, 1, 0, __ATOMIC_ACQUIRE,
                                    __ATOMIC_ACQUIRE)) {
        stbtt_fontinfo info;
        const unsigned char *d = text_data(face);
        int asc, desc, gap;
        st = -1;
        if (stbtt_InitFont(&info, d, stbtt_GetFontOffsetForIndex(d, 0))) {
            stbtt_GetFontVMetrics(&info, &asc, &desc, &gap);
            m[face].asc = (float)asc;
            m[face].desc = (float)desc;
            m[face].gap = (float)gap;
            m[face].per_em = stbtt_ScaleForMappingEmToPixels(&info, 1.0f);
            st = asc > desc && m[face].per_em > 0 ? 2 : -1;
        }
        __atomic_store_n(&loaded[face], st, __ATOMIC_RELEASE);
    }
    while (st == 1)
        st = __atomic_load_n(&loaded[face], __ATOMIC_ACQUIRE);
    return st == 2 ? &m[face] : NULL;
}

static const unsigned char *sym_data(int face)
{
    return face == OVL_FACE_ICONS ? nv2a_ovl_font_icons : nv2a_ovl_font_input;
}

/* The face's metrics, loaded on first use: the glyph lookups ask before
 * any bake (and in the ctests, without one), from the menu's and the
 * stats' writer threads as well as the bake's. The first caller loads
 * them; one that comes while it does waits the microseconds it takes. */
static struct sym_face *sym_face(int face)
{
    struct sym_face *f;
    int st = 0;
    if (face < 0 || face >= OVL_FACES)
        return NULL;
    f = &s_font.sym[face];
    if (__atomic_compare_exchange_n(&f->loaded, &st, 1, 0, __ATOMIC_ACQUIRE,
                                    __ATOMIC_ACQUIRE)) {
        st = stbtt_InitFont(&f->info, sym_data(face),
                            stbtt_GetFontOffsetForIndex(sym_data(face), 0)) ? 2 : -1;
        __atomic_store_n(&f->loaded, st, __ATOMIC_RELEASE);
    }
    while (st == 1)
        st = __atomic_load_n(&f->loaded, __ATOMIC_ACQUIRE);
    return st == 2 ? f : NULL;
}

/* After a bake without the symbol faces (no menu layer), none is drawn:
 * a prompt writes the control's name instead. */
int nv2a_ovl_font_has_symbol(int face, uint32_t cp)
{
    struct sym_face *f = sym_face(face);
    if (s_font.px && !s_font.symbols)
        return 0;
    return f && cp >= PUA_FIRST && cp <= PUA_LAST && stbtt_FindGlyphIndex(&f->info, (int)cp);
}

int nv2a_ovl_font_symbols(void)
{
    return s_font.px && s_font.symbols;
}

void nv2a_ovl_font_free(void)
{
    int i;
    free(s_font.store);
    free(s_font.sym_store);
    free(s_font.px);
    for (i = 0; i < OVL_TEXT_FACES; i++)
        free(s_zero.v[i]);
    memset(&s_zero, 0, sizeof s_zero);
    s_font.store = NULL;
    s_font.sym_store = NULL;
    s_font.symbols = 0;
    s_font.px = NULL;
    for (i = 0; i < OVL_FACES; i++) {
        free(s_font.sym[i].cps);
        s_font.sym[i].cps = NULL;
        s_font.sym[i].n = 0;
        memset(s_font.sym[i].px, 0, sizeof s_font.sym[i].px);
        memset(s_font.sym[i].ch, 0, sizeof s_font.sym[i].ch);
    }
    memset(&s_font.atlas, 0, sizeof s_font.atlas);
    memset(s_font.slot, 0, sizeof s_font.slot);
}

/* Text at or above this em packs without horizontal oversampling when
 * the largest atlas is short of room: at that size a glyph spans enough
 * pixels that the half-pixel positions add little, and it halves the
 * text's share (effective scale 3.0 with both symbol faces). 32 em is the
 * 40 px tall box the rule was set at. */
#define OVERSAMPLE_MAX_EM 32

/* One stbtt_PackFontRanges call split into its steps, so a size can be
 * tried without rendering: gather and place the boxes of one call's
 * ranges (rects), in the order the one call would. A group with no info
 * is the plain zeros, one box per text slot, drawn by draw_zeros. */
struct pack_group {
    const stbtt_fontinfo *info;
    stbtt_pack_range *r;
    int nr, over;
    stbrp_rect *rects;
    int n;
};

static float slot_scale(int slot)
{
    const struct face_metrics *m = face_of(slot);
    return m ? m->per_em * (float)s_font.slot[slot].px : 0;
}

static int place(stbtt_pack_context *pc, struct pack_group *g)
{
    int i, j;
    if (!g->info) {
        /* The padding the font's own boxes get (stbtt_PackBegin's 1). */
        for (i = 0; i < g->n; i++)
            nv2a_ovl_stb_rect_size(nv2a_ovl_stb_rect_at(g->rects, i),
                                   s_zero.ix1[i] - s_zero.ix0[i] + 1,
                                   s_zero.iy1[i] - s_zero.iy0[i] + 1);
        stbtt_PackFontRangesPackRects(pc, g->rects, g->n);
        return nv2a_ovl_stb_all_packed(g->rects, g->n);
    }
    for (i = 0; i < g->nr; i++)
        for (j = 0; j < g->r[i].num_chars; j++)
            g->r[i].chardata_for_range[j].x0 = g->r[i].chardata_for_range[j].y0 =
                g->r[i].chardata_for_range[j].x1 = g->r[i].chardata_for_range[j].y1 = 0;
    stbtt_PackSetOversampling(pc, (unsigned)g->over, 1);
    g->n = stbtt_PackFontRangesGatherRects(pc, g->info, g->r, g->nr, g->rects);
    stbtt_PackFontRangesPackRects(pc, g->rects, g->n);
    return nv2a_ovl_stb_all_packed(g->rects, g->n);
}

/* Text: one group per size, so each size gets its own .notdef; the plain
 * zeros; then one per symbol face, at 1x. groups holds room for all.
 * Returns the groups. mode 1 packs large text at 1x; mode 2 also leaves
 * out the input face's last size (twice body). */
static int pack_groups(struct pack_group *g, stbrp_rect *rects, stbtt_pack_range *r, int nr,
                       stbtt_pack_range *sr, int mode)
{
    const int big_1x = mode >= 1;
    int n = 0, i, k, at = 0;
    for (i = 0; i < nr; i += NRANGES, n++) {
        g[n].info = &s_font.text[text_face(i / NRANGES)];
        g[n].r = r + i;
        g[n].nr = NRANGES;
        g[n].over = big_1x && -r[i].font_size >= (float)OVERSAMPLE_MAX_EM ? 1 : 2;
    }
    if (s_zero.nv[OVL_TEXT_REGULAR] || s_zero.nv[OVL_TEXT_BOLD]) {
        g[n].info = NULL;
        g[n].r = NULL;
        g[n].nr = 0;
        g[n].over = 1;
        g[n].n = OVL_FONT_SLOTS;
        n++;
    }
    for (i = 0; i < OVL_FACES; i++)
        if (s_font.symbols && s_font.sym[i].n) {
            g[n].info = &s_font.sym[i].info;
            g[n].r = sr + i * OVL_SYM_SIZES;
            g[n].nr = mode >= 2 && i == OVL_FACE_INPUT ? OVL_SYM_SIZES - 1 : OVL_SYM_SIZES;
            g[n].over = 1;
            n++;
        }
    for (i = 0; i < n; i++) {
        g[i].rects = nv2a_ovl_stb_rect_at(rects, at);
        if (!g[i].info)
            at += g[i].n;
        for (k = 0; k < g[i].nr; k++)
            at += g[i].r[k].num_chars;
    }
    return n;
}

/* The zeros into their packed boxes (pixels: the glyph area's origin) and
 * their packed entries. */
static void draw_zeros(unsigned char *pixels, int stride, const struct pack_group *g)
{
    for (int i = 0; i < g->n; i++) {
        stbtt_packedchar *z = &s_font.slot[i].zero;
        float k = slot_scale(i);
        int x, y, face = text_face(i);
        stbtt__bitmap bm;
        nv2a_ovl_stb_rect_pos(nv2a_ovl_stb_rect_at(g->rects, i), &x, &y);
        bm.w = s_zero.ix1[i] - s_zero.ix0[i];
        bm.h = s_zero.iy1[i] - s_zero.iy0[i];
        if (!s_zero.nv[face] || bm.w <= 0 || bm.h <= 0) {
            memset(z, 0, sizeof *z);          /* the face's own zero is drawn */
            continue;
        }
        bm.stride = stride;
        bm.pixels = pixels + (size_t)y * (size_t)stride + (size_t)x;
        /* stb_truetype's own flatness and orientation (y up in the face). */
        stbtt_Rasterize(&bm, 0.35f, s_zero.v[face], s_zero.nv[face], k, k, 0, 0, s_zero.ix0[i],
                        s_zero.iy0[i], 1, NULL);
        z->x0 = (unsigned short)x;
        z->y0 = (unsigned short)y;
        z->x1 = (unsigned short)(x + bm.w);
        z->y1 = (unsigned short)(y + bm.h);
        z->xoff = (float)s_zero.ix0[i];
        z->yoff = (float)s_zero.iy0[i];
        z->xoff2 = (float)s_zero.ix1[i];
        z->yoff2 = (float)s_zero.iy1[i];
        z->xadvance = s_zero.adv[face] * k;
    }
}

/* Places every box in a w x h atlas; when all fit, renders the glyphs
 * into cov. */
static int try_pack(unsigned char *cov, int w, int h, struct pack_group *g, int ng)
{
    stbtt_pack_context pc;
    int ok, i;
    if (!stbtt_PackBegin(&pc, NULL, w, h - GLYPH_ROW0, w, 1, NULL))
        return 0;
    for (i = 0, ok = 1; i < ng && ok; i++)
        ok = place(&pc, &g[i]);
    if (ok) {
        memset(cov, 0, (size_t)w * h);
        pc.pixels = cov + (size_t)w * GLYPH_ROW0;
        for (i = 0; i < ng && ok; i++) {
            if (!g[i].info) {
                draw_zeros(pc.pixels, w, &g[i]);
                continue;
            }
            stbtt_PackSetOversampling(&pc, (unsigned)g[i].over, 1);
            ok = stbtt_PackFontRangesRenderIntoRects(&pc, g[i].info, g[i].r, g[i].nr,
                                                     g[i].rects);
        }
    }
    stbtt_PackEnd(&pc);
    return ok;
}

/* The plain zero (D2) from the face's slashed one: Atkinson draws its zero
 * as the outer ring and two counters, the slash being the ink between
 * them. The plain one keeps the ring and cuts one counter: the ring's own
 * outline scaled to the counters' joint bounds and wound the other way,
 * so the stroke keeps the ring's weight and shape. A zero made otherwise
 * (one counter, or none) is left out and the face's own is drawn. Bold's
 * zero is made the same way, so a number in a title or header agrees. */
static void make_zero(int face)
{
    const stbtt_fontinfo *info = &s_font.text[face];
    stbtt_vertex *v = NULL, *o;
    int n, g = stbtt_FindGlyphIndex(info, '0'), adv, lsb, i, c, start[8], nc = 0;
    float bx0[8], by0[8], bx1[8], by1[8], ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0, sx, sy;
    int outer = 0;
    if (!g || (n = stbtt_GetGlyphShape(info, g, &v)) <= 0)
        return;
    for (i = 0; i < n; i++) {
        if (v[i].type == STBTT_vmove) {
            if (nc == 8)
                goto out;
            start[nc] = i;
            bx0[nc] = bx1[nc] = v[i].x;
            by0[nc] = by1[nc] = v[i].y;
            nc++;
        } else if (!nc) {
            goto out;
        }
        c = nc - 1;
        bx0[c] = fminf(bx0[c], v[i].x);
        bx1[c] = fmaxf(bx1[c], v[i].x);
        by0[c] = fminf(by0[c], v[i].y);
        by1[c] = fmaxf(by1[c], v[i].y);
    }
    if (nc < 3)
        goto out;
    for (c = 1; c < nc; c++)
        if ((bx1[c] - bx0[c]) * (by1[c] - by0[c]) > (bx1[outer] - bx0[outer]) * (by1[outer] - by0[outer]))
            outer = c;
    for (c = 0, i = 0; c < nc; c++) {
        if (c == outer)
            continue;
        ix0 = i ? fminf(ix0, bx0[c]) : bx0[c];
        iy0 = i ? fminf(iy0, by0[c]) : by0[c];
        ix1 = i ? fmaxf(ix1, bx1[c]) : bx1[c];
        iy1 = i ? fmaxf(iy1, by1[c]) : by1[c];
        i++;
    }
    {
        int a = start[outer], b = outer + 1 < nc ? start[outer + 1] : n, m = b - a;
        float ow = bx1[outer] - bx0[outer], oh = by1[outer] - by0[outer];
        if (m < 2 || ow <= 0 || oh <= 0 || ix1 <= ix0 || iy1 <= iy0)
            goto out;
        sx = (ix1 - ix0) / ow;
        sy = (iy1 - iy0) / oh;
        o = malloc(sizeof *o * (size_t)(2 * m));
        if (!o)
            goto out;
        memcpy(o, v + a, sizeof *o * (size_t)m);
#define ZX(x) ((short)lroundf(ix0 + ((float)(x) - bx0[outer]) * sx))
#define ZY(y) ((short)lroundf(iy0 + ((float)(y) - by0[outer]) * sy))
        /* Reversed: segment k ran from point k-1 to k with its control;
         * it now runs from k to k-1 with the same control. */
        o[m] = v[b - 1];
        o[m].type = STBTT_vmove;
        o[m].x = ZX(v[b - 1].x);
        o[m].y = ZY(v[b - 1].y);
        for (i = 1; i < m; i++) {
            const stbtt_vertex *seg = &v[b - i], *to = &v[b - i - 1];
            stbtt_vertex *d = &o[m + i];
            *d = *seg;
            d->x = ZX(to->x);
            d->y = ZY(to->y);
            d->cx = ZX(seg->cx);
            d->cy = ZY(seg->cy);
        }
#undef ZX
#undef ZY
        s_zero.v[face] = o;
        s_zero.nv[face] = 2 * m;
    }
    stbtt_GetGlyphHMetrics(info, g, &adv, &lsb);
    s_zero.adv[face] = (float)adv;
    for (i = 0; i < OVL_FONT_SLOTS; i++) {
        float k = slot_scale(i);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        if (text_face(i) != face)
            continue;
        stbtt_GetGlyphBitmapBox(info, g, k, k, &x0, &y0, &x1, &y1);
        s_zero.ix0[i] = x0;
        s_zero.iy0[i] = y0;
        s_zero.ix1[i] = x1;
        s_zero.iy1[i] = y1;
    }
out:
    stbtt_FreeShape(info, v);
}

/* The symbol faces' code points and their packing ranges into sr. Returns
 * 0 or -1 when out of memory; a face that does not load is left out and
 * its glyphs fall back to their text names. */
static int sym_ranges(float s, stbtt_pack_range *sr, int *nglyphs)
{
    /* The glyph boxes the menu draws, so a symbol maps texel for texel at
     * the scale it was baked for: a small line's and a body line's glyph
     * (nv2a_ovl_glyph_box's rule, the line less its insets: 4u + 1 and
     * 5u + 1 at an odd u, where 4u and 5u were baked and every footer,
     * row and pane glyph was shrunk from the next size up), then in units
     * the rail's and the header's 6u icons and the rebinding prompt's
     * twice-body glyph. */
    static const int tok[OVL_FACES][OVL_SYM_SIZES] = {
        [OVL_FACE_ICONS] = { 0, 0, 6 },
        [OVL_FACE_INPUT] = { 0, 0, 10 },
    };
    static const int role[2] = { OVL_ROLE_SMALL, OVL_ROLE_BODY };
    int total = 0, i, k, cp, u = nv2a_ovl_unit(s);
    stbtt_packedchar *p;
    memset(sr, 0, sizeof *sr * OVL_FACES * OVL_SYM_SIZES);
    for (i = 0; i < OVL_FACES; i++) {
        struct sym_face *f = sym_face(i);
        if (!f)
            continue;
        f->cps = malloc(sizeof *f->cps * (PUA_LAST - PUA_FIRST + 1));
        if (!f->cps)
            return -1;
        for (cp = PUA_FIRST; cp <= PUA_LAST; cp++)
            if (stbtt_FindGlyphIndex(&f->info, cp))
                f->cps[f->n++] = cp;
        total += f->n * OVL_SYM_SIZES;
    }
    *nglyphs = total;
    s_font.sym_store = calloc((size_t)total + 1, sizeof *s_font.sym_store);
    if (!s_font.sym_store)
        return -1;
    p = s_font.sym_store;
    for (i = 0; i < OVL_FACES; i++) {
        struct sym_face *f = &s_font.sym[i];
        for (k = 0; k < OVL_SYM_SIZES && f->n; k++) {
            stbtt_pack_range *pr = &sr[i * OVL_SYM_SIZES + k];
            if (tok[i][k]) {
                f->px[k] = u * tok[i][k];
            } else {
                mu_Font rf = nv2a_ovl_role_font(role[k], s, 0);
                int inset = OVL_FONT_INSET(rf);
                f->px[k] = nv2a_ovl_text_height(rf) - 2 * inset;
                if (f->px[k] < 1)
                    f->px[k] = 1;
            }
            pr->font_size = (float)f->px[k];
            pr->array_of_unicode_codepoints = f->cps;
            pr->num_chars = f->n;
            pr->chardata_for_range = p;
            f->ch[k] = p;
            p += f->n;
        }
    }
    return 0;
}

int nv2a_ovl_font_bake(uint32_t out_h, int symbols)
{
    /* w, h, and the pack_groups mode: 1 drops large text's oversampling,
     * 2 also the input face's twice-body size. */
    static const int sizes[][3] = {
        { 512, 1024, 0 }, { 1024, 1024, 0 }, { 2048, 2048, 0 }, { 2048, 2048, 1 },
        { 2048, 2048, 2 },
    };
    /* At the display's height when it is known, the size a
     * fullscreen menu draws at, so the Deck's text is not grown from a
     * 1080-line bake. Both scales include the display floor and
     * overlay.ui_scale and stop at OVL_UI_SCALE_MAX, the bound test_fit
     * proves fits 2048x2048 with the symbols (a Retina floor of 2 at
     * ui_scale 1.5 or more reaches it). Past 2.0 the bake also keeps to
     * the output's own scale: a small window on a 4K or Retina display
     * draws smaller than the display's size, and baking past that only
     * costs bake time and the large text's oversampling. */
    uint32_t lines = nv2a_ovl_bake_lines(out_h);
    float s = nv2a_ovl_ui_scale_shown(lines), s0 = nv2a_ovl_ui_scale_shown(out_h);
    int per = 0, i, k, si;
    stbtt_pack_range r[OVL_FONT_SLOTS * NRANGES];
    stbtt_pack_range sr[OVL_FACES * OVL_SYM_SIZES];
    struct pack_group g[OVL_FONT_SLOTS + 1 + OVL_FACES];
    stbrp_rect *rects = NULL;
    unsigned char *cov = NULL;
    int w = 0, h = 0, packed = 0, nsym = 0, ng, one = 0;
    uint64_t t0 = nv2a_ovl_now_ns();

    if (s > s0 && s > 2.0f)
        s = s0 > 2.0f ? s0 : 2.0f;
    nv2a_ovl_font_free();
    for (i = 0; i < OVL_TEXT_FACES; i++)
        if (!stbtt_InitFont(&s_font.text[i], text_data(i),
                            stbtt_GetFontOffsetForIndex(text_data(i), 0))) {
            fprintf(stderr, OVL_LOGP "font: the embedded %s face does not load\n",
                    i == OVL_TEXT_BOLD ? "bold" : "regular");
            return -1;
        }

    for (i = 0; i < NRANGES; i++)
        per += s_ranges[i].n;
    s_font.store = calloc((size_t)per * OVL_FONT_SLOTS, sizeof *s_font.store);
    if (!s_font.store)
        goto oom;
    {
        stbtt_packedchar *p = s_font.store;
        for (si = 0; si < OVL_FONT_SLOTS; si++) {
            s_font.slot[si].px = nv2a_ovl_slot_px(si, s);
            for (i = 0; i < NRANGES; i++) {
                stbtt_pack_range *pr = &r[si * NRANGES + i];
                memset(pr, 0, sizeof *pr);
                /* Negative: the size is the em, not the face's box. */
                pr->font_size = -(float)s_font.slot[si].px;
                pr->first_unicode_codepoint_in_range = s_ranges[i].first;
                pr->num_chars = range_n(si, i);
                pr->chardata_for_range = p;
                s_font.slot[si].ch[i] = p;
                p += s_ranges[i].n;
            }
        }
    }
    for (i = 0; i < OVL_TEXT_FACES; i++)
        make_zero(i);
    s_font.symbols = !!symbols;
    memset(sr, 0, sizeof sr);
    if (symbols && sym_ranges(s, sr, &nsym))
        goto oom;
    rects = nv2a_ovl_stb_rects(per * OVL_FONT_SLOTS + OVL_FONT_SLOTS + nsym);
    if (!rects)
        goto oom;
    for (k = 0; k < (int)(sizeof sizes / sizeof sizes[0]) && !packed; k++) {
        if (!cov || w != sizes[k][0] || h != sizes[k][1]) {
            free(cov);
            w = sizes[k][0];
            h = sizes[k][1];
            cov = malloc((size_t)w * h);
        }
        if (!cov)
            goto oom;
        ng = pack_groups(g, rects, r, OVL_FONT_SLOTS * NRANGES, sr, sizes[k][2]);
        packed = try_pack(cov, w, h, g, ng);
        one = sizes[k][2];
    }
    free(rects);
    rects = NULL;
    if (!packed) {
        fprintf(stderr, OVL_LOGP "font: the glyphs do not fit a %dx%d atlas\n", w, h);
        free(cov);
        nv2a_ovl_font_free();
        return -1;
    }
    /* Unpacked, so sym_lookup must not pick it. */
    if (one >= 2)
        s_font.sym[OVL_FACE_INPUT].px[OVL_SYM_SIZES - 1] = 0;
    s_font.px = malloc((size_t)w * h * 4);
    if (!s_font.px)
        goto oom;
    for (i = 0; i < w * h; i++)
        s_font.px[i] = 0x01010101u * cov[i];
    free(cov);
    cov = NULL;
    for (i = 0; i < WHITE_ROWS; i++)
        for (k = 0; k < WHITE_ROWS; k++)
            s_font.px[i * w + k] = 0xffffffffu;

    /* Tabular digits: every digit advanced by the widest, so the strip's
     * numbers do not shuffle as they change. */
    for (si = 0; si < OVL_FONT_SLOTS; si++) {
        float m = 0;
        for (i = '0'; i <= '9'; i++)
            if (s_font.slot[si].ch[1][i - 0x20].xadvance > m)
                m = s_font.slot[si].ch[1][i - 0x20].xadvance;
        s_font.slot[si].tab_adv = m;
    }
    s_font.atlas.px = s_font.px;
    s_font.atlas.w = (uint32_t)w;
    s_font.atlas.h = (uint32_t)h;
    s_font.atlas.gen = ++s_font.gen;
    if (symbols)
        fprintf(stderr, OVL_LOGP "atlas %dx%d %.1f ms (%d glyphs at %d/%d/%d em, bold "
                "%d/%d em%s, %d icons, %d input glyphs, for %u lines)\n",
                w, h, (double)(nv2a_ovl_now_ns() - t0) / 1e6, per,
                s_font.slot[OVL_FONT_CAPTION].px, s_font.slot[OVL_FONT_SMALL].px,
                s_font.slot[OVL_FONT_BODY].px, s_font.slot[OVL_FONT_DISPLAY_HEADER].px,
                s_font.slot[OVL_FONT_DISPLAY_TITLE].px,
                one >= 2 ? ", large at 1x, no 2x prompt" : one ? ", large at 1x" : "",
                s_font.sym[OVL_FACE_ICONS].n, s_font.sym[OVL_FACE_INPUT].n, lines);
    else
        fprintf(stderr, OVL_LOGP "atlas %dx%d %.1f ms (%d glyphs at %d/%d/%d em, bold "
                "%d/%d em%s for %u lines)\n",
                w, h, (double)(nv2a_ovl_now_ns() - t0) / 1e6, per,
                s_font.slot[OVL_FONT_CAPTION].px, s_font.slot[OVL_FONT_SMALL].px,
                s_font.slot[OVL_FONT_BODY].px, s_font.slot[OVL_FONT_DISPLAY_HEADER].px,
                s_font.slot[OVL_FONT_DISPLAY_TITLE].px,
                one ? ", large at 1x" : "", lines);
    return 0;
oom:
    free(rects);
    free(cov);
    nv2a_ovl_font_free();
    fprintf(stderr, OVL_LOGP "font: out of memory\n");
    return -1;
}

const struct nv2a_ovl_atlas *nv2a_ovl_font_atlas(void)
{
    return s_font.px ? &s_font.atlas : NULL;
}

void nv2a_ovl_font_white_uv(float *u, float *v)
{
    *u = s_font.atlas.w ? 2.0f / (float)s_font.atlas.w : 0;
    *v = s_font.atlas.h ? 2.0f / (float)s_font.atlas.h : 0;
}

uint32_t nv2a_ovl_utf8_next(const char **sp, const char *end)
{
    const unsigned char *s = (const unsigned char *)*sp;
    uint32_t c;
    int n, i;
    if (s >= (const unsigned char *)end)
        return 0;
    c = *s;
    if (c < 0x80) {
        *sp += 1;
        return c;
    }
    if ((c & 0xE0) == 0xC0) { n = 1; c &= 0x1F; }
    else if ((c & 0xF0) == 0xE0) { n = 2; c &= 0x0F; }
    else if ((c & 0xF8) == 0xF0) { n = 3; c &= 0x07; }
    else { *sp += 1; return 0xFFFD; }
    for (i = 1; i <= n; i++) {
        if (s + i >= (const unsigned char *)end || (s[i] & 0xC0) != 0x80) {
            *sp += i;
            return 0xFFFD;
        }
        c = (c << 6) | (s[i] & 0x3F);
    }
    *sp += n + 1;
    return c;
}

/* The Regular slot baked largest: a Bold slot's stand-in for the code
 * points it leaves out (range_n), shrunk or grown least. */
static int regular_stand_in(void)
{
    int s, best = -1;
    for (s = 0; s < OVL_FONT_SLOTS; s++)
        if (text_face(s) == OVL_TEXT_REGULAR && s_font.slot[s].px
            && (best < 0 || s_font.slot[s].px > s_font.slot[best].px))
            best = s;
    return best;
}

/* cp's packed glyph in slot, in the slot's baked pixels. tmp holds a
 * stand-in's glyph, its metrics scaled from the Regular slot's px to
 * slot's: the face has the code point, but the slot did not bake it, and
 * its own entry is empty (no ink, no advance). */
static const stbtt_packedchar *lookup(int slot, uint32_t cp, stbtt_packedchar *tmp)
{
    int i, s;
    /* Basic Latin is whole in the face; a baked code point beyond it may
     * still be missing from it (Atkinson Hyperlegible has no arrows), and
     * its packed entry is then empty. */
    if (cp >= 0x20 && cp < 0x7F)
        return &s_font.slot[slot].ch[1][cp - 0x20];
    if (stbtt_FindGlyphIndex(&s_font.text[text_face(slot)], (int)cp)) {
        for (i = 1; i < NRANGES; i++)
            if (cp >= (uint32_t)s_ranges[i].first
                && cp < (uint32_t)(s_ranges[i].first + range_n(slot, i)))
                return &s_font.slot[slot].ch[i][cp - (uint32_t)s_ranges[i].first];
        if (text_face(slot) != OVL_TEXT_REGULAR && (s = regular_stand_in()) >= 0) {
            const stbtt_packedchar *b = lookup(s, cp, tmp);
            float k = (float)s_font.slot[slot].px / (float)s_font.slot[s].px;
            *tmp = *b;
            tmp->xoff *= k;
            tmp->yoff *= k;
            tmp->xoff2 *= k;
            tmp->yoff2 *= k;
            tmp->xadvance *= k;
            return tmp;
        }
    }
    return &s_font.slot[slot].ch[0][0];   /* .notdef */
}

static int slot_of(mu_Font f)
{
    int s = OVL_FONT_SLOT(f);
    return s < OVL_FONT_SLOTS ? s : OVL_FONT_BODY;
}

static int px_of(mu_Font f)
{
    int px = OVL_FONT_PX(f);
    return px ? px : s_font.slot[slot_of(f)].px;
}

static int is_digit(uint32_t cp) { return cp >= '0' && cp <= '9'; }

/* The slot's tracking in baked pixels, added to every advance. */
static float track_of(const struct slot *sl, int slot)
{
    return (float)(nv2a_ovl_slot_track[slot] * sl->px) / 1000.0f;
}

int nv2a_ovl_font_glyph(mu_Font font, uint32_t cp, float *x, float y,
                        struct nv2a_ovl_quad *q)
{
    int slot = slot_of(font);
    const struct slot *sl = &s_font.slot[slot];
    const stbtt_packedchar *b;
    stbtt_packedchar tmp;
    float k, adv, off = 0;
    if (!s_font.px || !sl->px)
        return 0;
    b = OVL_FONT_TAB(font) && cp == '0' && sl->zero.x1 > sl->zero.x0 ? &sl->zero
                                                                     : lookup(slot, cp, &tmp);
    k = (float)px_of(font) / (float)sl->px;
    adv = b->xadvance;
    if (OVL_FONT_TAB(font) && is_digit(cp)) {
        off = (sl->tab_adv - adv) * 0.5f;
        adv = sl->tab_adv;
    }
    adv += track_of(sl, slot);
    q->x0 = *x + (b->xoff + off) * k;
    q->x1 = *x + (b->xoff2 + off) * k;
    q->y0 = y + b->yoff * k;
    q->y1 = y + b->yoff2 * k;
    q->u0 = (float)b->x0 / (float)s_font.atlas.w;
    q->u1 = (float)b->x1 / (float)s_font.atlas.w;
    q->v0 = (float)(b->y0 + GLYPH_ROW0) / (float)s_font.atlas.h;
    q->v1 = (float)(b->y1 + GLYPH_ROW0) / (float)s_font.atlas.h;
    *x += adv * k;
    return b->x1 > b->x0 && b->y1 > b->y0;
}

/* The face's box and ascent at font's em, in pixels. */
static float box_of(mu_Font font, float *asc, float *desc)
{
    const struct face_metrics *m = face_of(slot_of(font));
    float k = m ? m->per_em * (float)px_of(font) : 0;
    if (asc)
        *asc = m ? m->asc * k : 0;
    if (desc)
        *desc = m ? m->desc * k : 0;
    return m ? (m->asc - m->desc) * k : (float)px_of(font);
}

float nv2a_ovl_font_box(mu_Font font)
{
    return box_of(font, NULL, NULL);
}

int nv2a_ovl_text_baseline(mu_Font font, int line_top, int lh)
{
    float asc, desc;
    box_of(font, &asc, &desc);
    return line_top + nv2a_ovl_baseline_off(lh, asc, desc);
}

mu_Font nv2a_ovl_role_font(int role, float s, int tab)
{
    const struct face_metrics *m;
    int em, u, lh, slot;
    if (role < 0 || role >= OVL_ROLES)
        role = OVL_ROLE_BODY;
    slot = nv2a_ovl_role_tok[role].slot;
    m = face_of(slot);
    em = nv2a_ovl_role_em(role, s);
    u = nv2a_ovl_unit(s);
    lh = nv2a_ovl_line_box(nv2a_ovl_role_tok[role].lh_u, u,
                           m ? (m->asc - m->desc) * m->per_em * (float)em : (float)em);
    return OVL_FONT_LH(slot, em, tab, lh > 0xfff ? 0xfff : lh,
                       nv2a_ovl_glyph_inset(u) > 15 ? 15 : nv2a_ovl_glyph_inset(u));
}

int nv2a_ovl_text_width(mu_Font font, const char *str, int len)
{
    const char *end;
    float x = 0;
    int slot = slot_of(font);
    const struct slot *sl = &s_font.slot[slot];
    stbtt_packedchar tmp;
    if (!s_font.px || !sl->px)
        return 0;
    if (len < 0)
        len = (int)strlen(str);
    end = str + len;
    while (str < end) {
        uint32_t cp = nv2a_ovl_utf8_next(&str, end);
        x += (OVL_FONT_TAB(font) && is_digit(cp) ? sl->tab_adv : lookup(slot, cp, &tmp)->xadvance)
           + track_of(sl, slot);
    }
    return (int)ceilf(x * (float)px_of(font) / (float)sl->px);
}

int nv2a_ovl_text_height(mu_Font font)
{
    int lh = OVL_FONT_LHPX(font);
    return lh ? lh : (int)ceilf(box_of(font, NULL, NULL));
}

/* The packed glyph of cp in face, at the baked size that suits a box of
 * box pixels: the smallest at least as large (a symbol shrunk stays
 * crisper than one grown), else the largest. */
static const stbtt_packedchar *sym_lookup(int face, uint32_t cp, float box, int *px)
{
    const struct sym_face *f;
    int lo = 0, hi, k, at = -1, best = -1;
    if (face < 0 || face >= OVL_FACES || !s_font.px)
        return NULL;
    f = &s_font.sym[face];
    hi = f->n - 1;
    while (lo <= hi && at < 0) {
        int mid = (lo + hi) / 2;
        if (f->cps[mid] == (int)cp)
            at = mid;
        else if (f->cps[mid] < (int)cp)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    if (at < 0)
        return NULL;
    for (k = 0; k < OVL_SYM_SIZES; k++)
        if (f->px[k] && (float)f->px[k] + 0.5f >= box && (best < 0 || f->px[k] < f->px[best]))
            best = k;
    if (best < 0)
        for (k = 0; k < OVL_SYM_SIZES; k++)
            if (best < 0 || f->px[k] > f->px[best])
                best = k;
    *px = f->px[best];
    return &f->ch[best][at];
}

int nv2a_ovl_font_symbol(int face, uint32_t cp, float x, float y, float box,
                         struct nv2a_ovl_quad *q)
{
    int px = 0;
    const stbtt_packedchar *b = sym_lookup(face, cp, box, &px);
    float k, w, h;
    if (!b || b->x1 <= b->x0 || b->y1 <= b->y0)
        return 0;
    /* Centred on its ink: Lucide's glyphs sit on the baseline at x 0, and
     * an input glyph's own margins differ by shape. Whole pixels, so a
     * symbol at its baked size maps texel for texel. */
    k = box / (float)px;
    w = (b->xoff2 - b->xoff) * k;
    h = (b->yoff2 - b->yoff) * k;
    q->x0 = floorf(x + (box - w) * 0.5f + 0.5f);
    q->y0 = floorf(y + (box - h) * 0.5f + 0.5f);
    q->x1 = q->x0 + w;
    q->y1 = q->y0 + h;
    q->u0 = (float)b->x0 / (float)s_font.atlas.w;
    q->u1 = (float)b->x1 / (float)s_font.atlas.w;
    q->v0 = (float)(b->y0 + GLYPH_ROW0) / (float)s_font.atlas.h;
    q->v1 = (float)(b->y1 + GLYPH_ROW0) / (float)s_font.atlas.h;
    return 1;
}
