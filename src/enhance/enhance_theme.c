/*
 * enhance_theme.c - overlay.theme = stock | game and overlay.accent
 * (overlay-menu-rework D9): the game theme's three sources in order, each
 * through the contrast solver (nv2a_overlay_theme.c), and the winner put
 * in force for every overlay layer.
 *
 * Opt-in: stock (the default) never calls the solver and logs nothing,
 * so the overlay's lists and a stock run's log are byte for byte what
 * they were.
 */
#include "enhance_theme.h"
#include "enhance.h"
#include "enhance_cfg.h"
#include "recomp_cfg.h"
#include "recomp_env.h"

#include "nv2a_overlay_int.h"

#include <stdio.h>
#include <string.h>

#define LOGP "[ENHANCE] "

/* game.toml [overlay.theme] accent and tint, from the CLI as the toolkit's
 * XBOXRECOMP_OVERLAY_THEME (src/enhance/CMakeLists.txt), "RRGGBB,RRGGBB"
 * without the "#"s: "" for a game that has none. A reviewed public
 * preset, never a palette read from the player's files. */
#ifndef XBOXRECOMP_OVERLAY_THEME
#define XBOXRECOMP_OVERLAY_THEME ""
#endif

/* Where the CLI's palette (xbr enhance overlay) is looked for, under the
 * folder beside config/ and then beside the executable, as a pack is. */
#define THEME_FILE "enhance/overlay/theme.toml"

static const char *const k_src_name[ENHANCE_THEME_NSRC] = { "overlay.accent", "game preset",
                                                            THEME_FILE };

const char *enhance_theme_preset(void)
{
    static const char k_raw[] = XBOXRECOMP_OVERLAY_THEME;
    static char s_pair[16];
    if (sizeof k_raw != 14)
        return "";
    snprintf(s_pair, sizeof s_pair, "#%.6s,#%.6s", k_raw, k_raw + 7);
    return s_pair;
}

int enhance_theme_parse_pair(const char *s, uint32_t *accent, uint32_t *tint)
{
    char a[8], t[8];
    if (!s || strlen(s) != 15 || s[7] != ',')
        return 0;
    memcpy(a, s, 7), a[7] = 0;
    memcpy(t, s + 8, 7), t[7] = 0;
    return nv2a_ovl_theme_hex(a, accent) && nv2a_ovl_theme_hex(t, tint);
}

int enhance_theme_load_file(const char *path, uint32_t *accent, uint32_t *tint, char *err,
                            size_t errlen)
{
    recomp_cfg *c = recomp_cfg_load_file(path, err, errlen);
    const char *a, *t;
    int ok;
    if (!c)
        return 0;
    a = recomp_cfg_string(c, "overlay.theme.accent", NULL);
    t = recomp_cfg_string(c, "overlay.theme.tint", NULL);
    ok = nv2a_ovl_theme_hex(a, accent) && nv2a_ovl_theme_hex(t, tint);
    if (!ok && err && errlen)
        snprintf(err, errlen, "%s: [overlay.theme] needs accent and tint as \"#RRGGBB\"", path);
    recomp_cfg_free(c);
    return ok;
}

int enhance_theme_resolve(const struct enhance_theme_seeds *in, void *out,
                          void (*log)(void *user, const char *line), void *user)
{
    struct nv2a_ovl_theme *t = out;
    for (int i = 0; i < ENHANCE_THEME_NSRC; i++) {
        uint32_t tint = in->tint[i];
        if (!in->has[i])
            continue;
        /* The config names an accent only: the tint is the next source's
         * that has one, else the accent's own hue. */
        if (i == ENHANCE_THEME_CONFIG) {
            tint = in->accent[i];
            for (int j = i + 1; j < ENHANCE_THEME_NSRC; j++)
                if (in->has[j]) {
                    tint = in->tint[j];
                    break;
                }
        }
        if (!(nv2a_ovl_theme_solve(t, in->accent[i], tint, log, user) & NV2A_OVL_THEME_REJECT))
            return i;
    }
    *t = *nv2a_ovl_theme_stock();
    return -1;
}

static void trace_line(void *user, const char *line)
{
    (void)user;
    if (recomp_env_on(RENV_OVERLAY_TRACE))
        fprintf(stderr, OVL_LOGP "%s\n", line);
}

/* <dir>/textures from xbox_enhance_pack_dirs, as <dir>/THEME_FILE. */
static void theme_path(const char *textures, char *out, size_t n)
{
    size_t len = strlen(textures);
    if (len >= 9 && !strcmp(textures + len - 9, "/textures"))
        len -= 9;
    snprintf(out, n, "%.*s/%s", (int)len, textures, THEME_FILE);
}

static int file_seeds(uint32_t *accent, uint32_t *tint, char *where, size_t n)
{
    char dirs[2][1024], path[1100], err[256];
    if (xbox_enhance_pack_dirs(dirs[0], dirs[1], sizeof dirs[0]) != 0)
        return 0;
    for (int i = 0; i < 2; i++) {
        FILE *f;
        theme_path(dirs[i], path, sizeof path);
        f = fopen(path, "rb");
        if (!f)
            continue;
        fclose(f);
        if (enhance_theme_load_file(path, accent, tint, err, sizeof err)) {
            snprintf(where, n, "%s", path);
            return 1;
        }
        fprintf(stderr, LOGP "overlay.theme: %s; skipped\n", err);
    }
    return 0;
}

/* Every source's seeds as they stand; an overlay.accent that is not
 * #RRGGBB said once per read when say. */
static void read_seeds(struct enhance_theme_seeds *in, char *where, size_t n, int say)
{
    const char *accent = enhance_cfg_string("overlay.accent", "");
    memset(in, 0, sizeof *in);
    if (accent[0] && !(in->has[ENHANCE_THEME_CONFIG]
                       = nv2a_ovl_theme_hex(accent, &in->accent[ENHANCE_THEME_CONFIG]))
        && say)
        fprintf(stderr, LOGP "overlay.accent=%s is not #RRGGBB; ignored\n", accent);
    in->has[ENHANCE_THEME_PRESET] = enhance_theme_parse_pair(
        enhance_theme_preset(), &in->accent[ENHANCE_THEME_PRESET], &in->tint[ENHANCE_THEME_PRESET]);
    in->has[ENHANCE_THEME_FILE] = file_seeds(&in->accent[ENHANCE_THEME_FILE],
                                             &in->tint[ENHANCE_THEME_FILE], where, n);
}

const char *enhance_theme_unavailable(void)
{
    struct enhance_theme_seeds in;
    char where[1100];
    read_seeds(&in, where, sizeof where, 0);
    for (int i = 0; i < ENHANCE_THEME_NSRC; i++)
        if (in.has[i])
            return NULL;
    return "This game has no colour theme: no preset is built in, no overlay.accent is set "
           "and there is no " THEME_FILE;
}

int enhance_theme_apply(int game)
{
    struct enhance_theme_seeds in;
    struct nv2a_ovl_theme t;
    char where[1100] = THEME_FILE;
    int got;

    if (!game) {
        nv2a_overlay_set_theme(NULL);
        return -1;
    }
    read_seeds(&in, where, sizeof where, 1);
    got = enhance_theme_resolve(&in, &t, trace_line, NULL);
    if (got < 0) {
        nv2a_overlay_set_theme(NULL);
        fprintf(stderr, LOGP "overlay.theme=game: no source gave a theme that passes its "
                             "guards (RECOMP_TRACE=overlay says why); stock\n");
        return -1;
    }
    nv2a_overlay_set_theme(&t);
    fprintf(stderr, LOGP "overlay.theme=game: accent #%02X%02X%02X surface #%02X%02X%02X from %s\n",
            t.accent.r, t.accent.g, t.accent.b, t.surface.r, t.surface.g, t.surface.b,
            got == ENHANCE_THEME_FILE ? where : k_src_name[got]);
    return got;
}

void enhance_theme_start(void)
{
    static const char *const k_theme[] = { "stock", "game", NULL };
    const char *accent = enhance_cfg_string("overlay.accent", "");

    if (enhance_cfg_choice("overlay.theme", k_theme, 0) != 1) {
        /* Stock: nothing set, nothing said, so a stock run's log is as
         * it was; an accent set alone is the one line. */
        if (accent[0])
            fprintf(stderr, LOGP "overlay.accent=%s ignored: overlay.theme=stock\n", accent);
        return;
    }
    enhance_theme_apply(1);
}
