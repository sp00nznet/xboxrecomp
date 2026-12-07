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
 */
#include "nv2a_overlay_glyph.h"
#include "nv2a_overlay_int.h"

#include <math.h>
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
static int corner_segs(float r)
{
    int n = (int)(r / 4.0f);
    return n < 3 ? 3 : n > 16 ? 16 : n;
}

/* The outline of s moved out by off (in by a negative one), as p points
 * starting at out (x, y pairs). */
static int outline(const struct shape *s, float off, float *out)
{
    static const float qx[4] = { 1, -1, -1, 1 }, qy[4] = { 1, 1, -1, -1 };
    int n = corner_segs(s->r), p = 0;
    float r = s->r + off;
    if (r < 0)
        r = 0;
    for (int k = 0; k < 4; k++)
        for (int i = 0; i <= n; i++) {
            float a = (float)i / (float)n * 1.57079633f;
            /* Corner k sweeps a quarter turn from its first axis,
             * counter-clockwise in screen space (y down). */
            float dx = (k & 1) ? sinf(a) : cosf(a), dy = (k & 1) ? cosf(a) : sinf(a);
            out[2 * p] = s->cx[k] + dx * qx[k] * r;
            out[2 * p + 1] = s->cy[k] + dy * qy[k] * r;
            p++;
        }
    return p;
}

#define MAX_PTS (4 * 17)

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

static void draw_item(struct em *e, const struct nv2a_ovl_touch_item *it, float op)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    static const mu_Color white = { 255, 255, 255, 255 }, black = { 12, 12, 12, 255 };
    float hot = clampf(op + 0.35f, 0.0f, 1.0f);
    float lw = fmaxf(2.0f, it->r * 0.04f);
    int pressed = it->pressed != 0;
    uint32_t edge = tint(white, pressed ? hot : op);
    uint32_t body = pressed ? tint(t->accent, hot) : tint(t->surface, op * 0.6f);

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
            /* A pill with a word and no glyph (tilt_centre's CENTRE). */
            if (it->label && !it->src && !it->icon)
                label(e, it->label, it->x, it->y, (int)(h * 0.8f), tint(white, pressed ? hot : op));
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
        fill(e, &base, tint(t->surface, op * 0.35f));
        ring(e, &base, lw, tint(white, op));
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
}

uint32_t nv2a_overlay_touch_draw(const struct nv2a_ovl_touch *t)
{
    struct nv2a_ovl_build *b;
    struct em e;
    int px, py, w, h;
    uint32_t sum;

    if (!nv2a_overlay_layer_armed(NV2A_OVL_TOUCH))
        return 0;
    if (!t) {
        nv2a_overlay_hide(NV2A_OVL_TOUCH);
        return 0;
    }
    nv2a_overlay_placement(&px, &py, &w, &h);
    if (t->out_w && t->out_h) {
        w = (int)t->out_w;
        h = (int)t->out_h;
    } else if (w <= 0 || h <= 0) {
        w = 1920, h = 1080;   /* before the first present: the bake's size */
    }
    b = nv2a_overlay_build_begin(NV2A_OVL_TOUCH, (uint32_t)w, (uint32_t)h);
    if (!b)
        return 0;
    memset(&e, 0, sizeof e);
    e.b = b;
    nv2a_ovl_font_white_uv(&e.wu, &e.wv);
    b->cmd[0].first = 0;
    b->cmd[0].count = 0;
    b->cmd[0].clip[0] = 0;
    b->cmd[0].clip[1] = 0;
    b->cmd[0].clip[2] = (int16_t)w;
    b->cmd[0].clip[3] = (int16_t)h;
    b->cmd[0].tex = 0;
    b->ncmd = 1;
    for (int i = 0; i < t->n && i < NV2A_OVL_TOUCH_MAX; i++)
        draw_item(&e, &t->it[i], clampf(t->opacity, 0.0f, 1.0f));
    sum = nv2a_overlay_list_sum(b->vtx, b->nvtx, b->idx, b->nidx, b->cmd, b->ncmd);
    nv2a_overlay_build_publish(NV2A_OVL_TOUCH, sum);
    return sum;
}
