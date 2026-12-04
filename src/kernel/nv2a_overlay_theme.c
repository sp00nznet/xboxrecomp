/*
 * nv2a_overlay_theme.c - the game colour theme (overlay-menu-rework D9):
 * every colour of the overlay derived from two seeds, an accent and a tint
 * hue, and held to D8's contrast guards.
 *
 * Pure: no state, no environment. The caller (enhance_theme.c) picks the
 * seeds, says where a fallback line goes, and publishes the result with
 * nv2a_overlay_set_theme. The CLI's palette tool (xbr enhance overlay)
 * runs a Python mirror of this file to print the colours a seed gives;
 * this file stays the authority, and both tests pin the same seeds.
 *
 * The panels are translucent, so every guard is checked over the two
 * worst frames a game can put behind them: the surface at its alpha over
 * white and over black. A token that cannot meet its guards falls back to
 * its stock value, alone, and says why.
 */
#include "nv2a_overlay_int.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ── Colour spaces: sRGB bytes, linear light, OKLab (Ottosson) ── */

struct ok { double l, a, b; };

static double lin(int c)
{
    double v = c / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static double unlin(double v)
{
    return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}

static struct ok to_ok(mu_Color c)
{
    double r = lin(c.r), g = lin(c.g), b = lin(c.b);
    double l = cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    double m = cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    double s = cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    struct ok o = {
        0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
        1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
        0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s,
    };
    return o;
}

/* OKLCH to linear sRGB; 0 when a channel leaves [0, 1] (out of gamut). */
static int ok_lin(double L, double C, double H, double rgb[3])
{
    double a = C * cos(H), b = C * sin(H);
    double l = L + 0.3963377774 * a + 0.2158037573 * b;
    double m = L - 0.1055613458 * a - 0.0638541728 * b;
    double s = L - 0.0894841775 * a - 1.2914855480 * b;
    l = l * l * l, m = m * m * m, s = s * s * s;
    rgb[0] = 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s;
    rgb[1] = -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s;
    rgb[2] = -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s;
    for (int i = 0; i < 3; i++)
        if (rgb[i] < -1e-7 || rgb[i] > 1.0 + 1e-7)
            return 0;
    return 1;
}

static unsigned char byte_of(double v)
{
    double s = unlin(v < 0 ? 0 : v > 1 ? 1 : v) * 255.0 + 0.5;
    return (unsigned char)(s < 0 ? 0 : s > 255 ? 255 : s);
}

/* OKLCH to sRGB at alpha a: the hue and lightness held, the chroma cut
 * (bisection) until the colour is in gamut, the way D9 maps an accent. */
static mu_Color from_oklch(double L, double C, double H, int a)
{
    double rgb[3], lo = 0, hi = C;
    mu_Color c;
    if (L < 0)
        L = 0;
    if (L > 1)
        L = 1;
    if (!ok_lin(L, C, H, rgb)) {
        for (int i = 0; i < 24; i++) {
            double mid = (lo + hi) / 2;
            if (ok_lin(L, mid, H, rgb))
                lo = mid;
            else
                hi = mid;
        }
        ok_lin(L, lo, H, rgb);
    }
    c.r = byte_of(rgb[0]), c.g = byte_of(rgb[1]), c.b = byte_of(rgb[2]);
    c.a = (unsigned char)a;
    return c;
}

/* ── Contrast (WCAG 2), on the colours the presenters blend in 8 bits ── */

static double lum(mu_Color c)
{
    return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b);
}

static double ratio(mu_Color a, mu_Color b)
{
    double x = lum(a), y = lum(b);
    return x > y ? (x + 0.05) / (y + 0.05) : (y + 0.05) / (x + 0.05);
}

/* c drawn over an opaque under, rounded as the 8-bit presenters blend. */
static mu_Color over(mu_Color c, mu_Color under)
{
    mu_Color o;
    o.r = (unsigned char)((c.r * c.a + under.r * (255 - c.a) + 127) / 255);
    o.g = (unsigned char)((c.g * c.a + under.g * (255 - c.a) + 127) / 255);
    o.b = (unsigned char)((c.b * c.a + under.b * (255 - c.a) + 127) / 255);
    o.a = 255;
    return o;
}

/* a over b at k (0..1) in sRGB bytes, opaque: how sel_fill is made. */
static mu_Color mix(mu_Color a, mu_Color b, double k)
{
    mu_Color o;
    o.r = (unsigned char)(a.r * k + b.r * (1 - k) + 0.5);
    o.g = (unsigned char)(a.g * k + b.g * (1 - k) + 0.5);
    o.b = (unsigned char)(a.b * k + b.b * (1 - k) + 0.5);
    o.a = OVL_ALPHA_OPAQUE;
    return o;
}

static const mu_Color k_frame[2] = { { 255, 255, 255, 255 }, { 0, 0, 0, 255 } };

/* fg on bg, where bg is drawn over the panel and the panel over each of
 * the two frames: the lower of the two ratios. fg is opaque text or a
 * line; a translucent fg is composited over the same stack. */
double nv2a_ovl_theme_worst(const struct nv2a_ovl_theme *t, mu_Color fg, mu_Color bg)
{
    double w = 1e9;
    for (int i = 0; i < 2; i++) {
        mu_Color panel = over(t->surface, k_frame[i]);
        mu_Color under = bg.a ? over(bg, panel) : panel;
        double r = ratio(over(fg, under), under);
        if (r < w)
            w = r;
    }
    return w;
}

#define worst nv2a_ovl_theme_worst

struct nv2a_ovl_theme_veto nv2a_ovl_theme_veto;

/* "No fill": the guard's background is the panel itself. */
static const mu_Color k_panel = { 0, 0, 0, 0 };

/* ── The guards, per token (D8's table, as the overlay ctest checks
 * stock) ── */

struct miss {
    const char *guard;
    double got, min;
};

static int need(struct miss *m, const char *guard, double got, double min)
{
    if (got >= min)
        return 1;
    if (m && (!m->guard || got / min < m->got / m->min))
        m->guard = guard, m->got = got, m->min = min;
    return 0;
}

/* accent and what is made from it: sel_fill, the washes, the ring and
 * the knob. text and text_dim on sel_fill are here too: sel_fill moves
 * with the accent. */
static int accent_ok(const struct nv2a_ovl_theme *t, struct miss *m)
{
    int ok = 1;
    ok &= need(m, "accent as text on surface", worst(t, t->accent, k_panel), 4.5);
    ok &= need(m, "accent as text on surface_2", worst(t, t->accent, t->surface_2), 4.5);
    ok &= need(m, "focus_ring on sel_fill", worst(t, t->focus_ring, t->sel_fill), 3.0);
    ok &= need(m, "on_accent on accent", worst(t, t->on_accent, t->accent), 4.5);
    ok &= need(m, "text on sel_fill", worst(t, t->text, t->sel_fill), 4.5);
    ok &= need(m, "text_dim on sel_fill", worst(t, t->text_dim, t->sel_fill), 4.5);
    ok &= need(m, "text on a focused button", worst(t, t->text, t->accent_wash), 4.5);
    ok &= need(m, "text on a latched button", worst(t, t->text, t->accent_soft), 4.5);
    return ok;
}

static int text_ok(const struct nv2a_ovl_theme *t, struct miss *m)
{
    int ok = 1;
    ok &= need(m, "text on surface", worst(t, t->text, k_panel), 7.0);
    ok &= need(m, "text on surface_2", worst(t, t->text, t->surface_2), 7.0);
    ok &= need(m, "text on hover", worst(t, t->text, t->hover), 4.5);
    return ok;
}

static int dim_ok(const struct nv2a_ovl_theme *t, struct miss *m)
{
    int ok = 1;
    ok &= need(m, "text_dim on surface", worst(t, t->text_dim, k_panel), 4.5);
    ok &= need(m, "text_dim on surface_2", worst(t, t->text_dim, t->surface_2), 4.5);
    ok &= need(m, "text_dim on hover", worst(t, t->text_dim, t->hover), 4.5);
    return ok;
}

/* D8's status guards, as the overlay ctest holds stock to them: warn and
 * bad mark a selected row's words too, good fills the raised meters. */
static int status_ok(const struct nv2a_ovl_theme *t, int which, mu_Color c, struct miss *m)
{
    int ok = need(m, "status on surface", worst(t, c, k_panel), 4.5);
    if (which == NV2A_OVL_TOK_GOOD)
        ok &= need(m, "good on surface_2", worst(t, c, t->surface_2), 4.5);
    else
        ok &= need(m, "status on sel_fill", worst(t, c, t->sel_fill), 4.5);
    return ok;
}

/* A key cap's label: the panel's colour on a light cap (G:160-169). */
static int keycap_ok(const struct nv2a_ovl_theme *t, struct miss *m)
{
    int ok = need(m, "keycap_ink on a text cap", worst(t, over(t->keycap_ink, t->text), t->text),
                  4.5);
    ok &= need(m, "keycap_ink on a text_dim cap",
               worst(t, over(t->keycap_ink, t->text_dim), t->text_dim), 4.5);
    return ok;
}

/* ── The solver ── */

/* D9's surface lightnesses: the panel, a raised fill, the hover, a rule
 * and the line's start (it climbs to its guard). */
#define L_SURFACE   0.18
#define L_SURFACE_2 0.24
#define L_HOVER     0.32
#define L_RULE      0.32
#define L_LINE      0.52
/* The highest the line climbs: past it, an outline reads as a second
 * text colour. */
#define L_LINE_MAX  0.72
/* A tinted surface keeps the panel near grey: under .035, and under a
 * quarter of the accent's chroma so a dull accent gets a duller panel. */
#define C_SURFACE_MAX 0.035
/* sel_fill: the accent at 18% over surface_2, as stock's #243A4E is. */
#define SEL_MIX 0.18
/* The accent's lightness search: steps over the range a readable accent
 * on a dark panel can have. Every accent guard is checked at each step,
 * since they bound it from both sides (a lighter accent reads better on
 * the panel, while text on the washes and sel_fill made from it reads
 * worse): the passing step nearest the seed's own lightness wins. */
#define L_ACC_LO   0.30
#define L_ACC_HI   0.98
#define L_ACC_STEP 0.0025
/* The status colours' pairwise OKLab lightness gap (D8). */
#define STATUS_DL 0.08

static double hue_of(struct ok o) { return atan2(o.b, o.a); }
static double chroma_of(struct ok o) { return sqrt(o.a * o.a + o.b * o.b); }

static mu_Color rgb_col(uint32_t rgb, int a)
{
    mu_Color c = { (unsigned char)(rgb >> 16), (unsigned char)(rgb >> 8), (unsigned char)rgb,
                   (unsigned char)a };
    return c;
}

struct solve {
    struct nv2a_ovl_theme *t;
    const struct nv2a_ovl_theme *stock;
    uint32_t accent, tint;
    nv2a_ovl_theme_log log;
    void *user;
    unsigned fell;
};

static int vetoed(const struct solve *s, int token)
{
    return (nv2a_ovl_theme_veto.tokens >> token & 1u) && nv2a_ovl_theme_veto.accent == s->accent;
}

static void say(struct solve *s, int token, const char *name, const struct miss *m,
                const char *how)
{
    char line[320];
    s->fell |= 1u << token;
    if (!s->log)
        return;
    if (m && m->guard)
        snprintf(line, sizeof line,
                 "theme: %s %s (seed accent #%06X tint #%06X): %s %.2f:1, guard %.1f:1", name,
                 how, (unsigned)s->accent, (unsigned)s->tint, m->guard, m->got, m->min);
    else
        snprintf(line, sizeof line, "theme: %s %s (seed accent #%06X tint #%06X)", name, how,
                 (unsigned)s->accent, (unsigned)s->tint);
    s->log(s->user, line);
}

/* A token back at stock: says so, and says when stock's value still
 * breaks a guard over this theme (ok re-runs the token's guards). */
static void fall(struct solve *s, int token, const char *name, const struct miss *m,
                 int (*ok)(const struct nv2a_ovl_theme *, struct miss *))
{
    struct miss still = { 0, 0, 0 };
    /* A vetoed token's guards fail for stock's value too (the test's
     * reach of this line). */
    if (ok(s->t, &still) && !vetoed(s, token))
        say(s, token, name, m, "falls back to stock");
    else
        say(s, token, name, still.guard ? &still : NULL, "falls back to stock and still breaks");
}

/* The accent and its family at lightness L (chroma cut to the gamut). */
static void set_accent(struct nv2a_ovl_theme *t, mu_Color acc)
{
    acc.a = OVL_ALPHA_OPAQUE;
    t->accent = acc;
    t->focus_ring = acc;
    t->accent_wash = acc, t->accent_wash.a = OVL_ALPHA_WASH;
    t->accent_soft = acc, t->accent_soft.a = OVL_ALPHA_SOFT;
    t->sel_fill = mix(acc, t->surface_2, SEL_MIX);
    /* Black or white, whichever stands further from the accent (D9). */
    {
        mu_Color k = { 0, 0, 0, OVL_ALPHA_OPAQUE }, w = { 255, 255, 255, OVL_ALPHA_OPAQUE };
        t->on_accent = ratio(k, acc) >= ratio(w, acc) ? k : w;
    }
}

static void solve_accent(struct solve *s)
{
    struct nv2a_ovl_theme *t = s->t;
    struct ok seed = to_ok(rgb_col(s->accent, 255));
    double H = hue_of(seed), C = chroma_of(seed), best = -1, bestd = 1e9;
    struct miss m = { 0, 0, 0 };

    set_accent(t, rgb_col(s->accent, 255));
    if (accent_ok(t, NULL) && !vetoed(s, NV2A_OVL_TOK_ACCENT))
        return;
    /* Kept for the log: what the seed itself missed. */
    accent_ok(t, &m);
    for (double L = L_ACC_LO; L <= L_ACC_HI + 1e-9; L += L_ACC_STEP) {
        double d = fabs(L - seed.l);
        if (d >= bestd)
            continue;
        set_accent(t, from_oklch(L, C, H, 255));
        if (accent_ok(t, NULL) && !vetoed(s, NV2A_OVL_TOK_ACCENT))
            best = L, bestd = d;
    }
    if (best >= 0) {
        set_accent(t, from_oklch(best, C, H, 255));
        return;
    }
    t->accent = s->stock->accent;
    t->focus_ring = s->stock->focus_ring;
    t->accent_wash = s->stock->accent_wash;
    t->accent_soft = s->stock->accent_soft;
    t->on_accent = s->stock->on_accent;
    t->sel_fill = s->stock->sel_fill;
    say(s, NV2A_OVL_TOK_ACCENT, "accent", &m, "falls back to stock");
}

/* A text colour on the tint's hue at stock's lightness and chroma (no
 * more chroma than the tint has, so a grey tint gives grey text),
 * climbing in lightness while its guards fail; stock when it tops out. */
static void solve_text(struct solve *s, mu_Color *tok, mu_Color stock, double H, double Cmax,
                       int (*ok)(const struct nv2a_ovl_theme *, struct miss *), int token,
                       const char *name)
{
    struct ok o = to_ok(stock);
    struct miss m = { 0, 0, 0 };
    double C = chroma_of(o) < Cmax ? chroma_of(o) : Cmax;
    for (double L = o.l; L <= 1.0 + 1e-9; L += 0.005) {
        *tok = from_oklch(L, C, H, OVL_ALPHA_OPAQUE);
        if (ok(s->t, NULL))
            return;
        if (L == o.l)
            ok(s->t, &m);
    }
    *tok = stock;
    fall(s, token, name, &m, ok);
}

/* The status colour at its hue and chroma from lightness *L up to the
 * first that passes its guards: 1 with *c and *L, or 0. */
static int status_climb(const struct nv2a_ovl_theme *t, int which, struct ok o, double *L,
                        mu_Color *c)
{
    for (; *L <= 1.0 + 1e-9; *L += 0.005) {
        *c = from_oklch(*L, chroma_of(o), hue_of(o), OVL_ALPHA_OPAQUE);
        if (status_ok(t, which, *c, NULL))
            return 1;
    }
    return 0;
}

static void solve_status(struct solve *s)
{
    struct nv2a_ovl_theme *t = s->t;
    mu_Color *tok[3] = { &t->warn, &t->bad, &t->good };
    const mu_Color st[3] = { s->stock->warn, s->stock->bad, s->stock->good };
    static const char *const name[3] = { "warn", "bad", "good" };
    static const int id[3] = { NV2A_OVL_TOK_WARN, NV2A_OVL_TOK_BAD, NV2A_OVL_TOK_GOOD };
    struct ok o[3];
    struct miss m = { 0, 0, 0 };
    char why[128] = "";
    for (int i = 0; i < 3; i++) {
        double L;
        mu_Color c;
        o[i] = to_ok(st[i]);
        /* Stock's own value where it passes; else the hue is fixed (D8)
         * and only the lightness moves, up from stock's, so a theme never
         * darkens a status colour. */
        *tok[i] = st[i];
        if (status_ok(t, id[i], st[i], NULL) && !vetoed(s, id[i]))
            continue;
        status_ok(t, id[i], st[i], &m);
        L = o[i].l + 0.005;
        if (vetoed(s, id[i]) || !status_climb(t, id[i], o[i], &L, &c)) {
            snprintf(why, sizeof why, "%s tops out under its guard", name[i]);
            break;
        }
        *tok[i] = c;
    }
    if (!why[0]) {
        /* D8's spacing: lowest first, each pushed up (never down, so its
         * contrast only grows) to the spacing over the one below it. */
        int ord[3] = { 0, 1, 2 };
        for (int a = 1; a < 3; a++)
            for (int b = a; b > 0 && to_ok(*tok[ord[b]]).l < to_ok(*tok[ord[b - 1]]).l; b--) {
                int x = ord[b];
                ord[b] = ord[b - 1], ord[b - 1] = x;
            }
        for (int k = 1; k < 3 && !why[0]; k++) {
            int lo = ord[k - 1], hi = ord[k];
            double l_lo = to_ok(*tok[lo]).l, L = l_lo + STATUS_DL;
            mu_Color c;
            int got = 0;
            if (to_ok(*tok[hi]).l - l_lo >= STATUS_DL)
                continue;
            while (L <= 1.0 + 1e-9) {
                got = status_climb(t, id[hi], o[hi], &L, &c);
                if (!got || to_ok(c).l - l_lo >= STATUS_DL)
                    break;
                L += 0.005;
            }
            if (!got || to_ok(c).l - l_lo < STATUS_DL)
                snprintf(why, sizeof why, "%s and %s OKLab dL under %.2f at the top", name[lo],
                         name[hi], STATUS_DL);
            else
                *tok[hi] = c;
        }
    }
    if (!why[0])
        return;
    /* A status colour under its guard is never shipped: the three go back
     * to stock together and the seeds fail (NV2A_OVL_THEME_REJECT), as for
     * the accent. */
    for (int i = 0; i < 3; i++) {
        char how[200];
        *tok[i] = st[i];
        snprintf(how, sizeof how, "falls back to stock and fails the source: %s", why);
        say(s, id[i], name[i], m.guard ? &m : NULL, how);
    }
}

static int line_ok(const struct nv2a_ovl_theme *t, struct miss *m)
{
    return need(m, "line on surface", worst(t, t->line, k_panel), 3.0);
}

static void solve_line(struct solve *s, double C, double H)
{
    struct nv2a_ovl_theme *t = s->t;
    struct miss m = { 0, 0, 0 };
    double L = L_LINE;
    t->line = from_oklch(L, C, H, OVL_ALPHA_OPAQUE);
    if (!need(&m, "line on surface", worst(t, t->line, k_panel), 3.0)) {
        while (L < L_LINE_MAX - 1e-9) {
            L += 0.005;
            t->line = from_oklch(L, C, H, OVL_ALPHA_OPAQUE);
            if (worst(t, t->line, k_panel) >= 3.0)
                break;
        }
        if (worst(t, t->line, k_panel) < 3.0) {
            t->line = s->stock->line;
            fall(s, NV2A_OVL_TOK_LINE, "line", &m, line_ok);
            return;
        }
    }
    /* D8's known gap: stock's off pill on a selected row is 2.34:1. The
     * solver climbs on for it while the line stays an outline (under
     * L_LINE_MAX), and says when it cannot: a miss there is no fallback,
     * D8 sets no guard for it. */
    /* No 8-bit seed reaches the ceiling (D9): the test's veto (LINE) takes
     * this guard as failing to reach it. */
    while ((worst(t, t->line, t->sel_fill) < 3.0 || vetoed(s, NV2A_OVL_TOK_LINE))
           && L < L_LINE_MAX - 1e-9) {
        L += 0.005;
        t->line = from_oklch(L, C, H, OVL_ALPHA_OPAQUE);
    }
    if ((worst(t, t->line, t->sel_fill) < 3.0 || vetoed(s, NV2A_OVL_TOK_LINE)) && s->log) {
        char line[200];
        snprintf(line, sizeof line,
                 "theme: line on sel_fill %.2f:1 under 3:1 at its ceiling (seed accent #%06X "
                 "tint #%06X); no guard, kept",
                 worst(t, t->line, t->sel_fill), (unsigned)s->accent, (unsigned)s->tint);
        s->log(s->user, line);
    }
}

unsigned nv2a_ovl_theme_solve(struct nv2a_ovl_theme *out, uint32_t accent, uint32_t tint,
                              nv2a_ovl_theme_log log, void *user)
{
    const struct nv2a_ovl_theme *stock = nv2a_ovl_theme_stock();
    struct solve s = { out, stock, accent & 0xffffffu, tint & 0xffffffu, log, user, 0 };
    struct ok a = to_ok(rgb_col(s.accent, 255)), ti = to_ok(rgb_col(s.tint, 255));
    double H = hue_of(ti), C = chroma_of(ti);
    double cs = C_SURFACE_MAX;
    int sa = stock->surface.a < OVL_SURFACE_ALPHA_MIN ? OVL_SURFACE_ALPHA_MIN : stock->surface.a;

    *out = *stock;
    /* The tint's chroma bounds the panel's too: a grey or white tint
     * gives a grey panel whatever the accent. */
    if (cs > 0.25 * chroma_of(a))
        cs = 0.25 * chroma_of(a);
    if (cs > C)
        cs = C;
    out->surface = from_oklch(L_SURFACE, cs, H, sa);
    out->surface_2 = from_oklch(L_SURFACE_2, cs, H, stock->surface_2.a);
    out->hover = from_oklch(L_HOVER, cs, H, stock->hover.a);
    out->rule = from_oklch(L_RULE, cs, H, stock->rule.a);
    out->scrim = out->surface, out->scrim.a = OVL_ALPHA_SCRIM;
    out->backdrop = out->surface, out->backdrop.a = OVL_ALPHA_BACKDROP;
    out->popup = out->surface, out->popup.a = OVL_ALPHA_OPAQUE;
    out->keycap_ink = out->popup;

    solve_text(&s, &out->text, stock->text, H, C, text_ok, NV2A_OVL_TOK_TEXT, "text");
    solve_text(&s, &out->text_dim, stock->text_dim, H, C, dim_ok, NV2A_OVL_TOK_TEXT_DIM,
               "text_dim");
    solve_accent(&s);
    /* The header is the accent where it reads as text, else the text. */
    out->header_text = worst(out, out->accent, k_panel) >= 4.5 ? out->accent : out->text;
    solve_line(&s, cs, H);
    solve_status(&s);
    {
        struct miss m = { 0, 0, 0 };
        if (!keycap_ok(out, &m) || vetoed(&s, NV2A_OVL_TOK_KEYCAP_INK)) {
            out->keycap_ink = stock->keycap_ink;
            fall(&s, NV2A_OVL_TOK_KEYCAP_INK, "keycap_ink", m.guard ? &m : NULL, keycap_ok);
        }
    }
    return s.fell;
}

int nv2a_ovl_theme_hex(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    if (!s || s[0] != '#' || strlen(s) != 7)
        return 0;
    for (int i = 1; i < 7; i++) {
        int c = s[i], d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            return 0;
        v = v << 4 | (uint32_t)d;
    }
    *out = v;
    return 1;
}
