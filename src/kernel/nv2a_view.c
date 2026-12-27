/* Each online player's own full-screen view: the layout census and the
 * remap (nv2a_view.h). */
#include "nv2a_view.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Distinct clips a frame keeps: a split frame draws with the full surface
 * and one per view, so 8 holds four views with room for a stray clip. */
#define CENSUS_MAX 8

static int s_local = -1;

/* Walker thread only. */
static uint32_t s_cw, s_ch;                  /* the census's target size */
static uint32_t s_box[CENSUS_MAX][4];
static int s_nbox;
static uint32_t s_lw, s_lh;                  /* the layout's target size */
static uint32_t s_view[NV2A_VIEW_MAX][4];
static int s_nview;

void nv2a_view_set_local(int index)
{
    __atomic_store_n(&s_local, index >= 0 && index < NV2A_VIEW_MAX ? index : -1,
                     __ATOMIC_RELEASE);
}

int nv2a_view_local(void)
{
    return __atomic_load_n(&s_local, __ATOMIC_ACQUIRE);
}

void nv2a_view_census(uint32_t w, uint32_t h, const uint32_t clip[4])
{
    int i;

    if (w != s_cw || h != s_ch || !w || nv2a_view_local() < 0)
        return;
    for (i = 0; i < s_nbox; i++)
        if (!memcmp(s_box[i], clip, sizeof s_box[i]))
            return;
    if (s_nbox == CENSUS_MAX) {
        /* More distinct clips than kept: a layout among the later ones is
         * not seen, and the frame stays split. Said once. */
        static int said;
        if (!said++)
            fprintf(stderr, "[VIEW] more than %d clips in a frame: the rest are not looked at\n",
                    CENSUS_MAX);
    }
    if (s_nbox < CENSUS_MAX)
        memcpy(s_box[s_nbox++], clip, sizeof s_box[0]);
}

void nv2a_view_flip(uint32_t frame_w, uint32_t frame_h)
{
    static int said;
    int was = s_nview;

    s_nview = nv2a_view_tiling((const uint32_t (*)[4])s_box, s_nbox, s_cw, s_ch, s_view);
    /* A layout that comes or goes, while a local view is set: a split
     * screen starts or ends. The first few, so a run's log shows it. */
    if (s_nview != was && nv2a_view_local() >= 0 && said < 16) {
        said++;
        if (s_nview)
            fprintf(stderr, "[VIEW] split screen: %d views on %ux%u, the local view is %d%s\n",
                    s_nview, s_cw, s_ch, nv2a_view_local(),
                    nv2a_view_local() < s_nview ? "" : " (none: past the views)");
        else
            fprintf(stderr, "[VIEW] split screen ended\n");
    }
    s_lw = s_cw;
    s_lh = s_ch;
    s_cw = frame_w;
    s_ch = frame_h;
    s_nbox = 0;
}

int nv2a_view_layout(uint32_t *w, uint32_t *h, uint32_t rects[NV2A_VIEW_MAX][4])
{
    *w = s_lw;
    *h = s_lh;
    if (rects)
        memcpy(rects, s_view, sizeof s_view);
    return s_nview;
}

int nv2a_view_match(uint32_t w, uint32_t h, const uint32_t clip[4], uint32_t view[4])
{
    int k = nv2a_view_local();

    if (k < 0 || k >= s_nview || w != s_lw || h != s_lh
        || memcmp(s_view[k], clip, sizeof s_view[k]))
        return 0;
    memcpy(view, s_view[k], sizeof s_view[k]);
    return 1;
}

static int find(const uint32_t (*b)[4], int n, uint32_t x0, uint32_t y0, uint32_t x1,
                uint32_t y1)
{
    int i;
    for (i = 0; i < n; i++)
        if (b[i][0] == x0 && b[i][1] == y0 && b[i][2] == x1 && b[i][3] == y1)
            return i;
    return -1;
}

static void put(uint32_t out[4], uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    out[0] = x0;
    out[1] = y0;
    out[2] = x1;
    out[3] = y1;
}

int nv2a_view_tiling(const uint32_t (*boxes)[4], int nboxes, uint32_t w, uint32_t h,
                     uint32_t out[NV2A_VIEW_MAX][4])
{
    /* The split point is the one the clips give, not w / 2 computed here:
     * an odd height splits 240/241 one way or the other. Each candidate
     * split is a clip's own edge. */
    int i;

    if (w < 2 || h < 2)
        return 0;
    /* Four quarters around one corner point (mx, my). */
    for (i = 0; i < nboxes; i++) {
        uint32_t mx = boxes[i][2], my = boxes[i][3];
        if (boxes[i][0] || boxes[i][1] || mx >= w || my >= h)
            continue;
        if (find(boxes, nboxes, mx, 0, w, my) >= 0 && find(boxes, nboxes, 0, my, mx, h) >= 0
            && find(boxes, nboxes, mx, my, w, h) >= 0) {
            put(out[0], 0, 0, mx, my);
            put(out[1], mx, 0, w, my);
            put(out[2], 0, my, mx, h);
            put(out[3], mx, my, w, h);
            return 4;
        }
    }
    /* Top and bottom, then left and right. A split far from the middle is a
     * panel, not two players' views. */
    for (i = 0; i < nboxes; i++) {
        uint32_t my = boxes[i][3];
        if (boxes[i][0] || boxes[i][1] || boxes[i][2] != w || my >= h)
            continue;
        if ((my > h / 2 ? my - h / 2 : h / 2 - my) > 1)
            continue;
        if (find(boxes, nboxes, 0, my, w, h) >= 0) {
            put(out[0], 0, 0, w, my);
            put(out[1], 0, my, w, h);
            return 2;
        }
    }
    for (i = 0; i < nboxes; i++) {
        uint32_t mx = boxes[i][2];
        if (boxes[i][0] || boxes[i][1] || boxes[i][3] != h || mx >= w)
            continue;
        if ((mx > w / 2 ? mx - w / 2 : w / 2 - mx) > 1)
            continue;
        if (find(boxes, nboxes, mx, 0, w, h) >= 0) {
            put(out[0], 0, 0, mx, h);
            put(out[1], mx, 0, w, h);
            return 2;
        }
    }
    return 0;
}

void nv2a_view_xf_scene(const uint32_t view[4], uint32_t w, uint32_t h,
                        struct nv2a_view_xf *o)
{
    float vh = (float)(view[3] - view[1]);
    float s = vh > 0.0f ? (float)h / vh : 1.0f;
    float cx = 0.5f * (float)(view[0] + view[2]), cy = 0.5f * (float)(view[1] + view[3]);

    o->sx = o->sy = s;
    o->tx = 0.5f * (float)w - s * cx;
    o->ty = 0.5f * (float)h - s * cy;
}

/* The shift that keeps x's distance from the edge or centre of the third
 * of [a0, a1] it sits in, onto [b0, b1]. */
static float anchor(float x, float a0, float a1, float b0, float b1)
{
    float third = (a1 - a0) / 3.0f;
    if (x < a0 + third)
        return b0 - a0;
    if (x > a1 - third)
        return b1 - a1;
    return 0.5f * (b0 + b1) - 0.5f * (a0 + a1);
}

void nv2a_view_xf_2d(const uint32_t view[4], uint32_t w, uint32_t h, uint32_t pad,
                     const float box[4], struct nv2a_view_xf *o)
{
    struct nv2a_view_xf sc;
    float vh = (float)(view[3] - view[1]);
    float a[4], b[4];

    nv2a_view_xf_scene(view, w, h, &sc);
    if (box[3] - box[1] >= NV2A_VIEW_FILL_SHARE * vh) {
        *o = sc;
        return;
    }
    /* The view's visible extent: out to the pad on a frame edge. */
    a[0] = view[0] == 0 ? -(float)pad : (float)view[0];
    a[2] = view[2] >= w ? (float)(w + pad) : (float)view[2];
    a[1] = (float)view[1];
    a[3] = (float)view[3];
    /* ... and where the scene puts it, within the window. */
    b[0] = fmaxf(sc.sx * a[0] + sc.tx, -(float)pad);
    b[2] = fminf(sc.sx * a[2] + sc.tx, (float)(w + pad));
    b[1] = fmaxf(sc.sy * a[1] + sc.ty, 0.0f);
    b[3] = fminf(sc.sy * a[3] + sc.ty, (float)h);
    o->sx = o->sy = 1.0f;
    o->tx = anchor(0.5f * (box[0] + box[2]), a[0], a[2], b[0], b[2]);
    o->ty = anchor(0.5f * (box[1] + box[3]), a[1], a[3], b[1], b[3]);
}

void nv2a_view_fold(float c[12], const struct nv2a_view_xf *xf)
{
    c[4] += c[0] * xf->tx;
    c[0] *= xf->sx;
    c[5] += c[1] * xf->ty;
    c[1] *= xf->sy;
}

int nv2a_view_box(const struct nv2a_view_xf *xf, const uint32_t clip[4], uint32_t w,
                  uint32_t h, uint32_t pad, unsigned n, uint32_t out[4])
{
    /* A clip edge on the frame's edge reaches the Hor+ pads, as the stock
     * scissor's does (nv2a_aspect_box): the HUD layer places a view's
     * elements there, and the copy keeps that placement. */
    float cx0 = clip[0] ? (float)clip[0] : -(float)pad;
    float cx1 = clip[2] < w ? (float)clip[2] : (float)(w + pad);
    float x0 = xf->sx * cx0 + xf->tx, x1 = xf->sx * cx1 + xf->tx;
    float y0 = xf->sy * (float)clip[1] + xf->ty, y1 = xf->sy * (float)clip[3] + xf->ty;
    float pw = (float)(w + 2u * pad), fn = (float)(n ? n : 1u);

    /* Guest x -pad..w+pad is host 0..pw n. */
    x0 = fmaxf(x0 + (float)pad, 0.0f);
    x1 = fminf(x1 + (float)pad, pw);
    y0 = fmaxf(y0, 0.0f);
    y1 = fminf(y1, (float)h);
    if (x0 >= x1 || y0 >= y1)
        return 0;
    out[0] = (uint32_t)floorf(x0 * fn);
    out[1] = (uint32_t)floorf(y0 * fn);
    out[2] = (uint32_t)ceilf(x1 * fn);
    out[3] = (uint32_t)ceilf(y1 * fn);
    return out[0] < out[2] && out[1] < out[3];
}

int nv2a_view_pass_box(const float *v, unsigned stride, uint32_t n, float box[4])
{
    uint32_t i;

    if (!n)
        return 0;
    for (i = 0; i < n; i++) {
        float x = v[(size_t)i * stride], y = v[(size_t)i * stride + 1];
        if (!isfinite(x) || !isfinite(y))
            return 0;
        if (!i || x < box[0]) box[0] = x;
        if (!i || y < box[1]) box[1] = y;
        if (!i || x > box[2]) box[2] = x;
        if (!i || y > box[3]) box[3] = y;
    }
    return 1;
}

void nv2a_view_reset(void)
{
    nv2a_view_set_local(-1);
    s_cw = s_ch = s_lw = s_lh = 0;
    s_nbox = s_nview = 0;
}
