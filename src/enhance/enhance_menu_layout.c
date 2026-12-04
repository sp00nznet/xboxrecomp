/*
 * enhance_menu_layout.c - the menu's geometry (enhance_menu_layout.h).
 */
#include "enhance_menu_layout.h"

#include <string.h>

int menu_layout_px(float s, int token)
{
    /* lroundf for the positive tokens the theme has, without libm. */
    float f = s * (float)token;
    int v = (int)(f < 0 ? f - 0.5f : f + 0.5f);
    return token && v < 1 ? 1 : v;
}

int menu_layout_unit(float s)
{
    int u = menu_layout_px(s, MENU_U_PX);
    return u < 1 ? 1 : u;
}

static struct menu_rect rect(int x, int y, int w, int h)
{
    struct menu_rect r = {x, y, w > 0 ? w : 0, h > 0 ? h : 0};
    return r;
}

static int inside(struct menu_rect r, int x, int y)
{
    return r.w > 0 && r.h > 0 && x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

/* v rounded up to a whole unit. */
static int up_u(int v, int u)
{
    return (v + u - 1) / u * u;
}

/* The role's line box in units at 1080 (D2), when the caller gives none. */
static const int k_lh_u[MENU_ROLES] = {8, 5, 6, 7, 5, 4};

/* R8 and D1: compact is a panel on the left, 40% of the width up to 720 px
 * at 1080 (the panel the menu always had); expanded is centred with an 8u
 * margin, its width held to a 16:9 area so an ultrawide output does not
 * stretch the rows across the screen. A narrow or portrait output gets
 * the whole width in both. The panel's width is one of the flexible
 * extents and keeps this rule, not the grid; its height drops to a whole
 * unit, so the footer and the pane under the rows sit on the grid from
 * P.y as the header does (D2). */
static void panel_of(const struct menu_layout_in *in, struct menu_layout *l, int m)
{
    int w = in->w, h = in->h;
    l->narrow = w < 640 || h > w;
    l->backdrop = 0;
    if (l->narrow) {
        l->panel = rect(l->pad, l->pad, w - 2 * l->pad, (h - 2 * l->pad) / l->u * l->u);
    } else if (in->size == MENU_SIZE_EXPANDED) {
        int pw = w - 2 * m, cap = h * 16 / 9 - 2 * m;
        if (pw > cap)
            pw = cap;
        l->panel = rect((w - pw) / 2, m, pw, (h - 2 * m) / l->u * l->u);
        l->backdrop = 1;
    } else {
        int pw = (int)((float)w * 0.40f), lo = menu_layout_px(l->s, MENU_PANEL_ROWS_W);
        float base = in->base > 0 ? in->base : (float)h / 1080.0f;
        if (pw > menu_layout_px(l->s, MENU_PANEL_W))
            pw = menu_layout_px(l->s, MENU_PANEL_W);
        /* A scale over the output height's own (the display's floor on a
         * handheld, or a large ui_scale) grows the text past what
         * 40% of the width holds: the panel keeps 500 token columns for
         * the rows, up to three quarters of the width. At the height's
         * own scale the panel is the one it always was. */
        if (in->base <= 0)
            base = base < 0.5f ? 0.5f : base > 3.0f ? 3.0f : base;
        if (lo > w * 3 / 4)
            lo = w * 3 / 4;
        if (l->s > base * 1.01f && pw < lo)
            pw = lo;
        l->panel = rect(l->pad, l->pad, pw, (h - 2 * l->pad) / l->u * l->u);
    }
}

/* A row's height on the grid (D3): a plain row is 3u, a body line and 3u;
 * a section header 4u of air, its line and 1u; a paragraph 2u, a caption
 * line and 1u, its lines and 2u, and its further rows their lines and 2u;
 * an inline hint adds 1u and its lines. */
static int row_height(const struct menu_layout_in *in, const struct menu_layout *l, int i)
{
    int kind = in->row_kind ? in->row_kind[i] : MENU_ROW_PLAIN;
    int n = in->row_lines ? in->row_lines[i] : 0, u = l->u;
    if (kind == MENU_ROW_HEADER)
        return MENU_U_HEAD_AIR * u + l->lh[MENU_ROLE_HEADER] + MENU_U_RGAP * u;
    if (kind == MENU_ROW_PARA)
        return MENU_U_GAP * u + l->lh[MENU_ROLE_CAPTION] + MENU_U_RGAP * u
             + (n > 0 ? n : 1) * l->lh[MENU_ROLE_PARA] + MENU_U_GAP * u;
    if (kind == MENU_ROW_PARA_MORE)
        return (n > 0 ? n : 1) * l->lh[MENU_ROLE_PARA] + MENU_U_GAP * u;
    if (in->hints == MENU_HINTS_INLINE && n > 0)
        return l->rowh + MENU_U_RGAP * u + (n > 2 ? 2 : n) * l->lh[MENU_ROLE_SMALL];
    return l->rowh;
}

static void row_controls(const struct menu_layout_in *in, struct menu_layout *l,
                         struct menu_layout_row *vr)
{
    struct menu_rect r = vr->r, ln = vr->line;
    int kind = in->row_kind ? in->row_kind[vr->index] : MENU_ROW_PLAIN;
    int vw = in->row_value_w ? in->row_value_w[vr->index] : 0;
    int u = l->u, right = r.x + r.w - l->pad, cl = right + MENU_U_GAP * u;
    int lead = in->row_lead_w ? in->row_lead_w[vr->index] : 0;
    /* Controls centre on the main line, on whole units from the row's top
     * (a 6u control in a 6u line sits at 3u). */
    int cy6 = ln.y + (ln.h - MENU_U_CTRL * u) / 2 / u * u;
    if (kind == MENU_ROW_TOGGLE) {
        vr->pill = rect(right - MENU_U_PILL_W * u, cy6, MENU_U_PILL_W * u, MENU_U_CTRL * u);
        cl = vr->pill.x;
    } else if (kind == MENU_ROW_RANGE) {
        int ty = ln.y + (ln.h / u - MENU_U_TRACK_H) / 2 * u;
        /* The track gives way to the label first (ui 2 on the Deck drew
         * it, its value and its knob across "Render scale"), in whole
         * units down to its minimum; past that the label gives way. */
        int vmax = in->row_value_max_w ? in->row_value_max_w[vr->index] : vw;
        int tw = (right - (ln.x + lead) - (vmax > vw ? vmax : vw) - MENU_U_AIR * u) / u * u;
        tw = tw > MENU_U_TRACK_W * u ? MENU_U_TRACK_W * u
           : tw < MENU_TRACK_MIN_U * u ? MENU_TRACK_MIN_U * u : tw;
        vr->track = rect(right - tw, ty, tw, MENU_U_TRACK_H * u);
        vr->value = rect(vr->track.x - MENU_U_AIR * u - vw, ln.y, vw, ln.h);
        /* A long value on a cramped row stops at the row's pad. */
        if (vr->value.x < r.x + l->pad) {
            vr->value.w -= r.x + l->pad - vr->value.x;
            vr->value.x = r.x + l->pad;
        }
        /* The label's room ends at the widest value's place: it too holds
         * still while the value changes. */
        cl = vr->value.w > 0 ? vr->value.x : vr->track.x;
        if (vmax > vw && vr->track.x - MENU_U_AIR * u - vmax < cl)
            cl = vr->track.x - MENU_U_AIR * u - vmax;
    } else if (kind == MENU_ROW_CHOICE) {
        int aw = MENU_U_CTRL * u, sp = MENU_U_GAP * u;
        int lo = r.x + l->pad + (in->row_lead_w ? in->row_lead_w[vr->index] : 0);
        int room, keep, vmin = in->row_value_min_w ? in->row_value_min_w[vr->index] : 0;
        vr->next = rect(right - aw, cy6, aw, MENU_U_CTRL * u);
        vr->value = rect(vr->next.x - sp - vw, ln.y, vw, ln.h);
        vr->prev = rect(vr->value.x - sp - aw, cy6, aw, MENU_U_CTRL * u);
        /* The prev arrow stops after the label (a pack's path
         * was drawn over it, and a tap on the label stepped back) and the
         * value takes what is left between the arrows. A label wider than
         * the row gives way before the value does: the value keeps its
         * own width, up to half the room between the pad and the arrows
         * (ui 2 on the Deck at 4:3 cut "0" to a bare ellipsis beside
         * "Anisotropic fil..."), so a long value and a long label share;
         * and its first character with an ellipsis before the half, so a
         * narrow row cuts the label to nothing first. */
        room = vr->next.x - sp - (r.x + l->pad) - aw - sp;
        keep = room / 2 > vmin ? room / 2 : vmin;
        keep = vw < keep ? vw : keep;
        keep = keep < room ? keep : room > 0 ? room : 0;
        if (lo > vr->next.x - sp - keep - sp - aw)
            lo = vr->next.x - sp - keep - sp - aw;
        if (lo < r.x + l->pad)
            lo = r.x + l->pad;
        if (vr->prev.x < lo) {
            vr->prev.x = lo;
            vr->value.x = vr->prev.x + aw + sp;
            vr->value.w = vr->next.x - sp - vr->value.x;
            if (vr->value.w < 0)
                vr->value.w = 0;
        }
        cl = vr->prev.x;
    }
    vr->label = rect(ln.x, ln.y, cl - MENU_U_GAP * u > ln.x ? cl - MENU_U_GAP * u - ln.x : 0,
                     ln.h);
    if (vr->label.x + vr->label.w > ln.x + ln.w)
        vr->label.w = ln.w;
    /* Less room than the label's first character and an ellipsis: none,
     * as a bare "..." reads as a value; a choice's value takes it. */
    if (in->row_label_min_w && vr->label.w < in->row_label_min_w[vr->index]) {
        vr->label.w = 0;
        if (kind == MENU_ROW_CHOICE && vr->prev.x > r.x + l->pad) {
            vr->prev.x = r.x + l->pad;
            vr->value.x = vr->prev.x + (MENU_U_CTRL + MENU_U_GAP) * u;
            vr->value.w = vr->next.x - MENU_U_GAP * u - vr->value.x;
            if (vr->value.w < 0)
                vr->value.w = 0;
        }
    }
}

/* The header, the footer and the body between them for a pane of lines
 * (band mode) and the tight forms or not: the rows a plain viewport then
 * holds. The ladder (D4) calls it until the rows fit. */
static int body_rows(const struct menu_layout *l, int lines, int tight, int band,
                     const struct menu_layout_in *in)
{
    int u = l->u, hh = (tight ? MENU_U_HEADER_TIGHT : MENU_U_HEADER) * u;
    int fh = (tight ? MENU_U_HEADER_TIGHT : MENU_U_HEADER) * u;
    int vh = l->panel.h - hh - fh - l->gap, step = l->rowh + l->rgap;
    if (band && lines > 0)
        vh -= 2 * MENU_U_AIR * u + lines * l->lh[MENU_ROLE_SMALL];
    if (in->extra_h > 0)
        vh -= up_u(in->extra_h, u) + l->gap;
    return vh + l->rgap >= step ? (vh + l->rgap) / step : 0;
}

/* The footer (D7, D9): hint pairs | summary | Cancel Save on one row of
 * control_h. The buttons have their minimum and the room their label
 * needs; the hint pairs drop from the right, then the summary goes; on a
 * small panel the buttons give way in steps: the glyphs go, then they
 * share what is left, and last they stop at the panel's pad. */
static void footer(const struct menu_layout_in *in, struct menu_layout *l)
{
    struct menu_rect P = l->panel;
    int u = l->u, bpad = MENU_U_AIR * u, minw = MENU_U_BTN_MIN * u, inner = P.w - 2 * l->pad;
    int fx = P.x + P.w - l->pad, by = l->footer.y + (l->tight ? MENU_U_RGAP : MENU_U_AIR) * u, cw, vw, cx;
    int avail;
    int n, sw, sep = l->pad, used, x;
    l->foot_glyph = 1;
    l->fbtn_pad = bpad;
    cw = up_u(in->cancel_w + 2 * bpad > minw ? in->cancel_w + 2 * bpad : minw, u);
    vw = up_u(in->save_w + 2 * bpad > minw ? in->save_w + 2 * bpad : minw, u);
    if (cw + vw + l->gap > inner && in->cancel_bare_w > 0 && in->save_bare_w > 0) {
        l->foot_glyph = 0;
        cw = up_u(in->cancel_bare_w + 2 * bpad, u);
        vw = up_u(in->save_bare_w + 2 * bpad, u);
    }
    if (cw + vw + l->gap > inner) {
        cw = vw = (inner - l->gap) / 2 > 0 ? (inner - l->gap) / 2 : 0;
        l->fbtn_pad = bpad / 2;
        l->foot_shrunk = 1;
    }
    l->fbtn[MENU_FB_SAVE] = rect(fx - vw, by, vw, l->ctrl_h);
    cx = fx - vw - l->gap - cw;
    if (cx < P.x + l->pad) {
        cw -= P.x + l->pad - cx;
        cx = P.x + l->pad;
        if (cw < 0)
            cw = 0;
        l->foot_shrunk = 1;
    }
    l->fbtn[MENU_FB_CANCEL] = rect(cx, by, cw, l->ctrl_h);

    /* The room left of the buttons: the hints, a pad, the summary, a gap. */
    avail = cx - l->gap - (P.x + l->pad);
    n = in->nhint < MENU_LAYOUT_HINTS ? in->nhint : MENU_LAYOUT_HINTS;
    sw = in->summary_w < avail / 2 ? in->summary_w : avail / 2;
    for (;;) {
        used = 0;
        for (int i = 0; i < n; i++)
            used += (i ? sep : 0) + in->hint_w[i];
        if (sw > 0)
            used += (n ? sep : 0) + sw;
        if (used <= avail)
            break;
        /* D7: the pairs past the second go first, then the summary, then
         * the first two. */
        if (n > 2)
            n--;
        else if (sw > 0)
            sw = 0;
        else if (n > 0)
            n--;
        else
            break;
    }
    if (sw < 0)
        sw = 0;
    l->nhint = n;
    x = P.x + l->pad;
    for (int i = 0; i < n; i++) {
        l->hint[i] = rect(x, by, in->hint_w[i], l->ctrl_h);
        x += in->hint_w[i] + sep;
    }
    l->hints = rect(P.x + l->pad, by, n ? x - sep - (P.x + l->pad) : 0, l->ctrl_h);
    l->summary = rect(cx - l->gap - sw, by, sw, l->ctrl_h);
}

void menu_layout_compute(const struct menu_layout_in *in, struct menu_layout *l)
{
    float s = in->s;
    struct menu_rect P;
    int u, bx, body_y, body_b, rail_w, lines = 0, band = 0, vy, vh, nsec;

    memset(l, 0, sizeof *l);
    l->s = s;
    l->u = u = menu_layout_unit(s);
    l->pad = MENU_U_PAD * u;
    l->gap = MENU_U_GAP * u;
    l->rgap = MENU_U_RGAP * u;
    l->ctrl_h = MENU_U_CTRL_H * u;
    l->ring = u > 2 ? u : 2;
    for (int r = 0; r < MENU_ROLES; r++) {
        l->lh[r] = in->lh[r] > 0 ? up_u(in->lh[r], u) : k_lh_u[r] * u;
        l->base[r] = in->bl[r] > 0 ? in->bl[r] : l->lh[r] * 3 / 4;
    }
    l->rowh = MENU_U_AIR * u + l->lh[MENU_ROLE_BODY] + MENU_U_AIR * u;
    l->place = rect(0, 0, in->w, in->h);
    panel_of(in, l, MENU_U_MARGIN * u);
    P = l->panel;

    /* The rail's width is the mode's (D1): icons alone in 14u, and in the
     * expanded mode the labels beside them. Never the focus's: a rail
     * that unfolded over the rows covered them on the Deck. */
    rail_w = MENU_U_RAIL * u;
    l->labels = in->size == MENU_SIZE_EXPANDED && !l->narrow;
    if (l->labels)
        rail_w += up_u(in->label_w > MENU_U_RAIL_LABEL * u ? in->label_w : MENU_U_RAIL_LABEL * u, u)
                + MENU_U_PAD * u;

    /* The detail pane and the ladder (D4): a band of 3 lines (2 when
     * narrow) gives lines while the rows are short of R_PREF, then of
     * R_MIN; then the header and footer go tight. Never under a line. */
    if (in->hints == MENU_HINTS_DETAIL) {
        int cw = P.x + P.w - (P.x + rail_w), col = cw / 3 / u * u;
        col = col < MENU_U_DETAIL_MIN * u   ? MENU_U_DETAIL_MIN * u
            : col > MENU_U_DETAIL_MAX * u ? MENU_U_DETAIL_MAX * u : col;
        /* The rows keep at least the column's widest beside it. */
        l->detail_col = l->labels && cw - col >= MENU_U_DETAIL_MAX * u;
        band = !l->detail_col;
        lines = l->narrow ? 2 : 3;
    }
    while (band && lines > 2 && body_rows(l, lines, 0, band, in) < MENU_LAYOUT_R_PREF)
        lines--;
    while (band && lines > 1 && body_rows(l, lines, 0, band, in) < MENU_LAYOUT_R_MIN)
        lines--;
    l->tight = body_rows(l, lines, 0, band, in) < MENU_LAYOUT_R_MIN;
    /* The last rung: the expanded margin falls to the compact's pad when
     * tight still leaves the rows short (ui 2 on 1280x800: 8u is 88 px a
     * side). Only the panel's edges move; the pane keeps its mode. */
    if (l->tight && l->backdrop && body_rows(l, lines, 1, band, in) < MENU_LAYOUT_R_MIN) {
        panel_of(in, l, l->pad);
        P = l->panel;
    }

    /* Header (D11.10): the breadcrumb, then Hints, Size and Close as
     * control_h squares at the right. Narrow, the breadcrumb is the
     * section's name and Size goes; a panel too narrow for a button keeps
     * Close first (the close keys need no button). */
    l->header = rect(P.x, P.y, P.w, (l->tight ? MENU_U_HEADER_TIGHT : MENU_U_HEADER) * u);
    bx = P.x + P.w - l->pad;
    for (int b = MENU_HB_COUNT - 1; b >= 0; b--) {
        if ((b == MENU_HB_SIZE && l->narrow) || bx - l->ctrl_h < P.x + l->pad)
            continue;
        bx -= l->ctrl_h;
        l->hbtn[b] = rect(bx, P.y + (l->tight ? u : l->pad), l->ctrl_h, l->ctrl_h);
        bx -= l->gap;
    }
    l->crumb = rect(P.x + l->pad, P.y + (l->tight ? u : l->pad), bx - (P.x + l->pad), l->ctrl_h);

    /* Footer (D11.9): control_h with 3u above and below. */
    {
        int fh = (l->tight ? MENU_U_HEADER_TIGHT : MENU_U_HEADER) * u;
        l->footer = rect(P.x, P.y + P.h - fh, P.w, fh);
    }
    footer(in, l);

    body_y = l->header.y + l->header.h;
    body_b = l->footer.y;

    /* The rail, the header's foot to the footer's top. An entry is the
     * row's height at most, shorter when the sections need it (all 12 fit
     * the Deck at 10u), never under its icon and 2u; the ones that still
     * do not fit scroll with the shown one, and the rest are zero (not
     * drawn, not hit). */
    l->bar = rect(P.x, body_y, rail_w, body_b - body_y);
    nsec = l->nsec = in->nsec < MENU_LAYOUT_SECTIONS ? in->nsec : MENU_LAYOUT_SECTIONS;
    {
        int eh = l->rowh, fit, first = 0;
        if (nsec && nsec * eh > l->bar.h)
            eh = l->bar.h / nsec / u * u;
        if (eh < MENU_U_RAIL_ENTRY * u)
            eh = MENU_U_RAIL_ENTRY * u;
        fit = l->bar.h / eh;
        if (fit < 1)
            fit = 1;
        if (fit < nsec && in->sec_sel >= fit)
            first = in->sec_sel - fit + 1;
        if (first > nsec - fit)
            first = nsec - fit > 0 ? nsec - fit : 0;
        for (int i = 0; i < nsec; i++) {
            int y = body_y + (i - first) * eh;
            if (i < first || i >= first + fit)
                continue;
            l->sec[i] = rect(P.x + MENU_U_RGAP * u, y, rail_w - 2 * MENU_U_RGAP * u, eh);
            l->sec_icon[i] = rect(P.x + MENU_U_PAD * u, y + (eh / u - MENU_U_CTRL) / 2 * u,
                                  MENU_U_CTRL * u, MENU_U_CTRL * u);
            if (l->labels)
                l->sec_label[i] = rect(P.x + MENU_U_RAIL * u, y,
                                       rail_w - (MENU_U_RAIL + MENU_U_PAD) * u, eh);
        }
    }

    /* Content: right of the rail to the panel's edge. */
    l->content = rect(P.x + rail_w, body_y, P.x + P.w - (P.x + rail_w), body_b - body_y);
    vy = body_y;
    vh = body_b - l->gap - vy;
    if (l->detail_col) {
        int cw = l->content.w / 3 / u * u;
        cw = cw < MENU_U_DETAIL_MIN * u   ? MENU_U_DETAIL_MIN * u
           : cw > MENU_U_DETAIL_MAX * u ? MENU_U_DETAIL_MAX * u : cw;
        l->detail = rect(l->content.x + l->content.w - cw, body_y, cw, body_b - body_y);
        l->detail_lines = (l->detail.h - 2 * MENU_U_AIR * u) / l->lh[MENU_ROLE_SMALL];
        l->viewport = rect(l->content.x, vy, l->content.w - cw, vh);
    } else {
        if (band) {
            int dh = 2 * MENU_U_AIR * u + lines * l->lh[MENU_ROLE_SMALL];
            l->detail = rect(l->content.x, body_b - dh, l->content.w, dh);
            l->detail_lines = lines;
            vh = l->detail.y - l->gap - vy;
        }
        l->viewport = rect(l->content.x, vy, l->content.w, vh);
    }
    if (l->detail.h > 0) {
        /* The lines inside 3u and 4u insets; the cue (an ellipsis and the
         * RS glyph) at the last line's end, inside the pane. */
        struct menu_rect t = rect(l->detail.x + l->pad, l->detail.y + MENU_U_AIR * u,
                                  l->detail.w - 2 * l->pad, l->detail_lines * l->lh[MENU_ROLE_SMALL]);
        int cw = in->cue_w < t.w ? in->cue_w : t.w;
        l->detail_text = t;
        l->detail_cue = rect(t.x + t.w - cw, t.y + t.h - l->lh[MENU_ROLE_SMALL], cw,
                             l->lh[MENU_ROLE_SMALL]);
    }
    if (in->extra_h > 0) {
        int eh = up_u(in->extra_h, u);
        l->viewport.h -= eh + l->gap;
        l->extra = rect(l->viewport.x + l->pad, l->viewport.y + l->viewport.h + l->gap,
                        l->viewport.w - 2 * l->pad, eh);
    }
    vh = l->viewport.h;

    /* Rows: each its own height on the grid, a unit apart; the scroll is
     * a row index, and the rows from it fill the viewport. A 2u column at
     * the viewport's right is the scrollbar's whether it shows or not, so
     * the rows never reflow when it comes. */
    {
        int n = in->nrow, top = n > 0 ? n - 1 : 0, sum = 0, y, total = 0;
        /* The last scroll that still fills the viewport. */
        for (int i = n - 1; i >= 0; i--) {
            sum += row_height(in, l, i) + (i < n - 1 ? l->rgap : 0);
            if (sum > vh)
                break;
            top = i;
        }
        l->max_scroll = n > 0 ? top : 0;
        l->scroll = in->scroll;
        if (!in->free_scroll && in->sel >= 0 && in->sel < n) {
            /* The first focusable row shows the rows above it from the top;
             * the loop below scrolls on only as far as the row needs to be
             * seen whole (the selected row wins when both cannot be). */
            if (in->sel < l->scroll || in->sel == in->first_sel)
                l->scroll = in->sel == in->first_sel ? 0 : in->sel;
            for (;;) {
                int h = 0;
                for (int i = l->scroll; i <= in->sel; i++)
                    h += row_height(in, l, i) + (i > l->scroll ? l->rgap : 0);
                if (h <= vh || l->scroll >= in->sel)
                    break;
                l->scroll++;
            }
        }
        if (l->scroll > l->max_scroll)
            l->scroll = l->max_scroll;
        if (l->scroll < 0)
            l->scroll = 0;
        y = vy;
        for (int i = l->scroll; i < n; i++) {
            int h = row_height(in, l, i);
            if (y + h > vy + vh)
                break;
            l->vis++;
            y += h + l->rgap;
        }
        if (l->vis < 1)
            l->vis = 1;
        y = vy;
        for (int i = l->scroll; i < n && l->nvrow < MENU_LAYOUT_ROWS; i++) {
            struct menu_layout_row *vr = &l->row[l->nvrow];
            int h = row_height(in, l, i), kind = in->row_kind ? in->row_kind[i] : MENU_ROW_PLAIN;
            int k = in->row_lines ? in->row_lines[i] : 0;
            if (y >= vy + vh)
                break;
            vr->index = i;
            vr->r = rect(l->viewport.x, y, l->viewport.w - MENU_U_SCROLL * u, h);
            vr->clipped = y + h > vy + vh;
            if (kind == MENU_ROW_HEADER) {
                vr->line = rect(vr->r.x + l->pad, y + MENU_U_HEAD_AIR * u, vr->r.w - 2 * l->pad,
                                l->lh[MENU_ROLE_HEADER]);
                vr->base = vr->line.y + l->base[MENU_ROLE_HEADER];
            } else if (kind == MENU_ROW_PARA) {
                vr->line = rect(vr->r.x + l->pad, y + MENU_U_GAP * u, vr->r.w - 2 * l->pad,
                                l->lh[MENU_ROLE_CAPTION]);
                vr->base = vr->line.y + l->base[MENU_ROLE_CAPTION];
                vr->text = rect(vr->line.x, vr->line.y + vr->line.h + u, vr->line.w,
                                (k > 0 ? k : 1) * l->lh[MENU_ROLE_PARA]);
            } else if (kind == MENU_ROW_PARA_MORE) {
                vr->line = rect(vr->r.x + l->pad, y, vr->r.w - 2 * l->pad, 0);
                vr->base = y;
                vr->text = rect(vr->line.x, y, vr->line.w, (k > 0 ? k : 1) * l->lh[MENU_ROLE_PARA]);
            } else {
                vr->line = rect(vr->r.x + l->pad, y + MENU_U_AIR * u, vr->r.w - 2 * l->pad,
                                l->lh[MENU_ROLE_BODY]);
                vr->base = vr->line.y + l->base[MENU_ROLE_BODY];
                if (in->hints == MENU_HINTS_INLINE && k > 0)
                    vr->hint = rect(vr->line.x, vr->line.y + vr->line.h + u, vr->line.w,
                                    (k > 2 ? 2 : k) * l->lh[MENU_ROLE_SMALL]);
                row_controls(in, l, vr);
            }
            if (kind == MENU_ROW_HEADER || kind == MENU_ROW_PARA || kind == MENU_ROW_PARA_MORE)
                vr->label = vr->line;
            l->nvrow++;
            y += h + l->rgap;
        }
        for (int i = 0; i < n; i++)
            total += row_height(in, l, i) + (i ? l->rgap : 0);
        if (total > vh) {
            int th = vh * vh / total, ty;
            if (th < MENU_U_SCROLL * u)
                th = MENU_U_SCROLL * u;
            ty = l->max_scroll > 0 ? vy + (vh - th) * l->scroll / l->max_scroll : vy;
            l->scrollbar = 1;
            l->sb_track = rect(l->viewport.x + l->viewport.w - MENU_U_SCROLL * u, vy,
                               MENU_U_SCROLL * u, vh);
            l->sb_thumb = rect(l->sb_track.x, ty, MENU_U_SCROLL * u, th);
        }
    }

    /* The dialog (D9a): three quarters of the panel, centred on it on a
     * whole unit; its title a body line, its body small lines, its
     * buttons control_h. */
    l->dlg_on = in->dlg_on;
    if (in->dlg_on) {
        int lh = l->lh[MENU_ROLE_SMALL], bh = l->ctrl_h;
        int w = P.w * 3 / 4, nl = in->dlg_lines > 0 ? in->dlg_lines : 1, h, x, y;
        int labels = 0, total, bp = l->pad, bw[MENU_LAYOUT_DLG_BTNS];
        int nb = in->dlg_nbtn > 0 && in->dlg_nbtn < MENU_LAYOUT_DLG_BTNS ? in->dlg_nbtn
                                                                         : MENU_LAYOUT_DLG_BTNS;
        for (int b = 0; b < nb; b++)
            labels += in->dlg_btn_w[b];
        /* Wider than three quarters when the buttons need it (a large ui
         * scale), up to the panel; past that the buttons' own pads give. */
        total = labels + 2 * bp * nb + (nb - 1) * l->gap;
        if (total + 2 * l->pad > w)
            w = total + 2 * l->pad < P.w ? total + 2 * l->pad : P.w;
        if (total + 2 * l->pad > w) {
            bp = (w - 2 * l->pad - (nb - 1) * l->gap - labels) / (2 * nb);
            bp = bp > 0 ? bp : 0;
        }
        total = (nb - 1) * l->gap;
        for (int b = 0; b < nb; b++) {
            bw[b] = in->dlg_btn_w[b] + 2 * bp;
            /* On the grid when there is room for it. */
            if (bp == l->pad)
                bw[b] = up_u(bw[b], u);
            total += bw[b];
        }
        if (total + 2 * l->pad > w)
            w = total + 2 * l->pad < P.w ? total + 2 * l->pad : P.w;
        h = l->pad + l->lh[MENU_ROLE_BODY] + l->gap + nl * lh + l->gap + bh + l->pad;
        x = P.x + (P.w - w) / 2;
        y = P.y + (P.h - h) / 2 / u * u;
        l->dlg = rect(x, y, w, h);
        l->dlg_title = rect(x + l->pad, y + l->pad, w - 2 * l->pad, l->lh[MENU_ROLE_BODY]);
        l->dlg_line_y = y + l->pad + l->lh[MENU_ROLE_BODY] + l->gap;
        l->dlg_line_h = lh;
        l->dlg_btn_pad = bp;
        bx = x + w - l->pad - total;
        for (int b = 0; b < nb; b++) {
            l->dlg_btn[b] = rect(bx, y + h - l->pad - bh, bw[b], bh);
            bx += bw[b] + l->gap;
        }
    }
}

int menu_layout_para_fit(const struct menu_layout *l, int more)
{
    int u = l->u, room = l->viewport.h - MENU_U_GAP * u, n;
    if (!more)
        room -= MENU_U_GAP * u + l->lh[MENU_ROLE_CAPTION] + MENU_U_RGAP * u;
    n = l->lh[MENU_ROLE_PARA] > 0 ? room / l->lh[MENU_ROLE_PARA] : 1;
    return n > 0 ? n : 1;
}

/* A control's column over the row's whole height; a zero rect stays zero. */
static struct menu_rect column(const struct menu_layout_row *vr, struct menu_rect c)
{
    return c.w > 0 ? rect(c.x, vr->r.y, c.w, vr->r.h) : c;
}

struct menu_hit menu_hit(const struct menu_layout *l, int x, int y)
{
    struct menu_hit h = {MENU_HIT_NONE, -1, MENU_PART_NONE};
    if (!inside(l->place, x, y))
        return h;
    if (!inside(l->panel, x, y)) {
        h.region = l->backdrop ? MENU_HIT_BACKDROP : MENU_HIT_NONE;
        return h;
    }
    h.region = MENU_HIT_PANEL;
    /* The dialog is modal: the panel under it does not act. */
    if (l->dlg_on) {
        if (inside(l->dlg, x, y)) {
            h.region = MENU_HIT_DIALOG;
            for (int b = 0; b < MENU_LAYOUT_DLG_BTNS; b++)
                if (inside(l->dlg_btn[b], x, y))
                    h.index = b;
        }
        return h;
    }
    if (inside(l->header, x, y)) {
        h.region = MENU_HIT_HEADER;
        for (int b = 0; b < MENU_HB_COUNT; b++)
            if (inside(l->hbtn[b], x, y))
                h.index = b;
        return h;
    }
    if (inside(l->footer, x, y)) {
        h.region = MENU_HIT_FOOTER;
        for (int b = 0; b < MENU_FB_COUNT; b++)
            if (inside(l->fbtn[b], x, y))
                h.index = b;
        return h;
    }
    if (inside(l->bar, x, y)) {
        h.region = MENU_HIT_TOOLBAR;
        for (int i = 0; i < l->nsec; i++)
            if (inside(l->sec[i], x, y))
                h.index = i;
        return h;
    }
    if (inside(l->detail, x, y)) {
        h.region = MENU_HIT_DETAIL;
        return h;
    }
    if (l->scrollbar) {
        /* A 4u band round the 2u track, so a pointer can find it. */
        struct menu_rect t = l->sb_track;
        t.x -= (MENU_U_SCROLL_HIT - MENU_U_SCROLL) / 2 * l->u;
        t.w += (MENU_U_SCROLL_HIT - MENU_U_SCROLL) * l->u;
        if (inside(t, x, y) && inside(l->viewport, x, y)) {
            h.region = MENU_HIT_SCROLL;
            if (y >= l->sb_thumb.y && y < l->sb_thumb.y + l->sb_thumb.h)
                h.part = MENU_PART_THUMB;
            return h;
        }
    }
    if (inside(l->viewport, x, y)) {
        for (int i = 0; i < l->nvrow; i++) {
            const struct menu_layout_row *vr = &l->row[i];
            if (vr->clipped || !inside(vr->r, x, y))
                continue;
            h.region = MENU_HIT_ROW;
            h.index = vr->index;
            /* The track, the arrows and the value are drawn on the main
             * line, but their whole column of the row counts, its hint
             * lines too: a click in a 48 px row's top 12 px over "<" fell
             * to no part, and no part on a choice is OK, a step forward. */
            if (inside(vr->pill, x, y))
                h.part = MENU_PART_PILL;
            else if (inside(column(vr, vr->track), x, y))
                h.part = MENU_PART_TRACK;
            else if (inside(column(vr, vr->prev), x, y))
                h.part = MENU_PART_PREV;
            else if (inside(column(vr, vr->next), x, y))
                h.part = MENU_PART_NEXT;
            else if (inside(column(vr, vr->value), x, y))
                h.part = MENU_PART_VALUE;
            return h;
        }
    }
    return h;
}

/* Row i is in l's view whole (not cut at the viewport's foot). */
static int in_view(const struct menu_layout *l, int i)
{
    for (int k = 0; k < l->nvrow; k++)
        if (l->row[k].index == i)
            return !l->row[k].clipped;
    return 0;
}

/* The last whole row in view, scroll - 1 for none. */
static int view_foot(const struct menu_layout *l)
{
    int foot = l->scroll - 1;
    for (int k = 0; k < l->nvrow; k++)
        if (!l->row[k].clipped && l->row[k].index > foot)
            foot = l->row[k].index;
    return foot;
}

/* Selecting cand from l shows every row between lo and hi (exclusive)
 * whole: the layout from in with cand selected, the scroll l's (the
 * first focusable row's scroll to the top as the menu asks for it). */
static int jump_shows(const struct menu_layout_in *in, const struct menu_layout *l,
                      const unsigned char *focus, int cand, int lo, int hi,
                      struct menu_layout *at)
{
    struct menu_layout_in pin = *in;
    int first = -1;
    for (int i = 0; i < in->nrow && first < 0; i++)
        if (focus[i])
            first = i;
    pin.sel = cand;
    pin.scroll = l->scroll;
    pin.free_scroll = 0;
    pin.first_sel = cand == first ? cand : -1;
    menu_layout_compute(&pin, at);
    for (int i = lo + 1; i < hi; i++)
        if (!in_view(at, i))
            return 0;
    return 1;
}

struct menu_move menu_layout_move(const struct menu_layout_in *in, const struct menu_layout *l,
                                  const unsigned char *focus, int d, struct menu_layout *at)
{
    int nrow = in->nrow, sel = in->sel;
    struct menu_move m = {MENU_MOVE_SELECT, sel, l->scroll};
    int top = l->scroll, foot = view_foot(l), cand = -1;
    /* A selected row taller than the view is never whole: at the view's
     * top it is still where the move starts, or Down would pick it again
     * for ever. */
    int anchored = sel >= 0 && sel < nrow && focus[sel] && (in_view(l, sel) || sel == top);
    if (d < 0) {
        /* From the selection, or with it out of view (the wheel moved the
         * rows, or the rows read past it) from the view's foot. */
        for (int i = anchored ? sel - 1 : (foot < nrow ? foot : nrow - 1); i >= 0; i--)
            if (focus[i]) {
                cand = i;
                break;
            }
        if (cand >= 0 && (in_view(l, cand) || jump_shows(in, l, focus, cand, cand, top, at))) {
            m.sel = cand;
        } else if (top > 0) {
            /* Rows nothing can select lie hidden between the view and the
             * next focusable row (an About over a mod's first setting),
             * and the jump would pass them unseen: read them a row at a
             * time first, so a pad reaches every line. */
            m.kind = MENU_MOVE_SCROLL;
            m.scroll = top - 1;
        } else {
            m.kind = MENU_MOVE_RAIL;
        }
    } else {
        for (int i = anchored ? sel + 1 : top; i < nrow; i++)
            if (focus[i]) {
                cand = i;
                break;
            }
        if (cand >= 0 && (in_view(l, cand) || jump_shows(in, l, focus, cand, foot, cand, at))) {
            m.sel = cand;
        } else if (foot < nrow - 1 && top < l->max_scroll) {
            m.kind = MENU_MOVE_SCROLL;
            m.scroll = top + 1;
        } else if (cand >= 0) {
            m.sel = cand;
        } else {
            m.kind = MENU_MOVE_FOOTER;
        }
    }
    return m;
}

int menu_layout_page_scroll(const struct menu_layout *l, int d)
{
    int step = l->vis > 1 ? l->vis - 1 : 1, sc = l->scroll + (d < 0 ? -step : step);
    return sc > l->max_scroll ? l->max_scroll : sc < 0 ? 0 : sc;
}

struct menu_move menu_layout_page(const struct menu_layout_in *in, const struct menu_layout *l,
                                  const unsigned char *focus, int d, struct menu_layout *at)
{
    struct menu_layout_in pin = *in;
    struct menu_move m = {MENU_MOVE_SCROLL, in->sel, 0};
    pin.scroll = menu_layout_page_scroll(l, d);
    pin.free_scroll = 1;
    pin.first_sel = -1;
    menu_layout_compute(&pin, at);
    m.scroll = at->scroll;
    /* The first focusable row in view going up, the last going down. */
    for (int k = 0; k < at->nvrow; k++) {
        int i = at->row[d < 0 ? k : at->nvrow - 1 - k].index;
        if (!at->row[d < 0 ? k : at->nvrow - 1 - k].clipped && i < in->nrow && focus[i]) {
            m.kind = MENU_MOVE_SELECT;
            m.sel = i;
            break;
        }
    }
    return m;
}

int menu_layout_thumb_scroll(const struct menu_layout *l, int thumb_y)
{
    int room = l->sb_track.h - l->sb_thumb.h, sc;
    if (!l->scrollbar || room <= 0 || l->max_scroll <= 0)
        return l->scroll;
    /* The thumb's top runs the track's room as the scroll runs 0..max:
     * the nearest scroll to where it was dragged. */
    sc = ((thumb_y - l->sb_track.y) * l->max_scroll + room / 2) / room;
    return sc > l->max_scroll ? l->max_scroll : sc < 0 ? 0 : sc;
}
