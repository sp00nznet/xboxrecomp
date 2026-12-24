/**
 * xbox_input touch edit -- the layout editor's machine and its glue
 * (touch_edit.h; openspec touch-layout-editor D5, D6, D10).
 */
#include "touch_edit.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* The gesture the first finger started. */
enum {
    G_NONE,
    G_TOOL,                     /* on a toolbar button: acts on a lift inside it */
    G_CONFIRM,                  /* on a confirm bar button */
    G_CTL,                      /* on a control: selects it, a drag moves it */
    G_HANDLE,                   /* the corner handle: resizes */
    G_REMOVE,                   /* the Remove pill: removes on a lift inside it */
    G_EMPTY,                    /* empty space: a lift with no drag clears the selection */
    G_PINCH,                    /* two fingers on a control: resizes */
    G_IGNORE,                   /* a pinch ended: the other finger is ignored until it lifts */
};

#define TB_H 40.0f              /* the toolbar's buttons, points */
#define TB_W 88.0f
#define TB_GAP 8.0f
#define TB_MARGIN 8.0f
#define RD_W 120.0f             /* the readout's half width */
#define RD_H 13.0f
#define RM_W 44.0f              /* the Remove pill's half sizes */
#define RM_H 16.0f
#define RM_HIT_H 22.0f          /* hit at 44 points high */
#define CF_W 200.0f             /* the confirm bar's half sizes */
#define CF_H 64.0f
#define CF_BTN_W 72.0f
#define CF_BTN_H 20.0f
#define HIT_MIN 22.0f           /* a small control is hit at 44 points across */

static const char *const k_tools[XBOX_TOUCH_TB_COUNT] = {
    "Done", "Cancel", "Reset", "Add", "Layouts", "Grid",
};

static const char *const k_titles[XBOX_TOUCH_IN_COUNT] = {
    "Left stick", "Right stick", "D-pad", "Face buttons", "A", "B", "X", "Y", "Black",
    "White", "Left trigger", "Right trigger", "Back", "Start", "L3", "R3", "Menu", "Centre",
    "Action",
};

const char *xbox_touch_edit_input_title(const struct xbox_touch_ctl *c)
{
    if (c->input == XBOX_TOUCH_IN_ACTION)
        return c->label[0] ? c->label : c->action;
    return c->input < XBOX_TOUCH_IN_COUNT ? k_titles[c->input] : "?";
}

/* ── geometry ────────────────────────────────────────────────────────── */

static void resolve(struct xbox_touch_editor *e)
{
    struct xbox_touch_config c;
    memset(&c, 0, sizeof c);
    c.scale = e->area.scale > 0 ? e->area.scale : 1.0f;
    c.tilt = e->tilt;
    xbox_TouchLayoutResolveDef(&c, &e->work, e->area.sx, e->area.sy, e->area.sw, e->area.sh,
                               &e->lay);
}

/* Control i's own item (a FACE: its cluster), NULL when it is not shown. */
static const struct xbox_touch_item *ctl_item(const struct xbox_touch_editor *e, int i)
{
    const struct xbox_touch_item *it;
    if (i < 0 || i >= e->work.n || e->lay.ctl_item[i] < 0)
        return NULL;
    it = &e->lay.it[e->lay.ctl_item[i]];
    return it->shown ? it : NULL;
}

static float tool_w(const struct xbox_touch_editor *e)
{
    float w = (e->area.sw - 2 * TB_MARGIN - (XBOX_TOUCH_TB_COUNT - 1) * TB_GAP)
              / XBOX_TOUCH_TB_COUNT;
    return w > TB_W ? TB_W : w < 32 ? 32 : w;
}

static float band_y(const struct xbox_touch_editor *e, int band)
{
    const struct xbox_touch_area *a = &e->area;
    return band == 0 ? a->sy + TB_MARGIN + TB_H * 0.5f
         : band == 1 ? a->sy + a->sh * 0.5f
                     : a->sy + a->sh - TB_MARGIN - TB_H * 0.5f;
}

struct xbox_touch_rect xbox_touch_edit_tool(const struct xbox_touch_editor *e, int b)
{
    struct xbox_touch_rect r;
    float w = tool_w(e), all = XBOX_TOUCH_TB_COUNT * w + (XBOX_TOUCH_TB_COUNT - 1) * TB_GAP;
    r.w = w * 0.5f;
    r.h = TB_H * 0.5f;
    r.x = e->area.sx + (e->area.sw - all) * 0.5f + (float)b * (w + TB_GAP) + w * 0.5f;
    r.y = band_y(e, e->band);
    return r;
}

static struct xbox_touch_rect panel(const struct xbox_touch_editor *e)
{
    struct xbox_touch_rect r;
    r.x = e->area.sx + e->area.sw * 0.5f;
    r.y = e->area.sy + e->area.sh * 0.5f;
    r.w = e->area.sw * 0.5f - 8 < CF_W ? e->area.sw * 0.5f - 8 : CF_W;
    r.h = CF_H;
    if (r.w < 80)
        r.w = 80;
    return r;
}

struct xbox_touch_rect xbox_touch_edit_confirm(const struct xbox_touch_editor *e, int b)
{
    struct xbox_touch_rect p = panel(e), r;
    float bw = p.w * 0.5f - 8 < CF_BTN_W ? p.w * 0.5f - 8 : CF_BTN_W;
    r.w = bw;
    r.h = CF_BTN_H;
    r.x = p.x + (b == XBOX_TOUCH_CB_DISCARD ? -1.0f : 1.0f) * (bw + 8);
    r.y = p.y + p.h - CF_BTN_H - 10;
    return r;
}

static int in_rect(const struct xbox_touch_rect *r, float x, float y, float min_h)
{
    float h = r->h < min_h ? min_h : r->h;
    return fabsf(x - r->x) <= r->w && fabsf(y - r->y) <= h;
}

/* The handle's whole disc inside the area: a control held at an edge has
 * its corner on the edge, and half a handle there is off the screen. */
static int handle_inside(const struct xbox_touch_editor *e, float x, float y)
{
    const struct xbox_touch_area *a = &e->area;
    float m = XBOX_TOUCH_EDIT_HANDLE_R * a->scale;
    return x >= a->sx + m && x <= a->sx + a->sw - m && y >= a->sy + m && y <= a->sy + a->sh - m;
}

int xbox_touch_edit_handle(const struct xbox_touch_editor *e, float *x, float *y)
{
    static const float k_corner[4][2] = { { 1, 1 }, { -1, 1 }, { 1, -1 }, { -1, -1 } };
    const struct xbox_touch_item *it = ctl_item(e, e->sel);
    if (!it)
        return 0;
    /* The bounding square's corner, (+r, +r) first; one whose handle would
     * leave the area (a control at the right or bottom edge) moves to a
     * corner inside it. */
    for (int k = 0; k < 4; k++) {
        float hx = it->x + k_corner[k][0] * it->r, hy = it->y + k_corner[k][1] * it->r;
        if (handle_inside(e, hx, hy) || k == 3) {
            *x = hx;
            *y = hy;
            return 1;
        }
    }
    return 0;
}

static int on_sel_body(const struct xbox_touch_editor *e, float x, float y)
{
    const struct xbox_touch_item *it = ctl_item(e, e->sel);
    return it && hypotf(x - it->x, y - it->y) <= it->r;
}

int xbox_touch_edit_remove_pill(const struct xbox_touch_editor *e, struct xbox_touch_rect *r)
{
    const struct xbox_touch_item *it = ctl_item(e, e->sel);
    if (!it || !xbox_TouchLayoutCanRemove(&e->work, e->sel))
        return 0;
    r->w = RM_W;
    r->h = RM_H;
    r->x = it->x;
    /* Above the control, or below it when the area's top is too near. */
    r->y = it->y - it->r - 8 - RM_H;
    if (r->y - RM_H < e->area.sy)
        r->y = it->y + it->r + 8 + RM_H;
    if (r->x - RM_W < e->area.sx)
        r->x = e->area.sx + RM_W;
    if (r->x + RM_W > e->area.sx + e->area.sw)
        r->x = e->area.sx + e->area.sw - RM_W;
    return 1;
}

/* A control's shape as a circle, or (a FACE) a square of side 2r. */
static int shapes_meet(const struct xbox_touch_item *a, const struct xbox_touch_item *b)
{
    int sa = a->kind == XBOX_TOUCH_KIND_CLUSTER, sb = b->kind == XBOX_TOUCH_KIND_CLUSTER;
    /* Touching edges are no overlap: the built-in pad has some. */
    const float eps = 0.5f;
    if (sa && sb)
        return fabsf(a->x - b->x) < a->r + b->r - eps && fabsf(a->y - b->y) < a->r + b->r - eps;
    if (sa || sb) {
        const struct xbox_touch_item *sq = sa ? a : b, *ci = sa ? b : a;
        float dx = fmaxf(fabsf(ci->x - sq->x) - sq->r, 0.0f);
        float dy = fmaxf(fabsf(ci->y - sq->y) - sq->r, 0.0f);
        return dx * dx + dy * dy < (ci->r - eps) * (ci->r - eps);
    }
    return hypotf(a->x - b->x, a->y - b->y) < a->r + b->r - eps;
}

int xbox_touch_edit_overlapped(const struct xbox_touch_editor *e, int i)
{
    const struct xbox_touch_item *a = ctl_item(e, i);
    if (!a)
        return 0;
    for (int k = 0; k < e->work.n; k++) {
        const struct xbox_touch_item *b = k == i ? NULL : ctl_item(e, k);
        if (b && shapes_meet(a, b))
            return 1;
    }
    return 0;
}

/* The band (top, middle, bottom) whose toolbar covers the fewest
 * controls; the top on a tie. */
static void place_toolbar(struct xbox_touch_editor *e)
{
    int best = 0, best_n = 1 << 30;
    for (int band = 0; band < 3; band++) {
        int n = 0;
        float w = tool_w(e), all = XBOX_TOUCH_TB_COUNT * w + (XBOX_TOUCH_TB_COUNT - 1) * TB_GAP;
        float x0 = e->area.sx + (e->area.sw - all) * 0.5f, x1 = x0 + all;
        float y = band_y(e, band), y0 = y - TB_H * 0.5f, y1 = y + TB_H * 0.5f;
        for (int k = 0; k < e->work.n; k++) {
            const struct xbox_touch_item *it = ctl_item(e, k);
            if (it && it->x + it->r > x0 && it->x - it->r < x1 && it->y + it->r > y0
                && it->y - it->r < y1)
                n++;
        }
        if (n < best_n) {
            best_n = n;
            best = band;
        }
    }
    e->band = best;
}

static int under_toolbar(const struct xbox_touch_editor *e, int i)
{
    const struct xbox_touch_item *it = ctl_item(e, i);
    struct xbox_touch_rect a = xbox_touch_edit_tool(e, 0),
                           b = xbox_touch_edit_tool(e, XBOX_TOUCH_TB_COUNT - 1);
    if (!it)
        return 0;
    return it->x + it->r > a.x - a.w && it->x - it->r < b.x + b.w && it->y + it->r > a.y - a.h
        && it->y - it->r < a.y + a.h;
}

/* ── the machine ─────────────────────────────────────────────────────── */

static void gesture_end(struct xbox_touch_editor *e)
{
    e->g = G_NONE;
    e->nf = 0;
    e->dragged = 0;
}

void xbox_touch_edit_begin(struct xbox_touch_editor *e, const struct xbox_touch_layout_def *work,
                           const struct xbox_touch_layout_def *base,
                           const struct xbox_touch_layout_def *deflt)
{
    e->work = *work;
    e->base = *base;
    e->deflt = *deflt;
    xbox_TouchLayoutQuantise(&e->work);
    xbox_TouchLayoutQuantise(&e->base);
    xbox_TouchLayoutQuantise(&e->deflt);
    e->sel = -1;
    if (!e->grid_seen)
        e->grid = 0;
    e->result = XBOX_TOUCH_ER_NONE;
    gesture_end(e);
    e->state = XBOX_TOUCH_EDIT_EDIT;
    resolve(e);
    place_toolbar(e);
}

void xbox_touch_edit_set_area(struct xbox_touch_editor *e, const struct xbox_touch_area *a,
                              int tilt)
{
    if (!memcmp(&e->area, a, sizeof *a) && e->tilt == !!tilt)
        return;
    e->area = *a;
    e->tilt = !!tilt;
    /* A rotation moves every control under the finger: let go. */
    gesture_end(e);
    resolve(e);
    if (e->state != XBOX_TOUCH_EDIT_IDLE)
        place_toolbar(e);
}

int xbox_touch_edit_unsaved(const struct xbox_touch_editor *e)
{
    return !xbox_TouchLayoutEqual(&e->work, &e->base);
}

static void post(struct xbox_touch_editor *e, int result, const struct xbox_touch_layout_def *d)
{
    e->result = result;
    if (d)
        e->res = *d;
}

static int can_post(const struct xbox_touch_editor *e)
{
    return !e->busy && e->result == XBOX_TOUCH_ER_NONE;
}

static void do_done(struct xbox_touch_editor *e)
{
    if (!can_post(e))
        return;
    if (xbox_touch_edit_unsaved(e))
        post(e, XBOX_TOUCH_ER_SAVE, &e->work);
    else
        post(e, XBOX_TOUCH_ER_CLOSE, NULL);
}

static void do_cancel(struct xbox_touch_editor *e)
{
    if (!can_post(e))
        return;
    if (xbox_touch_edit_unsaved(e)) {
        e->state = XBOX_TOUCH_EDIT_CONFIRM;
        gesture_end(e);
    } else {
        post(e, XBOX_TOUCH_ER_CLOSE, NULL);
    }
}

static void do_remove(struct xbox_touch_editor *e)
{
    if (e->sel >= 0 && xbox_TouchLayoutRemove(&e->work, e->sel) >= 0) {
        e->sel = -1;
        resolve(e);
    }
}

static void tool(struct xbox_touch_editor *e, int b)
{
    switch (b) {
    case XBOX_TOUCH_TB_DONE:
        do_done(e);
        break;
    case XBOX_TOUCH_TB_CANCEL:
        do_cancel(e);
        break;
    case XBOX_TOUCH_TB_RESET:
        /* No confirm: Cancel still brings the loaded layout back. */
        e->work = e->deflt;
        e->sel = -1;
        resolve(e);
        break;
    case XBOX_TOUCH_TB_ADD:
        if (can_post(e)) {
            post(e, XBOX_TOUCH_ER_ADD, NULL);
            e->state = XBOX_TOUCH_EDIT_AWAY;
        }
        break;
    case XBOX_TOUCH_TB_LAYOUTS:
        if (can_post(e)) {
            post(e, XBOX_TOUCH_ER_LAYOUTS, &e->work);
            e->state = XBOX_TOUCH_EDIT_AWAY;
        }
        break;
    case XBOX_TOUCH_TB_GRID:
        e->grid = !e->grid;
        e->grid_seen = 1;
        break;
    }
}

/* The control under (x, y): the selected one when it is hit, else the
 * nearest centre in units of its hit radius. A FACE is one cluster. */
static int ctl_at(const struct xbox_touch_editor *e, float x, float y)
{
    int best = -1;
    float best_s = 2.0f;
    for (int k = 0; k < e->work.n; k++) {
        const struct xbox_touch_item *it = ctl_item(e, k);
        float z, d;
        if (!it)
            continue;
        z = it->r < HIT_MIN ? HIT_MIN : it->r;
        /* A cluster's square, not its inscribed circle. */
        if (it->kind == XBOX_TOUCH_KIND_CLUSTER)
            d = fmaxf(fabsf(x - it->x), fabsf(y - it->y));
        else
            d = hypotf(x - it->x, y - it->y);
        if (d > z)
            continue;
        if (k == e->sel)
            return k;
        if (d / z < best_s) {
            best_s = d / z;
            best = k;
        }
    }
    return best;
}

static float snap_pos(const struct xbox_touch_editor *e, float v)
{
    return e->grid ? floorf(v * XBOX_TOUCH_EDIT_GRID + 0.5f) / XBOX_TOUCH_EDIT_GRID : v;
}

static float snap_size(const struct xbox_touch_editor *e, float v)
{
    return e->grid ? floorf(v / XBOX_TOUCH_EDIT_GRID_SIZE + 0.5f) * XBOX_TOUCH_EDIT_GRID_SIZE
                   : v;
}

static float scale_of(const struct xbox_touch_editor *e)
{
    return e->area.scale > 0 ? e->area.scale : 1.0f;
}

static void resize_to(struct xbox_touch_editor *e, int i, float size)
{
    if (xbox_TouchLayoutResize(&e->work, i, snap_size(e, size), &e->area) >= 0)
        resolve(e);
}

void xbox_touch_edit_down(struct xbox_touch_editor *e, uint64_t id, float x, float y)
{
    struct xbox_touch_rect r;
    float hx, hy;

    if (e->state != XBOX_TOUCH_EDIT_EDIT && e->state != XBOX_TOUCH_EDIT_CONFIRM)
        return;
    if (e->nf == 1 && e->g == G_CTL && e->sel >= 0 && e->state == XBOX_TOUCH_EDIT_EDIT) {
        /* A second finger while the first holds a control: a pinch on it,
         * the move stopped. */
        e->fid[1] = id;
        e->fx[1] = x;
        e->fy[1] = y;
        e->nf = 2;
        e->g = G_PINCH;
        e->size0 = e->work.c[e->sel].size;
        e->d0 = hypotf(e->fx[0] - x, e->fy[0] - y);
        if (e->d0 < 1)
            e->d0 = 1;
        return;
    }
    if (e->nf)
        return;                 /* a second finger on no control, a third */
    e->nf = 1;
    e->fid[0] = id;
    e->fx[0] = e->f0x = x;
    e->fy[0] = e->f0y = y;
    e->dragged = 0;
    e->part = -1;
    if (e->state == XBOX_TOUCH_EDIT_CONFIRM) {
        e->g = G_NONE;
        for (int b = 0; b < XBOX_TOUCH_CB_COUNT; b++) {
            r = xbox_touch_edit_confirm(e, b);
            if (in_rect(&r, x, y, 0)) {
                e->g = G_CONFIRM;
                e->part = b;
            }
        }
        return;
    }
    for (int b = 0; b < XBOX_TOUCH_TB_COUNT; b++) {
        r = xbox_touch_edit_tool(e, b);
        if (in_rect(&r, x, y, 0)) {
            e->g = G_TOOL;
            e->part = b;
            return;
        }
    }
    /* Inside the selected control's drawn disc it is a move: the handle
     * sits only r*sqrt(2) from the centre, so on a control under about 60
     * points its 44 point target would cover the body and nothing could
     * be dragged from the middle. */
    if (xbox_touch_edit_handle(e, &hx, &hy)
        && hypotf(x - hx, y - hy) <= XBOX_TOUCH_EDIT_HANDLE_HIT && !on_sel_body(e, x, y)) {
        e->g = G_HANDLE;
        return;
    }
    if (xbox_touch_edit_remove_pill(e, &r) && in_rect(&r, x, y, RM_HIT_H)) {
        e->g = G_REMOVE;
        return;
    }
    {
        int k = ctl_at(e, x, y);
        if (k >= 0) {
            const struct xbox_touch_item *it = ctl_item(e, k);
            e->g = G_CTL;
            e->sel = k;
            e->cx0 = it->x;
            e->cy0 = it->y;
            return;
        }
    }
    e->g = G_EMPTY;
}

static int finger(const struct xbox_touch_editor *e, uint64_t id)
{
    for (int k = 0; k < e->nf; k++)
        if (e->fid[k] == id)
            return k;
    return -1;
}

void xbox_touch_edit_move(struct xbox_touch_editor *e, uint64_t id, float x, float y)
{
    int k = finger(e, id);
    if (k < 0)
        return;
    e->fx[k] = x;
    e->fy[k] = y;
    if (!e->dragged && hypotf(x - e->f0x, y - e->f0y) > XBOX_TOUCH_EDIT_DRAG_PT && k == 0)
        e->dragged = 1;
    switch (e->g) {
    case G_CTL:
        if (e->dragged && e->area.sw > 0 && e->area.sh > 0) {
            float nx = (e->cx0 + x - e->f0x - e->area.sx) / e->area.sw;
            float ny = (e->cy0 + y - e->f0y - e->area.sy) / e->area.sh;
            if (xbox_TouchLayoutMove(&e->work, e->sel, snap_pos(e, nx), snap_pos(e, ny),
                                     &e->area) >= 0)
                resolve(e);
        }
        break;
    case G_HANDLE: {
        const struct xbox_touch_item *it = ctl_item(e, e->sel);
        if (it) {
            float s = 2.0f * fmaxf(fabsf(x - it->x), fabsf(y - it->y));
            resize_to(e, e->sel, s / scale_of(e));
        }
        break;
    }
    case G_PINCH:
        if (e->nf == 2) {
            float d = hypotf(e->fx[0] - e->fx[1], e->fy[0] - e->fy[1]);
            resize_to(e, e->sel, e->size0 * d / e->d0);
        }
        break;
    default:
        break;
    }
}

void xbox_touch_edit_up(struct xbox_touch_editor *e, uint64_t id, float x, float y)
{
    int k = finger(e, id), g = e->g;
    struct xbox_touch_rect r;
    if (k < 0)
        return;
    if (g == G_PINCH || g == G_IGNORE) {
        /* Either finger ends the pinch; the other plays no part until it
         * lifts too. */
        if (e->nf == 2) {
            e->fid[0] = e->fid[1 - k];
            e->fx[0] = e->fx[1 - k];
            e->fy[0] = e->fy[1 - k];
            e->nf = 1;
            e->g = G_IGNORE;
        } else {
            gesture_end(e);
        }
        return;
    }
    if (k != 0)
        return;
    gesture_end(e);
    switch (g) {
    case G_TOOL:
        r = xbox_touch_edit_tool(e, e->part);
        if (in_rect(&r, x, y, 0))
            tool(e, e->part);
        break;
    case G_CONFIRM:
        r = xbox_touch_edit_confirm(e, e->part);
        if (!in_rect(&r, x, y, 0))
            break;
        if (e->part == XBOX_TOUCH_CB_DISCARD) {
            if (can_post(e)) {
                post(e, XBOX_TOUCH_ER_CLOSE, NULL);
                e->state = XBOX_TOUCH_EDIT_EDIT;
            }
        } else {
            e->state = XBOX_TOUCH_EDIT_EDIT;
        }
        break;
    case G_REMOVE:
        if (xbox_touch_edit_remove_pill(e, &r) && in_rect(&r, x, y, RM_HIT_H))
            do_remove(e);
        break;
    case G_CTL:
        /* A drop under the toolbar moves the toolbar, not the control. */
        if (under_toolbar(e, e->sel))
            place_toolbar(e);
        break;
    case G_EMPTY:
        if (hypotf(x - e->f0x, y - e->f0y) <= XBOX_TOUCH_EDIT_DRAG_PT)
            e->sel = -1;
        break;
    default:
        break;
    }
}

void xbox_touch_edit_wheel(struct xbox_touch_editor *e, float x, float y, int steps)
{
    int k;
    float step = e->grid ? XBOX_TOUCH_EDIT_GRID_SIZE : XBOX_TOUCH_EDIT_WHEEL_PT;
    if (e->state != XBOX_TOUCH_EDIT_EDIT || !steps || e->nf)
        return;
    k = ctl_at(e, x, y);
    if (k < 0)
        return;
    e->sel = k;
    /* From the stored size, so a grid step lands on the grid. */
    if (xbox_TouchLayoutResize(&e->work, k, snap_size(e, e->work.c[k].size) + step * (float)steps,
                               &e->area) >= 0)
        resolve(e);
}

void xbox_touch_edit_cancel_gesture(struct xbox_touch_editor *e)
{
    gesture_end(e);
}

/* ADD's place: the area's centre, or the first point of a 1/8 grid where
 * the new control covers no other one. */
static void free_spot(struct xbox_touch_editor *e, int input, float *x, float *y)
{
    float r = xbox_TouchInputDefaultSize(input) * scale_of(e) * 0.5f;
    struct xbox_touch_item probe;
    memset(&probe, 0, sizeof probe);
    probe.r = r;
    probe.kind = input == XBOX_TOUCH_IN_FACE ? XBOX_TOUCH_KIND_CLUSTER : XBOX_TOUCH_KIND_BUTTON;
    for (int pass = 0; pass < 64; pass++) {
        float px, py;
        int clear = 1;
        if (pass == 0) {
            px = 0.5f;
            py = 0.5f;
        } else {
            px = (float)((pass - 1) % 7 + 1) / 8.0f;
            py = (float)((pass - 1) / 7 + 1) / 8.0f;
            if (py >= 1.0f)
                break;
        }
        probe.x = e->area.sx + px * e->area.sw;
        probe.y = e->area.sy + py * e->area.sh;
        for (int k = 0; k < e->work.n && clear; k++) {
            const struct xbox_touch_item *it = ctl_item(e, k);
            if (it && shapes_meet(&probe, it))
                clear = 0;
        }
        if (clear) {
            *x = px;
            *y = py;
            return;
        }
    }
    *x = 0.5f;
    *y = 0.5f;
}

static void nudge(struct xbox_touch_editor *e, int dx, int dy)
{
    float step = e->grid ? 1.0f / XBOX_TOUCH_EDIT_GRID : 1.0f / XBOX_TOUCH_EDIT_NUDGE;
    struct xbox_touch_ctl *c;
    if (e->sel < 0 || e->sel >= e->work.n)
        return;
    c = &e->work.c[e->sel];
    if (xbox_TouchLayoutMove(&e->work, e->sel, snap_pos(e, c->x + step * (float)dx),
                             snap_pos(e, c->y + step * (float)dy), &e->area) >= 0)
        resolve(e);
}

void xbox_touch_edit_command(struct xbox_touch_editor *e, const struct xbox_touch_edit_cmdv *c,
                             const struct xbox_touch_layout_def *work,
                             const struct xbox_touch_layout_def *base)
{
    switch (c->cmd) {
    case XBOX_TOUCH_EC_ADD: {
        float x, y;
        int i;
        if (e->state == XBOX_TOUCH_EDIT_IDLE)
            break;
        free_spot(e, c->input, &x, &y);
        i = xbox_TouchLayoutAdd(&e->work, c->input, c->action, c->label, x, y, &e->area);
        if (i < 0) {
            if (e->result == XBOX_TOUCH_ER_NONE)
                post(e, XBOX_TOUCH_ER_FULL, NULL);
        } else {
            e->sel = i;
        }
        e->state = XBOX_TOUCH_EDIT_EDIT;
        resolve(e);
        break;
    }
    case XBOX_TOUCH_EC_RESUME:
        if (e->state != XBOX_TOUCH_EDIT_IDLE)
            e->state = XBOX_TOUCH_EDIT_EDIT;
        break;
    case XBOX_TOUCH_EC_REPLACE:
        if (e->state == XBOX_TOUCH_EDIT_IDLE || !work || !base)
            break;
        e->work = *work;
        e->base = *base;
        xbox_TouchLayoutQuantise(&e->work);
        xbox_TouchLayoutQuantise(&e->base);
        e->sel = -1;
        e->state = XBOX_TOUCH_EDIT_EDIT;
        resolve(e);
        break;
    case XBOX_TOUCH_EC_REBASE:
        e->base = e->work;
        break;
    case XBOX_TOUCH_EC_CANCEL:
        if (e->state == XBOX_TOUCH_EDIT_CONFIRM)
            e->state = XBOX_TOUCH_EDIT_EDIT;     /* Esc or B in the bar: keep editing */
        else if (e->state == XBOX_TOUCH_EDIT_EDIT)
            do_cancel(e);
        break;
    case XBOX_TOUCH_EC_DONE:
        if (e->state == XBOX_TOUCH_EDIT_CONFIRM) {
            /* Enter or Start in the bar: its first button, Discard. */
            if (can_post(e)) {
                post(e, XBOX_TOUCH_ER_CLOSE, NULL);
                e->state = XBOX_TOUCH_EDIT_EDIT;
            }
        } else if (e->state == XBOX_TOUCH_EDIT_EDIT) {
            do_done(e);
        }
        break;
    case XBOX_TOUCH_EC_REMOVE:
        if (e->state == XBOX_TOUCH_EDIT_EDIT)
            do_remove(e);
        break;
    case XBOX_TOUCH_EC_NUDGE:
        if (e->state == XBOX_TOUCH_EDIT_EDIT)
            nudge(e, c->dx, c->dy);
        break;
    case XBOX_TOUCH_EC_END:
        e->state = XBOX_TOUCH_EDIT_IDLE;
        e->sel = -1;
        e->result = XBOX_TOUCH_ER_NONE;
        gesture_end(e);
        break;
    }
}

int xbox_touch_edit_take(struct xbox_touch_editor *e, struct xbox_touch_layout_def *def)
{
    int r = e->result;
    if (r != XBOX_TOUCH_ER_NONE && def)
        *def = e->res;
    e->result = XBOX_TOUCH_ER_NONE;
    return r;
}

/* ── the snapshot's edit part (D10) ──────────────────────────────────── */

static struct xbox_touch_chrome *chrome(struct xbox_touch_snapshot *s, int kind, float x, float y,
                                        float w, float h, int on, const char *text)
{
    struct xbox_touch_chrome *c;
    if (s->nc >= XBOX_TOUCH_CHROME_MAX)
        return NULL;
    c = &s->c[s->nc++];
    c->kind = kind;
    c->x = x;
    c->y = y;
    c->w = w;
    c->h = h;
    c->on = on;
    snprintf(c->text, sizeof c->text, "%s", text ? text : "");
    return c;
}

void xbox_touch_edit_draw(const struct xbox_touch_editor *e, struct xbox_touch_snapshot *s)
{
    struct xbox_touch_rect r;
    float hx, hy;
    unsigned char mark[XBOX_TOUCH_CTL_MAX];

    if (e->state != XBOX_TOUCH_EDIT_EDIT && e->state != XBOX_TOUCH_EDIT_CONFIRM)
        return;
    s->edit = 1;
    for (int k = 0; k < e->work.n && k < XBOX_TOUCH_CTL_MAX; k++)
        mark[k] = (unsigned char)((k == e->sel ? 1 : 0) | (xbox_touch_edit_overlapped(e, k) ? 2 : 0));
    for (int i = 0; i < e->lay.n && s->n < XBOX_TOUCH_ITEMS_MAX; i++) {
        const struct xbox_touch_item *it = &e->lay.it[i];
        struct xbox_touch_draw_item *d;
        if (!it->shown || it->kind == XBOX_TOUCH_KIND_CLUSTER)
            continue;
        d = &s->it[s->n++];
        d->input = it->input;
        d->kind = it->kind;
        d->x = it->x;
        d->y = it->y;
        d->r = it->r;
        d->mark = it->ctl >= 0 && it->ctl < XBOX_TOUCH_CTL_MAX ? mark[it->ctl] : 0;
        if (it->input == XBOX_TOUCH_IN_ACTION)
            snprintf(d->label, sizeof d->label, "%s", e->work.c[it->ctl].label);
    }
    if (e->grid)
        chrome(s, XBOX_TOUCH_CH_GRID, e->area.sx + e->area.sw * 0.5f,
               e->area.sy + e->area.sh * 0.5f, e->area.sw * 0.5f, e->area.sh * 0.5f, 0, NULL);
    if (e->state == XBOX_TOUCH_EDIT_EDIT && xbox_touch_edit_handle(e, &hx, &hy))
        chrome(s, XBOX_TOUCH_CH_HANDLE, hx, hy, XBOX_TOUCH_EDIT_HANDLE_R,
               XBOX_TOUCH_EDIT_HANDLE_R, e->g == G_HANDLE || e->g == G_PINCH, NULL);
    if (e->state == XBOX_TOUCH_EDIT_EDIT && xbox_touch_edit_remove_pill(e, &r))
        chrome(s, XBOX_TOUCH_CH_TOOL, r.x, r.y, r.w, r.h, e->g == G_REMOVE, "Remove");
    if (e->sel >= 0 && e->sel < e->work.n) {
        const struct xbox_touch_ctl *c = &e->work.c[e->sel];
        struct xbox_touch_rect t = xbox_touch_edit_tool(e, 0);
        char text[XBOX_TOUCH_CHROME_TEXT];
        float sc = scale_of(e);
        float y = e->band == 2 ? t.y - t.h - 6 - RD_H : t.y + t.h + 6 + RD_H;
        if (!xbox_TouchLayoutCanRemove(&e->work, e->sel))
            snprintf(text, sizeof text, "Menu (kept) \xC2\xB7 %d pt", (int)c->size);
        else if (sc != 1.0f)
            snprintf(text, sizeof text, "%s \xC2\xB7 %d pt \xC3\x97%.3g",
                     xbox_touch_edit_input_title(c), (int)c->size, (double)sc);
        else
            snprintf(text, sizeof text, "%s \xC2\xB7 %d pt", xbox_touch_edit_input_title(c),
                     (int)c->size);
        chrome(s, XBOX_TOUCH_CH_TEXT, e->area.sx + e->area.sw * 0.5f, y, RD_W, RD_H, 0, text);
    }
    for (int b = 0; b < XBOX_TOUCH_TB_COUNT; b++) {
        r = xbox_touch_edit_tool(e, b);
        chrome(s, XBOX_TOUCH_CH_TOOL, r.x, r.y, r.w, r.h,
               b == XBOX_TOUCH_TB_GRID ? e->grid : e->g == G_TOOL && e->part == b, k_tools[b]);
    }
    if (e->state == XBOX_TOUCH_EDIT_CONFIRM) {
        static const char *const k_cf[XBOX_TOUCH_CB_COUNT] = { "Discard", "Keep editing" };
        struct xbox_touch_rect p = panel(e);
        chrome(s, XBOX_TOUCH_CH_PANEL, p.x, p.y, p.w, p.h, 0, "Discard your changes?");
        for (int b = 0; b < XBOX_TOUCH_CB_COUNT; b++) {
            r = xbox_touch_edit_confirm(e, b);
            chrome(s, XBOX_TOUCH_CH_TOOL, r.x, r.y, r.w, r.h, e->g == G_CONFIRM && e->part == b,
                   k_cf[b]);
        }
    }
}

/* ── the glue (D6) ───────────────────────────────────────────────────── */

#define RING 16

static struct xbox_touch_editor s_ed;
static int s_state;                     /* atomic: s_ed.state, or EDIT for a waiting begin */

/* The request slot: the menu writes it and bumps req_seq; the window
 * copies it and sets req_taken to that number. */
static struct {
    struct xbox_touch_layout_def work, base, deflt;
} s_req;
static unsigned s_req_seq, s_req_taken; /* atomic */

/* REPLACE's side slot, the same way. */
static struct {
    struct xbox_touch_layout_def work, base;
} s_rep;
static unsigned s_rep_seq, s_rep_taken; /* atomic */

/* The ring: one producer (the menu), one consumer (the window). */
static struct xbox_touch_edit_cmdv s_ring[RING];
static unsigned s_head, s_tail;         /* atomic: head written by the menu, tail by the window */

/* The result slot: the window fills it while empty, the menu empties it. */
static struct {
    int kind;
    struct xbox_touch_layout_def def;
} s_res;
static int s_res_full;                  /* atomic */

/* ctest: sees each command as the window applies it, to check the ring
 * neither loses nor reorders one under two threads, and NULL between the
 * last request check and the state store, to land a begin in that gap. */
static void (*s_observe)(const struct xbox_touch_edit_cmdv *);

void xbox_TouchEditObserveForTest(void (*fn)(const struct xbox_touch_edit_cmdv *))
{
    s_observe = fn;
}

int xbox_TouchEditBegin(const struct xbox_touch_layout_def *work,
                        const struct xbox_touch_layout_def *base,
                        const struct xbox_touch_layout_def *deflt)
{
    unsigned seq = __atomic_load_n(&s_req_seq, __ATOMIC_RELAXED);
    if (__atomic_load_n(&s_state, __ATOMIC_ACQUIRE) != XBOX_TOUCH_EDIT_IDLE
        || __atomic_load_n(&s_req_taken, __ATOMIC_ACQUIRE) != seq)
        return -1;
    s_req.work = *work;
    s_req.base = *base;
    s_req.deflt = *deflt;
    /* An earlier edit's result left behind (the menu never took it) is no
     * answer to this one. */
    __atomic_store_n(&s_res_full, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_state, XBOX_TOUCH_EDIT_EDIT, __ATOMIC_RELEASE);
    __atomic_store_n(&s_req_seq, seq + 1, __ATOMIC_RELEASE);
    return 0;
}

int xbox_TouchEditCommand(const struct xbox_touch_edit_cmdv *c)
{
    unsigned h = __atomic_load_n(&s_head, __ATOMIC_RELAXED);
    unsigned t = __atomic_load_n(&s_tail, __ATOMIC_ACQUIRE);
    if (h - t >= RING)
        return -1;
    s_ring[h % RING] = *c;
    __atomic_store_n(&s_head, h + 1, __ATOMIC_RELEASE);
    return 0;
}

int xbox_TouchEditReplace(const struct xbox_touch_layout_def *work,
                          const struct xbox_touch_layout_def *base)
{
    struct xbox_touch_edit_cmdv c;
    unsigned seq = __atomic_load_n(&s_rep_seq, __ATOMIC_RELAXED);
    if (__atomic_load_n(&s_rep_taken, __ATOMIC_ACQUIRE) != seq)
        return -1;
    /* Room first: a sequence bumped with no REPLACE behind it would never
     * be taken, and every later Replace would be busy for good. The menu
     * is the ring's one writer, so the room checked here can only grow. */
    if (__atomic_load_n(&s_head, __ATOMIC_RELAXED) - __atomic_load_n(&s_tail, __ATOMIC_ACQUIRE)
        >= RING)
        return -1;
    s_rep.work = *work;
    s_rep.base = *base;
    __atomic_store_n(&s_rep_seq, seq + 1, __ATOMIC_RELEASE);
    memset(&c, 0, sizeof c);
    c.cmd = XBOX_TOUCH_EC_REPLACE;
    return xbox_TouchEditCommand(&c);
}

int xbox_TouchEditResult(struct xbox_touch_layout_def *def)
{
    int kind;
    if (!__atomic_load_n(&s_res_full, __ATOMIC_ACQUIRE))
        return XBOX_TOUCH_ER_NONE;
    kind = s_res.kind;
    if (def)
        *def = s_res.def;
    __atomic_store_n(&s_res_full, 0, __ATOMIC_RELEASE);
    return kind;
}

int xbox_TouchEditState(void)
{
    /* A begin the window has not taken yet is an edit: a Sync that read
     * the request sequence before the begin may still store its IDLE over
     * the begin's EDIT, and the menu must not end an edit about to start. */
    if (__atomic_load_n(&s_req_seq, __ATOMIC_ACQUIRE)
        != __atomic_load_n(&s_req_taken, __ATOMIC_ACQUIRE))
        return XBOX_TOUCH_EDIT_EDIT;
    return __atomic_load_n(&s_state, __ATOMIC_ACQUIRE);
}

void xbox_TouchEditSync(const struct xbox_touch_area *a, int tilt)
{
    unsigned seq = __atomic_load_n(&s_req_seq, __ATOMIC_ACQUIRE), h, t;
    xbox_touch_edit_set_area(&s_ed, a, tilt);
    if (seq != __atomic_load_n(&s_req_taken, __ATOMIC_RELAXED)) {
        xbox_touch_edit_begin(&s_ed, &s_req.work, &s_req.base, &s_req.deflt);
        /* EDIT before the take: an earlier Sync may have stored its IDLE
         * over the begin's EDIT after its last check, and a menu poll that
         * sees taken == seq reads s_state, so it must already say EDIT. */
        __atomic_store_n(&s_state, s_ed.state, __ATOMIC_RELEASE);
        __atomic_store_n(&s_req_taken, seq, __ATOMIC_RELEASE);
    }
    h = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
    for (t = __atomic_load_n(&s_tail, __ATOMIC_RELAXED); t != h; t++) {
        const struct xbox_touch_edit_cmdv *c = &s_ring[t % RING];
        if (s_observe)
            s_observe(c);
        if (c->cmd == XBOX_TOUCH_EC_REPLACE) {
            unsigned rs = __atomic_load_n(&s_rep_seq, __ATOMIC_ACQUIRE);
            if (rs != __atomic_load_n(&s_rep_taken, __ATOMIC_RELAXED)) {
                xbox_touch_edit_command(&s_ed, c, &s_rep.work, &s_rep.base);
                __atomic_store_n(&s_rep_taken, rs, __ATOMIC_RELEASE);
            }
        } else {
            xbox_touch_edit_command(&s_ed, c, NULL, NULL);
        }
        /* The slot back to the menu before the next one is read: a burst
         * of commands never needs more than the ring. */
        __atomic_store_n(&s_tail, t + 1, __ATOMIC_RELEASE);
        if (s_ed.result != XBOX_TOUCH_ER_NONE && !__atomic_load_n(&s_res_full, __ATOMIC_ACQUIRE)) {
            s_res.kind = xbox_touch_edit_take(&s_ed, &s_res.def);
            __atomic_store_n(&s_res_full, 1, __ATOMIC_RELEASE);
        }
    }
    if (s_ed.result != XBOX_TOUCH_ER_NONE && !__atomic_load_n(&s_res_full, __ATOMIC_ACQUIRE)) {
        s_res.kind = xbox_touch_edit_take(&s_ed, &s_res.def);
        __atomic_store_n(&s_res_full, 1, __ATOMIC_RELEASE);
    }
    s_ed.busy = __atomic_load_n(&s_res_full, __ATOMIC_ACQUIRE);
    /* A begin not taken yet stays EDIT for the menu (it set that). The
     * sequence is read again: a begin that came in during this Sync stored
     * its EDIT after the load at the top. One landing between this check
     * and the store is lost here; the next Sync's take restores EDIT
     * before the menu can read the state again. */
    if (__atomic_load_n(&s_req_seq, __ATOMIC_ACQUIRE)
        == __atomic_load_n(&s_req_taken, __ATOMIC_RELAXED)) {
        if (s_observe)
            s_observe(NULL);
        __atomic_store_n(&s_state, s_ed.state, __ATOMIC_RELEASE);
    }
}

struct xbox_touch_editor *xbox_TouchEditor(void)
{
    return &s_ed;
}

void xbox_TouchEditReset(void)
{
    memset(&s_ed, 0, sizeof s_ed);
    s_ed.sel = -1;
    __atomic_store_n(&s_state, XBOX_TOUCH_EDIT_IDLE, __ATOMIC_RELEASE);
    __atomic_store_n(&s_req_seq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_req_taken, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_rep_seq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_rep_taken, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_head, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_tail, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_res_full, 0, __ATOMIC_RELEASE);
}
