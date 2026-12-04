/*
 * enhance_theme.h - overlay.theme and overlay.accent: the game colour
 * theme's sources, resolved through the solver (nv2a_overlay_theme.c;
 * overlay-menu-rework D9).
 */
#ifndef ENHANCE_THEME_H
#define ENHANCE_THEME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The seeds each source offers, in D9's order: the config's accent (its
 * tint is the next source's, else the accent's own hue), the game's
 * reviewed preset (game.toml [overlay.theme], built in through
 * XBOXRECOMP_OVERLAY_THEME), and the palette the CLI derived on the
 * player's machine (enhance/overlay/theme.toml). */
enum enhance_theme_src { ENHANCE_THEME_CONFIG, ENHANCE_THEME_PRESET, ENHANCE_THEME_FILE,
                         ENHANCE_THEME_NSRC };
struct enhance_theme_seeds {
    int has[ENHANCE_THEME_NSRC];
    uint32_t accent[ENHANCE_THEME_NSRC], tint[ENHANCE_THEME_NSRC];
};

/* The game's preset as built: "#RRGGBB,#RRGGBB" (accent, tint), or "". */
const char *enhance_theme_preset(void);
/* "#RRGGBB,#RRGGBB" to its two colours: 1, else 0. */
int enhance_theme_parse_pair(const char *s, uint32_t *accent, uint32_t *tint);
/* A theme.toml's [overlay.theme] accent and tint: 1, else 0 with err
 * filled (a missing file is an error; the caller checks first). */
int enhance_theme_load_file(const char *path, uint32_t *accent, uint32_t *tint, char *err,
                            size_t errlen);
/* The first source that passes the solver (none of its
 * NV2A_OVL_THEME_REJECT tokens sent back to stock) fills *out and is
 * returned; -1 when none does, *out then stock.
 * Each fallback line goes to log. Pure but for the solver's lines. */
int enhance_theme_resolve(const struct enhance_theme_seeds *in, void *out,
                          void (*log)(void *user, const char *line), void *user);

/* Reads overlay.theme (stock, the default, or game) and overlay.accent,
 * resolves the sources and puts the result in force. Stock logs nothing,
 * so a stock run's log is as it was. Before the first overlay arm
 * (enhance_display_start). */
void enhance_theme_start(void);
/* game 0: stock in force, silently. game 1: the sources read and resolved
 * now (the config's overlay.accent as it stands) and the result put in
 * force, said in one line; the source used, or -1 (stock). The menu's
 * overlay.theme row calls it for a live switch. */
int enhance_theme_apply(int game);
/* NULL when some source offers seeds (an overlay.accent, the game's
 * preset or a theme.toml), else why a game theme cannot be had: the
 * menu's row is unavailable then. */
const char *enhance_theme_unavailable(void);

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_THEME_H */
