/* The menu's geometry (enhance_menu_layout.h) over D12's matrix: 720p,
 * 800p desktop, the Deck at its display floor, 1080, 1440 and 4K, and the
 * narrow and portrait outputs; ui scale 0.75, 1 and 2; compact and
 * expanded; the rail focused or not; hints detail, inline and off. Every
 * layout holds the grid (D2), keeps help off the rows (D1), keeps the
 * rail's width whatever the focus, puts every run of a row on its baseline
 * and every glyph inside its line, and sizes paragraphs by their lines.
 * Then the Deck's rail, rows and footer, ui scale 2 on 1280x800, the D4
 * numbers, the choice rows' arrows, the footer's give-way and the
 * dialog. Line boxes and widths come from the real face through the
 * overlay's role rules, so the numbers are the ones the menu draws. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

#include "enhance_menu_layout.h"
#include "nv2a_overlay_role.h"

static int s_fail, s_checks;
static char g_what[96];
#define CHECK(x) do { s_checks++; if (!(x)) { printf("FAIL line %d (%s): %s\n", __LINE__, \
                                                    g_what, #x); s_fail++; } } while (0)

/* ---- the face (nv2a_overlay_font.c's metrics, from the same file) ---- */

static stbtt_fontinfo s_face;
static float s_asc, s_desc, s_per_em;   /* font units; 1 / units per em */

static void face_load(void)
{
    static unsigned char *buf;
    FILE *f = fopen(FONT_REGULAR, "rb");
    long n;
    int a, d, g;
    if (!f) {
        printf("no font at %s\n", FONT_REGULAR);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n || !stbtt_InitFont(&s_face, buf, 0)) {
        printf("cannot read %s\n", FONT_REGULAR);
        exit(1);
    }
    fclose(f);
    stbtt_GetFontVMetrics(&s_face, &a, &d, &g);
    s_asc = (float)a;
    s_desc = (float)d;
    s_per_em = stbtt_ScaleForMappingEmToPixels(&s_face, 1.0f);
}

/* nv2a_ovl_role_font's line box and nv2a_ovl_text_baseline's offset. */
static float role_box(int role, float s)
{
    return (s_asc - s_desc) * s_per_em * (float)nv2a_ovl_role_em(role, s);
}

static int role_lh(int role, float s)
{
    return nv2a_ovl_line_box(nv2a_ovl_role_tok[role].lh_u, nv2a_ovl_unit(s), role_box(role, s));
}

static int role_bl(int role, float s)
{
    float k = s_per_em * (float)nv2a_ovl_role_em(role, s);
    return nv2a_ovl_baseline_off(role_lh(role, s), s_asc * k, s_desc * k);
}

/* A string's advance at a role's em, as the atlas's xadvance sums it. */
static int text_w(int role, float s, const char *str)
{
    float k = s_per_em * (float)nv2a_ovl_role_em(role, s), x = 0;
    for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&s_face, *p, &adv, &lsb);
        x += (float)adv * k;
    }
    return (int)(x + 0.999f);
}

/* c and an ellipsis (U+2026, which text_w's bytes cannot spell) in the
 * body face: the least a cut label or value shows. */
static int cut_w(float s, const char *c)
{
    float k = s_per_em * (float)nv2a_ovl_role_em(OVL_ROLE_BODY, s);
    int adv, lsb;
    stbtt_GetCodepointHMetrics(&s_face, 0x2026, &adv, &lsb);
    return text_w(OVL_ROLE_BODY, s, c) + (int)((float)adv * k + 0.999f);
}

/* A pad glyph in a small line: the line less its insets (D2.12). */
static int glyph_w(float s)
{
    return role_lh(OVL_ROLE_SMALL, s) - 2 * nv2a_ovl_glyph_inset(nv2a_ovl_unit(s));
}

/* "Ⓐ Toggle": n glyphs, a space after each, then the word. */
static int pair_w(float s, int glyphs, const char *word)
{
    return glyphs * (glyph_w(s) + text_w(OVL_ROLE_SMALL, s, " ")) + text_w(OVL_ROLE_SMALL, s, word);
}

/* ---- boxes ---- */

static int within(struct menu_rect in, struct menu_rect out)
{
    return in.x >= out.x && in.y >= out.y && in.x + in.w <= out.x + out.w
        && in.y + in.h <= out.y + out.h;
}

static int overlap(struct menu_rect a, struct menu_rect b)
{
    return a.w > 0 && b.w > 0 && a.h > 0 && b.h > 0 && a.x < b.x + b.w && b.x < a.x + a.w
        && a.y < b.y + b.h && b.y < a.y + a.h;
}

static struct menu_rect clip(struct menu_rect a, struct menu_rect b)
{
    int x0 = a.x > b.x ? a.x : b.x, y0 = a.y > b.y ? a.y : b.y;
    int x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    int y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    struct menu_rect r = {x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0};
    return r;
}

/* ---- the inputs ---- */

/* nv2a_ovl_ui_scale: the base (the output height's, or a display floor
 * over it: the Deck's 4/3) times ui, held to 0.5-3. */
static float scale_of(float base, float ui)
{
    float s = base * ui;
    return s < 0.5f ? 0.5f : s > 3.0f ? 3.0f : s;
}

#define NROW 40
#define NSEC 12
static unsigned char s_kind[NROW], s_lines[NROW];
static int s_vw[NROW], s_lead[NROW];

/* A page as the menu builds one: a header, then every kind, a paragraph
 * of three lines among them; under inline hints a row's help takes one or
 * two lines. */
static void rows_of(float s, int hints)
{
    static const unsigned char k_cycle[5] = {MENU_ROW_PLAIN, MENU_ROW_TOGGLE, MENU_ROW_RANGE,
                                             MENU_ROW_CHOICE, MENU_ROW_PLAIN};
    for (int i = 0; i < NROW; i++) {
        s_kind[i] = i == 0 || i == 20 ? MENU_ROW_HEADER : i == 7 ? MENU_ROW_PARA : k_cycle[i % 5];
        s_vw[i] = text_w(OVL_ROLE_BODY, s, i % 2 ? "nearest" : "1.5");
        s_lead[i] = text_w(OVL_ROLE_BODY, s, "Scaling filter") + 2 * nv2a_ovl_unit(s);
        s_lines[i] = s_kind[i] == MENU_ROW_PARA ? 3
                   : hints == MENU_HINTS_INLINE && s_kind[i] != MENU_ROW_HEADER ? (unsigned char)(1 + i % 2)
                                                                                : 0;
    }
}

static const char *const k_hint_word[4] = {"Toggle", "Sections", "Default", "Section"};
static const int k_hint_glyphs[4] = {1, 1, 1, 2};

static void input(struct menu_layout_in *in, int w, int h, float base, float ui, int size,
                  int hints, int focus)
{
    float s = scale_of(base, ui);
    memset(in, 0, sizeof *in);
    in->w = w;
    in->h = h;
    in->s = s;
    /* nv2a_ovl_ui_base: the height's own, without a floor. */
    in->base = (float)h / 1080.0f;
    in->base = in->base < 0.5f ? 0.5f : in->base > 3.0f ? 3.0f : in->base;
    in->size = size;
    in->hints = hints;
    in->rail_focus = focus;
    for (int r = 0; r < MENU_ROLES; r++) {
        in->lh[r] = role_lh(r, s);
        in->bl[r] = role_bl(r, s);
    }
    in->label_w = text_w(OVL_ROLE_BODY, s, "Recordings");
    in->nsec = NSEC;
    in->sec_sel = 5;
    rows_of(s, hints);
    in->nrow = NROW;
    in->sel = 3;
    in->first_sel = -1;
    in->row_kind = s_kind;
    in->row_value_w = s_vw;
    in->row_lead_w = s_lead;
    in->row_lines = s_lines;
    in->nhint = 4;
    for (int i = 0; i < 4; i++)
        in->hint_w[i] = pair_w(s, k_hint_glyphs[i], k_hint_word[i]);
    in->cancel_w = pair_w(s, 1, "Cancel");
    in->save_w = pair_w(s, 1, "Save");
    in->cancel_bare_w = text_w(OVL_ROLE_SMALL, s, "Cancel");
    in->save_bare_w = text_w(OVL_ROLE_SMALL, s, "Save");
    in->summary_w = text_w(OVL_ROLE_SMALL, s, "3 unsaved");
    in->cue_w = text_w(OVL_ROLE_SMALL, s, "... ") + glyph_w(s);
}

/* ---- the invariants every layout holds ---- */

#define ON_U(v) CHECK((v) % u == 0)
#define ON_Y(r) CHECK(((r).y - P.y) % u == 0 && (r).h % u == 0)

static void grid(const struct menu_layout_in *in, const struct menu_layout *l)
{
    struct menu_rect P = l->panel;
    int u = l->u;
    CHECK(u == nv2a_ovl_unit(in->s) && u >= 1);
    CHECK(l->pad == 4 * u && l->gap == 2 * u && l->rgap == u && l->ctrl_h == 10 * u);
    CHECK(l->rowh == 6 * u + l->lh[MENU_ROLE_BODY]);
    /* The focus ring (D6): max(2, u), never under 2 px. */
    CHECK(l->ring == (u > 2 ? u : 2) && l->ring >= 2);
    for (int r = 0; r < MENU_ROLES; r++)
        ON_U(l->lh[r]);
    CHECK(P.h % u == 0);
    ON_Y(l->header);
    ON_Y(l->footer);
    ON_Y(l->viewport);
    ON_Y(l->crumb);
    CHECK(l->header.h == (l->tight ? 12 : 16) * u && l->footer.h == (l->tight ? 12 : 16) * u);
    ON_U(l->bar.w);
    ON_Y(l->bar);
    for (int b = 0; b < MENU_HB_COUNT; b++)
        if (l->hbtn[b].w) {
            ON_Y(l->hbtn[b]);
            ON_U(l->hbtn[b].w);
        }
    for (int b = 0; b < MENU_FB_COUNT; b++) {
        ON_Y(l->fbtn[b]);
        if (!l->foot_shrunk)
            ON_U(l->fbtn[b].w);
    }
    for (int i = 0; i < l->nsec; i++) {
        if (!l->sec[i].h)
            continue;
        ON_Y(l->sec[i]);
        ON_Y(l->sec_icon[i]);
        ON_U(l->sec_icon[i].w);
        CHECK(l->sec_icon[i].w == 6 * u && l->sec_icon[i].h == 6 * u);
    }
    if (l->detail.h) {
        ON_Y(l->detail);
        ON_Y(l->detail_text);
        if (l->detail_col)
            ON_U(l->detail.w);
    }
    if (l->scrollbar) {
        ON_Y(l->sb_track);
        CHECK(l->sb_track.w == 2 * u);
    }
    for (int i = 0; i < l->nvrow; i++) {
        const struct menu_layout_row *vr = &l->row[i];
        ON_Y(vr->r);
        ON_Y(vr->line);
        if (vr->hint.h)
            ON_Y(vr->hint);
        if (vr->text.h)
            ON_Y(vr->text);
        if (vr->pill.w) {
            ON_Y(vr->pill);
            CHECK(vr->pill.w == 11 * u && vr->pill.h == 6 * u);
        }
        if (vr->track.w) {
            ON_Y(vr->track);
            ON_U(vr->track.w);
            CHECK(vr->track.w >= MENU_TRACK_MIN_U * u && vr->track.w <= 40 * u
                  && vr->track.h == u);
        }
        if (vr->next.w) {
            ON_Y(vr->next);
            ON_Y(vr->prev);
            CHECK(vr->next.w == 6 * u && vr->prev.w == 6 * u);
        }
    }
}

/* Deck runs: at ui 2 on the 4:3 surface a range's value,
 * track and knob sat across "Render scale" and a pill on "scale 2+". On
 * every row: the label's room ends 2u before any control, the track
 * narrows for the label before the label gives way, and the line boxes
 * (main line, hint, paragraph text) and the baseline sit inside the row. */
static void labels(const struct menu_layout_in *in, const struct menu_layout *l)
{
    int u = l->u;
    for (int i = 0; i < l->nvrow; i++) {
        const struct menu_layout_row *vr = &l->row[i];
        const struct menu_rect c[5] = { vr->value, vr->track, vr->pill, vr->prev, vr->next };
        int kind = in->row_kind ? in->row_kind[vr->index] : MENU_ROW_PLAIN;
        int lead = in->row_lead_w ? in->row_lead_w[vr->index] : 0;
        CHECK(within(vr->line, vr->r));
        CHECK(vr->base > vr->line.y && vr->base <= vr->line.y + vr->line.h
              || kind == MENU_ROW_PARA_MORE);
        if (vr->hint.h)
            CHECK(within(vr->hint, vr->r));
        if (vr->text.h)
            CHECK(within(vr->text, vr->r));
        CHECK(vr->label.w >= 0 && vr->label.x == vr->line.x && vr->label.y == vr->line.y
              && vr->label.h == vr->line.h);
        CHECK(vr->label.x + vr->label.w <= vr->line.x + vr->line.w);
        for (int k = 0; k < 5; k++) {
            CHECK(!overlap(vr->label, c[k]));
            if (c[k].w > 0 && vr->label.w > 0)
                CHECK(vr->label.x + vr->label.w + 2 * u <= c[k].x);
        }
        /* The whole lead shows while the track can narrow for it. */
        if (kind == MENU_ROW_RANGE && vr->track.w > MENU_TRACK_MIN_U * u)
            CHECK(vr->label.w + 2 * u >= lead || vr->value.x <= vr->line.x);
        /* And narrows only for it: at 40u the lead would not have fit. */
        if (kind == MENU_ROW_RANGE && vr->track.w < 40 * u)
            CHECK(vr->track.x + vr->track.w - 40 * u - 3 * u
                      - (in->row_value_w ? in->row_value_w[vr->index] : 0) - vr->line.x < lead);
    }
}

/* D1: nothing covers a row but a modal. The pane, the rail, the header and
 * the footer stay off the viewport, and every row stays in it (a clipped
 * one is drawn clipped to it). */
static void d1(const struct menu_layout_in *in, const struct menu_layout *l)
{
    struct menu_rect P = l->panel;
    CHECK(within(P, l->place));
    CHECK(within(l->header, P) && within(l->footer, P) && within(l->bar, P));
    CHECK(within(l->viewport, l->content) && within(l->content, P));
    CHECK(!overlap(l->viewport, l->detail) && !overlap(l->viewport, l->bar));
    CHECK(!overlap(l->viewport, l->header) && !overlap(l->viewport, l->footer));
    CHECK(!overlap(l->bar, l->content) && !overlap(l->header, l->footer));
    CHECK(l->viewport.h > 0 && l->viewport.w > 0);
    if (in->hints == MENU_HINTS_DETAIL) {
        CHECK(l->detail.h > 0 && l->detail_lines >= 1);
        CHECK(within(l->detail, l->content));
        CHECK(within(l->detail_text, l->detail) && within(l->detail_cue, l->detail_text));
        CHECK(l->detail_text.h == l->detail_lines * l->lh[MENU_ROLE_SMALL]);
        CHECK(l->detail.h == 6 * l->u + l->detail_lines * l->lh[MENU_ROLE_SMALL] || l->detail_col);
    } else {
        CHECK(l->detail.h == 0 && l->detail.w == 0);
    }
    for (int i = 0; i < l->nvrow; i++) {
        const struct menu_layout_row *vr = &l->row[i];
        struct menu_rect seen = clip(vr->r, l->viewport);
        CHECK(vr->clipped ? seen.h > 0 && seen.h < vr->r.h : within(vr->r, l->viewport));
        CHECK(!overlap(seen, l->detail) && !overlap(seen, l->bar));
        if (i)
            CHECK(vr->r.y == l->row[i - 1].r.y + l->row[i - 1].r.h + l->rgap);
        CHECK(!vr->clipped || i == l->nvrow - 1);
    }
    for (int b = 0; b < MENU_HB_COUNT; b++) {
        CHECK(!l->hbtn[b].w || within(l->hbtn[b], l->header));
        CHECK(!overlap(l->hbtn[b], l->crumb));
    }
    CHECK(!l->narrow || !l->hbtn[MENU_HB_SIZE].w);
    for (int b = 0; b < MENU_FB_COUNT; b++) {
        CHECK(within(l->fbtn[b], l->footer));
        CHECK(l->fbtn[b].x >= P.x + l->pad && l->fbtn[b].x + l->fbtn[b].w <= P.x + P.w - l->pad);
        CHECK(!overlap(l->summary, l->fbtn[b]) && !overlap(l->hints, l->fbtn[b]));
    }
    CHECK(!overlap(l->fbtn[0], l->fbtn[1]) && !overlap(l->hints, l->summary));
    for (int i = 0; i < l->nhint; i++)
        CHECK(within(l->hint[i], l->hints));
}

/* D2: one baseline per row, every run on it inside the row; the glyph box
 * inside its line at every role; a paragraph 2u, a caption line and 1u,
 * its lines, 2u (5u + n·7u + 4u at 1080). */
static void lines(const struct menu_layout_in *in, const struct menu_layout *l)
{
    float s = in->s;
    int u = l->u;
    for (int r = 0; r < MENU_ROLES; r++) {
        float k = s_per_em * (float)nv2a_ovl_role_em(r, s);
        int top = l->base[r] - (int)(s_asc * k + 0.5f), bot = l->base[r] - (int)(s_desc * k - 0.5f);
        CHECK(role_box(r, s) <= (float)l->lh[r]);
        CHECK(top >= 0 && bot <= l->lh[r]);
        CHECK(l->lh[r] - 2 * nv2a_ovl_glyph_inset(u) >= 1);
    }
    for (int i = 0; i < l->nvrow; i++) {
        const struct menu_layout_row *vr = &l->row[i];
        int k = in->row_kind[vr->index], n = in->row_lines[vr->index];
        if (k == MENU_ROW_HEADER) {
            CHECK(vr->r.h == 4 * u + l->lh[MENU_ROLE_HEADER] + u);
            CHECK(vr->base == vr->line.y + l->base[MENU_ROLE_HEADER]);
            continue;
        }
        if (k == MENU_ROW_PARA) {
            CHECK(vr->r.h == 2 * u + l->lh[MENU_ROLE_CAPTION] + u + n * l->lh[MENU_ROLE_PARA] + 2 * u);
            if (l->lh[MENU_ROLE_CAPTION] == 4 * u && l->lh[MENU_ROLE_PARA] == 7 * u)
                CHECK(vr->r.h == 5 * u + n * 7 * u + 4 * u);
            CHECK(vr->text.h == n * l->lh[MENU_ROLE_PARA] && within(vr->text, vr->r));
            continue;
        }
        if (k == MENU_ROW_PARA_MORE) {
            CHECK(vr->r.h == n * l->lh[MENU_ROLE_PARA] + 2 * u);
            CHECK(vr->text.y == vr->r.y && vr->text.h == n * l->lh[MENU_ROLE_PARA]);
            continue;
        }
        CHECK(vr->line.y == vr->r.y + 3 * u && vr->line.h == l->lh[MENU_ROLE_BODY]);
        CHECK(vr->base == vr->line.y + l->base[MENU_ROLE_BODY]);
        /* The small runs after a label (its class, a note) take the row's
         * baseline: their line lands inside the row. */
        {
            int st = vr->base - l->base[MENU_ROLE_SMALL];
            CHECK(st >= vr->r.y && st + l->lh[MENU_ROLE_SMALL] <= vr->r.y + vr->r.h);
        }
        if (vr->value.w)
            CHECK(vr->value.y == vr->line.y && vr->value.h == vr->line.h);
        if (in->hints == MENU_HINTS_INLINE && n) {
            CHECK(vr->hint.y == vr->line.y + vr->line.h + u);
            CHECK(vr->hint.h == n * l->lh[MENU_ROLE_SMALL]);
            CHECK(vr->r.h == l->rowh + u + n * l->lh[MENU_ROLE_SMALL]);
        } else {
            CHECK(vr->r.h == l->rowh && vr->hint.h == 0);
        }
        /* A control centres on the main line on whole units. */
        if (vr->pill.w)
            CHECK(within(vr->pill, vr->r));
        if (vr->next.w)
            CHECK(vr->prev.x + vr->prev.w <= vr->value.x && vr->value.x + vr->value.w <= vr->next.x);
    }
}

/* Every target hits back to itself. */
static void hits(const struct menu_layout *l)
{
    struct menu_hit h;
    for (int i = 0; i < l->nvrow; i++) {
        const struct menu_layout_row *vr = &l->row[i];
        if (vr->clipped)
            continue;
        h = menu_hit(l, vr->r.x + vr->r.w / 3, vr->r.y + vr->r.h / 2);
        CHECK(h.region == MENU_HIT_ROW && h.index == vr->index);
        if (vr->pill.w) {
            h = menu_hit(l, vr->pill.x + vr->pill.w / 2, vr->pill.y + vr->pill.h / 2);
            CHECK(h.part == MENU_PART_PILL);
        }
        if (vr->next.w) {
            h = menu_hit(l, vr->next.x + vr->next.w / 2, vr->next.y + vr->next.h / 2);
            CHECK(h.part == MENU_PART_NEXT && h.index == vr->index);
            h = menu_hit(l, vr->prev.x + vr->prev.w / 2, vr->prev.y + vr->prev.h / 2);
            CHECK(h.part == MENU_PART_PREV && h.index == vr->index);
            /* The arrows' and the value's columns span the row: a click
             * over "<" in the row's top or bottom margin, or on the hint
             * under it, steps back, never forward (no part is OK). */
            for (int e = 0; e < 2; e++) {
                int y = e ? vr->r.y + vr->r.h - 1 : vr->r.y;
                h = menu_hit(l, vr->prev.x + vr->prev.w / 2, y);
                CHECK(h.part == MENU_PART_PREV && h.index == vr->index);
                h = menu_hit(l, vr->next.x + vr->next.w / 2, y);
                CHECK(h.part == MENU_PART_NEXT && h.index == vr->index);
                if (vr->value.w > 0) {
                    h = menu_hit(l, vr->value.x + vr->value.w / 2, y);
                    CHECK(h.part == MENU_PART_VALUE && h.index == vr->index);
                }
            }
        }
        if (vr->track.w) {
            for (int e = 0; e < 2; e++) {
                h = menu_hit(l, vr->track.x + vr->track.w / 2, e ? vr->r.y + vr->r.h - 1 : vr->r.y);
                CHECK(h.part == MENU_PART_TRACK && h.index == vr->index);
            }
        }
    }
    for (int i = 0; i < l->nsec; i++) {
        if (!l->sec[i].h)
            continue;
        h = menu_hit(l, l->sec[i].x + l->sec[i].w / 2, l->sec[i].y + l->sec[i].h / 2);
        CHECK(h.region == MENU_HIT_TOOLBAR && h.index == i);
    }
    for (int b = 0; b < MENU_HB_COUNT; b++) {
        if (!l->hbtn[b].w)
            continue;
        h = menu_hit(l, l->hbtn[b].x + l->hbtn[b].w / 2, l->hbtn[b].y + l->hbtn[b].h / 2);
        CHECK(h.region == MENU_HIT_HEADER && h.index == b);
    }
    for (int b = 0; b < MENU_FB_COUNT; b++) {
        if (!l->fbtn[b].w)
            continue;
        h = menu_hit(l, l->fbtn[b].x + l->fbtn[b].w / 2, l->fbtn[b].y + l->fbtn[b].h / 2);
        CHECK(h.region == MENU_HIT_FOOTER && h.index == b);
    }
    if (l->detail.h) {
        h = menu_hit(l, l->detail.x + l->detail.w / 2, l->detail.y + l->detail.h / 2);
        CHECK(h.region == MENU_HIT_DETAIL);
    }
    if (l->scrollbar) {
        h = menu_hit(l, l->sb_thumb.x + 1, l->sb_thumb.y + l->sb_thumb.h / 2);
        CHECK(h.region == MENU_HIT_SCROLL && h.part == MENU_PART_THUMB);
    }
    h = menu_hit(l, l->place.w + 5, 5);
    CHECK(h.region == MENU_HIT_NONE);
}

/* A paragraph taller than the viewport (an About at ui 2 on the Deck) is
 * cut by menu_layout_para_fit into a PARA row and PARA_MORE rows, as the
 * menu builds it: every row of it fits the viewport and shows whole at
 * some scroll, so every line can be read. */
static void para_reach(int w, int h, float base, float ui, int size, int hints, int total)
{
    static struct menu_layout l0, l;
    struct menu_layout_in in;
    int n = 0, first, last, sum = 0, seen[NROW] = {0};
    snprintf(g_what, sizeof g_what, "para %d lines %dx%d base %.3f ui %.2f %s hints %d", total,
             w, h, base, ui, size ? "expanded" : "compact", hints);
    input(&in, w, h, base, ui, size, hints, 0);
    in.nrow = 0;
    menu_layout_compute(&in, &l0);
    s_kind[n] = MENU_ROW_HEADER, s_lines[n++] = 0;
    first = n;
    for (int left = total, more = 0; left > 0 && n < NROW - 2; more = 1) {
        int fit = menu_layout_para_fit(&l0, more), k = left < fit ? left : fit;
        CHECK(fit >= 1);
        s_kind[n] = more ? MENU_ROW_PARA_MORE : MENU_ROW_PARA;
        s_lines[n++] = (unsigned char)k;
        sum += k;
        left -= k;
    }
    last = n - 1;
    CHECK(sum == total);
    s_kind[n] = MENU_ROW_TOGGLE, s_lines[n++] = 0;
    s_kind[n] = MENU_ROW_TOGGLE, s_lines[n++] = 0;
    in.nrow = n;
    in.sel = n - 1;
    in.free_scroll = 1;
    in.scroll = 0;
    menu_layout_compute(&in, &l);
    CHECK(l.viewport.h == l0.viewport.h);
    for (int sc = 0; sc <= l.max_scroll; sc++) {
        in.scroll = sc;
        menu_layout_compute(&in, &l);
        lines(&in, &l);
        for (int i = 0; i < l.nvrow; i++) {
            const struct menu_layout_row *vr = &l.row[i];
            if (vr->index >= first && vr->index <= last && !vr->clipped
                && within(vr->text, l.viewport))
                seen[vr->index] = 1;
        }
    }
    for (int i = first; i <= last; i++)
        CHECK(seen[i]);
}

/* The wrapped Mods help fix, ported to the role table: the Mods
 * page's wrapped text (a mod's About) steps by the para role's line
 * height, the same at every ui_scale, well under a row's pitch, never a
 * row apart; it has no hint line; a one-line text (Author, State) is a
 * caption and one line; the rows after it keep their pitch; and with the
 * last row selected the page scrolls to the viewport's foot and stops
 * there. */
static void mods_wrap(int w, int h, float base, float ui, int size, int hints)
{
    static struct menu_layout l0, l;
    struct menu_layout_in in;
    int n = 0, about, about_end;
    snprintf(g_what, sizeof g_what, "mods wrap %dx%d base %.3f ui %.2f %s hints %d", w, h, base,
             ui, size ? "expanded" : "compact", hints);
    input(&in, w, h, base, ui, size, hints, 0);
    in.nrow = 0;
    menu_layout_compute(&in, &l0);
    /* A header, Author (one line), About (five lines, cut as the menu
     * cuts it), State (one line), then the mod's toggles. */
    s_kind[n] = MENU_ROW_HEADER, s_lines[n++] = 0;
    s_kind[n] = MENU_ROW_PARA, s_lines[n++] = 1;
    about = n;
    for (int left = 5, more = 0; left > 0; more = 1) {
        int fit = menu_layout_para_fit(&l0, more), k = left < fit ? left : fit;
        s_kind[n] = more ? MENU_ROW_PARA_MORE : MENU_ROW_PARA;
        s_lines[n++] = (unsigned char)k;
        left -= k;
    }
    about_end = n;
    s_kind[n] = MENU_ROW_PARA, s_lines[n++] = 1;
    while (n < 16)
        s_kind[n] = MENU_ROW_TOGGLE, s_lines[n++] = hints == MENU_HINTS_INLINE ? 1 : 0;
    in.nrow = n;
    in.sel = about_end + 1;
    in.first_sel = about_end + 1;
    menu_layout_compute(&in, &l);
    /* One line height, the role table's, at every scale: a unit over the
     * body's at most (7u against 6u, both grown alike by one face), never
     * near a row's pitch. */
    CHECK(l.lh[MENU_ROLE_PARA] == role_lh(MENU_ROLE_PARA, in.s));
    CHECK(l.lh[MENU_ROLE_PARA] <= l.lh[MENU_ROLE_BODY] + l.u);
    lines(&in, &l);
    hits(&l);
    for (int i = 0; i < l.nvrow; i++) {
        const struct menu_layout_row *vr = &l.row[i];
        int k = s_kind[vr->index];
        if (k == MENU_ROW_PARA || k == MENU_ROW_PARA_MORE)
            CHECK(vr->hint.h == 0 && vr->text.h == s_lines[vr->index] * l.lh[MENU_ROLE_PARA]);
        if (vr->index == 1)
            CHECK(vr->text.h == l.lh[MENU_ROLE_PARA]);
        if (vr->index >= about && vr->index < about_end && s_lines[vr->index] > 1)
            CHECK(vr->text.h < s_lines[vr->index] * (l.rowh + l.rgap));
        if (i > 0 && !vr->clipped)
            CHECK(vr->r.y == l.row[i - 1].r.y + l.row[i - 1].r.h + l.rgap);
    }
    /* The last row selected: scrolled to the foot, which it reaches whole. */
    in.sel = n - 1;
    in.first_sel = -1;
    menu_layout_compute(&in, &l);
    CHECK(l.scroll == l.max_scroll);
    CHECK(l.nvrow > 0 && l.row[l.nvrow - 1].index == n - 1 && !l.row[l.nvrow - 1].clipped);
    if (l.scrollbar)
        CHECK(l.max_scroll > 0 && l.sb_thumb.y + l.sb_thumb.h == l.sb_track.y + l.sb_track.h);
    /* A scroll past the end stops at the same place. */
    in.sel = 0;
    in.scroll = n;
    in.free_scroll = 1;
    menu_layout_compute(&in, &l);
    CHECK(l.scroll == l.max_scroll);
}

/* menu_layout_para_fit is the most lines a PARA (or PARA_MORE) row of
 * them fits the viewport with: one more does not fit. Its floor of 1 is
 * never what it says on a supported output and scale, where a 1-line row
 * fits: below them it is a row drawn cut, not a stall. */
static void para_fit_pin(int w, int h, float base, float ui, int size, int hints)
{
    static struct menu_layout l0, l;
    struct menu_layout_in in;
    snprintf(g_what, sizeof g_what, "para fit %dx%d base %.3f ui %.2f %s hints %d", w, h, base, ui,
             size ? "expanded" : "compact", hints);
    input(&in, w, h, base, ui, size, hints, 0);
    in.nrow = 0;
    menu_layout_compute(&in, &l0);
    for (int more = 0; more < 2; more++) {
        int fit = menu_layout_para_fit(&l0, more);
        for (int k = 1; k <= fit + 1; k++) {
            s_kind[0] = more ? MENU_ROW_PARA_MORE : MENU_ROW_PARA;
            s_lines[0] = (unsigned char)k;
            in.nrow = 1;
            in.sel = 0;
            in.scroll = 0;
            menu_layout_compute(&in, &l);
            CHECK(l.nvrow == 1);
            if (k <= fit)
                CHECK(l.row[0].r.h <= l.viewport.h && !l.row[0].clipped);
            else
                CHECK(l.row[0].r.h > l.viewport.h);
        }
    }
}

/* D3's focusable rows: with the page's first focusable row selected the
 * rows above it show from the top, however far the scroll was; when that
 * row cannot be seen whole from the top, the scroll goes only as far as
 * it needs. */
static void first_sel_top(void)
{
    static struct menu_layout l;
    struct menu_layout_in in;
    snprintf(g_what, sizeof g_what, "first focusable row");
    input(&in, 1280, 800, 4.0f / 3.0f, 2.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
    for (int i = 0; i < NROW; i++)
        s_kind[i] = MENU_ROW_TOGGLE, s_lines[i] = 0;
    s_kind[0] = MENU_ROW_HEADER;
    s_kind[1] = MENU_ROW_PARA, s_lines[1] = 1;
    in.nrow = 6;
    in.first_sel = 2;
    in.sel = 2;
    in.scroll = 2;
    menu_layout_compute(&in, &l);
    /* The worked case's 27u viewport: the scroll is the least of 0, 1, 2
     * from which rows up to Enabled fit, the selected row winning. */
    {
        int h[3], want, seen = 0;
        h[0] = 4 * l.u + l.lh[MENU_ROLE_HEADER] + l.u;
        h[1] = 2 * l.u + l.lh[MENU_ROLE_CAPTION] + l.u + l.lh[MENU_ROLE_PARA] + 2 * l.u;
        h[2] = l.rowh;
        want = h[0] + h[1] + h[2] + 2 * l.rgap <= l.viewport.h ? 0
             : h[1] + h[2] + l.rgap <= l.viewport.h ? 1 : 2;
        printf("first focusable row, Deck ui 2: viewport %d, rows %d %d %d, scroll %d\n",
               l.viewport.h, h[0], h[1], h[2], l.scroll);
        CHECK(l.scroll == want);
        for (int i = 0; i < l.nvrow; i++)
            seen |= l.row[i].index == 2 && !l.row[i].clipped;
        CHECK(seen);
    }
    /* At 1080 all three fit: the scroll is the top. */
    input(&in, 1920, 1080, 1.0f, 1.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
    in.nrow = NROW;     /* more than the viewport: the scroll is free to stay */
    in.first_sel = 2;
    in.sel = 2;
    in.scroll = 2;
    menu_layout_compute(&in, &l);
    CHECK(l.scroll == 0);
    /* Any other row keeps the follow-scroll: the scroll given stands. */
    in.first_sel = 1;
    menu_layout_compute(&in, &l);
    CHECK(l.scroll == 2);
}


/* ---- the pad's moves in the content (D6, D7) ---- */

static unsigned char s_focus[NROW];

/* Row i whole in l's view. */
static int in_view_t(const struct menu_layout *l, int i)
{
    for (int k = 0; k < l->nvrow; k++)
        if (l->row[k].index == i)
            return !l->row[k].clipped;
    return 0;
}

/* Each row's focus from its kind: headers, paragraphs and the plain info
 * rows (k_info) take none. */
static void focus_of(int n, const unsigned char *info)
{
    for (int i = 0; i < n; i++)
        s_focus[i] = s_kind[i] != MENU_ROW_HEADER && s_kind[i] != MENU_ROW_PARA
                     && s_kind[i] != MENU_ROW_PARA_MORE && !(info && info[i]);
}

/* l (from in) with the move applied as the menu applies it: the scroll
 * the move names, which a select's row then holds in view; a scroll's is
 * a free one. */
static void apply(struct menu_layout_in *in, struct menu_layout *l, struct menu_move m)
{
    if (m.kind == MENU_MOVE_SELECT)
        in->sel = m.sel;
    in->scroll = m.scroll;
    in->free_scroll = m.kind == MENU_MOVE_SCROLL;
    menu_layout_compute(in, l);
    in->scroll = l->scroll;
}

/* Review of P2: a focusable row taller than the view (a long inline hint
 * at ui 2 on the Deck) is never whole; Down from it at the view's top
 * still moves on, and Up from it goes back. */
static void tall_row(void)
{
    static struct menu_layout l, at;
    struct menu_layout_in in;
    struct menu_move m;
    snprintf(g_what, sizeof g_what, "tall focusable row");
    /* The Deck's 4:3 at ui 2, its height cut until the hint row no longer
     * fits (a short window): the row the layout cannot show whole. */
    for (int h = 800; h >= 300; h -= 20) {
        input(&in, 1280, h, 4.0f / 3.0f, 2.0f, MENU_SIZE_COMPACT, MENU_HINTS_INLINE, 0);
        for (int i = 0; i < 4; i++)
            s_kind[i] = MENU_ROW_TOGGLE, s_lines[i] = 0;
        s_lines[1] = 60;
        in.nrow = 4;
        focus_of(4, NULL);
        in.sel = 1;
        in.scroll = 1;
        menu_layout_compute(&in, &l);
        if (!in_view_t(&l, 1))
            break;
    }
    CHECK(l.scroll == 1 && !in_view_t(&l, 1));
    m = menu_layout_move(&in, &l, s_focus, -1, &at);
    CHECK(m.kind == MENU_MOVE_SELECT && m.sel == 0);
    /* Down: a scroll or the next row, never the same row again; within a
     * few presses the selection is on row 2. */
    for (int k = 0; k < 4 && in.sel == 1; k++) {
        m = menu_layout_move(&in, &l, s_focus, 1, &at);
        CHECK(!(m.kind == MENU_MOVE_SELECT && m.sel == 1));
        CHECK(m.kind == MENU_MOVE_SELECT || m.kind == MENU_MOVE_SCROLL);
        apply(&in, &l, m);
    }
    CHECK(in.sel == 2);
}

/* Up and Down skip what nothing selects; Up from the first focusable row
 * goes to the rail, Down from the last to the footer. 1080 holds the
 * whole page, so every move is a select. */
static void focus_skip(void)
{
    static struct menu_layout l, at;
    static const unsigned char info[NROW] = {[2] = 1, [3] = 1};
    struct menu_layout_in in;
    struct menu_move m;
    snprintf(g_what, sizeof g_what, "focus skip");
    input(&in, 1920, 1080, 1.0f, 1.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
    for (int i = 0; i < 8; i++)
        s_kind[i] = MENU_ROW_TOGGLE, s_lines[i] = 0;
    s_kind[0] = MENU_ROW_HEADER;
    s_kind[5] = MENU_ROW_PARA, s_lines[5] = 2;
    s_kind[6] = MENU_ROW_HEADER;
    in.nrow = 8;
    focus_of(8, info);
    in.sel = 1;
    menu_layout_compute(&in, &l);
    m = menu_layout_move(&in, &l, s_focus, 1, &at);
    CHECK(m.kind == MENU_MOVE_SELECT && m.sel == 4);
    apply(&in, &l, m);
    m = menu_layout_move(&in, &l, s_focus, 1, &at);
    CHECK(m.kind == MENU_MOVE_SELECT && m.sel == 7);
    apply(&in, &l, m);
    m = menu_layout_move(&in, &l, s_focus, 1, &at);
    CHECK(m.kind == MENU_MOVE_FOOTER);
    m = menu_layout_move(&in, &l, s_focus, -1, &at);
    CHECK(m.kind == MENU_MOVE_SELECT && m.sel == 4);
    apply(&in, &l, m);
    m = menu_layout_move(&in, &l, s_focus, -1, &at);
    CHECK(m.kind == MENU_MOVE_SELECT && m.sel == 1);
    apply(&in, &l, m);
    m = menu_layout_move(&in, &l, s_focus, -1, &at);
    CHECK(m.kind == MENU_MOVE_RAIL);
}

/* P2's carried P1 gap: at ui 2 on the Deck a mod's About above its
 * first setting is taller than the view, and the first setting selected
 * wins the view. Up reads it a row at a time, each row whole in turn, to
 * the top, then goes to the rail; Down reads back to the setting. A page
 * with no focusable row (the page item: Stats info, Debug) reads its
 * rows with Up and Down the same way, the rail and the footer past its
 * ends. */
static void about_reach(int w, int h, float base, float ui, int hints, int total, int item)
{
    static struct menu_layout l0, l, at;
    struct menu_layout_in in;
    int n = 0, first, seen[NROW] = {0}, rail = 0, foot = 0;
    snprintf(g_what, sizeof g_what, "about reach %dx%d ui %.2f hints %d, %d lines%s", w, h, ui,
             hints, total, item ? ", page item" : "");
    input(&in, w, h, base, ui, MENU_SIZE_COMPACT, hints, 0);
    in.nrow = 0;
    menu_layout_compute(&in, &l0);
    s_kind[n] = MENU_ROW_HEADER, s_lines[n++] = 0;
    s_kind[n] = MENU_ROW_PARA, s_lines[n++] = 1;
    for (int left = total, more = 0; left > 0 && n < NROW - 4; more = 1) {
        int fit = menu_layout_para_fit(&l0, more), k = left < fit ? left : fit;
        s_kind[n] = more ? MENU_ROW_PARA_MORE : MENU_ROW_PARA;
        s_lines[n++] = (unsigned char)k;
        left -= k;
    }
    s_kind[n] = MENU_ROW_PARA, s_lines[n++] = 1;
    first = n;
    for (int k = 0; k < 3; k++)
        s_kind[n] = item ? MENU_ROW_PLAIN : MENU_ROW_TOGGLE, s_lines[n++] = 0;
    in.nrow = n;
    {
        unsigned char info[NROW];
        for (int i = 0; i < n; i++)
            info[i] = item && s_kind[i] == MENU_ROW_PLAIN;
        focus_of(n, info);
    }
    /* The page opened on its first focusable row (or, with none, at the
     * top with the selection nowhere): the first row's scroll. */
    in.sel = item ? 0 : first;
    in.first_sel = item ? -1 : first;
    in.scroll = 0;
    menu_layout_compute(&in, &l);
    in.first_sel = -1;
    in.scroll = l.scroll;
    if (!item) {
        if (ui >= 2.0f && w == 1280)
            CHECK(l.scroll > 0);     /* the gap: the About's start is out of view */
        for (int step = 0; step < 4 * NROW && !rail; step++) {
            struct menu_move m;
            for (int k = 0; k < l.nvrow; k++)
                if (!l.row[k].clipped)
                    seen[l.row[k].index] = 1;
            m = menu_layout_move(&in, &l, s_focus, -1, &at);
            CHECK(m.kind == MENU_MOVE_SCROLL || m.kind == MENU_MOVE_RAIL);
            if (m.kind == MENU_MOVE_RAIL)
                rail = 1;
            else
                apply(&in, &l, m);
        }
        CHECK(rail && l.scroll == 0 && in.sel == first);
        for (int i = 0; i < first; i++)
            CHECK(seen[i]);
        /* Down reads back and lands on the first setting, no further (at
         * once when the rail took Up with it in view). */
        for (int k = 0; k < l.nvrow; k++)
            if (l.row[k].index == first && !l.row[k].clipped)
                return;
        for (int step = 0; step < 4 * NROW; step++) {
            struct menu_move m = menu_layout_move(&in, &l, s_focus, 1, &at);
            CHECK(m.kind == MENU_MOVE_SCROLL || m.kind == MENU_MOVE_SELECT);
            if (m.kind == MENU_MOVE_SELECT) {
                CHECK(m.sel == first);
                break;
            }
            CHECK(m.kind != MENU_MOVE_SCROLL || in.sel == first);
            apply(&in, &l, m);
        }
        return;
    }
    for (int step = 0; step < 4 * NROW && !foot; step++) {
        struct menu_move m;
        for (int k = 0; k < l.nvrow; k++)
            if (!l.row[k].clipped)
                seen[l.row[k].index] = 1;
        m = menu_layout_move(&in, &l, s_focus, 1, &at);
        CHECK(m.kind == MENU_MOVE_SCROLL || m.kind == MENU_MOVE_FOOTER);
        if (m.kind == MENU_MOVE_FOOTER)
            foot = 1;
        else
            apply(&in, &l, m);
    }
    CHECK(foot && l.scroll == l.max_scroll);
    for (int i = 0; i < n; i++)
        CHECK(seen[i]);
    for (int step = 0; step < 4 * NROW && !rail; step++) {
        struct menu_move m = menu_layout_move(&in, &l, s_focus, -1, &at);
        CHECK(m.kind == MENU_MOVE_SCROLL || m.kind == MENU_MOVE_RAIL);
        if (m.kind == MENU_MOVE_RAIL)
            rail = 1;
        else
            apply(&in, &l, m);
    }
    CHECK(rail && l.scroll == 0);
}

/* LT and RT (D7): a page of vis - 1 rows, the selection on the paged
 * view's first (LT) or last (RT) focusable row, whole in view; RT to the
 * end reaches the last focusable row, LT back the first. */
static void lt_rt(int w, int h, float base, float ui, int size, int hints)
{
    static struct menu_layout l, at;
    struct menu_layout_in in;
    int last = -1, firstf = -1;
    snprintf(g_what, sizeof g_what, "lt/rt %dx%d base %.3f ui %.2f %s hints %d", w, h, base, ui,
             size ? "expanded" : "compact", hints);
    input(&in, w, h, base, ui, size, hints, 0);
    focus_of(NROW, NULL);
    for (int i = 0; i < NROW; i++)
        if (s_focus[i]) {
            last = i;
            if (firstf < 0)
                firstf = i;
        }
    in.sel = firstf;
    in.scroll = 0;
    menu_layout_compute(&in, &l);
    for (int d = 1; d >= -1; d -= 2) {
        int guard = 0;
        for (;;) {
            int was = l.scroll, want = menu_layout_page_scroll(&l, d);
            struct menu_move m = menu_layout_page(&in, &l, s_focus, d, &at);
            int step = l.vis > 1 ? l.vis - 1 : 1;
            CHECK(want == (d > 0 ? (was + step > l.max_scroll ? l.max_scroll : was + step)
                                 : (was - step < 0 ? 0 : was - step)));
            CHECK(m.scroll == at.scroll && m.scroll == want);
            CHECK(m.kind == MENU_MOVE_SELECT || m.kind == MENU_MOVE_SCROLL);
            if (m.kind == MENU_MOVE_SCROLL) {
                /* Only a view with no focusable row whole in it (a header
                 * and a paragraph at ui 2 on the Deck): the rows page on,
                 * the selection held. */
                for (int k = 0; k < at.nvrow; k++)
                    CHECK(at.row[k].clipped || !s_focus[at.row[k].index]);
                apply(&in, &l, m);
                if (was == l.scroll || ++guard > NROW)
                    break;
                continue;
            }
            CHECK(s_focus[m.sel]);
            {
                int whole = 0;
                for (int k = 0; k < at.nvrow; k++)
                    if (at.row[k].index == m.sel)
                        whole = !at.row[k].clipped;
                CHECK(whole);
                /* No focusable row past it in the paged view. */
                for (int k = 0; k < at.nvrow; k++)
                    if (!at.row[k].clipped && s_focus[at.row[k].index])
                        CHECK(d > 0 ? at.row[k].index <= m.sel : at.row[k].index >= m.sel);
            }
            apply(&in, &l, m);
            CHECK(in.sel == m.sel && l.scroll == m.scroll);
            if (was == l.scroll || ++guard > NROW)
                break;
        }
        CHECK(in.sel == (d > 0 ? last : firstf));
    }
}

/* The scrollbar's thumb drags (D7): its top at the track's top is scroll
 * 0, at the room's end the last scroll, and the scroll never falls as the
 * thumb goes down. */
static void thumb(int w, int h, float base, float ui)
{
    static struct menu_layout l;
    struct menu_layout_in in;
    int prev = 0;
    snprintf(g_what, sizeof g_what, "thumb %dx%d ui %.2f", w, h, ui);
    input(&in, w, h, base, ui, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
    menu_layout_compute(&in, &l);
    CHECK(l.scrollbar && l.max_scroll > 0);
    if (!l.scrollbar)
        return;
    CHECK(menu_layout_thumb_scroll(&l, l.sb_track.y) == 0);
    CHECK(menu_layout_thumb_scroll(&l, l.sb_track.y - 50) == 0);
    CHECK(menu_layout_thumb_scroll(&l, l.sb_track.y + l.sb_track.h - l.sb_thumb.h) == l.max_scroll);
    CHECK(menu_layout_thumb_scroll(&l, l.sb_track.y + l.sb_track.h) == l.max_scroll);
    for (int y = l.sb_track.y; y < l.sb_track.y + l.sb_track.h; y++) {
        int sc = menu_layout_thumb_scroll(&l, y);
        CHECK(sc >= prev);
        prev = sc;
    }
    /* Dragged there, the thumb sits within a row's travel of the pointer. */
    in.scroll = menu_layout_thumb_scroll(&l, l.sb_track.y + (l.sb_track.h - l.sb_thumb.h) / 2);
    in.free_scroll = 1;
    menu_layout_compute(&in, &l);
    CHECK(abs(l.sb_thumb.y - (l.sb_track.y + (l.sb_track.h - l.sb_thumb.h) / 2))
          <= (l.sb_track.h - l.sb_thumb.h) / l.max_scroll + 1);
}

static void one(int w, int h, float base, float ui, int size, int hints)
{
    static struct menu_layout l, lf;
    struct menu_layout_in in;
    snprintf(g_what, sizeof g_what, "%dx%d base %.3f ui %.2f %s hints %d", w, h, base, ui,
             size ? "expanded" : "compact", hints);
    input(&in, w, h, base, ui, size, hints, 0);
    menu_layout_compute(&in, &l);
    grid(&in, &l);
    d1(&in, &l);
    labels(&in, &l);
    lines(&in, &l);
    hits(&l);
    /* Labels from short to wider than the row: the controls give way to
     * the label, never over it. */
    for (int wl = 0; wl < 4; wl++) {
        static struct menu_layout lw;
        int lw_px = wl == 0 ? 0 : wl == 1 ? l.viewport.w / 3 : wl == 2 ? l.viewport.w * 2 / 3
                                                                       : 4 * l.viewport.w;
        for (int i = 0; i < NROW; i++)
            s_lead[i] = lw_px;
        menu_layout_compute(&in, &lw);
        labels(&in, &lw);
        hits(&lw);
    }
    rows_of(in.s, hints);
    /* D1: the rail's focus moves nothing; the draw alone shows it. */
    in.rail_focus = 1;
    menu_layout_compute(&in, &lf);
    CHECK(!memcmp(&l, &lf, sizeof l));
    CHECK(l.labels == (size == MENU_SIZE_EXPANDED && !l.narrow));
    CHECK(l.bar.w == 14 * l.u || l.labels);
    /* The selection always shows when it is in range. */
    {
        int seen = 0;
        for (int i = 0; i < l.nvrow; i++)
            seen |= l.row[i].index == in.sel && !l.row[i].clipped;
        CHECK(seen);
    }
}

/* The footer's give-way with wider labels: the drop order holds and the
 * buttons stay inside the pads. */
static void footer(int w, int h, float base, float ui, int size, int wide)
{
    static struct menu_layout l;
    struct menu_layout_in in;
    snprintf(g_what, sizeof g_what, "footer %dx%d ui %.2f %s wide %d", w, h, ui,
             size ? "expanded" : "compact", wide);
    input(&in, w, h, base, ui, size, MENU_HINTS_DETAIL, 0);
    in.cancel_w *= wide;
    in.save_w *= wide;
    in.summary_w *= wide;
    for (int i = 0; i < 4; i++)
        in.hint_w[i] *= wide;
    menu_layout_compute(&in, &l);
    d1(&in, &l);
    /* D7: pairs past the second go before the summary, the summary before
     * the first two; no glyph while a summary still shows. */
    if (l.summary.w > 0)
        CHECK(l.nhint >= 2 && l.foot_glyph);
    if (l.nhint > 2)
        CHECK(l.summary.w > 0);
    if (l.foot_glyph)
        CHECK(l.fbtn[MENU_FB_CANCEL].w >= in.cancel_w + 2 * l.fbtn_pad);
}

int main(void)
{
    /* output, its base scale (the height's, or the Deck's floor) */
    static const struct { int w, h; float base; } k_out[] = {
        {1280, 720, 720.0f / 1080.0f},  {1280, 800, 800.0f / 1080.0f}, {1280, 800, 4.0f / 3.0f},
        {1920, 1080, 1.0f},             {2560, 1440, 1440.0f / 1080.0f}, {3840, 2160, 2.0f},
        {2560, 1080, 1.0f},             {600, 800, 800.0f / 1080.0f},  {800, 1280, 1280.0f / 1080.0f},
        {1080, 1920, 1920.0f / 1080.0f},
    };
    static const float k_ui[] = {0.75f, 1.0f, 2.0f};
    static struct menu_layout l;
    struct menu_layout_in in;

    face_load();
    for (size_t o = 0; o < sizeof k_out / sizeof k_out[0]; o++)
        for (size_t u = 0; u < sizeof k_ui / sizeof k_ui[0]; u++)
            for (int m = 0; m < 2; m++)
                for (int hn = 0; hn < 3; hn++)
                    one(k_out[o].w, k_out[o].h, k_out[o].base, k_ui[u], m, hn);
    {
        static const struct { int w, h; } k_small[] = {{640, 360}, {640, 480}, {854, 480},
                                                       {1280, 800}, {400, 2000}};
        for (size_t z = 0; z < sizeof k_small / sizeof k_small[0]; z++)
            for (size_t u = 0; u < sizeof k_ui / sizeof k_ui[0]; u++)
                for (int m = 0; m < 2; m++)
                    for (int wide = 1; wide <= 4; wide++)
                        footer(k_small[z].w, k_small[z].h, (float)k_small[z].h / 1080.0f, k_ui[u],
                               m, wide);
    }

    for (size_t o = 0; o < sizeof k_out / sizeof k_out[0]; o++)
        for (size_t u = 0; u < sizeof k_ui / sizeof k_ui[0]; u++)
            for (int m = 0; m < 2; m++)
                for (int hn = 0; hn < 3; hn++)
                    para_fit_pin(k_out[o].w, k_out[o].h, k_out[o].base, k_ui[u], m, hn);
    first_sel_top();
    focus_skip();
    tall_row();
    for (int hn = 0; hn < 3; hn++)
        for (int item = 0; item < 2; item++) {
            about_reach(1280, 800, 4.0f / 3.0f, 2.0f, hn, 7, item);
            about_reach(1280, 800, 4.0f / 3.0f, 2.0f, hn, 12, item);
            about_reach(1280, 800, 4.0f / 3.0f, 1.0f, hn, 30, item);
            about_reach(1280, 720, 720.0f / 1080.0f, 2.0f, hn, 12, item);
            about_reach(1920, 1080, 1.0f, 1.0f, hn, 5, item);
        }
    for (size_t o = 0; o < sizeof k_out / sizeof k_out[0]; o++)
        for (size_t u = 0; u < sizeof k_ui / sizeof k_ui[0]; u++)
            for (int m = 0; m < 2; m++)
                for (int hn = 0; hn < 3; hn++)
                    lt_rt(k_out[o].w, k_out[o].h, k_out[o].base, k_ui[u], m, hn);
    thumb(1920, 1080, 1.0f, 1.0f);
    thumb(1280, 800, 4.0f / 3.0f, 1.0f);
    thumb(1280, 800, 4.0f / 3.0f, 2.0f);
    for (size_t o = 0; o < sizeof k_out / sizeof k_out[0]; o++)
        for (size_t u = 0; u < sizeof k_ui / sizeof k_ui[0]; u++)
            for (int m = 0; m < 2; m++)
                for (int hn = 0; hn < 3; hn++)
                    mods_wrap(k_out[o].w, k_out[o].h, k_out[o].base, k_ui[u], m, hn);

    /* Long paragraphs: the Deck at ui 2 (two lines a PARA row), at its
     * floor, 720p and 1080, a twelve-line About and the 1024-byte cap's
     * worth. */
    for (int m = 0; m < 2; m++)
        for (int hn = 0; hn < 3; hn++) {
            para_reach(1280, 800, 4.0f / 3.0f, 2.0f, m, hn, 7);
            para_reach(1280, 800, 4.0f / 3.0f, 2.0f, m, hn, 12);
            para_reach(1280, 800, 4.0f / 3.0f, 1.0f, m, hn, 30);
            para_reach(1280, 720, 720.0f / 1080.0f, 2.0f, m, hn, 30);
            para_reach(1920, 1080, 1.0f, 1.0f, m, hn, 30);
        }
    snprintf(g_what, sizeof g_what, "para fit Deck ui 2");
    input(&in, 1280, 800, 4.0f / 3.0f, 2.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
    menu_layout_compute(&in, &l);
    /* D4's worked case: a 297 px (27u) viewport, a 44 px caption line, 77 px
     * para lines: two lines in the PARA row, three in each one after. */
    CHECK(l.u == 11 && l.panel.h == 64 * l.u && l.viewport.h == 27 * l.u && l.vis == 2);
    CHECK(menu_layout_para_fit(&l, 0) == 2 && menu_layout_para_fit(&l, 1) == 3);

    /* D4, compact at 1080: P (16, 16, 720, 1048), the header 16..80, the
     * rail 16..72 with all 12 entries, the pane 916..1000 with 3 lines, the
     * footer 1000..1064, the buttons 40 square. The viewport is 80..908:
     * 828 px of 52 px pitches, 16 rows. */
    snprintf(g_what, sizeof g_what, "D4 1080 compact");
    input(&in, 1920, 1080, 1.0f, 1.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
    for (int i = 0; i < NROW; i++)
        s_kind[i] = MENU_ROW_PLAIN, s_lines[i] = 0;
    menu_layout_compute(&in, &l);
    CHECK(l.u == 4 && l.panel.x == 16 && l.panel.y == 16 && l.panel.w == 720 && l.panel.h == 1048);
    CHECK(l.header.y == 16 && l.header.h == 64 && l.footer.y == 1000 && l.footer.h == 64);
    CHECK(l.bar.x == 16 && l.bar.w == 56 && l.content.x == 72 && l.content.w == 664);
    CHECK(l.row[0].line.x == 88);
    CHECK(l.viewport.y == 80 && l.viewport.y + l.viewport.h == 908 && l.vis == 16);
    CHECK(l.detail.y == 916 && l.detail.h == 84 && l.detail_lines == 3);
    CHECK(l.hbtn[MENU_HB_HINTS].x == 584 && l.hbtn[MENU_HB_SIZE].x == 632
          && l.hbtn[MENU_HB_CLOSE].x == 680 && l.hbtn[MENU_HB_CLOSE].w == 40);
    CHECK(l.fbtn[MENU_FB_SAVE].y == 1012 && l.fbtn[MENU_FB_SAVE].x + l.fbtn[MENU_FB_SAVE].w == 720);
    for (int i = 0; i < NSEC; i++)
        CHECK(l.sec[i].h > 0);
    CHECK(l.lh[MENU_ROLE_BODY] == 24 && l.lh[MENU_ROLE_SMALL] == 20 && l.rowh == 48);

    /* The Deck at its floor (s 4/3, u 5): P (20, 20, 667, 760); all 12
     * rail entries at a 50 px pitch; 7 rows; the pane 3 lines, 595..700;
     * the footer 700..780 with a 627 px inner width. */
    snprintf(g_what, sizeof g_what, "D4 Deck compact");
    input(&in, 1280, 800, 4.0f / 3.0f, 1.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
    for (int i = 0; i < NROW; i++)
        s_kind[i] = MENU_ROW_PLAIN, s_lines[i] = 0;
    menu_layout_compute(&in, &l);
    CHECK(l.u == 5 && l.panel.x == 20 && l.panel.y == 20 && l.panel.w == 667 && l.panel.h == 760);
    CHECK(l.header.y + l.header.h == 100 && l.footer.y == 700 && l.footer.h == 80);
    CHECK(l.hbtn[MENU_HB_HINTS].x == 497 && l.hbtn[MENU_HB_SIZE].x == 557
          && l.hbtn[MENU_HB_CLOSE].x == 617 && l.hbtn[MENU_HB_CLOSE].w == 50);
    CHECK(l.bar.w == 70 && l.content.x == 90);
    for (int i = 0; i < NSEC; i++)
        CHECK(l.sec[i].h == 50);
    CHECK(l.viewport.y == 100 && l.vis >= 7);
    CHECK(l.detail.y == 595 && l.detail.y + l.detail.h == 700 && l.detail_lines == 3);
    CHECK(l.panel.w - 2 * l.pad == 627);
    CHECK(nv2a_ovl_role_em(OVL_ROLE_BODY, in.s) == 24 && nv2a_ovl_role_em(OVL_ROLE_SMALL, in.s) == 19);

    /* D12's Deck footer fit: four pairs, the summary, Cancel and Save at
     * small 19 with the face's advances. The buttons keep their glyphs and
     * the first two pairs always fit; what drops goes from the right, then
     * the summary. These pairs stand in for the drop order; the pairs the
     * menu draws, key caps and all, are measured on the Deck by
     * tests/enhance_menu (test_footer_deck). */
    snprintf(g_what, sizeof g_what, "Deck footer fit");
    input(&in, 1280, 800, 4.0f / 3.0f, 1.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
    menu_layout_compute(&in, &l);
    CHECK(l.foot_glyph && !l.foot_shrunk && l.nhint >= 2);
    if (l.summary.w > 0)
        CHECK(l.nhint >= 2);
    if (l.nhint > 2)
        CHECK(l.summary.w > 0);
    for (int i = 0; i < l.nhint; i++)
        CHECK(l.hint[i].w == in.hint_w[i]);
    printf("Deck footer: %d of 4 pairs, summary %s, Cancel %d, Save %d\n", l.nhint,
           l.summary.w ? "shown" : "dropped", l.fbtn[0].w, l.fbtn[1].w);
    /* The other pairs and the device's longest words still leave two. */
    in.hint_w[2] = in.hint_w[3] = pair_w(in.s, 2, "Previous section");
    in.summary_w = text_w(OVL_ROLE_SMALL, in.s, "Saved to config.toml");
    menu_layout_compute(&in, &l);
    CHECK(l.foot_glyph && l.nhint >= 2);

    /* ui scale 2 on 1280x800, desktop (s 1.48) and the Deck (s 2.67): two
     * rows at least, the pane a line at least with its cue inside it. */
    {
        static const float k_base[] = {800.0f / 1080.0f, 4.0f / 3.0f};
        for (int b = 0; b < 2; b++)
            for (int m = 0; m < 2; m++) {
                snprintf(g_what, sizeof g_what, "ui 2 at 1280x800 base %.2f %s", k_base[b],
                         m ? "expanded" : "compact");
                input(&in, 1280, 800, k_base[b], 2.0f, m, MENU_HINTS_DETAIL, 0);
                menu_layout_compute(&in, &l);
                CHECK(l.vis >= 2 && l.detail_lines >= 1);
                CHECK(within(l.detail_cue, l.detail) && l.detail_cue.w > 0);
            }
    }

    /* Expanded at 1080: P (32, 32, 1856, 1016), the labelled rail, the
     * detail column clamp(content / 3, 90u, 120u) = 480 at the right. */
    snprintf(g_what, sizeof g_what, "D4 1080 expanded");
    input(&in, 1920, 1080, 1.0f, 1.0f, MENU_SIZE_EXPANDED, MENU_HINTS_DETAIL, 0);
    menu_layout_compute(&in, &l);
    CHECK(l.panel.x == 32 && l.panel.y == 32 && l.panel.w == 1856 && l.panel.h == 1016);
    CHECK(l.labels && l.detail_col && l.detail.w == 480);
    CHECK(l.detail.x + l.detail.w == l.content.x + l.content.w && l.viewport.w >= 120 * l.u);
    /* The Deck expanded: the rows column would be short of 120u, so the
     * band. */
    snprintf(g_what, sizeof g_what, "Deck expanded");
    input(&in, 1280, 800, 4.0f / 3.0f, 1.0f, MENU_SIZE_EXPANDED, MENU_HINTS_DETAIL, 0);
    menu_layout_compute(&in, &l);
    CHECK(!l.detail_col && l.detail.h > 0 && l.detail.w == l.content.w);
    /* The ultrawide: held to 16:9, centred. */
    snprintf(g_what, sizeof g_what, "ultrawide expanded");
    input(&in, 2560, 1080, 1.0f, 1.0f, MENU_SIZE_EXPANDED, MENU_HINTS_DETAIL, 0);
    menu_layout_compute(&in, &l);
    CHECK(l.panel.w == 1920 - 64 && l.panel.x == (2560 - 1856) / 2);
    /* Narrow: the full width, icons, Size gone, the pane two lines. */
    snprintf(g_what, sizeof g_what, "narrow");
    input(&in, 600, 800, 800.0f / 1080.0f, 1.0f, MENU_SIZE_EXPANDED, MENU_HINTS_DETAIL, 0);
    menu_layout_compute(&in, &l);
    CHECK(l.narrow && !l.labels && !l.backdrop && l.panel.w == 600 - 2 * l.pad);
    CHECK(!l.hbtn[MENU_HB_SIZE].w && l.detail_lines <= 2);

    /* The ladder (D4): on a short output the pane gives lines before the
     * header and footer go tight, and never goes under one. */
    snprintf(g_what, sizeof g_what, "ladder");
    for (int hh = 300; hh <= 900; hh += 20) {
        input(&in, 1280, hh, (float)hh / 1080.0f, 2.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
        for (int i = 0; i < NROW; i++)
            s_kind[i] = MENU_ROW_PLAIN, s_lines[i] = 0;
        menu_layout_compute(&in, &l);
        CHECK(l.detail_lines >= 1);
        if (l.tight)
            CHECK(l.detail_lines == 1);
        if (l.detail_lines < 3)
            CHECK(l.vis < MENU_LAYOUT_R_PREF + 1);
    }

    /* A choice's arrows and value start after the label, so a
     * tap on the "<" drawn steps back and one on the label steps nothing;
     * a value wider than its row stops at the arrows. */
    for (int big = 0; big < 2; big++) {
        snprintf(g_what, sizeof g_what, "choice row %s", big ? "long label" : "label");
        input(&in, 1280, 800, 4.0f / 3.0f, 1.0f, MENU_SIZE_COMPACT, MENU_HINTS_DETAIL, 0);
        for (int i = 0; i < NROW; i++) {
            s_kind[i] = MENU_ROW_CHOICE;
            s_lines[i] = 0;
            s_vw[i] = 4000;
            s_lead[i] = big ? 4000 : text_w(OVL_ROLE_BODY, in.s, "Texture pack") + 2 * nv2a_ovl_unit(in.s);
        }
        menu_layout_compute(&in, &l);
        for (int i = 0; i < l.nvrow; i++) {
            const struct menu_layout_row *vr = &l.row[i];
            int cy = vr->r.y + vr->r.h / 2, u = l.u;
            struct menu_hit ht;
            if (vr->clipped)
                continue;
            CHECK(vr->prev.x + vr->prev.w <= vr->value.x && vr->value.w >= 0
                  && vr->value.x + vr->value.w <= vr->next.x);
            CHECK(vr->value.x == vr->prev.x + 6 * u + 2 * u);
            if (!big) {
                CHECK(vr->prev.x == vr->r.x + l.pad + s_lead[vr->index] && vr->value.w > 0);
                ht = menu_hit(&l, vr->r.x + l.pad + s_lead[vr->index] / 2, cy);
                CHECK(ht.region == MENU_HIT_ROW && ht.part == MENU_PART_NONE);
                ht = menu_hit(&l, vr->value.x + vr->value.w / 2, cy);
                CHECK(ht.part == MENU_PART_VALUE);
            } else {
                /* Both wider than the row: they share it, the value
                 * keeping half the room between the pad and the arrows. */
                CHECK(vr->value.w == (vr->next.x - 2 * u - (vr->r.x + l.pad) - 8 * u) / 2
                      && vr->prev.x >= vr->r.x + l.pad);
            }
        }
    }

    /* The Deck at 4:3 (a 1067x800 back buffer) at ui 2, compact and
     * expanded, under every hint mode: a long label gives way before the
     * value. "Anisotropic filtering" drew its "0" as a bare ellipsis,
     * "< ...>"; a long value keeps half the room between the pad and the
     * arrows, the arrows their spacing. Neither is left less than its
     * first character and an ellipsis: the label goes to nothing first
     * (expanded with the pane, 50 px of "Anisotropic..." was a bare
     * "..."), and the value takes the row between the arrows when that is
     * all there is (expanded, inline: "0" had 27 px). */
    for (int lv = 0; lv < 2; lv++)
    for (int size = 0; size < 2; size++)
    for (int hints = 0; hints < 3; hints++) {
        static const char *const k_val[2] = {"0", "nearest neighbour, crisp pixels"};
        static const int k_hints[3] = {MENU_HINTS_DETAIL, MENU_HINTS_INLINE, MENU_HINTS_OFF};
        static int lmin[NROW], vmin[NROW];
        int vw, lw, lm, vm;
        snprintf(g_what, sizeof g_what, "Deck 4:3 ui 2, %s, hints %d, %s value",
                 size ? "expanded" : "compact", k_hints[hints], lv ? "long" : "short");
        input(&in, 1067, 800, 4.0f / 3.0f, 2.0f, size, k_hints[hints], 0);
        vw = text_w(OVL_ROLE_BODY, in.s, k_val[lv]);
        lw = text_w(OVL_ROLE_BODY, in.s, "Anisotropic filtering");
        lm = cut_w(in.s, "A");
        vm = cut_w(in.s, lv ? "n" : "0");
        lm = lm < lw ? lm : lw;
        vm = vm < vw ? vm : vw;
        for (int i = 0; i < NROW; i++) {
            s_kind[i] = MENU_ROW_CHOICE;
            s_lines[i] = 0;
            s_vw[i] = vw;
            s_lead[i] = lw + text_w(OVL_ROLE_SMALL, in.s, "applies at restart") + 4 * nv2a_ovl_unit(in.s);
            lmin[i] = lm;
            vmin[i] = vm;
        }
        in.row_label_min_w = lmin;
        in.row_value_min_w = vmin;
        menu_layout_compute(&in, &l);
        labels(&in, &l);
        hits(&l);
        for (int i = 0; i < l.nvrow; i++) {
            const struct menu_layout_row *vr = &l.row[i];
            int cy = vr->r.y + vr->r.h / 2, u = l.u, half, span;
            if (vr->clipped)
                continue;
            span = vr->next.x - 2 * u - (vr->r.x + l.pad) - 8 * u;
            half = span / 2;
            if (!i && !lv)
                printf("Deck 4:3 ui 2 %s hints %d: row %d, label %d, value %d of %d, half %d\n",
                       size ? "expanded" : "compact", k_hints[hints], vr->r.w, vr->label.w,
                       vr->value.w, vw, half);
            /* The label was cut (the case), and yields first. */
            CHECK(vr->label.w + 2 * u < s_lead[vr->index]);
            CHECK(vr->value.w >= (vw < half ? vw : half));
            /* No bare ellipsis: a label shows a letter or nothing; a value
             * its first character, or the whole row between the arrows. */
            CHECK(vr->label.w == 0 || vr->label.w >= lm);
            CHECK(vr->value.w >= vm || (vr->label.w == 0 && vr->value.w == span));
            if (!lv)
                CHECK(vr->value.w >= vw);
            CHECK(vr->value.x == vr->prev.x + 8 * u && vr->next.x == vr->value.x + vr->value.w + 2 * u);
            CHECK(menu_hit(&l, vr->prev.x + vr->prev.w / 2, cy).part == MENU_PART_PREV);
            CHECK(menu_hit(&l, vr->next.x + vr->next.w / 2, cy).part == MENU_PART_NEXT);
            CHECK(menu_hit(&l, vr->value.x + vr->value.w / 2, cy).part == MENU_PART_VALUE);
        }
    }

    /* The dialog is modal: inside the panel, its buttons hit, the rest of
     * the panel does not act. */
    for (int m = 0; m < 2; m++) {
        snprintf(g_what, sizeof g_what, "dialog %s", m ? "expanded" : "compact");
        input(&in, 1280, 720, 720.0f / 1080.0f, 2.0f, m, MENU_HINTS_DETAIL, 0);
        in.dlg_on = 1;
        in.dlg_lines = 3;
        in.dlg_btn_w[0] = text_w(OVL_ROLE_SMALL, in.s, "Exit without saving");
        in.dlg_btn_w[1] = text_w(OVL_ROLE_SMALL, in.s, "Exit and Save");
        in.dlg_btn_w[2] = text_w(OVL_ROLE_SMALL, in.s, "Go Back");
        menu_layout_compute(&in, &l);
        CHECK(within(l.dlg, l.panel) && (l.dlg.y - l.panel.y) % l.u == 0);
        for (int b = 0; b < MENU_LAYOUT_DLG_BTNS; b++) {
            struct menu_hit ht = menu_hit(&l, l.dlg_btn[b].x + l.dlg_btn[b].w / 2,
                                          l.dlg_btn[b].y + l.dlg_btn[b].h / 2);
            CHECK(within(l.dlg_btn[b], l.dlg) && l.dlg_btn[b].h == l.ctrl_h);
            CHECK(ht.region == MENU_HIT_DIALOG && ht.index == b);
            if (b)
                CHECK(!overlap(l.dlg_btn[b], l.dlg_btn[b - 1]));
        }
        {
            struct menu_hit ht = menu_hit(&l, l.hbtn[MENU_HB_CLOSE].x + 1, l.hbtn[MENU_HB_CLOSE].y + 1);
            CHECK(ht.region == MENU_HIT_PANEL);
        }
        /* The Files reset asks with two buttons (D7): the third is none,
         * and the two end at the dialog's right pad as three do. */
        {
            static struct menu_layout l2;
            in.dlg_nbtn = 2;
            in.dlg_btn_w[0] = text_w(OVL_ROLE_SMALL, in.s, "Reset");
            in.dlg_btn_w[1] = text_w(OVL_ROLE_SMALL, in.s, "Go Back");
            menu_layout_compute(&in, &l2);
            CHECK(l2.dlg_btn[2].w == 0 && l2.dlg_btn[2].h == 0);
            CHECK(within(l2.dlg_btn[0], l2.dlg) && within(l2.dlg_btn[1], l2.dlg));
            CHECK(!overlap(l2.dlg_btn[0], l2.dlg_btn[1]));
            CHECK(l2.dlg_btn[1].x + l2.dlg_btn[1].w == l2.dlg.x + l2.dlg.w - l2.pad);
            CHECK(l2.dlg_btn[1].x == l2.dlg_btn[0].x + l2.dlg_btn[0].w + l2.gap);
            for (int b = 0; b < 2; b++) {
                struct menu_hit ht = menu_hit(&l2, l2.dlg_btn[b].x + 1, l2.dlg_btn[b].y + 1);
                CHECK(ht.region == MENU_HIT_DIALOG && ht.index == b);
            }
        }
    }

    if (s_fail) {
        printf("enhance_menu_layout: %d checks, %d failed\n", s_checks, s_fail);
        return 1;
    }
    printf("enhance_menu_layout: %d checks, ok\n", s_checks);
    return 0;
}
