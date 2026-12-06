/*
 * enhance_prelaunch.h - the launch page: the in-game menu, opened on its
 * Start section before the guest starts (opt-in: prelaunch.show,
 * RECOMP_PRELAUNCH; on by default on Android, iOS and iPadOS).
 *
 * On iOS it comes after the host's own notices, never in their place: the
 * first-run screen (ios_host.m, the game files missing) runs before the
 * title, so before the page, and the "Connect a game controller" banner
 * (fb_present_sdl.c) shows over the page as over the game.
 *
 * The window is up and the guest not started: the window's guest thread
 * runs the hook (recomp_prelaunch_run, recomp_exit_hook.h) before the
 * title's main, and the hook steps the menu itself, as the flip tick does
 * while a title does not poll, until the menu has closed. The window's
 * loop draws the overlay over the black it shows before a first frame.
 * Start game saves (enhance_cfg_patch, as the menu's Save) and closes;
 * the boot then goes on in the same process.
 *
 * prelaunch.show is the switch; prelaunch.seen, which the page writes
 * once the player has been through it (Start game, or a Save while it
 * runs), is the first-launch marker. On the first launch (no marker) with
 * the switch on by the host's default, the page opens with "Show this
 * screen at launch" already turned off as an unsaved change, so Start game
 * writes prelaunch.show = false and the next launch goes straight to the
 * game. With the marker, or with the switch on in the player's own file or
 * the environment, the switch opens as it is: a player who turns it back
 * on (here or on the menu's Files section) gets the page at every launch
 * until they turn it off. A Cancel saves nothing, so the page shows again.
 *
 * The rows are the settings a player changes first, each only where the
 * run can honour it (enhance_prelaunch_row_state over the backend's caps,
 * pb_backend_caps): a row the backend does not draw is left out and named
 * in one "Not on this renderer yet" row, never shown as a switch that
 * does nothing. A backend that gains a feature (gles render scale and
 * Hor+) shows its row with no change here.
 *
 * Docs: docs/runtime/config.md, "Launch page".
 */
#ifndef ENHANCE_PRELAUNCH_H
#define ENHANCE_PRELAUNCH_H

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the rows (pure, for the ctest) ------------------------------------ */

#define ENHANCE_PL_HEADER   0x1u  /* a header: label is its text, key NULL */
#define ENHANCE_PL_DESKTOP  0x2u  /* a desktop window's (fullscreen) */
#define ENHANCE_PL_TOUCH    0x4u  /* only where touch controls are offered */
#define ENHANCE_PL_GAME     0x8u  /* the title's Game section rows go here */

struct enhance_prelaunch_row {
    const char *key;        /* the menu item's config key; NULL for a header */
    const char *label;      /* a header's text, else NULL: the item's label */
    unsigned flags;         /* ENHANCE_PL_* */
};

/* The page's rows in order, ending in a {NULL, NULL, 0} entry. */
const struct enhance_prelaunch_row *enhance_prelaunch_rows(void);

enum enhance_pl_state {
    ENHANCE_PL_SHOWN = 0,
    ENHANCE_PL_HOST,        /* not for this host (fullscreen on a phone): left out */
    ENHANCE_PL_BACKEND      /* the backend does not draw it: named as not on it */
};

/* Whether row r shows with the run's backend caps (pb_backend_caps), on
 * a mobile host or not, with touch controls offered or not. A header is
 * SHOWN. */
enum enhance_pl_state enhance_prelaunch_row_state(const struct enhance_prelaunch_row *r,
                                                  unsigned caps, int mobile, int touch);

/* The PB_CAP_* bit the option key turns on, 0 for a key every backend
 * honours. */
unsigned enhance_key_cap(const char *key);

/* Why a backend with caps does not draw what key sets, or NULL when it
 * does. backend ("gles", "cpu", ...) only words the reason. */
const char *enhance_backend_ignores(const char *key, unsigned caps, const char *backend);

/* A word on what a row costs on the phone's renderer (backend "gles",
 * whose numbers it gives), appended to the row's help on the page, or
 * NULL: none for Metal on an iPhone or iPad, nor on a desktop. */
const char *enhance_prelaunch_hint(const char *key, const char *backend);

/* The host's default for prelaunch.show, pure: on (1) where the page is
 * the app's settings screen, a phone or tablet (android, ios: the
 * XBOX_HOST_* of the build), else off. */
int enhance_prelaunch_host_default(int android, int ios);

/* Whether the page opens with its switch turned off (the first launch),
 * pure: seen is prelaunch.seen; player is 1 when the switch's on comes
 * from the player's own file (not a default). */
int enhance_prelaunch_first(int seen, int player);

/* The decision, pure. show: prelaunch.show as read (env over the files
 * over the host's default); menu: the menu armed (menu.enabled); saves: a
 * user file to save to (not RECOMP_CONFIG=none). Returns
 * 1 to show the page. *why, when not NULL, gets the line to log for a
 * page asked for and not shown, else NULL (nothing to say: stock). */
int enhance_prelaunch_decide(int show, int menu, int saves, const char **why);

/* ---- the run --------------------------------------------------------- */

/* From xbox_enhance_init, after the menu's start: reads prelaunch.show
 * (the host's default first: enhance_prelaunch_host_default) and, when the page is to
 * show, sets the window's hook. Says nothing when the key is off. */
void enhance_prelaunch_start(void);

/* 1 when enhance_prelaunch_start set the hook (the ctest). */
int enhance_prelaunch_wanted(void);

/* The hook (recomp_prelaunch_fn): the page, stepped until the menu has
 * closed, then the keys a start reads applied. unsupported: see
 * recomp_exit_hook.h. */
void enhance_prelaunch_run(const char *unsupported);

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_PRELAUNCH_H */
