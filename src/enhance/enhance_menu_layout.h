/*
 * enhance_menu_layout.h - where everything in the in-game menu goes
 * (overlay-menu-rework D1-D4): the panel in each size mode, the header's
 * breadcrumb and buttons, the section rail, the rows and their value
 * controls, the scrollbar, the detail pane, the footer's slots and the
 * unsaved-changes dialog. One computation serves the draw, the text wrap
 * and the hit test, so the three cannot drift apart.
 *
 * Two rules hold for every output, scale and mode, and the ctest pins
 * them:
 *   - nothing covers a row but a modal (the dialog, the OSK): help lives
 *     in the detail pane the layout reserves, never over the rows (D1);
 *   - every height, every offset from the panel's top and every fixed
 *     width is a whole multiple of the unit u (D2); the viewport, the
 *     content's and the rows' widths and the panel's own size take the
 *     remainder. The 1 px rules are drawn inside these boxes and are not
 *     in the layout.
 *
 * Pure C11: no overlay, font or clock. The menu measures its text and
 * passes the sizes in, so tests/enhance_menu_layout can pin the geometry
 * at any output size and ui scale on its own.
 */
#ifndef ENHANCE_MENU_LAYOUT_H
#define ENHANCE_MENU_LAYOUT_H

#ifdef __cplusplus
extern "C" {
#endif

#define MENU_LAYOUT_SECTIONS 16
#define MENU_LAYOUT_ROWS     48   /* rows on screen at once, the clipped one too */
#define MENU_LAYOUT_DLG_BTNS 3
#define MENU_LAYOUT_HINTS    8    /* footer hint pairs */
/* The tight-height ladder (D4): the pane gives lines while the viewport
 * holds fewer than R_PREF rows, then the header and footer go tight while
 * it holds fewer than R_MIN. */
#define MENU_LAYOUT_R_PREF   6
#define MENU_LAYOUT_R_MIN    2

/* D3's size tokens, in grid units (u = menu_layout_unit(s)): every height,
 * offset and fixed width the layout and the draw use is one of these,
 * or a line box. */
enum {
    MENU_U_PX = 4,            /* the unit's own token: 4 px at 1080 */
    MENU_U_PAD = 4,           /* the panel's and a row's side pad */
    MENU_U_GAP = 2,           /* between controls, before a value, round a button */
    MENU_U_RGAP = 1,          /* between rows; a hint's air; the bar and ring */
    MENU_U_AIR = 3,           /* a row's air over and under its line; the pane's inset; a button's pad */
    MENU_U_HEAD_AIR = 4,      /* a section header row's air over its line */
    MENU_U_CTRL = 6,          /* an icon, a choice's arrow, the pill's height */
    MENU_U_PILL_W = 11,       /* the pill */
    MENU_U_TRACK_W = 40,      /* a range's track at its widest */
    MENU_U_TRACK_H = 1,       /* and its height */
    MENU_U_KNOB = 4,          /* a range's knob: D3's 3.5u rounded to a unit */
    MENU_U_DOT = 2,           /* the unsaved dot */
    MENU_U_CTRL_H = 10,       /* the header's and footer's buttons */
    MENU_U_BTN_MIN = 22,      /* a footer button at its narrowest */
    MENU_U_HEADER = 16,       /* the header and the footer */
    MENU_U_HEADER_TIGHT = 12, /* both on the ladder's tight rung */
    MENU_U_RAIL = 14,         /* the rail folded to its icons */
    MENU_U_RAIL_LABEL = 32,   /* the expanded rail's label column at its narrowest */
    MENU_U_RAIL_ENTRY = 8,    /* a rail entry at its shortest */
    MENU_U_MARGIN = 8,        /* the expanded panel's margin */
    MENU_U_DETAIL_MIN = 90,   /* the detail column's width bounds */
    MENU_U_DETAIL_MAX = 120,
    MENU_U_SCROLL = 2,        /* the scrollbar */
    MENU_U_SCROLL_HIT = 4,    /* the band round it a pointer finds it in */
    MENU_U_RADIUS = 2,        /* the panel's and the dialog's corners */
    MENU_U_RADIUS_CTL = 1,    /* a control's corners */
    MENU_U_OSK_KEY = 11,      /* an on-screen keyboard key's height */
    MENU_U_GRAPH = 28,        /* the Stats page's frame-time graph */
};

/* The compact panel's width rule (R8), in tokens at 1080: 40% of the
 * output up to MENU_PANEL_W, and at least MENU_PANEL_ROWS_W when the text
 * is grown past the output's own scale. Flexible extents, off the grid. */
#define MENU_PANEL_W      720
#define MENU_PANEL_ROWS_W 500

enum menu_size { MENU_SIZE_COMPACT, MENU_SIZE_EXPANDED };

/* overlay.menu_hints (D5): the detail pane (the default; the old value
 * tooltip is read as it), each row's hint under it, or neither. */
enum menu_hints { MENU_HINTS_DETAIL, MENU_HINTS_INLINE, MENU_HINTS_OFF };

/* The type roles the layout sizes lines by (nv2a_overlay_role.h's order). */
enum { MENU_ROLE_TITLE, MENU_ROLE_HEADER, MENU_ROLE_BODY, MENU_ROLE_PARA, MENU_ROLE_SMALL,
       MENU_ROLE_CAPTION, MENU_ROLES };

/* The header's buttons, left to right. */
enum { MENU_HB_HINTS, MENU_HB_SIZE, MENU_HB_CLOSE, MENU_HB_COUNT };
/* The footer's buttons. */
enum { MENU_FB_CANCEL, MENU_FB_SAVE, MENU_FB_COUNT };

enum menu_row_kind {
    MENU_ROW_PLAIN,    /* a label and a text value */
    MENU_ROW_HEADER,   /* a section header: 4u of air, a header line, 1u */
    MENU_ROW_PARA,     /* a paragraph: a caption line, then lines of para text */
    MENU_ROW_TOGGLE,   /* a pill at the right */
    MENU_ROW_RANGE,    /* a track at the right, the value before it */
    MENU_ROW_CHOICE,   /* < value > at the right */
    /* A paragraph's further lines, under its PARA row: no caption. The
     * scroll is a row index, so a paragraph taller than the viewport is
     * cut into rows that each fit it (menu_layout_para_fit); one row of it
     * all could be shown only from its top, the rest out of reach. */
    MENU_ROW_PARA_MORE,
};

enum menu_region {
    MENU_HIT_NONE,      /* outside the menu: the game shows there */
    MENU_HIT_BACKDROP,  /* the expanded mode's dimmed game */
    MENU_HIT_PANEL,     /* the panel, on nothing that acts */
    MENU_HIT_HEADER,    /* index: MENU_HB_*, or -1 */
    MENU_HIT_TOOLBAR,   /* the rail; index: the section entry, or -1 */
    MENU_HIT_ROW,       /* index: the row (s_row's, not the screen's) */
    MENU_HIT_SCROLL,
    MENU_HIT_DETAIL,    /* the detail pane: passive, it only shows */
    MENU_HIT_FOOTER,    /* index: MENU_FB_*, or -1 */
    MENU_HIT_DIALOG,    /* index: the button, or -1 */
};

enum menu_part {
    MENU_PART_NONE,
    MENU_PART_PILL,
    MENU_PART_TRACK,
    MENU_PART_PREV,
    MENU_PART_NEXT,
    MENU_PART_VALUE,
    MENU_PART_THUMB,
};

struct menu_rect { int x, y, w, h; };

struct menu_layout_in {
    int w, h;              /* the placement */
    float s;               /* nv2a_ovl_ui_scale(h) */
    float base;            /* nv2a_ovl_ui_base(h); 0: clamp(h / 1080, 0.5, 3) */
    int size;              /* enum menu_size */
    int hints;             /* enum menu_hints */
    /* The rail has the focus. It moves nothing (D1: the rail's width is
     * the mode's, never the focus's); the ctest holds the layout to that. */
    int rail_focus;
    /* Each role's line box and the baseline below its top
     * (nv2a_ovl_role_font, nv2a_ovl_text_baseline); 0 takes the role's
     * units and three quarters of the line. */
    int lh[MENU_ROLES], bl[MENU_ROLES];
    /* Measured text: the widest section label (body). */
    int label_w;
    int nsec, sec_sel;     /* rail entries and the one shown */
    /* Rows: kinds and (for range and choice) the value's width, nrow each;
     * NULL kinds lay every row out plain. */
    int nrow, scroll, sel;
    /* The wheel scrolled (D3): scroll stands as given, even with sel out of
     * view; a pad or key move clears it. */
    int free_scroll;
    /* The page's first focusable row, -1 for none: with it selected the
     * scroll goes to the top, so the header and the About above it stay
     * readable (D3's focusable rows), the selected row still in view. */
    int first_sel;
    const unsigned char *row_kind;
    const int *row_value_w;
    /* A range's widest value, which its track narrows against so the
     * track holds still as the value changes; NULL: row_value_w. */
    const int *row_value_max_w;
    /* The label and the words after it ("set by ...", a note) with their
     * gap, from the row's pad: a choice's arrows and value sit after them
     * while the row holds both (past that the label gives way to the
     * value's room, below), and a range's track narrows for them (to
     * MENU_TRACK_MIN_U), so the draw and the hit test cut the same row.
     * NULL: the pad. */
    const int *row_lead_w;
    /* The least a cut label or value can show: its first character and
     * an ellipsis, or the whole text when that is narrower. A label with
     * less room than its minimum gets none (no bare "..."), and a
     * choice's value gets its minimum before the label any. NULL: 0. */
    const int *row_label_min_w;
    const int *row_value_min_w;
    /* Lines per row, NULL for none: a PARA or PARA_MORE row's text
     * lines; any other row's inline hint lines (0 to 2) under hints =
     * inline. The layout sizes each row from its kind and these, on the
     * grid (D3). */
    const unsigned char *row_lines;
    int extra_h;           /* a block under the rows (the Stats graph), or 0 */
    /* The footer: the hint pairs' widths, left first (D7: they drop from
     * the right), the Cancel and Save labels' widths (glyph and text) and
     * the summary's ("3 unsaved", or a status). */
    int nhint, hint_w[MENU_LAYOUT_HINTS];
    int cancel_w, save_w, summary_w;
    /* The same labels without the glyph, for a footer too small for it;
     * 0 when there is no bare form. */
    int cancel_bare_w, save_bare_w;
    /* The detail pane's overflow cue (an ellipsis and the RS glyph). */
    int cue_w;
    /* The dialog: on, its body's line count and its buttons' label widths;
     * dlg_nbtn of them, 0 for all MENU_LAYOUT_DLG_BTNS (the Files reset
     * asks with two). */
    int dlg_on, dlg_lines, dlg_nbtn;
    int dlg_btn_w[MENU_LAYOUT_DLG_BTNS];
};

/* A range's track: MENU_U_TRACK_W wide, down to this on a row its label
 * crowds. */
#define MENU_TRACK_MIN_U 12

struct menu_layout_row {
    int index;             /* the row */
    int clipped;           /* past the viewport's foot: drawn cut, never hit */
    struct menu_rect r;    /* the row's band: label, value, its hint */
    int base;              /* the row's baseline: every run on it sits there */
    struct menu_rect line; /* the main line (label and value), lh body tall */
    /* The label's room on the main line, its class and note included: up
     * to 2u before the value controls, which never cover it. Narrower
     * than the label and its words, the draw drops the note, then the
     * class, then cuts the label with an ellipsis. */
    struct menu_rect label;
    struct menu_rect hint; /* the inline hint's lines, zero without */
    struct menu_rect text; /* a PARA row's text lines, under its caption line */
    /* Value controls, zero when the kind has none. */
    struct menu_rect pill, track, prev, next, value;
};

struct menu_layout {
    float s;
    int u;                 /* nv2a_ovl_unit(s) */
    int pad, gap, rgap, rowh, ctrl_h;
    int ring;              /* the focus ring's width, max(2, u) */
    int lh[MENU_ROLES], base[MENU_ROLES];
    int narrow;            /* under 640 wide or portrait: the width, icons only */
    int tight;             /* the ladder's last step: header and footer 12u */
    struct menu_rect place;     /* the placement, at 0,0 */
    struct menu_rect panel;
    int backdrop;               /* the expanded mode dims place */
    struct menu_rect header;
    struct menu_rect crumb;     /* the breadcrumb's room, left of the buttons */
    struct menu_rect hbtn[MENU_HB_COUNT];   /* zero when not shown (Size when narrow) */
    /* The rail: icons, with labels in the expanded mode. */
    struct menu_rect bar;
    int labels;
    int nsec;
    struct menu_rect sec[MENU_LAYOUT_SECTIONS];      /* bar's entries */
    struct menu_rect sec_icon[MENU_LAYOUT_SECTIONS];
    struct menu_rect sec_label[MENU_LAYOUT_SECTIONS];/* zero without labels */
    struct menu_rect content, viewport, extra;
    /* The detail pane (D1, D5): a band under the viewport, or a column at
     * the content's right in the expanded mode when the rows keep 120u.
     * Zero under hints inline or off. */
    struct menu_rect detail;
    int detail_col;             /* the pane is the column */
    int detail_lines;           /* small lines it holds */
    struct menu_rect detail_text;   /* the lines, inside the pane's insets */
    struct menu_rect detail_cue;    /* the overflow cue on the last line */
    int scroll, vis;            /* the clamped scroll and the whole rows in view */
    int max_scroll;             /* the last scroll that still fills the viewport */
    int nvrow;
    struct menu_layout_row row[MENU_LAYOUT_ROWS];
    int scrollbar;              /* more rows than fit */
    struct menu_rect sb_track, sb_thumb;
    struct menu_rect footer, hints, summary;
    int nhint;                  /* the hint pairs that fit, from the left */
    struct menu_rect hint[MENU_LAYOUT_HINTS];
    struct menu_rect fbtn[MENU_FB_COUNT];
    int foot_glyph;             /* the buttons have room for their glyphs */
    int foot_shrunk;            /* the buttons share what is left: off the grid */
    int fbtn_pad;               /* a footer button's label inset */
    int dlg_on;
    struct menu_rect dlg, dlg_title;
    struct menu_rect dlg_btn[MENU_LAYOUT_DLG_BTNS];
    int dlg_line_y, dlg_line_h;
    int dlg_btn_pad;            /* a button's label inset */
};

struct menu_hit {
    int region;   /* enum menu_region */
    int index;
    int part;     /* enum menu_part */
};

/* A token scaled and rounded to whole pixels, at least 1 for a non-zero
 * token: nv2a_ovl_px's rule, so the menu and the layout agree. */
int menu_layout_px(float s, int token);
/* The grid unit at scale s: nv2a_ovl_unit's rule. */
int menu_layout_unit(float s);

void menu_layout_compute(const struct menu_layout_in *in, struct menu_layout *out);

/* The most para lines a PARA row (more 0) or a PARA_MORE row (more 1)
 * holds in l's viewport, at least 1. The rows do not change the
 * viewport, so a layout computed without them gives the cut. Every
 * supported output and ui_scale holds one line (the layout ctest pins
 * it); below them a 1-line row is taller than the viewport and is drawn
 * cut by its clip, since 0 would leave a paragraph's rows no way to
 * advance through its lines. */
int menu_layout_para_fit(const struct menu_layout *l, int more);

/* What is under x, y (the placement's pixels). */
struct menu_hit menu_hit(const struct menu_layout *l, int x, int y);

/* ---- the content's pad moves (D6, D7), on a computed layout ----------
 * focus[i] is 1 for a row Up and Down can select: info rows, section
 * headers and paragraphs are 0. */

enum menu_move_kind {
    MENU_MOVE_SELECT,  /* select sel; the layout scrolls to it */
    MENU_MOVE_SCROLL,  /* scroll to scroll, the selection kept (a free scroll) */
    MENU_MOVE_RAIL,    /* Up from the top: to the rail */
    MENU_MOVE_FOOTER,  /* Down past the end: to the footer */
};
struct menu_move {
    int kind;          /* enum menu_move_kind */
    int sel, scroll;
};

/* Up (d -1) or Down (1) from in's selection in l (computed from in): the
 * next focusable row; but while that jump would pass rows nothing can
 * select without showing each whole (an About over a mod's first
 * setting, taller than the view; a page with no focusable row, the
 * virtual page item), a scroll of one row first, so a pad reads every
 * line. Past the first row, the rail; past the last, the footer. A
 * selection out of view (the wheel, or the rows read past it) counts
 * from the view's edge. at is scratch for the trial layout (kilobytes:
 * the caller's). */
struct menu_move menu_layout_move(const struct menu_layout_in *in, const struct menu_layout *l,
                                  const unsigned char *focus, int d, struct menu_layout *at);

/* LT (d -1) and RT (1): the scroll a page of vis - 1 rows (at least one)
 * away, held to 0..max_scroll. */
int menu_layout_page_scroll(const struct menu_layout *l, int d);

/* LT and RT in the content (D7): l (computed from in) paged by
 * menu_layout_page_scroll, the selection on the first focusable row in
 * view going up, the last going down; MENU_MOVE_SCROLL with no focusable
 * row in view. at holds the paged layout (kilobytes: the caller's). */
struct menu_move menu_layout_page(const struct menu_layout_in *in, const struct menu_layout *l,
                                  const unsigned char *focus, int d, struct menu_layout *at);

/* The scroll whose scrollbar thumb sits nearest a top at thumb_y: the
 * thumb's drag (D7). l's scroll when there is no scrollbar. */
int menu_layout_thumb_scroll(const struct menu_layout *l, int thumb_y);

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_MENU_LAYOUT_H */
