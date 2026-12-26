/*
 * nv2a_overlay_touch.c - the TOUCH layer: the on-screen touch controls
 * drawn from a plain snapshot (nv2a_overlay.h, the touch-controls design,
 * D8).
 *
 * The list is built directly, not through microui: a control is a fill and
 * a ring, and a ring is a band between two outlines, which a stack of
 * filled shapes cannot draw over a semi-transparent fill without the
 * overlap showing. Every shape is a rounded rect (a circle is one whose
 * corner radius is half its side) drawn as feathered fans and bands of
 * premultiplied white texels from the atlas, and the glyphs come from the
 * atlas's input and icon faces, so the presenters draw the list as they
 * draw every other layer: one command, texture 0, no new backend code.
 *
 * The layer is composed from pieces: each control, and a
 * stick's base and knob apart, is built once into its own vertex run and
 * copied into the list while its inputs stay the same. A finger on a
 * stick moves the knob on every frame, and rebuilding the whole pad for
 * it (trigonometry, a full-list checksum) cost the window's thread a
 * share of a phone core. The list is byte for byte what the direct build
 * gives (the overlay ctest pins it), and the corner tables replace the
 * per-point sinf/cosf with the same values.
 *
 * The layout editor (touch-layout-editor D10) adds a mark ring around a
 * selected or overlapped control and its own chrome: toolbar pills, the
 * corner handle, the readout, the confirm bar and the snap grid. Each is a
 * piece like a control, keyed by its fields, so a still editor rebuilds
 * nothing and a drag rebuilds one control's piece and its marks.
 */
#include "nv2a_overlay_glyph.h"
#include "nv2a_overlay_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* The Duke's D-pad bits (input/xinput_xbox.h; the kernel does not
 * include the input layer). */
#define DPAD_UP 0x1u
#define DPAD_DOWN 0x2u
#define DPAD_LEFT 0x4u
#define DPAD_RIGHT 0x8u
#define FAMILY_XBOX 0           /* XBOX_PAD_FAMILY_XBOX: the touch pad is a Duke */

struct em {
    struct nv2a_ovl_build *b;
    float wu, wv;               /* the white texel */
};

/* A rounded rect: its four corner centres (br, bl, tl, tr) and radius. */
struct shape {
    float cx[4], cy[4], r;
};

static uint32_t premul(int r, int g, int b, float a)
{
    unsigned char p[4];
    uint32_t v;
    int ia = (int)(a * 255.0f + 0.5f);
    ia = ia < 0 ? 0 : ia > 255 ? 255 : ia;
    p[0] = (unsigned char)((r * ia + 127) / 255);
    p[1] = (unsigned char)((g * ia + 127) / 255);
    p[2] = (unsigned char)((b * ia + 127) / 255);
    p[3] = (unsigned char)ia;
    memcpy(&v, p, 4);
    return v;
}

static uint32_t tint(mu_Color c, float a)
{
    return premul(c.r, c.g, c.b, a);
}

static int room(struct em *e, uint32_t nv, uint32_t ni)
{
    struct nv2a_ovl_build *b = e->b;
    if (b->nvtx + nv > b->cap_vtx || b->nidx + ni > b->cap_idx) {
        b->cut = 1;
        return 0;
    }
    return 1;
}

static uint16_t vtx(struct em *e, float x, float y, float u, float v, uint32_t rgba)
{
    struct nv2a_ovl_build *b = e->b;
    struct nv2a_ovl_vtx *p = &b->vtx[b->nvtx];
    p->x = x;
    p->y = y;
    p->u = u;
    p->v = v;
    p->rgba = rgba;
    return (uint16_t)b->nvtx++;
}

static void tri(struct em *e, uint16_t a, uint16_t b0, uint16_t b1)
{
    struct nv2a_ovl_build *b = e->b;
    b->idx[b->nidx++] = a;
    b->idx[b->nidx++] = b0;
    b->idx[b->nidx++] = b1;
    b->cmd[0].count += 3;
}

static struct shape circle(float x, float y, float r)
{
    struct shape s;
    for (int k = 0; k < 4; k++) {
        s.cx[k] = x;
        s.cy[k] = y;
    }
    s.r = r;
    return s;
}

static struct shape rrect(float x0, float y0, float x1, float y1, float r)
{
    struct shape s;
    float lim = fminf(x1 - x0, y1 - y0) * 0.5f;
    if (r > lim)
        r = lim;
    s.cx[0] = x1 - r; s.cy[0] = y1 - r;
    s.cx[1] = x0 + r; s.cy[1] = y1 - r;
    s.cx[2] = x0 + r; s.cy[2] = y0 + r;
    s.cx[3] = x1 - r; s.cy[3] = y0 + r;
    s.r = r;
    return s;
}

/* Points per corner: smooth at a thumb's size, few on a small one. */
#define SEGS_MAX 16
static int corner_segs(float r)
{
    int n = (int)(r / 4.0f);
    return n < 3 ? 3 : n > SEGS_MAX ? SEGS_MAX : n;
}

/* A quarter turn's cos and sin at each of a corner's n + 1 points, for
 * every n corner_segs gives: the values outline() computed per point, so
 * the list does not change. Off (the ctest's direct build): per point. */
static float s_cs[SEGS_MAX + 1][SEGS_MAX + 1][2];
static int s_cs_ready, s_cs_on;

static void corner_tables(void)
{
    for (int n = 3; n <= SEGS_MAX; n++)
        for (int i = 0; i <= n; i++) {
            float a = (float)i / (float)n * 1.57079633f;
            s_cs[n][i][0] = cosf(a);
            s_cs[n][i][1] = sinf(a);
        }
    s_cs_ready = 1;
}

/* The outline of s moved out by off (in by a negative one), as p points
 * starting at out (x, y pairs). */
static int outline(const struct shape *s, float off, float *out)
{
    static const float qx[4] = { 1, -1, -1, 1 }, qy[4] = { 1, 1, -1, -1 };
    int n = corner_segs(s->r), p = 0;
    float r = s->r + off;
    const float (*cs)[2] = s_cs_on ? s_cs[n] : NULL;
    if (r < 0)
        r = 0;
    for (int k = 0; k < 4; k++)
        for (int i = 0; i <= n; i++) {
            float c, sn, dx, dy;
            if (cs) {
                c = cs[i][0];
                sn = cs[i][1];
            } else {
                float a = (float)i / (float)n * 1.57079633f;
                c = cosf(a);
                sn = sinf(a);
            }
            /* Corner k sweeps a quarter turn from its first axis,
             * counter-clockwise in screen space (y down). */
            dx = (k & 1) ? sn : c;
            dy = (k & 1) ? c : sn;
            out[2 * p] = s->cx[k] + dx * qx[k] * r;
            out[2 * p + 1] = s->cy[k] + dy * qy[k] * r;
            p++;
        }
    return p;
}

#define MAX_PTS (4 * (SEGS_MAX + 1))

/* The shape filled, its edge a one-pixel ramp. */
static void fill(struct em *e, const struct shape *s, uint32_t col)
{
    float in[2 * MAX_PTS], out[2 * MAX_PTS];
    int p = outline(s, -0.5f, in);
    uint16_t c, first;
    outline(s, 0.5f, out);
    if (!room(e, (uint32_t)(1 + 2 * p), (uint32_t)(9 * p)))
        return;
    c = vtx(e, (s->cx[0] + s->cx[2]) * 0.5f, (s->cy[0] + s->cy[2]) * 0.5f, e->wu, e->wv, col);
    first = (uint16_t)e->b->nvtx;
    for (int i = 0; i < p; i++) {
        vtx(e, in[2 * i], in[2 * i + 1], e->wu, e->wv, col);
        vtx(e, out[2 * i], out[2 * i + 1], e->wu, e->wv, 0);
    }
    for (int i = 0; i < p; i++) {
        uint16_t a = (uint16_t)(first + 2 * i), b = (uint16_t)(first + 2 * ((i + 1) % p));
        tri(e, c, a, b);
        tri(e, a, (uint16_t)(a + 1), (uint16_t)(b + 1));
        tri(e, a, (uint16_t)(b + 1), b);
    }
}

/* A band of width w just inside the shape's edge, both edges ramped. */
static void ring(struct em *e, const struct shape *s, float w, uint32_t col)
{
    float o[4][2 * MAX_PTS];
    const float off[4] = { -w - 0.5f, -w + 0.5f, -0.5f, 0.5f };
    const uint32_t c[4] = { 0, col, col, 0 };
    int p = 0;
    uint16_t first;
    for (int k = 0; k < 4; k++)
        p = outline(s, off[k], o[k]);
    if (!room(e, (uint32_t)(4 * p), (uint32_t)(18 * p)))
        return;
    first = (uint16_t)e->b->nvtx;
    for (int i = 0; i < p; i++)
        for (int k = 0; k < 4; k++)
            vtx(e, o[k][2 * i], o[k][2 * i + 1], e->wu, e->wv, c[k]);
    for (int i = 0; i < p; i++) {
        uint16_t a = (uint16_t)(first + 4 * i), b = (uint16_t)(first + 4 * ((i + 1) % p));
        for (int k = 0; k < 3; k++) {
            tri(e, (uint16_t)(a + k), (uint16_t)(a + k + 1), (uint16_t)(b + k + 1));
            tri(e, (uint16_t)(a + k), (uint16_t)(b + k + 1), (uint16_t)(b + k));
        }
    }
}

static void quad(struct em *e, const struct nv2a_ovl_quad *q, uint32_t col)
{
    uint16_t a;
    if (!room(e, 4, 6))
        return;
    a = vtx(e, q->x0, q->y0, q->u0, q->v0, col);
    vtx(e, q->x1, q->y0, q->u1, q->v0, col);
    vtx(e, q->x1, q->y1, q->u1, q->v1, col);
    vtx(e, q->x0, q->y1, q->u0, q->v1, col);
    tri(e, a, (uint16_t)(a + 1), (uint16_t)(a + 2));
    tri(e, a, (uint16_t)(a + 2), (uint16_t)(a + 3));
}

/* A symbol of face centred on (x, y) in a box of side box. */
static void symbol(struct em *e, int face, uint32_t cp, float x, float y, float box, uint32_t col)
{
    struct nv2a_ovl_quad q;
    if (nv2a_ovl_font_symbol(face, cp, x - box * 0.5f, y - box * 0.5f, box, &q))
        quad(e, &q, col);
}

static void glyph(struct em *e, const struct nv2a_ovl_touch_item *it, float box, uint32_t col)
{
    if (it->icon) {
        symbol(e, OVL_FACE_ICONS, it->icon, it->x, it->y, box, col);
    } else if (it->src) {
        nv2a_ovl_glyph g = nv2a_ovl_glyph_src(FAMILY_XBOX, it->src);
        if (NV2A_OVL_GLYPH_KIND(g) == NV2A_OVL_GLYPH_INPUT)
            symbol(e, OVL_FACE_INPUT, NV2A_OVL_GLYPH_CODE(g), it->x, it->y, box, col);
    }
}

/* A word centred on (x, y), its em px. */
static void label(struct em *e, const char *s, float x, float y, int px, uint32_t col)
{
    mu_Font f = OVL_FONT(OVL_FONT_SMALL, px < 6 ? 6 : px, 0);
    int lh = nv2a_ovl_text_height(f);
    float pen = x - (float)nv2a_ovl_text_width(f, s, -1) * 0.5f;
    float base = (float)nv2a_ovl_text_baseline(f, (int)(y - (float)lh * 0.5f), lh);
    const char *end = s + strlen(s);
    while (s < end) {
        struct nv2a_ovl_quad q;
        uint32_t cp = nv2a_ovl_utf8_next(&s, end);
        if (nv2a_ovl_font_glyph(f, cp, &pen, base, &q))
            quad(e, &q, col);
    }
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* The largest em up to px at which s fits in w pixels: an action's label
 * or an editor word in its pill. */
static int fit_px(const char *s, int px, float w)
{
    while (px > 6 && (float)nv2a_ovl_text_width(OVL_FONT(OVL_FONT_SMALL, px, 0), s, -1) > w)
        px--;
    return px;
}

/* The mark (D10): a ring just outside the control, the accent for the
 * selected one, the warning colour for one that overlaps another; both,
 * the warning one outermost. */
static void mark_rings(struct em *e, const struct nv2a_ovl_touch_item *it, float lw)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    float gap = lw + 2.0f, w = fmaxf(2.0f, lw);
    for (int k = 0; k < 2; k++) {
        float o = gap + (float)k * (w + 2.0f);
        struct shape s;
        if (!(it->mark & (1u << k)))
            continue;
        if (it->kind == NV2A_OVL_TOUCH_PILL) {
            float h = it->r * 0.62f + o;
            s = rrect(it->x - it->r - o, it->y - h, it->x + it->r + o, it->y + h, h);
        } else {
            s = circle(it->x, it->y, it->r + o + w);
        }
        ring(e, &s, w, tint(k ? t->warn : t->accent, 1.0f));
    }
}

/* The editor's chrome (D10). */
static void draw_chrome(struct em *e, const struct nv2a_ovl_touch_item *it)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    static const mu_Color white = { 255, 255, 255, 255 };
    float h = it->h > 0 ? it->h : it->r;
    float lw = fmaxf(1.5f, h * 0.08f);
    int on = it->pressed != 0;

    switch (it->kind) {
    case NV2A_OVL_TOUCH_TOOL: {
        struct shape s = rrect(it->x - it->r, it->y - h, it->x + it->r, it->y + h, h * 0.5f);
        fill(e, &s, on ? tint(t->accent, 0.95f) : tint(t->surface, 0.9f));
        ring(e, &s, lw, tint(white, on ? 1.0f : 0.75f));
        if (it->label)
            label(e, it->label, it->x, it->y, fit_px(it->label, (int)(h * 0.9f), 2 * it->r - 2 * h * 0.4f),
                  tint(on ? t->on_accent : white, 1.0f));
        break;
    }
    case NV2A_OVL_TOUCH_HANDLE: {
        struct shape s = circle(it->x, it->y, it->r);
        fill(e, &s, tint(t->accent, 0.95f));
        ring(e, &s, fmaxf(1.5f, it->r * 0.2f), tint(white, 1.0f));
        break;
    }
    case NV2A_OVL_TOUCH_TEXT: {
        struct shape s = rrect(it->x - it->r, it->y - h, it->x + it->r, it->y + h, h);
        fill(e, &s, tint(t->surface, 0.85f));
        if (it->label)
            label(e, it->label, it->x, it->y, fit_px(it->label, (int)(h * 1.1f), 2 * it->r - 2 * h),
                  tint(t->text, 1.0f));
        break;
    }
    case NV2A_OVL_TOUCH_PANEL: {
        struct shape s = rrect(it->x - it->r, it->y - h, it->x + it->r, it->y + h,
                               fminf(12.0f, h * 0.3f));
        fill(e, &s, tint(t->surface, 0.95f));
        ring(e, &s, lw, tint(white, 0.6f));
        if (it->label)
            label(e, it->label, it->x, it->y - h * 0.4f,
                  fit_px(it->label, (int)(h * 0.36f), 2 * it->r - 2 * lw - 16), tint(t->text, 1.0f));
        break;
    }
    case NV2A_OVL_TOUCH_GRID: {
        /* One pixel lines at every 1/40, every tenth a little brighter, so
         * the quarters read at a glance. */
        float x0 = it->x - it->r, y0 = it->y - h, w = 2 * it->r, ht = 2 * h;
        for (int k = 1; k < 40; k++) {
            uint32_t col = tint(white, k % 10 ? 0.16f : 0.32f);
            struct nv2a_ovl_quad q;
            float gx = floorf(x0 + w * (float)k / 40.0f), gy = floorf(y0 + ht * (float)k / 40.0f);
            q.u0 = q.u1 = e->wu;
            q.v0 = q.v1 = e->wv;
            q.x0 = gx;
            q.x1 = gx + 1;
            q.y0 = y0;
            q.y1 = y0 + ht;
            quad(e, &q, col);
            q.x0 = x0;
            q.x1 = x0 + w;
            q.y0 = gy;
            q.y1 = gy + 1;
            quad(e, &q, col);
        }
        break;
    }
    default:
        break;
    }
}

/* Part 0 of an item, or a stick's knob (part 1; its part 0 is the
 * base). */
static void draw_item(struct em *e, const struct nv2a_ovl_touch_item *it, float op, int part)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    static const mu_Color white = { 255, 255, 255, 255 }, black = { 12, 12, 12, 255 };
    float hot = clampf(op + 0.35f, 0.0f, 1.0f);
    float lw = fmaxf(2.0f, it->r * 0.04f);
    int pressed = it->pressed != 0;
    uint32_t edge = tint(white, pressed ? hot : op);
    uint32_t body = pressed ? tint(t->accent, hot) : tint(t->surface, op * 0.6f);

    if (it->kind >= NV2A_OVL_TOUCH_TOOL) {
        draw_chrome(e, it);
        return;
    }
    switch (it->kind) {
    case NV2A_OVL_TOUCH_BUTTON: {
        struct shape s = circle(it->x, it->y, it->r);
        fill(e, &s, body);
        ring(e, &s, lw, edge);
        glyph(e, it, it->r * 1.3f, tint(white, pressed ? hot : op));
        break;
    }
    case NV2A_OVL_TOUCH_PILL: {
        float h = it->r * 0.62f;
        struct shape s = rrect(it->x - it->r, it->y - h, it->x + it->r, it->y + h, h);
        if (it->style == NV2A_OVL_TOUCH_BLACK || it->style == NV2A_OVL_TOUCH_WHITE) {
            /* Black and White as the Duke paints them, the word in the
             * other colour. */
            int is_black = it->style == NV2A_OVL_TOUCH_BLACK;
            mu_Color paint = is_black ? black : white, ink = is_black ? white : black;
            fill(e, &s, pressed ? tint(t->accent, hot) : tint(paint, op * 0.85f));
            ring(e, &s, lw, edge);
            if (it->label)
                label(e, it->label, it->x, it->y, (int)(h * 0.8f), tint(ink, pressed ? hot : op));
        } else {
            fill(e, &s, body);
            ring(e, &s, lw, edge);
            /* A pill with a word and no glyph (tilt_centre's CENTRE, an
             * action's label), made smaller only where it would not fit. */
            if (it->label && !it->src && !it->icon)
                label(e, it->label, it->x, it->y, fit_px(it->label, (int)(h * 0.8f), 2 * it->r),
                      tint(white, pressed ? hot : op));
            else
                glyph(e, it, h * 1.7f, tint(white, pressed ? hot : op));
        }
        break;
    }
    case NV2A_OVL_TOUCH_STICK: {
        /* The base, a ring at the rim and a knob of 0.45 of the size that
         * travels to the rim at full deflection. */
        struct shape base = circle(it->x, it->y, it->r);
        float kr = it->r * 0.45f, travel = it->r - kr;
        struct shape knob = circle(it->x + clampf(it->kx, -1, 1) * travel,
                                   it->y + clampf(it->ky, -1, 1) * travel, kr);
        if (part == 0) {
            fill(e, &base, tint(t->surface, op * 0.35f));
            ring(e, &base, lw, tint(white, op));
            break;
        }
        fill(e, &knob, body);
        ring(e, &knob, lw, edge);
        {
            struct nv2a_ovl_touch_item k = *it;
            k.x = (knob.cx[0]);
            k.y = (knob.cy[0]);
            glyph(e, &k, kr * 1.3f, tint(white, pressed ? hot : op));
        }
        break;
    }
    case NV2A_OVL_TOUCH_DPAD: {
        /* Four rounded arms around a centre square; a pressed arm lights. */
        float hw = it->r * 0.34f, rr = hw * 0.5f;
        struct shape mid = rrect(it->x - hw, it->y - hw, it->x + hw, it->y + hw, 0.5f);
        const struct { float x0, y0, x1, y1; unsigned bit; } arm[4] = {
            { it->x - hw, it->y - it->r, it->x + hw, it->y - hw, DPAD_UP },
            { it->x - hw, it->y + hw, it->x + hw, it->y + it->r, DPAD_DOWN },
            { it->x - it->r, it->y - hw, it->x - hw, it->y + hw, DPAD_LEFT },
            { it->x + hw, it->y - hw, it->x + it->r, it->y + hw, DPAD_RIGHT },
        };
        fill(e, &mid, tint(t->surface, op * 0.6f));
        for (int i = 0; i < 4; i++) {
            int on = (it->pressed & arm[i].bit) != 0;
            struct shape s = rrect(arm[i].x0, arm[i].y0, arm[i].x1, arm[i].y1, rr);
            fill(e, &s, on ? tint(t->accent, hot) : tint(t->surface, op * 0.6f));
            ring(e, &s, lw, tint(white, on ? hot : op));
        }
        break;
    }
    default:
        break;
    }
    /* With the control's own part: a stick's base, never its knob. */
    if (it->mark && part == 0)
        mark_rings(e, it, lw);
}

/* ── The pieces ──
 *
 * One window thread writes the layer, so the cache needs no lock. */

/* What a piece's vertices depend on besides its item: a change rebuilds
 * them all. */
struct touch_env {
    float op, wu, wv;
    uint64_t atlas;
    mu_Color surface, accent, warn, text, on_accent;
};

/* The longest word a cached piece keeps (Black, White, CENTRE, an
 * action's label, the editor's readout); a longer one is drawn directly
 * every time. */
#define PIECE_LABEL 32

struct piece {
    int valid;
    struct nv2a_ovl_touch_item it;  /* kx, ky 0 unless it is a knob */
    /* it.label points here: the caller's word may not outlive the draw,
     * so the key keeps its own copy. */
    char label[PIECE_LABEL];
    struct nv2a_ovl_vtx *vtx;
    uint16_t *idx;                  /* from the piece's first vertex */
    uint32_t nvtx, nidx, cap_vtx, cap_idx;
    uint32_t sum;
};

/* Room to build one piece: a D-pad of a 4K screen is about 1300
 * vertices. A piece that does not fit is drawn into the list directly. */
#define PIECE_VTX 4096
#define PIECE_IDX 16384

static struct {
    int direct;                     /* ctest: the direct build, no cache */
    uint32_t room_vtx;              /* ctest: a smaller build room; 0 PIECE_VTX */
    struct touch_env env;
    struct piece p[NV2A_OVL_TOUCH_MAX][2];
    struct nv2a_ovl_vtx *svtx;      /* the build room */
    uint16_t *sidx;
    /* The last published list, to skip one that would not change. */
    int last_ok, last_n;
    uint32_t last_w, last_h, last_sum;
    struct nv2a_ovl_touch_stats st;
} s_tc;

static uint32_t fnv_u32(uint32_t h, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        h ^= (v >> (8 * i)) & 0xffu;
        h *= 16777619u;
    }
    return h;
}

/* A piece's checksum: its vertices as nv2a_overlay_list_sum sums them,
 * then its indices from its first vertex, so the same piece sums the same
 * wherever it lands in the list. */
static uint32_t piece_sum(const struct nv2a_ovl_vtx *v, uint32_t nv, const uint16_t *idx,
                          uint32_t ni, uint32_t base)
{
    uint32_t h = nv2a_overlay_list_sum(v, nv, NULL, 0, NULL, 0);
    h = fnv_u32(h, nv);
    for (uint32_t i = 0; i < ni; i++)
        h = fnv_u32(h, (uint32_t)(uint16_t)(idx[i] - base));
    return h;
}

/* The fields a part draws from: a knob's position is the stick's knob
 * only; a base and every other control leave it out. */
static void piece_key(const struct nv2a_ovl_touch_item *it, int part,
                      struct nv2a_ovl_touch_item *k)
{
    memset(k, 0, sizeof *k);
    k->kind = it->kind;
    k->style = it->style;
    k->src = it->src;
    k->icon = it->icon;
    k->label = it->label;
    k->x = it->x;
    k->y = it->y;
    k->r = it->r;
    k->h = it->h;
    /* The mark rides part 0: selecting a stick rebuilds its base only. */
    k->mark = part == 0 ? it->mark : 0;
    if (it->kind == NV2A_OVL_TOUCH_STICK && part == 0)
        return;                     /* the base: neither pressed nor knob */
    k->pressed = it->pressed;
    if (part == 1) {
        k->kx = it->kx;
        k->ky = it->ky;
    }
}

static int key_eq(const struct nv2a_ovl_touch_item *a, const struct nv2a_ovl_touch_item *b)
{
    if (a->kind != b->kind || a->style != b->style || a->pressed != b->pressed
        || a->src != b->src || a->icon != b->icon || a->x != b->x || a->y != b->y
        || a->r != b->r || a->kx != b->kx || a->ky != b->ky || a->mark != b->mark
        || a->h != b->h)
        return 0;
    if (!a->label || !b->label)
        return a->label == b->label;
    return !strcmp(a->label, b->label);
}

/* Builds the part into the room and keeps it. 0: it did not fit (drawn
 * directly). */
static int piece_build(struct piece *pc, const struct nv2a_ovl_touch_item *it, int part,
                       const struct nv2a_ovl_touch_item *key, float op)
{
    struct nv2a_ovl_build sb;
    struct nv2a_ovl_cmd c;
    struct em e;

    pc->valid = 0;
    if (key->label && strlen(key->label) >= PIECE_LABEL)
        return 0;
    if (!s_tc.svtx) {
        s_tc.svtx = (struct nv2a_ovl_vtx *)malloc(PIECE_VTX * sizeof *s_tc.svtx);
        s_tc.sidx = (uint16_t *)malloc(PIECE_IDX * sizeof *s_tc.sidx);
        if (!s_tc.svtx || !s_tc.sidx) {
            free(s_tc.svtx);
            free(s_tc.sidx);
            s_tc.svtx = NULL;
            s_tc.sidx = NULL;
            return 0;
        }
    }
    memset(&sb, 0, sizeof sb);
    memset(&c, 0, sizeof c);
    sb.vtx = s_tc.svtx;
    sb.idx = s_tc.sidx;
    sb.cmd = &c;
    sb.cap_vtx = s_tc.room_vtx && s_tc.room_vtx < PIECE_VTX ? s_tc.room_vtx : PIECE_VTX;
    sb.cap_idx = PIECE_IDX;
    sb.cap_cmd = 1;
    sb.ncmd = 1;
    e.b = &sb;
    e.wu = s_tc.env.wu;
    e.wv = s_tc.env.wv;
    draw_item(&e, it, op, part);
    if (sb.cut)
        return 0;
    if (sb.nvtx > pc->cap_vtx || sb.nidx > pc->cap_idx) {
        struct nv2a_ovl_vtx *v = (struct nv2a_ovl_vtx *)realloc(pc->vtx, sb.nvtx * sizeof *v);
        uint16_t *ix;
        if (!v)
            return 0;
        pc->vtx = v;
        pc->cap_vtx = sb.nvtx;
        ix = (uint16_t *)realloc(pc->idx, (sb.nidx ? sb.nidx : 1) * sizeof *ix);
        if (!ix)
            return 0;
        pc->idx = ix;
        pc->cap_idx = sb.nidx;
    }
    memcpy(pc->vtx, sb.vtx, sb.nvtx * sizeof *pc->vtx);
    memcpy(pc->idx, sb.idx, sb.nidx * sizeof *pc->idx);
    pc->nvtx = sb.nvtx;
    pc->nidx = sb.nidx;
    pc->it = *key;
    if (key->label) {
        strcpy(pc->label, key->label);
        pc->it.label = pc->label;
    }
    pc->sum = piece_sum(pc->vtx, pc->nvtx, pc->idx, pc->nidx, 0);
    pc->valid = 1;
    s_tc.st.builds++;
    return 1;
}

/* The piece into the list at its end, its indices moved to its first
 * vertex there. 0: no room (the caller draws it directly, as the direct
 * build would cut it). */
static int piece_emit(struct em *e, const struct piece *pc)
{
    struct nv2a_ovl_build *b = e->b;
    uint32_t base = b->nvtx;
    if (b->nvtx + pc->nvtx > b->cap_vtx || b->nidx + pc->nidx > b->cap_idx)
        return 0;
    memcpy(b->vtx + b->nvtx, pc->vtx, pc->nvtx * sizeof *pc->vtx);
    for (uint32_t i = 0; i < pc->nidx; i++)
        b->idx[b->nidx + i] = (uint16_t)(pc->idx[i] + base);
    b->nvtx += pc->nvtx;
    b->nidx += pc->nidx;
    b->cmd[0].count += pc->nidx;
    return 1;
}

static int parts(const struct nv2a_ovl_touch_item *it)
{
    return it->kind == NV2A_OVL_TOUCH_STICK ? 2 : 1;
}

static void cache_drop(void)
{
    for (int i = 0; i < NV2A_OVL_TOUCH_MAX; i++)
        for (int k = 0; k < 2; k++)
            s_tc.p[i][k].valid = 0;
    s_tc.last_ok = 0;
}

uint32_t nv2a_overlay_touch_draw(const struct nv2a_ovl_touch *t)
{
    struct nv2a_ovl_build *b;
    struct em e;
    struct touch_env env;
    const struct nv2a_ovl_atlas *at;
    const struct nv2a_ovl_theme *th;
    int px, py, w, h, n, all_hit = 1, direct, same, shifted = 0;
    unsigned char hit[NV2A_OVL_TOUCH_MAX][2];
    uint32_t sum = 2166136261u, dirty_lo = UINT32_MAX, dirty_hi = 0;
    float op;

    if (!nv2a_overlay_layer_armed(NV2A_OVL_TOUCH))
        return 0;
    if (!t) {
        nv2a_overlay_hide(NV2A_OVL_TOUCH);
        s_tc.last_ok = 0;
        return 0;
    }
    s_tc.st.draws++;
    if (!s_cs_ready && !s_tc.direct)
        corner_tables();
    s_cs_on = !s_tc.direct;
    nv2a_overlay_placement(&px, &py, &w, &h);
    if (t->out_w && t->out_h) {
        w = (int)t->out_w;
        h = (int)t->out_h;
    } else if (w <= 0 || h <= 0) {
        w = 1920, h = 1080;   /* before the first present: the bake's size */
    }
    op = clampf(t->opacity, 0.0f, 1.0f);
    n = t->n < NV2A_OVL_TOUCH_MAX ? t->n : NV2A_OVL_TOUCH_MAX;
    if (n < 0)
        n = 0;

    /* What every piece depends on: a change (a rebake, a theme, the
     * opacity) rebuilds them all. */
    memset(&env, 0, sizeof env);
    env.op = op;
    nv2a_ovl_font_white_uv(&env.wu, &env.wv);
    at = nv2a_ovl_font_atlas();
    env.atlas = at ? at->gen : 0;
    th = nv2a_ovl_theme();
    env.surface = th->surface;
    env.accent = th->accent;
    env.warn = th->warn;
    env.text = th->text;
    env.on_accent = th->on_accent;
    if (memcmp(&env, &s_tc.env, sizeof env)) {
        cache_drop();
        s_tc.env = env;
    }
    direct = s_tc.direct;

    /* Each piece current, or built again. A rebuilt piece of another
     * size moves every vertex after it. */
    memset(hit, 0, sizeof hit);
    if (!direct)
        for (int i = 0; i < n; i++)
            for (int part = 0; part < parts(&t->it[i]); part++) {
                struct nv2a_ovl_touch_item k;
                struct piece *pc = &s_tc.p[i][part];
                uint32_t was = pc->valid ? pc->nvtx : UINT32_MAX;
                piece_key(&t->it[i], part, &k);
                if (pc->valid && key_eq(&pc->it, &k)) {
                    s_tc.st.hits++;
                    hit[i][part] = 1;
                    continue;
                }
                all_hit = 0;
                if (pc->valid && pc->it.kind != k.kind)
                    shifted = 1;
                if (!piece_build(pc, &t->it[i], part, &k, op) || pc->nvtx != was)
                    shifted = 1;
            }
    for (int i = n; i < NV2A_OVL_TOUCH_MAX && !direct; i++)
        s_tc.p[i][0].valid = s_tc.p[i][1].valid = 0;
    for (int i = 0; i < n && !direct; i++)
        if (parts(&t->it[i]) < 2 && s_tc.p[i][1].valid) {
            s_tc.p[i][1].valid = 0;
            shifted = 1;
        }

    /* The same list as the last one, still up: nothing to publish. */
    same = !direct && s_tc.last_ok && n == s_tc.last_n && (uint32_t)w == s_tc.last_w
           && (uint32_t)h == s_tc.last_h;
    if (same && all_hit && (nv2a_overlay_visible() & (1u << NV2A_OVL_TOUCH))) {
        s_tc.st.skips++;
        return s_tc.last_sum;
    }

    b = nv2a_overlay_build_begin(NV2A_OVL_TOUCH, (uint32_t)w, (uint32_t)h);
    if (!b) {
        /* Pieces may have been rebuilt for a list that never went up: the
         * next list cannot be judged against the last one. */
        s_tc.last_ok = 0;
        return 0;
    }
    memset(&e, 0, sizeof e);
    e.b = b;
    e.wu = env.wu;
    e.wv = env.wv;
    b->cmd[0].first = 0;
    b->cmd[0].count = 0;
    b->cmd[0].clip[0] = 0;
    b->cmd[0].clip[1] = 0;
    b->cmd[0].clip[2] = (int16_t)w;
    b->cmd[0].clip[3] = (int16_t)h;
    b->cmd[0].tex = 0;
    b->ncmd = 1;
    for (int i = 0; i < n; i++)
        for (int part = 0; part < parts(&t->it[i]); part++) {
            struct piece *pc = &s_tc.p[i][part];
            uint32_t v0 = b->nvtx, i0 = b->nidx, ps;
            /* A built piece goes in whole, or it is drawn as the direct
             * build draws it, cut shape by shape. */
            if (direct || !pc->valid || !piece_emit(&e, pc)) {
                draw_item(&e, &t->it[i], op, part);
                ps = piece_sum(b->vtx + v0, b->nvtx - v0, b->idx + i0, b->nidx - i0, v0);
                hit[i][part] = 0;
                shifted |= direct || !pc->valid || b->nvtx - v0 != pc->nvtx;
            } else {
                ps = pc->sum;
            }
            sum = fnv_u32(sum, ps);
            if (!hit[i][part]) {
                if (v0 < dirty_lo)
                    dirty_lo = v0;
                if (b->nvtx > dirty_hi)
                    dirty_hi = b->nvtx;
            }
        }
    sum = fnv_u32(sum, b->nvtx);
    sum = fnv_u32(sum, b->nidx);
    /* The presenters convert only the vertices that moved since the last
     * list (nv2a_ovl_list.dirty_lo). */
    if (same && !shifted && !b->cut) {
        b->dirty_lo = dirty_lo <= dirty_hi ? dirty_lo : 0;
        b->dirty_hi = dirty_lo <= dirty_hi ? dirty_hi : 0;
    }
    s_tc.st.publishes++;
    nv2a_overlay_build_publish(NV2A_OVL_TOUCH, sum);
    s_tc.last_ok = !b->cut && !direct;
    s_tc.last_n = n;
    s_tc.last_w = (uint32_t)w;
    s_tc.last_h = (uint32_t)h;
    s_tc.last_sum = sum;
    return sum;
}

void nv2a_ovl_touch_direct_for_test(int on)
{
    s_tc.direct = on != 0;
}

void nv2a_ovl_touch_room_for_test(uint32_t vtx)
{
    s_tc.room_vtx = vtx;
}

void nv2a_ovl_touch_stats(struct nv2a_ovl_touch_stats *st)
{
    *st = s_tc.st;
}

void nv2a_ovl_touch_reset_for_test(void)
{
    for (int i = 0; i < NV2A_OVL_TOUCH_MAX; i++)
        for (int k = 0; k < 2; k++)
            free(s_tc.p[i][k].vtx), free(s_tc.p[i][k].idx);
    free(s_tc.svtx);
    free(s_tc.sidx);
    memset(&s_tc, 0, sizeof s_tc);
}
