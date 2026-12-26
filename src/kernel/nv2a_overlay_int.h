/*
 * nv2a_overlay_int.h - the overlay's insides, shared by its three files
 * and the overlay ctest:
 *
 *   nv2a_overlay.c       layers, triple buffers, arming, toasts, images
 *   nv2a_overlay_font.c  the atlas bake (stb_truetype) and text metrics
 *   nv2a_overlay_ui.c    the theme, microui contexts, the converter from
 *                        microui commands to a draw list, the STATS and
 *                        TOAST pages
 *   nv2a_overlay_ref.c   the CPU reference rasteriser (ctests; F-2)
 */
#ifndef NV2A_OVERLAY_INT_H
#define NV2A_OVERLAY_INT_H

#include "nv2a_overlay.h"
#include "nv2a_overlay_role.h"
#include "microui.h"

#include <stddef.h>
#include <stdint.h>

#define OVL_LOGP "[OVERLAY] "

/* ── Theme (R8; overlay-menu-rework D8): code defaults, sizes at 1080
 * output lines. Read only through nv2a_ovl_theme(), so a game theme (P4)
 * can stand in for the stock one without a site changing. ── */

/* How the header role's text is cased (D2: the display face's section
 * headers are upper case). */
enum { OVL_CASE_AS_IS, OVL_CASE_UPPER };

struct nv2a_ovl_theme {
    /* Colours (D8). Each one's guard is pinned by the overlay ctest over a
     * white and a black frame (test_contrast). */
    mu_Color surface;      /* the panels; alpha at least OVL_SURFACE_ALPHA_MIN */
    mu_Color surface_2;    /* raised fills: the dialog, idle buttons, the graph */
    mu_Color hover;        /* the pointer's hover */
    mu_Color rule;         /* 1 px separators only */
    mu_Color line;         /* the toggle-off outline, an empty track: >= 3:1 on surface */
    mu_Color sel_fill;     /* the selection: text and text_dim >= 4.5:1 on it */
    mu_Color focus_ring;   /* >= 3:1 on surface and sel_fill */
    mu_Color accent;       /* >= 4.5:1 on surface where drawn as text */
    mu_Color accent_wash;  /* a focused or pressed button: accent over surface_2 */
    mu_Color accent_soft;  /* a latched button (Save armed, Shift) */
    mu_Color on_accent;    /* on an accent fill (the pill's knob): >= 4.5:1 */
    mu_Color text;         /* >= 7:1 on surface */
    mu_Color text_dim;     /* >= 4.5:1 on sel_fill */
    mu_Color header_text;  /* section headers: accent, or text where accent is under 4.5:1 */
    mu_Color warn, bad, good;  /* >= 4.5:1 on surface, pairwise OKLab dL >= 0.08 */
    mu_Color scrim;        /* under a modal: surface at OVL_ALPHA_SCRIM */
    mu_Color backdrop;     /* the expanded menu over the game */
    mu_Color popup;        /* the on-screen keyboard: surface, opaque */
    mu_Color keycap_ink;   /* a key cap's label: stays dark on the light cap */
    /* Sizes at 1080 lines (the stats strip, toasts, cards; the menu's own
     * are units of nv2a_ovl_unit). */
    int radius, pad, gap, row_h;
    /* The text slots' em sizes (nv2a_overlay_role.h has the roles drawn
     * from them, the menu's grid and line boxes). */
    int font_title, font_body, font_small, font_caption;
    float shadow_alpha;
    int shadow;
    int header_case;       /* OVL_CASE_* */
};

/* D8's alphas: the panels never go under OVL_SURFACE_ALPHA_MIN, so a
 * bright frame behind them cannot pull text under its guard. */
#define OVL_SURFACE_ALPHA_MIN 235
#define OVL_ALPHA_SCRIM       170
#define OVL_ALPHA_BACKDROP    217
#define OVL_ALPHA_WASH        110
#define OVL_ALPHA_SOFT        60
#define OVL_ALPHA_OPAQUE      255

/* The theme in force: the stock one, or the game theme the enhancements
 * layer published (nv2a_overlay_set_theme). Read at every compose, so a
 * change shows on the next frame. */
const struct nv2a_ovl_theme *nv2a_ovl_theme(void);
/* D8's stock theme, whatever is in force. */
const struct nv2a_ovl_theme *nv2a_ovl_theme_stock(void);
/* Puts t in force (copied); NULL puts stock back. A copy published is
 * never freed, since a presenter may still be reading it: the player
 * changes the theme by hand, a few times a session at most. Any thread. */
void nv2a_overlay_set_theme(const struct nv2a_ovl_theme *t);

/* ── Game theme solver (overlay-menu-rework D9, nv2a_overlay_theme.c) ── */

/* The tokens that can fall back to stock, as bits of the solver's
 * result. */
enum {
    NV2A_OVL_TOK_ACCENT,
    NV2A_OVL_TOK_TEXT,
    NV2A_OVL_TOK_TEXT_DIM,
    NV2A_OVL_TOK_LINE,
    NV2A_OVL_TOK_WARN,
    NV2A_OVL_TOK_BAD,
    NV2A_OVL_TOK_GOOD,
    NV2A_OVL_TOK_KEYCAP_INK,
};
/* The bits that fail the seeds as a whole, so the caller tries its next
 * source: the accent (the theme's identity) or the status colours (a
 * status colour under its guard is never shipped, and stock's could be
 * under it over this panel). */
#define NV2A_OVL_THEME_REJECT \
    ((1u << NV2A_OVL_TOK_ACCENT) | (1u << NV2A_OVL_TOK_WARN) | (1u << NV2A_OVL_TOK_BAD) \
     | (1u << NV2A_OVL_TOK_GOOD))
/* One line per fallback (no newline): the token, the seeds, and the guard
 * with its ratio ("and still breaks" when stock's value is under its
 * guard over this theme too). The enhancements layer prints them under
 * RECOMP_TRACE=overlay. */
typedef void (*nv2a_ovl_theme_log)(void *user, const char *line);
/* Every colour of *out from an accent and a tint (0xRRGGBB; the tint
 * gives only its hue and caps the panel's chroma), each held to its D8
 * guard over a white and a black frame behind the panel; the sizes are
 * stock's. Returns the NV2A_OVL_TOK_* bits of the tokens that fell back
 * to stock. Pure. */
unsigned nv2a_ovl_theme_solve(struct nv2a_ovl_theme *out, uint32_t accent, uint32_t tint,
                              nv2a_ovl_theme_log log, void *user);
/* fg on bg (bg drawn over t's panel, the panel over a white and then a
 * black frame): the lower contrast ratio. What every guard measures. */
double nv2a_ovl_theme_worst(const struct nv2a_ovl_theme *t, mu_Color fg, mu_Color bg);
/* Tests only (tests/overlay_theme), zero in a game: the tokens whose
 * guards are taken as failing for this accent seed, to reach fallbacks no
 * 8-bit seed reaches (D9). */
struct nv2a_ovl_theme_veto {
    unsigned tokens;
    uint32_t accent;
};
extern struct nv2a_ovl_theme_veto nv2a_ovl_theme_veto;
/* "#RRGGBB" to 0xRRGGBB: 1, or 0 for anything else. */
int nv2a_ovl_theme_hex(const char *s, uint32_t *out);

/* The most any scale reaches: the bound the atlas is proven to fit at
 * (the overlay ctest's test_fit bakes 2048x2048 at it, symbols in). */
#define OVL_UI_SCALE_MAX 3.0f
/* The scale in the lines the player sees: clamp(max(clamp(lines / 1080,
 * 0.5, 3.0), fit) * overlay.ui_scale, 0.5, OVL_UI_SCALE_MAX)
 * (nv2a_overlay_set_ui_scale), where fit is the display's floor
 * (nv2a_ovl_display_floor) held to lines / 600 so at least 600 token
 * lines fit; 0 under ui_fit = output or with no display known. The atlas
 * is baked at it. */
float nv2a_ovl_ui_scale_shown(uint32_t lines);
/* The scale for a placement of out_h output lines, in output pixels:
 * nv2a_ovl_ui_scale_shown of the lines it covers on the display
 * (out_h / nv2a_ovl_shown_ratio) times the ratio. So the menu keeps its
 * size on screen whatever render.scale makes the output's pixels under
 * present.surface=internal. Past OVL_UI_SCALE_MAX only when an
 * output pixel is smaller than a shown one; the glyphs are then drawn
 * from the atlas grown, and the present shrinks them back. */
float nv2a_ovl_ui_scale(uint32_t out_h);
/* clamp(lines / 1080, 0.5, 3.0) in output pixels, the scale without the
 * display's floor or the multiplier (the menu's compact panel compares
 * to it). */
float nv2a_ovl_ui_base(uint32_t out_h);
/* Output pixels per pixel on the display: nv2a_ovl_view_ratio, over the
 * compositor's fit of the window into the display when one scales it
 * (nv2a_overlay_set_compositor). */
float nv2a_ovl_shown_ratio(void);
/* The factor a compositor scales a cw x ch window by to fit a dw x dh
 * display, aspect kept; 1 when any is 0. Pure: the ctest pins it. */
float nv2a_ovl_compositor_fit(uint32_t cw, uint32_t ch, uint32_t dw, uint32_t dh);
/* The display's floor in its own pixels: the OS's UI scale,
 * and on a handheld its density over 160 ppi (Android's dp, the rule for
 * a screen held at arm's length; a desktop's 96 dpi is the theme's 1.0).
 * 0 when nothing is known. Pure: the ctest pins it. */
float nv2a_ovl_display_floor(const struct nv2a_ovl_display *d);
/* The lines the atlas is baked for: the display's height when ui_fit =
 * display knows it (the size a fullscreen menu draws at), else out_h.
 * Runs the display probe the first time. */
uint32_t nv2a_ovl_bake_lines(uint32_t out_h);
/* A probe that was not ready at the first bake asked again: 1 when it
 * learned the display now (nv2a_overlay_display_ready). */
int nv2a_ovl_display_reprobe(void);
/* The output's pixels per window pixel down (nv2a_overlay_set_view), 1
 * while the two are one. */
float nv2a_ovl_view_ratio(void);
/* A token scaled and rounded to whole pixels (at least 1 for a non-zero
 * token). */
int nv2a_ovl_px(float s, int token);

/* ── Font ── */

/* The baked sizes are the OVL_FONT_* slots (nv2a_overlay_role.h). */

/* A microui font handle: the token slot, the drawn em in pixels, whether
 * digits are tabular (each advanced by the widest digit), and for a role's
 * font (nv2a_ovl_role_font) its line box and the glyph inset of its unit.
 * Without a line box the line is the face's box at the em, rounded up:
 * the stats strip and the toasts, which are not on the menu's grid. 28
 * bits, so the handle fits a 32-bit pointer too. */
#define OVL_FONT(slot, px, tab) OVL_FONT_LH(slot, px, tab, 0, 0)
#define OVL_FONT_LH(slot, px, tab, lh, inset) \
    ((mu_Font)(uintptr_t)(((unsigned)(px) & 0xfffu) | ((unsigned)(slot) << 12) \
                          | ((tab) ? 0x8000u : 0u) | (((unsigned)(lh) & 0xfffu) << 16) \
                          | (((unsigned)(inset) & 0xfu) << 28)))
#define OVL_FONT_PX(f)    ((int)((uintptr_t)(f) & 0xfffu))
#define OVL_FONT_SLOT(f)  ((int)(((uintptr_t)(f) >> 12) & 7u))
#define OVL_FONT_TAB(f)   (((uintptr_t)(f) & 0x8000u) != 0)
#define OVL_FONT_LHPX(f)  ((int)(((uintptr_t)(f) >> 16) & 0xfffu))
#define OVL_FONT_INSET(f) ((int)(((uintptr_t)(f) >> 28) & 0xfu))

/* role's font at ui scale s: its em (floors applied), its line box on the
 * grid of nv2a_ovl_unit(s) grown to hold the face (D2), and the glyph
 * inset. Reads the face's metrics, so it needs no bake. */
mu_Font nv2a_ovl_role_font(int role, float s, int tab);

/* Bakes Regular at the text slots' ems for out_h lines into a coverage
 * atlas, with the symbol faces when symbols (the menu layer draws them),
 * expands it to premultiplied white, and logs the atlas line. Init
 * thread only, before any layer publishes. Returns 0 or -1. */
int nv2a_ovl_font_bake(uint32_t out_h, int symbols);
/* Whether the atlas holds the symbol faces. */
int nv2a_ovl_font_symbols(void);
void nv2a_ovl_font_free(void);
const struct nv2a_ovl_atlas *nv2a_ovl_font_atlas(void);   /* NULL before a bake */

/* microui's callbacks. */
int nv2a_ovl_text_width(mu_Font font, const char *str, int len);
/* The line box: the role's lh, or the face's box rounded up. */
int nv2a_ovl_text_height(mu_Font font);
/* The baseline of a line of font whose box is lh tall at line_top (D2):
 * the face's box centred in the line, then its ascent, on a whole pixel.
 * Every run of a row takes the row's, so mixed sizes share it. */
int nv2a_ovl_text_baseline(mu_Font font, int line_top, int lh);
/* The face's ascender-to-descender box of font in pixels (the ctests'
 * glyph-in-line check). */
float nv2a_ovl_font_box(mu_Font font);

/* The UV of the atlas's white texel, for solid fills. */
void nv2a_ovl_font_white_uv(float *u, float *v);

/* One glyph's quad for code point cp drawn with font at pen (x, baseline
 * y); advances *x. Returns 0 for a glyph with no ink (a space). */
struct nv2a_ovl_quad { float x0, y0, x1, y1, u0, v0, u1, v1; };
int nv2a_ovl_font_glyph(mu_Font font, uint32_t cp, float *x, float y,
                        struct nv2a_ovl_quad *q);

/* UTF-8 to a code point; advances *s, stops at end. 0xFFFD for a bad
 * sequence. */
uint32_t nv2a_ovl_utf8_next(const char **s, const char *end);

/* The symbol faces baked beside the text (overlay-revamp D7, D8): the
 * Lucide icon subset and the input glyphs (third_party/kenney-input), each
 * at the glyph boxes the menu draws them in (4u, 5u and 6u for the icons,
 * 4u, 5u and twice 5u for the rebinding prompt's input glyphs). */
enum { OVL_FACE_ICONS, OVL_FACE_INPUT, OVL_FACES };
#define OVL_SYM_SIZES 3
/* Whether face has a glyph for cp; needs no bake, and is 0 once a bake
 * left the symbol faces out. */
int nv2a_ovl_font_has_symbol(int face, uint32_t cp);
/* The quad of cp in face centred in the box of box pixels at (x, y),
 * from the nearest baked size. Returns 0 when the face lacks cp or no
 * atlas is baked. */
int nv2a_ovl_font_symbol(int face, uint32_t cp, float x, float y, float box,
                         struct nv2a_ovl_quad *q);

/* ── Custom microui commands: rounded rects, images, cursors, glyphs ── */

enum {
    OVL_CMD_RRECT = MU_COMMAND_MAX,
    OVL_CMD_IMAGE,
    OVL_CMD_CURSOR,
    OVL_CMD_GLYPH,      /* a symbol from a face of the atlas (nv2a_overlay_glyph.h) */
};
enum { OVL_CURSOR_ARROW, OVL_CURSOR_DOT };

/* A filled rounded rect. feather is the width of the alpha ramp centred
 * on the edge: 1 for a crisp antialiased edge, the shadow size for a
 * soft shadow. */
void nv2a_ovl_ui_rrect(mu_Context *ctx, mu_Rect r, int radius, float feather,
                       mu_Color c);
/* The panel's soft shadow under r (R8 shadow token). */
void nv2a_ovl_ui_shadow(mu_Context *ctx, mu_Rect r, int radius, int size,
                        float alpha);
void nv2a_ovl_ui_image(mu_Context *ctx, mu_Rect r, uint16_t tex, mu_Color tint);
/* A cursor with its hotspot at (x, y), size pixels tall. */
void nv2a_ovl_ui_cursor(mu_Context *ctx, int style, int x, int y, int size,
                        mu_Color fill, mu_Color edge);
/* The symbol cp of face (OVL_FACE_*) centred in r, a square of the
 * smaller side; nv2a_ovl_ui_glyph is the public way in. */
void nv2a_ovl_ui_symbol(mu_Context *ctx, int face, uint32_t cp, mu_Rect r, mu_Color c);

/* A finished microui frame into a draw list. Returns 1 when the list was
 * cut at a command boundary for want of room, else 0. */
int nv2a_ovl_convert(mu_Context *ctx, struct nv2a_ovl_build *b);

/* ── UI contexts and the presenter's pages (nv2a_overlay_ui.c) ── */

mu_Context *nv2a_ovl_ui_new(void);         /* mu_init and the callbacks */
/* Compose the STATS strip / the TOAST stack into their layers. */
struct nv2a_ovl_toast_view { const char *text; };
void nv2a_ovl_compose_stats(mu_Context *ctx, uint32_t out_w, uint32_t out_h,
                            const char *line, int spike);
/* The STATS layer whole: the stats line (NULL: off) in the top right
 * corner, netplay's connection line (NULL: none) under it, or in its place
 * when it is off, led by a dot in its level's colour (0 good, 1 fair,
 * 2 poor, 3 alert, which also turns the text). compose_stats is this with
 * no connection line. */
void nv2a_ovl_compose_strip(mu_Context *ctx, uint32_t out_w, uint32_t out_h, const char *line,
                            int spike, const char *net, int net_level);
void nv2a_ovl_compose_toasts(mu_Context *ctx, uint32_t out_w, uint32_t out_h,
                             const char *const *lines, int n);
/* The strip's text, from the stats counters. *spike is set when the
 * worst frame of the last second is a spike. */
void nv2a_ovl_stats_line(char *out, size_t n, const char *presenter, int *spike);

/* ── Core (nv2a_overlay.c), for the ui file ── */

mu_Context *nv2a_ovl_ctx(enum nv2a_overlay_layer l);
uint64_t nv2a_ovl_now_ns(void);             /* monotonic */

/* ── The CPU reference rasteriser (nv2a_overlay_ref.c; ctests only) ──
 *
 * Draws lists into a premultiplied RGBA8 picture of w x h as a presenter
 * would: scaled from the list's placement to w x h, scissored, bilinear
 * atlas samples, premultiplied "over". The GPU presenters are checked
 * against it by eye in window shots; the ctests check its checksum. */
void nv2a_ovl_ref_draw(uint32_t *dst, int w, int h, const struct nv2a_ovl_list *l,
                       const struct nv2a_ovl_atlas *a);

/* ── The touch layer's pieces (nv2a_overlay_touch.c) ── */

struct nv2a_ovl_touch_stats {
    uint64_t draws;             /* nv2a_overlay_touch_draw calls with a snapshot */
    uint64_t builds;            /* pieces built (a control, a stick's base or knob) */
    uint64_t hits;              /* pieces reused as they were */
    uint64_t publishes;         /* lists published */
    uint64_t skips;             /* draws that changed nothing: no list */
};
void nv2a_ovl_touch_stats(struct nv2a_ovl_touch_stats *st);
/* ctest only: on, every draw builds the list directly, shape by shape,
 * with sinf/cosf per point (the build before the cache), and leaves the
 * pieces as they were, so a test can check each cached list against
 * it. */
void nv2a_ovl_touch_direct_for_test(int on);
/* ctest only: a piece build room of vtx vertices (0: the stock 4096), so
 * a piece that does not fit takes the direct path. */
void nv2a_ovl_touch_room_for_test(uint32_t vtx);
/* ctest only: the pieces and the counters freed and zeroed. */
void nv2a_ovl_touch_reset_for_test(void);

#endif /* NV2A_OVERLAY_INT_H */
