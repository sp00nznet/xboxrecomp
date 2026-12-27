/*
 * overlay_theme: the game colour theme (overlay-menu-rework D9).
 *
 *   guards    every seed below, hostile ones first (a yellow accent, a
 *             white tint, a grey accent): each D8 guard holds over a white
 *             and a black frame behind the panel, or a token it names
 *             fell back to stock and a trace line says so
 *   pins      the solved colours of fixed seeds; the CLI's Python mirror
 *             (xbr enhance overlay, tests/test_enhance_overlay.py) pins the
 *             same values, so the two cannot drift apart
 *   stock     no resolve touches the stock theme, and stock is in force
 *             until a theme is set and again after NULL
 *   status    no status colour ships under its guard: a close pair is
 *             pushed apart (the yellow seed's bad on sel_fill), and a set
 *             that cannot pass fails the seeds, which fall through
 *   worst     the guards' measure takes the lower of the white and the
 *             black frame (a dark colour on the panel is limited by black)
 *   vetoed    the fallbacks no 8-bit seed reaches: a dense grid (every
 *             17th level of each channel under twelve tints, 49152 seeds)
 *             has no fallback at all and its lines top out at L .63, under
 *             the .72 ceiling. nv2a_ovl_theme_veto fails a token's guards
 *             for one seed: the accent and the status set falling through,
 *             keycap_ink back at stock with its line, and the line at its
 *             ceiling. Two accent-side guards, text on sel_fill and
 *             text_dim on hover, never bind on that grid either (dropping
 *             one changes no colour of any seed): they stay as D8's table
 *             has them, and check_guards holds every solved theme to them
 *   sources   the built-in preset, a theme.toml, the config's accent, and
 *             D9's order with a source whose accent fails falling through
 *   start     enhance_theme_start: stock by default; game puts the preset
 *             in force; a theme.toml under <dir>/enhance/overlay/ when the
 *             preset fails
 *
 * Seeds are synthetic: no game's colours are read here.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "enhance_theme.h"
#include "nv2a_overlay_int.h"
#include "nv2a_tex_pack.h"
#include "recomp_env.h"

static int fails;

#define CHECK(cond, ...) do { \
    if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* The runtime's pieces the overlay files read. */
int xbox_PacingMode(void) { return 1; }
unsigned nv2a_host_render_scale(void) { return 2; }
uint64_t nv2a_tex_pack_hits(void) { return 7; }
uint64_t nv2a_tex_pack_top_hits(void) { return 3; }
uint64_t nv2a_tex_pack_stock_hits(void) { return 0; }
uint64_t nv2a_tex_pack_stock_top_hits(void) { return 0; }
uint64_t nv2a_tex_pack_miss_total(void) { return 7; }

/* enhance_theme.c's config and folders, set per case. */
static const char *s_cfg_theme = "stock", *s_cfg_accent = "";
static char s_dir[512];
int enhance_cfg_choice(const char *key, const char *const *choices, int def)
{
    (void)key;
    for (int i = 0; choices[i]; i++)
        if (!strcmp(choices[i], s_cfg_theme))
            return i;
    return def;
}
const char *enhance_cfg_string(const char *key, const char *def)
{
    return !strcmp(key, "overlay.accent") ? s_cfg_accent : def;
}
int xbox_enhance_pack_dirs(char *user, char *exe, size_t n)
{
    snprintf(user, n, "%s/textures", s_dir);
    snprintf(exe, n, "%s/none/textures", s_dir);
    return 0;
}

/* ── the guards, written apart from the solver's ── */

static double lin(int c)
{
    double v = c / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}
static double lum(mu_Color c) { return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b); }
static double ratio(mu_Color a, mu_Color b)
{
    double x = lum(a), y = lum(b);
    return x > y ? (x + 0.05) / (y + 0.05) : (y + 0.05) / (x + 0.05);
}
static double ok_l(mu_Color c)
{
    double r = lin(c.r), g = lin(c.g), b = lin(c.b);
    double l = cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    double m = cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    double s = cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    return 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
}
static mu_Color over(mu_Color c, mu_Color under)
{
    mu_Color o;
    o.r = (unsigned char)((c.r * c.a + under.r * (255 - c.a) + 127) / 255);
    o.g = (unsigned char)((c.g * c.a + under.g * (255 - c.a) + 127) / 255);
    o.b = (unsigned char)((c.b * c.a + under.b * (255 - c.a) + 127) / 255);
    o.a = 255;
    return o;
}

#define B(t) (1u << NV2A_OVL_TOK_##t)
#define ACC B(ACCENT)
/* The line of #E0533A/#5A3020 held at its .72 ceiling (the LINE veto). */
#define LINE_AT_CEILING 0xB99E94u

/* "No fill": the guard's background is the panel. */
static const mu_Color k_panel_t = { 0, 0, 0, 0 };

static const char *s_seed;
static unsigned s_fell;

/* A guard holds, or one of the tokens it names (bits) fell back. */
static void guard(const char *what, const char *fr, mu_Color fg, mu_Color bg, double min,
                  unsigned bits)
{
    double r = ratio(fg, bg);
    CHECK(r >= min || (s_fell & bits), "%s: %s over a %s frame %.2f:1 under %.1f:1, kept",
          s_seed, what, fr, r, min);
}

static void check_guards(const struct nv2a_ovl_theme *t)
{
    static const mu_Color k_frame[2] = { { 255, 255, 255, 255 }, { 0, 0, 0, 255 } };
    static const char *const k_name[2] = { "white", "black" };
    const mu_Color st[3] = { t->warn, t->bad, t->good };
    const unsigned sb[3] = { B(WARN), B(BAD), B(GOOD) };
    CHECK(t->surface.a >= OVL_SURFACE_ALPHA_MIN, "%s: surface alpha %d", s_seed, t->surface.a);
    for (int i = 0; i < 2; i++) {
        const char *fr = k_name[i];
        mu_Color panel = over(t->surface, k_frame[i]);
        mu_Color raised = over(t->surface_2, panel);
        mu_Color sel = over(t->sel_fill, panel), hov = over(t->hover, panel);
        mu_Color wash = over(t->accent_wash, panel), soft = over(t->accent_soft, panel);
        mu_Color acc = over(t->accent, panel);
        guard("text on surface", fr, t->text, panel, 7.0, B(TEXT));
        guard("text on surface_2", fr, t->text, raised, 7.0, B(TEXT));
        guard("text on sel_fill", fr, t->text, sel, 4.5, B(TEXT) | ACC);
        guard("text on hover", fr, t->text, hov, 4.5, B(TEXT));
        guard("text on a focused button", fr, t->text, wash, 4.5, B(TEXT) | ACC);
        guard("text on a latched button", fr, t->text, soft, 4.5, B(TEXT) | ACC);
        guard("text_dim on surface", fr, t->text_dim, panel, 4.5, B(TEXT_DIM));
        guard("text_dim on surface_2", fr, t->text_dim, raised, 4.5, B(TEXT_DIM));
        guard("text_dim on sel_fill", fr, t->text_dim, sel, 4.5, B(TEXT_DIM) | ACC);
        guard("text_dim on hover", fr, t->text_dim, hov, 4.5, B(TEXT_DIM));
        guard("accent as text on surface", fr, t->accent, panel, 4.5, ACC);
        guard("accent as text on surface_2", fr, t->accent, raised, 4.5, ACC);
        guard("header_text on surface", fr, t->header_text, panel, 4.5, ACC | B(TEXT));
        guard("focus_ring on surface", fr, t->focus_ring, panel, 3.0, ACC);
        guard("focus_ring on sel_fill", fr, t->focus_ring, sel, 3.0, ACC);
        guard("on_accent on accent", fr, t->on_accent, acc, 4.5, ACC);
        guard("line on surface", fr, t->line, panel, 3.0, B(LINE));
        guard("keycap_ink on a text cap", fr, over(t->keycap_ink, t->text), t->text, 4.5,
              B(KEYCAP_INK) | B(TEXT));
        guard("keycap_ink on a text_dim cap", fr, over(t->keycap_ink, t->text_dim), t->text_dim,
              4.5, B(KEYCAP_INK) | B(TEXT_DIM));
        for (int k = 0; k < 3; k++) {
            guard("status on surface", fr, st[k], panel, 4.5, sb[k]);
            if (k == 2)
                guard("good on surface_2", fr, st[k], raised, 4.5, sb[k]);
            else
                guard("status on sel_fill", fr, st[k], sel, 4.5, sb[k] | ACC);
        }
    }
    for (int a = 0; a < 3; a++)
        for (int b = a + 1; b < 3; b++)
            CHECK(fabs(ok_l(st[a]) - ok_l(st[b])) >= 0.08 || (s_fell & (sb[a] | sb[b])),
                  "%s: status %d and %d OKLab dL %.3f", s_seed, a, b,
                  fabs(ok_l(st[a]) - ok_l(st[b])));
    /* The derived alphas of D8. */
    CHECK(t->scrim.a == OVL_ALPHA_SCRIM && t->backdrop.a == OVL_ALPHA_BACKDROP
              && t->popup.a == OVL_ALPHA_OPAQUE,
          "%s: scrim, backdrop or popup alpha", s_seed);
    CHECK(t->accent_wash.a == OVL_ALPHA_WASH && t->accent_soft.a == OVL_ALPHA_SOFT,
          "%s: wash or soft alpha", s_seed);
}

/* ── the trace lines ── */

static char s_lines[16][256];
static int s_nlines;

static void collect(void *user, const char *line)
{
    (void)user;
    if (s_nlines < 16)
        snprintf(s_lines[s_nlines++], sizeof s_lines[0], "%s", line);
}

static int line_names(const char *token)
{
    char want[64];
    snprintf(want, sizeof want, "theme: %s falls back to stock", token);
    for (int i = 0; i < s_nlines; i++)
        if (strstr(s_lines[i], want))
            return 1;
    return 0;
}

static unsigned hex(mu_Color c) { return (unsigned)c.r << 16 | (unsigned)c.g << 8 | c.b; }

/* ── guards and pins ── */

/* accent, tint -> accent, surface, sel_fill, line, text, text_dim,
 * on_accent, warn, good, bad, and the fallback bits. 0 pins print the value
 * (an unpinned seed fails). The CLI's tests/test_enhance_overlay.py pins
 * the same rows. */
static const struct {
    uint32_t accent, tint;
    uint32_t want[10];
    unsigned fell;
} k_seeds[] = {
    /* Hostile: a yellow accent on a yellow tint. Stock's bad (#FF7A7A) is
     * under 4.5:1 on its sel_fill, so bad climbs into warn's lightness:
     * warn is pushed up to the spacing over it, and neither falls back. */
    { 0xFFFF00, 0xFFFF00,
      { 0xD0D000, 0x131302, 0x40410A, 0x898A72, 0xECEDE6, 0xAEAF9F, 0x000000, 0xFFBA55, 0x4AA761,
        0xFF8685 },
      0 },
    /* Hostile: a white tint (no hue) under a mid blue accent. */
    { 0x3A7BD5, 0xFFFFFF,
      { 0x4A8CE7, 0x121212, 0x273343, 0x7C7C7C, 0xECECEC, 0xADADAD, 0x000000, 0xFFB84F, 0x4AA761,
        0xFF7A7A },
      0 },
    /* Hostile: a grey accent and a grey tint (no chroma at all). */
    { 0x808080, 0x808080,
      { 0x8C8C8C, 0x121212, 0x333333, 0x7C7C7C, 0xECECEC, 0xADADAD, 0x000000, 0xFFB84F, 0x4AA761,
        0xFF7A7A },
      0 },
    /* Stock's own accent over stock's panel. */
    { 0x4FB3FF, 0x101418,
      { 0x4FB3FF, 0x0E1216, 0x253A4B, 0x7D8288, 0xE8EDF2, 0xA9AEB4, 0x000000, 0xFFB84F, 0x4AA761,
        0xFF7A7A },
      0 },
    /* A warm accent and tint. */
    { 0xE0533A, 0x5A3020,
      { 0xE95B42, 0x1E0C05, 0x4F251B, 0x8D746B, 0xF2EBE8, 0xBAA9A3, 0x000000, 0xFFB84F, 0x4AA761,
        0xFF7A7A },
      0 },
    /* A dark accent the solver must lighten. */
    { 0x203080, 0x203080,
      { 0x6C87DF, 0x0C1121, 0x283150, 0x737B91, 0xEAECF2, 0xA8ADBC, 0x000000, 0xFFB84F, 0x4AA761,
        0xFF7A7A },
      0 },
};

static void test_seeds(void)
{
    const struct nv2a_ovl_theme *stock = nv2a_ovl_theme_stock();
    struct nv2a_ovl_theme snap = *stock;
    for (size_t i = 0; i < sizeof k_seeds / sizeof k_seeds[0]; i++) {
        struct nv2a_ovl_theme t;
        char seed[64];
        unsigned got[10];
        int pinned = 0;
        snprintf(seed, sizeof seed, "#%06X/#%06X", (unsigned)k_seeds[i].accent,
                 (unsigned)k_seeds[i].tint);
        s_seed = seed;
        s_nlines = 0;
        s_fell = nv2a_ovl_theme_solve(&t, k_seeds[i].accent, k_seeds[i].tint, collect, NULL);
        check_guards(&t);
        /* A token that fell back says so, by name. */
        {
            static const char *const k_tok[] = { "accent", "text", "text_dim", "line",
                                                 "warn",   "bad",  "good",     "keycap_ink" };
            for (int k = 0; k < 8; k++)
                if (s_fell & (1u << k))
                    CHECK(line_names(k_tok[k]), "%s: %s fell back without its line", seed,
                          k_tok[k]);
        }
        for (int k = 0; k < s_nlines; k++)
            CHECK(strstr(s_lines[k], seed + 1) || strstr(s_lines[k], "seed accent #"),
                  "%s: a line without its seed: %s", seed, s_lines[k]);
        got[0] = hex(t.accent), got[1] = hex(t.surface), got[2] = hex(t.sel_fill);
        got[3] = hex(t.line), got[4] = hex(t.text), got[5] = hex(t.text_dim);
        got[6] = hex(t.on_accent), got[7] = hex(t.warn), got[8] = hex(t.good);
        got[9] = hex(t.bad);
        for (int k = 0; k < 10; k++)
            pinned |= k_seeds[i].want[k] != 0;
        if (!pinned) {
            printf("unpinned %s: { 0x%06X, 0x%06X, 0x%06X, 0x%06X, 0x%06X, 0x%06X, 0x%06X, "
                   "0x%06X, 0x%06X, 0x%06X }, 0x%X\n",
                   seed, got[0], got[1], got[2], got[3], got[4], got[5], got[6], got[7], got[8],
                   got[9], s_fell);
            for (int k = 0; k < s_nlines; k++)
                printf("  %s\n", s_lines[k]);
            fails++;
            continue;
        }
        for (int k = 0; k < 10; k++)
            CHECK(got[k] == k_seeds[i].want[k], "%s: colour %d #%06X, pinned #%06X", seed, k,
                  got[k], (unsigned)k_seeds[i].want[k]);
        CHECK(s_fell == k_seeds[i].fell, "%s: fell 0x%X, pinned 0x%X", seed, s_fell,
              k_seeds[i].fell);
    }
    CHECK(!memcmp(&snap, stock, sizeof snap), "a resolve moved the stock theme");
    s_seed = "";
}

/* The lower of the frames' ratios for fg on bg over t's panel, written
 * apart from the solver's. */
static double worst2(const struct nv2a_ovl_theme *t, mu_Color fg, mu_Color bg, int frame)
{
    static const mu_Color k_frame[2] = { { 255, 255, 255, 255 }, { 0, 0, 0, 255 } };
    mu_Color panel = over(t->surface, k_frame[frame]);
    mu_Color under = bg.a ? over(bg, panel) : panel;
    return ratio(over(fg, under), under);
}

static int any_line(const char *needle)
{
    for (int i = 0; i < s_nlines; i++)
        if (strstr(s_lines[i], needle))
            return 1;
    return 0;
}

/* ── status: nothing shipped under its guard ── */

static void test_status(void)
{
    struct nv2a_ovl_theme t;
    double r;
    /* The review's case: stock's bad is 4.20:1 on this sel_fill. */
    s_nlines = 0;
    CHECK(nv2a_ovl_theme_solve(&t, 0xFFFF00, 0xFFFF00, collect, NULL) == 0,
          "the yellow seed fell back");
    r = nv2a_ovl_theme_worst(&t, t.bad, t.sel_fill);
    CHECK(r >= 4.5, "yellow: bad on sel_fill %.2f:1 under 4.5:1", r);
    CHECK(fabs(ok_l(t.warn) - ok_l(t.bad)) >= 0.08, "yellow: warn and bad dL %.3f",
          fabs(ok_l(t.warn) - ok_l(t.bad)));
    {
        mu_Color stock_bad = nv2a_ovl_theme_stock()->bad;
        double was = nv2a_ovl_theme_worst(&t, stock_bad, t.sel_fill);
        CHECK(was < 4.5, "yellow: stock's bad passes on sel_fill (%.2f:1): the case is gone", was);
    }
    /* A status colour that cannot pass fails the seeds as a whole: the
     * three back at stock, a line each saying the source fails. */
    nv2a_ovl_theme_veto.tokens = B(BAD), nv2a_ovl_theme_veto.accent = 0xE0533A;
    s_nlines = 0;
    {
        unsigned f = nv2a_ovl_theme_solve(&t, 0xE0533A, 0x5A3020, collect, NULL);
        CHECK(f == (B(WARN) | B(BAD) | B(GOOD)) && (f & NV2A_OVL_THEME_REJECT),
              "a failed status set fell 0x%X", f);
        CHECK(any_line("theme: bad falls back to stock and fails the source: bad tops out"),
              "no line for the failed status set");
        CHECK(hex(t.warn) == hex(nv2a_ovl_theme_stock()->warn)
                  && hex(t.bad) == hex(nv2a_ovl_theme_stock()->bad)
                  && hex(t.good) == hex(nv2a_ovl_theme_stock()->good),
              "a failed status set is not stock's");
    }
    nv2a_ovl_theme_veto.tokens = 0;
}

/* ── worst: both frames ── */

static void test_worst(void)
{
    /* A dark colour on the panel: over black the panel is darker, so the
     * black frame is the lower ratio. No solved token is darker than the
     * panel, so no seed shows it; the measure is held here. */
    const struct nv2a_ovl_theme *st = nv2a_ovl_theme_stock();
    mu_Color dark = { 0, 0, 0, 255 }, light = { 230, 230, 230, 255 };
    double w = nv2a_ovl_theme_worst(st, dark, k_panel_t), wb = worst2(st, dark, k_panel_t, 1),
           ww = worst2(st, dark, k_panel_t, 0);
    CHECK(wb < ww && fabs(w - wb) < 1e-9, "dark on the panel: %.3f, black %.3f, white %.3f", w,
          wb, ww);
    w = nv2a_ovl_theme_worst(st, light, k_panel_t), wb = worst2(st, light, k_panel_t, 1),
    ww = worst2(st, light, k_panel_t, 0);
    CHECK(ww < wb && fabs(w - ww) < 1e-9, "light on the panel: %.3f, black %.3f, white %.3f", w,
          wb, ww);
}

/* ── the vetoed fallbacks ── */

static void test_vetoed(void)
{
    struct nv2a_ovl_theme t, plain;
    unsigned f;
    nv2a_ovl_theme_solve(&plain, 0xE0533A, 0x5A3020, NULL, NULL);

    /* The accent: stock's family, the bit, its line. */
    nv2a_ovl_theme_veto.tokens = ACC, nv2a_ovl_theme_veto.accent = 0xE0533A;
    s_nlines = 0;
    f = nv2a_ovl_theme_solve(&t, 0xE0533A, 0x5A3020, collect, NULL);
    CHECK(f == ACC, "accent veto fell 0x%X", f);
    CHECK(line_names("accent"), "no accent line");
    CHECK(hex(t.accent) == hex(nv2a_ovl_theme_stock()->accent)
              && hex(t.sel_fill) == hex(nv2a_ovl_theme_stock()->sel_fill),
          "a failed accent is not stock's");
    /* Only that seed: another is untouched. */
    CHECK(nv2a_ovl_theme_solve(&t, 0x3A7BD5, 0x5A3020, NULL, NULL) == 0, "the veto leaked");

    /* keycap_ink: back at stock, with its line. */
    nv2a_ovl_theme_veto.tokens = B(KEYCAP_INK);
    s_nlines = 0;
    f = nv2a_ovl_theme_solve(&t, 0xE0533A, 0x5A3020, collect, NULL);
    CHECK(f == B(KEYCAP_INK) && !(f & NV2A_OVL_THEME_REJECT), "keycap veto fell 0x%X", f);
    CHECK(hex(t.keycap_ink) == hex(nv2a_ovl_theme_stock()->keycap_ink)
              && hex(plain.keycap_ink) != hex(t.keycap_ink),
          "keycap_ink #%06X is not stock's", hex(t.keycap_ink));
    CHECK(line_names("keycap_ink"), "no keycap_ink line");
    /* Stock's keycap_ink is taken as failing too: the line says so. */
    CHECK(any_line("theme: keycap_ink falls back to stock and still breaks (seed accent "
                   "#E0533A tint #5A3020)"),
          "no \"still breaks\" line: %s", s_nlines ? s_lines[0] : "(none)");

    /* The line: climbs to its ceiling (L .72), says so, no fallback. */
    nv2a_ovl_theme_veto.tokens = B(LINE);
    s_nlines = 0;
    f = nv2a_ovl_theme_solve(&t, 0xE0533A, 0x5A3020, collect, NULL);
    CHECK(f == 0, "line veto fell 0x%X", f);
    CHECK(fabs(ok_l(t.line) - 0.72) < 0.01, "the line stopped at L %.3f, not its .72 ceiling",
          ok_l(t.line));
    CHECK(hex(t.line) == LINE_AT_CEILING, "line at its ceiling #%06X, pinned #%06X", hex(t.line),
          (unsigned)LINE_AT_CEILING);
    CHECK(any_line("theme: line on sel_fill") && any_line("at its ceiling"),
          "no ceiling line");
    nv2a_ovl_theme_veto.tokens = 0;
}

/* ── stock in force ── */

static void test_stock(void)
{
    struct nv2a_ovl_theme t;
    CHECK(nv2a_ovl_theme() == nv2a_ovl_theme_stock(), "stock is not in force at start");
    nv2a_ovl_theme_solve(&t, 0xE0533A, 0x5A3020, NULL, NULL);
    nv2a_overlay_set_theme(&t);
    CHECK(nv2a_ovl_theme() != nv2a_ovl_theme_stock(), "the set theme is not in force");
    CHECK(!memcmp(nv2a_ovl_theme(), &t, sizeof t), "the theme in force is not the one set");
    nv2a_overlay_set_theme(NULL);
    CHECK(nv2a_ovl_theme() == nv2a_ovl_theme_stock(), "NULL did not put stock back");
    /* The sizes are stock's in a game theme. */
    CHECK(t.radius == nv2a_ovl_theme_stock()->radius && t.font_body ==
              nv2a_ovl_theme_stock()->font_body && t.header_case ==
              nv2a_ovl_theme_stock()->header_case,
          "a game theme moved a size");
}

/* ── sources ── */

static void test_sources(void)
{
    uint32_t a = 0, t = 0;
    struct enhance_theme_seeds in;
    struct nv2a_ovl_theme out, want;
    char path[600], err[256];
    FILE *f;

    /* The preset as built (CMakeLists.txt: "E0533A,5A3020"). */
    CHECK(!strcmp(enhance_theme_preset(), "#E0533A,#5A3020"), "preset %s",
          enhance_theme_preset());
    CHECK(enhance_theme_parse_pair(enhance_theme_preset(), &a, &t) && a == 0xE0533A
              && t == 0x5A3020,
          "preset parse %06X %06X", (unsigned)a, (unsigned)t);
    CHECK(!enhance_theme_parse_pair("#E0533A", &a, &t), "half a pair parsed");
    CHECK(!enhance_theme_parse_pair("#E0533A,#5A302G", &a, &t), "a bad digit parsed");
    CHECK(!enhance_theme_parse_pair("", &a, &t), "an empty preset parsed");

    /* A theme.toml as the CLI writes it. */
    {
        char cmd[700];
        snprintf(cmd, sizeof cmd, "mkdir -p '%s/enhance/overlay'", s_dir);
        CHECK(system(cmd) == 0, "mkdir");
    }
    snprintf(path, sizeof path, "%s/enhance/overlay/theme.toml", s_dir);
    f = fopen(path, "w");
    CHECK(f != NULL, "open %s", path);
    if (f) {
        fputs("# xbr enhance overlay\n[overlay.theme]\naccent = \"#3A7BD5\"\n"
              "tint = \"#203040\"\n",
              f);
        fclose(f);
    }
    CHECK(enhance_theme_load_file(path, &a, &t, err, sizeof err) && a == 0x3A7BD5
              && t == 0x203040,
          "theme.toml: %s", err);
    f = fopen(path, "w");
    if (f) {
        fputs("[overlay.theme]\naccent = \"blue\"\n", f);
        fclose(f);
    }
    CHECK(!enhance_theme_load_file(path, &a, &t, err, sizeof err) && strstr(err, "#RRGGBB"),
          "a bad theme.toml loaded");

    /* D9's order: config, preset, file. The config's tint is the next
     * source's. */
    memset(&in, 0, sizeof in);
    in.has[ENHANCE_THEME_PRESET] = 1, in.accent[1] = 0xE0533A, in.tint[1] = 0x5A3020;
    in.has[ENHANCE_THEME_FILE] = 1, in.accent[2] = 0x3A7BD5, in.tint[2] = 0x203040;
    CHECK(enhance_theme_resolve(&in, &out, NULL, NULL) == ENHANCE_THEME_PRESET, "preset first");
    nv2a_ovl_theme_solve(&want, 0xE0533A, 0x5A3020, NULL, NULL);
    CHECK(!memcmp(&out, &want, sizeof out), "the preset's theme");
    in.has[ENHANCE_THEME_CONFIG] = 1, in.accent[0] = 0x4FB3FF;
    CHECK(enhance_theme_resolve(&in, &out, NULL, NULL) == ENHANCE_THEME_CONFIG, "config first");
    nv2a_ovl_theme_solve(&want, 0x4FB3FF, 0x5A3020, NULL, NULL);
    CHECK(!memcmp(&out, &want, sizeof out), "the config's accent takes the preset's tint");
    in.has[ENHANCE_THEME_CONFIG] = 0;
    /* A preset whose accent fails falls through to the file, and one
     * whose status set fails does too (NV2A_OVL_THEME_REJECT). */
    for (int k = 0; k < 2; k++) {
        nv2a_ovl_theme_veto.tokens = k ? B(GOOD) : ACC, nv2a_ovl_theme_veto.accent = 0xE0533A;
        CHECK(enhance_theme_resolve(&in, &out, NULL, NULL) == ENHANCE_THEME_FILE,
              "a failed preset (%s) did not fall through", k ? "status" : "accent");
        nv2a_ovl_theme_solve(&want, 0x3A7BD5, 0x203040, NULL, NULL);
        CHECK(!memcmp(&out, &want, sizeof out), "the fall-through is not the file's theme");
        /* Every source failing: stock. */
        in.has[ENHANCE_THEME_FILE] = 0;
        CHECK(enhance_theme_resolve(&in, &out, NULL, NULL) == -1
                  && !memcmp(&out, nv2a_ovl_theme_stock(), sizeof out),
              "a lone failed preset is not stock");
        in.has[ENHANCE_THEME_FILE] = 1;
    }
    nv2a_ovl_theme_veto.tokens = 0;
    in.has[ENHANCE_THEME_PRESET] = 0;
    CHECK(enhance_theme_resolve(&in, &out, NULL, NULL) == ENHANCE_THEME_FILE, "file last");
    memset(&in, 0, sizeof in);
    CHECK(enhance_theme_resolve(&in, &out, NULL, NULL) == -1
              && !memcmp(&out, nv2a_ovl_theme_stock(), sizeof out),
          "no source is stock");
}

/* ── start ── */

static void test_start(void)
{
    char path[600];
    struct nv2a_ovl_theme want;
    /* No theme.toml: the preset alone. */
    snprintf(path, sizeof path, "%s/enhance/overlay/theme.toml", s_dir);
    remove(path);

    s_cfg_theme = "stock", s_cfg_accent = "#3A7BD5";
    enhance_theme_start();
    CHECK(nv2a_ovl_theme() == nv2a_ovl_theme_stock(), "stock with an accent set is not stock");

    s_cfg_theme = "game", s_cfg_accent = "";
    enhance_theme_start();
    nv2a_ovl_theme_solve(&want, 0xE0533A, 0x5A3020, NULL, NULL);
    CHECK(!memcmp(nv2a_ovl_theme(), &want, sizeof want), "game is not the preset's theme");

    s_cfg_accent = "#3A7BD5";
    enhance_theme_start();
    nv2a_ovl_theme_solve(&want, 0x3A7BD5, 0x5A3020, NULL, NULL);
    CHECK(!memcmp(nv2a_ovl_theme(), &want, sizeof want), "game with an accent");

    s_cfg_accent = "teal";
    enhance_theme_start();
    nv2a_ovl_theme_solve(&want, 0xE0533A, 0x5A3020, NULL, NULL);
    CHECK(!memcmp(nv2a_ovl_theme(), &want, sizeof want), "a bad accent is not skipped");

    /* A theme.toml under <dir>/enhance/overlay/, the preset failing and no
     * accent: the file's theme. */
    {
        FILE *f = fopen(path, "w");
        CHECK(f != NULL, "open %s", path);
        if (f) {
            fputs("[overlay.theme]\naccent = \"#3A7BD5\"\ntint = \"#203040\"\n", f);
            fclose(f);
        }
    }
    s_cfg_accent = "";
    nv2a_ovl_theme_veto.tokens = ACC, nv2a_ovl_theme_veto.accent = 0xE0533A;
    enhance_theme_start();
    nv2a_ovl_theme_veto.tokens = 0;
    nv2a_ovl_theme_solve(&want, 0x3A7BD5, 0x203040, NULL, NULL);
    CHECK(!memcmp(nv2a_ovl_theme(), &want, sizeof want), "theme.toml was not found");
    CHECK(enhance_theme_unavailable() == NULL, "unavailable with a preset and a file");
    /* The live switch: stock and back. */
    CHECK(enhance_theme_apply(0) == -1 && nv2a_ovl_theme() == nv2a_ovl_theme_stock(),
          "apply(0) is not stock");
    CHECK(enhance_theme_apply(1) == ENHANCE_THEME_PRESET, "apply(1) is not the preset");
    remove(path);
    nv2a_overlay_set_theme(NULL);
}

int main(void)
{
    const char *tmp = getenv("TMPDIR");
    snprintf(s_dir, sizeof s_dir, "%s/overlay_theme_%d", tmp && *tmp ? tmp : "/tmp",
             (int)getpid());
    test_stock();
    test_seeds();
    test_status();
    test_worst();
    test_vetoed();
    test_sources();
    test_start();
    {
        char cmd[700];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", s_dir);
        if (system(cmd) != 0)
            fails++;
    }
    printf("%s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
}
