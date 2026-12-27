/*
 * nv2a_overlay.h - the host overlay drawn over the presented frame: the
 * stats strip, toasts, the enhancements menu and its cursor.
 *
 * Built only with -DXBOXRECOMP_ENHANCE=ON. A build without it has no call
 * site, and a run that never arms it (every golden: RECOMP_CONFIG=none)
 * allocates nothing, creates no UI context and bakes no atlas.
 *
 * The layers, drawn in this order. Each has one writer at a time and the
 * presenting thread as its reader:
 *
 *   STATS   the presenting thread, at 2 Hz (nv2a_overlay_poll)
 *   STATUS  the mods' status panels (enhance_mod_status.h)
 *   PADREC  the pad recording strip (enhance_padrec.h)
 *   TOUCH   the window's thread (the touch controls, fb_present_sdl.c)
 *   TOAST   the presenting thread, from a ring any thread pushes to
 *   MENU    the poll thread, or the flip tick, under the menu-step lock
 *   CURSOR  the presenting thread (phase 3F)
 *
 * A layer is a triple buffer of draw lists. The writer fills its back slot
 * and publishes it by one atomic exchange with the "ready" slot (a packed
 * index word with a fresh bit); the reader swaps "ready" with its "front"
 * slot when the fresh bit is set. Neither side waits and no slot is
 * written while it is read.
 *
 * A draw list is textured, coloured triangles in output pixels of the
 * placement rect it was built for (out_w x out_h, origin at the rect's
 * top left), with one scissor and texture per command and premultiplied
 * alpha. Texture 0 is the font atlas, which has a white texel for solid
 * fills; 1.. are image slots. A presenter draws a list into its current
 * placement rect, so a list built for another size is scaled by the ratio
 * for the frames until its writer rebuilds it.
 *
 * Zero cost while closed: a presenter reads nv2a_overlay_visible() (one
 * relaxed load) and does nothing more when it is 0.
 */
#ifndef NV2A_OVERLAY_H
#define NV2A_OVERLAY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mu_Context mu_Context;   /* third_party/microui/microui.h */

/* In drawing order: the mods' status panels (enhance_mod_status.h) go
 * under the toasts and the menu, and the pointer over everything. The
 * touch controls go over the strips and under the toasts and the menu. */
enum nv2a_overlay_layer {
    NV2A_OVL_STATS, NV2A_OVL_STATUS,
    NV2A_OVL_PADREC,    /* the pad recording strip (pad-recording-ui R4) */
    NV2A_OVL_TOUCH,     /* the on-screen touch controls (touch-controls D8) */
    NV2A_OVL_TOAST, NV2A_OVL_MENU, NV2A_OVL_CURSOR,
    NV2A_OVL_COUNT
};

/* One vertex, in output pixels of the list's placement. rgba is
 * premultiplied, bytes r, g, b, a in memory order (R8G8B8A8_UNORM). */
struct nv2a_ovl_vtx { float x, y, u, v; uint32_t rgba; };

/* One draw: count indices from first, scissored to clip (x, y, w, h in
 * the list's output pixels), sampling texture tex (0 = atlas). */
struct nv2a_ovl_cmd { uint32_t first, count; int16_t clip[4]; uint16_t tex; };

struct nv2a_ovl_list {
    const struct nv2a_ovl_vtx *vtx;
    const uint16_t *idx;
    const struct nv2a_ovl_cmd *cmd;
    uint32_t nvtx, nidx, ncmd;
    uint32_t out_w, out_h;      /* the placement the list was built for */
    uint32_t layer;             /* enum nv2a_overlay_layer: a renderer's cache key */
    uint64_t gen, atlas_gen;    /* gen moves at every publish of the layer */
    uint32_t sum;               /* the writer's checksum; 0 when not set */
    /* Only the vertices in [dirty_lo, dirty_hi) differ from the list
     * published before this one (gen - 1), which had as many: a
     * presenter that converted that one may convert only these. 0, nvtx
     * when the writer does not say (every layer but the touch one). An
     * empty range (0, 0 included) means nothing moved, so a list built by
     * hand rather than through nv2a_overlay_build_publish must set the
     * range, or a presenter keeps the previous list's vertices. */
    uint32_t dirty_lo, dirty_hi;
};

/* The font atlas: premultiplied white (each texel's coverage in all four
 * bytes), so a vertex colour times the texel is the glyph's colour. */
struct nv2a_ovl_atlas { const uint32_t *px; uint32_t w, h; uint64_t gen; };

/* An image slot (1..NV2A_OVL_IMAGES): premultiplied RGBA8. */
#define NV2A_OVL_IMAGES 8
struct nv2a_ovl_image { const uint32_t *px; uint32_t w, h; uint64_t gen; };

/* ── Arming (the init thread) ── */

/* Allocates the lists of the layers in mask (1 << layer), their UI
 * contexts and the atlas, baked for out_h output lines. Once per process;
 * a later call only adds layers, and may run while the presenter reads
 * (each layer is published armed with release), but two arming threads
 * at once are not supported. Returns 0, or -1 when out of memory or the
 * font fails (one log line; the overlay stays disarmed). enhance.c arms
 * STATS and TOAST at init, hidden, when a feature key arms the actions
 * hook; stock leaves the overlay disarmed. */
int nv2a_overlay_arm(uint32_t layers, uint32_t out_h);
/* overlay.ui_scale (D2): the player's multiplier on the output's scale,
 * clamped to 0.75..2.0 (returned). enhance.c sets it at init, the menu's
 * Render page live; unset it is 1.0. A change after the first arm needs
 * nv2a_overlay_rebake, so the atlas holds the new sizes. */
float nv2a_overlay_set_ui_scale(float mul);
/* Bakes the atlas again at the scale now set, on the presenting thread's
 * next poll (between frames, under the menu's lock). Any thread. */
void nv2a_overlay_rebake(void);
/* The atlas's generation, 0 before any bake: a writer that composed
 * before it moved composes again. */
uint64_t nv2a_overlay_atlas_gen(void);

/* The display the window opens on (overlay.ui_fit = display).
 * The output height alone shrinks the menu on a small, dense panel held
 * close: the Steam Deck's 1280x800 at 7" drew 16 px body text and glyphs
 * nobody could tell apart. Any field 0 is unknown. */
struct nv2a_ovl_display {
    uint32_t w, h;          /* the display's desktop mode, in pixels */
    float scale;            /* pixels per 96-dpi pixel the OS asks for (its UI scale) */
    float diag_in;          /* the panel's diagonal, in inches */
    int handheld;           /* held at arm's length (a Steam Deck's own panel) */
};
/* The probe that fills one: the enhance layer installs it (SDL's or
 * Win32's display). The first atlas bake calls it; it returns 1 when it
 * filled d, 0 when it learned nothing (final), and -1 when the window
 * system is not up yet: SDL's video, which the probe never starts itself
 * (a second video bring-up before the presenter's). Then
 * nv2a_overlay_display_ready asks again. */
typedef int (*nv2a_ovl_display_probe)(struct nv2a_ovl_display *out);
void nv2a_overlay_set_display_probe(nv2a_ovl_display_probe fn);
/* A presenter whose window system is now up (SDL's, after SDL_Init and
 * before the guest thread starts) calls this: a probe that answered -1 at
 * the first bake runs again, and when it learns the display the atlas is
 * baked again for it, as long as no layer has drawn (a presenter may hold
 * the old atlas then). Returns 1 when it re-baked. */
int nv2a_overlay_display_ready(void);
/* overlay.ui_fit: 1 (display, the default) scales with the display as
 * well as the output height, 0 (output) with the output height alone, as
 * before the display floor. Live like the ui scale: a change after the first arm
 * needs nv2a_overlay_rebake. */
void nv2a_overlay_set_ui_fit(int display);
/* The window's client area, cw x ch, is scaled to fit the display by a
 * compositor after the present (gamescope under present.surface=internal:
 * the window is the render target's size and gamescope fits it to the
 * screen). The overlay's scale then follows the lines shown, not the
 * window's. 0, 0 for none, the default. Any thread; a presenter
 * calls it at each present. */
void nv2a_overlay_set_compositor(int cw, int ch);
/* Marks d a handheld with the Deck's 7" diagonal when steam_deck (the
 * SteamDeck variable Steam sets) is "1" and d is the Deck panel's
 * 1280x800: a docked Deck keeps the variable, and its monitor is no
 * handheld. A probe's helper. */
void nv2a_overlay_display_mark_deck(struct nv2a_ovl_display *d, const char *steam_deck);
/* Whether the SMBIOS system vendor and product name a Steam Deck: Valve's
 * Jupiter (LCD) or Galileo (OLED). Steam sets SteamDeck only in Game Mode,
 * so a run from Desktop Mode or a shortcut outside Steam learns it here
 * (the probe reads /sys's DMI on Linux, the BIOS registry key on Windows,
 * which Wine fills from the same DMI). Trailing whitespace is ignored. */
int nv2a_overlay_is_deck_board(const char *vendor, const char *product);
/* Whether to warn that the game runs outside Steam on a Steam Deck:
 * Steam's desktop controller layout then turns the Deck's pad
 * into keys (D-pad = arrows, A = Enter, B = Escape) unless the game was
 * started from its Steam shortcut. deck: the machine is a Deck (SteamDeck=1
 * or its SMBIOS names); game_id, app_id: SteamGameId and SteamAppId, which
 * Steam sets for every game it starts, a non-Steam shortcut included;
 * hint: RECOMP_STEAM_HINT, where 0/off/false/no (any case) never warns
 * (the harnesses) and 1/on/true/yes always does (a test on another
 * machine); any other value leaves the rule. */
int nv2a_overlay_steam_hint_wanted(int deck, const char *game_id, const char *app_id,
                                   const char *hint);
/* The display the probe found, set directly (ctests); NULL forgets it. */
void nv2a_overlay_set_display(const struct nv2a_ovl_display *d);
int nv2a_overlay_armed(void);
/* Whether layer l is armed (the menu: menu.enabled at enhance init). */
int nv2a_overlay_layer_armed(enum nv2a_overlay_layer l);

/* The stats strip shown or hidden (overlay.stats; the action of that
 * name). Arms STATS first if needed; a no-op while disarmed. */
void nv2a_overlay_set_stats(int on);
int  nv2a_overlay_stats(void);

/* Netplay's connection line (openspec coop-net-stats, in the BLiNX 2
 * repo): while fn is set, the STATS layer shows, and each compose (2 Hz,
 * the presenting thread) calls fn for the line, drawn under the stats
 * strip when that is on, else alone in its corner. fn fills out and
 * returns its quality, 0 good, 1 fair, 2 poor, 3 alert (net_stats.h's
 * NET_Q_*), or -1 for no line (then, with the strip off, the layer hides
 * until the next set). It runs on the presenting thread and must not
 * block on the guest. NULL removes it. Arms STATS if needed; a no-op
 * while disarmed. The kernel keeps only the pointer, so it links no
 * netplay code. */
typedef int (*nv2a_ovl_net_line_fn)(char *out, size_t n);
void nv2a_overlay_set_net(nv2a_ovl_net_line_fn fn);

/* The game's name for the menu's header ("Enhancements · <name>"), UTF-8,
 * cut at 127 bytes: the window's title setters pass it on (a title's own
 * xbox_HostWindowSetTitle, else the XBE certificate's name). The kernel
 * holds it so the window code does not link the enhance layer. "" for
 * none. */
void nv2a_overlay_set_game(const char *utf8);
const char *nv2a_overlay_game(void);

/* ── Reader side (the presenting thread) ── */

/* Bit (1 << layer) per visible layer. One relaxed load. */
uint32_t nv2a_overlay_visible(void);
/* Whether the visible layers (a nv2a_overlay_visible() mask) want the
 * output's own pixels: under present.surface=internal the presenter then
 * draws at the output size instead of the frame's, so they are not
 * resampled by the compositor. Only the menu does: it is open a
 * short while and read closely. The stats strip, the pad-recording strip,
 * toasts and status panels show in play, and holding the output for them
 * would turn Steam's scaling and FSR off for as long as they are up. */
int nv2a_overlay_wants_output(uint32_t visible);
/* How long the output stays held after the menu closes. Closing the menu
 * often shows a toast at once ("Saved") or reopens it; each switch of the
 * surface costs a D3D11 swap chain resize, so a short tail keeps one hold
 * across them. */
#define NV2A_OVL_HOLD_MS 1500.0
/* nv2a_overlay_wants_output with that tail: 1 while the menu is visible
 * and for NV2A_OVL_HOLD_MS after it was last seen. *until is the caller's
 * state (0 at start), now_ms any monotonic clock in ms. */
int nv2a_overlay_hold_output(uint32_t visible, double now_ms, double *until);

/* Composes STATS and TOAST when due, from the last placement. Returns a
 * value that moves whenever what the overlay would draw moves (a publish
 * or the visible mask), so a presenter that only redraws on change (the
 * SDL loop) can tell. */
uint64_t nv2a_overlay_poll(uint64_t now_ms);

/* The newest published list of a visible layer, or NULL. */
const struct nv2a_ovl_list *nv2a_overlay_acquire(enum nv2a_overlay_layer l);

/* The visible layers' lists in draw order; returns how many. */
int nv2a_overlay_lists(const struct nv2a_ovl_list *out[NV2A_OVL_COUNT]);

const struct nv2a_ovl_atlas *nv2a_overlay_atlas(void);
const struct nv2a_ovl_image *nv2a_overlay_image(uint16_t tex);

/* The overlay's placement rect in output pixels, written at each present:
 * the whole back buffer or drawable, never the frame's rectangle in it,
 * whose size follows render.scale, the filter and present.shader
 *. Every overlay size comes from it and the view's ratio. */
void nv2a_overlay_set_placement(int x, int y, int w, int h);
void nv2a_overlay_placement(int *x, int *y, int *w, int *h);

/* present.surface=internal: the output is drawn at the frame's size and
 * scaled into the window after the present (the layer's aspect fit on
 * Metal, DXGI's stretch on D3D11), so a window pixel is no output pixel.
 * Each present publishes where the output lands in the window (vx, vy, vw,
 * vh, window pixels) and the output's size (ow, oh); any size 0 means the
 * window and the output are one, the default. to_output maps a window
 * pixel (the pointer's) into the output's pixels, the placement's space;
 * to_window maps back (the IME's rect). Neither touches a point while the
 * window and the output are one. view_fit is the aspect fit (centred,
 * rounded) of an ow x oh output in a ww x wh window, Metal's
 * kCAGravityResizeAspect. */
void nv2a_overlay_set_view(int vx, int vy, int vw, int vh, int ow, int oh);
void nv2a_overlay_to_output(int *x, int *y);
void nv2a_overlay_to_window(int *x, int *y);
void nv2a_overlay_view_fit(int ww, int wh, int ow, int oh, int r[4]);

/* The placement inside the window's safe area: the notch, the Dynamic
 * Island and the home indicator stay clear of the menu, the toasts and
 * every other layer, as the touch controls already do. sa is the safe
 * area (x, y, w, h) in window points, of a ww x wh point window shown as
 * wpw x wph pixels; v is where the dw x dh output lands in the window
 * (window pixels; any size 0 when the output is the window). r is the
 * placement in output pixels, rounded inward. Where no edge is inset, r is
 * the whole output, as is any input that cannot be mapped: SDL reports no
 * inset on Windows, X11, Wayland and a windowed Mac, so their placement is
 * unchanged. A fullscreen Mac window on a notched screen gets the notch's
 * inset (SDL's Cocoa backend), as do iOS and Android. */
void nv2a_overlay_safe_place(const int sa[4], int ww, int wh, int wpw, int wph, const int v[4],
                             int dw, int dh, int r[4]);

/* The presenter's name for the strip ("Metal", "D3D11", "SDL"). */
void nv2a_overlay_set_presenter(const char *name);
const char *nv2a_overlay_presenter(void);   /* NULL before the first present */
/* Called from any thread when what the overlay draws moved (a publish,
 * the visible mask, a toast): a presenter that sleeps between frames
 * wakes its loop. It must not block or take the overlay's calls. */
void nv2a_overlay_set_wake(void (*fn)(void));

/* ── Writer side (the layer's one writer at a time) ── */

/* A microui frame sized from the placement: mu_begin done, the caller
 * draws, then publishes (mu_end, the conversion and the publish). NULL
 * when the layer is not armed. */
mu_Context *nv2a_overlay_ui_begin(enum nv2a_overlay_layer l);
void nv2a_overlay_ui_publish(enum nv2a_overlay_layer l);
void nv2a_overlay_hide(enum nv2a_overlay_layer l);

/* The menu-step lock: one writer of MENU at a time (the poll thread, or
 * the flip tick when the poll is late). A step that misses it skips. */
int  nv2a_overlay_menu_trylock(void);
void nv2a_overlay_menu_unlock(void);

/* Image slot tex (1..NV2A_OVL_IMAGES), copied; the slot's storage is made
 * at its first set and a larger image later is refused. Returns 0 or -1. */
int nv2a_overlay_image_set(uint16_t tex, const uint32_t *rgba, int w, int h);

/* Any thread: a line shown for 2 s at the bottom (at most three at once).
 * It goes to an 8-line ring, the oldest dropped, that the presenting
 * thread drains. Always logged as "[TOAST] <line>"; shown only while the
 * overlay is armed. A line equal to one still shown restarts that one's
 * time rather than showing twice. */
void nv2a_overlay_toast(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
/* nv2a_overlay_toast shown for ms instead of 2 s (0: 2 s), for a line
 * the player must read whole, such as a launch warning. */
void nv2a_overlay_toast_for(unsigned ms, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* nv2a_overlay_toast_for for a line kept up by pushing it again while its
 * cause lasts (netplay's "waiting for a player"): not logged, and like any
 * push, a line equal to one still shown restarts that one's time instead
 * of stacking a second copy. */
void nv2a_overlay_toast_again_for(unsigned ms, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* ── The touch controls (touch-controls D8) ──
 *
 * The TOUCH layer's one writer is the window's thread, which fills this
 * snapshot from src/input's touch model (touch.h) and composes it here:
 * the kernel never includes the input layer. Positions are output pixels
 * of the placement out_w x out_h (0, 0: the placement's own size). */
enum {
    NV2A_OVL_TOUCH_BUTTON,      /* a round button */
    NV2A_OVL_TOUCH_PILL,        /* a trigger, Black or White, an action's word */
    NV2A_OVL_TOUCH_STICK,       /* a ring and a knob */
    NV2A_OVL_TOUCH_DPAD,        /* a cross of four arms */
    /* The layout editor's chrome (touch-layout-editor D10); r is the half
     * width, h the half height: */
    NV2A_OVL_TOUCH_TOOL,        /* a rounded rect with a word; pressed: held or on */
    NV2A_OVL_TOUCH_HANDLE,      /* a small filled circle with a ring (r) */
    NV2A_OVL_TOUCH_TEXT,        /* a word on a panel: the readout */
    NV2A_OVL_TOUCH_PANEL,       /* the confirm bar's backing, its word near the top */
    NV2A_OVL_TOUCH_GRID,        /* 1/40 lines over the rect, as thin quads */
};
enum { NV2A_OVL_TOUCH_THEME, NV2A_OVL_TOUCH_BLACK, NV2A_OVL_TOUCH_WHITE };
/* 48 controls' items and 24 of the editor's chrome. */
#define NV2A_OVL_TOUCH_MAX 72
struct nv2a_ovl_touch_item {
    uint8_t kind;               /* NV2A_OVL_TOUCH_* */
    uint8_t style;              /* NV2A_OVL_TOUCH_THEME, _BLACK, _WHITE */
    uint16_t pressed;           /* held; the D-pad: its arms as the Duke's
                                   bits (1 up, 2 down, 4 left, 8 right) */
    int16_t src;                /* the glyph: an InputSource or NV2A_OVL_SRC_*, 0 none */
    uint16_t icon;              /* or an icon (NV2A_OVL_ICON_*), 0 none */
    const char *label;          /* or a word (Black, White), NULL none */
    float x, y, r;              /* centre and radius (a pill: half its width) */
    float kx, ky;               /* a stick's knob, -1..1 of its travel, y down */
    /* The editor: a ring outside the control, 1 selected (the accent), 2
     * overlapped (the warning colour), 3 both; 0 none. */
    uint8_t mark;
    float h;                    /* the chrome's half height; 0: the kind's own */
};
struct nv2a_ovl_touch {
    int n;
    float opacity;              /* touch.opacity: the idle controls' alpha */
    uint32_t out_w, out_h;
    struct nv2a_ovl_touch_item it[NV2A_OVL_TOUCH_MAX];
};
/* Compose t into the TOUCH layer and show it; NULL hides the layer. A
 * no-op while the layer is not armed. Returns the list's checksum, which
 * is also its list.sum: FNV over the sums of the pieces it was copied from
 * (nv2a_overlay_touch.c), not nv2a_overlay_list_sum. A snapshot that
 * would change nothing publishes no list and returns the last list's sum.
 * 0 when nothing was published (NULL, disarmed). */
uint32_t nv2a_overlay_touch_draw(const struct nv2a_ovl_touch *t);

/* ── Low level: the back slot itself (the converter and the ctest) ── */

struct nv2a_ovl_build {
    struct nv2a_ovl_vtx *vtx;
    uint16_t *idx;
    struct nv2a_ovl_cmd *cmd;
    uint32_t nvtx, nidx, ncmd;
    uint32_t cap_vtx, cap_idx, cap_cmd;
    uint32_t out_w, out_h;
    int cut;                    /* set when a command did not fit */
    uint32_t dirty_lo, dirty_hi;    /* nv2a_ovl_list's; build_begin: all */
};
struct nv2a_ovl_build *nv2a_overlay_build_begin(enum nv2a_overlay_layer l,
                                                uint32_t out_w, uint32_t out_h);
void nv2a_overlay_build_publish(enum nv2a_overlay_layer l, uint32_t sum);

/* FNV-1a over a list's vertices (positions and UVs at 1/16 px), indices
 * and commands: the ctest's checksum. */
uint32_t nv2a_overlay_list_sum(const struct nv2a_ovl_vtx *vtx, uint32_t nvtx,
                               const uint16_t *idx, uint32_t nidx,
                               const struct nv2a_ovl_cmd *cmd, uint32_t ncmd);

/* ctest only: back to disarmed, everything freed. */
void nv2a_overlay_reset_for_test(void);
/* ctest only: seen gets each toast line the presenter's drain takes;
 * mid_push runs inside a push, after the head moved and before the line
 * is written. */
void nv2a_overlay_toast_hook_for_test(void (*seen)(const char *line), void (*mid_push)(void));

#ifdef __cplusplus
}
#endif

#endif /* NV2A_OVERLAY_H */
