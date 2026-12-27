/*
 * enhance_menu.c - the in-game enhancements menu; see enhance_menu.h.
 *
 * Three parts:
 *   - the slots: one per item (the toolkit's, a title's, a mod's, plus the
 *     Mods page's enable toggle per mod), each with its value as text and
 *     the value as last loaded or saved, so Save writes only what moved;
 *   - the state machine: pages, rows, selection, capture, Save and Reset,
 *     driven by enhance_menu_event (the ctest calls it directly);
 *   - the hook: the host input into events (D4: first repeat at 150 ms,
 *     then every 60 ms), the neutral pad for the title, and the draw.
 *
 * Every step runs under the overlay's menu-step lock: the title's poll and
 * the flip tick may both call the hook, and only one of them may step.
 */
#include "enhance_menu.h"
#include "enhance_mod_status.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif

#include "../apu/apu_gain.h"
#include "enhance.h"
#include "enhance_actions.h"
#include "enhance_cfg.h"
#include "enhance_files.h"
#include "enhance_menu_input.h"
#include "enhance_menu_layout.h"
#include "enhance_net.h"
#include "enhance_osk.h"
#include "enhance_padrec.h"
#include "enhance_prelaunch.h"
#include "host_mobile.h"
#include "pad_script.h"
#include "recomp_exe_dir.h"
#include "saves_sign.h"
#include "enhance_text.h"
#include "enhance_theme.h"
#include "file_browser.h"
#include "host_open.h"
#include "host_pad.h"
#include "hud_anchor.h"
#include "input_map.h"
#include "input_names.h"
#include "kernel_pacing.h"
#include "keyboard.h"
#include "mod.h"
#include "mouse.h"
#include "nv2a_backend_common.h"
#include "nv2a_overlay.h"
#include "nv2a_overlay_glyph.h"
#include "enhance_touch.h"
#include "enhance_touch_layout.h"
#include "touch_edit.h"
#include "enhance_tilt.h"
#include "enhance_joy.h"
#include "joy.h"
#include "ffb.h"
#include "tilt.h"
#include "nv2a_overlay_int.h"
#include "nv2a_present_chain.h"
#include "nv2a_scene_ao.h"
#include "nv2a_stats.h"
#include "nv2a_tex_pack.h"
#include "pad_map.h"
#include "pointer.h"
#include "touch.h"
#include "shader_param_kinds.h"
#include "shader_profile_edit.h"
#include "recomp_cfg.h"
#include "recomp_env.h"
#include "pb_backend.h"
#include "recomp_exit_hook.h"
#include "saves_store.h"
#include "saves_zip.h"
#include "text_input.h"

#define LOGP "[ENHANCE] "

#define PORTS        4
#define VAL_MAX      96
#define ROWS_MAX     192
/* A row's help and a paragraph's text: as long as an About may be. */
#define PARA_LEN     1024
#define HELP_LEN     PARA_LEN
#define REPEAT_FIRST 150u   /* D4: a held direction repeats after 150 ms */
#define REPEAT_NEXT  60u    /* ... then every 60 ms */
#define CHORD_MS     400u   /* a captured pad chord is the set held this long */
#define CAPTURE_MS   10000u /* a capture with no input gives up */
#define CLOSE_MS     1000u  /* the neutral pad after closing, at most */
#define LIVE_DRAW_MS 250u   /* a page of live numbers redraws this often */
#define STATUS_MS    3000u  /* a message stays in the footer this long */

enum page {
    PAGE_RENDER, PAGE_SHADERS, PAGE_PACK, PAGE_AUDIO, PAGE_GAME, PAGE_MODS, PAGE_STATS,
    PAGE_CONTROLS, PAGE_DEBUG, PAGE_SAVES, PAGE_RECORDINGS, PAGE_FILES,
    /* The launch page's (enhance_prelaunch.h): shown only while it runs.
     * Last, so the sections before keep their numbers. */
    PAGE_START,
    /* A wheel's own page (wheel-page-ffb D4): shown while a wheel is
     * listed. After Start in number, after Controls on the rail
     * (k_rail). */
    PAGE_WHEEL,
    /* Netplay (online co-op, enhance_net.h): after Wheel in number, after
     * Saves on the rail. */
    PAGE_NETPLAY, PAGE_COUNT
};
/* The rail's order: the numbers above stay, the rail reads this. */
static const int k_rail[PAGE_COUNT] = {
    PAGE_RENDER, PAGE_SHADERS, PAGE_PACK, PAGE_AUDIO, PAGE_GAME, PAGE_MODS, PAGE_STATS,
    PAGE_CONTROLS, PAGE_WHEEL, PAGE_DEBUG, PAGE_SAVES, PAGE_NETPLAY, PAGE_RECORDINGS, PAGE_FILES,
    PAGE_START,
};
static const char *const s_page_name[PAGE_COUNT] = {
    "Render", "Shaders", "Pack", "Audio", "Game", "Mods", "Stats", "Controls", "Debug", "Saves",
    "Recordings", "Files", "Start", "Wheel", "Netplay"
};
/* Each section's intro line (A.8): the toolkit's below, a title's through
 * enhance_menu_page_intro. Held for the section header to draw. */
static const char *s_page_intro[PAGE_COUNT];
static const char *const k_page_intro[PAGE_COUNT] = {
    "How the game is drawn and shown: resolution, filtering, aspect and pacing.",
    "Post-processing shaders over the picture, saved as profiles.",
    "A pack made from your game: world textures, art, font and text; a blend hides tile repeats.",
    "How loud the game plays, over everything it mixes.",
    "Options this game adds.",
    "Mods built into this game: turn them on or off and set their options.",
    "Live numbers: frame rate, frame time and the draw counts.",
    "What each action is bound to, on the pad and the keyboard, and the mouse.",
    "The renderer's state and the trace channels, for bug reports.",
    "This game's saves: export them to a zip, or import one from another computer.",
    "Record what the pad does and play it back, to show a bug or repeat a run.",
    "Where the settings are saved, and the way back to the defaults.",
    "Before you play: the settings most players change first. Start game saves them.",
    "Your wheel: its rotation, the steering lock, its centre and the forces you feel.",
    "Play together over a local network: one player hosts, the other joins by address.",
};

/* ---- the toolkit's items ------------------------------------------------ */

static const char *const k_aniso[] = { "0", "2", "4", "8", "16", NULL };
static const char *const k_filter[] = { "nearest", "linear", "integer", NULL };
static const char *const k_pacing[] = { "spin", "sleep", NULL };
/* present.vsync: indexes match enum nv2a_vsync. */
static const char *const k_vsync[] = { "stock", "on", "off", NULL };
static const char *const k_aspect[] = { "4:3", "16:9", "16:10", "21:9", NULL };
static const char *const k_movie[] = { "black", "fit", "fill", NULL };
static const char *const k_surface[] = { "auto", "window", "internal", NULL };
static const char *const k_ui_fit[] = { "display", "output", NULL };
static const char *const k_theme[] = { "stock", "game", NULL };
static const char *const k_onoff[] = { "off", "on", NULL };
/* input.mouse_capture in the menu's order; the enum's is focus, click, never. */
static const char *const k_capture[] = { "click", "focus", "never", NULL };

/* pack_off as the menu last asked for it: the pack toggle and the kind
 * toggles share the field, and a request only lands at the next flip, so
 * reading nv2a_host_opts back between two changes would lose the first. */
static unsigned s_pack_off;

static int on_text(const char *v)
{
    return v && (!strcmp(v, "true") || !strcmp(v, "on"));
}

static void req(void (*edit)(struct nv2a_host_opts *, const char *), const char *v,
                unsigned mask)
{
    struct nv2a_host_opts o = *nv2a_host_opts();
    edit(&o, v);
    nv2a_host_opts_request(&o, mask);
}

static void e_scale(struct nv2a_host_opts *o, const char *v) { o->render_scale = (unsigned)atoi(v); }
static void e_aniso(struct nv2a_host_opts *o, const char *v) { o->aniso = (unsigned)atoi(v); }
static void e_snap(struct nv2a_host_opts *o, const char *v) { o->snap_2d = on_text(v); }
static void e_full(struct nv2a_host_opts *o, const char *v) { o->fullscreen = on_text(v); }
static void e_overscan(struct nv2a_host_opts *o, const char *v) { o->overscan = (unsigned)atoi(v); }
static void e_pack(struct nv2a_host_opts *o, const char *v) { (void)v; o->pack_off = s_pack_off; }
static void e_detile(struct nv2a_host_opts *o, const char *v) { o->detile = on_text(v); }

static int index_of(const char *const *c, const char *v)
{
    for (int i = 0; c[i]; i++)
        if (!strcmp(c[i], v))
            return i;
    return -1;
}

static void e_filter(struct nv2a_host_opts *o, const char *v)
{
    int i = index_of(k_filter, v);
    o->present_filter = i < 0 ? NV2A_PRESENT_NEAREST : i;
}

static void e_movie(struct nv2a_host_opts *o, const char *v)
{
    int i = index_of(k_movie, v);
    o->movie_mode = i < 0 ? NV2A_MOVIE_BLACK : i;
}

static void set_scale(const struct enhance_item *it, const char *v) { (void)it; req(e_scale, v, NV2A_OPT_SCALE); }
static void set_aniso(const struct enhance_item *it, const char *v) { (void)it; req(e_aniso, v, NV2A_OPT_ANISO); }
static void set_snap(const struct enhance_item *it, const char *v) { (void)it; req(e_snap, v, NV2A_OPT_SNAP2D); }
static void set_detile(const struct enhance_item *it, const char *v) { (void)it; req(e_detile, v, NV2A_OPT_DETILE); }
static void set_filter(const struct enhance_item *it, const char *v) { (void)it; req(e_filter, v, NV2A_OPT_FILTER); }
static void set_full(const struct enhance_item *it, const char *v) { (void)it; req(e_full, v, NV2A_OPT_FULLSCREEN); }
static void set_overscan(const struct enhance_item *it, const char *v) { (void)it; req(e_overscan, v, NV2A_OPT_OVERSCAN); }
static void set_movie(const struct enhance_item *it, const char *v) { (void)it; req(e_movie, v, NV2A_OPT_MOVIE); }

static void set_pacing(const struct enhance_item *it, const char *v)
{
    (void)it;
    xbox_enhance_set_pacing(strcmp(v, "spin") ? XBOX_PACING_SLEEP : XBOX_PACING_SPIN);
}

/* present.vsync (nv2a_host_vsync): every presenter reads it at its next
 * present, on its own thread, so the switch needs no flip. */
static void set_vsync(const struct enhance_item *it, const char *v)
{
    int i;
    (void)it;
    for (i = 0; k_vsync[i] && strcmp(k_vsync[i], v); i++)
        ;
    if (k_vsync[i])
        nv2a_host_vsync_set(i);
}

/* The pack toggle and the kinds: bits of the one pack_off field. */
static void set_pack_bit(const struct enhance_item *it, const char *v)
{
    unsigned bit = (unsigned)(uintptr_t)it->user;
    if (on_text(v))
        s_pack_off &= ~bit;
    else
        s_pack_off |= bit;
    req(e_pack, v, NV2A_OPT_PACK);
}

/* textures.pack, the picker: the file goes to the walker, which loads it
 * at the next flip (nv2a_host_pack_request) and every texture uploads
 * again; "none" drops the pack. Save keeps the choice for the next start. */
static void status(const char *fmt, ...);
static const char *pack_full(const char *v);
static void set_pack_file(const struct enhance_item *it, const char *v)
{
    char path[1024];
    (void)it;
    if (xbox_enhance_pack_path(pack_full(v), path, sizeof path)) {
        nv2a_host_pack_request(path);
        status("Loading %s", v);
    } else {
        nv2a_host_pack_request(NULL);
        status("No texture pack");
    }
}

/* overlay.ui_scale and ui_fit: live, the atlas baked again between
 * frames at the new size. The draw that follows the change
 * still measures with the old atlas; the menu composes again once the
 * atlas's generation moves. */
static void set_ui_scale(const struct enhance_item *it, const char *v)
{
    (void)it;
    nv2a_overlay_set_ui_scale((float)atof(v));
    nv2a_overlay_rebake();
}

static void set_ui_fit(const struct enhance_item *it, const char *v)
{
    (void)it;
    nv2a_overlay_set_ui_fit(strcmp(v, "output") != 0);
    nv2a_overlay_rebake();
}

/* overlay.theme: live. The theme in force is a published copy the
 * presenters read each frame (nv2a_overlay_set_theme), so the next draw
 * is in the new colours; the solve is a few milliseconds, once. */
static void set_theme(const struct enhance_item *it, const char *v)
{
    (void)it;
    enhance_theme_apply(!strcmp(v, "game"));
}

static const char *theme_unavailable(const struct enhance_item *it)
{
    (void)it;
    return enhance_theme_unavailable();
}

static void set_stats(const struct enhance_item *it, const char *v)
{
    (void)it;
    nv2a_overlay_set_stats(on_text(v));
}

static void set_capture(const struct enhance_item *it, const char *v)
{
    xbox_mouse_opts o;
    int i = index_of(k_capture, v);
    (void)it;
    xbox_InputMouseGetOpts(&o);
    o.capture = i == 0 ? XBOX_MOUSE_CAPTURE_CLICK
              : i == 2 ? XBOX_MOUSE_CAPTURE_NEVER : XBOX_MOUSE_CAPTURE_FOCUS;
    /* Through the options ring: the window thread applies it. */
    xbox_InputMouseOpts(&o);
}

/* The player's value, not the one fitted to the GPU: a 30 run
 * at 19 on this machine reads, compares and saves as 30, so a save does
 * not turn the fit into the player's choice. */
static const char *get_scale(const struct enhance_item *it, char *b, size_t n)
{
    unsigned a = nv2a_host_render_scale_asked();
    (void)it;
    snprintf(b, n, "%u", a ? a : nv2a_host_render_scale());
    return b;
}

static const char *get_aniso(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%u", nv2a_host_opts()->aniso);
    return b;
}

static const char *get_snap(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%s", nv2a_host_opts()->snap_2d ? "true" : "false");
    return b;
}

static const char *get_detile(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%s", nv2a_host_opts()->detile ? "on" : "off");
    return b;
}

static const char *get_filter(const struct enhance_item *it, char *b, size_t n)
{
    int f = nv2a_host_opts()->present_filter;
    (void)it;
    snprintf(b, n, "%s", k_filter[f >= 0 && f <= 2 ? f : 0]);
    return b;
}

static const char *get_full(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%s", nv2a_host_opts()->fullscreen ? "true" : "false");
    return b;
}

static const char *get_pacing(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%s", xbox_PacingMode() == XBOX_PACING_SPIN ? "spin" : "sleep");
    return b;
}

static const char *get_vsync(const struct enhance_item *it, char *b, size_t n)
{
    int m = nv2a_host_vsync_mode();
    (void)it;
    snprintf(b, n, "%s", k_vsync[m >= 0 && m <= NV2A_VSYNC_OFF ? m : 0]);
    return b;
}

static const char *get_overscan(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%u", nv2a_host_opts()->overscan);
    return b;
}

static const char *get_movie(const struct enhance_item *it, char *b, size_t n)
{
    int m = nv2a_host_opts()->movie_mode;
    (void)it;
    snprintf(b, n, "%s", k_movie[m >= 0 && m <= 2 ? m : 0]);
    return b;
}

static const char *get_pack_bit(const struct enhance_item *it, char *b, size_t n)
{
    unsigned bit = (unsigned)(uintptr_t)it->user;
    snprintf(b, n, "%s", (s_pack_off & bit) ? "off" : "on");
    if (it->kind == ENHANCE_ITEM_TOGGLE)
        snprintf(b, n, "%s", (s_pack_off & bit) ? "false" : "true");
    return b;
}

static const char *get_stats(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%s", nv2a_overlay_stats() ? "true" : "false");
    return b;
}

static void set_net_line(const struct enhance_item *it, const char *v)
{
    (void)it;
    enhance_net_show_line(on_text(v));
}

static const char *get_net_line(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%s", enhance_net_line_shown() ? "true" : "false");
    return b;
}

static void set_net_discover(const struct enhance_item *it, const char *v)
{
    (void)it;
    enhance_net_set_discover(on_text(v));
}

static const char *get_net_discover(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%s", enhance_net_discover_on() ? "true" : "false");
    return b;
}

static const char *get_capture(const struct enhance_item *it, char *b, size_t n)
{
    xbox_mouse_opts o;
    (void)it;
    xbox_InputMouseGetOpts(&o);
    snprintf(b, n, "%s", o.capture == XBOX_MOUSE_CAPTURE_CLICK ? "click"
                         : o.capture == XBOX_MOUSE_CAPTURE_NEVER ? "never" : "focus");
    return b;
}

/* input.pad_square_left / _right: a copy of the pad setup in force with
 * one bit changed, installed whole; the poll reads it at the next frame.
 * .user picks the stick (0 left, 1 right). */
static void set_square(const struct enhance_item *it, const char *v)
{
    xbox_pad_setup s;
    xbox_InputPadSetup(&s);
    if (it->user)
        s.square_right = (uint8_t)on_text(v);
    else
        s.square_left = (uint8_t)on_text(v);
    xbox_InputSetPadSetup(&s);
}

static const char *get_square(const struct enhance_item *it, char *b, size_t n)
{
    xbox_pad_setup s;
    xbox_InputPadSetup(&s);
    snprintf(b, n, "%s", (it->user ? s.square_right : s.square_left) ? "true" : "false");
    return b;
}

/* display.hud_margin: a plain store the HUD layer reads per call. */
static void set_hud_margin(const struct enhance_item *it, const char *v)
{
    (void)it;
    hud_layer_set_margin(atoi(v));
}

static const char *get_hud_margin(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%d", hud_layer_margin());
    return b;
}

#define ITEM(k, l, p, kd) .key = k, .label = l, .page = p, .kind = kd

/* Listed only when a mod registered a HUD table (build_slots): without
 * one the key changes nothing. */
static const struct enhance_item k_hud_margin = {
    ITEM("display.hud_margin", "HUD margin", "Render", ENHANCE_ITEM_RANGE), .lo = 0, .hi = 64,
    .step = 4, .note = "wide aspect", .set = set_hud_margin, .get = get_hud_margin,
    .live = ENHANCE_LIVE, .def = "0",
    .help = "Pulls the HUD in from the screen edges on a wide picture"
};

/* render.ao (nv2a_scene_ao.h): the backends read the config each flip, so
 * a change lands at the next one; turning it on remakes the depth buffers
 * as samplable (their next pass clears them, as new ones). */
static void set_ao(const struct enhance_item *it, const char *v)
{
    struct nv2a_ao_cfg c = *nv2a_ao_cfg();
    double x = atof(v);
    if (it->user == (void *)(uintptr_t)0)
        c.on = on_text(v);
    else if (it->user == (void *)(uintptr_t)1)
        c.strength = (float)(x < 0.0 ? 0.0 : x > 2.0 ? 2.0 : x);
    else
        c.radius = (float)(x < 2.0 ? 2.0 : x > 32.0 ? 32.0 : x);
    nv2a_ao_cfg_set(&c);
}

static const char *get_ao(const struct enhance_item *it, char *b, size_t n)
{
    const struct nv2a_ao_cfg *c = nv2a_ao_cfg();
    if (it->user == (void *)(uintptr_t)0)
        snprintf(b, n, "%s", c->on ? "true" : "false");
    else
        snprintf(b, n, "%g", it->user == (void *)(uintptr_t)1 ? c->strength : c->radius);
    return b;
}

/* Not const: a game whose art AO does not suit (render.ao_suited = false,
 * the cel-shaded ones) gets the note and the hint that say so, read when
 * the menu is built; the option still works there. */
static struct enhance_item s_ao[] = {
    { ITEM("render.ao", "Ambient occlusion", "Render", ENHANCE_ITEM_TOGGLE), .set = set_ao,
      .get = get_ao, .def = "false", .user = (void *)(uintptr_t)0 },
    { ITEM("render.ao_strength", "AO strength", "Render", ENHANCE_ITEM_RANGE), .lo = 0,
      .hi = 2, .step = 0.1, .set = set_ao, .get = get_ao, .def = "1.5",
      .user = (void *)(uintptr_t)1, .help = "How dark the occluded creases get" },
    { ITEM("render.ao_radius", "AO radius", "Render", ENHANCE_ITEM_RANGE), .lo = 2, .hi = 32,
      .step = 2, .set = set_ao, .get = get_ao, .def = "20", .user = (void *)(uintptr_t)2,
      .help = "How far the occlusion reaches, in Xbox pixels" },
};

static void ao_items(void)
{
    int suited = enhance_cfg_bool("render.ao_suited", 1);
    s_ao[0].note = suited ? NULL : "not for this art";
    s_ao[0].help = suited ? "Shades the creases and contacts of the 3D scene, under the HUD"
                          : "This game's flat-shaded art gains little from it; off is "
                            "recommended";
    /* The CPU renderer has no AO pass: the rows stay, so a config shared
     * with a GPU run keeps its values, but say they do nothing here. */
    if (pb_backend_is("cpu")) {
        s_ao[0].note = "no effect on CPU";
        s_ao[0].help = "The CPU renderer does not draw it; Metal and Direct3D 11 do";
    } else if (pb_backend_is("gles")) {
        s_ao[0].note = "no effect on GLES";
        s_ao[0].help = "The OpenGL ES renderer does not draw it yet; Metal and Direct3D 11 do";
    }
}

/* kernel_language.h's side, declared here as kernel_pacing.h's are: the
 * menu takes no kernel header. */
const char *const *xbox_LanguagesShipped(void);
uint32_t xbox_LanguageFromCode(const char *code);
const char *xbox_LanguageName(uint32_t lang);

/* Listed only when the game declares its languages (game.toml [system]
 * languages): the choices are those, and the title reads XC_LANGUAGE once
 * at boot, so a change waits for the next run. */
static struct enhance_item s_language = {
    ITEM("system.language", "Language", "Game", ENHANCE_ITEM_CHOICE),
    .live = ENHANCE_LIVE_RESTART, .def = "en"
};
static char s_language_help[HELP_LEN];

static void language_item(void)
{
    const char *const *l = xbox_LanguagesShipped();
    size_t n;
    s_language.choices = l;
    n = (size_t)snprintf(s_language_help, sizeof s_language_help,
                         "The language the game is told the console is set to:");
    for (int i = 0; l[i] && n < sizeof s_language_help; i++)
        n += (size_t)snprintf(s_language_help + n, sizeof s_language_help - n, "%s%s %s",
                              i ? ", " : " ", l[i], xbox_LanguageName(xbox_LanguageFromCode(l[i])));
    s_language.help = s_language_help;
}

/* The touch controls (enhance_touch.h): live, the config published again
 * at once; the controls show with it when the menu closes. */
static const char *const k_touch[] = { "auto", "on", "off", NULL };

static void set_touch(const struct enhance_item *it, const char *v)
{
    enhance_touch_set(it->key, v);
}

static const char *get_touch(const struct enhance_item *it, char *b, size_t n)
{
    return enhance_touch_get(it->key, b, n);
}

/* Tilt steering (enhance_tilt.h): live, the config published again at
 * once; the Re-centre row is an action. */
static void set_tilt(const struct enhance_item *it, const char *v)
{
    enhance_tilt_set(it->key, v);
}

static const char *get_tilt(const struct enhance_item *it, char *b, size_t n)
{
    return enhance_tilt_get(it->key, b, n);
}

/* The padrec.* keys (pad-recording-ui R8), as enhance_padrec.c reads them. */
static const char *const k_padrec_start[] = { "menu_close", "now", NULL };
static const char *const k_padrec_clock[] = { "auto", "poll", "flip", NULL };
static const char *const k_padrec_hud[] = { "auto", "off", NULL };

static void set_padrec(const struct enhance_item *it, const char *v)
{
    enhance_padrec_set_key(it->key, v);
}

/* audio.volume (apu_gain.h): the APU frame thread reads the level each
 * period, so a change is heard within a few milliseconds. */
static void set_volume(const struct enhance_item *it, const char *v)
{
    (void)it;
    apu_master_volume_set((int)(atof(v) + 0.5));
}

static const char *get_volume(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    snprintf(b, n, "%d", apu_master_volume());
    return b;
}

/* The D3D11 windows draw the overlay in the backend's present, which no
 * guest has started before the launch page; the Win32 window has no hook. */
/* Netplay rows (enhance_net.h). */
static const char *const k_net_role[] = { "host", "join", NULL };

static const char *get_net_status(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    enhance_net_status_text(b, n);
    return b;
}

static void set_net_action(const struct enhance_item *it, const char *v)
{
    (void)v;
    if (it->user)
        enhance_net_leave();
    else
        enhance_net_pause_toggle();
}

static const char *net_unavailable(const struct enhance_item *it)
{
    (void)it;
    return enhance_net_state() == ENET_RUNNING ? NULL : "No session is running";
}

/* Quit after a desync (det-apu-wallclock D5): the game plays on alone,
 * and this is the way out the frozen window used to lack. */
static void set_net_quit(const struct enhance_item *it, const char *v)
{
    (void)it;
    (void)v;
    enhance_net_quit();
}

static const char *net_quit_unavailable(const struct enhance_item *it)
{
    (void)it;
    return enhance_net_desynced() ? NULL : "Only after a session ends out of step";
}

static const char *prelaunch_unavailable(const struct enhance_item *it)
{
    (void)it;
#ifdef _WIN32
    return "No launch page on Windows yet";
#else
    return pb_backend_is("d3d11") ? "No launch page with the Direct3D 11 renderer yet" : NULL;
#endif
}

/* Not const: scale_top sets the Render scale row's top to the device's
 * (k_items[0], nv2a_host_scale_max). */
static struct enhance_item k_items[] = {
    { ITEM("render.scale", "Render scale", "Render", ENHANCE_ITEM_RANGE), .lo = 1, .hi = 4,
      .step = 1, .set = set_scale, .get = get_scale, .live = ENHANCE_LIVE_FLUSH, .def = "1",
      .help = "Draws the 3D at a multiple of the Xbox resolution: sharper, slower" },
    { ITEM("render.snap_2d", "2D on guest grid", "Render", ENHANCE_ITEM_TOGGLE),
      .note = "scale 2+", .set = set_snap, .get = get_snap, .def = "false",
      .help = "Keeps stock 2D art on the Xbox pixel grid so scaled menus do not"
               " shimmer; art a texture pack upscaled 2x to 15x keeps its detail" },
    { ITEM("render.aniso", "Anisotropic filtering", "Render", ENHANCE_ITEM_CHOICE),
      .choices = k_aniso, .set = set_aniso, .get = get_aniso, .flags = ENHANCE_ITEM_NUMERIC,
      .def = "0", .help = "Sharper textures on surfaces seen at an angle" },
    { ITEM("present.filter", "Scaling filter", "Render", ENHANCE_ITEM_CHOICE),
      .choices = k_filter, .set = set_filter, .get = get_filter, .def = "nearest",
      .help = "How the picture is stretched to the window: nearest is crisp, linear smooth" },
    { ITEM("present.fullscreen", "Fullscreen", "Render", ENHANCE_ITEM_TOGGLE), .set = set_full,
      .get = get_full, .live = ENHANCE_LIVE_FLUSH, .def = "false",
      .help = "Fills the screen with a borderless window" },
    { ITEM("present.pacing", "Frame pacing", "Render", ENHANCE_ITEM_CHOICE),
      .choices = k_pacing, .set = set_pacing, .get = get_pacing, .def = "sleep",
      .help = "How the frame rate is held steady: sleep saves power, spin is tighter" },
    { ITEM("present.vsync", "VSync", "Render", ENHANCE_ITEM_CHOICE), .choices = k_vsync,
      .set = set_vsync, .get = get_vsync, .def = "stock",
      .help = "Waits for the display before showing a frame: no tearing, a frame more"
              " latency. Stock keeps the renderer's own default" },
    { ITEM("display.aspect", "Aspect ratio", "Render", ENHANCE_ITEM_CHOICE),
      .choices = k_aspect, .live = ENHANCE_LIVE_RESTART, .def = "4:3",
      .help = "The picture shape the game is told to draw for" },
    { ITEM("display.overscan", "Overscan crop", "Render", ENHANCE_ITEM_RANGE), .lo = 0,
      .hi = NV2A_OVERSCAN_MAX, .step = 4, .note = "4:3 only", .set = set_overscan,
      .get = get_overscan, .def = "0",
      .help = "Crops the border a TV would hide, in pixels per side" },
    { ITEM("display.movie", "Movies", "Render", ENHANCE_ITEM_CHOICE), .choices = k_movie,
      .set = set_movie, .get = get_movie, .def = "black",
      .help = "What fills the screen around full-motion video" },
    { ITEM("present.surface", "Present surface", "Render", ENHANCE_ITEM_CHOICE),
      .choices = k_surface, .live = ENHANCE_LIVE_RESTART, .def = "auto",
      .help = "The window surface the picture is shown on; auto picks the best one" },
    /* Live: the presenter bakes the atlas again. */
    { ITEM("overlay.ui_scale", "Overlay scale", "Render", ENHANCE_ITEM_RANGE), .lo = 0.75,
      .hi = 2.0, .step = 0.25, .set = set_ui_scale, .def = "1",
      .help = "Sizes the menu and the overlays over the size the display picks: larger "
              "for a TV across the room" },
    /* Live like the ui scale. */
    { ITEM("overlay.ui_fit", "Overlay fit", "Render", ENHANCE_ITEM_CHOICE),
      .choices = k_ui_fit, .set = set_ui_fit, .def = "display",
      .help = "What the overlay's size follows: the display (larger on a handheld) or the "
              "picture's height alone" },
    /* overlay-menu-rework D9: off (stock) by default; live. */
    { ITEM("overlay.theme", "Menu colours", "Render", ENHANCE_ITEM_CHOICE),
      .choices = k_theme, .set = set_theme, .def = "stock", .unavailable = theme_unavailable,
      .help = "The menu in its own colours (stock) or in the game's: its accent, and panels "
              "on its hue, each kept readable" },
    /* textures.pack (s_pack_pick) names the file; this toggle is the
     * session's only, a quick look at the game without it. Its key is
     * never saved nor read. */
    { ITEM("textures.session", "Use the pack", "Pack", ENHANCE_ITEM_TOGGLE),
      .set = set_pack_bit, .get = get_pack_bit, .live = ENHANCE_LIVE_FLUSH,
      .flags = ENHANCE_ITEM_NOSAVE, .def = "true", .user = (void *)(uintptr_t)NV2A_PACK_OFF_ALL,
      .help = "Turns the pack off and on for this session, to compare with the game's own" },
    { ITEM("textures.art", "Pack art", "Pack", ENHANCE_ITEM_CHOICE), .choices = k_onoff,
      .set = set_pack_bit, .get = get_pack_bit, .live = ENHANCE_LIVE_FLUSH, .def = "on",
      .user = (void *)(uintptr_t)NV2A_PACK_OFF_ART,
      .help = "Uses the pack's HUD pieces and other images in place of the game's" },
    { ITEM("textures.font", "Pack font", "Pack", ENHANCE_ITEM_CHOICE), .choices = k_onoff,
      .set = set_pack_bit, .get = get_pack_bit, .live = ENHANCE_LIVE_FLUSH, .def = "on",
      .user = (void *)(uintptr_t)NV2A_PACK_OFF_FONT,
      .help = "Uses the pack's font in place of the game's" },
    { ITEM("textures.text", "Pack text", "Pack", ENHANCE_ITEM_CHOICE), .choices = k_onoff,
      .set = set_pack_bit, .get = get_pack_bit, .live = ENHANCE_LIVE_FLUSH, .def = "on",
      .user = (void *)(uintptr_t)NV2A_PACK_OFF_TEXT,
      .help = "Uses the pack's text images in place of the game's" },
    { ITEM("textures.world", "Pack world", "Pack", ENHANCE_ITEM_CHOICE), .choices = k_onoff,
      .set = set_pack_bit, .get = get_pack_bit, .live = ENHANCE_LIVE_FLUSH, .def = "on",
      .user = (void *)(uintptr_t)NV2A_PACK_OFF_WORLD,
      .help = "Uses the pack's world textures in place of the game's" },
    { ITEM("textures.detile", "Hide tile repeats", "Pack", ENHANCE_ITEM_CHOICE),
      .choices = k_onoff, .set = set_detile, .get = get_detile, .def = "off",
      .help = "Blends shifted copies of the ground textures the pack marks, so their "
              "repeat does not show" },
    { ITEM("audio.volume", "Master volume", "Audio", ENHANCE_ITEM_RANGE), .lo = 0,
      .hi = APU_MASTER_VOLUME_MAX, .step = 5, .set = set_volume, .get = get_volume,
      .def = "100",
      .help = "The whole game's sound: 100 is as the game mixes it; the scale follows the "
              "ear, so 50 is -12 dB" },
    { ITEM("overlay.stats", "Stats strip", "Stats", ENHANCE_ITEM_TOGGLE), .set = set_stats,
      .get = get_stats, .def = "false",
      .help = "Shows frame time and rate in a strip over the game" },
    { ITEM("input.mouse_capture", "Capture", "Controls", ENHANCE_ITEM_CHOICE),
      .choices = k_capture, .set = set_capture, .get = get_capture,
      .def = "focus", .help = "When the game takes the mouse: on focus, on a click, or never" },
    { ITEM("input.pad_square_left", "Square left stick", "Controls", ENHANCE_ITEM_TOGGLE),
      .set = set_square, .get = get_square, .def = "false",
      .help = "Full diagonals: a round stick's corner reads as the Duke's square gate" },
    { ITEM("input.pad_square_right", "Square right stick", "Controls", ENHANCE_ITEM_TOGGLE),
      .set = set_square, .get = get_square, .def = "false", .user = (void *)(uintptr_t)1,
      .help = "The same for the right stick" },
    { ITEM("touch.controls", "Touch controls", "Controls", ENHANCE_ITEM_CHOICE),
      .choices = k_touch, .set = set_touch, .get = get_touch, .def = "auto",
      .help = "On-screen controls while no pad is connected: auto shows them on a phone or "
              "tablet; on needs a touch screen" },
    { ITEM("touch.opacity", "Touch opacity", "Controls", ENHANCE_ITEM_RANGE), .lo = 0.1,
      .hi = 1.0, .step = 0.1, .set = set_touch, .get = get_touch, .def = "0.5",
      .help = "How solid the touch controls are while no finger presses them" },
    { ITEM("touch.scale", "Touch size", "Controls", ENHANCE_ITEM_RANGE), .lo = 0.5, .hi = 2.0,
      .step = 0.25, .set = set_touch, .get = get_touch, .def = "1",
      .help = "The touch controls' size: larger for big thumbs, smaller to see more" },
    { ITEM("tilt.enabled", "Tilt steering", "Controls", ENHANCE_ITEM_TOGGLE),
      .set = set_tilt, .get = get_tilt, .def = "false",
      .help = "Steer by turning the phone like a wheel. A pad's stick or the touch stick "
              "takes over while it moves" },
    { ITEM("tilt.range", "Full lock at", "Controls", ENHANCE_ITEM_RANGE), .lo = 10, .hi = 90,
      .step = 5, .set = set_tilt, .get = get_tilt, .def = "30",
      .help = "Degrees of turn for full steering: lower is quicker, higher is finer" },
    { ITEM("tilt.dead_zone", "Dead zone", "Controls", ENHANCE_ITEM_RANGE), .lo = 0, .hi = 10,
      .step = 1, .set = set_tilt, .get = get_tilt, .def = "2",
      .help = "Degrees around the centre that steer nothing, so a steady hand drives "
              "straight" },
    { ITEM("tilt.smoothing", "Smoothing", "Controls", ENHANCE_ITEM_RANGE), .lo = 0, .hi = 1,
      .step = 0.1, .set = set_tilt, .get = get_tilt, .def = "0.5",
      .help = "Higher hides the hand's shake but answers later" },
    { ITEM("tilt.invert", "Invert tilt", "Controls", ENHANCE_ITEM_TOGGLE), .set = set_tilt,
      .get = get_tilt, .def = "false", .help = "Tilt steers the other way" },
    { ITEM("tilt.recentre", "Re-centre", "Controls", ENHANCE_ITEM_ACTION), .set = set_tilt,
      .help = "Takes the way you hold the phone now as straight ahead (also on the touch "
              "controls' CENTRE button)" },
    { ITEM("padrec.start", "Start", "Recordings", ENHANCE_ITEM_CHOICE),
      .choices = k_padrec_start, .set = set_padrec, .def = "menu_close",
      .help = "When a record or playback started here begins: as the menu closes, or now" },
    { ITEM("padrec.clock", "Clock", "Recordings", ENHANCE_ITEM_CHOICE),
      .choices = k_padrec_clock, .set = set_padrec, .def = "auto",
      .help = "What a record's steps count: the game's pad reads (poll), its frames "
              "(flip), or the game's pick (auto)" },
    { ITEM("overlay.padrec_hud", "Strip", "Recordings", ENHANCE_ITEM_CHOICE),
      .choices = k_padrec_hud, .set = set_padrec, .def = "auto",
      .help = "The strip over the game while a record or playback runs" },
    /* Netplay (enhance_net.h): a session starts with the run, so Start
     * (a row of its own, R_NET) keeps the role, the address and the delay
     * and restarts the game into the session (coop-p1-lockstep D11). */
    { ITEM("net.status", "Session", "Netplay", ENHANCE_ITEM_INFO), .get = get_net_status,
      .help = "This run's session: who you play with, the input delay and the round trip" },
    { ITEM("net.discover", "Find games on this network", "Netplay", ENHANCE_ITEM_TOGGLE),
      .set = set_net_discover, .get = get_net_discover, .def = "true",
      .help = "Lists the games waiting for a player on your network, each joined with one "
              "press, and lets others find yours while you host. Off: type the address" },
    { ITEM("net.role", "Play as", "Netplay", ENHANCE_ITEM_CHOICE), .choices = k_net_role,
      .def = "host",
      .help = "Host waits for a player and plays on your saves; join connects to the host's "
              "address and plays on theirs. Your own saves are never touched by a join" },
    { ITEM("net.delay", "Input delay", "Netplay", ENHANCE_ITEM_RANGE), .lo = 1,
      .hi = 8, .step = 1, .def = "2",
      .help = "Pad reads between a press and the game seeing it, on both machines: 2 is "
              "67 ms at 30 fps. Raise it when the game waits for the partner often" },
    { ITEM("net.delay_auto", "Adaptive delay", "Netplay", ENHANCE_ITEM_TOGGLE), .def = "true",
      .help = "Each game sizes its own input delay from the link while you play: it rises "
              "when the partner's presses come late and settles back when the link is calm, "
              "never under Input delay. The host's choice counts for both" },
    { ITEM("overlay.net_stats", "Connection strip", "Netplay", ENHANCE_ITEM_TOGGLE),
      .set = set_net_line, .get = get_net_line, .def = "true",
      .help = "While playing together: the round trip, the input delay and how often the "
              "game waits for the partner, in the stats corner (under the stats strip when "
              "that is on). The dot turns yellow or red as the link gets worse" },
    { ITEM("net.own_view", "Own full-screen view", "Netplay", ENHANCE_ITEM_TOGGLE),
      .def = "false",
      .help = "In split screen, show only your own player, full screen. Only your window "
              "changes: the partner may keep the split screen. Takes effect at Start" },
    { ITEM("net.pause", "Pause or resume", "Netplay", ENHANCE_ITEM_ACTION),
      .set = set_net_action, .unavailable = net_unavailable,
      .help = "Holds both games until you resume; the partner sees a note" },
    { ITEM("net.leave", "Leave the session", "Netplay", ENHANCE_ITEM_ACTION),
      .set = set_net_action, .user = (void *)(uintptr_t)1, .unavailable = net_unavailable,
      .help = "Ends the session for both and restarts into normal play; the host's saves "
              "take the session's progress (a backup of the old ones is kept)" },
    { ITEM("net.quit", "Quit the game", "Netplay", ENHANCE_ITEM_ACTION),
      .set = set_net_quit, .unavailable = net_quit_unavailable,
      .help = "The session went out of step: the two games no longer agree, so this one "
              "plays on alone and the session's saves were not copied to yours. Quits the game; the "
              "desync report stays in the netplay folder" },
    /* The launch page (enhance_prelaunch.h): read once at start, so a
     * change shows at the next launch. Its rows are placed by hand (the
     * Start and Files sections), never by slot_rows. */
    { ITEM("prelaunch.show", "Launch page", "Start", ENHANCE_ITEM_TOGGLE),
      .live = ENHANCE_LIVE_RESTART, .def = "false", .unavailable = prelaunch_unavailable,
      .help = "Opens the menu's Start section before the game starts, to set the picture, "
              "sound and controls first" },
};
#define N_ITEMS ((int)(sizeof k_items / sizeof k_items[0]))

/* The pack picker: "none", then the .pack files in <root>/textures and
 * <exe dir>/textures by name (a name in both is the user root's, as
 * xbox_enhance_pack_path finds it), then the value in force when it is
 * none of those (a path from the defaults file), so it stays reachable.
 * Listed at each open: a pack copied in while the game runs shows next
 * time. A file is only ever listed here; the key alone loads one. */
#define PACKS_MAX 32
static char s_pack_name[PACKS_MAX + 2][VAL_MAX];
static const char *s_pack_choice[PACKS_MAX + 4];

/* a and b name one file. */
static int pack_same_file(const char *a, const char *b)
{
#ifdef _WIN32
    char fa[1024], fb[1024];
    return _fullpath(fa, a, sizeof fa) && _fullpath(fb, b, sizeof fb) && !_stricmp(fa, fb);
#else
    struct stat sa, sb;
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev
        && sa.st_ino == sb.st_ino;
#endif
}

/* The value as the picker shows it: a path to a pack in the textures
 * folder is that pack's listed name, which loads the same file. A Linux
 * install's launch.env names its pack by the whole path: the
 * row showed the path over its own label, and the listed name beside it
 * was a second choice for the same file. Any other path, as
 * it is. */
static const char *pack_shown(const char *v, char *b, size_t n)
{
    const char *a, *c, *name;
    char path[1024], vpath[1024];
    if (!v || !*v)
        return v;
    a = strrchr(v, '/');
    c = strrchr(v, '\\');
    name = a > c ? a + 1 : c ? c + 1 : NULL;
    /* v resolved as the loader does: a relative path is the executable's
     * directory's, not the cwd's. */
    if (!name || !*name || strlen(name) >= n
        || !xbox_enhance_pack_path(name, path, sizeof path)
        || !xbox_enhance_pack_path(v, vpath, sizeof vpath) || !pack_same_file(path, vpath))
        return v;
    snprintf(b, n, "%s", name);
    return b;
}

static const char *get_pack_file(const struct enhance_item *it, char *b, size_t n)
{
    (void)it;
    return pack_shown(enhance_cfg_string("textures.pack", "none"), b, n);
}

static struct enhance_item s_pack_pick = {
    ITEM("textures.pack", "Pack", "Pack", ENHANCE_ITEM_CHOICE), .choices = s_pack_choice,
    .set = set_pack_file, .get = get_pack_file, .live = ENHANCE_LIVE_FLUSH, .def = "none",
    .help = "The texture pack in use: the .pack files in the textures folder"
};

struct pack_list { int n, more; const char *dir; };
static int s_pack_more;         /* .pack files past PACKS_MAX, not listed */

static int pack_has(int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(s_pack_name[i], name))
            return 1;
    return 0;
}

/* A value the slots cut at VAL_MAX (a long path in the config) back to the
 * whole one: picking it again must load the file the config names, not a
 * cut path. */
static const char *pack_full(const char *v)
{
    const char *c = enhance_cfg_string("textures.pack", "none");
    size_t l = strlen(v);
    if (l == VAL_MAX - 1 && strlen(c) > l && !strncmp(c, v, l))
        return c;
    return v;
}

static int pack_ext(const char *x)
{
    for (int i = 0; i < 5; i++)
        if (tolower((unsigned char)x[i]) != ".pack"[i])
            return 0;
    return 1;
}

static int pack_emit(void *ctx, const struct fb_entry *e)
{
    struct pack_list *l = (struct pack_list *)ctx;
    size_t len = strlen(e->name);
    char path[1024];
    /* .PACK too: a Windows copy may come with any case. A folder, or a
     * link to nothing, named *.pack is no pack. */
    if (e->is_dir || e->name[0] == '.' || len < 6 || len >= VAL_MAX
        || !pack_ext(e->name + len - 5) || pack_has(l->n, e->name))
        return 0;
    snprintf(path, sizeof path, "%s/%s", l->dir, e->name);
    if (!e->link_ok || !nv2a_tex_pack_is_file(path))
        return 0;
    if (l->n >= PACKS_MAX) {
        l->more++;
        return 0;
    }
    snprintf(s_pack_name[l->n++], VAL_MAX, "%s", e->name);
    return 0;
}

static int pack_cmp(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static void pack_choices(const char *cur)
{
    char user[1024], exe[1024];
    struct pack_list l = { 0 };
    const char *keep[2];
    char shown[VAL_MAX];
    int k = 0;
    xbox_enhance_pack_dirs(user, exe, sizeof user);
    l.dir = user;
    fb_list_host(user, pack_emit, &l, NULL);
    l.dir = exe;
    fb_list_host(exe, pack_emit, &l, NULL);
    s_pack_more = l.more;
    qsort(s_pack_name, (size_t)l.n, sizeof s_pack_name[0], pack_cmp);
    s_pack_choice[k++] = "none";
    for (int i = 0; i < l.n; i++)
        s_pack_choice[k++] = s_pack_name[i];
    keep[0] = pack_shown(enhance_cfg_string("textures.pack", "none"), shown, sizeof shown);
    keep[1] = cur;
    for (int j = 0; j < 2; j++) {
        const char *v = keep[j];
        if (!v || !*v || !strcmp(v, "none") || pack_has(l.n, v))
            continue;
        snprintf(s_pack_name[l.n], VAL_MAX, "%s", v);
        s_pack_choice[k++] = s_pack_name[l.n++];
    }
    s_pack_choice[k] = NULL;
}

/* ---- slots ---------------------------------------------------------------- */

struct slot {
    const struct enhance_item *it;
    char key[64];
    char cur[VAL_MAX];          /* the value in force as the menu sees it */
    char base[VAL_MAX];         /* as loaded or last saved */
    int page;
    int mod;                    /* -1, or the mod an item or toggle is for */
    int toggle;                 /* the mod's enable toggle */
    int env;                    /* forced by the environment: read only */
    int dset;                   /* a descriptor setting's index, else -1 */
    const char *envname;        /* the env row that forces it, or NULL */
    /* A third-party toggle's forced enable setting (its env row or
     * display.aspect): named beside the row and in the State, but the
     * toggle stays switchable for mods."<id>" (v14). */
    const char *forced_by;
    const char *help;           /* the footer's text for its row, or NULL */
    const char *off;            /* the item's unavailable(): read only, why */
};

#define MODS_MAX 32
#define DSET_MAX 256            /* descriptor settings over every mod */
#define SLOTS_MAX (ENHANCE_MENU_MAX_ITEMS + 2 * XBOX_MOD_MAX_ITEMS + MODS_MAX + DSET_MAX + 16)
static struct slot s_slot[SLOTS_MAX];
/* The Mods page's toggle per mod, synthesized at the first open: its key
 * is mods.<name>, or for a descriptor mod with an enable setting that
 * setting's key (D4), which Save writes in the setting's own type. */
static struct enhance_item s_mod_toggle[MODS_MAX];
static char s_mod_key[MODS_MAX][64];
static int s_nslot, s_built;
static const struct enhance_item *s_title[ENHANCE_MENU_MAX_ITEMS];
static int s_ntitle;

int enhance_menu_add(const struct enhance_item *it)
{
    if (!it || !it->key || !it->label || s_ntitle >= ENHANCE_MENU_MAX_ITEMS)
        return 0;
    s_title[s_ntitle++] = it;
    return 1;
}

static int page_by_name(const char *name, int def)
{
    for (int p = 0; name && p < PAGE_COUNT; p++)
        if (!strcmp(name, s_page_name[p]))
            return p;
    return def;
}

/* The game's code default for the key (enhance_cfg_set_code_default, e.g.
 * present.pacing per build) as text in the item's own spelling, formatted
 * as cfg_value formats a value: 0 when none is set or it does not convert
 * for the item's kind, as the typed lookups then ignore it too. */
static int code_def_text(const struct enhance_item *it, const char *key, char *out, size_t n)
{
    long long i;
    double d;
    int c;
    switch (it->kind) {
    case ENHANCE_ITEM_TOGGLE:
        if (!enhance_cfg_code_default_bool(key, &c))
            return 0;
        snprintf(out, n, "%s", c ? "true" : "false");
        return 1;
    case ENHANCE_ITEM_CHOICE:
        if (it->flags & ENHANCE_ITEM_NUMERIC) {
            if (!enhance_cfg_code_default_int(key, &i))
                return 0;
            snprintf(out, n, "%lld", i);
        } else {
            if (!enhance_cfg_code_default_choice(key, it->choices, &c))
                return 0;
            snprintf(out, n, "%s", it->choices[c]);
        }
        return 1;
    case ENHANCE_ITEM_RANGE:
        if (!enhance_cfg_code_default_float(key, &d))
            return 0;
        snprintf(out, n, "%g", d);
        return 1;
    default:
        return 0;
    }
}

/* The item's code default as text: the game's (code_def_text), else the
 * descriptor's. 0 when neither has one. */
static int item_def(const struct enhance_item *it, const char *key, char *out, size_t n)
{
    if (code_def_text(it, key, out, n))
        return 1;
    if (!it->def)
        return 0;
    snprintf(out, n, "%s", it->def);
    return 1;
}

/* The value as the config has it, as text in the item's own spelling. */
static void cfg_value(const struct enhance_item *it, const char *key, char *out, size_t n)
{
    char def[128];
    if (!item_def(it, key, def, sizeof def))
        def[0] = 0;
    /* A choice read as a string takes any text: with no tier set, the
     * default is the checked one, as slot_stock has it. */
    if (it->kind == ENHANCE_ITEM_CHOICE && !(it->flags & ENHANCE_ITEM_NUMERIC)
        && enhance_cfg_source_of(key) == ENHANCE_SRC_DEFAULT) {
        snprintf(out, n, "%s", def);
        return;
    }
    switch (it->kind) {
    case ENHANCE_ITEM_TOGGLE:
        snprintf(out, n, "%s", enhance_cfg_bool(key, on_text(def)) ? "true" : "false");
        break;
    case ENHANCE_ITEM_CHOICE:
        if (it->flags & ENHANCE_ITEM_NUMERIC)
            snprintf(out, n, "%lld", enhance_cfg_int(key, atoll(def)));
        else
            snprintf(out, n, "%s", enhance_cfg_string(key, def));
        break;
    case ENHANCE_ITEM_RANGE:
        snprintf(out, n, "%g", enhance_cfg_float(key, atof(def)));
        break;
    default:
        out[0] = 0;
        break;
    }
}

static void slot_read(struct slot *s)
{
    char buf[VAL_MAX];
    const char *v = s->it->get ? s->it->get(s->it, buf, sizeof buf) : NULL;
    if (v)
        snprintf(s->cur, sizeof s->cur, "%s", v);
    else
        cfg_value(s->it, s->key, s->cur, sizeof s->cur);
}

/* Why the slot is read only now, if it is. Asked again at each open: a
 * session that started or ended since changes the answer. */
static void slot_off(struct slot *s)
{
    const struct enhance_item *it = s->it;
    s->off = !s->env && it->unavailable ? it->unavailable(it) : NULL;
    /* A mod a netplay session's run holds off (net-mods-off): its switch
     * and settings are the player's normal play, kept as they are. */
    if (!s->off && s->mod >= 0)
        s->off = xbox_mod_net_off_reason(s->mod);
    /* An option the OpenGL ES backend does not draw yet is read only and
     * says so, rather than a switch that does nothing (its caps grow with
     * gles-backend P6). The CPU path keeps its notes (ao_items). */
    if (!s->off && !s->env && pb_backend_is("gles"))
        s->off = enhance_backend_ignores(s->key, pb_backend_caps(), "gles");
    /* The settings a netplay session fixed at its start:
     * players pick their own before they connect. */
    if (!s->off && !s->env)
        s->off = enhance_net_locked(s->key, s->mod >= 0);
}

static struct slot *slot_add(const struct enhance_item *it, int page, int mod)
{
    struct slot *s;
    if (s_nslot >= SLOTS_MAX)
        return NULL;
    s = &s_slot[s_nslot++];
    memset(s, 0, sizeof *s);
    s->dset = -1;
    s->it = it;
    snprintf(s->key, sizeof s->key, "%s", it->key);
    s->page = page;
    s->mod = mod;
    s->env = enhance_cfg_source_of(s->key) == ENHANCE_SRC_ENV;
    slot_off(s);
    slot_read(s);
    memcpy(s->base, s->cur, sizeof s->base);
    return s;
}

/* A mod's XBOX_SET_LINK row reads and sets the item through these two, so
 * an item without them cannot be linked. */
const struct enhance_item *enhance_menu_toolkit_item(const char *key)
{
    for (int i = 0; key && i < N_ITEMS; i++)
        if (!strcmp(k_items[i].key, key))
            return k_items[i].get && k_items[i].set ? &k_items[i] : NULL;
    return NULL;
}

static void mod_toggle_set(const struct enhance_item *it, const char *v)
{
    xbox_mod_set_enabled((int)(intptr_t)it->user, on_text(v));
}

static const char *mod_toggle_get(const struct enhance_item *it, char *b, size_t n)
{
    snprintf(b, n, "%s", xbox_mod_switched((int)(intptr_t)it->user) ? "true" : "false");
    return b;
}

/* ---- descriptor settings (D2): one slot each, on the mod's page ---------- */

/* The slot's text is the value as the row shows it, without the unit: a
 * bool true/false, an enum its choice, a number at the step's decimals,
 * so a value the toolkit snapped reads back as the text it came from. */
static struct enhance_item s_set_item[DSET_MAX];
static int s_nset;

static const struct xbox_mod_setting *dset_of(const struct enhance_item *it, int *m,
                                              uint32_t *k)
{
    int u = (int)(intptr_t)it->user;
    *m = u >> 8;
    *k = (uint32_t)(u & 0xff);
    return &xbox_mod_desc_of(*m)->settings[*k];
}

/* A float with no step moves by a hundredth of its range. */
static double dset_step(const struct xbox_mod_setting *st)
{
    if (st->step > 0)
        return st->step;
    if (st->kind == XBOX_SET_INT || !(st->hi > st->lo))
        return 1;
    return (st->hi - st->lo) / 100;
}

/* The decimals a step needs: 0.05 shows 1.00, 0.5 shows 1.5. With no step
 * the computed one decides (0..0.01 moves by 0.0001: 4), so the text, which
 * is also the saved literal, is the value in use rather than a rounding. */
static int dset_decimals(const struct xbox_mod_setting *st)
{
    double x = dset_step(st);
    int d = 0;
    while (d < 6 && fabs(x - floor(x + 0.5)) > 1e-6) {
        x *= 10;
        d++;
    }
    return d;
}

static void dset_text(const struct xbox_mod_setting *st, double v, char *out, size_t n)
{
    int c = (int)v;
    switch (st->kind) {
    case XBOX_SET_BOOL:
        snprintf(out, n, "%s", v ? "true" : "false");
        return;
    case XBOX_SET_ENUM:
        snprintf(out, n, "%s", st->choices && c >= 0 ? st->choices[c] : "");
        return;
    case XBOX_SET_INT:
        snprintf(out, n, "%lld", (long long)v);
        return;
    default:
        snprintf(out, n, "%.*f", dset_decimals(st), v);
        return;
    }
}

static double dset_parse(const struct xbox_mod_setting *st, const char *v)
{
    int c;
    switch (st->kind) {
    case XBOX_SET_BOOL:
        return on_text(v);
    case XBOX_SET_ENUM:
        c = index_of(st->choices, v);
        return c < 0 ? 0 : c;
    default:
        return atof(v);
    }
}

static void dset_set(const struct enhance_item *it, const char *v)
{
    int m;
    uint32_t k;
    const struct xbox_mod_setting *st = dset_of(it, &m, &k);
    xbox_mod_setting_set(m, k, dset_parse(st, v));
}

static const char *dset_get(const struct enhance_item *it, char *b, size_t n)
{
    int m;
    uint32_t k;
    const struct xbox_mod_setting *st = dset_of(it, &m, &k);
    dset_text(st, xbox_mod_setting_value(m, k), b, n);
    return b;
}

/* Mod m's settings but its switch (the Enabled row is that), in the
 * descriptor's order. A failed mod gets none: its page lists them as
 * unavailable. */
static void dset_slots(int m)
{
    const struct xbox_mod_desc *d = xbox_mod_desc_of(m);
    if (!d || xbox_mod_state(m) == XBOX_MOD_FAILED)
        return;
    for (uint32_t k = 0; k < d->n_settings; k++) {
        const struct xbox_mod_setting *st = &d->settings[k];
        struct enhance_item *it;
        struct slot *s;
        /* A link's row is its toolkit item's own slot (detail_rows). */
        if ((st->flags & XBOX_SET_ENABLE) || st->kind == XBOX_SET_LINK ||
            !xbox_mod_setting_key(m, k))
            continue;
        if (s_nset >= DSET_MAX) {
            fprintf(stderr, LOGP "menu: more than %d mod settings; %s not listed\n", DSET_MAX,
                    xbox_mod_setting_key(m, k));
            continue;
        }
        it = &s_set_item[s_nset++];
        memset(it, 0, sizeof *it);
        it->key = xbox_mod_setting_key(m, k);
        it->label = st->label ? st->label : st->name;
        it->kind = st->kind == XBOX_SET_BOOL   ? ENHANCE_ITEM_TOGGLE
                 : st->kind == XBOX_SET_ENUM ? ENHANCE_ITEM_CHOICE
                                             : ENHANCE_ITEM_RANGE;
        it->choices = st->choices;
        it->lo = st->lo;
        it->hi = st->hi;
        it->step = dset_step(st);
        it->set = dset_set;
        it->get = dset_get;
        it->live = (enum enhance_item_live)st->live;
        it->user = (void *)(intptr_t)(m << 8 | (int)k);
        s = slot_add(it, PAGE_MODS, m);
        if (!s)
            break;
        s->dset = (int)k;
        s->help = st->help;
        s->env = xbox_mod_setting_forced(m, k);
        s->envname = s->env ? xbox_mod_setting_forced_by(m, k) : NULL;
    }
}

/* Mod m's slot for setting k, -1 when it has none. */
static int dset_slot(int m, uint32_t k)
{
    for (int i = 0; i < s_nslot; i++)
        if (s_slot[i].mod == m && s_slot[i].dset == (int)k)
            return i;
    return -1;
}

/* render.scale has no top of its own: the slider ends where
 * the frame last presented stops fitting this GPU (19 for a 640x480 title
 * at 16:9 on a 16384 GPU, 12 for a 1280x720 one). Set at every open, since
 * the backend learns its limit and the frame after boot. The scale in use
 * is fitted to the same top (nv2a_host_scale_max) whenever either moves, so
 * a config value past it shows as that top, as the import lowers it. */
static void scale_top(void)
{
    k_items[0].hi = nv2a_host_scale_max();
}

static void build_slots(void)
{
    s_nslot = 0;
    s_nset = 0;
    s_pack_off = nv2a_host_opts()->pack_off;
    scale_top();
    for (int i = 0; i < N_ITEMS; i++)
        slot_add(&k_items[i], page_by_name(k_items[i].page, PAGE_RENDER), -1);
    if (hud_layer_has_mod_table())
        slot_add(&k_hud_margin, PAGE_RENDER, -1);
    ao_items();
    for (int i = 0; i < (int)(sizeof s_ao / sizeof s_ao[0]); i++)
        slot_add(&s_ao[i], PAGE_RENDER, -1);
    pack_choices(NULL);
    slot_add(&s_pack_pick, PAGE_PACK, -1);
    if (xbox_LanguagesShipped()[0]) {
        language_item();
        slot_add(&s_language, PAGE_GAME, -1);
    }
    for (int i = 0; i < s_ntitle; i++)
        slot_add(s_title[i], page_by_name(s_title[i]->page, PAGE_GAME), -1);
    for (int m = 0; m < xbox_mod_count() && m < MODS_MAX; m++) {
        const struct enhance_item *items[XBOX_MOD_MAX_ITEMS];
        int n = xbox_mod_items(m, items, XBOX_MOD_MAX_ITEMS);
        struct enhance_item *t = &s_mod_toggle[m];
        int e = xbox_mod_enable_setting(m);
        /* The game's glue (mod API v16): no toggle, no rows. */
        if (xbox_mod_hidden(m))
            continue;
        if (e >= 0)
            snprintf(s_mod_key[m], sizeof s_mod_key[m], "%s",
                     xbox_mod_setting_key(m, (uint32_t)e));
        else
            snprintf(s_mod_key[m], sizeof s_mod_key[m], "mods.%s", xbox_mod_name(m));
        memset(t, 0, sizeof *t);
        t->key = s_mod_key[m];
        t->label = xbox_mod_name(m);
        t->kind = ENHANCE_ITEM_TOGGLE;
        t->set = mod_toggle_set;
        t->get = mod_toggle_get;
        /* Without on_enable the mod reads its key at init only. */
        t->live = xbox_mod_has_on_enable(m) ? ENHANCE_LIVE : ENHANCE_LIVE_RESTART;
        /* A third-party package's mods.<id> is off until set (mod API v14). */
        t->def = xbox_mod_third_party(m) ? "false" : "true";
        t->user = (void *)(intptr_t)m;
        slot_add(t, PAGE_MODS, m);
        if (s_nslot) {
            struct slot *ts = &s_slot[s_nslot - 1];
            const struct xbox_mod_desc *d = xbox_mod_desc_of(m);
            ts->toggle = 1;
            /* The switch is the enable setting: its help is the switch's
             * tooltip (toggle_help), and its variable is named when that
             * forces it, as the setting rows do (D5). */
            if (e >= 0 && d && (uint32_t)e < d->n_settings)
                ts->help = d->settings[e].help;
            /* A third-party mod's toggle is its mods.<id> as well, which
             * nothing forces: it stays switchable (v14), with what forces
             * its setting still named. */
            if (xbox_mod_third_party(m)) {
                ts->env = 0;    /* slot_add read the setting key's source */
                ts->envname = NULL;
            }
            if (e >= 0 && xbox_mod_setting_forced(m, (uint32_t)e)) {
                if (xbox_mod_third_party(m)) {
                    ts->forced_by = xbox_mod_setting_forced_by(m, (uint32_t)e);
                } else {
                    ts->env = 1;
                    ts->envname = xbox_mod_setting_forced_by(m, (uint32_t)e);
                }
            }
        }
        dset_slots(m);
        for (int i = 0; i < n; i++)
            slot_add(items[i], PAGE_MODS, m);
    }
    s_built = 1;
}

static int slot_saveable(const struct slot *s)
{
    return !(s->it->flags & ENHANCE_ITEM_NOSAVE) && !s->env
        && s->it->kind != ENHANCE_ITEM_INFO && s->it->kind != ENHANCE_ITEM_ACTION;
}

/* The stock value: the defaults file's, else the code default (item_def;
 * a descriptor mod's settings and switch keep the descriptor's). 0 when
 * neither has one. */
static double enable_stock(int m, int e, const char *key);

static int slot_stock(const struct slot *s, char *out, size_t n)
{
    const recomp_cfg *d = enhance_cfg_defaults();
    const struct enhance_item *it = s->it;
    if (s->dset >= 0) {
        int m;
        uint32_t k;
        dset_text(dset_of(it, &m, &k), xbox_mod_setting_stock(m, k), out, n);
        return 1;
    }
    /* A third-party package is off until mods."<id>" turns it on (mod API
     * v14), whatever its enable setting's default: its stock is the
     * defaults file's mods."<id>", else false, so Reset leaves it off. */
    if (s->toggle && xbox_mod_third_party(s->mod)) {
        char sw[96];
        snprintf(sw, sizeof sw, "mods.%s", xbox_mod_name(s->mod));
        snprintf(out, n, "%s", d && recomp_cfg_bool(d, sw, 0) ? "true" : "false");
        return 1;
    }
    if (s->toggle && xbox_mod_enable_setting(s->mod) >= 0) {
        int e = xbox_mod_enable_setting(s->mod);
        snprintf(out, n, "%s", enable_stock(s->mod, e, s->key) ? "true" : "false");
        return 1;
    }
    if (d && recomp_cfg_type_of(d, s->key) != RCFG_NONE) {
        switch (it->kind) {
        case ENHANCE_ITEM_TOGGLE:
            snprintf(out, n, "%s", recomp_cfg_bool(d, s->key, 0) ? "true" : "false");
            return 1;
        case ENHANCE_ITEM_CHOICE:
            if (it->flags & ENHANCE_ITEM_NUMERIC)
                snprintf(out, n, "%lld", recomp_cfg_int(d, s->key, 0));
            else
                snprintf(out, n, "%s", recomp_cfg_string(d, s->key, ""));
            return 1;
        case ENHANCE_ITEM_RANGE:
            snprintf(out, n, "%g", recomp_cfg_float(d, s->key, 0));
            return 1;
        default:
            break;
        }
    }
    return item_def(it, s->key, out, n);
}

static void slot_set(struct slot *s, const char *v)
{
    snprintf(s->cur, sizeof s->cur, "%s", v);
    /* A RESTART item's set() records the value for the next start (a
     * mod's toggle); most have none and the value is only stored. */
    if (s->it->set)
        s->it->set(s->it, s->cur);
    /* A setting comes back clamped and snapped: show what is in force. */
    if (s->dset >= 0)
        slot_read(s);
}

/* ---- actions the Controls page changed ---------------------------------- */

typedef char bind_list[ENHANCE_ACTION_BINDS][ENHANCE_ACTION_TEXT];

/* Each action's bindings as loaded or last saved, as the slots keep base:
 * an action is unsaved while its bindings differ from these, so binding a
 * key and then binding it back leaves nothing to save (D10). */
static bind_list s_abase[ENHANCE_ACTIONS_MAX];
static int s_abase_n[ENHANCE_ACTIONS_MAX];
static unsigned char s_abase_have[ENHANCE_ACTIONS_MAX];

/* The stock bindings: the defaults file's [input.actions] entry, else the
 * code defaults. */
static int action_stock(int id, bind_list out)
{
    const recomp_cfg *d = enhance_cfg_defaults();
    char key[96];
    int n = 0;
    snprintf(key, sizeof key, "input.actions.%s", enhance_action_name(id));
    if (d && recomp_cfg_type_of(d, key) == RCFG_ARRAY) {
        size_t len = recomp_cfg_array_len(d, key);
        for (size_t i = 0; i < len && n < ENHANCE_ACTION_BINDS; i++)
            snprintf(out[n++], ENHANCE_ACTION_TEXT, "%s",
                     recomp_cfg_array_string(d, key, i, ""));
        return n;
    }
    return enhance_action_default_bindings(id, out, ENHANCE_ACTION_BINDS);
}

static int lists_equal(bind_list a, int na, bind_list b, int nb)
{
    if (na != nb)
        return 0;
    for (int i = 0; i < na; i++)
        if (strcmp(a[i], b[i]))
            return 0;
    return 1;
}

static int list_has(bind_list l, int n, const char *v)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(l[i], v))
            return 1;
    return 0;
}

/* The same set in any order: a capture appends, so clearing a key and
 * binding it again puts it last, and that changes nothing the player sees. */
static int same_binds(bind_list a, int na, bind_list b, int nb)
{
    if (na != nb)
        return 0;
    for (int i = 0; i < na; i++)
        if (!list_has(b, nb, a[i]) || !list_has(a, na, b[i]))
            return 0;
    return 1;
}

static void abase_take(int id)
{
    s_abase_n[id] = enhance_action_bindings(id, s_abase[id], ENHANCE_ACTION_BINDS);
    s_abase_have[id] = 1;
}

static int binds_dirty(int id)
{
    bind_list cur;
    int n;
    if (id < 0 || id >= ENHANCE_ACTIONS_MAX || !s_abase_have[id] || !enhance_action_name(id))
        return 0;
    n = enhance_action_bindings(id, cur, ENHANCE_ACTION_BINDS);
    return !same_binds(cur, n, s_abase[id], s_abase_n[id]);
}

static void action_set(int id, bind_list l, int n)
{
    const char *t[ENHANCE_ACTION_BINDS];
    if (id >= 0 && id < ENHANCE_ACTIONS_MAX && !s_abase_have[id])
        abase_take(id);
    for (int i = 0; i < n; i++)
        t[i] = l[i];
    enhance_action_set_bindings(id, t, n);
}

/* Two values of one item as the player sees them: a range within half a
 * step (0.5 and 0.50 or a snapped 0.4999), a number by value, a toggle as
 * on or off, anything else as its text. */
static int vals_same(const struct enhance_item *it, const char *a, const char *b)
{
    switch (it->kind) {
    case ENHANCE_ITEM_TOGGLE:
        return on_text(a) == on_text(b);
    case ENHANCE_ITEM_RANGE:
        return fabs(atof(a) - atof(b)) < (it->step > 0 ? it->step : 1e-6) / 2;
    case ENHANCE_ITEM_CHOICE:
        if (it->flags & ENHANCE_ITEM_NUMERIC)
            return atoll(a) == atoll(b);
        return !strcmp(a, b);
    default:
        return !strcmp(a, b);
    }
}

static int slot_unsaved(const struct slot *s)
{
    return !vals_same(s->it, s->cur, s->base);
}

static const char *mod_title(int m);

/* Who an action belongs to, as the Controls page heads its group:
 * "Free camera: Toggle flight" for a mod's, the label alone otherwise. */
static void action_who(int id, char *out, size_t n)
{
    int g = enhance_action_mod(id);
    const char *label = enhance_action_label(id);
    if (g >= 0)
        snprintf(out, n, "%s: %s", mod_title(g), label ? label : "?");
    else
        snprintf(out, n, "%s", label ? label : "another action");
}

/* A row value's glyph form (D8) grows beside its text: a binding as a
 * {kind:name} token, words as they are. A name with a brace in it would
 * end the token early, so it stays text. An overflow empties the form,
 * and the row then draws its text. */
struct vbuf {
    char *p;
    size_t n, at;
};

static void vb_put(struct vbuf *b, const char *kind, const char *s)
{
    int k;
    if (!b->p || b->at >= b->n)
        return;
    k = kind && !strpbrk(s, "{}") ? snprintf(b->p + b->at, b->n - b->at, "{%s:%s}", kind, s)
                                 : snprintf(b->p + b->at, b->n - b->at, "%s", s);
    b->at += (size_t)k;
    if (b->at >= b->n) {
        b->p[0] = 0;
        b->n = 0;
    }
}

/* The bindings in effect, and each one the table refuses marked with why:
 * a player who sees "F6" must not think F6 does it when another action
 * holds F6 (one input fires one action). glyph (NULL for none) takes the
 * same as tokens. */
static void join_bindings(int id, char *out, size_t n, char *glyph, size_t gn)
{
    bind_list l, bad;
    int k = enhance_action_bindings(id, l, ENHANCE_ACTION_BINDS);
    int nb = enhance_action_refused(id, bad, ENHANCE_ACTION_BINDS);
    size_t at = 0;
    struct vbuf g = { glyph, gn, 0 };
    out[0] = 0;
    if (glyph && gn)
        glyph[0] = 0;
    if (!k) {
        snprintf(out, n, "none");
        return;
    }
    for (int i = 0; i < k && at < n; i++) {
        int refused = 0;
        char tail[160] = "";
        for (int j = 0; j < nb && !refused; j++)
            refused = !strcmp(l[i], bad[j]);
        if (refused) {
            char bound[ENHANCE_ACTION_TEXT], who[96];
            int o = enhance_action_owner(l[i], id, bound, sizeof bound);
            if (o >= 0) {
                action_who(o, who, sizeof who);
                snprintf(tail, sizeof tail, " (refused: %s has it)", who);
            } else {
                snprintf(tail, sizeof tail, " (refused)");
            }
        }
        at += (size_t)snprintf(out + at, n - at, "%s%s%s", i ? ", " : "", l[i], tail);
        vb_put(&g, NULL, i ? ", " : "");
        vb_put(&g, "bind", l[i]);
        vb_put(&g, NULL, tail);
    }
}

/* ---- state --------------------------------------------------------------- */

/* ST_TOUCH_EDIT: the touch layout editor is open over the game
 * (touch-layout-editor D6). The MENU layer is hidden and the title reads
 * the neutral pad, as while the menu is open; keys and the pad become the
 * editor's commands. */
enum { ST_CLOSED, ST_OPEN, ST_CLOSING, ST_TOUCH_EDIT };
enum row_type {
    R_SLOT, R_INFO, R_HEADER, R_BIND, R_MOD, R_RESET,
    R_FILEIO,           /* Files: FIO_* (import, the exports, the folder) */
    R_TEXT,             /* a paragraph: a mod's Author, About or State (MENU_ROW_PARA) */
    R_CTL,              /* a mod's captured control (BUTTON, STICK): rebound by capture */
    R_MODRESET,         /* "Reset this mod" */
    R_CTLRESET,         /* "Reset <mod> controls": its actions and captured controls */
    R_PARAM,            /* a shader parameter: ref indexes s_ptab */
    R_PRESET,           /* "Reset to preset" */
    R_PROFILE,          /* the Shaders page's Profile picker */
    R_STAGE,            /* a chain stage: ref is its index */
    R_ADD,              /* "Add shader" */
    R_PICK,             /* a preset in the Add picker: ref indexes s_pick */
    R_ACT,              /* a profile or stage action: ref is ACT_* */
    R_NAME,             /* "Rename": the text entry */
    R_FBROOT,           /* the browser's places: ref is the root */
    R_FBUP,             /* the browser's "..": one folder up */
    R_FBENT,            /* a folder or file of the listing: ref is its index */
    R_FBNAME,           /* "Export here as": the name's text entry */
    R_FBASK,            /* "Replace <name>?": ref 0 No, 1 Yes */
    R_FBPREV,           /* an import's preview: ref 0 Apply, 1 Cancel */
    R_PADREC,           /* Recordings: PR_*, or PR_FILE + a file's index */
    R_JOY,              /* a wheel or joystick: ref indexes s_jl; A opens its page */
    R_JOYP,             /* a row of a device's page: ref is JR(kind, source, row) */
    R_TOUCH,            /* the touch layouts' rows and views: ref is TR_* */
    R_WHEEL,            /* a row of the Wheel page: ref is WR(kind, arg) */
    R_START,            /* the launch page's Start game: Save, then close */
    R_NET               /* the Netplay page's address (NR_PEER) and Start (NR_START) */
};
enum { TINT_NONE, TINT_BAD, TINT_WARN };
enum { FIO_IMPORT, FIO_EXPORT_CFG, FIO_EXPORT_SHADER, FIO_OPEN_DIR, FIO_SAVES_EXPORT,
       FIO_SAVES_IMPORT };

struct row {
    int type;
    int ref;            /* slot, action id, mod index; R_CTL mod << 8 | control */
    int sel;
    char label[64];
    char value[VAL_MAX];
    /* A binding row's value as tokens (D8), drawn as glyphs when they fit
     * (bind_value); "" for every other row. */
    char glyph[VAL_MAX * 2];
    int tint;           /* an info or text value's colour: TINT_* */
    const char *note;   /* dim words after the label ("while flying"), or NULL */
    int dim;            /* a row that does nothing now (Add at the limit) */
    /* The detail pane's text while it is selected, whole: the pane wraps
     * it and ends what does not fit in the overflow cue (D5, D11.7). At
     * 160 bytes a mod's longer help was cut here, before the wrap, so the
     * pane showed a sentence stopping short with no cue. */
    char help[HELP_LEN];
    /* An R_TEXT paragraph: its whole text (value holds its start, for the
     * ctests) and the lines it wraps to at the rows' width. A paragraph
     * taller than the viewport goes on in further R_TEXT rows (more set,
     * no label), para each at its first line, lines each what it draws. */
    const char *para;
    int lines;
    int more;
};

static int s_state = ST_CLOSED;     /* written under the lock, read relaxed */
static int s_page;
static int s_sel[PAGE_COUNT];
/* The Shaders page is left out where no shader can run (the user,
 * 2026-10-29): no chain presenter, or librashader missing or failing to
 * load (a dll it imports is absent; the log names it). Decided at
 * each open; the reason is said once. A supported build shows it with
 * the profile Off, since the picker lives there. */
static int s_shaders_off;
static int s_shaders_said;

/* The launch page is up (enhance_menu_prelaunch_begin until _end), and
 * a Save wrote the config while it was. */
static int s_prelaunch, s_pl_saved, s_pl_started;
/* The size the player keeps (overlay.menu_size) while the launch page
 * shows expanded, -1 once the player picked one there. */
static int s_pl_size = -1;

static int wheel_page_shown(void);

static int page_shown(int p)
{
    if (p == PAGE_START)
        return s_prelaunch;
    if (p == PAGE_WHEEL)
        return wheel_page_shown();
    /* Before the game: no live numbers, renderer state or pad to record. */
    if (s_prelaunch && (p == PAGE_STATS || p == PAGE_DEBUG || p == PAGE_RECORDINGS))
        return 0;
    return p != PAGE_SHADERS || !s_shaders_off;
}

/* Whether a change to it waits for the next start. On the launch page the
 * language does not: the title asks for it once it boots, after the page
 * (enhance_prelaunch.c tells the kernel). */
static int item_restart(const struct enhance_item *it)
{
    if (it->live != ENHANCE_LIVE_RESTART)
        return 0;
    return !(s_prelaunch && it->key && !strcmp(it->key, "system.language"));
}

static void shaders_check(void)
{
    char why[700];
    s_shaders_off = !nv2a_present_chain_supported(why, sizeof why);
    if (s_shaders_off && !s_shaders_said) {
        fprintf(stderr, "[SHADER] the menu's Shaders page is hidden: %s\n", why);
        s_shaders_said = 1;
    }
    if (!page_shown(s_page))
        s_page = PAGE_RENDER;
}
static int s_scroll[PAGE_COUNT];
static int s_mod_sub = -1;          /* the mod whose items the Mods page lists */
/* The wheel or joystick whose page the Controls page shows ("" for the
 * page itself), and the page's selection and scroll to give back (as the
 * Mods list's). */
static char s_joy_key[XBOX_JOY_KEY_LEN];
static int s_joy_list_sel, s_joy_list_scroll;
/* The Mods list's selection and scroll while a mod's page is open: the
 * page uses s_sel[PAGE_MODS] for its own rows, and B gives the list back
 * its row (D6's per-page state; it took the mod's index for a row). */
static int s_mods_list_sel, s_mods_list_scroll;
/* D9a: the modal dialog; while on it takes every event. DLG_LEAVE asks
 * before leaving with unsaved changes (its buttons DLG_DISCARD, DLG_SAVE,
 * DLG_BACK); DLG_RESET is the Files page's "Reset everything?" (D7; its
 * buttons DLG_RESET_YES and DLG_RESET_BACK). */
enum { DLG_LEAVE, DLG_RESET };
enum { DLG_DISCARD, DLG_SAVE, DLG_BACK, DLG_BUTTONS };
enum { DLG_RESET_YES, DLG_RESET_BACK, DLG_RESET_BUTTONS };
#define DLG_SWALLOW_MS 150u  /* = REPEAT_FIRST: the key that opened it waits */
/* The dialog's glyph hints in the latest device's family (D7). */
static char s_dlg_hint[96];
/* The dialog's body as drawn: wrapped to its width, lines joined by
 * newlines (lay_compute). */
static char s_dlg_shown[1024];
/* The most body lines the dialog shows; past them the last one ends in an
 * ellipsis (D11.7). */
#define DLG_LINES_MAX 8

static struct {
    int on, focus, kind;
    int failed;             /* Exit and Save failed: inert until reopened */
    uint64_t t0;
    char err[160];          /* a failed Exit and Save's reason */
    char body[512];
} s_dlg;

static int s_hints;                 /* enum menu_hints (D11), overlay.menu_hints */
static int s_size;                  /* enum menu_size (D2), overlay.menu_size */
static int s_focus;                 /* enum menu_focus (D6): where the pad and keys act */
/* The rail's cursor (D6): the section Up and Down preview in the rail, the
 * pane naming it; A, Right or a click opens it. Apart from s_page, which
 * the header and the rows always show; reset to it whenever the focus
 * enters or leaves the rail, so an idle preview never lingers. */
static int s_rail_cur;
static int s_foot_sel;              /* MENU_FB_* while the footer has the focus */
/* The detail pane's scroll (D5): its first line shown. RS and the wheel
 * over it move it a line; a new subject (another row, section or focus)
 * starts it at the top. The last draw's line count and subject. */
static int s_pane_top, s_pane_nl, s_pane_vis;
static int s_pane_key[6];
/* The header button under the pointer, and the one the left button went
 * down on (D7: hover and pressed states); -1 for none. */
static int s_hb_hover = -1, s_hb_press = -1;
/* The scrollbar thumb's drag (D7): the pointer's offset into the thumb,
 * -1 while none. */
static int s_sb_grab = -1;
/* The pointer's hover moved the focus to the rail (a preview, D6): leaving
 * the rail gives it back, an idle preview never lingers. A key or pad
 * press makes the rail the user's (dev_set clears it). */
static int s_rail_hover;
static int s_need_draw;
static char s_status[320];
static uint64_t s_status_t, s_now;

static struct row s_row[ROWS_MAX];
static int s_nrow;
/* The paragraphs' text (R_TEXT rows): a mod's About is longer than a
 * row's value holds. Refilled with the rows. */
#define PARA_MAX 8
static char s_para[PARA_MAX][PARA_LEN];
static int s_npara;

/* capture */
enum { CAP_OFF, CAP_RELEASE, CAP_ARMED };
/* What the capture binds: an action (id its id), or a mod's captured
 * control (id the R_CTL ref), a BUTTON or a STICK row. */
enum { CAP_ACTION, CAP_CTL_BUTTON, CAP_CTL_STICK, CAP_JOY };
static struct {
    int phase, id, what;
    uint64_t t0, t_set;
    uint32_t max, last;
    unsigned clicks;        /* XBOX_POINTER_* pressed while armed (pointer_step) */
} s_cap;

/* Every phase change goes through here: while a capture runs the actions
 * fire nothing, so the input being captured never also does what it is
 * bound to now. */
static void cap_phase(int phase)
{
    s_cap.phase = phase;
    s_cap.clicks = 0;
    enhance_actions_quiet(phase != CAP_OFF);
}

/* input */
static uint32_t s_held[PORTS], s_prev_held;
static uint32_t s_rel_armed, s_rel_taint;  /* View and L3 wait for release */
static unsigned char s_kprev[256];
static DWORD s_pkt[PORTS], s_fpkt[PORTS];
static int s_dir, s_kbd;
/* The mouse leads (D3): set by real motion, a click or the wheel, cleared
 * by the first pad or key event; the latest device is MOUSE while set, else
 * KEYBOARD when s_kbd, else PAD. */
static int s_mouse;
/* A key has reached the menu since the game started: the player has a
 * physical keyboard, so a rename types there and the OSK stays shut. */
static int s_kbd_seen;
/* The pointer (D3): the last snapshot's sequence, where real motion was
 * last measured from, the held buttons, a drag on a slider row, and the
 * wheel's own scroll (the selection stays; the next key re-anchors it). */
static uint32_t s_ptr_seq;
static int s_ptr_ax, s_ptr_ay, s_ptr_x = -1, s_ptr_y = -1;
/* The host's cursor placements seen (pointer.h). */
static uint32_t s_ptr_placed;
static unsigned s_ptr_btn;
static int s_drag_row = -1;
static int s_free_scroll;
static int s_hover_row = -1;
/* The layout the last draw used, for the hit test and a text field's rect. */
static struct menu_layout s_lay;
static int s_lay_ok;

/* RECOMP_TRACE=menu_input (C.9). */
#define MTRACE(...) \
    do { \
        if (recomp_env(RENV_MENU_INPUT_TRACE)) { \
            fprintf(stderr, LOGP "menu_input: " __VA_ARGS__); \
            fflush(stderr); \
        } \
    } while (0)

static const char *const k_dev_name[] = {"pad", "keyboard", "mouse"};
static const char *const k_focus_name[] = {"content", "toolbar", "footer"};

static int menu_device(void)
{
    return s_mouse ? ENHANCE_DEV_MOUSE : s_kbd ? ENHANCE_DEV_KEYBOARD : ENHANCE_DEV_PAD;
}

/* A pad (kbd 0) or key (1) event: that device leads, and the cursor hides
 * until the mouse moves again (C.6). */
static void dev_set(int kbd)
{
    int was = menu_device();
    s_mouse = 0;
    s_kbd = kbd != 0;
    if (kbd)
        s_kbd_seen = 1;
    xbox_InputMouseCursorHide(1);
    /* The header's hover goes with the pointer (the pane said its text). */
    s_hb_hover = -1;
    s_hb_press = -1;
    s_rail_hover = 0;
    if (menu_device() != was) {
        MTRACE("device %s\n", k_dev_name[menu_device()]);
        s_need_draw = 1;
    }
}

static void dev_mouse(void)
{
    if (!s_mouse) {
        MTRACE("device mouse\n");
        s_need_draw = 1;
    }
    s_mouse = 1;
    xbox_InputMouseCursorHide(0);
}

static int any_key_down(void);

static void focus_to(int f)
{
    if (f == s_focus)
        return;
    MTRACE("focus %s -> %s\n", k_focus_name[s_focus], k_focus_name[f]);
    s_focus = f;
    /* Into the rail on the shown section; out of it, the preview drops. */
    s_rail_cur = s_page;
    s_need_draw = 1;
}
static uint64_t s_dir_next, s_close_t, s_draw_t;
static int s_rs_dir;                /* the right stick's held scroll event, 0 none */
static uint64_t s_rs_next;
static uint64_t s_extra_t[INPUT_SRC_COUNT];
static int s_snap_on, s_stats_on;
static int s_draw_w, s_draw_h;
static uint64_t s_draw_atlas;       /* the atlas generation the last draw measured with */

/* rates over one-second windows (Stats, Debug) */
static uint64_t s_rate_t0, s_rate_c0[NV2A_STAT_COUNT];
static float s_rate[NV2A_STAT_COUNT];

static void status(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
static void status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_status, sizeof s_status, fmt, ap);
    va_end(ap);
    s_status_t = s_now ? s_now : 1;
}

/* ---- rows ---------------------------------------------------------------- */

static struct row *row_add(int type, int ref, int sel, const char *label)
{
    struct row *r;
    if (s_nrow >= ROWS_MAX)
        return NULL;
    r = &s_row[s_nrow++];
    memset(r, 0, sizeof *r);
    r->type = type;
    r->ref = ref;
    r->sel = sel;
    snprintf(r->label, sizeof r->label, "%s", label ? label : "");
    return r;
}

static void info(const char *label, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
static void info(const char *label, const char *fmt, ...)
{
    struct row *r = row_add(R_INFO, -1, 0, label);
    va_list ap;
    if (!r)
        return;
    va_start(ap, fmt);
    vsnprintf(r->value, sizeof r->value, fmt, ap);
    va_end(ap);
}

/* A folder a player reads: past a row's width its end shows, which names
 * the place, not its start. */
static void info_path(const char *label, const char *path)
{
    size_t len = strlen(path);
    if (len < VAL_MAX)
        info(label, "%s", path);
    else
        info(label, "...%s", path + len - (VAL_MAX - 4));
}

static void header(const char *label)
{
    row_add(R_HEADER, -1, 0, label);
}

static void slot_row_at(int i)
{
    struct slot *s = &s_slot[i];
    struct row *r = row_add(R_SLOT, i, s->it->kind != ENHANCE_ITEM_INFO, s->it->label);
    if (r && s->it->kind == ENHANCE_ITEM_INFO)
        slot_read(s);
    if (!r)
        return;
    snprintf(r->value, sizeof r->value, "%s", s->cur);
    if (s->off || s->help || s->it->help)
        snprintf(r->help, sizeof r->help, "%s",
                 s->off ? s->off : s->help ? s->help : s->it->help);
}

static void slot_rows(int page, int mod)
{
    for (int i = 0; i < s_nslot; i++) {
        struct slot *s = &s_slot[i];
        if (s->page != page || s->mod != mod || s->toggle || s->dset >= 0)
            continue;
        slot_row_at(i);
    }
}

/* ---- the panel's geometry (the draw, the wrap and the hit test share it) - */

/* The section toolbar's icon for each page (Q10). */
static const uint32_t k_page_icon[PAGE_COUNT] = {
    NV2A_OVL_ICON_SLIDERS, NV2A_OVL_ICON_SPARKLES, NV2A_OVL_ICON_PACKAGE, NV2A_OVL_ICON_VOLUME,
    NV2A_OVL_ICON_GAMEPAD, NV2A_OVL_ICON_PUZZLE, NV2A_OVL_ICON_ACTIVITY, NV2A_OVL_ICON_KEYBOARD,
    NV2A_OVL_ICON_BUG, NV2A_OVL_ICON_DOWNLOAD, NV2A_OVL_ICON_RESET, NV2A_OVL_ICON_FOLDER,
    NV2A_OVL_ICON_CHECK, NV2A_OVL_ICON_GAMEPAD, NV2A_OVL_ICON_UPLOAD
};

/* Q11: the footer's buttons carry the shortcut that presses them. */
static const char *const k_foot_pad[MENU_FB_COUNT] = {"{pad:view} Cancel", "{pad:north} Save"};
static const char *const k_foot_key[MENU_FB_COUNT] = {"{key:shift+esc} Cancel", "{key:F5} Save"};
/* A footer too small for the glyphs shows the bare words. */
static const char *const k_foot_bare[MENU_FB_COUNT] = {"Cancel", "Save"};

/* The glyph family follows the latest device (D8); the mouse's player has
 * the keys at hand, so the mouse shows the keys' shortcuts. */
static int foot_device(void)
{
    return menu_device();
}

static const char *foot_label(int b)
{
    return (menu_device() == ENHANCE_DEV_PAD ? k_foot_pad : k_foot_key)[b];
}

/* The menu's type roles are the overlay's (nv2a_overlay_role.h), in the
 * same order, so the layout's line boxes are the fonts'. */
_Static_assert(MENU_ROLE_TITLE == OVL_ROLE_TITLE && MENU_ROLE_HEADER == OVL_ROLE_HEADER
                   && MENU_ROLE_BODY == OVL_ROLE_BODY && MENU_ROLE_PARA == OVL_ROLE_PARA
                   && MENU_ROLE_SMALL == OVL_ROLE_SMALL && MENU_ROLE_CAPTION == OVL_ROLE_CAPTION
                   && MENU_ROLES == OVL_ROLES,
               "the layout's roles are the overlay's");

static mu_Font role_font(int role, float s)
{
    return nv2a_ovl_role_font(role, s, 0);
}

/* The detail pane's overflow cue (D5): an ellipsis and the stick that
 * scrolls the help. */
static const char k_detail_cue[] = "\xE2\x80\xA6 {pad:rs}";

static int tok_w(mu_Font f, const char *s);

/* The layout's inputs that do not hang on the rows: the placement, the
 * size and hints modes, the roles' line boxes at this scale, the rail's
 * entries (the pages shown, each one's page in pages[]) and the footer's
 * buttons. The draw adds the rows, the hints, the summary and the
 * dialog. */
static void layout_base(struct menu_layout_in *in, int pages[PAGE_COUNT])
{
    int px, py, w, h;
    mu_Font fb, fs;
    memset(in, 0, sizeof *in);
    nv2a_overlay_placement(&px, &py, &w, &h);
    if (w <= 0 || h <= 0)
        w = 1920, h = 1080;
    in->w = w;
    in->h = h;
    in->s = nv2a_ovl_ui_scale((uint32_t)h);
    in->base = nv2a_ovl_ui_base((uint32_t)h);
    in->size = s_size;
    in->hints = s_hints;
    in->rail_focus = s_focus == MENU_FOCUS_TOOLBAR;
    for (int r = 0; r < MENU_ROLES; r++) {
        mu_Font f = role_font(r, in->s);
        in->lh[r] = nv2a_ovl_text_height(f);
        in->bl[r] = nv2a_ovl_text_baseline(f, 0, in->lh[r]);
    }
    fb = role_font(OVL_ROLE_BODY, in->s);
    fs = role_font(OVL_ROLE_SMALL, in->s);
    in->sec_sel = -1;
    in->first_sel = -1;
    for (int k = 0; k < PAGE_COUNT; k++) {
        int lw, p = k_rail[k];
        if (!page_shown(p))
            continue;
        lw = nv2a_ovl_text_width(fb, s_page_name[p], -1);
        if (lw > in->label_w)
            in->label_w = lw;
        if (p == s_page)
            in->sec_sel = in->nsec;
        pages[in->nsec++] = p;
    }
    in->cancel_w = enhance_text_width(fs, foot_label(MENU_FB_CANCEL), XBOX_PAD_FAMILY_AUTO,
                                      foot_device());
    in->save_w = enhance_text_width(fs, foot_label(MENU_FB_SAVE), XBOX_PAD_FAMILY_AUTO,
                                    foot_device());
    in->cancel_bare_w = nv2a_ovl_text_width(fs, k_foot_bare[MENU_FB_CANCEL], -1);
    in->save_bare_w = nv2a_ovl_text_width(fs, k_foot_bare[MENU_FB_SAVE], -1);
    in->cue_w = tok_w(fs, k_detail_cue);
}

/* The layout of this scale and mode without rows: the rows are still
 * being built, and neither their width nor the viewport hangs on them. */
static const struct menu_layout *base_layout(void)
{
    static struct menu_layout l;    /* kilobytes: off the stack */
    struct menu_layout_in in;
    int pages[PAGE_COUNT];
    layout_base(&in, pages);
    menu_layout_compute(&in, &l);
    return &l;
}

/* The rows' text width: a row's line, its pads off. */
static int row_text_w(float *s)
{
    const struct menu_layout *l = base_layout();
    *s = l->s;
    return l->viewport.w - MENU_U_SCROLL * l->u - 2 * l->pad;
}

/* ---- text with tokens (D8) ---- */

/* The mod a row's own text (its help) belongs to, for its {ctl:}: a
 * Mods list row's mod, a control's or a mod action's, else the mod whose
 * page this is. */
static int row_owner(const struct row *r)
{
    int m = -1;
    if (r && r->type == R_MOD)
        return r->ref;
    if (r && r->type == R_CTL)
        return r->ref >> 8;
    if (r && r->type == R_BIND)
        m = enhance_action_mod(r->ref);
    if (m >= 0)
        return m;
    return s_page == PAGE_MODS ? s_mod_sub : -1;
}

/* Set while a row's help is measured or drawn (the pane, an inline hint):
 * its owner, -2 for none set. */
static int s_tok_row = -2;

/* Whose {ctl:} the text names: the row's whose help it is, else the mod's
 * own on its page, else none (the token then draws as its text). A Mods
 * list row's help named its mod's control and showed the raw token. */
static int tok_owner(void)
{
    if (s_tok_row != -2)
        return s_tok_row;
    return s_page == PAGE_MODS ? s_mod_sub : -1;
}

static int tok_w(mu_Font f, const char *s)
{
    return enhance_text_width_owned(f, s, XBOX_PAD_FAMILY_AUTO, menu_device(), tok_owner());
}

/* The width of the first len bytes of s, tokens expanded. */
static int tok_wn(mu_Font f, const char *s, size_t len)
{
    char b[PARA_LEN];
    snprintf(b, sizeof b, "%.*s", (int)len, s);
    return tok_w(f, b);
}

static void tok_draw(mu_Context *ctx, mu_Font f, const char *s, int x, int y, mu_Color c)
{
    enhance_text_draw_owned(ctx, f, s, x, y, c, XBOX_PAD_FAMILY_AUTO, menu_device(), tok_owner());
}

/* A line's top for font f whose baseline is to land on base: runs of
 * other sizes on one row each take the row's baseline this way (D2). */
static int top_for(mu_Font f, int base)
{
    return base - nv2a_ovl_text_baseline(f, 0, nv2a_ovl_text_height(f));
}

/* The bytes of p that fit in w on one line, up to max: broken after the
 * last word that fits, and a word wider than the line cut at a character.
 * Stops at a newline. Measured with the tokens expanded, so a line of
 * glyphs is not wrapped at its braces' width. */
static size_t wrap_take(mu_Font f, const char *p, int w, size_t max)
{
    size_t best = 0, i = 0;
    while (p[i] && p[i] != '\n') {
        size_t k = i;
        while (p[k] == ' ')
            k++;
        while (p[k] && p[k] != ' ' && p[k] != '\n')
            k++;
        if (k <= max && tok_wn(f, p, k) <= w) {
            best = i = k;
            continue;
        }
        if (best)
            return best;
        /* The first word alone is too wide: as many characters as fit. */
        for (k = 0; p[k] && p[k] != '\n';) {
            size_t nx = k + 1;
            while (((unsigned char)p[nx] & 0xC0) == 0x80)
                nx++;
            if (k && (nx > max || tok_wn(f, p, nx) > w))
                break;
            k = nx;
        }
        return k;
    }
    return best;
}

/* The next line of p after one of n bytes: past the spaces and one
 * newline the break left. */
static const char *wrap_next(const char *p, size_t n)
{
    p += n;
    while (*p == ' ')
        p++;
    if (*p == '\n')
        p++;
    return p;
}

/* How many lines p wraps to in w, up to most. */
static int wrap_count(mu_Font f, const char *p, int w, int most)
{
    int n = 0;
    while (p && *p && n < most) {
        size_t k = wrap_take(f, p, w, strlen(p));
        if (!k && *p != '\n')
            break;
        p = wrap_next(p, k);
        n++;
    }
    return n;
}

/* A paragraph row (D11.2): the label on a caption line, the text in para
 * lines under it at the rows' full width. The label column it once had
 * took 150 px from every line and cut an About to a sliver on the Deck.
 * The scroll is a row index, so a paragraph taller than the viewport
 * goes on in rows that each fit it: as one row, its lines past the
 * viewport's foot could never be scrolled to (an About at ui 2 on the
 * Deck showed two lines of seven). */
static void text_rows(const char *label, const char *text, int tint)
{
    const char *p = text ? text : "";
    const struct menu_layout *l;
    struct row *r = row_add(R_TEXT, -1, 0, label);
    mu_Font f;
    int w, total, fit;
    if (!r)
        return;
    snprintf(r->value, sizeof r->value, "%s", p);
    r->tint = tint;
    if (s_npara < PARA_MAX) {
        snprintf(s_para[s_npara], PARA_LEN, "%s", p);
        r->para = s_para[s_npara++];
    } else {
        r->para = r->value;
    }
    l = base_layout();
    w = l->viewport.w - MENU_U_SCROLL * l->u - 2 * l->pad;
    f = role_font(OVL_ROLE_PARA, l->s);
    total = wrap_count(f, r->para, w, 255);
    if (total < 1)
        total = 1;
    fit = menu_layout_para_fit(l, 0);
    r->lines = total < fit ? total : fit;
    p = r->para;
    for (int done = r->lines; done < total;) {
        struct row *m;
        for (int i = 0; i < fit && *p; i++)
            p = wrap_next(p, wrap_take(f, p, w, strlen(p)));
        fit = menu_layout_para_fit(l, 1);
        m = row_add(R_TEXT, -1, 0, "");
        if (!m)
            return;
        m->more = 1;
        m->tint = tint;
        m->para = p;
        snprintf(m->value, sizeof m->value, "%s", p);
        m->lines = total - done < fit ? total - done : fit;
        done += m->lines;
    }
}

static int slot_find(const char *key)
{
    for (int i = 0; i < s_nslot; i++)
        if (!strcmp(s_slot[i].key, key))
            return i;
    return -1;
}

/* The toolkit item's slot a link names, -1 when it has none. */
static int link_slot(const char *key)
{
    int i = key ? slot_find(key) : -1;
    return i >= 0 && s_slot[i].mod < 0 && enhance_menu_toolkit_item(key) == s_slot[i].it ? i
                                                                                   : -1;
}

/* Mod m's Enabled toggle slot, whichever key it carries. */
static int toggle_slot(int m)
{
    for (int i = 0; i < s_nslot; i++)
        if (s_slot[i].toggle && s_slot[i].mod == m)
            return i;
    return -1;
}

/* A mod's switch carries its enable setting's help (a descriptor mod's
 * XBOX_SET_ENABLE row) onto the Mods list and the Enabled row, as any
 * other slot row does; a mod with none keeps an empty help. */
static void toggle_help(struct row *r, int m)
{
    int t = toggle_slot(m);
    const struct slot *s;
    if (!r || t < 0)
        return;
    s = &s_slot[t];
    if (s->help || s->it->help)
        snprintf(r->help, sizeof r->help, "%s", s->help ? s->help : s->it->help);
}

static void slot_row(const char *key)
{
    int i = slot_find(key);
    struct row *r;
    if (i < 0)
        return;
    r = row_add(R_SLOT, i, 1, s_slot[i].it->label);
    if (!r)
        return;
    snprintf(r->value, sizeof r->value, "%s", s_slot[i].cur);
    if (s_slot[i].help || s_slot[i].it->help)
        snprintf(r->help, sizeof r->help, "%s",
                 s_slot[i].help ? s_slot[i].help : s_slot[i].it->help);
}

static const char *miss_why(uint32_t w)
{
    switch (w) {
    case NV2A_TEX_PACK_MISS_PACK_OFF: return "pack off";
    case NV2A_TEX_PACK_MISS_KIND_OFF: return "kind off";
    case NV2A_TEX_PACK_MISS_REFUSED: return "refused";
    case NV2A_TEX_PACK_MISS_VOLATILE: return "palette volatile";
    default: return "absent";
    }
}

static void miss_rows(int max)
{
    struct nv2a_tex_pack_miss m[8];
    unsigned n = nv2a_tex_pack_misses_snapshot(m, (unsigned)(max < 8 ? max : 8));
    if (!n) {
        info("Top misses", "none yet");
        return;
    }
    header("Top misses");
    for (unsigned i = 0; i < n; i++) {
        char label[32];
        snprintf(label, sizeof label, "%016llx", (unsigned long long)m[i].hash);
        info(label, "%ux%u fmt 0x%02x \xC3\x97%u %s", m[i].width, m[i].height, m[i].color,
             m[i].count, miss_why(m[i].why));
    }
}

static const char *backend_name(void)
{
    return pb_backend();
}

static void rates(uint64_t now)
{
    uint64_t c[NV2A_STAT_COUNT];
    for (int k = 0; k < NV2A_STAT_COUNT; k++)
        c[k] = nv2a_stats_count((enum nv2a_stat)k);
    if (!s_rate_t0 || now < s_rate_t0) {
        s_rate_t0 = now ? now : 1;
        memcpy(s_rate_c0, c, sizeof c);
        return;
    }
    if (now - s_rate_t0 < 1000)
        return;
    for (int k = 0; k < NV2A_STAT_COUNT; k++)
        s_rate[k] = (float)(c[k] - s_rate_c0[k]) * 1000.0f / (float)(now - s_rate_t0);
    s_rate_t0 = now;
    memcpy(s_rate_c0, c, sizeof c);
}

static void names_of(uint32_t bits, char *out, size_t n)
{
    size_t at = 0;
    out[0] = 0;
    for (int src = 1; src < INPUT_SRC_COUNT && at < n; src++)
        if (bits & (1u << src))
            at += (size_t)snprintf(out + at, n - at, "%s%s", at ? ", " : "",
                                   xbox_InputMap_SourceName(src));
    if (!at)
        snprintf(out, n, "none");
}

static const char *trace_value(const char *v)
{
    return !v ? "off" : (!*v || !strcmp(v, "1")) ? "on" : v;
}

/* ---- the Mods page's detail view (D5) ------------------------------------- */

static const char *mod_title(int m)
{
    const struct xbox_mod_desc *d = xbox_mod_desc_shown(m);
    return d && d->title && *d->title ? d->title : xbox_mod_name(m);
}

/* A switch that follows display.aspect (XBOX_SET_FOLLOWS_ASPECT) is fixed
 * for the run, but the aspect row is a restart item: once the player picks
 * an aspect on the other side of 4:3, the state says what the next start
 * does. 1 with that text in out. */
static int aspect_flips(int m, char *out, size_t n)
{
    const struct nv2a_host_opts *o = nv2a_host_opts();
    int e = xbox_mod_enable_setting(m), wide;
    const char *by = e >= 0 ? xbox_mod_setting_forced_by(m, (uint32_t)e) : NULL;
    if (!by || strcmp(by, "display.aspect"))
        return 0;
    for (int i = 0; i < s_nslot; i++) {
        if (strcmp(s_slot[i].key, "display.aspect"))
            continue;
        wide = strcmp(s_slot[i].cur, "4:3") != 0;
        if (wide == (o && o->aspect_w))
            return 0;
        snprintf(out, n, "%s at restart (follows display.aspect)", wide ? "On" : "Off");
        return 1;
    }
    return 0;
}

/* A third-party mod whose forced enable setting is off: what forces it,
 * which holds the mod off whatever its toggle (mods."<id>") says. */
static int third_forced_off(int m, const char **by)
{
    int e = xbox_mod_enable_setting(m);
    if (!xbox_mod_third_party(m) || e < 0 || !xbox_mod_setting_forced(m, (uint32_t)e)
        || xbox_mod_setting_value(m, (uint32_t)e) != 0)
        return 0;
    *by = xbox_mod_setting_forced_by(m, (uint32_t)e);
    if (!*by)
        *by = "the environment";
    return 1;
}

static void state_text(int m, char *out, size_t n, int *tint)
{
    char sw[96];
    const char *why;
    *tint = TINT_NONE;
    if (aspect_flips(m, sw, sizeof sw)) {
        snprintf(out, n, "%s", sw);
        *tint = TINT_WARN;
        return;
    }
    switch (xbox_mod_state(m)) {
    case XBOX_MOD_ON:
        snprintf(out, n, "On");
        return;
    case XBOX_MOD_OFF:
        /* The switch that holds it off, so the player knows which key to
         * change: a descriptor mod's own setting may say on. */
        snprintf(sw, sizeof sw, "mods.%s", xbox_mod_name(m));
        if (xbox_mod_net_off(m))
            snprintf(out, n, "%s", xbox_mod_net_off_reason(m));
        else if (third_forced_off(m, &why))
            snprintf(out, n, "Off (%s)", why);
        else if (xbox_mod_third_party(m) && enhance_cfg_source_of(sw) == ENHANCE_SRC_DEFAULT)
            snprintf(out, n, "Off (mods.\"%s\" not set)", xbox_mod_name(m));
        else if (!enhance_cfg_bool(sw, !xbox_mod_third_party(m)))
            snprintf(out, n, "Off (mods.\"%s\" = false)", xbox_mod_name(m));
        else
            snprintf(out, n, "Off");
        return;
    case XBOX_MOD_FAILED:
        why = xbox_mod_fail_reason(m);
        snprintf(out, n, "Failed%s%s", why && *why ? ": " : "", why ? why : "");
        *tint = TINT_BAD;
        return;
    case XBOX_MOD_RESTART:
        snprintf(out, n, "%s at restart", xbox_mod_enabled(m) ? "On" : "Off");
        *tint = TINT_WARN;
        return;
    }
    out[0] = 0;
}

/* The keys [input.bindings] gives a guest control a captured binding
 * names ("left_stick": W A S D), appended to out at *at; nothing for a
 * host key. */
static void ctl_keys(const char *b, char *out, size_t n, size_t *at, int *nkeys,
                     struct vbuf *g)
{
    static const struct { const char *name; int ctl[4]; } k_alias[] = {
        { "lt", { INPUT_LEFT_TRIGGER, -1, -1, -1 } },
        { "rt", { INPUT_RIGHT_TRIGGER, -1, -1, -1 } },
        { "left_stick", { INPUT_LSTICK_UP, INPUT_LSTICK_LEFT, INPUT_LSTICK_DOWN, INPUT_LSTICK_RIGHT } },
        { "right_stick", { INPUT_RSTICK_UP, INPUT_RSTICK_LEFT, INPUT_RSTICK_DOWN, INPUT_RSTICK_RIGHT } },
    };
    int ctl[4] = { xbox_InputMap_ControlFromName(b), -1, -1, -1 };
    for (unsigned a = 0; a < sizeof k_alias / sizeof k_alias[0]; a++)
        if (!strcmp(b, k_alias[a].name))
            memcpy(ctl, k_alias[a].ctl, sizeof ctl);
    for (int c = 0; c < 4 && ctl[c] >= 0; c++) {
        int codes[XBOX_BIND_MAX], mouse[XBOX_BIND_MAX];
        int k = xbox_InputBindingsOf(ctl[c], codes, mouse, XBOX_BIND_MAX);
        /* A stick's four directions read best one key each: W A S D. */
        for (int j = 0; j < k && j < XBOX_BIND_MAX && *at < n; j++) {
            const char *name = xbox_InputCodeName(codes[j], mouse[j]);
            if (!name)
                continue;
            *at += (size_t)snprintf(out + *at, n - *at, "%s%s",
                                    !*nkeys ? "" : c && !j ? " " : ", ", name);
            vb_put(g, NULL, !*nkeys ? "" : c && !j ? " " : ", ");
            vb_put(g, "key", name);
            ++*nkeys;
            if (ctl[1] >= 0)
                break;
        }
    }
}

/* A captured control's row value: its bindings, then the keys the guest
 * controls among them come from ("RT, X (keys R, E)"); glyph the same as
 * tokens. */
static void ctl_value(int m, uint32_t k, char *out, size_t n, char *glyph, size_t gn)
{
    bind_list l;
    char keys[VAL_MAX], gkeys[VAL_MAX * 2];
    size_t at = 0, kat = 0;
    int nb = xbox_mod_control_bindings(m, k, l, ENHANCE_ACTION_BINDS, NULL), nk = 0;
    struct vbuf g = { glyph, gn, 0 }, gk = { gkeys, sizeof gkeys, 0 };
    out[0] = keys[0] = gkeys[0] = 0;
    if (glyph && gn)
        glyph[0] = 0;
    for (int i = 0; i < nb && at < n; i++) {
        at += (size_t)snprintf(out + at, n - at, "%s%s", i ? ", " : "", l[i]);
        vb_put(&g, NULL, i ? ", " : "");
        vb_put(&g, "bind", l[i]);
        /* ctl_keys puts the separator before each key it adds, so a host
         * key, which adds none, leaves no stray comma. */
        if (kat < sizeof keys)
            ctl_keys(l[i], keys, sizeof keys, &kat, &nk, &gk);
    }
    if (!nb) {
        snprintf(out, n, "none");
    } else if (nk && at < n) {
        snprintf(out + at, n - at, " (key%s %s)", nk == 1 ? "" : "s", keys);
        vb_put(&g, NULL, nk == 1 ? " (key " : " (keys ");
        /* The keys' own form overflowed: the row draws its text. */
        if (!gk.n && g.p && g.n) {
            g.p[0] = 0;
            g.n = 0;
        }
        vb_put(&g, NULL, gkeys);
        vb_put(&g, NULL, ")");
    }
}

static void unavailable(const char *label, const char *help)
{
    struct row *r = row_add(R_INFO, -1, 0, label ? label : "?");
    if (!r)
        return;
    snprintf(r->value, sizeof r->value, "unavailable");
    snprintf(r->help, sizeof r->help, "%s", help ? help : "");
    r->tint = TINT_WARN;
}

static void ctl_row(int m, uint32_t k, int ok)
{
    const struct xbox_mod_control *c = &xbox_mod_desc_shown(m)->controls[k];
    const char *label = c->label ? c->label : c->id;
    struct row *r;
    int id;
    /* A failed mod's rows, INFO ones too: none of them is in effect. */
    if (!ok) {
        unavailable(label, c->help);
        return;
    }
    if (c->kind == XBOX_CTL_INFO) {
        r = row_add(R_INFO, -1, 0, label);
        if (r) {
            snprintf(r->value, sizeof r->value, "%s",
                     c->defaults && c->defaults[0] ? c->defaults[0] : "");
            r->note = c->when;
        }
        return;
    }
    id = c->kind == XBOX_CTL_ACTION ? xbox_mod_control_action(m, k) : -1;
    if (c->kind == XBOX_CTL_ACTION && id < 0) {
        unavailable(label, c->help);
        return;
    }
    if (c->kind == XBOX_CTL_ACTION) {
        r = row_add(R_BIND, id, 1, label);
        if (!r)
            return;
        join_bindings(id, r->value, sizeof r->value, r->glyph, sizeof r->glyph);
        if (enhance_action_dormant(id)) {
            strncat(r->value, " (mod off)", sizeof r->value - strlen(r->value) - 1);
            if (r->glyph[0])
                strncat(r->glyph, " (mod off)", sizeof r->glyph - strlen(r->glyph) - 1);
        }
        snprintf(r->help, sizeof r->help, "%s", c->help ? c->help : "");
        r->note = c->when;
        return;
    }
    r = row_add(R_CTL, m << 8 | (int)k, 1, label);
    if (!r)
        return;
    ctl_value(m, k, r->value, sizeof r->value, r->glyph, sizeof r->glyph);
    r->note = c->when;
    snprintf(r->help, sizeof r->help, "%s%s%s",
             c->help ? c->help : "", c->help && *c->help ? " \xC2\xB7 " : "",
             c->kind == XBOX_CTL_STICK ? "A: push a stick to swap"
                                       : "A: add a key, a click or a game button \xC2\xB7 X: drop the last");
}

/* The keys under the mod's names no lookup read: typos the player can
 * see here as well as in the log. Kept as they are by Save and Reset. */
static void unknown_rows(int m)
{
    const char *keys[16];
    int n = enhance_cfg_unused_of(xbox_mod_name(m), keys, 16);
    if (!n)
        return;
    header("Unknown keys");
    for (int i = 0; i < n && i < 16; i++) {
        struct row *r = row_add(R_INFO, -1, 0, keys[i]);
        if (!r)
            continue;
        snprintf(r->value, sizeof r->value, "not read; kept");
        r->tint = TINT_WARN;
    }
}

/* "Reset free camera controls": the group's own reset, after its rows,
 * for a mod with a control to rebind. The title is mid-sentence, so its
 * first letter goes lowercase (a title like "LOD" keeps its caps). */
static void ctl_reset_row(int m, const struct xbox_mod_desc *d, int ok)
{
    char label[64];
    const char *title = mod_title(m);
    int any = 0;
    struct row *r;
    for (uint32_t k = 0; k < d->n_controls && !any; k++)
        any = d->controls[k].kind != XBOX_CTL_INFO;
    if (!ok || !any)
        return;
    snprintf(label, sizeof label, "Reset %s controls", title);
    /* "Free camera" reads "Reset free camera controls" mid-sentence; a
     * title whose second letter is a capital too ("HUD", "VMU fix") is an
     * acronym and keeps its case. */
    if (isupper((unsigned char)label[6]) && !isupper((unsigned char)label[7]))
        label[6] = (char)tolower((unsigned char)label[6]);
    r = row_add(R_CTLRESET, m, 1, label);
    if (r)
        snprintf(r->help, sizeof r->help, "%s",
                 "Puts back the stock binding of every control above; the settings stay.");
}

static void detail_rows(int m)
{
    const struct xbox_mod_desc *d = xbox_mod_desc_shown(m);
    int ok = xbox_mod_desc_of(m) && xbox_mod_state(m) != XBOX_MOD_FAILED;
    int t = toggle_slot(m), tint, nset = 0;
    char st[VAL_MAX * 2];
    struct row *r = row_add(R_HEADER, -1, 0, mod_title(m));
    if (r && d && d->version_text && *d->version_text)
        snprintf(r->value, sizeof r->value, "v%s", d->version_text);
    if (d && d->author && *d->author)
        text_rows("Author", d->author, TINT_NONE);
    if (d && d->summary && *d->summary)
        text_rows("About", d->summary, TINT_NONE);
    state_text(m, st, sizeof st, &tint);
    text_rows("State", st, tint);
    if (t >= 0) {
        r = row_add(R_SLOT, t, 1, "Enabled");
        if (r)
            snprintf(r->value, sizeof r->value, "%s", s_slot[t].cur);
        toggle_help(r, m);
    }
    if (!d) {
        slot_rows(PAGE_MODS, m);
        unknown_rows(m);
        return;
    }
    if (d->n_controls)
        header("Controls");
    for (uint32_t k = 0; k < d->n_controls; k++)
        ctl_row(m, k, ok);
    ctl_reset_row(m, d, ok);
    for (uint32_t k = 0; k < d->n_settings; k++)
        nset += !(d->settings[k].flags & XBOX_SET_ENABLE);
    for (int i = 0; i < s_nslot && !nset; i++)
        nset = s_slot[i].mod == m && !s_slot[i].toggle;
    if (nset)
        header("Settings");
    for (uint32_t k = 0; k < d->n_settings; k++) {
        const struct xbox_mod_setting *ds = &d->settings[k];
        int link = ds->kind == XBOX_SET_LINK;
        int i = !link ? dset_slot(m, k) : ok ? link_slot(ds->key) : -1;
        const char *help;
        if (ds->flags & XBOX_SET_ENABLE)
            continue;
        if (i < 0) {
            unavailable(ds->label ? ds->label : ds->name, ds->help);
            continue;
        }
        /* A link shows the item's own slot under the mod's label and help:
         * a change here is the change on the item's page. */
        r = row_add(R_SLOT, i, 1, link && ds->label ? ds->label : s_slot[i].it->label);
        if (!r)
            continue;
        snprintf(r->value, sizeof r->value, "%s", s_slot[i].cur);
        help = link && ds->help ? ds->help : s_slot[i].help ? s_slot[i].help : s_slot[i].it->help;
        snprintf(r->help, sizeof r->help, "%s", help ? help : "");
    }
    slot_rows(PAGE_MODS, m);
    if (ok)
        row_add(R_MODRESET, m, 1, "Reset this mod");
    unknown_rows(m);
}

/* The Controls page: the actions grouped by owner, the toolkit's first,
 * then the game's, then each mod's under its title; a group of actions
 * that never fire while the mod is off says so. */
static void action_groups(void)
{
    int n = enhance_action_count();
    for (int g = -1; g >= -2 || g < xbox_mod_count();) {
        int any = 0, dormant = 0;
        char head[96];
        for (int id = 0; id < n; id++)
            if (enhance_action_name(id) && enhance_action_mod(id) == g) {
                any = 1;
                dormant |= enhance_action_dormant(id);
            }
        if (any) {
            if (g == ENHANCE_ACT_TOOLKIT)
                snprintf(head, sizeof head, "Toolkit");
            else if (g == ENHANCE_ACT_GAME)
                snprintf(head, sizeof head, "Game");
            else
                snprintf(head, sizeof head, "%s%s", mod_title(g), dormant ? " (mod off)" : "");
            header(head);
            for (int id = 0; id < n; id++) {
                struct row *r;
                if (!enhance_action_name(id) || enhance_action_mod(id) != g)
                    continue;
                r = row_add(R_BIND, id, 1, enhance_action_label(id));
                if (r)
                    join_bindings(id, r->value, sizeof r->value, r->glyph, sizeof r->glyph);
            }
        }
        g = g == ENHANCE_ACT_TOOLKIT ? ENHANCE_ACT_GAME : g == ENHANCE_ACT_GAME ? 0 : g + 1;
        if (g >= xbox_mod_count())
            break;
    }
}

/* ---- the Shaders page: the active preset's parameters ------------------- */

/* The table as build_rows last read it, and a range item per row for the
 * draw (the slider) and the footer's tag. The store keeps the values and
 * the overrides (nv2a_present_chain.h): the rows are no slots, and Save
 * writes the store's overrides as present.shader_params.<preset>.<name>. */
static struct nv2a_present_param s_ptab[NV2A_PRESENT_PARAMS_MAX];
static struct enhance_item s_pitem[NV2A_PRESENT_PARAMS_MAX];
static int s_nptab;
static char s_pkey_active[64];

#define SHADER_PARAMS "present.shader_params."

/* A step's decimals, as for a mod setting: 0.05 shows 0.05, 1 shows 1. A
 * preset with no step moves by a hundredth of its range. */
static double param_step(const struct nv2a_present_param *p)
{
    return p->step > 0 ? p->step : p->max > p->min ? (p->max - p->min) / 100 : 1;
}

static int param_decimals(const struct nv2a_present_param *p)
{
    double x = param_step(p);
    int d = 0;
    while (d < 6 && fabs(x - floor(x + 0.5)) > 1e-6) {
        x *= 10;
        d++;
    }
    return d;
}

/* The page's sub-lists (design D5): the main list, one stage's (0..7), or
 * the Add picker. A confirm (Remove, Delete) waits on one row; a selection
 * an action asked for is taken when the rows are built next. */
#define SH_MAIN (-1)
#define SH_ADD 99
enum { ACT_NEW, ACT_DUP, ACT_DEL, ACT_UP, ACT_DOWN, ACT_REMOVE, ACT_RESET_STAGE };
static int s_sh_sub = SH_MAIN;
static int s_sh_conf, s_sh_conf_type, s_sh_conf_ref;
static int s_sh_want, s_sh_want_type, s_sh_want_ref;
static char s_pick[SHADER_PROFILE_STAGES_MAX + 64][SHADER_PROFILE_REF_MAX];
static int s_npick;
static char s_pnote[NV2A_PRESENT_PARAMS_MAX][32];
/* Each row's kind (shader_param_kinds.h): its label and names live here, as
 * the item points at them. */
static struct shader_param_kind_info s_pkind[NV2A_PRESENT_PARAMS_MAX];
static const char *s_pchoice[NV2A_PRESENT_PARAMS_MAX][SHADER_PARAM_CHOICES_MAX + 1];

/* The text entry: a profile's Rename, an export's file name (D6), a
 * record's start point or a recording's new name; the name being edited
 * and the cursor, in bytes. An export's name may carry its extension,
 * which fb_name_check takes off. */
enum { NAME_RENAME, NAME_EXPORT, NAME_START, NAME_PADREC, NAME_NOTE, NAME_NETPEER, NAME_TOUCH_NEW,
       NAME_TOUCH_RENAME };
static int s_name_on, s_name_for;
static char s_name[FB_NAME_MAX + FB_EXT_MAX + 1];
static int s_name_cur, s_name_dir;
static uint64_t s_name_next;
/* The on-screen keyboard over the name field (D4), and where the last draw
 * put its keys, for a click. */
static struct osk s_osk;
static struct osk_layout s_osk_lay;
static int s_osk_lay_ok;

static const struct enhance_item k_profile_item = {
    .label = "Profile", .kind = ENHANCE_ITEM_CHOICE, .live = ENHANCE_LIVE
};

static void sh_select(int type, int ref)
{
    s_sh_want = 1;
    s_sh_want_type = type;
    s_sh_want_ref = ref;
}

static int sh_confirming(int type, int ref)
{
    return s_sh_conf && s_sh_conf_type == type && s_sh_conf_ref == ref;
}

static void sh_reset_state(void)
{
    s_sh_sub = SH_MAIN;
    s_sh_conf = 0;
    s_sh_want = 0;
}

/* The edit is modal, as a capture is: the actions fire nothing meanwhile,
 * so a typed letter never also does what it is bound to. */
/* The selected row's band in the last draw's layout, in the menu's pixels;
 * the panel when it was not drawn. */
static struct menu_rect sel_row_rect(void)
{
    struct menu_rect r = {0, 0, 0, 0};
    if (!s_lay_ok)
        return r;
    r = s_lay.panel;
    for (int i = 0; i < s_lay.nvrow; i++)
        if (s_lay.row[i].index == s_sel[s_page])
            r = s_lay.row[i].r;
    return r;
}

static void name_osk(int on)
{
    if (on && !s_osk.on) {
        enhance_osk_open(&s_osk);
        MTRACE("osk open\n");
    } else if (!on && s_osk.on) {
        enhance_osk_close(&s_osk);
        MTRACE("osk close\n");
    }
    s_need_draw = 1;
}

/* The edit is modal, as a capture is: the actions fire nothing meanwhile,
 * so a typed letter never also does what it is bound to. Text arrives as
 * the host typed it, in the player's layout (D4, text_input.h); a pad
 * player gets the on-screen keyboard. */
static void name_begin(int what, const char *name)
{
    struct menu_rect f = sel_row_rect();
    int px, py, w, h;
    s_name_for = what;
    snprintf(s_name, sizeof s_name, "%s", name);
    s_name_cur = (int)strlen(s_name);
    s_name_on = 1;
    s_name_dir = 0;
    enhance_actions_quiet(1);
    nv2a_overlay_placement(&px, &py, &w, &h);
    /* The host places its IME and the system keyboard by this rect, in the
     * window's pixels. */
    {
        int x0 = px + f.x, y0 = py + f.y, x1 = x0 + f.w, y1 = y0 + f.h;
        nv2a_overlay_to_window(&x0, &y0);
        nv2a_overlay_to_window(&x1, &y1);
        xbox_InputTextBegin(x0, y0, x1 - x0, y1 - y0);
    }
    /* The pad has no other way to type; a rename by mouse or touch gets it
     * too, unless a keyboard has been used (a touch screen, a Deck in
     * desktop mode, a mouse-only player). */
    name_osk(menu_device() == ENHANCE_DEV_PAD || !s_kbd_seen);
}

static void name_end(void)
{
    if (!s_name_on)
        return;
    s_name_on = 0;
    xbox_InputTextEnd();
    enhance_osk_close(&s_osk);
    s_osk_lay_ok = 0;
    enhance_actions_quiet(0);
}

/* ---- the Netplay page (coop-p1-lockstep D11) ----------------------------
 * Play as, the host's address (typed here; a connection code later goes in
 * the same row), the input delay, then Start: it keeps them and restarts
 * the game straight into the session. A running session shows Pause and
 * Leave instead; leaving restarts into normal play. */
enum { NR_PEER, NR_START, NR_FOUND };    /* NR_FOUND + i: the i-th host found */
static char s_net_peer[256];
static int s_net_peer_ok;
/* The hosts LAN discovery found, as the rows last showed them: a press
 * joins the one the player saw (net-lan-discovery). */
#define NET_FOUND_MAX 8
static struct enhance_net_found s_found[NET_FOUND_MAX];
static int s_nfound;

static void net_slot(const char *key);

/* The found hosts' rows, refreshed at each draw (the page redraws every
 * LIVE_DRAW_MS; the browser probes about once a second). */
static void net_found_rows(void)
{
    struct row *r;
    if (!enhance_net_discover_on()) {
        enhance_net_browse_stop();
        s_nfound = 0;
        net_slot("net.discover");
        return;
    }
    header("Games on this network");
    s_nfound = enhance_net_browse(s_found, NET_FOUND_MAX);
    if (s_nfound < 0) {
        info("Search", "%s", s_found[0].why[0] ? s_found[0].why : "not available");
        s_nfound = 0;
    } else if (s_nfound == 0) {
        info("Search", "looking for hosts...");
    }
    for (int i = 0; i < s_nfound; i++) {
        const struct enhance_net_found *f = &s_found[i];
        r = row_add(R_NET, NR_FOUND + i, 1, f->name);
        if (!r)
            break;
        snprintf(r->value, sizeof r->value, "%s", f->ok ? f->addr : f->why);
        r->dim = !f->ok;
        if (f->ok)
            snprintf(r->help, sizeof r->help, "Joins %s at %s: restarts the game into the "
                     "session", f->name, f->addr);
        else
            snprintf(r->help, sizeof r->help, "Cannot be joined: %s", f->why);
    }
    net_slot("net.discover");
}

static void net_slot(const char *key)
{
    int i = slot_find(key);
    if (i >= 0)
        slot_row_at(i);
}

static void net_rows(void)
{
    int live = enhance_net_state() == ENET_RUNNING || enhance_net_state() == ENET_WAITING;
    int pi = slot_find("net.role");
    int join = pi >= 0 && !strcmp(s_slot[pi].cur, "join");
    struct row *r;
    if (!s_net_peer_ok) {
        snprintf(s_net_peer, sizeof s_net_peer, "%s", enhance_cfg_string("net.peer", ""));
        s_net_peer_ok = 1;
    }
    net_slot("net.status");
    if (enhance_net_desynced()) {
        /* Out of step and playing on alone (D5): the notice is the status
         * row; the way out comes right under it. */
        net_slot("net.quit");
        return;
    }
    if (live) {
        enhance_net_browse_stop();
        s_nfound = 0;
        net_slot("overlay.net_stats");
        net_slot("net.pause");
        net_slot("net.leave");
        return;
    }
    net_found_rows();
    net_slot("net.role");
    r = row_add(R_NET, NR_PEER, 1, "Host address");
    if (r) {
        if (s_name_on && s_name_for == NAME_NETPEER) {
            snprintf(r->value, sizeof r->value, "%.*s|%s", s_name_cur, s_name,
                     s_name + s_name_cur);
            r->tint = TINT_WARN;
        } else {
            snprintf(r->value, sizeof r->value, "%s", s_net_peer[0] ? s_net_peer : "not set");
        }
        r->dim = !join;
        snprintf(r->help, sizeof r->help, "%s",
                 join ? "The host's address: a name or an IP, with :port when it is not 47960"
                      : "Only a joiner types an address; the host tells it theirs");
    }
    net_slot("net.delay");
    net_slot("net.delay_auto");
    net_slot("overlay.net_stats");
    net_slot("net.own_view");
    r = row_add(R_NET, NR_START, 1, join ? "Join" : "Host");
    if (r) {
        r->dim = join && !s_net_peer[0];
        snprintf(r->help, sizeof r->help, "%s",
                 r->dim ? "Type the host's address first"
                        : "Restarts the game into the session; leaving it restarts into "
                          "normal play");
    }
}

static void net_row_press(int ref)
{
    char why[256];
    int pi = slot_find("net.role"), di = slot_find("net.delay");
    int join = pi >= 0 && !strcmp(s_slot[pi].cur, "join");
    if (ref == NR_PEER) {
        if (!s_name_on && join)
            name_begin(NAME_NETPEER, s_net_peer);
        return;
    }
    if (ref >= NR_FOUND) {
        const struct enhance_net_found *f;
        if (ref - NR_FOUND >= s_nfound)
            return;
        f = &s_found[ref - NR_FOUND];
        if (!f->ok) {
            status("Netplay: %s cannot be joined: %s", f->name, f->why);
            return;
        }
        if (enhance_net_join_found(f->addr, di >= 0 ? atoi(s_slot[di].cur) : 2, why,
                                   sizeof why) != 0)
            status("Netplay: %s", why);
        return;
    }
    if (enhance_net_start(join, s_net_peer, di >= 0 ? atoi(s_slot[di].cur) : 2, why,
                          sizeof why) != 0)
        status("Netplay: %s", why);
}

/* The parameter rows of the table as the chain published it: every one, or
 * those stage `only` declares (its sub-list) with the shared note. */
/* only: a stage's own names, -1 every row, PARAMS_CHAIN the rows no stage
 * lists (a chain's main page shows them, as no stage's list does). */
#define PARAMS_CHAIN (-2)

/* A saved profile's [param_kinds], when the table is that profile's. */
static const struct shader_param_kinds *param_profile_kinds(void)
{
    const struct shader_edit_entry *e;
    char dir[1024], path[1200];
    if (!nv2a_present_chain_params_profile())
        return NULL;
    e = shader_edit_entry(shader_edit_active());
    if (!e || !e->file[0] || !shader_profile_dir(dir, sizeof dir))
        return NULL;
    shader_profile_path(dir, e->file, path, sizeof path);
    return shader_param_kinds_profile_file(path);
}

static void param_list(int only)
{
    int nn = 0;
    const char (*names)[64] = only >= 0 ? shader_edit_stage_names(only, &nn) : NULL;
    const struct shader_param_kinds *pk = param_profile_kinds();
    int any = 0;
    for (int i = 0; i < s_nptab; i++) {
        const struct nv2a_present_param *p = &s_ptab[i];
        struct enhance_item *it = &s_pitem[i];
        struct row *r;
        float v = p->initial;
        int mine = only == -1 || (only == PARAMS_CHAIN && p->stage < 0);
        for (int k = 0; k < nn && !mine; k++)
            mine = !strcmp(names[k], p->name);
        if (!mine)
            continue;
        if (!any++)
            header("Parameters");
        memset(it, 0, sizeof *it);
        it->key = p->name;
        /* A toggle or a list of modes where the preset meant one (design
         * D5); the value stays the preset's number either way. */
        shader_param_kind_resolve(p, pk, shader_param_kinds_builtin(), &s_pkind[i]);
        it->label = s_pkind[i].label;
        it->kind = s_pkind[i].kind == SHADER_PARAM_TOGGLE   ? ENHANCE_ITEM_TOGGLE
                 : s_pkind[i].kind == SHADER_PARAM_CHOICE ? ENHANCE_ITEM_CHOICE
                                                          : ENHANCE_ITEM_RANGE;
        if (it->kind == ENHANCE_ITEM_CHOICE) {
            for (int k = 0; k < s_pkind[i].nnames; k++)
                s_pchoice[i][k] = s_pkind[i].name[k];
            s_pchoice[i][s_pkind[i].nnames] = NULL;
            it->choices = s_pchoice[i];
        }
        it->lo = p->min;
        it->hi = p->max;
        it->step = param_step(p);
        it->live = ENHANCE_LIVE;
        /* One value per name across the chain (decision 1): the note names
         * the first other stage that declares it. */
        s_pnote[i][0] = 0;
        if (only >= 0 && p->shared) {
            const struct shader_edit_entry *e = shader_edit_entry(shader_edit_active());
            for (int t = 0; e && t < e->nstages && !s_pnote[i][0]; t++) {
                int tn = 0;
                const char (*tnames)[64] = t == only ? NULL : shader_edit_stage_names(t, &tn);
                for (int k = 0; k < tn; k++)
                    if (!strcmp(tnames[k], p->name)) {
                        snprintf(s_pnote[i], sizeof s_pnote[i], "shared with stage %d", t + 1);
                        break;
                    }
            }
            if (s_pnote[i][0])
                it->note = s_pnote[i];
        }
        r = row_add(R_PARAM, i, 1, it->label);
        if (!r)
            break;
        nv2a_present_chain_param_get(p->name, &v);
        if (it->kind == ENHANCE_ITEM_TOGGLE)
            snprintf(r->value, sizeof r->value, "%s",
                     shader_param_toggle_on(p, v) ? "true" : "false");
        else if (it->kind == ENHANCE_ITEM_CHOICE)
            snprintf(r->value, sizeof r->value, "%s",
                     s_pkind[i].name[shader_param_kind_index(p, v)]);
        else
            snprintf(r->value, sizeof r->value, "%.*f", param_decimals(p), v);
        /* The declared help first, then the bounds and the preset's value
         * as the preset wrote them: they need not sit on the step grid
         * (warpX ends at 0.125, step 0.01). A toggle names its on state. */
        {
            char on[48] = "", tail[sizeof r->help];
            size_t room, n = strlen(s_pkind[i].help);
            if (it->kind == ENHANCE_ITEM_TOGGLE && s_pkind[i].nnames == 2)
                snprintf(on, sizeof on, " \xC2\xB7 on: %s", s_pkind[i].name[1]);
            snprintf(tail, sizeof tail, "%s \xC2\xB7 %g..%g \xC2\xB7 preset %g%s", p->name, p->min,
                     p->max, p->initial, on);
            /* The help gives way, at a character, so the bounds stay whole. */
            room = sizeof r->help - 1 - strlen(tail);
            room = room > 4 ? room - 4 : 0;
            if (n > room) {
                n = room;
                while (n && ((unsigned char)s_pkind[i].help[n] & 0xC0) == 0x80)
                    n--;
            }
            snprintf(r->help, sizeof r->help, "%.*s%s%s", (int)n, s_pkind[i].help,
                     n ? " \xC2\xB7 " : "", tail);
        }
    }
    if (!any && s_pkey_active[0] && only != PARAMS_CHAIN)
        info("Parameters", "none in this %s", only >= 0 ? "stage" : "preset");
}

static struct row *act_row(int act, const char *label, const char *help)
{
    struct row *r = row_add(R_ACT, act, 1, label);
    if (r && help)
        snprintf(r->help, sizeof r->help, "%s", help);
    return r;
}

/* A chain edit an env var refuses: dimmed, the help names the var. */
static void forced_dim(struct row *r, const char *forced)
{
    if (!r || !forced)
        return;
    r->dim = 1;
    snprintf(r->help, sizeof r->help, "Set by %s", forced);
}

/* A row that asks again, as the Save page's Reset does. */
static struct row *confirm_row(int type, int ref, const char *label, const char *ask,
                               const char *help)
{
    struct row *r;
    char l[64];
    if (sh_confirming(type, ref))
        snprintf(l, sizeof l, "%s? A / Enter: yes", ask);
    else
        snprintf(l, sizeof l, "%s", label);
    r = row_add(type, ref, 1, l);
    if (!r)
        return NULL;
    if (sh_confirming(type, ref))
        snprintf(r->value, sizeof r->value, "B / Esc: no");
    if (help)
        snprintf(r->help, sizeof r->help, "%s", help);
    return r;
}

static void stage_rows(const struct shader_edit_entry *e, int st)
{
    char path[1024], err[SHADER_PROFILE_ERR_MAX], ask[64];
    const char *forced = shader_edit_forced();
    struct row *r;
    header(e->stage[st]);
    info("Preset", "%s", e->stage[st]);
    r = row_add(R_INFO, -1, 0, "Path");
    if (r) {
        if (shader_profile_stage_path(e->stage[st], shader_profile_root(), NULL, path,
                                      sizeof path, err, sizeof err) > 0) {
            snprintf(r->value, sizeof r->value, "%s", path);
        } else {
            snprintf(r->value, sizeof r->value, "%s", err);
            r->tint = TINT_BAD;
        }
    }
    if (s_pkey_active[0])
        param_list(st);
    header("Stage");
    r = act_row(ACT_UP, "Move up", st == 0 ? "It is the first stage" : "One place earlier");
    if (r)
        r->dim = st == 0;
    forced_dim(r, forced);
    r = act_row(ACT_DOWN, "Move down",
                st == e->nstages - 1 ? "It is the last stage" : "One place later");
    if (r)
        r->dim = st == e->nstages - 1;
    forced_dim(r, forced);
    snprintf(ask, sizeof ask, "Remove %.40s", e->stage[st]);
    forced_dim(confirm_row(R_ACT, ACT_REMOVE, "Remove", ask,
                           e->nstages == 1 ? "The last stage stays: pick Off instead" : NULL),
               forced);
    act_row(ACT_RESET_STAGE, "Reset this stage", "The values this stage declares first");
}

static void add_rows(void)
{
    header("Add shader");
    s_npick = shader_edit_presets(s_pick, (int)(sizeof s_pick / sizeof s_pick[0]));
    for (int i = 0; i < s_npick; i++) {
        struct row *r = row_add(R_PICK, i, 1, s_pick[i]);
        if (r)
            snprintf(r->help, sizeof r->help, "A adds it as the last stage \xC2\xB7 B back");
    }
}

/* The Shaders page (design D5). */
static void shader_rows(void)
{
    const struct shader_edit_entry *e = shader_edit_entry(shader_edit_active());
    const char *forced = shader_edit_forced();
    struct shader_profile_compose ci;
    char ierr[SHADER_PROFILE_ERR_MAX], perr[SHADER_PROFILE_ERR_MAX], req[VAL_MAX], lim[96];
    int ok, user = e->kind == SHADER_EDIT_USER;
    struct row *r;

    s_nptab = nv2a_present_chain_params(s_ptab, NV2A_PRESENT_PARAMS_MAX, s_pkey_active,
                                        sizeof s_pkey_active);
    if (e->kind == SHADER_EDIT_OFF || e->state != SHADER_PROFILE_OK)
        s_sh_sub = SH_MAIN;
    if (s_sh_sub >= e->nstages && s_sh_sub != SH_ADD)
        s_sh_sub = SH_MAIN;
    if (s_sh_sub == SH_ADD) {
        add_rows();
        return;
    }
    if (s_sh_sub >= 0) {
        stage_rows(e, s_sh_sub);
        return;
    }
    r = row_add(R_PROFILE, -1, 1, "Profile");
    if (r) {
        snprintf(r->value, sizeof r->value, "%s", e->name);
        r->tint = e->state != SHADER_PROFILE_OK ? TINT_BAD : TINT_NONE;
        if (forced)
            snprintf(r->help, sizeof r->help, "Set by %s", forced);
        else
            snprintf(r->help, sizeof r->help, "Left / Right pick a profile");
    }
    if (e->kind == SHADER_EDIT_OFF) {
        info("Parameters", "no shader");
        return;
    }
    if (e->state != SHADER_PROFILE_OK) {
        r = row_add(R_HEADER, -1, 0, "Chain");
        if (r) {
            snprintf(r->value, sizeof r->value, "%s", e->err);
            r->tint = TINT_BAD;
        }
        if (user)
            forced_dim(confirm_row(R_ACT, ACT_DEL, "Delete", "Delete this profile",
                                   "Removes the file now, not at Save"),
                       forced);
        return;
    }
    /* The header says why the chain shows stock, else how far it got. */
    ok = shader_edit_info(&ci, ierr, sizeof ierr);
    nv2a_present_chain_requested(req, sizeof req);
    r = row_add(R_HEADER, -1, 0, "Chain");
    if (r) {
        if (nv2a_present_chain_profile_error_get(perr, sizeof perr)) {
            snprintf(r->value, sizeof r->value, "%s", perr);
            r->tint = TINT_BAD;
        } else if (!ok && ierr[0]) {
            snprintf(r->value, sizeof r->value, "%s", ierr);
            r->tint = TINT_BAD;
        } else if (strcmp(req, "none") && !nv2a_present_chain_wanted()) {
            snprintf(r->value, sizeof r->value, "the shader failed to load (see the log)");
            r->tint = TINT_BAD;
        } else if (!s_pkey_active[0]) {
            snprintf(r->value, sizeof r->value, "building");
        } else if (ok) {
            snprintf(r->value, sizeof r->value, "%d pass%s", ci.passes,
                     ci.passes == 1 ? "" : "es");
        }
    }
    for (int st = 0; st < e->nstages; st++) {
        char l[64], ask[64];
        snprintf(l, sizeof l, "%d  %.56s", st + 1, e->stage[st]);
        snprintf(ask, sizeof ask, "Remove %.40s", e->stage[st]);
        if (sh_confirming(R_STAGE, st)) {
            confirm_row(R_STAGE, st, l, ask, NULL);
            continue;
        }
        r = row_add(R_STAGE, st, 1, l);
        if (!r)
            break;
        if (shader_edit_stage_missing(st)) {
            snprintf(r->value, sizeof r->value, "missing");
            r->tint = TINT_BAD;
        }
        if (ok && (ci.stage[st].flags & SHADER_PROFILE_ORIGINAL))
            r->note = "reads the game frame";
        else if (ok && (ci.stage[st].flags & SHADER_PROFILE_SCALED))
            r->note = "sees the scaled picture";
        if (forced)
            snprintf(r->help, sizeof r->help, "A options \xC2\xB7 Set by %s", forced);
        else
            snprintf(r->help, sizeof r->help, "%s",
                     e->nstages == 1
                         ? "A options \xC2\xB7 X remove"
                         : "A options \xC2\xB7 Left / Right move it \xC2\xB7 X remove");
    }
    r = row_add(R_ADD, -1, 1, "Add shader");
    if (r) {
        r->dim = shader_edit_add_full(lim, sizeof lim);
        snprintf(r->help, sizeof r->help, "%s", r->dim ? lim : "A picks a preset to add");
    }
    if (s_pkey_active[0])
        param_list(e->nstages == 1 ? -1 : PARAMS_CHAIN);
    header("Actions");
    forced_dim(act_row(ACT_NEW, "Save as new", "A copy of this chain and its values, as Profile N"),
               forced);
    if (user) {
        r = row_add(R_NAME, -1, 1, "Rename");
        if (r) {
            if (s_name_on) {
                snprintf(r->value, sizeof r->value, "%.*s|%s", s_name_cur, s_name,
                         s_name + s_name_cur);
                r->tint = TINT_WARN;
            } else {
                snprintf(r->value, sizeof r->value, "%s", e->name);
            }
            snprintf(r->help, sizeof r->help, "A types a new name");
        }
        forced_dim(r, forced);
    }
    forced_dim(act_row(ACT_DUP, "Duplicate", "As Save as new, named \"<name> copy\""), forced);
    if (user)
        forced_dim(confirm_row(R_ACT, ACT_DEL, "Delete", "Delete this profile",
                               "Removes the file now, not at Save"),
                   forced);
    r = row_add(R_PRESET, -1, 1, "Reset to preset");
    if (r)
        snprintf(r->help, sizeof r->help, "Every stage's values back to the presets'");
}

/* Left and right by a step, snapped to the step's grid from the minimum so
 * float steps do not drift; OK past the top wraps to the bottom, as a range
 * slot does. */
static void change_param(int i, int dir, int ok)
{
    const struct nv2a_present_param *p;
    double step, x;
    float v;
    if (i < 0 || i >= s_nptab)
        return;
    p = &s_ptab[i];
    step = param_step(p);
    v = p->initial;
    nv2a_present_chain_param_get(p->name, &v);
    /* A toggle flips and a choice wraps both ways, as their slots do; the
     * store gets the number the preset declares for the state. */
    if (s_pitem[i].kind == ENHANCE_ITEM_TOGGLE) {
        nv2a_present_chain_param_set(p->name,
                                     shader_param_toggle_value(p, !shader_param_toggle_on(p, v)));
        return;
    }
    if (s_pitem[i].kind == ENHANCE_ITEM_CHOICE) {
        nv2a_present_chain_param_set(p->name,
                                     shader_param_choice_next(p, s_pkind[i].nnames, v, dir));
        return;
    }
    x = v + (dir < 0 ? -step : step);
    x = p->min + floor((x - p->min) / step + 0.5) * step;
    if (x > p->max + step * 1e-3)
        x = ok ? p->min : p->max;
    if (x < p->min - step * 1e-3)
        x = p->min;
    nv2a_present_chain_param_set(p->name, (float)x);
}

/* A float literal TOML reads back as a float: always a point. */
static void float_literal(float v, char *out, size_t n)
{
    snprintf(out, n, "%.6g", (double)v);
    if (!strpbrk(out, ".eEn"))
        strncat(out, ".0", n - strlen(out) - 1);
}

static int files_view_rows(void);
static void files_rows(void);
static void saves_rows(void);
static void padrec_rows(void);
/* The page the browser runs on: Files, or Saves for a saves zip. They
 * share one browser and one name entry; a page change closes it. */
static int s_fb_page = PAGE_FILES;

/* The list the rows were last built for: the page and its sub-list. */
/* ---- Controls: wheels and joysticks (input-wheel D7) ---------------------- */

/* The devices the backend lists, refreshed at each build, and the keys the
 * group's rows name (listed devices, then bound ones not plugged in): an
 * R_JOY row's ref indexes s_jrow. */
#define JOY_ROWS (XBOX_JOY_MAX + XBOX_JOY_CFG_MAX)
static struct xbox_joy_info s_jl[XBOX_JOY_MAX];
static int s_njl;
static char s_jrow[JOY_ROWS][XBOX_JOY_KEY_LEN];
static int s_njrow;
/* A device's last good read: the peek is a try-lock, and a busy frame
 * keeps the readout where it was rather than blinking to 0. */
static struct xbox_joy_raw s_jraw[XBOX_JOY_MAX];
static struct xbox_joy_capture s_jcap;

/* An R_JOYP row's ref: the row's kind and its target or source. */
enum { JK_PLAYER = 1, JK_TARGET, JK_MODE, JK_INVERT, JK_DEAD, JK_RANGE, JK_MIN, JK_RESET };
#define JR(kind, a) ((kind) << 12 | (a))
#define JR_KIND(ref) ((ref) >> 12)
#define JR_ARG(ref) ((ref) & 0xfff)

/* D7's order, a racer's first. */
static const int k_joy_targets[] = {
    XBOX_JOY_T_LEFT_X, XBOX_JOY_T_LEFT_Y,
    XBOX_JOY_T_CONTROL + INPUT_RIGHT_TRIGGER, XBOX_JOY_T_CONTROL + INPUT_LEFT_TRIGGER,
    XBOX_JOY_T_CONTROL + INPUT_A, XBOX_JOY_T_CONTROL + INPUT_B,
    XBOX_JOY_T_CONTROL + INPUT_X, XBOX_JOY_T_CONTROL + INPUT_Y,
    XBOX_JOY_T_CONTROL + INPUT_BLACK, XBOX_JOY_T_CONTROL + INPUT_WHITE,
    XBOX_JOY_T_RIGHT_X, XBOX_JOY_T_RIGHT_Y,
    XBOX_JOY_T_CONTROL + INPUT_DPAD_UP, XBOX_JOY_T_CONTROL + INPUT_DPAD_DOWN,
    XBOX_JOY_T_CONTROL + INPUT_DPAD_LEFT, XBOX_JOY_T_CONTROL + INPUT_DPAD_RIGHT,
    XBOX_JOY_T_CONTROL + INPUT_START, XBOX_JOY_T_CONTROL + INPUT_BACK,
    XBOX_JOY_T_CONTROL + INPUT_LEFT_THUMB, XBOX_JOY_T_CONTROL + INPUT_RIGHT_THUMB,
};

static const char *joy_target_label(int t)
{
    static const char *const k_ctl[] = {
        "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Start", "Back", "L3", "R3",
        "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger",
    };
    static const char *const k_stick[] = {
        "Left stick X", "Left stick Y", "Right stick X", "Right stick Y",
        /* +Y is up on the Duke side (pad_map inverts SDL's Y). */
        "Left stick right", "Left stick left", "Left stick up", "Left stick down",
        "Right stick right", "Right stick left", "Right stick up", "Right stick down",
    };
    if (t >= XBOX_JOY_T_CONTROL && t < XBOX_JOY_T_CONTROL + 16)
        return k_ctl[t - XBOX_JOY_T_CONTROL];
    if (t >= XBOX_JOY_T_LEFT_X && t < XBOX_JOY_T_COUNT)
        return k_stick[t - XBOX_JOY_T_LEFT_X];
    return "-";
}

static const struct xbox_joy_info *joy_info(const char *key)
{
    for (int i = 0; i < s_njl; i++)
        if (!strcmp(s_jl[i].key, key))
            return &s_jl[i];
    return NULL;
}

/* The device's table as the menu edits it, or the empty one (player 1,
 * nothing bound) for a device it has none for yet. */
static const struct xbox_joy_dev_cfg *joy_dev(const char *key)
{
    static struct xbox_joy_config empty;
    const struct xbox_joy_dev_cfg *d = xbox_JoyConfigFindConst(enhance_joy_config(), key);
    if (d)
        return d;
    xbox_JoyConfigDefaults(&empty);
    return xbox_JoyConfigAdd(&empty, key);
}

static int joy_nbound(const struct xbox_joy_dev_cfg *d)
{
    int n = 0;
    for (int s = 0; s < XBOX_JOY_SRC_COUNT; s++)
        n += d->src[s].target != XBOX_JOY_T_NONE;
    return n;
}

/* The backend opens every listed device while its page shows (D7), so the
 * counts, the rest and the Now row are there before anything is bound. */
static void joy_listen_sync(void)
{
    int want = s_state == ST_OPEN
            && ((s_page == PAGE_CONTROLS && s_joy_key[0]) || s_page == PAGE_WHEEL);
    if (want != xbox_JoyListening())
        xbox_JoyListen(want);
    s_njl = xbox_InputJoyList(s_jl, XBOX_JOY_MAX);
}

static int joy_peek(int dev, struct xbox_joy_raw *raw)
{
    if (dev < 0 || dev >= XBOX_JOY_MAX)
        return 0;
    switch (xbox_InputJoyPeek(dev, &s_jraw[dev])) {
    case ERROR_SUCCESS:
        break;
    case XBOX_INPUT_BUSY:
        if (!s_jraw[dev].key[0])
            return 0;
        break;
    default:
        memset(&s_jraw[dev], 0, sizeof s_jraw[dev]);
        return 0;
    }
    *raw = s_jraw[dev];
    return 1;
}

/* The group on the Controls page: shown when a device is listed or the
 * config binds one (D7). */
static void joy_group(void)
{
    const struct xbox_joy_config *c = enhance_joy_config();
    s_njrow = 0;
    for (int i = 0; i < s_njl && s_njrow < JOY_ROWS; i++) {
        int dup = 0;
        for (int k = 0; k < s_njrow; k++)
            dup |= !strcmp(s_jrow[k], s_jl[i].key);
        if (!dup)
            snprintf(s_jrow[s_njrow++], XBOX_JOY_KEY_LEN, "%s", s_jl[i].key);
    }
    for (int i = 0; i < c->ndev && s_njrow < JOY_ROWS; i++)
        if (xbox_JoyDevBound(&c->dev[i]) && !joy_info(c->dev[i].key))
            snprintf(s_jrow[s_njrow++], XBOX_JOY_KEY_LEN, "%s", c->dev[i].key);
    if (!s_njrow)
        return;
    header("Wheels and joysticks");
    for (int i = 0; i < s_njrow; i++) {
        const struct xbox_joy_info *in = joy_info(s_jrow[i]);
        const struct xbox_joy_dev_cfg *d = joy_dev(s_jrow[i]);
        int nb = joy_nbound(d);
        struct row *r = row_add(R_JOY, i, 1, in ? in->name : s_jrow[i]);
        if (!r)
            return;
        if (!in)
            snprintf(r->value, sizeof r->value, "unplugged");
        else if (nb)
            snprintf(r->value, sizeof r->value, "player %d, %d bound", d->player, nb);
        else
            snprintf(r->value, sizeof r->value, "not bound");
        snprintf(r->help, sizeof r->help,
                 "Bind this device's axes, buttons and hats to a pad's controls: A opens "
                 "its page. A device with nothing bound does nothing");
    }
}

/* A target row's value: the sources bound to it ("Axis 0"), a stick's
 * halves marked. */
static void joy_target_value(const struct xbox_joy_dev_cfg *d, int t, char *v, size_t n)
{
    size_t at = 0;
    v[0] = 0;
    for (int s = 0; s < XBOX_JOY_SRC_COUNT && at < n; s++) {
        int bt = d->src[s].target;
        char sb[32];
        if (bt != t && !(xbox_JoyTargetIsStick(t) && xbox_JoyTargetIsHalf(bt)
                         && xbox_JoyTargetAxisOf(bt) == t))
            continue;
        at += (size_t)snprintf(v + at, n - at, "%s%s%s", at ? ", " : "",
                               xbox_JoySourceLabel(s, sb, sizeof sb),
                               bt == t ? "" : (bt - XBOX_JOY_T_LEFT_X_POS) % 2 ? " (-)" : " (+)");
    }
    if (!v[0])
        snprintf(v, n, "-");
}

static void joy_axis_rows(const char *key, int s, const struct xbox_joy_bind *b)
{
    static const char *const k_mode[] = { "Full", "Pedal", "Upper half", "Lower half" };
    const struct xbox_joy_info *in = joy_info(key);
    struct xbox_joy_raw raw;
    struct row *r;
    char sb[32];
    xbox_JoySourceLabel(s, sb, sizeof sb);
    if ((r = row_add(R_JOYP, JR(JK_MODE, s), 1, "Mode"))) {
        snprintf(r->value, sizeof r->value, "%s", k_mode[b->mode % XBOX_JOY_MODE_COUNT]);
        snprintf(r->help, sizeof r->help,
                 "%s: Full for a wheel or a stick, Pedal for an axis that rests at one end, "
                 "Upper or Lower half for two pedals sharing one axis", sb);
    }
    if ((r = row_add(R_JOYP, JR(JK_RANGE, s), 1, "Range"))) {
        snprintf(r->value, sizeof r->value, "%d%%", (int)lroundf(b->range * 100));
        snprintf(r->help, sizeof r->help,
                 "The travel that gives full output: a 900-degree wheel at 30%% reaches "
                 "full lock at 270 degrees");
    }
    if ((r = row_add(R_JOYP, JR(JK_DEAD, s), 1, "Dead zone"))) {
        snprintf(r->value, sizeof r->value, "%d%%", (int)lroundf(b->dead_zone * 100));
        snprintf(r->help, sizeof r->help, "The travel that reads 0, at the centre or the "
                                          "rest end");
    }
    if ((r = row_add(R_JOYP, JR(JK_MIN, s), 1, "Min output"))) {
        snprintf(r->value, sizeof r->value, "%d%%", (int)lroundf(b->min * 100));
        snprintf(r->help, sizeof r->help,
                 "The output just past the dead zone. Games have their own stick dead "
                 "zone: 25%% makes the first degrees of a turn count");
    }
    if ((r = row_add(R_JOYP, JR(JK_INVERT, s), 1, "Invert")))
        snprintf(r->value, sizeof r->value, "%s", b->invert ? "On" : "Off");
    if (in && joy_peek(in->dev, &raw)) {
        float t = 0, out = xbox_JoyAxisOut(raw.axis[s], b, &t);
        info("Now", "in %d%% -> out %d%%", (int)lroundf(t * 100), (int)lroundf(out * 100));
    }
}

/* A device's page (D7). */
static void joy_rows(void)
{
    const char *key = s_joy_key;
    const struct xbox_joy_info *in = joy_info(key);
    const struct xbox_joy_dev_cfg *d = joy_dev(key);
    struct row *r;
    char v[VAL_MAX];
    header(in ? in->name : key);
    if ((r = row_add(R_JOYP, JR(JK_PLAYER, 0), 1, "Player"))) {
        snprintf(r->value, sizeof r->value, "%d", d->player);
        snprintf(r->help, sizeof r->help, "The pad this device drives; beside a pad on the "
                                          "same player the two merge");
    }
    header("Bindings");
    for (size_t i = 0; i < sizeof k_joy_targets / sizeof k_joy_targets[0]; i++) {
        int t = k_joy_targets[i];
        joy_target_value(d, t, v, sizeof v);
        if (s_cap.phase != CAP_OFF && s_cap.what == CAP_JOY && JR_ARG(s_cap.id) == t)
            snprintf(v, sizeof v, "...");
        if (!(r = row_add(R_JOYP, JR(JK_TARGET, t), 1, joy_target_label(t))))
            return;
        snprintf(r->value, sizeof r->value, "%s", v);
        snprintf(r->help, sizeof r->help, "A binds it: move or press what drives it. X clears");
        for (int s = 0; s < XBOX_JOY_AXES; s++) {
            int bt = d->src[s].target;
            if (bt == t || (xbox_JoyTargetIsStick(t) && xbox_JoyTargetIsHalf(bt)
                            && xbox_JoyTargetAxisOf(bt) == t))
                joy_axis_rows(key, s, &d->src[s]);
        }
    }
    if ((r = row_add(R_JOYP, JR(JK_RESET, 0), 1, "Reset this device")))
        snprintf(r->help, sizeof r->help, "Back to the game's defaults; Save removes its keys "
                                          "from your file");
    header("Device");
    if (in) {
        info("Type", "%s", xbox_JoyTypeName(in->type));
        info("Id", "%s", key);
        info("Axes / buttons / hats", "%d / %d / %d", in->naxes, in->nbuttons, in->nhats);
    } else {
        info("Id", "%s (unplugged)", key);
    }
}

static int joy_row_steps(int ref)
{
    int k = JR_KIND(ref);
    return k == JK_PLAYER || k == JK_MODE || k == JK_INVERT || k == JK_DEAD || k == JK_RANGE
        || k == JK_MIN;
}

static void joy_name(void)
{
    const struct xbox_joy_info *in = joy_info(s_joy_key);
    if (in)
        enhance_joy_set_name(s_joy_key, in->name);
}

static void joy_row_event(int ref, int dir, int ok, uint64_t now)
{
    const struct xbox_joy_dev_cfg *d = joy_dev(s_joy_key);
    int k = JR_KIND(ref), a = JR_ARG(ref);
    struct xbox_joy_bind b;
    if (k == JK_PLAYER) {
        enhance_joy_set_player(s_joy_key, (d->player - 1 + dir + 4) % 4 + 1);
        joy_name();
        return;
    }
    if (k == JK_RESET) {
        if (ok) {
            enhance_joy_reset_device(s_joy_key);
            status("Device reset to defaults; Save keeps it");
        }
        return;
    }
    if (k == JK_TARGET) {
        if (!ok)
            return;
        if (!joy_info(s_joy_key)) {
            status("Plug the device in to bind it");
            return;
        }
        cap_phase(CAP_RELEASE);
        s_cap.id = ref;
        s_cap.what = CAP_JOY;
        s_cap.t0 = now;
        xbox_JoyCaptureStart(&s_jcap, a, now);
        if (a == XBOX_JOY_T_LEFT_X || a == XBOX_JOY_T_RIGHT_X)
            status("Turn the wheel (or push the stick) to the right (Esc cancels)");
        else if (xbox_JoyTargetIsStick(a))
            status("Push forward (up) (Esc cancels)");
        else if (xbox_JoyTargetIsAnalog(a))
            status("Press the pedal or a button (Esc cancels)");
        else
            status("Press a button (Esc cancels)");
        return;
    }
    if (a >= XBOX_JOY_AXES)
        return;
    b = d->src[a];
    switch (k) {
    case JK_MODE: {
        int m = (b.mode + dir + XBOX_JOY_MODE_COUNT) % XBOX_JOY_MODE_COUNT;
        /* A dead zone left at the old mode's default follows the mode. */
        if (fabsf(b.dead_zone - xbox_JoyDeadDefault(b.mode)) < 1e-4f)
            b.dead_zone = xbox_JoyDeadDefault(m);
        b.mode = (uint8_t)m;
        break;
    }
    case JK_INVERT: b.invert = !b.invert; break;
    case JK_DEAD: b.dead_zone += dir * 0.01f; break;
    case JK_RANGE: b.range += dir * 0.05f; break;
    case JK_MIN: b.min += dir * 0.01f; break;
    default: return;
    }
    enhance_joy_set_bind(s_joy_key, a, &b);
    joy_name();
}

static void joy_clear_row(int ref)
{
    if (JR_KIND(ref) == JK_TARGET && enhance_joy_clear_target(s_joy_key, JR_ARG(ref)))
        status("%s: cleared; Save keeps it", joy_target_label(JR_ARG(ref)));
}

/* CAP_JOY's step (D7): the device's frames through the pure detector. Esc
 * or B cancels; pad buttons never bind here. */
static int joy_capture_step(uint32_t held, uint64_t now)
{
    struct xbox_joy_raw raw[XBOX_JOY_MAX];
    int ok[XBOX_JOY_MAX] = { 0 }, rc;
    struct xbox_joy_pick p;
    const struct xbox_joy_dev_cfg *d;
    struct xbox_joy_bind b;
    char sb[32];

    if (xbox_FramebufferKeyDown(0x1B) || (held & (1u << INPUT_SRC_EAST))) {
        cap_phase(CAP_OFF);
        status("Capture cancelled");
        return 1;
    }
    memset(raw, 0, sizeof raw);
    for (int i = 0; i < s_njl; i++)
        if (!strcmp(s_jl[i].key, s_joy_key) && s_jl[i].dev >= 0 && s_jl[i].dev < XBOX_JOY_MAX)
            ok[s_jl[i].dev] = joy_peek(s_jl[i].dev, &raw[s_jl[i].dev]);
    rc = xbox_JoyCaptureStep(&s_jcap, raw, ok, XBOX_JOY_MAX, now, &p);
    if (rc < 0) {
        cap_phase(CAP_OFF);
        status("Capture timed out");
        return 1;
    }
    if (rc == 0)
        return 1;
    cap_phase(CAP_OFF);
    d = joy_dev(s_joy_key);
    xbox_JoySourceLabel(p.src, sb, sizeof sb);
    b = d->src[p.src];
    if (b.target != XBOX_JOY_T_NONE && xbox_JoyTargetAxisOf(b.target) != JR_ARG(s_cap.id)
        && b.target != JR_ARG(s_cap.id))
        status("%s moved from %s", sb, joy_target_label(b.target));
    else
        status("%s: %s; Save keeps it", joy_target_label(JR_ARG(s_cap.id)), sb);
    /* A re-capture of the same source keeps its tuning (D7). */
    if (b.target == XBOX_JOY_T_NONE)
        xbox_JoyBindDefaults(&b, p.mode);
    else if (b.mode != p.mode && fabsf(b.dead_zone - xbox_JoyDeadDefault(b.mode)) < 1e-4f)
        b.dead_zone = xbox_JoyDeadDefault(p.mode);
    b.target = (uint8_t)p.target;
    b.mode = (uint8_t)p.mode;
    b.invert = (uint8_t)p.invert;
    enhance_joy_set_bind(s_joy_key, p.src, &b);
    joy_name();
    return 1;
}

static int s_built_page = -1, s_built_mod = -2, s_built_sh = -2, s_built_fb = -1;
static char s_built_joy[XBOX_JOY_KEY_LEN];

/* Whether the list holds a paragraph's further rows: how many there are
 * hangs on the viewport (text_rows), so the indices after them do too. */
static int rows_split(void)
{
    for (int i = 0; i < s_nrow; i++)
        if (s_row[i].more)
            return 1;
    return 0;
}

/* A found host's instance, or 0 when row i is not one. */
static uint32_t found_id(int i)
{
    if (i < 0 || i >= s_nrow || s_row[i].type != R_NET || s_row[i].ref < NR_FOUND
            || s_row[i].ref - NR_FOUND >= s_nfound)
        return 0;
    return s_found[s_row[i].ref - NR_FOUND].id;
}

/* fid: the found host's instance when the row was one (its ref is only its
 * place in the list, which moves as hosts come and go). */
static int row_is(int i, int type, int ref, uint32_t fid, const char *label)
{
    if (fid)
        return found_id(i) == fid;
    return i >= 0 && i < s_nrow && s_row[i].type == type && s_row[i].ref == ref
        && !strcmp(s_row[i].label, label);
}

/* The rows of a group the backend does not draw, named in one row. */
static void start_gone(const char *gone, const char *why)
{
    if (!gone[0])
        return;
    info("Not on this renderer yet", "%s", gone);
    if (s_nrow && why)
        snprintf(s_row[s_nrow - 1].help, sizeof s_row[s_nrow - 1].help, "%s: %s", gone, why);
}

/* The launch page (enhance_prelaunch.h): Start game, then the rows the
 * run can honour by group, a group left out when none of its rows shows.
 * What the backend does not draw is named in one row, not offered. */
static void start_rows(void)
{
    const struct enhance_prelaunch_row *pl = enhance_prelaunch_rows();
    unsigned caps = pb_backend_caps();
    int touch = xbox_TouchOffered(), hdr = -1;
    char gone[VAL_MAX] = "";
    const char *why = NULL;
    size_t gn = 0;
    struct row *r = row_add(R_START, -1, 1, "Start game");
    if (r)
        snprintf(r->help, sizeof r->help,
                 "Saves these settings and starts the game. Mods, controls and every other "
                 "setting are in the sections beside this one, here and in the game's menu");
    for (; pl->key || pl->label; pl++) {
        enum enhance_pl_state st = enhance_prelaunch_row_state(pl, caps, XBOX_HOST_MOBILE, touch);
        int i;
        if (pl->flags & ENHANCE_PL_HEADER) {
            start_gone(gone, why);  /* in the group they belong to */
            gn = 0;
            gone[0] = 0;
            if (hdr >= 0 && hdr == s_nrow - 1)
                s_nrow--;           /* the group before had no row */
            hdr = -1;
            if (st != ENHANCE_PL_SHOWN)
                continue;
            header(pl->label);
            hdr = s_nrow - 1;
            if (pl->flags & ENHANCE_PL_GAME)
                slot_rows(PAGE_GAME, -1);
            continue;
        }
        if (hdr < 0 || (i = slot_find(pl->key)) < 0 || st == ENHANCE_PL_HOST)
            continue;
        if (st == ENHANCE_PL_BACKEND) {
            why = enhance_backend_ignores(pl->key, caps, pb_backend());
            if (gn < sizeof gone)
                gn += (size_t)snprintf(gone + gn, sizeof gone - gn, "%s%s", gn ? ", " : "",
                                       s_slot[i].it->label);
            continue;
        }
        slot_row(pl->key);
        if (s_nrow && s_row[s_nrow - 1].type == R_SLOT
            && enhance_prelaunch_hint(pl->key, pb_backend())) {
            struct row *h = &s_row[s_nrow - 1];
            size_t n = strlen(h->help);
            snprintf(h->help + n, sizeof h->help - n, "%s%s", n ? ". " : "",
                     enhance_prelaunch_hint(pl->key, pb_backend()));
        }
    }
    start_gone(gone, why);
    if (hdr >= 0 && hdr == s_nrow - 1)
        s_nrow--;
    header("This screen");
    slot_row("prelaunch.show");
    if (s_nrow && s_row[s_nrow - 1].type == R_SLOT) {
        snprintf(s_row[s_nrow - 1].label, sizeof s_row[s_nrow - 1].label,
                 "Show this screen at launch");
        snprintf(s_row[s_nrow - 1].help, sizeof s_row[s_nrow - 1].help,
                 "Off: the next launches go straight to the game. On: this screen at every "
                 "launch. The game's menu turns it back on (Files, Launch page)");
    }
}

/* ---- the touch layouts (touch-layout-editor D11) --------------------------
 * The Touch group's Layout and Edit rows, and the sub-views of the Controls
 * page they open, as s_joy_key's device page: the Layouts list, one
 * layout's actions, and the editor's Add palette. Opened from the editor
 * (s_touch_from_edit) the views lead back to it, never through a close. */
enum { TV_NONE, TV_LAYOUTS, TV_ONE, TV_ADD };
enum {
    TR_OPEN_LAYOUTS = 1, TR_EDIT, TR_BACK_EDIT, TR_SAVE_NEW, TR_LOAD, TR_DUP, TR_RENAME, TR_DEL,
    TR_ROW = 100,                       /* + the layout's index in s_tl */
    TR_ADD_IN = 200,                    /* + XBOX_TOUCH_IN_* */
    TR_ADD_ACT = 1000,                  /* + an action id */
};
static int s_touch_view, s_built_tv, s_touch_from_edit, s_touch_pick, s_touch_conf;
static int s_touch_back_sel, s_touch_back_scroll;
static struct enhance_touch_layout_row s_tl[TOUCH_LAYOUT_LIST_MAX + 2];
static int s_ntl;

static void touch_relist(void)
{
    s_ntl = enhance_touch_layouts(s_tl, (int)(sizeof s_tl / sizeof s_tl[0]));
    if (s_touch_pick >= s_ntl)
        s_touch_pick = 0;
}

static void touch_group_rows(void)
{
    const char *why = NULL;
    struct row *r = row_add(R_TOUCH, TR_OPEN_LAYOUTS, 1, "Layout");
    if (r) {
        snprintf(r->value, sizeof r->value, "%s", enhance_touch_active_name());
        snprintf(r->help, sizeof r->help, "%s",
                 "The touch controls' layout: load, duplicate, rename or delete a saved one");
    }
    r = row_add(R_TOUCH, TR_EDIT, 1, "Edit touch layout");
    if (r) {
        r->dim = !enhance_touch_editable(&why);
        snprintf(r->help, sizeof r->help, "%s",
                 why ? why
                     : "Move, resize, add and remove controls; the game keeps running: pause "
                       "it first");
    }
}

/* A name being typed into a row, with its cursor. */
static void touch_name_value(struct row *r, int what)
{
    if (r && s_name_on && s_name_for == what) {
        snprintf(r->value, sizeof r->value, "%.*s|%s", s_name_cur, s_name, s_name + s_name_cur);
        r->tint = TINT_WARN;
    }
}

static void touch_rows(void)
{
    struct row *r;
    const char *forced = enhance_touch_layout_forced() ? "RECOMP_TOUCH_LAYOUT" : NULL;
    if (s_touch_view == TV_ADD) {
        header("Pad inputs");
        for (int in = 0; in < XBOX_TOUCH_IN_COUNT; in++) {
            struct xbox_touch_ctl c;
            if (in == XBOX_TOUCH_IN_ACTION || (in == XBOX_TOUCH_IN_TILT_CENTRE && !xbox_TiltOffered()))
                continue;
            memset(&c, 0, sizeof c);
            c.input = (uint8_t)in;
            r = row_add(R_TOUCH, TR_ADD_IN + in, 1, xbox_touch_edit_input_title(&c));
            if (r)
                snprintf(r->help, sizeof r->help, "Adds it near the middle of the screen");
        }
        header("Actions");
        for (int id = 0; id < enhance_action_count(); id++) {
            const char *nm = enhance_action_name(id), *lab = enhance_action_label(id);
            /* The menu input is menu.open's button already. */
            if (!nm || !strcmp(nm, "menu.open"))
                continue;
            r = row_add(R_TOUCH, TR_ADD_ACT + id, 1, lab ? lab : nm);
            if (!r)
                break;
            if (!enhance_action_offered(id))
                r->note = "(mod off)";
            snprintf(r->help, sizeof r->help, "%s%s", nm,
                     enhance_action_offered(id) ? "" : ": it does nothing until its mod is on");
        }
        return;
    }
    if (s_touch_view == TV_ONE && s_touch_pick < s_ntl) {
        const struct enhance_touch_layout_row *l = &s_tl[s_touch_pick];
        int saved = l->kind == ENHANCE_TOUCH_LAY_SAVED, broken = saved && l->state == TOUCH_LAYOUT_BROKEN;
        char ask[96];
        header(l->name);
        if (s_touch_conf == TR_LOAD) {
            snprintf(ask, sizeof ask, "Discard your changes to %s? A / Enter: yes",
                     enhance_touch_edit_name());
            r = row_add(R_TOUCH, TR_LOAD, 1, ask);
            if (r)
                snprintf(r->value, sizeof r->value, "B / Esc: no");
        } else {
            r = row_add(R_TOUCH, TR_LOAD, 1, s_touch_from_edit ? "Edit this one" : "Load");
            if (r) {
                r->dim = broken || forced;
                snprintf(r->help, sizeof r->help, "%s",
                         forced   ? "Set by RECOMP_TOUCH_LAYOUT"
                         : broken ? "This file does not read: fix or delete it"
                                  : "Makes it the layout in force");
            }
        }
        r = row_add(R_TOUCH, TR_DUP, 1, "Duplicate");
        if (r) {
            r->dim = broken || !enhance_touch_layouts_ok();
            snprintf(r->help, sizeof r->help, "A new saved layout named \"%s copy\"", l->name);
        }
        r = row_add(R_TOUCH, TR_RENAME, 1, "Rename");
        if (r) {
            r->dim = !saved || broken || l->state == TOUCH_LAYOUT_NEWER;
            touch_name_value(r, NAME_TOUCH_RENAME);
            snprintf(r->help, sizeof r->help, "%s",
                     saved ? "A new name for this layout" : "Only saved layouts have a name to change");
        }
        if (s_touch_conf == TR_DEL) {
            snprintf(ask, sizeof ask, "Delete %s? A / Enter: yes", l->name);
            r = row_add(R_TOUCH, TR_DEL, 1, ask);
            if (r)
                snprintf(r->value, sizeof r->value, "B / Esc: no");
        } else {
            r = row_add(R_TOUCH, TR_DEL, 1, "Delete");
            if (r) {
                r->dim = !saved;
                snprintf(r->help, sizeof r->help, "%s",
                         saved ? "Removes the file at once; the game's layout takes over if it was "
                                 "in force"
                               : "The game's layout and the config keys stay");
            }
        }
        return;
    }
    if (s_touch_from_edit) {
        r = row_add(R_TOUCH, TR_BACK_EDIT, 1, "Back to the editor");
        r = row_add(R_TOUCH, TR_SAVE_NEW, 1, "Save as new");
        if (r) {
            r->dim = !enhance_touch_layouts_ok();
            touch_name_value(r, NAME_TOUCH_NEW);
            snprintf(r->help, sizeof r->help, "%s",
                     enhance_touch_layouts_ok() ? "Your edit as a new layout, named here"
                                                : "Layouts need a config folder");
        }
    }
    header("Touch layouts");
    if (!enhance_touch_layouts_ok())
        info("Saved layouts", "Layouts need a config folder");
    for (int i = 0; i < s_ntl; i++) {
        const struct enhance_touch_layout_row *l = &s_tl[i];
        r = row_add(R_TOUCH, TR_ROW + i, 1, l->name);
        if (!r)
            break;
        snprintf(r->value, sizeof r->value, "%s",
                 l->state == TOUCH_LAYOUT_BROKEN  ? "broken"
                 : l->state == TOUCH_LAYOUT_NEWER ? "newer"
                 : l->active                      ? "active"
                                                  : "");
        r->tint = l->state == TOUCH_LAYOUT_BROKEN ? TINT_BAD : TINT_NONE;
        snprintf(r->help, sizeof r->help, "%s",
                 l->kind == ENHANCE_TOUCH_LAY_DEFAULT  ? "The game's layout: read-only"
                 : l->kind == ENHANCE_TOUCH_LAY_CUSTOM ? "The touch.layout keys in your config file"
                 : l->state == TOUCH_LAYOUT_BROKEN     ? "This file does not read"
                 : l->state == TOUCH_LAYOUT_NEWER      ? "From a newer build: loads, never saved over"
                                                       : "A saved layout");
    }
}

/* ---- the Wheel page (wheel-page-ffb D1, D4) ------------------------------
 *
 * A wheel's own settings, apart from its bindings (the Controls page's
 * device page): its rotation and the steering lock in degrees, its
 * centre, the steering mode a game mod offers, and the forces. Shown
 * while a listed device qualifies as a wheel (D1). With two wheels the
 * Device row picks one. */
static char s_wheel_key[XBOX_JOY_KEY_LEN];

enum { WK_DEVICE = 1, WK_DEGREES, WK_LOCK, WK_MODE, WK_CENTRE, WK_FFB, WK_STRENGTH,
       WK_CENTRING, WK_SPRING, WK_DAMPER, WK_RUMBLE, WK_INVERT, WK_TEST, WK_SCOPE };
#define WR(kind, a) ((kind) << 12 | (a))
#define WR_KIND(ref) ((ref) >> 12)
#define WR_ARG(ref) ((ref) & 0xfff)

/* The listed wheels' keys, s_jl refreshed (the page shows before its
 * rows are built). */
static int wheel_keys(char keys[][XBOX_JOY_KEY_LEN], int max)
{
    const struct xbox_joy_config *c = enhance_joy_config();
    int n = 0;

    s_njl = xbox_InputJoyList(s_jl, XBOX_JOY_MAX);
    for (int i = 0; i < s_njl && n < max; i++) {
        int dup = 0;
        for (int k = 0; k < n; k++)
            dup |= !strcmp(keys[k], s_jl[i].key);
        if (!dup && xbox_JoyQualifies(&s_jl[i], xbox_JoyConfigFindConst(c, s_jl[i].key)))
            snprintf(keys[n++], XBOX_JOY_KEY_LEN, "%s", s_jl[i].key);
    }
    return n;
}

static int wheel_page_shown(void)
{
    char keys[XBOX_JOY_MAX][XBOX_JOY_KEY_LEN];
    int n = wheel_keys(keys, XBOX_JOY_MAX), have = 0;

    for (int i = 0; i < n; i++)
        have |= !strcmp(keys[i], s_wheel_key);
    /* The first wheel until the Device row picks another; one unplugged
     * hands the page to the next. */
    if (!have)
        snprintf(s_wheel_key, sizeof s_wheel_key, "%s", n ? keys[0] : "");
    return n > 0;
}

static int wheel_player(const struct xbox_joy_dev_cfg *d)
{
    return d->player - 1;
}

static void wheel_rows(void)
{
    static const char *const k_mode[] = { "Auto", "Pad", "Direct" };
    char keys[XBOX_JOY_MAX][XBOX_JOY_KEY_LEN];
    int n = wheel_keys(keys, XBOX_JOY_MAX), axis, player;
    const struct xbox_joy_info *in;
    const struct xbox_joy_dev_cfg *d;
    const struct xbox_joy_config *c = enhance_joy_config();
    struct xbox_ffb_cfg f;
    struct xbox_joy_raw raw;
    struct row *r;
    uint32_t caps;
    char desc[160];

    if (!n || !s_wheel_key[0])
        return;
    in = joy_info(s_wheel_key);
    d = joy_dev(s_wheel_key);
    axis = xbox_JoySteerAxis(d);
    player = wheel_player(d);
    header("Steering");
    if ((r = row_add(R_WHEEL, WR(WK_DEVICE, 0), n > 1, "Device"))) {
        snprintf(r->value, sizeof r->value, "%s", in ? in->name : s_wheel_key);
        snprintf(r->help, sizeof r->help, n > 1 ? "The wheel these rows set: left and right "
                 "pick another" : "The wheel these rows set (player %d)", d->player);
    }
    if ((r = row_add(R_WHEEL, WR(WK_DEGREES, 0), 1, "Wheel rotation"))) {
        snprintf(r->value, sizeof r->value, "%d deg%s", xbox_JoyDevDegrees(d),
                 d->wheel_degrees ? "" : " (its own)");
        snprintf(r->help, sizeof r->help,
                 "How far the rim turns lock to lock, as the wheel is set (its software "
                 "or its own switch): 900 for most, 270 to 1080 for some. The lock below is "
                 "measured against it");
    }
    if (axis < 0) {
        info("Steering lock", "bind Left stick X on Controls first");
    } else {
        if ((r = row_add(R_WHEEL, WR(WK_LOCK, 0), 1, "Steering lock"))) {
            snprintf(r->value, sizeof r->value, "%d deg", (int)lroundf(xbox_JoyLockDeg(c, d)));
            snprintf(r->help, sizeof r->help,
                     "The turn that gives full steering, lock to lock. Small for a kart, "
                     "around 540 for a road car%s", c->steer_lock && !d->src[axis].range_set
                     ? "; the game's default until you move it" : "");
        }
        if ((r = row_add(R_WHEEL, WR(WK_CENTRE, 0), 1, "Set centre"))) {
            snprintf(r->value, sizeof r->value, "%d", d->src[axis].centre);
            snprintf(r->help, sizeof r->help,
                     "Hold the wheel straight and press A: that reading becomes straight "
                     "ahead. X clears it");
        }
        if (in && joy_peek(in->dev, &raw)) {
            float ang = 0, st = 0;
            xbox_JoyWheelAngle(c, d, raw.axis[axis], &ang, &st);
            info("Now", "%+.0f deg, steer %+d%%", (double)ang, (int)lroundf(st * 100));
        }
    }
    if (xbox_mod_wheel_direct_offered()
        && (r = row_add(R_WHEEL, WR(WK_MODE, 0), 1, "Steering mode"))) {
        snprintf(r->value, sizeof r->value, "%s", k_mode[d->steer_mode % 3]);
        snprintf(r->help, sizeof r->help,
                 "Direct: a mod of this game steers the car from the wheel's angle, one to "
                 "one. Pad: the wheel moves the stick, as the game expects. Auto is Direct");
    }
    header("Force feedback");
    caps = in ? xbox_FfbCaps((uint32_t)player) : 0;
    f = d->ffb;
    /* Forces off open no force device (wheel-page-ffb D7), so the switch
     * shows without one: turned back on, the device attaches at the next
     * scan and the rest of the rows come back. */
    if (in && xbox_JoyConfig() && !xbox_JoyConfig()->ffb) {
        info("Forces", "off for every wheel (input.ffb)");
    } else if (in && !f.on) {
        if ((r = row_add(R_WHEEL, WR(WK_FFB, 0), 1, "Force feedback")))
            snprintf(r->value, sizeof r->value, "Off");
    } else if (!caps || xbox_FfbHandleOf(player) < 0) {
        info("Forces", "%s", in ? "none on this wheel (no force output found)" : "unplugged");
    } else {
        if ((r = row_add(R_WHEEL, WR(WK_FFB, 0), 1, "Force feedback")))
            snprintf(r->value, sizeof r->value, "%s", f.on ? "On" : "Off");
        if ((r = row_add(R_WHEEL, WR(WK_STRENGTH, 0), 1, "Strength"))) {
            snprintf(r->value, sizeof r->value, "%d%%", f.strength);
            snprintf(r->help, sizeof r->help, "Every force at once: 100%% is the wheel's "
                     "strongest pull. A strong wheel wants less");
        }
        if ((r = row_add(R_WHEEL, WR(WK_CENTRING, 0), 1, "Centring"))) {
            snprintf(r->value, sizeof r->value, "%d%%", f.centring);
            snprintf(r->help, sizeof r->help, "The spring back to straight when the game sends "
                     "no force of its own, and the wheel's own centring at exit");
        }
        if ((r = row_add(R_WHEEL, WR(WK_SPRING, 0), 1, "Spring"))) {
            snprintf(r->value, sizeof r->value, "%d%%", f.spring);
            snprintf(r->help, sizeof r->help, "How much of a game mod's spring you feel%s",
                     caps & XBOX_FFB_HW_SPRING ? "" : " (made from the constant force here)");
        }
        if ((r = row_add(R_WHEEL, WR(WK_DAMPER, 0), 1, "Damper"))) {
            snprintf(r->value, sizeof r->value, "%d%%", f.damper);
            snprintf(r->help, sizeof r->help, "How much of a game mod's damping you feel%s",
                     caps & XBOX_FFB_HW_DAMPER ? "" : " (made from the constant force here)");
        }
        if ((r = row_add(R_WHEEL, WR(WK_RUMBLE, 0), 1, "Rumble"))) {
            snprintf(r->value, sizeof r->value, "%d%%", f.rumble);
            snprintf(r->help, sizeof r->help, "The game's pad rumble on the wheel");
        }
        if ((r = row_add(R_WHEEL, WR(WK_INVERT, 0), 1, "Invert force"))) {
            snprintf(r->value, sizeof r->value, "%s", f.invert ? "On" : "Off");
            snprintf(r->help, sizeof r->help, "If Test left pulls right, turn this on");
        }
        if ((r = row_add(R_WHEEL, WR(WK_TEST, XBOX_FFB_TEST_LEFT), 1, "Test left")))
            snprintf(r->help, sizeof r->help, "A pulls the rim left for a second");
        if ((r = row_add(R_WHEEL, WR(WK_TEST, XBOX_FFB_TEST_RIGHT), 1, "Test right")))
            snprintf(r->help, sizeof r->help, "A pulls the rim right for a second");
        if ((r = row_add(R_WHEEL, WR(WK_TEST, XBOX_FFB_TEST_RUMBLE), 1, "Test rumble")))
            snprintf(r->help, sizeof r->help, "A shakes it for a second");
        /* No Force scope row until the scope draws (tasks 9.4, 9.6): a
         * switch that changes nothing on screen is worse than none. */
        xbox_FfbDescribe((uint32_t)player, desc, sizeof desc);
        info("Device", "%s", desc[0] ? desc : "-");
        if (xbox_FfbEmuHeld((uint32_t)player))
            info("Check", "the rim ran to the lock against its spring: try Invert force");
    }
}

static int wheel_row_steps(int ref)
{
    int k = WR_KIND(ref);
    return k != WK_CENTRE && k != WK_TEST;
}

static int clamp_i(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* The device's name in its table, as joy_name does for the Controls
 * page's device. */
static void wheel_name(void)
{
    const struct xbox_joy_info *in = joy_info(s_wheel_key);
    if (in)
        enhance_joy_set_name(s_wheel_key, in->name);
}

static void wheel_row_event(int ref, int dir, int ok, uint64_t now)
{
    const struct xbox_joy_config *c = enhance_joy_config();
    const struct xbox_joy_dev_cfg *d = joy_dev(s_wheel_key);
    const struct xbox_joy_info *in = joy_info(s_wheel_key);
    int k = WR_KIND(ref), axis = xbox_JoySteerAxis(d);
    struct xbox_ffb_cfg f = d->ffb;
    struct xbox_joy_bind b;
    struct xbox_joy_raw raw;

    if (!dir && !ok)
        return;
    if (!dir)
        dir = 1;
    switch (k) {
    case WK_DEVICE: {
        char keys[XBOX_JOY_MAX][XBOX_JOY_KEY_LEN];
        int n = wheel_keys(keys, XBOX_JOY_MAX), at = 0;
        for (int i = 0; i < n; i++)
            if (!strcmp(keys[i], s_wheel_key))
                at = i;
        if (n > 1)
            snprintf(s_wheel_key, sizeof s_wheel_key, "%s", keys[(at + dir + n) % n]);
        return;
    }
    case WK_DEGREES:
        enhance_joy_set_wheel(s_wheel_key, clamp_i(xbox_JoyDevDegrees(d) + 90 * dir,
                                                   XBOX_JOY_DEG_MIN, XBOX_JOY_DEG_MAX), -1);
        wheel_name();
        return;
    case WK_MODE:
        enhance_joy_set_wheel(s_wheel_key, -1, (d->steer_mode + dir + 3) % 3);
        wheel_name();
        return;
    case WK_LOCK: {
        int deg = xbox_JoyDevDegrees(d);
        float lock;
        if (axis < 0)
            return;
        lock = xbox_JoyLockDeg(c, d) + 10.0f * (float)dir;
        lock = lock < XBOX_JOY_LOCK_MIN ? XBOX_JOY_LOCK_MIN : lock > deg ? (float)deg : lock;
        b = d->src[axis];
        b.range = xbox_JoyRangeForLock(lock, deg, b.dead_zone);
        b.range_set = 1;
        enhance_joy_set_bind(s_wheel_key, axis, &b);
        wheel_name();
        return;
    }
    case WK_CENTRE:
        if (!ok || axis < 0)
            return;
        if (!in || !joy_peek(in->dev, &raw)) {
            status("Plug the wheel in to set its centre");
            return;
        }
        b = d->src[axis];
        b.centre = raw.axis[axis];
        enhance_joy_set_bind(s_wheel_key, axis, &b);
        wheel_name();
        status("Centre set at %d; Save keeps it", b.centre);
        return;
    case WK_TEST:
        if (ok) {
            xbox_FfbTest(WR_ARG(ref), s_wheel_key, now);
            status(f.on ? "Testing for a second" : "Force feedback is off for this wheel");
        }
        return;
    case WK_SCOPE:
        enhance_joy_set_ffb_scope(!enhance_joy_ffb_scope());
        return;
    case WK_FFB:      f.on = !f.on; break;
    case WK_INVERT:   f.invert = !f.invert; break;
    case WK_STRENGTH: f.strength = clamp_i(f.strength + 5 * dir, 0, 100); break;
    case WK_CENTRING: f.centring = clamp_i(f.centring + 5 * dir, 0, 100); break;
    case WK_SPRING:   f.spring = clamp_i(f.spring + 5 * dir, 0, 100); break;
    case WK_DAMPER:   f.damper = clamp_i(f.damper + 5 * dir, 0, 100); break;
    case WK_RUMBLE:   f.rumble = clamp_i(f.rumble + 5 * dir, 0, 100); break;
    default: return;
    }
    enhance_joy_set_ffb(s_wheel_key, &f);
    wheel_name();
}

/* X on Set centre: back to the raw zero. */
static void wheel_clear_row(int ref)
{
    const struct xbox_joy_dev_cfg *d = joy_dev(s_wheel_key);
    int axis = xbox_JoySteerAxis(d);
    struct xbox_joy_bind b;

    if (WR_KIND(ref) != WK_CENTRE || axis < 0)
        return;
    b = d->src[axis];
    b.centre = 0;
    enhance_joy_set_bind(s_wheel_key, axis, &b);
    status("Centre cleared; Save keeps it");
}

static void build_rows(void)
{
    char buf[VAL_MAX];
    /* The selection and the scroll are row indices, and a split About's
     * rows come and go with the size, the hints and the scale: the row
     * selected keeps its place by what it is (type, ref and label), or a
     * Size or F1 put the index on another row, and OK or Left/Right then
     * changed the wrong option. Only within one list: a page or sub-list
     * change sets its own selection. */
    int same = s_nrow > 0 && s_built_page == s_page && s_built_mod == s_mod_sub
            && s_built_sh == s_sh_sub && s_built_fb == s_fb_page
            && !strcmp(s_built_joy, s_joy_key) && s_built_tv == s_touch_view;
    int was = s_sel[s_page], split = same && rows_split(), id_type = 0, id_ref = 0;
    uint32_t id_found = 0;
    char id_label[sizeof s_row[0].label] = "";
    /* The Netplay page's found hosts sit above Play as and Start and come
     * and go with each 250 ms redraw: by index, the selection would slide
     * onto another host (a press joins it, restarting the game) or the
     * discovery toggle. */
    if (s_page == PAGE_NETPLAY)
        split = same;
    if (same && was >= 0 && was < s_nrow) {
        id_type = s_row[was].type;
        id_ref = s_row[was].ref;
        id_found = found_id(was);
        memcpy(id_label, s_row[was].label, sizeof id_label);
    } else {
        same = 0;
    }
    s_built_page = s_page;
    s_built_mod = s_mod_sub;
    s_built_sh = s_sh_sub;
    s_built_fb = s_fb_page;
    memcpy(s_built_joy, s_joy_key, sizeof s_built_joy);
    s_built_tv = s_touch_view;
    joy_listen_sync();
    s_nrow = 0;
    s_npara = 0;
    switch (s_page) {
    case PAGE_RENDER:
        slot_rows(PAGE_RENDER, -1);
        break;
    case PAGE_START:
        start_rows();
        break;
    case PAGE_WHEEL:
        wheel_rows();
        break;
    case PAGE_NETPLAY:
        net_rows();
        break;
    case PAGE_PACK: {
        unsigned n = nv2a_tex_pack_count();
        int pi = slot_find("textures.pack");
        const char *cur = pi >= 0 ? s_slot[pi].cur : "none";
        char said[160];
        if (pb_backend_is("cpu"))
            info("CPU path", "pack ignored");
        else if (pb_backend_is("gles"))
            info("GLES path", "pack ignored");
        slot_row("textures.pack");
        if (s_pack_more)
            info("More packs", "%d not shown", s_pack_more);
        if (!n) {
            char user[1024], exe[1024];
            if (strcmp(cur, "none") && nv2a_host_pack_status(said, sizeof said)
                && strcmp(said, "none"))
                info("Not loaded", "%s", said);
            else if (strcmp(cur, "none"))
                info("Not loaded", "see the log");
            /* Where the picker looks, so a player knows where a pack goes. */
            xbox_enhance_pack_dirs(user, exe, sizeof user);
            info_path("Packs folder", user);
            if (strcmp(user, exe))
                info_path("Also from", exe);
        } else {
            char path[1024];
            const char *base = cur;
            if (xbox_enhance_pack_path(pack_full(cur), path, sizeof path)) {
                const char *a = strrchr(path, '/'), *b = strrchr(path, '\\');
                base = a > b ? a + 1 : b ? b + 1 : path;
            }
            slot_row("textures.session");
            if (nv2a_tex_pack_kind_count(XRTP_KIND_ART))
                slot_row("textures.art");
            else
                info("Pack art", "none in this pack");
            if (nv2a_tex_pack_kind_count(XRTP_KIND_FONT))
                slot_row("textures.font");
            else
                info("Pack font", "none in this pack");
            if (nv2a_tex_pack_kind_count(XRTP_KIND_TEXT))
                slot_row("textures.text");
            else
                info("Pack text", "none in this pack");
            if (nv2a_tex_pack_kind_count(XRTP_KIND_WORLD))
                slot_row("textures.world");
            else
                info("Pack world", "none in this pack");
            if (nv2a_tex_pack_detile_count())
                slot_row("textures.detile");
            else
                info("Hide tile repeats", "no tiles marked in this pack");
            info("File", "%s", base);
            info("Version", "%u", nv2a_tex_pack_version());
            info("Entries", "%u (%u art, %u font, %u text, %u world)", n,
                 nv2a_tex_pack_kind_count(XRTP_KIND_ART), nv2a_tex_pack_kind_count(XRTP_KIND_FONT),
                 nv2a_tex_pack_kind_count(XRTP_KIND_TEXT),
                 nv2a_tex_pack_kind_count(XRTP_KIND_WORLD));
            if (nv2a_tex_pack_detile_count())
                info("Marked tiles", "%u", nv2a_tex_pack_detile_count());
            if (nv2a_tex_pack_recolour_count())
                info("Recolour entries", "%u", nv2a_tex_pack_recolour_count());
            info("Scale", "%ux, text %ux", nv2a_tex_pack_scale(), nv2a_tex_pack_text_scale());
            info("Block entries", "%u BC1, %u BC3", nv2a_tex_pack_bc1_count(),
                 nv2a_tex_pack_bc3_count());
            info("Hits", "%llu (%llu by level 0)", (unsigned long long)nv2a_tex_pack_hits(),
                 (unsigned long long)nv2a_tex_pack_top_hits());
        }
        info("Misses", "%llu", (unsigned long long)nv2a_tex_pack_miss_total());
        miss_rows(4);
        break;
    }
    case PAGE_SHADERS:
        slot_rows(PAGE_SHADERS, -1);
        shader_rows();
        break;
    case PAGE_AUDIO:
        slot_rows(PAGE_AUDIO, -1);
        break;
    case PAGE_GAME:
        slot_rows(PAGE_GAME, -1);
        if (!s_nrow)
            info("No game options", "");
        break;
    case PAGE_MODS:
        if (s_mod_sub >= 0) {
            detail_rows(s_mod_sub);
            break;
        }
        /* The title, as the detail header and the Controls groups show it;
         * the id is for config keys and logs (design: "The id stays"). */
        for (int m = 0; m < xbox_mod_count(); m++) {
            struct row *r;
            if (xbox_mod_hidden(m))
                continue;
            r = row_add(R_MOD, m, 1, mod_title(m));
            if (r)
                snprintf(r->value, sizeof r->value, "%s", xbox_mod_state_name(xbox_mod_state(m)));
            toggle_help(r, m);
        }
        if (!s_nrow)
            info("No mods in this build", "");
        break;
    case PAGE_STATS: {
        struct nv2a_stats_snap st;
        const char *pres = nv2a_overlay_presenter();
        slot_rows(PAGE_STATS, -1);
        nv2a_stats_read(&st, nv2a_ovl_now_ns());
        info("Frame rate", "%.1f fps", st.frames && st.ms_avg > 0 ? 1000.0f / st.ms_avg : 0.0f);
        info("Frame time", "%.1f ms (max %.1f)", st.ms_avg, st.ms_max);
        info("Pacing", "%s", xbox_PacingMode() == XBOX_PACING_SPIN ? "spin" : "sleep");
        info("Flips", "%.0f/s", s_rate[NV2A_STAT_FLIPS]);
        info("Presents", "%.0f/s", s_rate[NV2A_STAT_PRESENTS]);
        info("Draws", "%.0f/s", s_rate[NV2A_STAT_DRAWS]);
        info("Texture uploads", "%.0f/s", s_rate[NV2A_STAT_TEX_UPLOADS]);
        info("Render scale", "%ux", nv2a_host_render_scale());
        info("Presenter", "%s", pres ? pres : "none yet");
        break;
    }
    case PAGE_CONTROLS: {
        xbox_mouse_opts mo;
        const char *rk;
        if (s_touch_view) {
            touch_rows();
            break;
        }
        if (s_joy_key[0]) {
            joy_rows();
            break;
        }
        action_groups();
        header("Sticks");
        slot_row("input.pad_square_left");
        slot_row("input.pad_square_right");
        joy_group();
        /* Only where a finger can play them: a desktop with no touch
         * screen keeps the page it had. */
        if (xbox_TouchOffered()) {
            header("Touch");
            slot_row("touch.controls");
            slot_row("touch.opacity");
            slot_row("touch.scale");
            touch_group_rows();
        }
        /* Only where it can steer: a game that set tilt.axis, on a phone
         * or a tablet whose accelerometer answered (tilt-steering D7). */
        if (xbox_TiltOffered()) {
            header("Tilt steering");
            slot_row("tilt.enabled");
            slot_row("tilt.range");
            slot_row("tilt.dead_zone");
            slot_row("tilt.smoothing");
            slot_row("tilt.invert");
            slot_row("tilt.recentre");
            /* An accelerometer listed that would not open keeps the group,
             * so the switch the player turned on stays in sight. */
            info("Sensors", "%s", xbox_TiltSensorsFailed() ? "the accelerometer did not open"
                                  : xbox_TiltHasGyro()     ? "accelerometer + gyroscope"
                                                           : "accelerometer");
        }
        header("Mouse");
        slot_row("input.mouse_capture");
        xbox_InputMouseGetOpts(&mo);
        rk = mo.release_key ? xbox_InputCodeName(mo.release_key, 0) : NULL;
        info("Release key", "%s", rk ? rk : "none");
        info("Free keys", "none (3F)");
        if (xbox_InputMouseCaptured())
            info("State", "captured");
        else if (mo.capture == XBOX_MOUSE_CAPTURE_CLICK)
            info("State", "free: click to capture");
        else
            info("State", "free: %s", rk ? rk : "no release key");
        break;
    }
    case PAGE_DEBUG: {
        const struct nv2a_ovl_atlas *a = nv2a_overlay_atlas();
        const char *pres = nv2a_overlay_presenter();
        uint32_t extra = 0, held = 0;
        static const int k_extra[] = {
            INPUT_SRC_GUIDE, INPUT_SRC_MISC1, INPUT_SRC_TOUCHPAD, INPUT_SRC_PADDLE1,
            INPUT_SRC_PADDLE2, INPUT_SRC_PADDLE3, INPUT_SRC_PADDLE4
        };
        for (unsigned i = 0; i < sizeof k_extra / sizeof k_extra[0]; i++)
            if (s_extra_t[k_extra[i]] && s_now - s_extra_t[k_extra[i]] < 1000)
                extra |= 1u << k_extra[i];
        for (int p = 0; p < PORTS; p++)
            held |= s_held[p];
        info("Backend", "%s", backend_name());
        info("Presenter", "%s", pres ? pres : "none yet");
        info("Host options gen", "%u", nv2a_host_opts_gen());
        info("Texture uploads", "%.0f/s", s_rate[NV2A_STAT_TEX_UPLOADS]);
        info("Pack misses", "%llu", (unsigned long long)nv2a_tex_pack_miss_total());
        miss_rows(3);
        names_of(extra, buf, sizeof buf);
        info("Extra buttons (1 s)", "%s", buf);
        names_of(held, buf, sizeof buf);
        info("Held", "%s", buf);
        if (a)
            info("Atlas", "%ux%u", a->w, a->h);
        else
            info("Atlas", "none");
        info("Missing glyphs", "n/a (3E)");
        info("Window shot", "RECOMP_WINDOW_SHOT only");
        header("Trace channels (RECOMP_TRACE)");
#define TRACE_ROW_(id, tier, name, legacy, help) \
        if (RECOMP_ENV_TIER_IS_TRACE_##tier) \
            info(name, "%s", trace_value(recomp_env(RENV_##id)));
#define RECOMP_ENV_TIER_IS_TRACE_TRACE 1
#define RECOMP_ENV_TIER_IS_TRACE_CONFIG 0
#define RECOMP_ENV_TIER_IS_TRACE_DEBUG 0
        RECOMP_ENV_KEYS(TRACE_ROW_)
#undef TRACE_ROW_
        break;
    }
    case PAGE_SAVES:
        if (s_fb_page == PAGE_SAVES && files_view_rows())
            break;
        saves_rows();
        break;
    case PAGE_RECORDINGS:
        if (s_fb_page == PAGE_RECORDINGS && files_view_rows())
            break;
        padrec_rows();
        break;
    case PAGE_FILES: {
        /* Save lives in the footer (D9): this page is about the file. */
        const char *path = enhance_cfg_user_path();
        struct row *r;
        if (s_fb_page == PAGE_FILES && files_view_rows())
            break;
        info("Config file", "%s", path ? path : "off (RECOMP_CONFIG=none)");
        if (s_nrow)
            snprintf(s_row[s_nrow - 1].help, sizeof s_row[s_nrow - 1].help,
                     "Save (the footer, Y or F5) writes the changes here");
        r = row_add(R_RESET, -1, 1, "Reset to defaults");
        if (r) {
            snprintf(r->help, sizeof r->help,
                     "Every setting, binding and shader back to stock; Save keeps it");
        }
        /* The way back to the launch page once its own switch turned it off. */
        slot_row("prelaunch.show");
        files_rows();
        break;
    }
    default:
        break;
    }
    if (same && (split || rows_split()) && !row_is(was, id_type, id_ref, id_found, id_label)) {
        /* The row that was selected, the nearest if more than one is. */
        int best = -1;
        for (int i = 0; i < s_nrow; i++)
            if (row_is(i, id_type, id_ref, id_found, id_label)
                && (best < 0 || abs(i - was) < abs(best - was)))
                best = i;
        /* A selected host that left: the Host address row, whose press only
         * starts typing, rather than whatever row slid under the cursor (a
         * press there could join another host). */
        for (int i = 0; best < 0 && id_found && i < s_nrow; i++)
            if (s_row[i].type == R_NET && s_row[i].ref == NR_PEER)
                best = i;
        if (best >= 0) {
            s_sel[s_page] = best;
            s_scroll[s_page] += best - was;
            if (s_scroll[s_page] < 0)
                s_scroll[s_page] = 0;
        }
    }
    /* The selection on a selectable row, the first one when it is gone. */
    {
        int *sel = &s_sel[s_page];
        if (s_page == PAGE_SHADERS && s_sh_want) {
            s_sh_want = 0;
            for (int i = 0; i < s_nrow; i++)
                if (s_row[i].type == s_sh_want_type && s_row[i].ref == s_sh_want_ref) {
                    *sel = i;
                    break;
                }
        }
        if (*sel >= s_nrow)
            *sel = s_nrow - 1;
        if (*sel < 0)
            *sel = 0;
        if (s_nrow && !s_row[*sel].sel) {
            int i;
            for (i = 0; i < s_nrow && !s_row[i].sel; i++)
                ;
            *sel = i < s_nrow ? i : 0;
        }
    }
}

/* ---- Save and Reset ------------------------------------------------------- */

/* + MODS_MAX: a descriptor toggle saved on also drops a stale
 * mods."<id>" = false (enable_save). */
/* + 2 * REWRITES_MAX: each user-file alias the mods read is written once
 * under its current key, the alias removed (D4). */
#define REWRITES_MAX 64
/* + 2: the profile choice, present.profile and present.shader (D5). */
/* + CTL_PENDING_MAX: the mods' captured controls ([input.controls]). */
#define CTL_PENDING_MAX 64
/* + KEPT_MAX: an import's keys with no slot, written on Save as they were
 * read (D6). */
#define KEPT_MAX 64
/* + JOY_PENDING_MAX: the wheels' and joysticks' tables ([input.joy.*]). */
#define JOY_PENDING_MAX 256
#define PENDING_MAX (SLOTS_MAX + ENHANCE_ACTIONS_MAX + MODS_MAX + 2 * REWRITES_MAX \
                     + NV2A_PRESENT_OVERRIDES_MAX + 2 + CTL_PENDING_MAX + KEPT_MAX \
                     + JOY_PENDING_MAX)
static char s_pkey[PENDING_MAX][96];
static char s_pval[PENDING_MAX][VAL_MAX * 4];
static int s_pnull[PENDING_MAX];
/* The kept keys an applied import left pending: unsaved changes like any
 * other, so Exit without saving drops them and Save writes them. */
static char s_kkey[KEPT_MAX][96];
static char s_kval[KEPT_MAX][VAL_MAX * 4];
static int s_nkept;
static int s_rw_done;           /* the rewrites went out with a Save */
static int s_rw_staged;         /* renamed keys the last collect staged */
static int s_rw_from, s_rw_to;  /* where in the pending list they sit */

/* The stock of mod m's enable setting e: the defaults file's key, else
 * the descriptor's default. */
static double enable_stock(int m, int e, const char *key)
{
    const struct xbox_mod_setting *st = &xbox_mod_desc_of(m)->settings[e];
    const recomp_cfg *d = enhance_cfg_defaults();
    double dv = st->def;

    if (d && st->kind == XBOX_SET_ENUM && recomp_cfg_type_of(d, key) == RCFG_STRING) {
        for (int c = 0; st->choices[c]; c++)
            if (!strcmp(st->choices[c], recomp_cfg_string(d, key, "")))
                dv = c;
    } else if (d && st->kind == XBOX_SET_BOOL && recomp_cfg_type_of(d, key) == RCFG_BOOL) {
        dv = recomp_cfg_bool(d, key, 0);
    }
    return dv;
}

/* The value text of mod m's enable setting e at v, as the config holds
 * it: an enum's choice quoted, a bool true/false. */
static void enable_text(int m, int e, double v, char *out, size_t n)
{
    const struct xbox_mod_setting *st = &xbox_mod_desc_of(m)->settings[e];
    if (st->kind == XBOX_SET_ENUM)
        recomp_cfg_quote(st->choices[(int)v], out, n);
    else
        snprintf(out, n, "%s", v ? "true" : "false");
}

/* A descriptor mod's toggle saves its enable setting, never mods."<id>"
 * (D4): the value the setting now holds (an enum keeps the choice the
 * player had), NULL when that is the stock (the defaults file's, else the
 * descriptor's). Turning it on also removes mods."<id>" = false from the
 * user file, which would hold the mod off at the next start. A third-party
 * package's mods."<id>" is off until set (mod API v14), so its toggle
 * writes that key too: on writes true, off removes it (absence is off), or
 * writes false when the defaults file sets it true. Returns the entries
 * added at n. */
static int enable_save(const struct slot *s, int n)
{
    int m = s->mod, e = xbox_mod_enable_setting(m), k = 0;
    char stock[VAL_MAX * 4], sw[96];

    /* A forced enable setting (a third-party toggle's, which stays
     * switchable for mods."<id>") is not the player's to write. */
    if (!xbox_mod_setting_forced(m, (uint32_t)e)) {
        snprintf(s_pkey[n], sizeof s_pkey[n], "%s", s->key);
        enable_text(m, e, xbox_mod_setting_value(m, (uint32_t)e), s_pval[n], sizeof s_pval[n]);
        enable_text(m, e, enable_stock(m, e, s->key), stock, sizeof stock);
        s_pnull[n] = !strcmp(stock, s_pval[n]);
        k++;
    }
    snprintf(sw, sizeof sw, "mods.%s", xbox_mod_name(m));
    if (xbox_mod_third_party(m)) {
        const recomp_cfg *d = enhance_cfg_defaults();
        int on = on_text(s->cur);
        snprintf(s_pkey[n + k], sizeof s_pkey[n + k], "%s", sw);
        snprintf(s_pval[n + k], sizeof s_pval[n + k], "%s", on ? "true" : "false");
        s_pnull[n + k] = !on && !(d && recomp_cfg_bool(d, sw, 0));
        k++;
    } else if (on_text(s->cur) && enhance_cfg_source_of(sw) == ENHANCE_SRC_FILE
        && !enhance_cfg_bool(sw, 1)) {
        snprintf(s_pkey[n + k], sizeof s_pkey[n + k], "%s", sw);
        s_pnull[n + k] = 1;
        k++;
    }
    return k;
}

static int pending_has(int n, const char *key)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(s_pkey[i], key))
            return 1;
    return 0;
}

/* 1 when value is the literal of the stock of the mod setting named key:
 * writing it would leave a key the player never set ("no stray keys"). */
static int rewrite_is_stock(const char *key, const char *value)
{
    for (int m = 0; m < xbox_mod_count(); m++) {
        const struct xbox_mod_desc *d = xbox_mod_desc_of(m);
        for (uint32_t k = 0; d && k < d->n_settings; k++) {
            const char *full = xbox_mod_setting_key(m, k);
            char lit[VAL_MAX * 4];
            if (!full || strcmp(full, key) || d->settings[k].kind == XBOX_SET_LINK)
                continue;
            return xbox_mod_setting_literal(m, k, xbox_mod_setting_stock(m, k), lit, sizeof lit)
                   && !strcmp(lit, value);
        }
    }
    return 0;
}

/* The aliases a mod read from the user file (D4): any Save, even one with
 * nothing else, writes each value under its current key and removes the
 * old one, unless the player's change of that key already went in. A
 * value that is the stock is dropped rather than written. They are not
 * counted as unsaved changes: the file reads the same either way. */
static int rewrites(int n)
{
    const char *keys[REWRITES_MAX], *vals[REWRITES_MAX], *olds[REWRITES_MAX];
    int k = xbox_mod_pending_rewrites(keys, vals, olds, REWRITES_MAX);
    s_rw_staged = 0;
    for (int i = 0; i < k && i < REWRITES_MAX && n + 2 <= PENDING_MAX; i++) {
        int add = 0;
        if (!pending_has(n, keys[i]) && !rewrite_is_stock(keys[i], vals[i])) {
            snprintf(s_pkey[n], sizeof s_pkey[n], "%s", keys[i]);
            snprintf(s_pval[n], sizeof s_pval[n], "%s", vals[i]);
            s_pnull[n++] = 0;
            add = 1;
        }
        if (!pending_has(n, olds[i])) {
            snprintf(s_pkey[n], sizeof s_pkey[n], "%s", olds[i]);
            s_pnull[n++] = 1;
            add = 1;
        }
        s_rw_staged += add;
    }
    return n;
}

/* Bindings as the TOML array a Save writes. */
static void list_literal(bind_list l, int nl, char *out, size_t n)
{
    size_t at = (size_t)snprintf(out, n, "[");
    for (int k = 0; k < nl && at < n; k++) {
        char q[ENHANCE_ACTION_TEXT * 2 + 4];
        recomp_cfg_quote(l[k], q, sizeof q);
        at += (size_t)snprintf(out + at, n - at, "%s%s", k ? ", " : "", q);
    }
    if (at < n)
        snprintf(out + at, n - at, "]");
}

/* Mod m's control count (the captured ones answer xbox_mod_control_key). */
static uint32_t ctl_count(int m)
{
    const struct xbox_mod_desc *d = xbox_mod_desc_of(m);
    return d ? d->n_controls : 0;
}

static int ctl_dirty(int only)
{
    int n = 0;
    for (int m = 0; m < xbox_mod_count(); m++)
        for (uint32_t k = 0; (only < 0 || only == m) && k < ctl_count(m); k++)
            n += xbox_mod_control_dirty(m, k);
    return n;
}

/* enhance_joy_pending's keys into the pending arrays. */
struct joy_emit_ctx {
    int *n;
    int max;
};

static void joy_emit(const char *key, const char *value, void *ud)
{
    struct joy_emit_ctx *c = ud;
    int i = *c->n;
    if (i >= c->max || i >= PENDING_MAX)
        return;
    snprintf(s_pkey[i], sizeof s_pkey[i], "%s", key);
    snprintf(s_pval[i], sizeof s_pval[i], "%s", value ? value : "");
    s_pnull[i] = !value;
    (*c->n)++;
}

static int collect(void)
{
    int n = 0;
    for (int i = 0; i < s_nslot; i++) {
        struct slot *s = &s_slot[i];
        char stock[VAL_MAX];
        if (!slot_saveable(s) || !slot_unsaved(s))
            continue;
        if (s->toggle && xbox_mod_enable_setting(s->mod) >= 0) {
            n += enable_save(s, n);
            continue;
        }
        snprintf(s_pkey[n], sizeof s_pkey[n], "%s", s->key);
        s_pnull[n] = slot_stock(s, stock, sizeof stock) && vals_same(s->it, stock, s->cur);
        if (s->dset >= 0) {
            /* The literal the toolkit writes for the setting's kind: a
             * float keeps its point ("1.0"), an enum is quoted. */
            const struct xbox_mod_setting *st = &xbox_mod_desc_of(s->mod)->settings[s->dset];
            xbox_mod_setting_literal(s->mod, (uint32_t)s->dset, dset_parse(st, s->cur), s_pval[n],
                                     sizeof s_pval[n]);
        } else if (s->it->kind == ENHANCE_ITEM_CHOICE && !(s->it->flags & ENHANCE_ITEM_NUMERIC))
            recomp_cfg_quote(s->cur, s_pval[n], sizeof s_pval[n]);
        else
            snprintf(s_pval[n], sizeof s_pval[n], "%s", s->cur);
        n++;
    }
    for (int id = 0; id < enhance_action_count() && id < ENHANCE_ACTIONS_MAX; id++) {
        bind_list cur, stock;
        int nc, ns;
        if (!binds_dirty(id))
            continue;
        nc = enhance_action_bindings(id, cur, ENHANCE_ACTION_BINDS);
        ns = action_stock(id, stock);
        snprintf(s_pkey[n], sizeof s_pkey[n], "input.actions.%s", enhance_action_name(id));
        s_pnull[n] = lists_equal(cur, nc, stock, ns);
        list_literal(cur, nc, s_pval[n], sizeof s_pval[n]);
        n++;
    }
    /* A captured control back at its stock removes its key, as an action
     * does. */
    for (int m = 0, c = 0; m < xbox_mod_count(); m++)
        for (uint32_t k = 0; k < ctl_count(m) && c < CTL_PENDING_MAX; k++) {
            bind_list cur;
            int nc;
            if (!xbox_mod_control_dirty(m, k))
                continue;
            nc = xbox_mod_control_bindings(m, k, cur, ENHANCE_ACTION_BINDS, NULL);
            snprintf(s_pkey[n], sizeof s_pkey[n], "%s", xbox_mod_control_key(m, k));
            s_pnull[n] = xbox_mod_control_is_stock(m, k);
            list_literal(cur, nc, s_pval[n], sizeof s_pval[n]);
            n++;
            c++;
        }
    /* The wheels' and joysticks' tables, differences from the defaults
     * file only. */
    {
        struct joy_emit_ctx ctx = { &n, n + JOY_PENDING_MAX };
        enhance_joy_pending(joy_emit, &ctx);
    }
    /* The shader parameters that moved: a removed override deletes its
     * key, so the file holds differences from the preset only. */
    for (int i = 0;; i++) {
        char key[64], name[64];
        float v;
        int has, dirty, w;
        if (!nv2a_present_chain_override_at(i, key, sizeof key, name, sizeof name, &v, &has,
                                            &dirty))
            break;
        if (!dirty || n >= PENDING_MAX)
            continue;
        w = snprintf(s_pkey[n], sizeof s_pkey[n], SHADER_PARAMS "%s.%s", key, name);
        if (w < 0 || (size_t)w >= sizeof s_pkey[n]) {
            fprintf(stderr, LOGP "menu: " SHADER_PARAMS "%s.%s is too long to save\n", key,
                    name);
            continue;
        }
        float_literal(v, s_pval[n], sizeof s_pval[n]);
        s_pnull[n++] = !has;
    }
    {
        const char *ck[2], *cv[2];
        int k = shader_edit_config(ck, cv, 2);
        for (int i = 0; i < k && n < PENDING_MAX; i++, n++) {
            snprintf(s_pkey[n], sizeof s_pkey[n], "%s", ck[i]);
            snprintf(s_pval[n], sizeof s_pval[n], "%s", cv[i] ? cv[i] : "");
            s_pnull[n] = !cv[i];
        }
    }
    s_rw_staged = 0;
    s_rw_from = n;
    if (!s_rw_done)
        n = rewrites(n);
    s_rw_to = n;
    /* Last, so a key the player also changed in the menu after the import
     * is written as the menu has it. */
    for (int i = 0; i < s_nkept && n < PENDING_MAX; i++) {
        if (pending_has(n, s_kkey[i]))
            continue;
        snprintf(s_pkey[n], sizeof s_pkey[n], "%s", s_kkey[i]);
        snprintf(s_pval[n], sizeof s_pval[n], "%s", s_kval[i]);
        s_pnull[n++] = 0;
    }
    return n;
}

int enhance_menu_pending(const char **keys, const char **values, int max)
{
    int n = collect();
    for (int i = 0; i < n && i < max; i++) {
        keys[i] = s_pkey[i];
        values[i] = s_pnull[i] ? NULL : s_pval[i];
    }
    return n;
}

int enhance_menu_unsaved(void)
{
    int n = 0;
    for (int i = 0; i < s_nslot; i++)
        if (slot_saveable(&s_slot[i]) && slot_unsaved(&s_slot[i]))
            n++;
    for (int id = 0; id < ENHANCE_ACTIONS_MAX; id++)
        n += binds_dirty(id);
    return n + ctl_dirty(-1) + nv2a_present_chain_overrides_dirty() + shader_edit_unsaved()
         + s_nkept + enhance_joy_dirty(NULL);
}

/* Every missing directory above `path`, outermost first: a user config
 * path can sit several levels under a folder that does not exist yet.
 * Errors are left to the write that follows, which names the path. */
static void mkdir_parent(const char *path)
{
    char dir[1024];
    size_t n;
    snprintf(dir, sizeof dir, "%s", path);
    n = strlen(dir);
    for (size_t i = 1; i < n; i++) {
        int sep = dir[i] == '/';
#ifdef _WIN32
        sep = sep || dir[i] == '\\';
        if (i == 2 && dir[1] == ':')
            continue;   /* "C:\" is no directory to make */
#endif
        if (!sep || dir[i - 1] == '/' || dir[i - 1] == '\\')
            continue;
        dir[i] = 0;
#ifdef _WIN32
        _mkdir(dir);
#else
        mkdir(dir, 0755);
#endif
        dir[i] = path[i];
    }
}

/* 0 when everything is on disk (or there was nothing to write), -1 when
 * it is not: the status says why, and the unsaved-changes dialog keeps
 * itself open over a failure. */
static int save(void)
{
    const char *path = enhance_cfg_user_path();
    const char *keys[sizeof s_pkey / sizeof s_pkey[0]];
    const char *vals[sizeof s_pkey / sizeof s_pkey[0]];
    /* A refusal names the config path once, then each key left out with
     * its table and advice (~120 bytes a key): room for a full macOS
     * path and several keys in the log line. */
    char err[2048];
    /* The status counts what the player changed; the renamed keys D4
     * writes along are named apart, since the player made none of them. */
    int edits = enhance_menu_unsaved(), n, rc, renamed, wrote;
    if (!path) {
        status("Save is off (RECOMP_CONFIG=none)");
        return -1;
    }
    /* The profiles first: the config may name one that has no file yet. */
    wrote = shader_edit_save(err, sizeof err);
    if (wrote < 0) {
        status("Save failed: %s", err);
        fprintf(stderr, LOGP "menu: saving a shader profile failed: %s\n", err);
        return -1;
    }
    n = enhance_menu_pending(keys, vals, (int)(sizeof keys / sizeof keys[0]));
    if (!n) {
        /* A device edited back to what the files hold writes nothing. */
        enhance_joy_saved();
        if (wrote)
            status("Saved %d change%s", edits, edits == 1 ? "" : "s");
        else
            status("Nothing to save");
        return 0;
    }
    renamed = s_rw_staged;
    mkdir_parent(path);
    rc = enhance_cfg_patch(path, keys, vals, (size_t)n, err, sizeof err);
    if (rc < 0) {
        status("Save failed: %s", err);
        fprintf(stderr, LOGP "menu: save to %s failed: %s\n", path, err);
        return -1;
    }
    /* Keys left out for a [table] in the file (rc > 0) are named in the
     * log; the player fixes the file, so they are not kept pending to
     * fail again. */
    for (int i = 0; i < s_nslot; i++)
        memcpy(s_slot[i].base, s_slot[i].cur, sizeof s_slot[i].base);
    for (int id = 0; id < enhance_action_count() && id < ENHANCE_ACTIONS_MAX; id++)
        abase_take(id);
    for (int m = 0; m < xbox_mod_count(); m++)
        for (uint32_t k = 0; k < ctl_count(m); k++)
            xbox_mod_control_mark_saved(m, k);
    nv2a_present_chain_overrides_saved();
    shader_edit_config_saved();
    enhance_joy_saved();
    s_rw_done = 1;
    s_nkept = 0;
    if (rc > 0) {
        s_pl_saved |= s_prelaunch;
        fprintf(stderr, LOGP "menu: saved to %s, %d key%s left out: %s\n", path, rc,
                rc == 1 ? "" : "s", err);
        /* The status line is short: the count, and the log has the rest. */
        status("Saved; %d key%s left out, a [table] in the file holds %s (see the log)", rc,
               rc == 1 ? "" : "s", rc == 1 ? "it" : "them");
        return 0;
    }
    s_pl_saved |= s_prelaunch;
    fprintf(stderr, LOGP "menu: saved %d key%s to %s\n", n, n == 1 ? "" : "s", path);
    if (renamed && edits)
        status("Saved %d change%s, %d renamed key%s", edits, edits == 1 ? "" : "s", renamed,
               renamed == 1 ? "" : "s");
    else if (renamed)
        status("Saved %d renamed key%s", renamed, renamed == 1 ? "" : "s");
    else
        status("Saved %d change%s", edits, edits == 1 ? "" : "s");
    return 0;
}

/* The launch page's Start game: Save, and the boot goes on whatever the
 * Save says. 0 saved, -1 not (the status, a toast and the log name why). */
static int pl_start_game(void)
{
    int rc = save();
    /* Only a kept Start game marks the first launch done: a failed save
     * (a shader profile, the folder) must not write prelaunch.seen
     * without the switch it goes with. The game starts either way. */
    s_pl_started = rc >= 0;
    if (rc < 0) {
        fprintf(stderr, LOGP "menu: Start game: the settings were not saved; the game starts\n");
        nv2a_overlay_toast("Settings not saved (see the log); the game starts");
    }
    return rc;
}

static const char *const k_menu_size[] = {"compact", "expanded", NULL};

/* D2: the size is the player's layout, not a setting to review, so it is
 * written at once, alone: the unsaved changes stay pending for Save. With
 * RECOMP_CONFIG=none it holds for the session. */
static void layout_key_write(const char *key, const char *value, const char *what)
{
    const char *path = enhance_cfg_user_path();
    char q[32], err[512];
    const char *val = q;
    s_need_draw = 1;
    if (!path)
        return;
    recomp_cfg_quote(value, q, sizeof q);
    mkdir_parent(path);
    if (enhance_cfg_patch(path, &key, &val, 1, err, sizeof err) != 0) {
        fprintf(stderr, LOGP "menu: keeping %s in %s failed: %s\n", key, path, err);
        status("%s not kept: %s", what, err);
    }
}

static void size_toggle(void)
{
    s_pl_size = -1;     /* the player's pick stays after the launch page */
    s_size = s_size == MENU_SIZE_EXPANDED ? MENU_SIZE_COMPACT : MENU_SIZE_EXPANDED;
    layout_key_write("overlay.menu_size", k_menu_size[s_size], "Size");
}

/* D5: the header's ?, L3 and F1 cycle the detail pane, inline hints and
 * none, written at once and alone, as the size is. The value read also
 * takes tooltip, the pane's name before it replaced the card that covered
 * the rows, so an old config keeps its choice. */
static const char *const k_menu_hints[] = {"detail", "inline", "off", NULL};
static const char *const k_menu_hints_read[] = {"detail", "inline", "off", "tooltip", NULL};

static int hints_read(void)
{
    int i = enhance_cfg_choice("overlay.menu_hints", k_menu_hints_read, MENU_HINTS_DETAIL);
    return i == 3 ? MENU_HINTS_DETAIL : i;
}

static void hints_toggle(void)
{
    s_hints = s_hints == MENU_HINTS_DETAIL ? MENU_HINTS_INLINE
            : s_hints == MENU_HINTS_INLINE ? MENU_HINTS_OFF : MENU_HINTS_DETAIL;
    layout_key_write("overlay.menu_hints", k_menu_hints[s_hints], "Hints");
}

/* Stage the stock of every slot and action (m -1), or of mod m's own
 * settings and actions but its Enabled row: Reset this mod keeps the mod
 * as it is and puts its options back. slots 0 leaves the settings, for
 * "Reset <mod> controls". */
static void reset_parts(int m, int slots)
{
    for (int i = 0; i < s_nslot && slots; i++) {
        struct slot *s = &s_slot[i];
        char stock[VAL_MAX];
        if (m >= 0 && (s->mod != m || s->toggle))
            continue;
        /* An unavailable row (s->off) keeps its value, as a change to it is
         * refused. */
        if (s->env || s->off || s->it->kind == ENHANCE_ITEM_INFO
            || s->it->kind == ENHANCE_ITEM_ACTION || !slot_stock(s, stock, sizeof stock)
            || vals_same(s->it, stock, s->cur))
            continue;
        slot_set(s, stock);
    }
    for (int id = 0; id < enhance_action_count() && id < ENHANCE_ACTIONS_MAX; id++) {
        bind_list cur, stock;
        int nc, ns;
        if (!enhance_action_name(id) || (m >= 0 && enhance_action_mod(id) != m))
            continue;
        nc = enhance_action_bindings(id, cur, ENHANCE_ACTION_BINDS);
        ns = action_stock(id, stock);
        if (!lists_equal(cur, nc, stock, ns))
            action_set(id, stock, ns);
    }
    for (int g = 0; g < xbox_mod_count(); g++)
        for (uint32_t k = 0; (m < 0 || g == m) && k < ctl_count(g); k++) {
            bind_list stock;
            const char *t[ENHANCE_ACTION_BINDS];
            int ns;
            if (xbox_mod_control_forced(g, k) || xbox_mod_control_is_stock(g, k))
                continue;
            ns = xbox_mod_control_stock(g, k, stock, ENHANCE_ACTION_BINDS);
            for (int b = 0; b < ns; b++)
                t[b] = stock[b];
            xbox_mod_control_set_bindings(g, k, t, ns);
        }
}

static void reset_scope(int m)
{
    reset_parts(m, 1);
}

static void reset_all(void)
{
    reset_scope(-1);
    nv2a_present_chain_params_reset(NULL);
    /* The picker to Off; the profile files stay (D5). */
    shader_edit_reset_defaults();
    sh_reset_state();
    enhance_joy_reset_all();
    s_nkept = 0;
    status("Reset to defaults; Save keeps it");
}

/* ---- Files: the browser, import and export (D6) ------------------------- */

/* The page's sub-views: the main list, the browser for a job, an export's
 * "Replace <name>?", and an import's preview. */
enum { FBV_OFF, FBV_BROWSE, FBV_ASK, FBV_PREVIEW };
enum { FBJ_IMPORT, FBJ_EXPORT_CFG, FBJ_EXPORT_SHADER, FBJ_SAVES_EXPORT, FBJ_SAVES_IMPORT,
       FBJ_PADREC_IMPORT, FBJ_PADREC_EXPORT, FBJ_PADREC_REPORT };
#define FILES_LIST_MAX 160      /* bytes of a preview's key list */
#define IMP_BAD_MAX 32

static struct file_browser s_fb;
static int s_fb_ready;          /* s_fb was fb_init'ed */
static int s_fb_view, s_fb_job;
static struct fb_export s_fbx;

/* An import between the pick and Apply. Nothing is changed before Apply:
 * the plan holds the parsed file and what Apply would do, so a file that
 * does not parse, or is refused, leaves every setting as it was. */
static struct {
    int profile;                /* a shader profile, else a config */
    char file[FB_ENTRY_NAME_MAX];
    recomp_cfg *cfg;            /* a config's keys */
    char *text;                 /* a profile's bytes, written at Apply */
    size_t len;
    char pname[SHADER_PROFILE_NAME_MAX + 1];
    char stem[SHADER_PROFILE_NAME_MAX + 1];
    int nstages;
    int changes, nkeep, nnew, nenv, nbad, menu_off;
    recomp_cfg *disk;           /* the user file as it is on disk now */
    char *disk_text;
    char kkey[KEPT_MAX][96];
    char kval[KEPT_MAX][VAL_MAX * 4];
    char env[FILES_LIST_MAX];
    char bad[IMP_BAD_MAX][96];
} s_imp;

static void imp_drop(void)
{
    recomp_cfg_free(s_imp.cfg);
    recomp_cfg_free(s_imp.disk);
    free(s_imp.text);
    free(s_imp.disk_text);
    memset(&s_imp, 0, sizeof s_imp);
}

/* ---- the Saves page (openspec overlay-saves) ----
 *
 * The title's two save trees (UDATA/<tid>, TDATA/<tid>) as one zip, out
 * and back in. The zip work is saves_zip.c and saves_store.c; this half
 * holds the rows, the busy check and the backup. */

/* kernel.h's side, declared here as kernel_pacing.h's are: the menu takes
 * no kernel header. */
uint32_t xbox_path_title_id(void);
const char *xbox_path_title_name(void);
int xbox_path_save_root(int tdata, char *out, size_t n);
int xbox_saves_busy(void);
unsigned xbox_saves_gen(void);
const char *xbox_saves_keys_id(void);

#ifndef XBR_TOOLKIT_VERSION
#define XBR_TOOLKIT_VERSION ""
#endif
#define SAVES_BUSY "The game is saving; try again in a moment"

static struct saves_info s_saves;   /* the live saves, read lazily */
static int s_saves_read;            /* 0 unread, 1 read, -1 failed */
static int s_saves_quit;            /* imported, and no window took the quit */

/* An import between the pick and "Import and quit". Nothing changes
 * before it: the archive is checked whole at the pick. Under a keys
 * mismatch a is the re-signed archive (saves_sign.h) and read the zip as
 * read; a's entries point into zip or blob. */
static struct {
    char file[FB_ENTRY_NAME_MAX];
    char *zip;                      /* the file; s_simp.a points into it */
    struct sz_archive a, read;
    unsigned char *blob;            /* the re-signed files' bytes */
    struct saves_manifest m;
    int trees;
    int keys_differ;
    struct saves_resign_report rep;
    struct saves_info info;
} s_simp;

/* A bug report between the pick and Import (pad-recording-ui R6): its
 * manifest; s_simp holds the archive and, under a keys mismatch, the
 * re-signed saves, which Import then hands to the saves preview. */
static struct {
    int on;
    struct report_manifest m;
} s_rimp;
static void report_preview_rows(void);
static void report_import_apply(void);
static void report_pick(int i);

static void simp_drop(void)
{
    memset(&s_rimp, 0, sizeof s_rimp);
    sz_archive_free(&s_simp.a);
    sz_archive_free(&s_simp.read);
    free(s_simp.blob);
    free(s_simp.zip);
    memset(&s_simp, 0, sizeof s_simp);
}

/* saves-signing.toml beside the exe (or in a macOS bundle's Resources),
 * which the CLI writes from game.toml [saves]. Never from a zip. A missing
 * or refused file gives no recipes: every signed save is then skipped
 * under a keys mismatch, and the log says why once. */
static void saves_signing_load(struct saves_signing *sg)
{
    static int said;
    char path[FB_PATH_MAX], err[256];
    char *text = NULL;
    size_t len = 0;
    int rc;
    memset(sg, 0, sizeof *sg);
    snprintf(path, sizeof path, "%s/" SAVES_SIGN_FILE, recomp_exe_dir());
    rc = fb_read_file(path, SAVES_SIGN_FILE_MAX, &text, &len);
#ifdef __APPLE__
    if (rc != FB_OK) {
        snprintf(path, sizeof path, "%s/../Resources/" SAVES_SIGN_FILE, recomp_exe_dir());
        rc = fb_read_file(path, SAVES_SIGN_FILE_MAX, &text, &len);
    }
#endif
    if (rc != FB_OK) {
        if (!said++)
            fprintf(stderr, LOGP "menu: no " SAVES_SIGN_FILE " beside the exe: saves made "
                    "under other console keys are skipped\n");
        return;
    }
    if (saves_signing_parse(text, len, sg, err, sizeof err)) {
        if (!said++)
            fprintf(stderr, LOGP "menu: %s refused (%s): saves made under other console keys "
                    "are skipped\n", path, err);
    } else if (sg->mode == SAVES_SIGNING_UNKNOWN && !said++) {
        fprintf(stderr, LOGP "menu: %s names no signing: saves made under other console "
                "keys are skipped\n", path);
    }
    free(text);
}

static int saves_paths(struct saves_paths *p)
{
    memset(p, 0, sizeof *p);
    p->tid = xbox_path_title_id();
    return p->tid && xbox_path_save_root(0, p->root[0], sizeof p->root[0])
        && xbox_path_save_root(1, p->root[1], sizeof p->root[1]);
}

static void saves_refresh(void)
{
    struct saves_paths p;
    memset(&s_saves, 0, sizeof s_saves);
    s_saves_read = saves_paths(&p) && saves_scan(&p, &s_saves) == 0 ? 1 : -1;
}

/* The export names' kind: "<title slug>-saves" ("blinx-2-saves"), or
 * "saves-<tid>" for a title with no ASCII name. */
static void saves_kind(const char *what, char *out, size_t n)
{
    char slug[33];
    if (shader_profile_slug(xbox_path_title_name(), slug, sizeof slug))
        snprintf(out, n, "%s-%s", slug, what);
    else
        snprintf(out, n, "%s-%08x", what, (unsigned)xbox_path_title_id());
}

static void saves_base(struct saves_manifest *m)
{
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    memset(m, 0, sizeof *m);
    m->format = SAVES_FORMAT;
    snprintf(m->kind, sizeof m->kind, "saves");
    m->title_id = xbox_path_title_id();
    {
        /* Cut at a character, not inside one: the manifest is UTF-8. */
        const char *name = xbox_path_title_name();
        size_t l = strlen(name);
        if (l >= sizeof m->title) {
            l = sizeof m->title - 1;
            while (l && ((unsigned char)name[l] & 0xC0) == 0x80)
                l--;
        }
        memcpy(m->title, name, l);
        m->title[l] = 0;
    }
    strftime(m->created, sizeof m->created, "%Y-%m-%dT%H:%M:%SZ", &tm);
    snprintf(m->keys, sizeof m->keys, "%s", xbox_saves_keys_id());
    snprintf(m->toolkit, sizeof m->toolkit, "xboxrecomp %s", XBR_TOOLKIT_VERSION);
}

static void saves_date_text(int64_t when, char *out, size_t n)
{
    time_t t = (time_t)when;
    struct tm tm;
    if (when <= 0) {
        snprintf(out, n, "-");
        return;
    }
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    strftime(out, n, "%Y-%m-%d %H:%M", &tm);
}

static void files_size_text(uint64_t b, char *out, size_t n);

/* One save as a row: its name, then size and date. */
static void saves_item_row(const struct saves_item *it)
{
    char size[24], date[32];
    struct row *r;
    files_size_text(it->bytes, size, sizeof size);
    saves_date_text(it->mtime, date, sizeof date);
    r = row_add(R_INFO, -1, 0, it->name);
    if (r) {
        snprintf(r->value, sizeof r->value, "%s \xC2\xB7 %s", size, date);
        snprintf(r->help, sizeof r->help, "UDATA folder %s", it->id);
    }
}

static void saves_list_rows(const struct saves_info *in)
{
    for (int i = 0; i < in->n; i++)
        saves_item_row(&in->item[i]);
    if (in->saves > in->n)
        info("And more", "%d", in->saves - in->n);
}

/* Busy, or touched since *ctx was read: the copy or the backup may be
 * torn. */
static int saves_busy_cb(void *ctx)
{
    return xbox_saves_busy() || xbox_saves_gen() != *(const unsigned *)ctx;
}

/* ---- Recordings' import and export (pad-recording-ui R5) -----------------
 * The browser is the Files page's, run from the Recordings page. An
 * import is checked at the pick (pad_file_check) and copied in only at
 * Import, so a refused file leaves the folder as it was. */

/* The recording whose page is open ("" for the list), its header and
 * counts as Info shows them, and the delete's confirm. */
static char s_pr_sub[sizeof ((struct enhance_padrec_file *)0)->name];
static PadFileInfo *s_pr_info;
static int s_pr_info_rc;
static char s_pr_info_why[96];
static int s_pr_del, s_pr_back_sel;
/* The open recording's !<action> names, for Info. */
static char s_pr_info_acts[256];

static struct {
    char file[FB_ENTRY_NAME_MAX];
    char *text;
    size_t len;
    PadFileInfo *info;
} s_pimp;

static void padrec_relist(void);

static void pimp_drop(void)
{
    free(s_pimp.text);
    free(s_pimp.info);
    memset(&s_pimp, 0, sizeof s_pimp);
}

static int files_job_import(void)
{
    return s_fb_job == FBJ_IMPORT || s_fb_job == FBJ_SAVES_IMPORT
           || s_fb_job == FBJ_PADREC_IMPORT;
}

/* A recording's Info rows: its header (R5) and what it holds. */
static void padrec_info_rows(const PadFileInfo *in)
{
    static const char *const k_keys[][2] = {
        { "start_point", "Start point" }, { "clock", "Clock" }, { "toolkit", "Toolkit" },
        { "game_build", "Game build" }, { "created", "Created" }, { "host_os", "Made on" },
        { "notes", "Notes" }, { "kind", "Kind" }, { "setup", "After setup" },
        { "requires", "Requires" },
    };
    const PadHeader *h = &in->h;
    const char *title = pad_header_get(h, "title"), *tid = pad_header_get(h, "title_id");
    const char *v;
    long long len = pad_header_get_int(h, "length", -1);

    if (!title || !*title)
        title = pad_header_get(h, "game");
    if (title && *title)
        info("Game", "%s%s%s%s", title, tid ? " (" : "", tid ? tid : "", tid ? ")" : "");
    else if (tid)
        info("Game", "%s", tid);
    if (tid && xbox_path_title_id() && strtoul(tid, NULL, 16) != xbox_path_title_id()) {
        struct row *r = row_add(R_INFO, -1, 0, "Another game");
        if (r) {
            snprintf(r->value, sizeof r->value, "it does not play here");
            r->tint = TINT_WARN;
        }
    }
    /* origin boot: an env record, counted from the start of a run. */
    info("Origin", "%s", !strcmp(pad_header_origin(h), "session")
                             ? "recorded in the game"
                             : "from boot (RECOMP_PAD_SCRIPT)");
    for (size_t i = 0; i < sizeof k_keys / sizeof k_keys[0]; i++)
        if ((v = pad_header_get(h, k_keys[i][0])) && *v)
            info(k_keys[i][1], "%s", v);
    if (len >= 0) {
        v = pad_header_get(h, "clock");
        info("Length", "%lld %s", len,
             v && !strcmp(v, "flip") ? "flips" : v && !strcmp(v, "poll") ? "polls" : "ms");
    }
    info("Steps", "%d", in->steps);
    if (in->anchors)
        info("Anchors", "%d", in->anchors);
}

static void padrec_preview_rows(void)
{
    struct row *r;
    header("Import a recording");
    info("File", "%s", s_pimp.file);
    padrec_info_rows(s_pimp.info);
    r = row_add(R_FBPREV, 0, 1, "Import");
    if (r)
        snprintf(r->help, sizeof r->help,
                 "Copies it into the recordings folder; nothing is replaced");
    r = row_add(R_FBPREV, 1, 1, "Cancel");
    if (r)
        snprintf(r->help, sizeof r->help, "Nothing changes");
}

/* A .pad picked to import: refused with the reason, or its preview. */
static void padrec_pick(int i)
{
    const struct fb_entry *e = &s_fb.entries[i];
    char why[160];
    int rc;
    pimp_drop();
    /* The 4 MB cap, from the size before a byte is read (R5). */
    rc = fb_import_entry(&s_fb, i, (size_t)PAD_FILE_MAX, &s_pimp.text, &s_pimp.len);
    if (rc == FB_E_TOO_BIG) {
        status("%s is over %ld MB: not imported", e->name, PAD_FILE_MAX >> 20);
        pimp_drop();
        return;
    }
    if (rc != FB_OK) {
        status("%s cannot be read", e->name);
        pimp_drop();
        return;
    }
    if (!(s_pimp.info = malloc(sizeof *s_pimp.info))) {
        status("Not imported: out of memory");
        pimp_drop();
        return;
    }
    if (enhance_padrec_check(s_pimp.text, s_pimp.len, s_pimp.info, why, sizeof why) < 0) {
        fprintf(stderr, LOGP "menu: recording import of %s refused: %s\n", e->name, why);
        status("Not imported: %s", why);
        pimp_drop();
        return;
    }
    snprintf(s_pimp.file, sizeof s_pimp.file, "%s", e->name);
    s_fb_view = FBV_PREVIEW;
    s_sel[s_fb_page] = 0;
    s_scroll[s_fb_page] = 0;
}

static void files_close(void);

static void padrec_import_apply(void)
{
    char name[FB_ENTRY_NAME_MAX], why[160];
    if (enhance_padrec_import(s_pimp.file, s_pimp.text, s_pimp.len, name, sizeof name, why,
                              sizeof why) < 0) {
        status("Import failed: %s", why);
        s_fb_view = FBV_BROWSE;
        pimp_drop();
        return;
    }
    fprintf(stderr, LOGP "menu: imported recording %s as %s\n", s_pimp.file, name);
    status("Imported as %s", name);
    /* Back on the list, where the new file is. */
    files_close();
    padrec_relist();
}

static void files_close(void)
{
    if (s_fb_view != FBV_OFF && s_name_on && s_name_for == NAME_EXPORT)
        name_end();
    s_fb_view = FBV_OFF;
    imp_drop();
    simp_drop();
    pimp_drop();
    s_saves_read = 0;
    if (s_fb_ready)
        fb_free(&s_fb);
    s_fb_ready = 0;
}

/* The user folder the roots and the exports hang off; 0 under
 * RECOMP_CONFIG=none, where import and export are off. */
static int files_user_dir(char *out, size_t n)
{
    return enhance_cfg_user_dir(out, n) && out[0];
}

/* Game Mode has no file manager to show a folder in. */
static int files_desktop(void)
{
    return !recomp_env_on(RENV_HOST_GAMESCOPE);
}

/* The active entry when it is a saved profile, the only shader state with
 * a TOML of its own (a bundled preset or a path is a config key). */
static const struct shader_edit_entry *files_profile(void)
{
    const struct shader_edit_entry *e;
    shader_edit_refresh();
    e = shader_edit_entry(shader_edit_active());
    return e && e->kind == SHADER_EDIT_USER && e->file[0] ? e : NULL;
}

static void files_list_add(char *list, size_t n, const char *key)
{
    size_t len = strlen(list);
    if (len + strlen(key) + 3 < n)
        snprintf(list + len, n - len, "%s%s", len ? ", " : "", key);
    else if (len + 5 < n && strcmp(list + len - 3, "..."))
        snprintf(list + len, n - len, ", ...");
}

static void imp_bad(const char *key, const char *why)
{
    fprintf(stderr, LOGP "menu: import %s: %s %s\n", s_imp.file, key, why);
    if (s_imp.nbad < IMP_BAD_MAX)
        snprintf(s_imp.bad[s_imp.nbad], sizeof s_imp.bad[0], "%s", key);
    s_imp.nbad++;
}

/* The file's value of key as the slot's item has it ("true", "linear",
 * "2", "0.5"), or 0 when it is of another type or out of the item's
 * values: such a key is skipped, never forced into the slot. */
static int imp_slot_text(const recomp_cfg *c, const char *key, const struct slot *s, char *out,
                         size_t n)
{
    const struct enhance_item *it = s->it;
    int t = recomp_cfg_type_of(c, key);
    switch (it->kind) {
    case ENHANCE_ITEM_TOGGLE:
        if (t != RCFG_BOOL)
            return 0;
        snprintf(out, n, "%s", recomp_cfg_bool(c, key, 0) ? "true" : "false");
        return 1;
    case ENHANCE_ITEM_CHOICE:
        if (it->flags & ENHANCE_ITEM_NUMERIC) {
            if (t != RCFG_INT)
                return 0;
            snprintf(out, n, "%lld", recomp_cfg_int(c, key, 0));
        } else {
            if (t != RCFG_STRING)
                return 0;
            snprintf(out, n, "%s", recomp_cfg_string(c, key, ""));
        }
        return !it->choices || index_of(it->choices, out) >= 0;
    case ENHANCE_ITEM_RANGE: {
        double x;
        if (t != RCFG_INT && t != RCFG_FLOAT)
            return 0;
        x = recomp_cfg_float(c, key, 0);
        /* render.scale's top is this GPU's (scale_top), not the value's
         * own bound: a file from a larger GPU lowers to it, as the config
         * path does (nv2a_host_opts_set). */
        if (it == &k_items[0] && x > it->hi)
            x = it->hi;
        if (!(x >= it->lo - 1e-9 && x <= it->hi + 1e-9))
            return 0;
        snprintf(out, n, "%g", x);
        return 1;
    }
    default:
        return 0;
    }
}

/* The value the user files hold for key as TOML, "" when none: a kept
 * key equal to it is no change. The file Save writes is read from disk
 * (s_imp.disk): the parse from the start is stale after a Save. When a
 * title file was read, Save writes it, and the user file under it is as
 * it was read. */
static void imp_user_literal(const char *key, char *out, size_t n)
{
    const recomp_cfg *under = enhance_cfg_file(0) ? enhance_cfg_file(1) : NULL;
    out[0] = 0;
    if (s_imp.disk && recomp_cfg_type_of(s_imp.disk, key) != RCFG_NONE)
        ef_literal(s_imp.disk, key, out, n);
    else if (under && recomp_cfg_type_of(under, key) != RCFG_NONE)
        ef_literal(under, key, out, n);
}

/* The Mods-page toggle slot of the third-party mod named id, or -1. */
static int third_toggle_slot(const char *id)
{
    for (int i = 0; i < s_nslot; i++)
        if (s_slot[i].toggle && xbox_mod_third_party(s_slot[i].mod)
            && !strcmp(xbox_mod_name(s_slot[i].mod), id))
            return i;
    return -1;
}

/* The user file Save writes, read for imp_user_literal and
 * imp_check_patch: NULL text when there is none or it cannot be read. */
static void imp_read_disk(void)
{
    const char *path = enhance_cfg_user_path();
    size_t len;
    if (!path || fb_read_file(path, 4u * FB_IMPORT_CAP, &s_imp.disk_text, &len) != FB_OK) {
        s_imp.disk_text = NULL;
        return;
    }
    s_imp.disk = recomp_cfg_load_string(s_imp.disk_text, path, NULL, 0);
}

/* A key another page owns (the Shaders page's preset, profile and
 * parameters, a mod's captured controls): no row here takes it from a
 * file, so it is kept, and the preview says whose it is. */
static int imp_owned(const char *key)
{
    return !strcmp(key, "present.shader") || !strcmp(key, "present.profile")
        || !strncmp(key, SHADER_PARAMS, sizeof SHADER_PARAMS - 1)
        || !strncmp(key, "input.controls.", 15);
}

/* Walk the file's keys: count what Apply would do (apply 0), or do it
 * (apply 1). Env-forced keys are skipped and named; a key with a slot or
 * an action changes it as the menu would; any other key is kept, to be
 * written on Save as it was read (D6). */
static void imp_walk(int apply)
{
    const recomp_cfg *c = s_imp.cfg;
    if (!apply) {
        s_imp.changes = s_imp.nkeep = s_imp.nnew = s_imp.nenv = s_imp.nbad = 0;
        s_imp.menu_off = 0;
        s_imp.env[0] = 0;
    }
    for (size_t i = 0; i < recomp_cfg_count(c); i++) {
        const char *key = recomp_cfg_key_at(c, i);
        int si, id = -1;
        char v[VAL_MAX];
        if (!key)
            continue;
        si = slot_find(key);
        if (!strncmp(key, "input.actions.", 14))
            id = enhance_action_find(key + 14);
        /* A third-party toggle whose enable setting is forced: its key is
         * that setting's, forced as an env row is (the toggle itself is
         * mods."<id>", below). */
        if (enhance_cfg_source_of(key) == ENHANCE_SRC_ENV
            || (si >= 0 && (s_slot[si].env || s_slot[si].forced_by))) {
            if (!apply) {
                s_imp.nenv++;
                files_list_add(s_imp.env, sizeof s_imp.env, key);
            }
            continue;
        }
        /* mods."<id>" of a third-party mod with an enable setting is its
         * toggle's (whose key is the setting's), so it goes through the
         * toggle and is written once, by Save. */
        if (si < 0 && !strncmp(key, "mods.", 5))
            si = third_toggle_slot(key + 5);
        if (si >= 0) {
            struct slot *s = &s_slot[si];
            if (!slot_saveable(s)) {
                if (!apply)
                    imp_bad(key, "is not saved by the menu");
                continue;
            }
            /* Unavailable in this run: refused, as a change in the menu is. */
            if (s->off) {
                if (!apply)
                    imp_bad(key, "is unavailable in this run");
                continue;
            }
            if (!imp_slot_text(c, key, s, v, sizeof v)) {
                if (!apply)
                    imp_bad(key, "has a value the setting does not take");
                continue;
            }
            if (vals_same(s->it, v, s->cur))
                continue;
            if (apply)
                slot_set(s, v);
            else
                s_imp.changes++;
            continue;
        }
        if (id >= 0) {
            bind_list l, cur;
            size_t len = recomp_cfg_array_len(c, key);
            int nl = 0, ok = recomp_cfg_type_of(c, key) == RCFG_ARRAY
                             && len <= ENHANCE_ACTION_BINDS;
            char why[96];
            for (size_t k = 0; ok && k < len; k++) {
                const char *t = recomp_cfg_array_string(c, key, k, NULL);
                ok = t && strlen(t) < ENHANCE_ACTION_TEXT
                  && enhance_action_check(t, why, sizeof why);
                if (ok)
                    snprintf(l[nl++], ENHANCE_ACTION_TEXT, "%s", t);
            }
            /* The menu's own binding is never left unbound (as Clear). */
            if (ok && !nl && !strcmp(key + 14, "menu.open"))
                ok = 0;
            if (!ok) {
                if (!apply)
                    imp_bad(key, "has a binding the rules refuse");
                continue;
            }
            if (same_binds(l, nl, cur, enhance_action_bindings(id, cur, ENHANCE_ACTION_BINDS)))
                continue;
            if (apply)
                action_set(id, l, nl);
            else
                s_imp.changes++;
            continue;
        }
        {
            char lit[VAL_MAX * 4], now[VAL_MAX * 4];
            int k;
            if (!ef_literal(c, key, lit, sizeof lit) || strlen(key) >= sizeof s_kkey[0]) {
                if (!apply)
                    imp_bad(key, "is too long to keep");
                continue;
            }
            imp_user_literal(key, now, sizeof now);
            if (!strcmp(lit, now))
                continue;
            if (!apply) {
                if (s_imp.nkeep < KEPT_MAX) {
                    snprintf(s_imp.kkey[s_imp.nkeep], sizeof s_imp.kkey[0], "%s", key);
                    snprintf(s_imp.kval[s_imp.nkeep], sizeof s_imp.kval[0], "%s", lit);
                }
                s_imp.nkeep++;
                /* An earlier import's key takes this value in its place. */
                for (k = 0; k < s_nkept && strcmp(s_kkey[k], key); k++)
                    ;
                if (k == s_nkept)
                    s_imp.nnew++;
                /* Written on Save, never applied to the menu that is open
                 * (D6): the import does not close it under the player. */
                if (!strcmp(key, "menu.enabled") && !strcmp(lit, "false"))
                    s_imp.menu_off = 1;
                continue;
            }
            for (k = 0; k < s_nkept && strcmp(s_kkey[k], key); k++)
                ;
            if (k == s_nkept) {
                if (s_nkept >= KEPT_MAX)
                    continue;
                s_nkept++;
            }
            snprintf(s_kkey[k], sizeof s_kkey[k], "%s", key);
            snprintf(s_kval[k], sizeof s_kval[k], "%s", lit);
        }
    }
}

/* The config the import would leave, as text, must still patch into the
 * user file (a kept a.b over a file's a = 1 would not): checked before
 * Apply, so Save cannot fail on it later. NULL, or the reason. */
static const char *imp_check_patch(char *err, size_t n)
{
    const char *keys[2 * KEPT_MAX], *vals[2 * KEPT_MAX];
    char *out;
    int k = 0, shown = s_imp.nkeep < KEPT_MAX ? s_imp.nkeep : KEPT_MAX;
    if (!s_imp.nkeep)
        return NULL;
    /* An earlier kept key this import gives again goes in once, as now. */
    for (int i = 0; i < s_nkept; i++) {
        int j;
        for (j = 0; j < shown && strcmp(s_imp.kkey[j], s_kkey[i]); j++)
            ;
        if (j < shown)
            continue;
        keys[k] = s_kkey[i];
        vals[k++] = s_kval[i];
    }
    for (int i = 0; i < shown; i++) {
        keys[k] = s_imp.kkey[i];
        vals[k++] = s_imp.kval[i];
    }
    err[0] = 0;
    out = recomp_cfg_patch_text(s_imp.disk_text ? s_imp.disk_text : "", "config", keys, vals,
                                (size_t)k, err, n);
    if (!out)
        return err[0] ? err : "it does not fit the config file";
    free(out);
    return NULL;
}

static const char *files_ext(void);

static void files_browse(int job)
{
    char dir[FB_PATH_MAX];
    int rc;
    files_close();
    if (!files_user_dir(dir, sizeof dir)) {
        status("Import and export are off (RECOMP_CONFIG=none)");
        return;
    }
    fb_init(&s_fb);
    s_fb_ready = 1;
    fb_add_default_roots(&s_fb, dir, NULL);
    s_fb_page = job == FBJ_SAVES_EXPORT || job == FBJ_SAVES_IMPORT ? PAGE_SAVES
                : job == FBJ_PADREC_IMPORT || job == FBJ_PADREC_EXPORT
                          || job == FBJ_PADREC_REPORT
                      ? PAGE_RECORDINGS
                                                                       : PAGE_FILES;
    s_fb_job = job;
    fb_set_filter(&s_fb, files_ext());
    s_fb_view = FBV_BROWSE;
    /* At the Exports folder: where an export goes, and where one is
     * found again. B goes up to the other places. */
    rc = fb_open_root(&s_fb, 0);
    if (rc != FB_OK && rc != EACCES && rc != EPERM)
        fb_close_root(&s_fb);
    s_sel[s_fb_page] = 0;
    s_scroll[s_fb_page] = 0;
}

static void files_size_text(uint64_t b, char *out, size_t n)
{
    if (b < 1024)
        snprintf(out, n, "%u B", (unsigned)b);
    else if (b < 1024u * 1024u)
        snprintf(out, n, "%.1f KB", (double)b / 1024);
    else
        snprintf(out, n, "%.1f MB", (double)b / (1024.0 * 1024.0));
}

static const char *files_ext(void)
{
    /* Recordings' Import takes a bug report too (pad-recording-ui R6). */
    return s_fb_page == PAGE_SAVES || s_fb_job == FBJ_PADREC_REPORT ? ".zip"
           : s_fb_job == FBJ_PADREC_IMPORT                       ? ".pad,.zip"
           : s_fb_page == PAGE_RECORDINGS                        ? ".pad"
                                                                 : ".toml";
}

static void files_default_name(char *out, size_t n)
{
    const struct shader_edit_entry *e = s_fb_job == FBJ_EXPORT_SHADER ? files_profile() : NULL;
    if (s_fb_job == FBJ_SAVES_EXPORT) {
        char kind[64];
        saves_kind("saves", kind, sizeof kind);
        fb_default_name(kind, time(NULL), ".zip", out, n);
        return;
    }
    if (s_fb_job == FBJ_PADREC_REPORT) {
        char kind[64];
        saves_kind("report", kind, sizeof kind);
        fb_default_name(kind, time(NULL), ".zip", out, n);
        return;
    }
    if (s_fb_job == FBJ_PADREC_EXPORT) {
        /* Its own name, "<game>-<yyyymmdd-hhmm>.pad" unless renamed. */
        snprintf(out, n, "%s", s_pr_sub);
        return;
    }
    fb_default_name(e ? e->file : "settings", time(NULL), ".toml", out, n);
}

/* The browser's rows: the places, or a folder's listing. */
static void files_browse_rows(void)
{
    struct row *r;
    if (s_fb.root < 0) {
        header(files_job_import() ? "Import from" : "Export to");
        for (int i = 0; i < s_fb.nroots; i++) {
            r = row_add(R_FBROOT, i, 1, s_fb.roots[i].label);
            if (r) {
                snprintf(r->value, sizeof r->value, "%s", s_fb.roots[i].path);
                snprintf(r->help, sizeof r->help, "A opens it \xC2\xB7 B goes back to %s",
                         s_page_name[s_fb_page]);
            }
        }
        return;
    }
    info(s_fb.roots[s_fb.root].label, "%s", s_fb.cwd);
    r = row_add(R_FBUP, -1, 1, "..");
    if (r)
        snprintf(r->help, sizeof r->help, "%s",
                 fb_at_root(&s_fb) ? "Back to the places" : "One folder up");
    if (!files_job_import()) {
        r = row_add(R_FBNAME, -1, 1, "Export here as");
        if (r) {
            if (s_name_on && s_name_for == NAME_EXPORT) {
                snprintf(r->value, sizeof r->value, "%.*s|%s", s_name_cur, s_name,
                         s_name + s_name_cur);
                r->tint = TINT_WARN;
            } else {
                files_default_name(r->value, sizeof r->value);
            }
            snprintf(r->help, sizeof r->help, "%s",
                     s_fb_job == FBJ_EXPORT_CFG
                         ? "A names the file: your settings, unsaved values included"
                     : s_fb_job == FBJ_SAVES_EXPORT
                         ? "A names the file: this game's saves, as one .zip"
                     : s_fb_job == FBJ_PADREC_EXPORT
                         ? "A names the file: the recording as it is, header and all"
                     : s_fb_job == FBJ_PADREC_REPORT
                         ? "A names the file: the recordings, all of the game's saves and "
                           "the note, as one .zip"
                         : "A names the file: the active shader profile as saved");
        }
    }
    if (s_fb.err) {
        /* No system picker before phase I: the browser says so (D6). */
        r = row_add(R_INFO, -1, 0,
                    s_fb.err == EACCES || s_fb.err == EPERM ? "This folder cannot be read"
                                                            : "This folder cannot be listed");
        if (r && s_fb.err != EACCES && s_fb.err != EPERM)
            snprintf(r->value, sizeof r->value, "%s", strerror(s_fb.err));
        return;
    }
    if (!s_fb.n) {
        char none[48];
        snprintf(none, sizeof none, "No folders or %s files here", files_ext());
        info(none, "%s", "");
    }
    for (int i = 0; i < s_fb.n; i++) {
        const struct fb_entry *e = &s_fb.entries[i];
        char label[sizeof r->label];
        if (s_nrow >= ROWS_MAX - 1) {
            info("More not shown", "%d", s_fb.n - i);
            break;
        }
        snprintf(label, sizeof label, "%s%s", e->name, e->is_dir ? "/" : "");
        r = row_add(R_FBENT, i, 1, label);
        if (!r)
            break;
        if (!e->link_ok) {
            r->dim = 1;
            snprintf(r->value, sizeof r->value, "link out of %s", s_fb.roots[s_fb.root].label);
        } else if (e->is_dir) {
            snprintf(r->value, sizeof r->value, "folder");
        } else {
            files_size_text(e->size, r->value, sizeof r->value);
        }
        snprintf(r->help, sizeof r->help, "%s",
                 e->is_dir ? "A opens the folder"
                 : s_fb_job == FBJ_IMPORT ? "A reads the file and shows what it changes"
                 : s_fb_job == FBJ_SAVES_IMPORT ? "A checks the zip and shows the saves in it"
                 : s_fb_job == FBJ_PADREC_IMPORT
                     ? "A checks the recording or bug report and shows what it holds"
                                          : "A writes over this file (asks first)");
    }
}

static void files_preview_rows(void)
{
    struct row *r;
    header(s_imp.profile ? "Import a shader profile" : "Import settings");
    info("File", "%s", s_imp.file);
    if (s_imp.profile) {
        info("Name", "%s", s_imp.pname);
        info("Stages", "%d", s_imp.nstages);
        info("Saved as", "%s.toml (or a free name like it)", s_imp.stem);
    } else {
        int shown = s_imp.nkeep < KEPT_MAX ? s_imp.nkeep : KEPT_MAX;
        info("Changes", "%d", s_imp.changes);
        r = row_add(R_INFO, -1, 0, "Kept as written");
        if (r) {
            snprintf(r->value, sizeof r->value, "%d", s_imp.nkeep);
            snprintf(r->help, sizeof r->help,
                     "Keys an import does not apply now: Save writes them as they are, "
                     "for the next start");
        }
        for (int i = 0; i < shown && i < 8; i++)
            info(s_imp.kkey[i], "%s", imp_owned(s_imp.kkey[i]) ? "kept (another page's key)"
                                                               : "kept (no setting here)");
        if (shown > 8)
            info("And more", "%d (the log lists them)", shown - 8);
        if (s_imp.menu_off)
            info("menu.enabled = false", "the menu will be off from the next start");
        if (s_imp.nenv)
            info("Set by the environment", "%s", s_imp.env);
        if (s_imp.nbad) {
            char list[FILES_LIST_MAX] = "";
            for (int i = 0; i < s_imp.nbad && i < IMP_BAD_MAX; i++)
                files_list_add(list, sizeof list, s_imp.bad[i]);
            info("Skipped", "%s", list);
        }
    }
    r = row_add(R_FBPREV, 0, 1, "Apply");
    if (r)
        snprintf(r->help, sizeof r->help, "%s",
                 s_imp.profile ? "Copies the profile into shader-profiles; nothing is replaced"
                               : "As unsaved changes: Save keeps them, Exit without saving "
                                 "drops them");
    r = row_add(R_FBPREV, 1, 1, "Cancel");
    if (r)
        snprintf(r->help, sizeof r->help, "Nothing changes");
}

static void saves_preview_rows(void)
{
    const struct saves_manifest *m = &s_simp.m;
    char size[24];
    struct row *r;
    header("Import saves");
    info("File", "%s", s_simp.file);
    if (m->title[0])
        info("Game", "%s", m->title);
    /* The manifest's UTC stamp, shown as written: "2026-11-03 12:00 UTC". */
    if (strlen(m->created) >= 16)
        info("Exported", "%.10s %.5s UTC", m->created, m->created + 11);
    files_size_text(s_simp.info.bytes, size, sizeof size);
    info("In the zip", "%d save%s, %d file%s, %s", s_simp.info.saves,
         s_simp.info.saves == 1 ? "" : "s", s_simp.info.files,
         s_simp.info.files == 1 ? "" : "s", size);
    saves_list_rows(&s_simp.info);
    if (s_simp.keys_differ) {
        const struct saves_resign_report *rp = &s_simp.rep;
        info("Console keys", "other than this build's: %d re-signed, %d skipped",
             rp->resigned, rp->skipped);
        for (int i = 0; i < rp->n && i < SAVES_RESIGN_MAX_SAVES; i++) {
            if (rp->s[i].verdict == SAVES_RESIGNED)
                info(rp->s[i].sid, SAVES_SAID_MARK ": " SAVES_SAID_RESIGNED);
            else if (rp->s[i].verdict == SAVES_SKIPPED)
                info(rp->s[i].sid, SAVES_SAID_SKIPPED);
        }
        if (rp->skipped)
            info("Skipped", SAVES_SAID_WITHOUT);
    }
    if (s_saves_read > 0 && s_saves.files)
        info("Replaces", "the %d save%s here now (backed up first)", s_saves.saves,
             s_saves.saves == 1 ? "" : "s");
    else
        info("Replaces", "nothing: no saves here yet");
    if (!(s_simp.trees & SAVES_TREE_TDATA))
        info("Game data", "none in the zip: the data here is kept");
    r = row_add(R_FBPREV, 0, 1, "Import and quit");
    if (r)
        snprintf(r->help, sizeof r->help,
                 "Backs up the saves here to save-backups, puts these in, and quits the "
                 "game so it cannot write over them");
    r = row_add(R_FBPREV, 1, 1, "Cancel");
    if (r)
        snprintf(r->help, sizeof r->help, "Nothing changes");
}

/* The page's rows for a sub-view; 0 on the main list. */
static int files_view_rows(void)
{
    struct row *r;
    switch (s_fb_view) {
    case FBV_BROWSE:
        files_browse_rows();
        return 1;
    case FBV_ASK:
        info(s_fbx.prompt, "%s", "");
        r = row_add(R_FBASK, 0, 1, "No");
        if (r)
            snprintf(r->help, sizeof r->help, "Keep the file; pick another name");
        r = row_add(R_FBASK, 1, 1, "Yes, replace it");
        if (r)
            snprintf(r->help, sizeof r->help, "%s", s_fbx.path);
        return 1;
    case FBV_PREVIEW:
        if (s_fb_job == FBJ_SAVES_IMPORT)
            saves_preview_rows();
        else if (s_fb_job == FBJ_PADREC_IMPORT && s_rimp.on)
            report_preview_rows();
        else if (s_fb_job == FBJ_PADREC_IMPORT)
            padrec_preview_rows();
        else
            files_preview_rows();
        return 1;
    default:
        return 0;
    }
}

/* The Saves page's main list: the saves, where they are, and the jobs. */
static void saves_rows(void)
{
    char dir[FB_PATH_MAX];
    int on = files_user_dir(dir, sizeof dir);
    struct saves_paths p;
    int known = saves_paths(&p);
    const char *title = xbox_path_title_name();
    struct row *r;
    if (!s_saves_read)
        saves_refresh();
    if (s_saves_quit) {
        r = row_add(R_INFO, -1, 0, "Saves imported");
        if (r) {
            snprintf(r->value, sizeof r->value, "quit the game now, without saving");
            r->tint = TINT_WARN;
            snprintf(r->help, sizeof r->help,
                     "The game still holds the old saves in memory; a save now writes over "
                     "the imported ones");
        }
    }
    header(title[0] ? title : "Saves");
    if (!known) {
        info("Save folder", "not known until the game has started");
    } else if (s_saves_read < 0) {
        r = row_add(R_INFO, -1, 0, "Save folder");
        if (r) {
            snprintf(r->value, sizeof r->value, "cannot be read");
            r->tint = TINT_BAD;
        }
    } else if (!s_saves.saves) {
        info(s_saves.files ? "No saves yet (only the game's own data)" : "No saves yet", "%s",
             "");
    } else {
        saves_list_rows(&s_saves);
    }
    if (known) {
        r = row_add(R_INFO, -1, 0, "Folder");
        if (r) {
            snprintf(r->value, sizeof r->value, "%s%c%08x", p.root[0],
#ifdef _WIN32
                     '\\',
#else
                     '/',
#endif
                     (unsigned)p.tid);
            snprintf(r->help, sizeof r->help, "Where the game keeps its saves on this computer");
        }
    }
    header("Move your saves");
    r = row_add(R_FILEIO, FIO_SAVES_EXPORT, 1, "Export saves");
    if (r) {
        r->dim = !on || !known || !s_saves.files;
        snprintf(r->help, sizeof r->help, "%s",
                 !on ? "Off with RECOMP_CONFIG=none"
                     : "This game's saves as one .zip you name, for another computer");
    }
    r = row_add(R_FILEIO, FIO_SAVES_IMPORT, 1, "Import saves");
    if (r) {
        r->dim = !on || !known;
        snprintf(r->help, sizeof r->help, "%s",
                 !on ? "Off with RECOMP_CONFIG=none"
                     : "A .zip from Export saves; you see what it holds before anything "
                       "changes");
    }
    if (on && files_desktop()) {
        r = row_add(R_FILEIO, FIO_OPEN_DIR, 1, "Open exports folder");
        if (r)
            snprintf(r->help, sizeof r->help, "In the desktop's file manager");
    }
}

/* The main list's Import and Export rows. */
static void files_rows(void)
{
    char dir[FB_PATH_MAX];
    int on = files_user_dir(dir, sizeof dir);
    const struct shader_edit_entry *e = on ? files_profile() : NULL;
    struct row *r;
    header("Import and export");
    r = row_add(R_FILEIO, FIO_IMPORT, 1, "Import");
    if (r) {
        r->dim = !on;
        snprintf(r->help, sizeof r->help, "%s",
                 on ? "Settings or a shader profile from a .toml file; you see it before it applies"
                    : "Off with RECOMP_CONFIG=none");
    }
    r = row_add(R_FILEIO, FIO_EXPORT_CFG, 1, "Export settings");
    if (r) {
        int un = enhance_menu_unsaved();
        r->dim = !on;
        if (on && un)
            snprintf(r->value, sizeof r->value, "%d unsaved included", un);
        snprintf(r->help, sizeof r->help, "%s",
                 on ? "The config as Save would write it now, to a .toml you name"
                    : "Off with RECOMP_CONFIG=none");
    }
    r = row_add(R_FILEIO, FIO_EXPORT_SHADER, 1, "Export shader profile");
    if (r) {
        r->dim = !e;
        snprintf(r->value, sizeof r->value, "%s", e ? e->name : "none");
        snprintf(r->help, sizeof r->help, "%s",
                 e ? (shader_edit_dirty(shader_edit_active())
                          ? "The profile as last saved: Save first to include its edits"
                          : "The active profile's file, to a .toml you name")
                   : "Only a saved profile exports: Save as new on Shaders makes one");
    }
    if (on && files_desktop()) {
        r = row_add(R_FILEIO, FIO_OPEN_DIR, 1, "Open exports folder");
        if (r)
            snprintf(r->help, sizeof r->help, "In the desktop's file manager");
    }
}

/* The export's bytes: the config as Save would write it, or the profile's
 * file. 0 with the status set. */
static int padrec_report_data(char **data, size_t *len);

/* A file name ending in ".zip", any case. */
static int ends_zip(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && name[n - 4] == '.' && (name[n - 3] | 32) == 'z'
           && (name[n - 2] | 32) == 'i' && (name[n - 1] | 32) == 'p';
}

static int files_export_data(char **data, size_t *len, int *unsaved)
{
    *unsaved = 0;
    if (s_fb_job == FBJ_PADREC_REPORT)
        return padrec_report_data(data, len);
    if (s_fb_job == FBJ_PADREC_EXPORT) {
        char why[160];
        /* The bytes as they are: the header goes out unchanged. */
        if (enhance_padrec_read(s_pr_sub, data, len, why, sizeof why) < 0) {
            status("Export failed: %s", why);
            return 0;
        }
        return 1;
    }
    if (s_fb_job == FBJ_SAVES_EXPORT) {
        struct saves_paths p;
        struct saves_manifest base;
        unsigned char *zip = NULL;
        char err[SZ_ERR_MAX];
        unsigned gen = xbox_saves_gen();
        int n;
        /* Read now, not at the button: the game may have saved since. */
        if (xbox_saves_busy()) {
            status(SAVES_BUSY);
            return 0;
        }
        if (!saves_paths(&p)) {
            status("Export failed: the save folder is not known yet");
            return 0;
        }
        saves_base(&base);
        n = saves_export(&p, &base, &zip, len, err, sizeof err);
        if (n < 0) {
            fprintf(stderr, LOGP "menu: saves export failed: %s\n", err);
            status("Export failed: %s", err);
            return 0;
        }
        if (!n) {
            status("No saves yet");
            return 0;
        }
        if (saves_busy_cb(&gen)) {   /* the game saved while it was read */
            free(zip);
            status(SAVES_BUSY);
            return 0;
        }
        *data = (char *)zip;
        return 1;
    }
    if (s_fb_job == FBJ_EXPORT_CFG) {
        const char *path = enhance_cfg_user_path();
        const char *keys[PENDING_MAX], *vals[PENDING_MAX], *mine[PENDING_MAX];
        char *text = NULL, err[512];
        size_t tl;
        int n = enhance_menu_pending(keys, vals, PENDING_MAX), rc, nmine = 0;
        /* The header names the values the player set: not a removal (a
         * setting back at stock) nor a mod's renamed key, which Save
         * writes on its own. */
        for (int i = 0; i < n; i++)
            if (vals[i] && (i < s_rw_from || i >= s_rw_to))
                mine[nmine++] = keys[i];
        rc = path ? fb_read_file(path, 4u * FB_IMPORT_CAP, &text, &tl) : FB_E_IO;
        if (rc != FB_OK && path && fb_exists(path)) {
            status("Export failed: %s cannot be read", path);
            return 0;
        }
        *data = ef_export_config(text ? text : "", keys, vals, (size_t)n, mine, (size_t)nmine,
                                 err, sizeof err);
        free(text);
        if (!*data) {
            status("Export failed: %s", err);
            return 0;
        }
        if (err[0])
            fprintf(stderr, LOGP "menu: export: %s\n", err);
        *len = strlen(*data);
        *unsaved = nmine;
        return 1;
    } else {
        const struct shader_edit_entry *e = files_profile();
        char dir[FB_PATH_MAX], path[FB_PATH_MAX + 64];
        if (!e || !shader_profile_dir(dir, sizeof dir)) {
            status("No saved profile is active");
            return 0;
        }
        shader_profile_path(dir, e->file, path, sizeof path);
        if (fb_read_file(path, FB_IMPORT_CAP, data, len) != FB_OK) {
            status("Export failed: %s cannot be read", path);
            return 0;
        }
        return 1;
    }
}

static void files_export_write(void)
{
    char *data = NULL;
    size_t len = 0;
    int unsaved;
    if (!files_export_data(&data, &len, &unsaved)) {
        s_fb_view = FBV_BROWSE;
        return;
    }
    if (fb_export_write(&s_fbx, data, len) == FB_EXP_DONE) {
        fprintf(stderr, LOGP "menu: exported to %s\n", s_fbx.path);
        if (unsaved)
            status("Exported to %s (%d unsaved value%s included)", s_fbx.path, unsaved,
                   unsaved == 1 ? "" : "s");
        else
            status("Exported to %s", s_fbx.path);
        fb_refresh(&s_fb);
    } else {
        fprintf(stderr, LOGP "menu: export to %s failed: %s\n", s_fbx.path,
                s_fbx.reason ? s_fbx.reason : "?");
        status("Export failed: %s", s_fbx.reason ? s_fbx.reason : s_fbx.path);
    }
    free(data);
    s_fb_view = FBV_BROWSE;
}

/* Enter on the export's name: 1 closes the field. */
static int files_name_keep(const char *name)
{
    switch (fb_export_begin(&s_fbx, s_fb.cwd, name, files_ext())) {
    case FB_EXP_REFUSED:
        status("%s", s_fbx.reason ? s_fbx.reason : "That name is refused");
        return 0;
    case FB_EXP_CONFIRM:
        /* The focus on No (D6). */
        s_fb_view = FBV_ASK;
        s_sel[s_fb_page] = 0;
        return 1;
    case FB_EXP_READY:
        files_export_write();
        return 1;
    default:
        status("Export failed");
        return 1;
    }
}

/* An imported file's text as an import: refused (status set, 0) or a
 * plan the preview shows. A profile's plan takes text (s_imp.text); the
 * caller frees it otherwise. */
static int files_import_plan(const char *file, char *text, size_t len)
{
    char kind[EF_KIND_MAX] = "", err[256];
    int format = 0;
    recomp_cfg *c;
    imp_drop();
    snprintf(s_imp.file, sizeof s_imp.file, "%s", file);
    if (strlen(text) != len) {
        status("%s is not a text file", file);
        return 0;
    }
    if (ef_marker(text, kind, sizeof kind, &format) && strcmp(kind, "config")) {
        status("%s is an export of %s, not of settings", file, kind[0] ? kind : "something else");
        return 0;
    }
    if (kind[0] && format > EF_CONFIG_FORMAT) {
        status("%s comes from a newer build (format %d): not imported", file, format);
        return 0;
    }
    c = recomp_cfg_load_string(text, file, err, sizeof err);
    if (!c) {
        status("Not imported: %s", err);
        fprintf(stderr, LOGP "menu: import refused: %s\n", err);
        return 0;
    }
    /* A shader profile carries its stages; a config never has the key. */
    if (!kind[0] && recomp_cfg_type_of(c, "stages") == RCFG_ARRAY) {
        static struct shader_profile p;
        char stem[FB_ENTRY_NAME_MAX], *dot;
        recomp_cfg_free(c);
        snprintf(stem, sizeof stem, "%s", file);
        dot = strrchr(stem, '.');
        if (dot)
            *dot = 0;
        if (!shader_profile_slug(stem, s_imp.stem, sizeof s_imp.stem))
            snprintf(s_imp.stem, sizeof s_imp.stem, "profile");
        memset(&p, 0, sizeof p);
        switch (shader_profile_parse(text, file, s_imp.stem, &p, err, sizeof err)) {
        case SHADER_PROFILE_OK:
            break;
        case SHADER_PROFILE_NEWER:
            status("%s is a profile from a newer build: not imported", file);
            return 0;
        default:
            status("Not imported: %s", err);
            return 0;
        }
        /* Named by the profile's own name, as Save as new names files; a
         * name with no ASCII letter or digit keeps the file's stem. */
        {
            char slug[sizeof s_imp.stem];
            if (shader_profile_slug(p.name, slug, sizeof slug))
                snprintf(s_imp.stem, sizeof s_imp.stem, "%s", slug);
        }
        snprintf(s_imp.pname, sizeof s_imp.pname, "%s", p.name);
        s_imp.nstages = p.nstages;
        s_imp.profile = 1;
        s_imp.text = text;
        s_imp.len = len;
        return 1;
    }
    s_imp.cfg = c;
    imp_read_disk();
    imp_walk(0);
    /* An earlier import's kept keys share the table: the keys new to it
     * count with them, a key it holds already takes its old place. */
    if (s_imp.nkeep > KEPT_MAX || s_imp.nnew + s_nkept > KEPT_MAX) {
        status("Not imported: %d keys to keep as written, at most %d",
               s_imp.nkeep > KEPT_MAX ? s_imp.nkeep : s_imp.nnew + s_nkept, KEPT_MAX);
        imp_drop();
        return 0;
    }
    {
        const char *why = imp_check_patch(err, sizeof err);
        if (why) {
            status("Not imported: %s", why);
            imp_drop();
            return 0;
        }
    }
    for (int i = 0; i < s_imp.nkeep; i++)
        fprintf(stderr, LOGP "menu: import %s: %s %s, kept as written\n", file, s_imp.kkey[i],
                imp_owned(s_imp.kkey[i]) ? "is another page's key" : "has no setting here");
    return 1;
}

/* Other console keys: each save of the checked s_simp re-signed for this
 * build or skipped, with its plain-words line (pad-recording-ui R6,
 * safeguard 2); s_simp.a then holds what goes in. Matching keys change
 * nothing. 0, or -1 with err set. */
static int simp_resign(const char *file, char *err, size_t errn)
{
    struct saves_signing *sg;
    char *lines;
    int trees = 0, rc = -1;
    if (!saves_zip_keys_differ(&s_simp.m, xbox_saves_keys_id()))
        return 0;
    if ((sg = malloc(sizeof *sg)) != NULL) {
        saves_signing_load(sg);
        rc = saves_resign_archive(&s_simp.a, xbox_path_title_id(), s_simp.trees, sg,
                                  &s_simp.read, &s_simp.blob, &trees, &s_simp.rep, err, errn);
        free(sg);
    } else {
        snprintf(err, errn, "Out of memory");
    }
    /* Sized for 64 saves with their reasons, so the log never cuts the
     * list (review 1, F6). */
    if ((lines = malloc(SAVES_RESIGN_LINES_MAX)) != NULL) {
        saves_resign_lines(&s_simp.rep, 1, lines, SAVES_RESIGN_LINES_MAX);
        fprintf(stderr, LOGP "menu: %s was made under other console keys (%s):\n%s", file,
                s_simp.m.keys, lines);
        free(lines);
    }
    if (rc)
        return -1;
    /* a: what goes in; read: the zip as read */
    {
        struct sz_archive t = s_simp.a;
        s_simp.a = s_simp.read;
        s_simp.read = t;
    }
    s_simp.trees = trees;
    s_simp.keys_differ = 1;
    return 0;
}

/* A picked .zip: read and checked whole (saves_zip_check) before the
 * preview, so a refused one changes nothing. */
static void saves_pick(int i)
{
    const struct fb_entry *e = &s_fb.entries[i];
    char *data = NULL, err[SZ_ERR_MAX];
    size_t len = 0;
    int rc = fb_import_entry(&s_fb, i, SZ_MAX_ZIP, &data, &len);
    if (rc == FB_E_TOO_BIG) {
        status("%s is over %u MB: not a saves zip", e->name, SZ_MAX_ZIP >> 20);
        return;
    }
    if (rc != FB_OK) {
        status("%s cannot be read", e->name);
        free(data);
        return;
    }
    simp_drop();
    snprintf(s_simp.file, sizeof s_simp.file, "%s", e->name);
    s_simp.zip = data;
    if (sz_read(data, len, &s_simp.a, err, sizeof err) != 0
        || saves_zip_check(&s_simp.a, xbox_path_title_id(), xbox_saves_keys_id(), &s_simp.m,
                           &s_simp.trees, err, sizeof err) != 0) {
        fprintf(stderr, LOGP "menu: saves import of %s refused: %s\n", e->name, err);
        status("Not imported: %s", err);
        simp_drop();
        return;
    }
    if (simp_resign(e->name, err, sizeof err)) {
        status("Not imported: %s", err);
        simp_drop();
        return;
    }
    saves_scan_archive(&s_simp.a, xbox_path_title_id(), &s_simp.info);
    saves_refresh();
    s_fb_view = FBV_PREVIEW;
    s_sel[s_fb_page] = 0;
    s_scroll[s_fb_page] = 0;
}

/* A chain entry's bytes as a NUL-ended copy, as a .pad read from disk
 * is. NULL when out of memory. */
static char *report_text(const struct sz_entry *e)
{
    char *t = malloc((size_t)e->size + 1);
    if (t) {
        memcpy(t, e->data, e->size);
        t[e->size] = 0;
    }
    return t;
}

/* A bug report picked on Recordings' Import (pad-recording-ui R6): read
 * and checked whole, every recording of its chain checked as an import,
 * and its saves re-signed under a keys mismatch, before the preview. A
 * refused one writes nothing. */
static void report_pick(int i)
{
    const struct fb_entry *e = &s_fb.entries[i];
    char *data = NULL, err[SZ_ERR_MAX];
    size_t len = 0;
    int rc = fb_import_entry(&s_fb, i, SZ_MAX_ZIP, &data, &len);
    pimp_drop();
    if (rc == FB_E_TOO_BIG) {
        status("%s is over %u MB: not a bug report", e->name, SZ_MAX_ZIP >> 20);
        return;
    }
    if (rc != FB_OK) {
        status("%s cannot be read", e->name);
        free(data);
        return;
    }
    simp_drop();
    snprintf(s_simp.file, sizeof s_simp.file, "%s", e->name);
    s_simp.zip = data;
    if (sz_read(data, len, &s_simp.a, err, sizeof err) != 0
        || report_zip_check(&s_simp.a, xbox_path_title_id(), &s_rimp.m, &s_simp.trees, err,
                            sizeof err) != 0) {
        fprintf(stderr, LOGP "menu: bug report %s refused: %s\n", e->name, err);
        status("Not imported: %s", err);
        simp_drop();
        return;
    }
    s_simp.m = s_rimp.m.s;
    for (int k = 0; k < s_rimp.m.nchain; k++) {
        const struct sz_entry *pe = sz_find(&s_simp.a, s_rimp.m.chain[k]);
        PadFileInfo *info = malloc(sizeof *info);
        char *text = pe ? report_text(pe) : NULL, why[160];
        int bad = !info || !text
                  || enhance_padrec_check(text, pe->size, info, why, sizeof why) < 0;
        if (bad && (!info || !text))
            snprintf(why, sizeof why, "out of memory");
        free(info);
        free(text);
        if (bad) {
            fprintf(stderr, LOGP "menu: bug report %s refused: %s: %s\n", e->name,
                    s_rimp.m.chain[k], why);
            status("Not imported: %s: %s", report_pad_file(s_rimp.m.chain[k]), why);
            simp_drop();
            return;
        }
    }
    if (s_simp.trees && simp_resign(e->name, err, sizeof err)) {
        status("Not imported: %s", err);
        simp_drop();
        return;
    }
    saves_scan_archive(&s_simp.a, xbox_path_title_id(), &s_simp.info);
    saves_refresh();
    s_rimp.on = 1;
    s_fb_view = FBV_PREVIEW;
    s_sel[s_fb_page] = 0;
    s_scroll[s_fb_page] = 0;
}

static void report_preview_rows(void)
{
    const struct report_manifest *m = &s_rimp.m;
    struct row *r;
    header("Import a bug report");
    info("File", "%s", s_simp.file);
    if (m->s.title[0])
        info("Game", "%s", m->s.title);
    if (strlen(m->s.created) >= 16)
        info("Exported", "%.10s %.5s UTC", m->s.created, m->s.created + 11);
    if (m->host_os[0])
        info("Made on", "%s", m->host_os);
    if (m->note[0])
        info("Note", "%s", m->note);
    for (int i = 0; i < m->nchain; i++) {
        char k[24];
        snprintf(k, sizeof k, i ? "Then" : m->nchain > 1 ? "Chain" : "Recording");
        info(k, "%s", report_pad_file(m->chain[i]));
    }
    if (s_simp.trees)
        info("Saves", "%d save%s, imported after the recordings (asks first)",
             s_simp.info.saves, s_simp.info.saves == 1 ? "" : "s");
    else
        info("Saves", "none in the report: the saves here are kept");
    r = row_add(R_FBPREV, 0, 1, "Import");
    if (r)
        snprintf(r->help, sizeof r->help, "%s",
                 s_simp.trees ? "Copies the recordings in, then shows the saves to import"
                              : "Copies the recordings in; nothing is replaced");
    r = row_add(R_FBPREV, 1, 1, "Cancel");
    if (r)
        snprintf(r->help, sizeof r->help, "Nothing changes");
}

/* Import on a bug report: its recordings copied into the folder (under
 * free names, nothing replaced), then its saves handed to the Saves
 * page's preview as they are: backup, confirm, quit. */
static void report_import_apply(void)
{
    int n = 0;
    for (int k = 0; k < s_rimp.m.nchain; k++) {
        const struct sz_entry *pe = sz_find(&s_simp.a, s_rimp.m.chain[k]);
        char name[FB_ENTRY_NAME_MAX], why[160], *text = pe ? report_text(pe) : NULL;
        if (!pe)   /* a re-signed archive keeps only the trees */
            pe = sz_find(&s_simp.read, s_rimp.m.chain[k]), text = pe ? report_text(pe) : NULL;
        if (!text || enhance_padrec_import(report_pad_file(s_rimp.m.chain[k]), text, pe->size,
                                           name, sizeof name, why, sizeof why) < 0) {
            free(text);
            status("Import failed after %d recording%s: %s", n, n == 1 ? "" : "s",
                   text ? why : "out of memory");
            padrec_relist();
            s_fb_view = FBV_BROWSE;
            simp_drop();
            return;
        }
        free(text);
        fprintf(stderr, LOGP "menu: bug report %s: imported %s as %s\n", s_simp.file,
                s_rimp.m.chain[k], name);
        n++;
    }
    padrec_relist();
    if (!s_simp.trees) {
        status("Imported %d recording%s; the report has no saves", n, n == 1 ? "" : "s");
        files_close();
        return;
    }
    /* the saves: the Saves page's own preview and import, unchanged */
    s_rimp.on = 0;
    s_fb_job = FBJ_SAVES_IMPORT;
    s_sel[s_fb_page] = 0;
    s_scroll[s_fb_page] = 0;
    status("Imported %d recording%s; now the saves", n, n == 1 ? "" : "s");
}

static void files_pick(int i)
{
    const struct fb_entry *e = &s_fb.entries[i];
    char *text = NULL;
    size_t len = 0;
    int rc;
    if (e->is_dir) {
        rc = fb_enter(&s_fb, i);
        if (rc == FB_E_ROOT)
            status("That link leaves %s", s_fb.roots[s_fb.root].label);
        s_sel[s_fb_page] = 0;
        s_scroll[s_fb_page] = 0;
        return;
    }
    if (!e->link_ok) {
        status("That link leaves %s", s_fb.roots[s_fb.root].label);
        return;
    }
    if (s_fb_job == FBJ_SAVES_IMPORT) {
        saves_pick(i);
        return;
    }
    if (s_fb_job == FBJ_PADREC_IMPORT) {
        if (ends_zip(e->name))
            report_pick(i);
        else
            padrec_pick(i);
        return;
    }
    if (s_fb_job != FBJ_IMPORT) {
        if (!s_name_on)
            name_begin(NAME_EXPORT, e->name);
        return;
    }
    rc = fb_import_entry(&s_fb, i, FB_IMPORT_CAP, &text, &len);
    if (rc == FB_E_TOO_BIG) {
        status("%s is over %u KB: not imported", e->name, FB_IMPORT_CAP / 1024u);
        return;
    }
    if (rc != FB_OK) {
        status("%s cannot be read", e->name);
        free(text);
        return;
    }
    /* The plan keeps a profile's text for Apply; a config's is done. */
    rc = files_import_plan(e->name, text, len);
    if (!s_imp.text)
        free(text);
    if (!rc) {
        imp_drop();
        return;
    }
    s_fb_view = FBV_PREVIEW;
    s_sel[s_fb_page] = 0;
    s_scroll[s_fb_page] = 0;
}

static void files_apply(void)
{
    if (s_imp.profile) {
        char dir[FB_PATH_MAX], name[FB_ENTRY_NAME_MAX];
        if (!shader_profile_dir(dir, sizeof dir) || fb_mkdirs(dir) != 0
            || fb_import_unique(dir, s_imp.stem, ".toml", s_imp.text, s_imp.len, name,
                                sizeof name) != FB_OK) {
            status("Import failed: the profile could not be written");
        } else {
            fprintf(stderr, LOGP "menu: imported shader profile %s as %s/%s\n", s_imp.file, dir,
                    name);
            shader_edit_refresh();
            status("Imported as %s; pick it on Shaders", name);
        }
    } else {
        int changes = s_imp.changes, kept = s_imp.nkeep;
        imp_walk(1);
        fprintf(stderr, LOGP "menu: imported %s: %d change%s, %d kept as written\n", s_imp.file,
                changes, changes == 1 ? "" : "s", kept);
        if (s_imp.menu_off)
            status("%d change%s, %d kept as written; menu.enabled = false applies at the next "
                   "start. Save keeps it",
                   changes, changes == 1 ? "" : "s", kept);
        else
            status("%d change%s, %d kept as written; Save keeps it", changes,
                   changes == 1 ? "" : "s", kept);
    }
    files_close();
    s_need_draw = 1;
}

/* "Import and quit": back up, swap, quit. Any refusal keeps the preview
 * and the saves as they are. */
static void saves_apply(void)
{
    struct saves_paths p;
    struct saves_manifest base;
    unsigned char *zip = NULL;
    size_t len = 0;
    char err[SZ_ERR_MAX], dir[FB_PATH_MAX], bdir[FB_PATH_MAX], tmp[FB_PATH_MAX];
    char kind[64], name[FB_ENTRY_NAME_MAX];
    unsigned gen = xbox_saves_gen();
    int n;
    if (xbox_saves_busy()) {
        status(SAVES_BUSY);
        return;
    }
    if (!saves_paths(&p) || !files_user_dir(dir, sizeof dir)) {
        status("Not imported: the save folder is not known yet");
        return;
    }
    /* The backup, as an export, so it imports back the same way. */
    saves_base(&base);
    n = saves_export(&p, &base, &zip, &len, err, sizeof err);
    if (n < 0) {
        fprintf(stderr, LOGP "menu: saves backup failed: %s\n", err);
        status("Not imported: the backup failed: %s", err);
        return;
    }
    if (n > 0 && saves_busy_cb(&gen)) {   /* a torn backup is no backup */
        free(zip);
        status(SAVES_BUSY);
        return;
    }
    if (n > 0) {
        char stem[FB_NAME_MAX + 1];
        int rc = fb_path_join(dir, "exports", tmp, sizeof tmp) == FB_OK
                 && fb_path_join(tmp, "save-backups", bdir, sizeof bdir) == FB_OK
                 && fb_mkdirs(bdir) == 0 ? FB_OK : FB_E_IO;
        saves_kind("saves-backup", kind, sizeof kind);
        fb_default_name(kind, time(NULL), "", stem, sizeof stem);
        if (rc == FB_OK)
            rc = fb_import_unique(bdir, stem, ".zip", zip, len, name, sizeof name);
        free(zip);
        if (rc != FB_OK) {
            fprintf(stderr, LOGP "menu: saves backup to %s failed\n", bdir);
            status("Not imported: the backup could not be written to %s", bdir);
            return;
        }
        fprintf(stderr, LOGP "menu: saves backed up to %s%c%s\n", bdir,
#ifdef _WIN32
                '\\',
#else
                '/',
#endif
                name);
    }
    if (saves_import(&p, &s_simp.a, s_simp.trees, saves_busy_cb, &gen, err, sizeof err)) {
        fprintf(stderr, LOGP "menu: saves import of %s failed: %s\n", s_simp.file, err);
        status("Not imported: %s", err);
        return;
    }
    fprintf(stderr, LOGP "menu: imported saves from %s (%d files)\n", s_simp.file,
            s_simp.info.files);
    if (s_simp.keys_differ)
        fprintf(stderr, LOGP "menu: %d save%s re-signed (keys differed), %d skipped\n",
                s_simp.rep.resigned, s_simp.rep.resigned == 1 ? "" : "s", s_simp.rep.skipped);
    files_close();
    saves_refresh();
    s_need_draw = 1;
    /* The game holds its old saves in memory and would write them back. */
    if (recomp_quit_post("saves_import")) {
        status("Saves imported; the game is quitting");
    } else {
        s_saves_quit = 1;
        status("Saves imported. Quit the game now without saving");
    }
}

static void files_open_dir(void)
{
    char dir[FB_PATH_MAX], path[FB_PATH_MAX];
    if (!files_user_dir(dir, sizeof dir) || fb_path_join(dir, "exports", path, sizeof path))
        return;
    fb_mkdirs(path);
    if (xbox_HostOpenFolder(path))
        status("Opening %s", path);
    else
        status("%s could not be opened", path);
}

/* B in a sub-view: 1 when it took it. */
static int files_back(void)
{
    switch (s_fb_view) {
    case FBV_ASK:
        fb_export_answer(&s_fbx, 0);
        s_fb_view = FBV_BROWSE;
        status("Not replaced");
        return 1;
    case FBV_PREVIEW:
        imp_drop();
        simp_drop();
        pimp_drop();
        s_fb_view = FBV_BROWSE;
        status("Import cancelled");
        return 1;
    case FBV_BROWSE:
        if (s_fb.root < 0) {
            files_close();
        } else if (fb_up(&s_fb) == FB_E_ROOT) {
            fb_close_root(&s_fb);
        }
        s_sel[s_fb_page] = 0;
        s_scroll[s_fb_page] = 0;
        return 1;
    default:
        return 0;
    }
}

/* A and the arrows on a Files row: 1 when it was one of these. */
static int files_event(const struct row *r, int ok)
{
    switch (r->type) {
    case R_FILEIO:
        if (!ok)
            return 1;
        if (r->ref == FIO_OPEN_DIR) {
            files_open_dir();
        } else if (r->ref == FIO_SAVES_EXPORT || r->ref == FIO_SAVES_IMPORT) {
            struct saves_paths p;
            if (!saves_paths(&p)) {
                status("The save folder is not known until the game has started");
            } else if (r->ref == FIO_SAVES_IMPORT) {
                files_browse(FBJ_SAVES_IMPORT);
            } else {
                saves_refresh();
                if (s_saves_read > 0 && s_saves.files)
                    files_browse(FBJ_SAVES_EXPORT);
                else
                    status(s_saves_read < 0 ? "The save folder cannot be read" : "No saves yet");
            }
        } else if (r->ref == FIO_EXPORT_SHADER && !files_profile()) {
            status("Only a saved profile exports: Save as new on Shaders makes one");
        } else {
            files_browse(r->ref == FIO_IMPORT ? FBJ_IMPORT
                         : r->ref == FIO_EXPORT_CFG ? FBJ_EXPORT_CFG
                                                    : FBJ_EXPORT_SHADER);
        }
        return 1;
    case R_FBROOT:
        if (ok) {
            int rc = fb_open_root(&s_fb, r->ref);
            if (rc != FB_OK && rc != EACCES && rc != EPERM && rc != ENOENT)
                status("%s cannot be opened", s_fb.roots[r->ref].label);
            s_sel[s_fb_page] = 0;
            s_scroll[s_fb_page] = 0;
        }
        return 1;
    case R_FBUP:
        if (ok)
            files_back();
        return 1;
    case R_FBENT:
        if (ok && r->ref < s_fb.n)
            files_pick(r->ref);
        return 1;
    case R_FBNAME:
        if (ok && !s_name_on) {
            char def[FB_NAME_MAX + FB_EXT_MAX + 1];
            files_default_name(def, sizeof def);
            name_begin(NAME_EXPORT, def);
        }
        return 1;
    case R_FBASK:
        if (!ok)
            return 1;
        fb_export_answer(&s_fbx, r->ref == 1);
        if (r->ref == 1) {
            files_export_write();
        } else {
            s_fb_view = FBV_BROWSE;
            status("Not replaced");
        }
        return 1;
    case R_FBPREV:
        if (!ok)
            return 1;
        if (r->ref == 0 && s_fb_job == FBJ_SAVES_IMPORT) {
            saves_apply();
        } else if (r->ref == 0 && s_fb_job == FBJ_PADREC_IMPORT && s_rimp.on) {
            report_import_apply();
        } else if (r->ref == 0 && s_fb_job == FBJ_PADREC_IMPORT) {
            padrec_import_apply();
        } else if (r->ref == 0) {
            files_apply();
        } else {
            imp_drop();
            simp_drop();
            pimp_drop();
            s_fb_view = FBV_BROWSE;
            status("Import cancelled");
        }
        return 1;
    default:
        return 0;
    }
}

/* ---- Recordings (pad-recording-ui, phases 1 and 2) -------------------------
 * The session lives in pad_session.c and its folder in enhance_padrec.c;
 * this is the page over them. Starts wait for the menu to close when
 * padrec.start says so (ARMED), so the steps never hold the menu's own
 * presses. A on a recording opens its own page (as a mod's does): Play,
 * Rename, Export, Delete and its Info. While an env key drives the pad the
 * page only reads: Info and Export still work. */

enum { PR_RECORD, PR_START, PR_STOP, PR_AGAIN, PR_IMPORT, PR_PLAY, PR_RENAME, PR_EXPORT,
       PR_DELETE, PR_DEL_NO, PR_DEL_YES, PR_SETUP, PR_SETUP_REC, PR_ACT_NO, PR_ACT_YES,
       PR_REQ_ON, PR_NOTE, PR_REPORT, PR_FILE = 32 };
static struct enhance_padrec_file s_prf[ENHANCE_PADREC_FILES];
static int s_nprf;                  /* the files listed; -1 unreadable */
/* The status the list was read at: a new session or a state change (a
 * record saved) lists the folder again, not every draw. */
static uint32_t s_prf_serial;
static int s_prf_state = -1;
static char s_rec_start[sizeof s_name];
/* The setup played first (R6), one for the page: Play on a recording's
 * page and "Play setup, then record" both start with it. A copy, so a
 * relist never moves the pick. */
static struct enhance_padrec_setup s_pr_setup;
static int s_pr_setup_on;
/* A play that waits for the player to allow its files' !<action> steps:
 * PR_PLAY or PR_SETUP_REC, with the names it lists. */
static int s_pr_confirm;
static char s_pr_acts[256];
/* The key a refused play needed (requires), for the page's "Turn on". */
static char s_pr_unmet[96];

static void padrec_relist(void)
{
    s_prf_state = -1;
}

/* A on Setup: the next one, then none again. The folders are read here,
 * not per draw. */
static void padrec_setup_next(void)
{
    struct enhance_padrec_setup *all = malloc(sizeof *all * ENHANCE_PADREC_SETUPS);
    int n = all ? enhance_padrec_setups(all, ENHANCE_PADREC_SETUPS) : 0, at = -1;
    for (int i = 0; s_pr_setup_on && i < n; i++)
        if (all[i].shipped == s_pr_setup.shipped && !strcmp(all[i].name, s_pr_setup.name))
            at = i;
    if (at + 1 < n) {
        s_pr_setup = all[at + 1];
        s_pr_setup_on = 1;
        status("Setup: %s%s", s_pr_setup.name, s_pr_setup.shipped ? "" : " (yours)");
    } else {
        s_pr_setup_on = 0;
        status(n ? "No setup" : "No setups: none beside the game, none of yours "
                                "with kind = \"setup\"");
    }
    s_pr_unmet[0] = 0;
    free(all);
}

static void padrec_setup_row(int env)
{
    struct row *r = row_add(R_PADREC, PR_SETUP, 1, "Setup");
    if (!r)
        return;
    snprintf(r->value, sizeof r->value, "%s", s_pr_setup_on ? s_pr_setup.name : "none");
    r->dim = env;
    snprintf(r->help, sizeof r->help,
             "Played first (the debug menu, a stage): A picks the next one");
}

/* The key a play needs, and the row that turns it on. */
static void padrec_unmet_row(void)
{
    struct row *r;
    if (!s_pr_unmet[0])
        return;
    if (!enhance_padrec_require_turnable(s_pr_unmet)) {
        /* Not a mod's switch: the key came from the file, so the page
         * names it and never writes it (review 1, F1). */
        r = row_add(R_PADREC, PR_REQ_ON, 0, "Needs");
        if (!r)
            return;
        snprintf(r->value, sizeof r->value, "%s", s_pr_unmet);
        r->tint = TINT_WARN;
        snprintf(r->help, sizeof r->help,
                 "Not a mod's switch: set it in your config yourself if you trust the file");
        return;
    }
    r = row_add(R_PADREC, PR_REQ_ON, 1, "Turn on");
    if (!r)
        return;
    snprintf(r->value, sizeof r->value, "%s", s_pr_unmet);
    r->tint = TINT_WARN;
    snprintf(r->help, sizeof r->help,
             "The setup needs this mod: written to your config (some apply at restart)");
}

/* Play (what PR_PLAY: the setup, then the open recording) or "Play setup,
 * then record" (PR_SETUP_REC). A chain whose files name !<action> steps,
 * and are not setups shipped with the game, asks first (R6). */
static void padrec_go(int what, int confirmed)
{
    const struct enhance_padrec_setup *su = s_pr_setup_on ? &s_pr_setup : NULL;
    const char *name = what == PR_PLAY ? s_pr_sub : NULL;
    const char *verb = what == PR_PLAY ? "Play" : "Setup, then record";
    int armed = enhance_padrec_start_on_close(), rc;
    char why[160];

    why[0] = 0;
    s_pr_confirm = 0;
    if (!confirmed) {
        int k = enhance_padrec_chain_actions(su, name, s_pr_acts, sizeof s_pr_acts, why,
                                             sizeof why);
        if (k < 0) {
            status("%s: %s", verb, why);
            return;
        }
        if (k > 0) {
            s_pr_confirm = what;
            s_sel[PAGE_RECORDINGS] = 0;
            return;
        }
    }
    /* The list the player confirmed: a file edited since then plays
     * nothing it did not show (R6). */
    rc = enhance_padrec_play_chain(su, name, what == PR_SETUP_REC, s_rec_start, armed,
                                   confirmed ? s_pr_acts : NULL, why, sizeof why);
    if (rc == PADREC_E_REQUIRES) {
        snprintf(s_pr_unmet, sizeof s_pr_unmet, "%s", padrec_unmet());
        status("%s: %s", verb, why);
        return;
    }
    if (rc < 0) {
        status("%s: %s", verb, why);
        return;
    }
    s_pr_unmet[0] = 0;
    if (what == PR_PLAY)
        status(armed ? "Plays when the menu closes" : "Playing");
    else
        status(armed ? "Plays the setup when the menu closes, then records"
                     : "Playing the setup; the record starts at its end");
}

/* The confirm of a play's actions, as the delete's: the focus on No. */
static void padrec_confirm_rows(void)
{
    struct row *r;
    header("Allow its actions?");
    r = row_add(R_INFO, -1, 0, "Actions");
    if (r) {
        snprintf(r->value, sizeof r->value, "%s", s_pr_acts);
        r->tint = TINT_WARN;
        snprintf(r->help, sizeof r->help, "%s", s_pr_acts);
    }
    r = row_add(R_PADREC, PR_ACT_NO, 1, "No");
    if (r)
        snprintf(r->help, sizeof r->help, "Nothing plays");
    r = row_add(R_PADREC, PR_ACT_YES, 1,
                s_pr_confirm == PR_PLAY ? "Yes, play it" : "Yes, play and record");
    if (r)
        snprintf(r->help, sizeof r->help,
                 "Its steps fire these actions, as if you pressed their keys");
}

static void padrec_start_keep(const char *text)
{
    snprintf(s_rec_start, sizeof s_rec_start, "%s", text);
    status(s_rec_start[0] ? "The next record starts at \"%s\"" : "No start point", s_rec_start);
}

static void padrec_sub_open(const char *name);

/* Enter on a recording's new name: 1 closes the field. */
/* A bug report's note (R6): one line for the page, kept until changed. */
static char s_pr_note[sizeof s_name];

static void padrec_note_keep(const char *text)
{
    snprintf(s_pr_note, sizeof s_pr_note, "%s", text);
    status(s_pr_note[0] ? "The report says \"%s\"" : "No note", s_pr_note);
}

/* The OS the report was made on: the name only, never a host or a user. */
static const char *report_host_os(void)
{
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

/* Export bug report (R6): the chosen setup (if any), then the open
 * recording, then all of the saves, read at the export as the Saves
 * page's export is. 1 with *data, or 0 with the status said. */
static int padrec_report_data(char **data, size_t *len)
{
    struct saves_paths p;
    struct report_manifest *m;
    struct report_pad pads[2];
    char names[2][SZ_PATH_MAX], *texts[2] = { NULL, NULL }, why[160], err[SZ_ERR_MAX];
    size_t tl[2];
    unsigned char *zip = NULL;
    unsigned gen = xbox_saves_gen();
    int np = 0, n = -1;

    if (xbox_saves_busy()) {
        status(SAVES_BUSY);
        return 0;
    }
    if (!saves_paths(&p)) {
        status("Export failed: the save folder is not known yet");
        return 0;
    }
    if (s_pr_setup_on) {
        if (enhance_padrec_read_setup(&s_pr_setup, &texts[np], &tl[np], why, sizeof why) < 0
            || report_pad_name(np + 1, s_pr_setup.name, names[np], sizeof names[np]) < 0) {
            status("Export failed: %s: %s", s_pr_setup.name, texts[np] ? "no zip name fits" : why);
            goto out;
        }
        np++;
    }
    if (enhance_padrec_read(s_pr_sub, &texts[np], &tl[np], why, sizeof why) < 0
        || report_pad_name(np + 1, s_pr_sub, names[np], sizeof names[np]) < 0) {
        status("Export failed: %s: %s", s_pr_sub, texts[np] ? "no zip name fits" : why);
        goto out;
    }
    np++;
    for (int i = 0; i < np; i++) {
        pads[i].name = names[i];
        pads[i].data = texts[i];
        pads[i].len = tl[i];
    }
    if ((m = calloc(1, sizeof *m)) == NULL) {
        status("Export failed: out of memory");
        goto out;
    }
    saves_base(&m->s);
    if (!shader_profile_slug(xbox_path_title_name(), m->game, sizeof m->game))
        snprintf(m->game, sizeof m->game, "%08x", (unsigned)xbox_path_title_id());
    snprintf(m->host_os, sizeof m->host_os, "%s", report_host_os());
    snprintf(m->note, sizeof m->note, "%s", s_pr_note);
    n = report_export(&p, m, pads, np, &zip, len, err, sizeof err);
    free(m);
    if (n < 0) {
        fprintf(stderr, LOGP "menu: bug report export failed: %s\n", err);
        status("Export failed: %s", err);
        goto out;
    }
    if (saves_busy_cb(&gen)) {   /* the game saved while it was read */
        free(zip);
        status(SAVES_BUSY);
        n = -1;
        goto out;
    }
    fprintf(stderr, LOGP "menu: bug report: %d recording%s, %d save file%s\n", np,
            np == 1 ? "" : "s", n, n == 1 ? "" : "s");
    *data = (char *)zip;
out:
    free(texts[0]);
    free(texts[1]);
    return n >= 0;
}

static int padrec_rename_keep(const char *typed)
{
    char name[sizeof s_pr_sub], why[160];
    if (enhance_padrec_rename(s_pr_sub, typed, name, sizeof name, why, sizeof why) < 0) {
        status("%s", why);
        return 0;
    }
    if (strcmp(name, s_pr_sub))
        status("Renamed to %s", name);
    padrec_sub_open(name);
    padrec_relist();
    return 1;
}

static const char *padrec_state_text(int state)
{
    switch (state) {
    case PADREC_REC: return "Recording";
    case PADREC_PLAY: return "Playing";
    case PADREC_ARMED_REC: return "Records when the menu closes";
    case PADREC_ARMED_PLAY: return "Plays when the menu closes";
    case PADREC_WAIT: return "Waiting for the game to load";
    case PADREC_ENDED: return "Ended";
    case PADREC_STOPPED: return "Stopped";
    default: return "Idle";
    }
}

static int padrec_live(int state)
{
    return enhance_padrec_live(state);
}

/* Open a recording's page: its Info is read once here, again after a
 * rename. */
static void padrec_sub_open(const char *name)
{
    snprintf(s_pr_sub, sizeof s_pr_sub, "%s", name);
    s_pr_del = 0;
    s_pr_unmet[0] = 0;
    if (!s_pr_info)
        s_pr_info = malloc(sizeof *s_pr_info);
    s_pr_info_why[0] = 0;
    s_pr_info_rc = s_pr_info ? enhance_padrec_info(name, s_pr_info, s_pr_info_why,
                                                   sizeof s_pr_info_why)
                             : -1;
    if (!s_pr_info)
        snprintf(s_pr_info_why, sizeof s_pr_info_why, "out of memory");
    {
        char why[96];
        if (enhance_padrec_chain_actions(NULL, name, s_pr_info_acts, sizeof s_pr_info_acts,
                                         why, sizeof why) < 0)
            s_pr_info_acts[0] = 0;
    }
}

static void padrec_sub_close(void)
{
    s_pr_sub[0] = 0;
    s_pr_del = 0;
    s_pr_confirm = 0;
    s_pr_unmet[0] = 0;
    s_pr_info_acts[0] = 0;
    free(s_pr_info);
    s_pr_info = NULL;
}

/* B on the Recordings page: 1 when it took it (the delete's No, then the
 * recording's page back to the list). */
static int padrec_back(void)
{
    if (s_pr_confirm) {
        s_pr_confirm = 0;
        s_sel[PAGE_RECORDINGS] = 0;
        status("Not played");
        return 1;
    }
    if (s_pr_del) {
        s_pr_del = 0;
        s_sel[PAGE_RECORDINGS] = 0;
        status("Not deleted");
        return 1;
    }
    if (!s_pr_sub[0])
        return 0;
    padrec_sub_close();
    s_sel[PAGE_RECORDINGS] = s_pr_back_sel;
    padrec_relist();
    return 1;
}

static void padrec_file_rows(const PadrecStatus *st, const char *env)
{
    int live = padrec_live(st->state);
    int rec = st->state == PADREC_REC || st->state == PADREC_ARMED_REC;
    int writing = rec && !strcmp(s_pr_sub, enhance_padrec_last());
    size_t nl = strlen(st->name);
    int playing = st->nsteps > 0 && live && nl && !strncmp(st->name, s_pr_sub, nl)
                  && s_pr_sub[nl] == '.';
    struct row *r;

    if (s_pr_del) {
        /* The focus on No, as an export's Replace asks. */
        char q[sizeof s_pr_sub + 16];
        snprintf(q, sizeof q, "Delete %s?", s_pr_sub);
        info(q, "%s", "");
        r = row_add(R_PADREC, PR_DEL_NO, 1, "No");
        if (r)
            snprintf(r->help, sizeof r->help, "Keep the recording");
        r = row_add(R_PADREC, PR_DEL_YES, 1, "Yes, delete it");
        if (r)
            snprintf(r->help, sizeof r->help, "It is gone for good; an export keeps a copy");
        return;
    }
    header(s_pr_sub);
    padrec_setup_row(env != NULL);
    r = row_add(R_PADREC, PR_PLAY, 1, "Play");
    if (r) {
        char why[sizeof r->help];
        int ok = enhance_padrec_playable(s_pr_info, s_pr_info_rc, s_pr_info_why, why,
                                         sizeof why);
        snprintf(r->value, sizeof r->value, "%s",
                 playing ? "playing"
                 : enhance_padrec_start_on_close() ? "as the menu closes" : "now");
        r->dim = env != NULL || live || !ok;
        snprintf(r->help, sizeof r->help, "%s",
                 env ? "Read only while the command line drives the pad"
                 : live ? (rec ? "Stop the record first" : "Stop the playback first")
                 : !ok  ? why
                 : s_pr_setup_on ? "The setup, then this: from where the setup starts"
                        : "Plays it from where it started: go to its start point first");
    }
    padrec_unmet_row();
    r = row_add(R_PADREC, PR_RENAME, 1, "Rename");
    if (r) {
        if (s_name_on && s_name_for == NAME_PADREC) {
            snprintf(r->value, sizeof r->value, "%.*s|%s", s_name_cur, s_name,
                     s_name + s_name_cur);
            r->tint = TINT_WARN;
        }
        r->dim = env != NULL || writing;
        snprintf(r->help, sizeof r->help, "%s",
                 env ? "Read only while the command line drives the pad"
                 : writing ? "Stop the record first"
                           : "A new file name; the name in its header follows");
    }
    r = row_add(R_PADREC, PR_EXPORT, 1, "Export");
    if (r) {
        r->dim = writing;
        snprintf(r->help, sizeof r->help, "%s",
                 writing ? "Stop the record first"
                         : "A copy in Exports (or another folder), header unchanged");
    }
    r = row_add(R_PADREC, PR_NOTE, 1, "Report note");
    if (r) {
        if (s_name_on && s_name_for == NAME_NOTE)
            snprintf(r->value, sizeof r->value, "%.*s|%s", s_name_cur, s_name,
                     s_name + s_name_cur);
        else
            snprintf(r->value, sizeof r->value, "%s", s_pr_note[0] ? s_pr_note : "none");
        r->tint = s_name_on && s_name_for == NAME_NOTE ? TINT_WARN : TINT_NONE;
        snprintf(r->help, sizeof r->help, "What went wrong, in a line: the bug report carries it");
    }
    r = row_add(R_PADREC, PR_REPORT, 1, "Export bug report");
    if (r) {
        r->dim = writing;
        snprintf(r->help, sizeof r->help, "%s",
                 writing ? "Stop the record first"
                 : s_pr_setup_on ? "One zip: the setup, this recording, your saves and the note"
                                 : "One zip: this recording, your saves and the note");
    }
    r = row_add(R_PADREC, PR_DELETE, 1, "Delete");
    if (r) {
        r->dim = env != NULL || writing;
        snprintf(r->help, sizeof r->help, "%s",
                 env ? "Read only while the command line drives the pad"
                 : writing ? "Stop the record first" : "Asks first");
    }
    header("Info");
    if (s_pr_info_rc < 0) {
        r = row_add(R_INFO, -1, 0, "Cannot be played");
        if (r) {
            snprintf(r->value, sizeof r->value, "%s", s_pr_info_why);
            r->tint = TINT_WARN;
        }
        /* What could be read of the header still shows. */
        if (s_pr_info && s_pr_info->h.present)
            padrec_info_rows(s_pr_info);
        return;
    }
    padrec_info_rows(s_pr_info);
    if (s_pr_info_acts[0]) {
        r = row_add(R_INFO, -1, 0, "Actions");
        if (r) {
            snprintf(r->value, sizeof r->value, "%s", s_pr_info_acts);
            snprintf(r->help, sizeof r->help,
                     "Its steps fire these; Play asks first unless it ships with the game");
        }
    }
}

static void padrec_rows(void)
{
    static const char k_clock_tag[] = { 'm', 'f', 'g' };   /* PadrecStatus.clock */
    PadrecStatus st;
    const char *env = padrec_env_driven();
    char dir[FB_PATH_MAX];
    int on = enhance_padrec_dir(dir, sizeof dir), rec, live;
    struct row *r;

    padrec_status(&st);
    if (st.serial != s_prf_serial || st.state != s_prf_state) {
        s_nprf = on ? enhance_padrec_list(s_prf, ENHANCE_PADREC_FILES) : 0;
        s_prf_serial = st.serial;
        s_prf_state = st.state;
    }
    rec = st.state == PADREC_REC || st.state == PADREC_ARMED_REC;
    live = padrec_live(st.state);
    if (s_pr_confirm) {
        padrec_confirm_rows();
        return;
    }
    if (s_pr_sub[0]) {
        padrec_file_rows(&st, env);
        return;
    }

    header("Session");
    r = row_add(R_INFO, -1, 0, "State");
    if (r) {
        if (st.serial && st.name[0])
            snprintf(r->value, sizeof r->value, "%s: %s", padrec_state_text(st.state), st.name);
        else
            snprintf(r->value, sizeof r->value, "%s", padrec_state_text(st.state));
        r->tint = live ? TINT_WARN : TINT_NONE;
    }
    if (env) {
        r = row_add(R_INFO, -1, 0, "Driven by");
        if (r) {
            snprintf(r->value, sizeof r->value, "%s", env);
            r->tint = TINT_WARN;
            snprintf(r->help, sizeof r->help,
                     "The command line drives the pad for this run: the page only reads");
        }
    }
    if (st.serial && st.state != PADREC_IDLE) {
        /* The raw counts, as the file and the [PADREC] lines have them. */
        char c = k_clock_tag[st.clock >= 0 && st.clock <= 2 ? st.clock : 0];
        if (st.total)
            info("Count", "%c%u of %c%u", c, (unsigned)st.count, c, (unsigned)st.total);
        else
            info("Count", "%c%u", c, (unsigned)st.count);
        if (st.nsteps)
            info("Step", "%d of %d", st.step, st.nsteps);
        if (st.full)
            info("Full", "the record reached its step cap and stopped");
        if (st.warn[0]) {
            r = row_add(R_INFO, -1, 0, "Warning");
            if (r) {
                snprintf(r->value, sizeof r->value, "%s", st.warn);
                r->tint = TINT_WARN;
            }
        }
    }

    header("New record");
    r = row_add(R_PADREC, PR_RECORD, 1, rec ? "Stop recording" : "Record");
    if (r) {
        if (!rec)
            snprintf(r->value, sizeof r->value, "%s",
                     enhance_padrec_start_on_close() ? "as the menu closes" : "now");
        r->dim = !rec && (env || !on || live);
        snprintf(r->help, sizeof r->help, "%s",
                 rec   ? "Ends the record and saves it"
                 : env ? "Read only while the command line drives the pad"
                 : !on ? "Off with RECOMP_CONFIG=none"
                 : live ? "Stop the playback first"
                        : "Records the pad into a new file, named after the time");
    }
    padrec_setup_row(env != NULL);
    if (s_pr_setup_on && !rec) {
        r = row_add(R_PADREC, PR_SETUP_REC, 1, "Play setup, then record");
        if (r) {
            r->dim = env || !on || live;
            snprintf(r->help, sizeof r->help, "%s",
                     env ? "Read only while the command line drives the pad"
                     : !on ? "Off with RECOMP_CONFIG=none"
                     : live ? "Stop the playback first"
                            : "The record starts at the setup's end and holds only yours");
        }
    }
    padrec_unmet_row();
    r = row_add(R_PADREC, PR_START, 1, "Start point");
    if (r) {
        if (s_name_on && s_name_for == NAME_START) {
            snprintf(r->value, sizeof r->value, "%.*s|%s", s_name_cur, s_name,
                     s_name + s_name_cur);
            r->tint = TINT_WARN;
        } else {
            snprintf(r->value, sizeof r->value, "%s", s_rec_start[0] ? s_rec_start : "none");
        }
        r->dim = env != NULL;
        snprintf(r->help, sizeof r->help,
                 "Where the game is when the record starts (\"2-1, first checkpoint\"): "
                 "kept in the file");
    }
    if (live && !rec) {
        r = row_add(R_PADREC, PR_STOP, 1, "Stop");
        if (r)
            snprintf(r->help, sizeof r->help, "Ends the playback; the pad is yours again");
    }
    if (!live && st.nsteps > 0) {
        r = row_add(R_PADREC, PR_AGAIN, 1, "Play again");
        if (r) {
            snprintf(r->value, sizeof r->value, "%s", st.name);
            r->dim = env != NULL;
            snprintf(r->help, sizeof r->help,
                     "The last playback again; go back to its start point first");
        }
    }

    header("Recordings");
    r = row_add(R_PADREC, PR_IMPORT, 1, "Import");
    if (r) {
        r->dim = env != NULL || !on;
        snprintf(r->help, sizeof r->help, "%s",
                 env ? "Read only while the command line drives the pad"
                 : !on ? "Off with RECOMP_CONFIG=none"
                       : "A .pad or a bug report (.zip), checked whole before anything is copied");
    }
    if (!on) {
        info("Folder", "off (RECOMP_CONFIG=none)");
    } else if (s_nprf < 0) {
        info("Folder", "cannot be read");
    } else if (!s_nprf) {
        r = row_add(R_INFO, -1, 0, "No recordings yet");
        if (r)
            snprintf(r->help, sizeof r->help, "Record makes one in %s", dir);
    }
    for (int i = 0; on && i < s_nprf; i++) {
        struct tm tm;
        time_t t = (time_t)s_prf[i].mtime;
        /* The session's name is the file's without its extension. */
        size_t nl = strlen(st.name);
        int playing = st.nsteps > 0 && live && nl && !strncmp(st.name, s_prf[i].name, nl)
                      && s_prf[i].name[nl] == '.';
        r = row_add(R_PADREC, PR_FILE + i, 1, s_prf[i].name);
        if (!r)
            break;
#ifdef _WIN32
        if (localtime_s(&tm, &t) != 0)
#else
        if (!localtime_r(&t, &tm))
#endif
            memset(&tm, 0, sizeof tm);
        if (playing)
            snprintf(r->value, sizeof r->value, "playing");
        else
            snprintf(r->value, sizeof r->value, "%04d-%02d-%02d %02d:%02d", tm.tm_year + 1900,
                     tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
        snprintf(r->help, sizeof r->help,
                 "A opens it: play, rename, export, delete, and its header");
    }
    header("Options");
    slot_rows(PAGE_RECORDINGS, -1);
}

/* A on a Recordings row: 1 when it was one. */
/* The open recording is the file a live record is writing: it is
 * incomplete, so rename, export and delete wait for its stop. */
static int padrec_writing_sub(const PadrecStatus *st)
{
    if ((st->state == PADREC_REC || st->state == PADREC_ARMED_REC)
        && !strcmp(s_pr_sub, enhance_padrec_last())) {
        status("Stop the record first");
        return 1;
    }
    return 0;
}

static int padrec_event(const struct row *r, int ok)
{
    char why[160];
    const char *env;
    unsigned armed;
    PadrecStatus st;

    if (r->type != R_PADREC)
        return 0;
    if (!ok)
        return 1;
    env = padrec_env_driven();
    padrec_status(&st);
    armed = enhance_padrec_start_on_close() ? PADREC_ARMED : 0u;
    why[0] = 0;
    /* Read only: a recording's page and its export still open. */
    if (env && r->ref != PR_STOP && r->ref != PR_EXPORT && r->ref != PR_DEL_NO
        && r->ref != PR_ACT_NO && r->ref != PR_NOTE && r->ref != PR_REPORT
        && r->ref < PR_FILE) {
        status("Read only: %s drives the pad", env);
        return 1;
    }
    switch (r->ref) {
    case PR_IMPORT:
        files_browse(FBJ_PADREC_IMPORT);
        return 1;
    case PR_PLAY:
        if (padrec_live(st.state)) {
            status("Stop the %s first", st.nsteps > 0 ? "playback" : "record");
        } else if (!enhance_padrec_playable(s_pr_info, s_pr_info_rc, s_pr_info_why, why,
                                            sizeof why)) {
            status("Play: %s", why);
        } else {
            padrec_go(PR_PLAY, 0);
        }
        break;
    case PR_SETUP:
        padrec_setup_next();
        break;
    case PR_SETUP_REC:
        if (padrec_live(st.state))
            status("Stop the %s first", st.nsteps > 0 ? "playback" : "record");
        else
            padrec_go(PR_SETUP_REC, 0);
        break;
    case PR_ACT_NO:
        padrec_back();
        return 1;
    case PR_ACT_YES:
        padrec_go(s_pr_confirm, 1);
        break;
    case PR_REQ_ON:
        switch (enhance_padrec_require_on(s_pr_unmet, why, sizeof why)) {
        case -1:
            status("Not turned on: %s", why);
            break;
        case 0:
            status("%s is on: Play again", s_pr_unmet);
            s_pr_unmet[0] = 0;
            break;
        default:
            status("%s is on at the next start: restart, then Play", s_pr_unmet);
            s_pr_unmet[0] = 0;
            break;
        }
        break;
    case PR_RENAME:
        if (padrec_writing_sub(&st))
            return 1;
        if (!s_name_on) {
            char stem[sizeof s_name];
            /* The stem: fb_name_check puts ".pad" back. */
            snprintf(stem, sizeof stem, "%.*s", (int)(strlen(s_pr_sub) - 4), s_pr_sub);
            name_begin(NAME_PADREC, stem);
        }
        return 1;
    case PR_NOTE:
        if (!s_name_on)
            name_begin(NAME_NOTE, s_pr_note);
        return 1;
    case PR_REPORT:
        if (padrec_writing_sub(&st))
            return 1;
        files_browse(FBJ_PADREC_REPORT);
        return 1;
    case PR_EXPORT:
        if (padrec_writing_sub(&st))
            return 1;
        files_browse(FBJ_PADREC_EXPORT);
        return 1;
    case PR_DELETE:
        if (padrec_writing_sub(&st))
            return 1;
        s_pr_del = 1;
        s_sel[PAGE_RECORDINGS] = 0;
        return 1;
    case PR_DEL_NO:
        padrec_back();
        return 1;
    case PR_DEL_YES:
        s_pr_del = 0;
        if (enhance_padrec_delete(s_pr_sub, why, sizeof why) < 0) {
            status("Not deleted: %s", why);
            s_sel[PAGE_RECORDINGS] = 0;
            return 1;
        }
        status("Deleted %s", s_pr_sub);
        padrec_back();
        return 1;
    case PR_RECORD:
        if (st.state == PADREC_REC || st.state == PADREC_ARMED_REC) {
            padrec_record_stop();
            status(st.state == PADREC_REC ? "Saved %s" : "Record cancelled", st.name);
        } else if (padrec_live(st.state)) {
            status("Stop the playback first");
        } else if (enhance_padrec_record(armed != 0, s_rec_start, why, sizeof why) < 0) {
            status("Record: %s", why);
        } else {
            status(armed ? "Records from when the menu closes" : "Recording");
        }
        break;
    case PR_START:
        if (!s_name_on)
            name_begin(NAME_START, s_rec_start);
        break;
    case PR_STOP:
        padrec_stop();
        status("Stopped");
        break;
    case PR_AGAIN:
        if (enhance_padrec_again(armed != 0, why, sizeof why) < 0)
            status("Play again: %s", why);
        else
            status(armed ? "Plays when the menu closes: go back to the start point first"
                         : "Playing again");
        break;
    default:
        if (r->ref < PR_FILE || r->ref - PR_FILE >= s_nprf)
            break;
        s_pr_back_sel = s_sel[PAGE_RECORDINGS];
        padrec_sub_open(s_prf[r->ref - PR_FILE].name);
        s_sel[PAGE_RECORDINGS] = 0;
        s_scroll[PAGE_RECORDINGS] = 0;
        return 1;
    }
    padrec_relist();
    return 1;
}

/* ---- the state machine ---------------------------------------------------- */

static void stats_page_use(void)
{
    int want = s_state == ST_OPEN && (s_page == PAGE_STATS || s_page == PAGE_DEBUG);
    if (want != s_stats_on) {
        nv2a_stats_use(NV2A_STATS_PAGE, want);
        s_stats_on = want;
        s_rate_t0 = 0;
    }
}

static void snapshot_use(int on)
{
    if (on != s_snap_on) {
        nv2a_tex_pack_snapshot_want(on);
        s_snap_on = on;
    }
}

int enhance_menu_open(uint64_t now_ms)
{
    s_now = now_ms;
    scale_top();
    if (!s_built)
        build_slots();
    else {
        int i = slot_find("textures.pack");
        pack_choices(i >= 0 ? s_slot[i].cur : NULL);
    }
    shaders_check();
    /* What changed elsewhere since (the stats action, a mod's toggle)
     * shows as it is now; a change of the menu's own waits for Save. */
    for (int i = 0; i < s_nslot; i++) {
        struct slot *s = &s_slot[i];
        slot_off(s);
        if (!slot_unsaved(s)) {
            slot_read(s);
            memcpy(s->base, s->cur, sizeof s->base);
        }
    }
    /* Bindings likewise: a mod registers its actions late, and another
     * path (a title's rebind) may move one between two opens. */
    for (int id = 0; id < enhance_action_count() && id < ENHANCE_ACTIONS_MAX; id++)
        if (!binds_dirty(id))
            abase_take(id);
    s_state = ST_OPEN;
    enhance_input_menu_hold(1);
    /* The game's forces stop while the menu is open (D7, Q3); the Wheel
     * page's test pulses still play. */
    xbox_FfbMute(XBOX_FFB_MUTE_MENU, 1);
    /* D3: the focus starts in the content, as before; the pointer's place
     * now is no motion, so a resting mouse takes nothing. */
    focus_to(MENU_FOCUS_CONTENT);
    s_rail_cur = s_page;
    s_free_scroll = 0;
    s_drag_row = -1;
    s_hover_row = -1;
    s_hb_hover = s_hb_press = -1;
    s_rail_hover = 0;
    s_sb_grab = -1;
    s_pane_top = 0;
    {
        struct xbox_pointer pt;
        xbox_InputPointerTake(&pt);
        s_ptr_seq = pt.seq;
        s_ptr_placed = pt.placed;
        s_ptr_ax = s_ptr_x = pt.x;
        s_ptr_ay = s_ptr_y = pt.y;
        s_ptr_btn = pt.buttons;
    }
    {
        /* The device that opened it leads: a pad held (the chord), a key
         * down (F10), else the pad when one is connected. */
        uint32_t all = 0;
        for (int p = 0; p < PORTS; p++)
            all |= s_held[p];
        s_mouse = 0;
        s_kbd = all ? 0 : any_key_down() ? 1 : !xbox_InputIsConnected(0);
        if (!all && any_key_down())
            s_kbd_seen = 1;
        MTRACE("open device %s\n", k_dev_name[menu_device()]);
    }
    xbox_InputMouseCursorHide(1);
    s_dlg.on = 0;
    s_rel_armed = s_rel_taint = 0;
    cap_phase(CAP_OFF);
    name_end();
    sh_reset_state();
    files_close();
    /* The folder may have changed while the menu was shut (a record
     * ended, a file copied in): the list is read again. */
    padrec_sub_close();
    padrec_relist();
    /* The profiles folder is read when the page shows, never before. */
    if (s_page == PAGE_SHADERS)
        shader_edit_refresh();
    /* One new number for the released pad, far from the real sequence: a
     * pad that changed once while the menu was open would otherwise come
     * back on this same number, and a title that skips a repeated number
     * would miss that real state (a stick held through the close). */
    for (int p = 0; p < PORTS; p++)
        s_fpkt[p] = s_pkt[p] + 0x40000000u;
    snapshot_use(1);
    stats_page_use();
    s_need_draw = 1;
    return 1;
}

void enhance_menu_close(void)
{
    if (s_state != ST_OPEN)
        return;
    s_state = ST_CLOSING;
    xbox_JoyListen(0);
    xbox_InputMouseCursorHide(0);
    enhance_input_menu_hold(0);
    xbox_FfbMute(XBOX_FFB_MUTE_MENU, 0);
    s_close_t = s_now;
    s_dlg.on = 0;
    cap_phase(CAP_OFF);
    name_end();
    snapshot_use(0);
    stats_page_use();
    nv2a_overlay_hide(NV2A_OVL_MENU);
}

/* ---- the touch layout editor (touch-layout-editor D6) ---- */

static void keys_latch(void);
static int key_edge(int vk);

static uint32_t held_all(void)
{
    uint32_t all = 0;
    for (int p = 0; p < PORTS; p++)
        all |= s_held[p];
    return all;
}

/* The menu out of sight for the editor: its layer hidden, the cursor back
 * for the mouse that edits, the bindings quiet. What is held now is no
 * press in the editor. */
static void touch_to_edit_state(void)
{
    s_dlg.on = 0;
    cap_phase(CAP_OFF);
    name_end();
    s_state = ST_TOUCH_EDIT;
    xbox_JoyListen(0);
    xbox_InputMouseCursorHide(0);
    snapshot_use(0);
    stats_page_use();
    nv2a_overlay_hide(NV2A_OVL_MENU);
    enhance_actions_quiet(1);
    keys_latch();
    s_prev_held = held_all();
}

static void touch_edit_enter(void)
{
    const char *why = NULL;
    if (!enhance_touch_editable(&why)) {
        status("%s", why ? why : "The editor cannot open now");
        return;
    }
    if (enhance_touch_edit_begin() < 0) {
        status("The editor is still closing; try again");
        return;
    }
    touch_to_edit_state();
}

/* The edit is over: the menu closes through ST_CLOSING, so a held press
 * never reaches the game. */
static void touch_edit_leave(void)
{
    s_state = ST_CLOSING;
    enhance_actions_quiet(0);
    enhance_input_menu_hold(0);
    s_close_t = s_now;
}

/* The editor asked for the Add or Layouts view: the menu opens on it. */
static void touch_view_open(int view, uint64_t now_ms)
{
    enhance_actions_quiet(0);
    enhance_menu_open(now_ms);
    keys_latch();
    s_prev_held = held_all();
    s_page = PAGE_CONTROLS;
    s_rail_cur = s_page;
    s_touch_view = view;
    s_touch_from_edit = 1;
    s_touch_conf = 0;
    s_sel[PAGE_CONTROLS] = 0;
    s_scroll[PAGE_CONTROLS] = 0;
    touch_relist();
    s_need_draw = 1;
}

/* Back from a view to the editor; cmd is sent first (RESUME, or none when
 * an ADD or a REPLACE already brings it back). */
static void touch_view_to_edit(int resume)
{
    if (resume)
        enhance_touch_edit_resume();
    s_touch_view = TV_NONE;
    s_touch_from_edit = 0;
    s_touch_conf = 0;
    s_sel[PAGE_CONTROLS] = s_touch_back_sel;
    s_scroll[PAGE_CONTROLS] = s_touch_back_scroll;
    enhance_input_menu_hold(1);
    touch_to_edit_state();
}

/* ST_TOUCH_EDIT's step: keys and the pad as commands, then the result. */
static void touch_edit_step(uint64_t now_ms)
{
    static const struct { int vk, cmd, dx, dy; } k_keys[] = {
        { 0x1B, XBOX_TOUCH_EC_CANCEL, 0, 0 }, { 0x0D, XBOX_TOUCH_EC_DONE, 0, 0 },
        { 0x2E, XBOX_TOUCH_EC_REMOVE, 0, 0 }, { 0x08, XBOX_TOUCH_EC_REMOVE, 0, 0 },
        { 0x25, XBOX_TOUCH_EC_NUDGE, -1, 0 }, { 0x27, XBOX_TOUCH_EC_NUDGE, 1, 0 },
        { 0x26, XBOX_TOUCH_EC_NUDGE, 0, -1 }, { 0x28, XBOX_TOUCH_EC_NUDGE, 0, 1 },
    };
    static const struct { int src, cmd, dx, dy; } k_pad[] = {
        { INPUT_SRC_EAST, XBOX_TOUCH_EC_CANCEL, 0, 0 },
        { INPUT_SRC_START, XBOX_TOUCH_EC_DONE, 0, 0 },
        { INPUT_SRC_DPAD_LEFT, XBOX_TOUCH_EC_NUDGE, -1, 0 },
        { INPUT_SRC_DPAD_RIGHT, XBOX_TOUCH_EC_NUDGE, 1, 0 },
        { INPUT_SRC_DPAD_UP, XBOX_TOUCH_EC_NUDGE, 0, -1 },
        { INPUT_SRC_DPAD_DOWN, XBOX_TOUCH_EC_NUDGE, 0, 1 },
    };
    uint32_t all = held_all(), edge = all & ~s_prev_held;
    /* menu.open (the touch button's request, Android's Back) is Cancel;
     * its key bindings are quiet here, and Esc is Cancel anyway. */
    if (enhance_actions_menu_request())
        enhance_touch_edit_cancel();
    for (unsigned i = 0; i < sizeof k_keys / sizeof k_keys[0]; i++)
        if (key_edge(k_keys[i].vk))
            enhance_touch_edit_command(k_keys[i].cmd, k_keys[i].dx, k_keys[i].dy);
    for (unsigned i = 0; i < sizeof k_pad / sizeof k_pad[0]; i++)
        if (edge & (1u << k_pad[i].src))
            enhance_touch_edit_command(k_pad[i].cmd, k_pad[i].dx, k_pad[i].dy);
    keys_latch();
    s_prev_held = all;
    switch (enhance_touch_edit_poll()) {
    case ENHANCE_TOUCH_EDIT_END:
        touch_edit_leave();
        break;
    case ENHANCE_TOUCH_EDIT_ADD:
        touch_view_open(TV_ADD, now_ms);
        break;
    case ENHANCE_TOUCH_EDIT_LAYOUTS:
        touch_view_open(TV_LAYOUTS, now_ms);
        break;
    default:
        break;
    }
}

/* B in a touch view: one level up; 1 when it was one. */
static int touch_back(void)
{
    if (!s_touch_view)
        return 0;
    if (s_touch_conf) {
        s_touch_conf = 0;
    } else if (s_touch_view == TV_ONE) {
        s_touch_view = TV_LAYOUTS;
        s_sel[PAGE_CONTROLS] = 0;
        s_scroll[PAGE_CONTROLS] = 0;
    } else if (s_touch_from_edit) {
        touch_view_to_edit(1);
    } else {
        s_touch_view = TV_NONE;
        s_sel[PAGE_CONTROLS] = s_touch_back_sel;
        s_scroll[PAGE_CONTROLS] = s_touch_back_scroll;
    }
    s_need_draw = 1;
    return 1;
}

/* A typed layout name, for Save as new or Rename: 1 kept, 0 refused (the
 * field stays open with the reason). */
static int touch_name_keep(const char *typed)
{
    char msg[160], slug[TOUCH_LAYOUT_NAME_MAX + 1];
    int self = s_name_for == NAME_TOUCH_RENAME && s_touch_pick < s_ntl ? s_touch_pick : -1;
    if (!shader_profile_name_ok(typed) || !shader_profile_slug(typed, slug, sizeof slug)) {
        status("Not a layout name: use letters or digits");
        return 0;
    }
    for (int i = 0; i < s_ntl; i++)
        if (i != self && s_tl[i].kind == ENHANCE_TOUCH_LAY_SAVED && !strcmp(s_tl[i].slug, slug)) {
            status("A layout has that name: %s", s_tl[i].name);
            return 0;
        }
    msg[0] = 0;
    if (s_name_for == NAME_TOUCH_NEW) {
        if (enhance_touch_save_as_new(typed, msg, sizeof msg) < 0) {
            status("%s", msg);
            return 0;
        }
        nv2a_overlay_toast("%s", msg);
        /* The editor goes on with the saved layout (its REPLACE). */
        name_end();
        touch_view_to_edit(0);
        return 1;
    }
    if (self < 0 || enhance_touch_rename(&s_tl[self], typed, msg, sizeof msg) < 0) {
        status("%s", msg[0] ? msg : "Cannot rename that layout");
        return 0;
    }
    status("%s", msg);
    /* The list again: the renamed layout sorts to its new place. */
    touch_relist();
    s_touch_view = TV_LAYOUTS;
    s_sel[PAGE_CONTROLS] = 0;
    s_scroll[PAGE_CONTROLS] = 0;
    s_need_draw = 1;
    return 1;
}

static int touch_event(const struct row *r, int ok)
{
    char msg[160];
    const struct enhance_touch_layout_row *l;
    if (r->type != R_TOUCH)
        return 0;
    if (!ok)
        return 1;
    msg[0] = 0;
    switch (r->ref) {
    case TR_OPEN_LAYOUTS:
        s_touch_back_sel = s_sel[PAGE_CONTROLS];
        s_touch_back_scroll = s_scroll[PAGE_CONTROLS];
        s_touch_view = TV_LAYOUTS;
        s_touch_from_edit = 0;
        s_sel[PAGE_CONTROLS] = 0;
        s_scroll[PAGE_CONTROLS] = 0;
        touch_relist();
        return 1;
    case TR_EDIT:
        s_touch_back_sel = s_sel[PAGE_CONTROLS];
        s_touch_back_scroll = s_scroll[PAGE_CONTROLS];
        touch_edit_enter();
        return 1;
    case TR_BACK_EDIT:
        touch_view_to_edit(1);
        return 1;
    case TR_SAVE_NEW:
        if (!enhance_touch_layouts_ok())
            status("Layouts need a config folder");
        else
            name_begin(NAME_TOUCH_NEW, "");
        return 1;
    default:
        break;
    }
    if (r->ref >= TR_ADD_ACT || (r->ref >= TR_ADD_IN && r->ref < TR_ADD_IN + XBOX_TOUCH_IN_COUNT)) {
        int ac = r->ref >= TR_ADD_ACT;
        if (enhance_touch_edit_add(ac ? XBOX_TOUCH_IN_ACTION : r->ref - TR_ADD_IN,
                                   ac ? enhance_action_name(r->ref - TR_ADD_ACT) : NULL) < 0) {
            status("The editor is busy; try again");
            return 1;
        }
        /* The ADD brings the editor back with the new control selected. */
        touch_view_to_edit(0);
        return 1;
    }
    if (r->ref >= TR_ROW && r->ref < TR_ADD_IN) {
        s_touch_pick = r->ref - TR_ROW;
        s_touch_view = TV_ONE;
        s_touch_conf = 0;
        s_sel[PAGE_CONTROLS] = 0;
        s_scroll[PAGE_CONTROLS] = 0;
        return 1;
    }
    if (s_touch_pick >= s_ntl)
        return 1;
    l = &s_tl[s_touch_pick];
    switch (r->ref) {
    case TR_LOAD:
        if (r->dim) {
            status("%s", r->help);
            break;
        }
        if (s_touch_from_edit && enhance_touch_edit_unsaved() && s_touch_conf != TR_LOAD) {
            s_touch_conf = TR_LOAD;
            break;
        }
        s_touch_conf = 0;
        if (enhance_touch_load(l, msg, sizeof msg) < 0) {
            status("%s", msg);
            break;
        }
        if (s_touch_from_edit) {
            /* The REPLACE brings the editor back on it. */
            nv2a_overlay_toast("%s", msg);
            touch_view_to_edit(0);
            return 1;
        }
        status("%s", msg);
        touch_relist();
        s_touch_view = TV_LAYOUTS;
        break;
    case TR_DUP:
        if (enhance_touch_duplicate(l, msg, sizeof msg) < 0)
            status("%s", msg);
        else
            status("%s", msg);
        touch_relist();
        s_touch_view = TV_LAYOUTS;
        break;
    case TR_RENAME:
        if (r->dim)
            status("%s", r->help);
        else
            name_begin(NAME_TOUCH_RENAME, l->name);
        break;
    case TR_DEL:
        if (r->dim) {
            status("%s", r->help);
            break;
        }
        if (s_touch_conf != TR_DEL) {
            s_touch_conf = TR_DEL;
            break;
        }
        s_touch_conf = 0;
        enhance_touch_delete(l, msg, sizeof msg);
        status("%s", msg);
        touch_relist();
        s_touch_view = TV_LAYOUTS;
        s_sel[PAGE_CONTROLS] = 0;
        break;
    default:
        break;
    }
    s_need_draw = 1;
    return 1;
}

int enhance_menu_is_open(void)
{
    return __atomic_load_n(&s_state, __ATOMIC_RELAXED) == ST_OPEN;
}

/* A section, from the rail or LB/RB (D6). Each page keeps its own state
 * across the switch, as it was left: the selected row and the scroll
 * (s_sel, s_scroll), a mod's page, the Shaders sub-list, the browser's
 * folder and a recording's page, so LB then RB comes back to the same
 * place. Only what waits on an answer drops: a confirm reads as No, and
 * a name being typed is dropped. */
static int rail_step(int p, int d);

/* The page d steps from p along the rail, hidden pages stepped over. */
static int rail_next(int p, int d)
{
    return rail_step(p, d);
}

static void page_to(int p)
{
    p = (p % PAGE_COUNT + PAGE_COUNT) % PAGE_COUNT;
    if (!page_shown(p))
        p = rail_step(p, 1);
    s_page = p;
    s_free_scroll = 0;
    name_end();
    s_sh_conf = 0;
    s_sh_want = 0;
    if (s_fb_view == FBV_ASK) {
        fb_export_answer(&s_fbx, 0);
        s_fb_view = FBV_BROWSE;
    }
    s_pr_del = 0;
    s_pr_confirm = 0;
    if (p == PAGE_SHADERS)
        shader_edit_refresh();
    if (p == PAGE_RECORDINGS)
        padrec_relist();
    stats_page_use();
}

/* The rail's cursor d shown sections from p, round. */
static int rail_pos(int p)
{
    for (int k = 0; k < PAGE_COUNT; k++)
        if (k_rail[k] == p)
            return k;
    return 0;
}

static int rail_step(int p, int d)
{
    int k = rail_pos(p);
    for (int i = 0; i < PAGE_COUNT; i++) {
        k = (k + d + PAGE_COUNT) % PAGE_COUNT;
        if (page_shown(k_rail[k]))
            break;
    }
    return k_rail[k];
}

static void change_slot(struct slot *s, int dir, int ok)
{
    const struct enhance_item *it = s->it;
    char v[VAL_MAX];
    if (s->env) {
        if (s->envname)
            status("Set by %s", s->envname);
        else
            status("Set by the environment");
        return;
    }
    if (s->off) {
        status("%s", s->off);
        return;
    }
    switch (it->kind) {
    case ENHANCE_ITEM_TOGGLE:
        slot_set(s, on_text(s->cur) ? "false" : "true");
        break;
    case ENHANCE_ITEM_CHOICE: {
        int n = 0, i;
        if (!it->choices || !it->choices[0])
            return;
        while (it->choices[n])
            n++;
        i = index_of(it->choices, s->cur);
        i = i < 0 ? (dir < 0 ? n - 1 : 0) : (i + (dir < 0 ? -1 : 1) + n) % n;
        slot_set(s, it->choices[i]);
        break;
    }
    case ENHANCE_ITEM_RANGE: {
        double x = atof(s->cur), step = it->step > 0 ? it->step : 1;
        x += dir < 0 ? -step : step;
        if (x > it->hi + 1e-9)
            x = ok ? it->lo : it->hi;
        if (x < it->lo - 1e-9)
            x = it->lo;
        snprintf(v, sizeof v, "%g", x);
        slot_set(s, v);
        break;
    }
    case ENHANCE_ITEM_ACTION:
        if (ok && it->set)
            it->set(it, NULL);
        break;
    default:
        break;
    }
    if (item_restart(it) && it->kind != ENHANCE_ITEM_ACTION)
        status("%s applies at restart", it->label);
}

/* X on a captured control: its last binding goes, but one stays, or the
 * control could never be moved again. */
static void ctl_drop_last(const struct row *r)
{
    int m = r->ref >> 8, n;
    uint32_t k = (uint32_t)(r->ref & 0xff);
    bind_list l;
    const char *t[ENHANCE_ACTION_BINDS];
    if (xbox_mod_control_forced(m, k)) {
        status("%s: set by its env row", r->label);
        return;
    }
    n = xbox_mod_control_bindings(m, k, l, ENHANCE_ACTION_BINDS, NULL);
    if (n <= 1) {
        status("%s keeps one binding: bind another first", r->label);
        return;
    }
    for (int b = 0; b < n - 1; b++)
        t[b] = l[b];
    xbox_mod_control_set_bindings(m, k, t, n - 1);
    status("%s: %s dropped", r->label, l[n - 1]);
}

static void clear_binding(int id)
{
    const char *name = enhance_action_name(id);
    if (name && !strcmp(name, "menu.open")) {
        status("menu.open keeps a binding: the menu could not open again");
        return;
    }
    if (id >= 0 && id < ENHANCE_ACTIONS_MAX && !s_abase_have[id])
        abase_take(id);
    enhance_action_set_bindings(id, NULL, 0);
    status("%s: unbound", enhance_action_label(id));
}

/* X or Delete on a setting: its stock value, staged as any change. */
static void clear_slot(struct slot *s)
{
    char stock[VAL_MAX];
    if (s->it->kind == ENHANCE_ITEM_INFO || s->it->kind == ENHANCE_ITEM_ACTION)
        return;
    if (s->env) {
        status("Set by %s", s->envname ? s->envname : "the environment");
        return;
    }
    if (s->off) {
        status("%s", s->off);
        return;
    }
    if (!slot_stock(s, stock, sizeof stock) || vals_same(s->it, stock, s->cur))
        return;
    slot_set(s, stock);
    status("%s: reset to default (%s)", s->it->label, stock);
}

/* After a chain edit: a bundled preset or a path forked into a profile
 * of its own, which the status names; a refusal says why. */
static void sh_after(int rc, int kind_before, const char *msg)
{
    const struct shader_edit_entry *e = shader_edit_entry(shader_edit_active());
    if (rc < 0) {
        if (msg[0])
            status("%s", msg);
        return;
    }
    if (kind_before != SHADER_EDIT_USER && e && e->kind == SHADER_EDIT_USER)
        status("Now editing %s; Save writes it", e->name);
}

static void sh_action(int act, int stage)
{
    const struct shader_edit_entry *e = shader_edit_entry(shader_edit_active());
    int kind = e ? e->kind : SHADER_EDIT_OFF, rc;
    char msg[SHADER_PROFILE_ERR_MAX * 2];
    msg[0] = 0;
    switch (act) {
    case ACT_NEW:
    case ACT_DUP:
        rc = shader_edit_new(act == ACT_DUP, msg, sizeof msg);
        if (rc < 0 && msg[0]) {
            status("%s", msg);
        } else if (rc >= 0) {
            e = shader_edit_entry(shader_edit_active());
            status("%s: new, Save writes it", e->name);
            sh_select(R_PROFILE, -1);
        }
        break;
    case ACT_DEL:
        shader_edit_delete(msg, sizeof msg);
        if (msg[0])
            status("%s", msg);
        sh_select(R_PROFILE, -1);
        break;
    case ACT_UP:
    case ACT_DOWN:
        rc = shader_edit_move(stage, act == ACT_UP ? -1 : 1, msg, sizeof msg);
        sh_after(rc, kind, msg);
        if (rc >= 0) {
            int to = stage + (act == ACT_UP ? -1 : 1);
            e = shader_edit_entry(shader_edit_active());
            if (to >= 0 && to < e->nstages)
                s_sh_sub = to;
        }
        break;
    case ACT_REMOVE:
        rc = shader_edit_remove(stage, msg, sizeof msg);
        sh_after(rc, kind, msg);
        if (rc >= 0) {
            e = shader_edit_entry(shader_edit_active());
            s_sh_sub = SH_MAIN;
            sh_select(R_STAGE, stage < e->nstages ? stage : e->nstages - 1);
            if (kind == SHADER_EDIT_USER)
                status("Stage removed; Save keeps it");
        }
        break;
    case ACT_RESET_STAGE:
        shader_edit_reset_stage(stage);
        status("%s: preset values; Save keeps it", e->stage[stage]);
        break;
    default:
        break;
    }
}

/* One Shaders page row's Left, Right or OK: 1 when it was one. */
static int sh_event(const struct row *r, int dir, int ok)
{
    const struct shader_edit_entry *e = shader_edit_entry(shader_edit_active());
    char msg[SHADER_PROFILE_ERR_MAX * 2];
    int kind = e->kind, rc;
    msg[0] = 0;
    switch (r->type) {
    case R_PROFILE:
        if (shader_edit_step(dir, msg, sizeof msg) < 0 && msg[0])
            status("%s", msg);
        sh_reset_state();
        return 1;
    case R_STAGE:
        if (ok && sh_confirming(R_STAGE, r->ref)) {
            s_sh_conf = 0;
            sh_action(ACT_REMOVE, r->ref);
        } else if (ok) {
            s_sh_sub = r->ref;
            s_sel[PAGE_SHADERS] = 0;
            s_scroll[PAGE_SHADERS] = 0;
        } else {
            int to = r->ref + dir;
            if (to < 0 || to >= e->nstages)
                return 1;
            rc = shader_edit_move(r->ref, dir, msg, sizeof msg);
            sh_after(rc, kind, msg);
            if (rc >= 0)
                sh_select(R_STAGE, to);
        }
        return 1;
    case R_ADD:
        if (!ok)
            return 1;
        if (shader_edit_add_full(msg, sizeof msg)) {
            status("%s", msg);
            return 1;
        }
        s_sh_sub = SH_ADD;
        s_sel[PAGE_SHADERS] = 0;
        s_scroll[PAGE_SHADERS] = 0;
        return 1;
    case R_PICK:
        if (!ok || r->ref < 0 || r->ref >= s_npick)
            return 1;
        rc = shader_edit_add(s_pick[r->ref], msg, sizeof msg);
        sh_after(rc, kind, msg);
        if (rc >= 0) {
            e = shader_edit_entry(shader_edit_active());
            s_sh_sub = SH_MAIN;
            sh_select(R_STAGE, e->nstages - 1);
            if (kind == SHADER_EDIT_USER)
                status("%s added; Save keeps it", s_pick[r->ref]);
        }
        return 1;
    case R_ACT:
        if (!ok)
            return 1;
        if (r->dim) {
            /* The help names the var; the status repeats it at the press. */
            if (shader_edit_forced())
                status("Set by %s", shader_edit_forced());
            return 1;
        }
        if (r->ref == ACT_DEL || r->ref == ACT_REMOVE) {
            if (!sh_confirming(R_ACT, r->ref)) {
                if (r->ref == ACT_REMOVE && e->nstages <= 1) {
                    status("The last stage stays: pick Off instead");
                    return 1;
                }
                s_sh_conf = 1;
                s_sh_conf_type = R_ACT;
                s_sh_conf_ref = r->ref;
                return 1;
            }
            s_sh_conf = 0;
        }
        sh_action(r->ref, s_sh_sub);
        return 1;
    case R_NAME:
        if (ok && shader_edit_forced())
            status("Set by %s", shader_edit_forced());
        else if (ok)
            name_begin(NAME_RENAME, e->name);
        return 1;
    case R_PRESET:
        if (ok) {
            shader_edit_reset_values();
            status("%s: preset values; Save keeps it", e->name);
        }
        return 1;
    default:
        return 0;
    }
}

/* ---- revert, the row markers and the unsaved-changes dialog (D9, D10) --- */

void enhance_menu_revert(void)
{
    for (int i = 0; i < s_nslot; i++) {
        struct slot *s = &s_slot[i];
        char v[VAL_MAX];
        if (!slot_saveable(s) || !slot_unsaved(s))
            continue;
        /* Through set(), as a change in the menu: a live item shows the
         * old value now, a RESTART one records it for the next start. */
        memcpy(v, s->base, sizeof v);
        slot_set(s, v);
    }
    for (int id = 0; id < enhance_action_count() && id < ENHANCE_ACTIONS_MAX; id++) {
        const char *t[ENHANCE_ACTION_BINDS];
        if (!binds_dirty(id))
            continue;
        for (int k = 0; k < s_abase_n[id]; k++)
            t[k] = s_abase[id][k];
        enhance_action_set_bindings(id, t, s_abase_n[id]);
    }
    for (int m = 0; m < xbox_mod_count(); m++)
        for (uint32_t k = 0; k < ctl_count(m); k++)
            xbox_mod_control_revert(m, k);
    nv2a_present_chain_override_revert();
    shader_edit_revert();
    sh_reset_state();
    enhance_joy_revert();
    /* An import's kept keys were never written: dropped with the rest. */
    s_nkept = 0;
    s_need_draw = 1;
}

static int slot_state(const struct slot *s)
{
    char stock[VAL_MAX];
    int st = 0;
    if (s->it->kind == ENHANCE_ITEM_INFO || s->it->kind == ENHANCE_ITEM_ACTION)
        return 0;
    if (s->env || s->off)
        st |= ENHANCE_ROW_FORCED;
    else if (slot_saveable(s) && slot_unsaved(s))
        st |= ENHANCE_ROW_UNSAVED;
    if (slot_stock(s, stock, sizeof stock) && !vals_same(s->it, stock, s->cur))
        st |= ENHANCE_ROW_NONDEFAULT;
    return st;
}

static int row_state(const struct row *r)
{
    int st = 0;
    switch (r->type) {
    case R_SLOT:
        return slot_state(&s_slot[r->ref]);
    case R_MOD: {
        int t = toggle_slot(r->ref);
        return t < 0 ? 0 : slot_state(&s_slot[t]);
    }
    case R_BIND: {
        bind_list cur, stock;
        int nc = enhance_action_bindings(r->ref, cur, ENHANCE_ACTION_BINDS);
        int ns = action_stock(r->ref, stock);
        if (enhance_action_source(r->ref, NULL, 0) == ENHANCE_ACT_SRC_ENV)
            st |= ENHANCE_ROW_FORCED;
        else if (binds_dirty(r->ref))
            st |= ENHANCE_ROW_UNSAVED;
        if (!same_binds(cur, nc, stock, ns))
            st |= ENHANCE_ROW_NONDEFAULT;
        return st;
    }
    case R_CTL: {
        int m = r->ref >> 8;
        uint32_t k = (uint32_t)(r->ref & 0xff);
        if (xbox_mod_control_forced(m, k))
            st |= ENHANCE_ROW_FORCED;
        else if (xbox_mod_control_dirty(m, k))
            st |= ENHANCE_ROW_UNSAVED;
        if (xbox_mod_control_key(m, k) && !xbox_mod_control_is_stock(m, k))
            st |= ENHANCE_ROW_NONDEFAULT;
        return st;
    }
    case R_JOY:
        if (r->ref >= 0 && r->ref < s_njrow && enhance_joy_dirty(s_jrow[r->ref]))
            st |= ENHANCE_ROW_UNSAVED;
        return st;
    case R_JOYP:
        if (enhance_joy_dirty(s_joy_key))
            st |= ENHANCE_ROW_UNSAVED;
        return st;
    case R_WHEEL:
        if (WR_KIND(r->ref) == WK_SCOPE ? enhance_joy_ffb_scope() != !!enhance_cfg_bool(
                "overlay.ffb_scope", 0) : enhance_joy_dirty(s_wheel_key))
            st |= ENHANCE_ROW_UNSAVED;
        return st;
    case R_PARAM: {
        const struct nv2a_present_param *p = &s_ptab[r->ref];
        float v = p->initial;
        nv2a_present_chain_param_get(p->name, &v);
        if (nv2a_present_chain_param_dirty(p->name))
            st |= ENHANCE_ROW_UNSAVED;
        if (fabs((double)v - p->initial) >= param_step(p) / 2)
            st |= ENHANCE_ROW_NONDEFAULT;
        return st;
    }
    case R_PROFILE: {
        const struct shader_edit_entry *e = shader_edit_entry(shader_edit_active());
        if (shader_edit_forced())
            st |= ENHANCE_ROW_FORCED;
        else if (shader_edit_choice_dirty() || shader_edit_dirty(shader_edit_active()))
            st |= ENHANCE_ROW_UNSAVED;
        if (e && e->kind != SHADER_EDIT_OFF)
            st |= ENHANCE_ROW_NONDEFAULT;
        return st;
    }
    default:
        return 0;
    }
}

/* Whether a running mod's link row shows an unsaved toolkit slot. */
static int link_unsaved(void)
{
    for (int m = 0; m < xbox_mod_count(); m++) {
        const struct xbox_mod_desc *d = xbox_mod_desc_of(m);
        if (!d || xbox_mod_state(m) == XBOX_MOD_FAILED)
            continue;
        for (uint32_t k = 0; k < d->n_settings; k++) {
            int i = d->settings[k].kind == XBOX_SET_LINK ? link_slot(d->settings[k].key) : -1;
            if (i >= 0 && slot_saveable(&s_slot[i]) && slot_unsaved(&s_slot[i]))
                return 1;
        }
    }
    return 0;
}

/* A section's tab carries the unsaved dot while anything on it is; a
 * linked slot also dots Mods, where its row is too. */
static int page_unsaved(int p)
{
    for (int i = 0; i < s_nslot; i++)
        if (s_slot[i].page == p && slot_saveable(&s_slot[i]) && slot_unsaved(&s_slot[i]))
            return 1;
    if (p == PAGE_CONTROLS)
        for (int id = 0; id < ENHANCE_ACTIONS_MAX; id++)
            if (binds_dirty(id))
                return 1;
    if (p == PAGE_MODS)
        return ctl_dirty(-1) > 0 || link_unsaved();
    if (p == PAGE_SHADERS)
        return nv2a_present_chain_overrides_dirty() + shader_edit_unsaved() > 0;
    if (p == PAGE_WHEEL)
        return s_wheel_key[0] && enhance_joy_dirty(s_wheel_key);
    return 0;
}

static const char *const k_dlg_button[DLG_BUTTONS] = {
    "Exit without saving", "Exit and Save", "Go Back"
};
static const char *const k_dlg_reset_button[DLG_RESET_BUTTONS] = { "Reset", "Go Back" };

static int dlg_buttons(void);

static const char *dlg_button(int b)
{
    return s_dlg.kind == DLG_RESET ? k_dlg_reset_button[b] : k_dlg_button[b];
}

/* Exit and Save does nothing where nothing can be written. */
static int dlg_save_off(void)
{
    return !enhance_cfg_user_path();
}

/* The dialog's Save: also off once it failed, so a second press cannot
 * repeat the write that just failed and close nothing (D9a). */
static int dlg_save_dead(void)
{
    return dlg_save_off() || s_dlg.failed;
}

static void dlg_label(char *out, size_t n, int *k, const char *label)
{
    size_t at = strlen(out);
    if ((*k)++ < 3)
        snprintf(out + at, n - at, "%s%s", at ? ", " : "", label ? label : "?");
}

/* "3 settings changed since the last save.", then up to three of them. */
static void dlg_compose(void)
{
    char names[256] = "";
    int un = enhance_menu_unsaved(), k = 0;
    size_t at;
    for (int i = 0; i < s_nslot; i++)
        if (slot_saveable(&s_slot[i]) && slot_unsaved(&s_slot[i]))
            dlg_label(names, sizeof names, &k, s_slot[i].toggle ? mod_title(s_slot[i].mod)
                                                                : s_slot[i].it->label);
    for (int id = 0; id < ENHANCE_ACTIONS_MAX; id++)
        if (binds_dirty(id))
            dlg_label(names, sizeof names, &k, enhance_action_label(id));
    for (int m = 0; m < xbox_mod_count(); m++)
        for (uint32_t c = 0; c < ctl_count(m); c++)
            if (xbox_mod_control_dirty(m, c)) {
                const struct xbox_mod_control *ct = &xbox_mod_desc_of(m)->controls[c];
                dlg_label(names, sizeof names, &k, ct->label ? ct->label : ct->id);
            }
    for (int i = 0;; i++) {
        char key[64], name[64];
        float v;
        int has, dirty;
        if (!nv2a_present_chain_override_at(i, key, sizeof key, name, sizeof name, &v, &has,
                                            &dirty))
            break;
        if (dirty)
            dlg_label(names, sizeof names, &k, name);
    }
    if (shader_edit_unsaved())
        dlg_label(names, sizeof names, &k, "Shader profile");
    at = (size_t)snprintf(s_dlg.body, sizeof s_dlg.body, "%d setting%s changed since the last save.",
                          un, un == 1 ? "" : "s");
    if (names[0] && at < sizeof s_dlg.body)
        at += (size_t)snprintf(s_dlg.body + at, sizeof s_dlg.body - at, "\n%s%s", names,
                               k > 3 ? ", \xE2\x80\xA6" : "");
    if (s_dlg.err[0] && at < sizeof s_dlg.body)
        at += (size_t)snprintf(s_dlg.body + at, sizeof s_dlg.body - at, "\n%s", s_dlg.err);
    if (shader_edit_deleted() && at < sizeof s_dlg.body)
        snprintf(s_dlg.body + at, sizeof s_dlg.body - at,
                 "\nDeleted profiles are gone already; this does not bring them back.");
}

static void dlg_open(void)
{
    s_dlg.on = 1;
    s_dlg.focus = DLG_BACK;
    s_dlg.t0 = s_now;
    s_dlg.failed = 0;
    s_dlg.err[0] = 0;
    s_dlg.kind = DLG_LEAVE;
    dlg_compose();
    s_need_draw = 1;
}

/* The Files page's Reset to defaults (D7): the modal dialog, Go Back
 * focused, so a reflex A never resets; it replaced a row whose label
 * turned into the question with "A / Enter" and "B / Esc" spelled out. */
static void dlg_open_reset(void)
{
    s_dlg.on = 1;
    s_dlg.kind = DLG_RESET;
    s_dlg.focus = DLG_RESET_BACK;
    s_dlg.t0 = s_now;
    s_dlg.failed = 0;
    s_dlg.err[0] = 0;
    snprintf(s_dlg.body, sizeof s_dlg.body,
             "Every setting, binding and shader goes back to stock.\n"
             "Save keeps it; leaving without saving drops it.");
    s_need_draw = 1;
}

/* The dialog's buttons: three to leave, two to reset. */
static int dlg_buttons(void)
{
    return s_dlg.kind == DLG_RESET ? DLG_RESET_BUTTONS : DLG_BUTTONS;
}

/* Every way out of the menu but a host quit: ask while anything is
 * unsaved, so the menu never closes over silent pending changes. */
static void leave_request(void)
{
    /* A view the editor opened closes back into the editor (D6). */
    if (s_touch_from_edit) {
        name_end();
        touch_view_to_edit(1);
        return;
    }
    if (enhance_menu_unsaved() > 0)
        dlg_open();
    else
        enhance_menu_close();
}

static void dlg_activate(int b)
{
    if (s_dlg.kind == DLG_RESET) {
        s_dlg.on = 0;
        if (b == DLG_RESET_YES)
            reset_all();
        s_need_draw = 1;
        return;
    }
    switch (b) {
    case DLG_DISCARD:
        enhance_menu_revert();
        s_dlg.on = 0;
        enhance_menu_close();
        break;
    case DLG_SAVE:
        if (dlg_save_dead())
            break;
        if (save() < 0) {
            s_dlg.failed = 1;
            snprintf(s_dlg.err, sizeof s_dlg.err, "%s", s_status);
            s_dlg.focus = DLG_BACK;
            dlg_compose();
            break;
        }
        s_dlg.on = 0;
        enhance_menu_close();
        break;
    default:
        s_dlg.on = 0;
        break;
    }
    s_need_draw = 1;
}

/* The dialog is up and past the swallow, so a press that opened it (a
 * reflex second B, a double click) cannot answer it. */
static int dlg_ready(void)
{
    return s_dlg.on && s_now - s_dlg.t0 >= DLG_SWALLOW_MS;
}

/* The dialog takes every event while it is up (D9a). */
static int dlg_event(enum enhance_menu_event ev)
{
    if (!dlg_ready())
        return 1;
    switch (ev) {
    case ENHANCE_EV_LEFT:
    case ENHANCE_EV_UP:
        if (s_dlg.focus > 0)
            s_dlg.focus--;
        break;
    case ENHANCE_EV_RIGHT:
    case ENHANCE_EV_DOWN:
        if (s_dlg.focus < dlg_buttons() - 1)
            s_dlg.focus++;
        break;
    case ENHANCE_EV_OK:
        dlg_activate(s_dlg.focus);
        break;
    case ENHANCE_EV_BACK:
    case ENHANCE_EV_CANCEL:
    case ENHANCE_EV_CLOSE:
        /* Asking to leave again never picks for the player. */
        dlg_activate(s_dlg.kind == DLG_RESET ? DLG_RESET_BACK : DLG_BACK);
        break;
    default:
        /* Y (Save) is no shortcut here: a reflex Y never closes the menu. */
        break;
    }
    s_need_draw = 1;
    return 1;
}

/* The keyboard's own dialog keys: Tab and Shift+Tab move focus, N, S and
 * G (R and G to reset) are the buttons' access keys. 1 when the key was
 * the dialog's. */
static int dlg_key(int vk, int shift)
{
    int reset = s_dlg.kind == DLG_RESET;
    if (!dlg_ready())
        return 0;
    switch (vk) {
    case 0x09:
        if (shift ? s_dlg.focus > 0 : s_dlg.focus < dlg_buttons() - 1)
            s_dlg.focus += shift ? -1 : 1;
        break;
    case 'N':
        if (reset)
            return 0;
        dlg_activate(DLG_DISCARD);
        break;
    case 'S':
        if (reset)
            return 0;
        dlg_activate(DLG_SAVE);
        break;
    case 'R':
        if (!reset)
            return 0;
        dlg_activate(DLG_RESET_YES);
        break;
    case 'G': dlg_activate(reset ? DLG_RESET_BACK : DLG_BACK); break;
    default: return 0;
    }
    s_need_draw = 1;
    return 1;
}

/* A footer button (D9, Q11), by the pad's A, Enter or a click. */
static void foot_press(int b)
{
    MTRACE("footer %s\n", b == MENU_FB_SAVE ? "save" : "cancel");
    if (b == MENU_FB_CANCEL) {
        leave_request();
        return;
    }
    if (enhance_menu_unsaved() > 0 && !dlg_save_off())
        save();
}

/* The wheel scrolled the rows away from the selection: the next key or pad
 * press brings it back to the first row in view (D3) before it acts.
 * Returns 1 when the press was spent on that. */
/* re_anchor moved the selection: no first-row scroll for it, since the
 * row it lands on is already in view. */
static int s_anchored;
/* The next layout scrolls to the top for the first focusable row. */
static int s_top_once;

static int re_anchor(void)
{
    int *sel = &s_sel[s_page], sc = s_scroll[s_page], away;
    if (!s_free_scroll)
        return 0;
    s_free_scroll = 0;
    away = s_lay_ok && (*sel < sc || *sel >= sc + s_lay.vis);
    if (!away)
        return 0;
    for (int i = sc; i < s_nrow && i < sc + s_lay.vis; i++)
        if (s_row[i].sel) {
            *sel = i;
            break;
        }
    /* No selectable row in view: the selection stays and the rows scroll
     * back to it. Either way the press is spent, since any press (OK, Left)
     * on a row the player cannot see yet would act on it unseen. */
    MTRACE("re-anchor row %d\n", *sel);
    s_anchored = 1;
    return 1;
}

static int menu_event(enum enhance_menu_event ev, uint64_t now_ms);

/* The page's first focusable row, -1 for none. */
static int first_focusable(void)
{
    for (int i = 0; i < s_nrow; i++)
        if (s_row[i].sel)
            return i;
    return -1;
}

static const struct enhance_item *row_item(const struct row *rw, const struct slot **sl);

/* Left and Right act on the row (D7): a value control (a toggle, a range,
 * a choice, the Mods list's switch) or a stage's move. Left on any other
 * row at a section's root goes to the rail. */
static int row_steps(const struct row *r)
{
    const struct slot *sl;
    const struct enhance_item *it;
    if (!r)
        return 0;
    if (r->type == R_MOD || r->type == R_STAGE)
        return 1;
    if (r->type == R_JOYP)
        return joy_row_steps(r->ref);
    if (r->type == R_WHEEL)
        return wheel_row_steps(r->ref);
    it = row_item(r, &sl);
    return it && (it->kind == ENHANCE_ITEM_TOGGLE || it->kind == ENHANCE_ITEM_RANGE
                  || it->kind == ENHANCE_ITEM_CHOICE);
}

/* B backs out of something on this page (D6): a mod's page, a Shaders
 * sub-list or ask, the browser, a recording's page or ask. Else the page
 * is at its root, where B goes to the rail. */
static int sub_level(void)
{
    return (s_page == s_fb_page && s_fb_view != FBV_OFF)
        || (s_page == PAGE_SHADERS && (s_sh_sub != SH_MAIN || s_sh_conf))
        || (s_page == PAGE_MODS && s_mod_sub >= 0)
        || (s_page == PAGE_CONTROLS && (s_joy_key[0] || s_touch_view))
        || (s_page == PAGE_RECORDINGS && (s_pr_sub[0] || s_pr_del || s_pr_confirm));
}

/* The layout of the rows as they stand, as the next draw would lay them
 * out: the pad's moves read the view from it (enhance_menu_draw). */
static void lay_compute(void);
static unsigned char s_rfoc[ROWS_MAX];    /* the rows Up and Down can select */
static struct menu_layout_in s_lay_in;

static void content_apply(struct menu_move m)
{
    switch (m.kind) {
    case MENU_MOVE_SELECT:
        /* The scroll the move names (a page's), which the row then holds
         * in view. */
        s_sel[s_page] = m.sel;
        s_scroll[s_page] = m.scroll;
        s_free_scroll = 0;
        break;
    case MENU_MOVE_SCROLL:
        /* The selection stays; the next move counts from the view. */
        s_scroll[s_page] = m.scroll;
        s_free_scroll = 1;
        break;
    case MENU_MOVE_RAIL:
        s_free_scroll = 0;
        focus_to(MENU_FOCUS_TOOLBAR);
        break;
    default:
        /* Q11: past the last row, the footer, on Save when there is
         * something to save. */
        s_free_scroll = 0;
        s_foot_sel = enhance_menu_unsaved() > 0 ? MENU_FB_SAVE : MENU_FB_CANCEL;
        focus_to(MENU_FOCUS_FOOTER);
        break;
    }
    MTRACE("move %d sel %d scroll %d\n", m.kind, s_sel[s_page], s_scroll[s_page]);
}

/* Up (-1) and Down (1) in the rows (D6, D7): menu_layout_move. */
static void content_move(int d)
{
    static struct menu_layout at;   /* kilobytes: off the stack */
    lay_compute();
    content_apply(menu_layout_move(&s_lay_in, &s_lay, s_rfoc, d, &at));
}

/* The page LT (-1) and RT (1) go: a view's worth (D7), onto its first or
 * last focusable row. One function per page could take its own way here
 * (the Controls page's group headers); every page now pages by
 * the view. */
static void content_page(int d)
{
    static struct menu_layout at;   /* kilobytes: off the stack */
    lay_compute();
    switch (s_page) {
    default:
        content_apply(menu_layout_page(&s_lay_in, &s_lay, s_rfoc, d, &at));
        break;
    }
}

/* Home (-1) and End (1): the first or last focusable row; on a page with
 * none (the page item) the top or the foot of the rows. */
static void content_end(int d)
{
    int i = -1;
    for (int k = 0; k < s_nrow; k++)
        if (s_row[d < 0 ? k : s_nrow - 1 - k].sel) {
            i = d < 0 ? k : s_nrow - 1 - k;
            break;
        }
    if (i >= 0) {
        s_sel[s_page] = i;
        s_free_scroll = 0;
        return;
    }
    lay_compute();
    s_scroll[s_page] = d < 0 ? 0 : s_lay.max_scroll;
    s_free_scroll = 1;
}

/* RS (D5, D7): the detail pane a line up (-1) or down (1), as far as its
 * last line. Without a pane (hints inline or off) the rows scroll, as
 * the wheel does: RS is the pad's only way to scroll them freely. */
static void pane_scroll(int d)
{
    if (s_hints == MENU_HINTS_DETAIL && s_lay_ok && s_lay.detail_lines > 0) {
        int max = s_pane_nl - s_pane_vis;
        s_pane_top += d;
        if (s_pane_top > max)
            s_pane_top = max;
        if (s_pane_top < 0)
            s_pane_top = 0;
        return;
    }
    lay_compute();
    s_scroll[s_page] += d;
    if (s_scroll[s_page] > s_lay.max_scroll)
        s_scroll[s_page] = s_lay.max_scroll;
    if (s_scroll[s_page] < 0)
        s_scroll[s_page] = 0;
    s_free_scroll = 1;
}

/* D3's focusable rows: when a key or pad move lands the selection on the
 * page's first focusable row (Up to it, a page or a mod's page opened on
 * it), the next layout scrolls to the top once, so the header and the
 * About above it show. Once, and only for those moves: as a rule of every
 * frame it fired when the pointer rested on that row (a hover or a click
 * after the wheel), and the list moved under the pointer. */
int enhance_menu_event(enum enhance_menu_event ev, uint64_t now_ms)
{
    int page = s_page, sub = s_mod_sub, sh = s_sh_sub, sel, done;
    if (s_state != ST_OPEN || ev == ENHANCE_EV_NONE || s_dlg.on)
        return menu_event(ev, now_ms);
    build_rows();
    sel = s_sel[s_page];
    s_anchored = 0;
    done = menu_event(ev, now_ms);
    if (s_state == ST_OPEN && !s_anchored && s_focus == MENU_FOCUS_CONTENT) {
        build_rows();
        if ((s_page != page || s_mod_sub != sub || s_sh_sub != sh || s_sel[s_page] != sel)
            && s_sel[s_page] == first_focusable())
            s_top_once = 1;
    }
    return done;
}

static int menu_event(enum enhance_menu_event ev, uint64_t now_ms)
{
    struct row *r;
    s_now = now_ms;
    if (s_state != ST_OPEN || ev == ENHANCE_EV_NONE)
        return 0;
    if (s_dlg.on)
        return dlg_event(ev);
    build_rows();
    /* D6's regions: the rail and the footer take the section buttons; the
     * global ones (Save, Cancel, Close, the size and hints, RS) fall
     * through to the switch below, the same on every region. */
    if (s_focus == MENU_FOCUS_TOOLBAR) {
        switch (ev) {
        case ENHANCE_EV_UP:
        case ENHANCE_EV_DOWN:
            /* A preview: the pane names the section, the rows stay. */
            s_rail_cur = rail_step(s_rail_cur, ev == ENHANCE_EV_UP ? -1 : 1);
            return 1;
        case ENHANCE_EV_PAGE_UP:
        case ENHANCE_EV_HOME:
            s_rail_cur = rail_step(k_rail[PAGE_COUNT - 1], 1);
            return 1;
        case ENHANCE_EV_PAGE_DOWN:
        case ENHANCE_EV_END:
            s_rail_cur = rail_step(k_rail[0], -1);
            return 1;
        case ENHANCE_EV_OK:
        case ENHANCE_EV_RIGHT:
            /* The commit: into the cursor's section on the row it
             * remembers. */
            if (s_rail_cur != s_page)
                page_to(s_rail_cur);
            focus_to(MENU_FOCUS_CONTENT);
            return 1;
        case ENHANCE_EV_BACK:
            /* Back to the rows of the page shown; never a leave (D6: a
             * reflex second B used to close the menu from here). */
            focus_to(MENU_FOCUS_CONTENT);
            return 1;
        case ENHANCE_EV_PAGE_PREV:
        case ENHANCE_EV_PAGE_NEXT:
            /* A commit that stays in the rail. */
            page_to(rail_next(s_page, ev == ENHANCE_EV_PAGE_PREV ? -1 : 1));
            s_rail_cur = s_page;
            return 1;
        case ENHANCE_EV_LEFT:
        case ENHANCE_EV_CLEAR:
            return 1;
        default:
            break;
        }
    } else if (s_focus == MENU_FOCUS_FOOTER) {
        switch (ev) {
        case ENHANCE_EV_LEFT:
            s_foot_sel = MENU_FB_CANCEL;
            return 1;
        case ENHANCE_EV_RIGHT:
            s_foot_sel = MENU_FB_SAVE;
            return 1;
        case ENHANCE_EV_OK:
            foot_press(s_foot_sel);
            return 1;
        case ENHANCE_EV_UP:
        case ENHANCE_EV_BACK:
            focus_to(MENU_FOCUS_CONTENT);
            return 1;
        case ENHANCE_EV_PAGE_PREV:
        case ENHANCE_EV_PAGE_NEXT:
            page_to(rail_next(s_page, ev == ENHANCE_EV_PAGE_PREV ? -1 : 1));
            focus_to(MENU_FOCUS_CONTENT);
            return 1;
        case ENHANCE_EV_DOWN:
        case ENHANCE_EV_CLEAR:
        case ENHANCE_EV_PAGE_UP:
        case ENHANCE_EV_PAGE_DOWN:
        case ENHANCE_EV_HOME:
        case ENHANCE_EV_END:
            return 1;
        default:
            break;
        }
    } else if (ev == ENHANCE_EV_LEFT || ev == ENHANCE_EV_RIGHT || ev == ENHANCE_EV_OK
               || ev == ENHANCE_EV_CLEAR) {
        if (re_anchor())
            return 1;
    }
    r = s_nrow ? &s_row[s_sel[s_page]] : NULL;
    if (r && !r->sel)
        r = NULL;
    /* Leaving a remove's row or answering anything but OK cancels the ask. */
    if (s_sh_conf && !(r && sh_confirming(r->type, r->ref) && ev == ENHANCE_EV_OK)
        && ev != ENHANCE_EV_SCROLL_UP && ev != ENHANCE_EV_SCROLL_DOWN) {
        s_sh_conf = 0;
        if (ev == ENHANCE_EV_BACK)
            return 1;
    }
    switch (ev) {
    case ENHANCE_EV_UP:
    case ENHANCE_EV_DOWN:
        content_move(ev == ENHANCE_EV_UP ? -1 : 1);
        break;
    case ENHANCE_EV_PAGE_UP:
    case ENHANCE_EV_PAGE_DOWN:
        content_page(ev == ENHANCE_EV_PAGE_UP ? -1 : 1);
        break;
    case ENHANCE_EV_HOME:
    case ENHANCE_EV_END:
        content_end(ev == ENHANCE_EV_HOME ? -1 : 1);
        break;
    case ENHANCE_EV_SCROLL_UP:
    case ENHANCE_EV_SCROLL_DOWN:
        pane_scroll(ev == ENHANCE_EV_SCROLL_UP ? -1 : 1);
        break;
    case ENHANCE_EV_PAGE_PREV:
    case ENHANCE_EV_PAGE_NEXT:
        /* The header's breadcrumb names where LB/RB went (D1); the page
         * comes back as it was left (page_to). */
        page_to(rail_next(s_page, ev == ENHANCE_EV_PAGE_PREV ? -1 : 1));
        break;
    case ENHANCE_EV_SIZE: size_toggle(); break;
    case ENHANCE_EV_SAVE: save(); break;
    case ENHANCE_EV_CLOSE:
    case ENHANCE_EV_CANCEL: leave_request(); break;
    case ENHANCE_EV_HINTS:
        hints_toggle();
        break;
    case ENHANCE_EV_BACK:
        if (s_page == s_fb_page && files_back()) {
            /* The browser's own level: up a folder, a confirm's No. */
        } else if (s_page == PAGE_SHADERS && s_sh_sub != SH_MAIN) {
            /* Back to the row the sub-list opened from. */
            if (s_sh_sub == SH_ADD)
                sh_select(R_ADD, -1);
            else
                sh_select(R_STAGE, s_sh_sub);
            s_sh_sub = SH_MAIN;
        } else if (s_page == PAGE_MODS && s_mod_sub >= 0) {
            s_sel[PAGE_MODS] = s_mods_list_sel;
            s_scroll[PAGE_MODS] = s_mods_list_scroll;
            s_mod_sub = -1;
        } else if (s_page == PAGE_CONTROLS && touch_back()) {
            /* A touch view one level up, or back to the editor. */
        } else if (s_page == PAGE_CONTROLS && s_joy_key[0]) {
            s_sel[PAGE_CONTROLS] = s_joy_list_sel;
            s_scroll[PAGE_CONTROLS] = s_joy_list_scroll;
            s_joy_key[0] = 0;
        } else if (s_page == PAGE_RECORDINGS && padrec_back()) {
            /* A recording's page back to the list. */
        } else {
            /* D6: at a section's root B goes to the rail, on the shown
             * section; the leave is View or Start, never a second B. */
            focus_to(MENU_FOCUS_TOOLBAR);
        }
        break;
    case ENHANCE_EV_CLEAR:
        if (r && r->type == R_BIND)
            clear_binding(r->ref);
        if (r && r->type == R_CTL)
            ctl_drop_last(r);
        if (r && r->type == R_SLOT)
            clear_slot(&s_slot[r->ref]);
        if (r && r->type == R_JOYP)
            joy_clear_row(r->ref);
        if (r && r->type == R_WHEEL)
            wheel_clear_row(r->ref);
        if (r && r->type == R_STAGE) {
            const struct shader_edit_entry *e = shader_edit_entry(shader_edit_active());
            if (shader_edit_forced()) {
                status("Set by %s", shader_edit_forced());
            } else if (e->nstages <= 1) {
                status("The last stage stays: pick Off instead");
            } else {
                s_sh_conf = 1;
                s_sh_conf_type = R_STAGE;
                s_sh_conf_ref = r->ref;
            }
        }
        break;
    case ENHANCE_EV_LEFT:
    case ENHANCE_EV_RIGHT:
    case ENHANCE_EV_OK: {
        int dir = ev == ENHANCE_EV_LEFT ? -1 : 1, ok = ev == ENHANCE_EV_OK;
        /* D7's convenience: Left on a row with no value to step, at a
         * section's root, goes to the rail (the page item's too). */
        if (ev == ENHANCE_EV_LEFT && !row_steps(r) && !sub_level()) {
            focus_to(MENU_FOCUS_TOOLBAR);
            break;
        }
        if (!r)
            break;
        if (sh_event(r, dir, ok) || files_event(r, ok) || padrec_event(r, ok)
            || touch_event(r, ok))
            break;
        switch (r->type) {
        case R_SLOT:
            change_slot(&s_slot[r->ref], dir, ok);
            break;
        case R_MOD: {
            /* OK opens the mod's page (D5); left and right still switch it
             * from the list. */
            int t;
            if (ok) {
                s_mods_list_sel = s_sel[PAGE_MODS];
                s_mods_list_scroll = s_scroll[PAGE_MODS];
                s_mod_sub = r->ref;
                s_sel[PAGE_MODS] = 0;
                s_scroll[PAGE_MODS] = 0;
                break;
            }
            t = toggle_slot(r->ref);
            if (t >= 0)
                change_slot(&s_slot[t], dir, ok);
            break;
        }
        case R_CTL:
            if (ok) {
                int m = r->ref >> 8;
                uint32_t k = (uint32_t)(r->ref & 0xff);
                const struct xbox_mod_control *c = &xbox_mod_desc_shown(m)->controls[k];
                if (xbox_mod_control_forced(m, k)) {
                    status("%s: set by %s", r->label, c->env ? c->env : "the environment");
                    break;
                }
                cap_phase(CAP_RELEASE);
                s_cap.id = r->ref;
                s_cap.what = c->kind == XBOX_CTL_STICK ? CAP_CTL_STICK : CAP_CTL_BUTTON;
                s_cap.t0 = now_ms;
                s_cap.max = s_cap.last = 0;
                status(s_cap.what == CAP_CTL_STICK ? "Push a stick (Esc cancels)"
                                                   : "Press a key, a mouse button or a pad button "
                                                     "(Esc cancels)");
            }
            break;
        case R_PARAM:
            change_param(r->ref, dir, ok);
            break;
        case R_JOY:
            /* ref indexes s_jrow (deduped listed keys plus bound devices that
             * are unplugged), not the backend's raw s_jl. */
            if (ok && r->ref >= 0 && r->ref < s_njrow) {
                s_joy_list_sel = s_sel[PAGE_CONTROLS];
                s_joy_list_scroll = s_scroll[PAGE_CONTROLS];
                snprintf(s_joy_key, sizeof s_joy_key, "%s", s_jrow[r->ref]);
                s_sel[PAGE_CONTROLS] = 0;
                s_scroll[PAGE_CONTROLS] = 0;
            }
            break;
        case R_JOYP:
            joy_row_event(r->ref, dir, ok, now_ms);
            break;
        case R_WHEEL:
            wheel_row_event(r->ref, dir, ok, now_ms);
            break;
        case R_MODRESET:
            if (ok) {
                reset_scope(r->ref);
                status("%s: reset to defaults; Save keeps it", mod_title(r->ref));
            }
            break;
        case R_CTLRESET:
            if (ok) {
                reset_parts(r->ref, 0);
                status("%s: controls reset to defaults; Save keeps it", mod_title(r->ref));
            }
            break;
        case R_BIND:
            if (ok) {
                cap_phase(CAP_RELEASE);
                s_cap.id = r->ref;
                s_cap.what = CAP_ACTION;
                s_cap.t0 = now_ms;
                s_cap.max = s_cap.last = 0;
                status("Press a key or hold a pad chord (Esc cancels)");
            }
            break;
        case R_NET:
            if (ok)
                net_row_press(r->ref);
            break;
        case R_START:
            /* Save, then close: the window's guest thread sees the menu
             * closed and the boot goes on. A failed save (a folder that
             * cannot be written) does not keep the player from the game:
             * it starts, and a toast and the log say what was not kept. */
            if (ok) {
                pl_start_game();
                enhance_menu_close();
            }
            break;
        case R_RESET:
            /* D7: the modal dialog asks, Go Back focused. */
            if (ok)
                dlg_open_reset();
            break;
        default:
            break;
        }
        break;
    }
    default:
        break;
    }
    return 1;
}

/* ---- capture -------------------------------------------------------------- */

static int is_modifier(int vk)
{
    return vk == XBOX_VK_SHIFT || vk == XBOX_VK_CONTROL || vk == XBOX_VK_MENU
        || (vk >= XBOX_VK_LSHIFT && vk <= XBOX_VK_RMENU);
}

static int any_key_down(void)
{
    /* 1..6 are the mouse buttons as VKs: a click is no key. */
    for (int vk = 8; vk < 256; vk++)
        if (xbox_FramebufferKeyDown(vk))
            return 1;
    return 0;
}

static const uint32_t k_host_only = (1u << INPUT_SRC_GUIDE) | (1u << INPUT_SRC_MISC1)
                                  | (1u << INPUT_SRC_TOUCHPAD) | (1u << INPUT_SRC_PADDLE1)
                                  | (1u << INPUT_SRC_PADDLE2) | (1u << INPUT_SRC_PADDLE3)
                                  | (1u << INPUT_SRC_PADDLE4);

/* 1 when two bindings name the same chord in any order and case: "a+guide"
 * is "guide+a". The hold ("@150") must match as well. */
static int chord_same(const char *a, const char *b)
{
    char ma[8][ENHANCE_ACTION_TEXT], mb[8][ENHANCE_ACTION_TEXT];
    const char *ha = strchr(a, '@'), *hb = strchr(b, '@');
    int na = 0, nb = 0;
    if ((ha ? strcmp(ha, hb ? hb : "") : hb != NULL) != 0)
        return 0;
    for (int side = 0; side < 2; side++) {
        const char *p = side ? b : a, *end = side ? (hb ? hb : b + strlen(b)) : (ha ? ha : a + strlen(a));
        char (*m)[ENHANCE_ACTION_TEXT] = side ? mb : ma;
        int *nm = side ? &nb : &na;
        while (p < end) {
            const char *q = memchr(p, '+', (size_t)(end - p));
            size_t len = (size_t)((q ? q : end) - p), i;
            if (*nm == 8 || len >= ENHANCE_ACTION_TEXT)
                return !strcmp(a, b);
            for (i = 0; i < len; i++)
                m[*nm][i] = (char)((p[i] >= 'A' && p[i] <= 'Z') ? p[i] - 'A' + 'a' : p[i]);
            m[(*nm)++][len] = 0;
            p = q ? q + 1 : end;
        }
    }
    if (na != nb)
        return 0;
    for (int i = 0; i < na; i++) {
        int found = 0;
        for (int j = 0; j < nb && !found; j++)
            if (mb[j][0] && !strcmp(ma[i], mb[j])) {
                mb[j][0] = 0;   /* each member counts once */
                found = 1;
            }
        if (!found)
            return 0;
    }
    return 1;
}

static void capture_finish(const char *text)
{
    bind_list l;
    char why[128], bound[ENHANCE_ACTION_TEXT];
    int n, id = s_cap.id, owner;
    cap_phase(CAP_OFF);
    if (!enhance_action_check(text, why, sizeof why)) {
        status("%s refused: %s", text, why);
        nv2a_overlay_toast("%s refused: %s", text, why);
        return;
    }
    n = enhance_action_bindings(id, l, ENHANCE_ACTION_BINDS);
    for (int i = 0; i < n; i++)
        if (chord_same(l[i], text)) {
            status("%s is bound already", text);
            return;
        }
    /* One input, one action: a key or chord another action has would fire
     * both (a Deck grip that Steam Input sends as F10, menu.open's). Clear
     * it there first. */
    owner = enhance_action_owner(text, id, bound, sizeof bound);
    if (owner >= 0) {
        /* A dormant action keeps its input: the player must see
         * whose it is, a mod that is off says nothing on the Controls page
         * of its own. */
        char who[96];
        const char *off = enhance_action_dormant(owner) ? " (mod off)" : "";
        action_who(owner, who, sizeof who);
        status("%s refused: %s has it (%s)%s; clear it there first", text, who, bound, off);
        nv2a_overlay_toast("%s refused: %s has it (%s)%s; clear it there first", text, who,
                           bound, off);
        return;
    }
    /* A key a mod's captured control names directly is the mod's while it
     * captures (D3 conflict rule 2): an action there would fire mid-flight. */
    if (enhance_action_control_clash(text, why, sizeof why)) {
        status("%s refused: %s", text, why);
        nv2a_overlay_toast("%s refused: %s", text, why);
        return;
    }
    if (n >= ENHANCE_ACTION_BINDS) {
        status("%s refused: %d bindings at most", text, ENHANCE_ACTION_BINDS);
        return;
    }
    snprintf(l[n], ENHANCE_ACTION_TEXT, "%s", text);
    action_set(id, l, n + 1);
    status("%s: bound %s", enhance_action_label(id), text);
}

static void capture_pad_text(uint32_t set, char *out, size_t n)
{
    size_t at = 0;
    int members = 0;
    /* Host-only members first, as the defaults spell them ("guide+a"). */
    for (int pass = 0; pass < 2; pass++)
        for (int src = 1; src < INPUT_SRC_COUNT && at < n; src++)
            if ((set & (1u << src)) && ((k_host_only & (1u << src)) != 0) == (pass == 0)) {
                at += (size_t)snprintf(out + at, n - at, "%s%s", at ? "+" : "",
                                       xbox_InputMap_SourceName(src));
                members++;
            }
    /* A guest chord needs its hold (rule 3); a host-only member makes the
     * chord the host's at once, and one source has no chord to hold. */
    if (members > 1 && !(set & k_host_only) && at < n)
        snprintf(out + at, n - at, "@%u", CHORD_MS);
}

static void ctl_refuse(const char *text, const char *why)
{
    status("%s refused: %s", text, why);
    nv2a_overlay_toast("%s refused: %s", text, why);
}

/* A captured control's capture ends with text, a key name or a guest
 * source (D3): a BUTTON row adds it, a STICK row replaces its stick and
 * gives the old one to the row that had the new one. */
static void ctl_finish(const char *text)
{
    int m = s_cap.id >> 8, other, n;
    uint32_t k = (uint32_t)(s_cap.id & 0xff);
    const struct xbox_mod_desc *d = xbox_mod_desc_of(m);
    const struct xbox_mod_control *c;
    const char *label, *t[ENHANCE_ACTION_BINDS];
    struct enhance_ctl_src v, h;
    bind_list l;
    char why[128];

    cap_phase(CAP_OFF);
    if (!d || k >= d->n_controls)
        return;
    c = &d->controls[k];
    label = c->label ? c->label : c->id;
    if (!enhance_control_parse(text, &v)) {
        ctl_refuse(text, "no key or game button has that name");
        return;
    }
    if ((c->kind == XBOX_CTL_STICK) != (v.type == ENHANCE_CTL_STICK)) {
        ctl_refuse(text, c->kind == XBOX_CTL_STICK ? "a stick row takes a stick"
                                                   : "a stick goes on a stick row");
        return;
    }
    /* The pointer reaches the menu with input.mouse off, but the mouse
     * then records no press, so the binding would never fire. */
    if (v.type == ENHANCE_CTL_MOUSE && !xbox_InputMouseOn()) {
        ctl_refuse(text, "the mouse is off; turn on input.mouse first");
        return;
    }
    n = xbox_mod_control_bindings(m, k, l, ENHANCE_ACTION_BINDS, NULL);
    for (int b = 0; b < n; b++)
        if (enhance_control_parse(l[b], &h) && enhance_control_same(&v, &h)) {
            status("%s is bound already", text);
            return;
        }
    if (enhance_control_conflict(m, k, text, &other, why, sizeof why)) {
        /* Two STICK rows trade sticks: the swap the rule leaves them. */
        if (c->kind == XBOX_CTL_STICK && other >= 0
            && d->controls[other].kind == XBOX_CTL_STICK && n == 1) {
            const struct xbox_mod_control *o = &d->controls[other];
            const char *mine[1] = { l[0] }, *theirs[1] = { text };
            if (xbox_mod_control_forced(m, (uint32_t)other)) {
                ctl_refuse(text, why);
                return;
            }
            xbox_mod_control_set_bindings(m, (uint32_t)other, mine, 1);
            xbox_mod_control_set_bindings(m, k, theirs, 1);
            status("%s: %s, %s: %s", label, text, o->label ? o->label : o->id, l[0]);
            return;
        }
        ctl_refuse(text, why);
        return;
    }
    if (c->kind == XBOX_CTL_STICK) {
        t[0] = text;
        xbox_mod_control_set_bindings(m, k, t, 1);
        status("%s: %s", label, text);
        return;
    }
    if (n >= ENHANCE_ACTION_BINDS) {
        status("%s refused: %d bindings at most", text, ENHANCE_ACTION_BINDS);
        return;
    }
    for (int b = 0; b < n; b++)
        t[b] = l[b];
    t[n] = text;
    xbox_mod_control_set_bindings(m, k, t, n + 1);
    status("%s: bound %s", label, text);
}

/* The pad sources a captured control's capture saw, as one guest name:
 * every source must name the same one (a stick pushed on a diagonal),
 * else the capture is refused. */
static void ctl_finish_pad(uint32_t set)
{
    char name[ENHANCE_ACTION_TEXT] = "", one[ENHANCE_ACTION_TEXT], why[96];
    int stick = s_cap.what == CAP_CTL_STICK;

    for (int src = 1; src < INPUT_SRC_COUNT; src++) {
        if (!(set & (1u << src)))
            continue;
        if (!enhance_control_from_host(src, stick, one, sizeof one, why, sizeof why)) {
            cap_phase(CAP_OFF);
            ctl_refuse(xbox_InputMap_SourceName(src), why);
            return;
        }
        if (name[0] && strcmp(name, one)) {
            cap_phase(CAP_OFF);
            ctl_refuse(name, "a fly control takes one input at a time");
            return;
        }
        snprintf(name, sizeof name, "%s", one);
    }
    if (name[0])
        ctl_finish(name);
}

/* The stick directions in held come from a small threshold, which a
 * resting stick on a worn pad can pass: a captured control's capture
 * takes a direction only past 0.6 (D3), from the host pads themselves. */
#define CTL_STICK_MIN 19661
static uint32_t ctl_held(uint32_t held)
{
    uint32_t dirs = 0;
    for (int src = INPUT_SRC_LSTICK_UP; src <= INPUT_SRC_RSTICK_RIGHT; src++)
        held &= ~(1u << src);
    for (DWORD slot = 0; slot < PORTS; slot++) {
        InputRaw raw;
        xbox_InputHostRaw(slot, &raw);
        for (int src = INPUT_SRC_LSTICK_UP; src <= INPUT_SRC_RSTICK_RIGHT; src++)
            if (raw.src[src] >= CTL_STICK_MIN)
                dirs |= 1u << src;
    }
    return held | dirs;
}

/* One capture step: 1 when it used the input. */
static int capture_step(uint32_t held, uint64_t now)
{
    char text[ENHANCE_ACTION_TEXT];
    if (s_cap.phase == CAP_OFF)
        return 0;
    if (now - s_cap.t0 >= CAPTURE_MS) {
        cap_phase(CAP_OFF);
        status("Capture timed out");
        return 1;
    }
    if (s_cap.phase == CAP_RELEASE) {
        /* The press that started the capture (A, Enter, a click) must go
         * first. */
        if (!held && !any_key_down() && !s_ptr_btn)
            cap_phase(CAP_ARMED);
        return 1;
    }
    if (s_cap.what == CAP_JOY)
        return joy_capture_step(held, now);
    for (int vk = 8; vk < 256; vk++) {
        int down = xbox_FramebufferKeyDown(vk) != 0;
        size_t at = 0;
        const char *name;
        /* A fly control takes any key alone, Shift too (fast, slow). */
        if (!down || s_kprev[vk] || (s_cap.what == CAP_ACTION && is_modifier(vk)))
            continue;
        if (vk == 0x1B) {   /* Esc */
            cap_phase(CAP_OFF);
            status("Capture cancelled");
            return 1;
        }
        name = xbox_InputCodeName(vk, 0);
        if (!name)
            continue;
        if (s_cap.what != CAP_ACTION) {
            ctl_finish(name);
            return 1;
        }
        text[0] = 0;
        if (xbox_FramebufferKeyDown(XBOX_VK_CONTROL))
            at += (size_t)snprintf(text + at, sizeof text - at, "%s+", xbox_InputCodeName(XBOX_VK_CONTROL, 0));
        if (xbox_FramebufferKeyDown(XBOX_VK_SHIFT))
            at += (size_t)snprintf(text + at, sizeof text - at, "%s+", xbox_InputCodeName(XBOX_VK_SHIFT, 0));
        if (xbox_FramebufferKeyDown(XBOX_VK_MENU))
            at += (size_t)snprintf(text + at, sizeof text - at, "%s+", xbox_InputCodeName(XBOX_VK_MENU, 0));
        snprintf(text + at, sizeof text - at, "%s", name);
        capture_finish(text);
        return 1;
    }
    if (s_cap.clicks) {
        /* A click, by its binding name: a fly button takes it, a stick row
         * and an action refuse it with their reason (actions take keys and
         * pad buttons). The pointer has the first three buttons. */
        static const int k_btn[XBOX_POINTER_BUTTONS] = { XBOX_MOUSE_LEFT, XBOX_MOUSE_RIGHT,
                                                         XBOX_MOUSE_MIDDLE };
        const char *name;
        int b = 0;
        while (b < XBOX_POINTER_BUTTONS - 1 && !(s_cap.clicks & (1u << b)))
            b++;
        name = xbox_InputCodeName(k_btn[b], 1);
        s_cap.clicks = 0;
        if (name) {
            if (s_cap.what != CAP_ACTION)
                ctl_finish(name);
            else
                capture_finish(name);
            return 1;
        }
    }
    if (s_cap.what != CAP_ACTION)
        held = ctl_held(held);
    if (held) {
        if ((held | s_cap.max) != s_cap.max || held != s_cap.last)
            s_cap.t_set = now;
        s_cap.max |= held;
        s_cap.last = held;
        if (held == s_cap.max && now - s_cap.t_set >= CHORD_MS) {
            if (s_cap.what != CAP_ACTION) {
                ctl_finish_pad(s_cap.max);
                return 1;
            }
            capture_pad_text(s_cap.max, text, sizeof text);
            capture_finish(text);
        }
    } else if (s_cap.max) {
        if (s_cap.what != CAP_ACTION) {
            ctl_finish_pad(s_cap.max);
            return 1;
        }
        capture_pad_text(s_cap.max, text, sizeof text);
        capture_finish(text);
    }
    return 1;
}

int enhance_menu_capturing(void)
{
    return s_cap.phase != CAP_OFF;
}

/* ---- the input step ------------------------------------------------------- */

static const uint32_t k_up = (1u << INPUT_SRC_DPAD_UP) | (1u << INPUT_SRC_LSTICK_UP);
static const uint32_t k_down = (1u << INPUT_SRC_DPAD_DOWN) | (1u << INPUT_SRC_LSTICK_DOWN);
static const uint32_t k_left = (1u << INPUT_SRC_DPAD_LEFT) | (1u << INPUT_SRC_LSTICK_LEFT);
static const uint32_t k_right = (1u << INPUT_SRC_DPAD_RIGHT) | (1u << INPUT_SRC_LSTICK_RIGHT);

static int key_edge(int vk)
{
    return xbox_FramebufferKeyDown(vk) && !s_kprev[vk];
}

static void keys_latch(void)
{
    for (int vk = 0; vk < 256; vk++)
        s_kprev[vk] = xbox_FramebufferKeyDown(vk) != 0;
}

/* ---- View and L3: on release, never as part of the menu's chord (A.6) ----
 * Cancel, Close (Start), the hints toggle and the size (R3) sit on buttons
 * a menu.open chord may use (the default back+left_thumb@400). They fire when let go,
 * and not at all once a chord mate was held with them or the toggle fired
 * while they were down: that hold was the chord, not a press. */

static const uint32_t k_rel_buttons = (1u << INPUT_SRC_BACK) | (1u << INPUT_SRC_START)
                                   | (1u << INPUT_SRC_LEFT_STICK_CLICK)
                                   | (1u << INPUT_SRC_RIGHT_STICK_CLICK);

/* A binding's name as the pad source it means, 0 for a key or a mouse
 * button (enhance_actions.c reads names the same way). */
static int pad_src_of(const char *name)
{
    xbox_pad_setup id;
    int src, ctl;
    for (const char *p = name; *p; p++)
        if (isupper((unsigned char)*p))
            return 0;   /* "A" is a key, "a" the pad's south button */
    src = xbox_InputMap_SourceFromName(name);
    if (src > INPUT_SRC_NONE)
        return src;
    ctl = xbox_InputMap_ControlFromName(name);
    if (ctl < 0 || ctl >= INPUT_PAD_CONTROL_COUNT)
        return 0;
    xbox_PadSetupIdentity(&id);
    return id.map.source[ctl];
}

/* The pad buttons held with src in one of menu.open's pad chords. */
static uint32_t menu_chord_mates(int src)
{
    bind_list l;
    uint32_t mates = 0;
    int id = -1, n;
    for (int i = 0; i < enhance_action_count() && id < 0; i++)
        if (enhance_action_name(i) && !strcmp(enhance_action_name(i), "menu.open"))
            id = i;
    if (id < 0)
        return 0;
    n = enhance_action_bindings(id, l, ENHANCE_ACTION_BINDS);
    for (int b = 0; b < n; b++) {
        char tok[ENHANCE_ACTION_TEXT];
        uint32_t bits = 0;
        int pad = 1;
        const char *p = l[b];
        while (*p && *p != '@' && pad) {
            size_t k = 0;
            while (*p && *p != '+' && *p != '@' && k + 1 < sizeof tok)
                tok[k++] = *p++;
            tok[k] = 0;
            if (*p == '+')
                p++;
            k = (size_t)pad_src_of(tok);
            if (k)
                bits |= 1u << k;
            else
                pad = 0;
        }
        if (pad && (bits & (1u << src)) && (bits & ~(1u << src)))
            mates |= bits & ~(1u << src);
    }
    return mates;
}

/* The release events of this step, as ENHANCE_EV_* bits by source. */
static uint32_t release_step(uint32_t held, uint32_t press)
{
    uint32_t fired = 0;
    s_rel_armed |= press & k_rel_buttons;
    for (int src = 0; src < INPUT_SRC_COUNT; src++) {
        uint32_t b = 1u << src;
        if (!(s_rel_armed & b))
            continue;
        if (held & b) {
            if (held & menu_chord_mates(src))
                s_rel_taint |= b;
            continue;
        }
        if (!(s_rel_taint & b))
            fired |= b;
        s_rel_armed &= ~b;
        s_rel_taint &= ~b;
    }
    return fired;
}

/* ---- the name editor -------------------------------------------------------
 * Rename types into s_name. The keyboard's text comes from the host's
 * ring (text_input.h) in the player's layout, IME included; the editing
 * keys (Backspace, Delete, the arrows, Home, End) stay key edges. A pad
 * types on the on-screen keyboard (D4). Enter, A on Done or a pad's Start
 * keeps the name; Esc or B drops it. */

static void name_insert_utf8(const char *u)
{
    size_t len = strlen(s_name), n = strlen(u);
    size_t cap = s_name_for == NAME_RENAME || s_name_for == NAME_TOUCH_NEW
                         || s_name_for == NAME_TOUCH_RENAME
                     ? SHADER_PROFILE_NAME_MAX
                     : sizeof s_name - 1;
    if (!n || len + n > cap)
        return;
    memmove(s_name + s_name_cur + n, s_name + s_name_cur, len - (size_t)s_name_cur + 1);
    memcpy(s_name + s_name_cur, u, n);
    s_name_cur += (int)n;
}

/* The UTF-8 character before or at the cursor: its start and length. */
static int name_prev(int at)
{
    if (at <= 0)
        return 0;
    at--;
    while (at > 0 && ((unsigned char)s_name[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static int name_next(int at)
{
    int len = (int)strlen(s_name);
    if (at >= len)
        return len;
    at++;
    while (at < len && ((unsigned char)s_name[at] & 0xC0) == 0x80)
        at++;
    return at;
}

static void name_cut(int from, int to)
{
    if (to <= from)
        return;
    memmove(s_name + from, s_name + to, strlen(s_name + to) + 1);
    s_name_cur = from;
}

static int files_name_keep(const char *name);
static void padrec_start_keep(const char *text);
static void padrec_note_keep(const char *text);
static int padrec_rename_keep(const char *typed);
static int touch_name_keep(const char *typed);

static void name_keep(void)
{
    char msg[SHADER_PROFILE_ERR_MAX * 2];
    msg[0] = 0;
    if (s_name_for == NAME_TOUCH_NEW || s_name_for == NAME_TOUCH_RENAME) {
        /* A refused name keeps the field open with the reason. */
        if (touch_name_keep(s_name))
            name_end();
        return;
    }
    if (s_name_for == NAME_START) {
        padrec_start_keep(s_name);
        name_end();
        return;
    }
    if (s_name_for == NAME_NOTE) {
        padrec_note_keep(s_name);
        name_end();
        return;
    }
    if (s_name_for == NAME_NETPEER) {
        /* Trimmed: a pasted address often ends in a space or a newline. */
        size_t a = strspn(s_name, " \t"), z = strlen(s_name);
        while (z > a && (s_name[z - 1] == ' ' || s_name[z - 1] == '\t' || s_name[z - 1] == '\n'))
            z--;
        snprintf(s_net_peer, sizeof s_net_peer, "%.*s", (int)(z - a), s_name + a);
        name_end();
        return;
    }
    if (s_name_for == NAME_PADREC) {
        /* A refused name keeps the field open with the reason. */
        if (padrec_rename_keep(s_name))
            name_end();
        return;
    }
    if (s_name_for == NAME_EXPORT) {
        /* A refused name keeps the field open with the reason (D6). */
        if (files_name_keep(s_name))
            name_end();
        return;
    }
    if (shader_edit_rename(s_name, msg, sizeof msg) < 0) {
        status("%s", msg[0] ? msg : "That name is refused");
        return;
    }
    name_end();
    status("Renamed to %s; Save writes it", s_name);
}

static void name_cancel(void)
{
    name_end();
    status(s_name_for == NAME_EXPORT  ? "Export cancelled"
           : s_name_for == NAME_START ? "Start point unchanged"
           : s_name_for == NAME_NOTE  ? "Note unchanged"
           : s_name_for == NAME_NETPEER ? "Address unchanged"
                                      : "Rename cancelled");
}

/* The focused key of the on-screen keyboard, pressed. */
static void osk_press(void)
{
    char t[8];
    switch (enhance_osk_press(&s_osk, t, sizeof t)) {
    case OSK_ACT_TEXT: name_insert_utf8(t); break;
    case OSK_ACT_BACKSPACE: name_cut(name_prev(s_name_cur), s_name_cur); break;
    case OSK_ACT_DONE: name_keep(); break;
    default: break;
    }
    s_need_draw = 1;
}

/* One step of the name editor: 1 while it owns the input. */
static int name_step(uint32_t held, uint32_t press, uint64_t now)
{
    int dir = 0, pad_dir = 0;
    char u[8];
    if (!s_name_on)
        return 0;
    /* The host's typed text first: what came before an Enter is the
     * name's. A keyboard player typing puts the on-screen keys away. */
    for (int k = 0; k < 64 && xbox_InputTextPop(u, sizeof u) > 0; k++) {
        name_insert_utf8(u);
        dev_set(1);
        if (s_osk.on)
            name_osk(0);
    }
    if (key_edge(0x1B)) {
        dev_set(1);
        name_cancel();
        return 1;
    }
    if (key_edge(0x0D)) {
        dev_set(1);
        name_keep();
        return 1;
    }
    if (key_edge(0x08)) {
        name_cut(name_prev(s_name_cur), s_name_cur);
        dev_set(1);
    }
    if (key_edge(0x2E)) {
        name_cut(s_name_cur, name_next(s_name_cur));
        dev_set(1);
    }
    if (key_edge(0x24)) {   /* Home */
        s_name_cur = 0;
        dev_set(1);
    }
    if (key_edge(0x23)) {   /* End */
        s_name_cur = (int)strlen(s_name);
        dev_set(1);
    }
    if (press) {
        dev_set(0);
        if (!s_osk.on) {
            /* A pad picked up mid-edit: its keyboard, the press spent on
             * showing it (B still cancels). */
            if (press & (1u << INPUT_SRC_EAST)) {
                name_cancel();
                return 1;
            }
            name_osk(1);
            s_name_dir = (held & (k_up | k_down | k_left | k_right)) ? -1 : 0;
        } else {
            if (press & (1u << INPUT_SRC_EAST)) {
                name_cancel();
                return 1;
            }
            if (press & (1u << INPUT_SRC_START)) {
                name_keep();
                return 1;
            }
            if (press & (1u << INPUT_SRC_WEST))
                name_cut(name_prev(s_name_cur), s_name_cur);
            if (press & (1u << INPUT_SRC_SOUTH)) {
                osk_press();
                if (!s_name_on)
                    return 1;
            }
            /* LB and RB move the text cursor, the d-pad the keys. */
            if (press & (1u << INPUT_SRC_LEFT_SHOULDER))
                s_name_cur = name_prev(s_name_cur);
            if (press & (1u << INPUT_SRC_RIGHT_SHOULDER))
                s_name_cur = name_next(s_name_cur);
        }
    }
    /* Directions repeat as on the rows; the menu's own s_dir follows them
     * so nothing fires when the editor lets go. The pad's move the
     * on-screen keys, the arrow keys the text cursor. */
    if (s_osk.on && (held & k_up))
        dir = ENHANCE_EV_UP, pad_dir = 1;
    else if (s_osk.on && (held & k_down))
        dir = ENHANCE_EV_DOWN, pad_dir = 1;
    else if (s_osk.on && (held & k_left))
        dir = ENHANCE_EV_LEFT, pad_dir = 1;
    else if (s_osk.on && (held & k_right))
        dir = ENHANCE_EV_RIGHT, pad_dir = 1;
    else if (xbox_FramebufferKeyDown(0x25))
        dir = ENHANCE_EV_LEFT;
    else if (xbox_FramebufferKeyDown(0x27))
        dir = ENHANCE_EV_RIGHT;
    if (s_name_dir < 0) {
        /* The direction that showed the keyboard is spent until let go. */
        if (dir)
            dir = -1;
        else
            s_name_dir = 0;
    }
    if (dir >= 0 && (dir != s_name_dir || (dir && now >= s_name_next))) {
        s_name_next = now + (dir != s_name_dir ? REPEAT_FIRST : REPEAT_NEXT);
        s_name_dir = dir;
        if (pad_dir) {
            enhance_osk_move(&s_osk, dir == ENHANCE_EV_LEFT ? -1 : dir == ENHANCE_EV_RIGHT ? 1 : 0,
                             dir == ENHANCE_EV_UP ? -1 : dir == ENHANCE_EV_DOWN ? 1 : 0);
        } else if (dir == ENHANCE_EV_LEFT) {
            s_name_cur = name_prev(s_name_cur);
            dev_set(1);
        } else if (dir == ENHANCE_EV_RIGHT) {
            s_name_cur = name_next(s_name_cur);
            dev_set(1);
        }
    }
    s_dir = dir > 0 ? dir : 0;
    s_dir_next = now + REPEAT_FIRST;
    return 1;
}

/* ---- the pointer (D3) ------------------------------------------------------- */

static const struct enhance_item *row_item(const struct row *rw, const struct slot **sl);

/* The layout's section entries as pages, from the last draw. */
static int s_lay_pages[PAGE_COUNT];

/* A range row's value dragged to x: set once, snapped to the item's step
 * from its low end and clamped to its ends, as Left and Right would leave
 * it; a value the environment holds stays, with the reason in the status. */
static void drag_to(int ri, int x)
{
    const struct menu_layout_row *vr = NULL;
    const struct slot *csl;
    const struct enhance_item *it;
    const struct row *r;
    double f, want, step;
    char v[VAL_MAX];
    if (ri < 0 || ri >= s_nrow)
        return;
    r = &s_row[ri];
    it = row_item(r, &csl);
    if (!it || it->kind != ENHANCE_ITEM_RANGE || it->hi <= it->lo)
        return;
    for (int i = 0; i < s_lay.nvrow; i++)
        if (s_lay.row[i].index == ri)
            vr = &s_lay.row[i];
    if (!vr || vr->track.w <= 0)
        return;
    f = (double)(x - vr->track.x) / (double)vr->track.w;
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    step = it->step > 0 ? it->step : 1;
    want = it->lo + floor(f * (it->hi - it->lo) / step + 0.5) * step;
    if (want > it->hi)
        want = it->hi;
    if (fabs(want - atof(r->value)) < step * 1e-3)
        return;
    /* A value change answers a pending remove ask with "no", as the pad's
     * step does in enhance_menu_event. */
    s_sh_conf = 0;
    s_sel[s_page] = ri;
    if (r->type == R_PARAM) {
        nv2a_present_chain_param_set(s_ptab[r->ref].name, (float)want);
    } else if (r->type == R_SLOT) {
        struct slot *sl = &s_slot[r->ref];
        if (sl->env) {
            if (sl->envname)
                status("Set by %s", sl->envname);
            else
                status("Set by the environment");
            return;
        }
        if (sl->off) {
            status("%s", sl->off);
            return;
        }
        snprintf(v, sizeof v, "%g", want);
        slot_set(sl, v);
        if (item_restart(it))
            status("%s applies at restart", it->label);
    } else {
        return;
    }
    build_rows();
}

/* The left button let go: a header button acts when it is let go over
 * the button it went down on (D7), so a press dragged off it does
 * nothing. */
static void hb_release(int x, int y)
{
    int b = s_hb_press;
    struct menu_hit h;
    s_hb_press = -1;
    if (b < 0 || !s_lay_ok)
        return;
    s_need_draw = 1;
    h = menu_hit(&s_lay, x, y);
    if (h.region != MENU_HIT_HEADER || h.index != b)
        return;
    MTRACE("header button %d\n", b);
    if (b == MENU_HB_HINTS)
        hints_toggle();
    else if (b == MENU_HB_SIZE)
        size_toggle();
    else if (b == MENU_HB_CLOSE)
        leave_request();
}

/* A left click at a hit, x and y where it went down. */
static void click(struct menu_hit h, int x, int y)
{
    MTRACE("click region %d index %d part %d\n", h.region, h.index, h.part);
    /* A new press starts afresh: a grab or a header press whose release
     * went unseen never steers this one. */
    s_sb_grab = -1;
    s_drag_row = -1;
    s_hb_press = -1;
    switch (h.region) {
    case MENU_HIT_DIALOG:
        if (h.index >= 0 && dlg_ready()) {
            s_dlg.focus = h.index;
            dlg_activate(h.index);
        }
        break;
    case MENU_HIT_HEADER:
        /* Pressed now, acted on at the release over the same button
         * (D7's pressed state; pointer_step). */
        s_hb_press = h.index;
        break;
    case MENU_HIT_SCROLL:
        if (h.part == MENU_PART_THUMB) {
            /* The thumb drags (pointer_step), from where it was taken. */
            s_sb_grab = y - s_lay.sb_thumb.y;
        } else {
            /* The track pages by a view, toward the click (D7). */
            s_scroll[s_page] = menu_layout_page_scroll(&s_lay, y < s_lay.sb_thumb.y ? -1 : 1);
            s_free_scroll = 1;
        }
        break;
    case MENU_HIT_FOOTER:
        if (h.index >= 0) {
            s_foot_sel = h.index;
            foot_press(h.index);
        }
        break;
    case MENU_HIT_TOOLBAR:
        /* A click commits, as A does on the rail's cursor (D6). */
        if (h.index >= 0 && h.index < s_lay.nsec) {
            int p = s_lay_pages[h.index];
            if (p != s_page)
                page_to(p);
            focus_to(MENU_FOCUS_CONTENT);
        }
        break;
    case MENU_HIT_ROW:
        if (h.index < 0 || h.index >= s_nrow || !s_row[h.index].sel)
            break;
        focus_to(MENU_FOCUS_CONTENT);
        s_sel[s_page] = h.index;
        switch (h.part) {
        case MENU_PART_PREV: enhance_menu_event(ENHANCE_EV_LEFT, s_now); break;
        case MENU_PART_NEXT: enhance_menu_event(ENHANCE_EV_RIGHT, s_now); break;
        case MENU_PART_TRACK:
            s_drag_row = h.index;
            drag_to(h.index, x);
            break;
        default:
            /* The pill, the label, the value: the row's A. */
            enhance_menu_event(ENHANCE_EV_OK, s_now);
            break;
        }
        break;
    default:
        /* The backdrop, the panel's bare parts, outside: nothing (D3). */
        break;
    }
    s_need_draw = 1;
}

/* Real motion over a hit: the pointer selects what it rests on. */
static void hover(struct menu_hit h)
{
    int hb = h.region == MENU_HIT_HEADER ? h.index : -1;
    if (h.region != MENU_HIT_TOOLBAR && s_rail_hover) {
        /* Off the rail: the preview ends, the rows have the focus back
         * (focus_to puts the cursor back on the shown page). */
        s_rail_hover = 0;
        if (s_focus == MENU_FOCUS_TOOLBAR)
            focus_to(MENU_FOCUS_CONTENT);
        s_rail_cur = s_page;
        s_need_draw = 1;
    }
    if (hb != s_hb_hover) {
        s_hb_hover = hb;
        s_need_draw = 1;
    }
    switch (h.region) {
    case MENU_HIT_TOOLBAR:
        /* A preview (D7): the ring and the pane on the section under the
         * pointer, the rows still the shown page's; a click opens it. */
        if (h.index >= 0 && h.index < s_lay.nsec
            && (s_focus != MENU_FOCUS_TOOLBAR || s_rail_cur != s_lay_pages[h.index])) {
            if (s_focus != MENU_FOCUS_TOOLBAR)
                s_rail_hover = 1;
            focus_to(MENU_FOCUS_TOOLBAR);
            s_rail_cur = s_lay_pages[h.index];
            s_need_draw = 1;
        }
        s_hover_row = -1;
        return;
    case MENU_HIT_DIALOG:
        if (h.index >= 0 && h.index != s_dlg.focus) {
            s_dlg.focus = h.index;
            s_need_draw = 1;
        }
        break;
    case MENU_HIT_ROW:
        s_hover_row = h.index;
        if (h.index >= 0 && h.index < s_nrow && s_row[h.index].sel
            && (h.index != s_sel[s_page] || s_focus != MENU_FOCUS_CONTENT)) {
            s_sel[s_page] = h.index;
            focus_to(MENU_FOCUS_CONTENT);
            s_need_draw = 1;
        }
        break;
    case MENU_HIT_FOOTER:
        if (h.index >= 0 && (s_focus != MENU_FOCUS_FOOTER || s_foot_sel != h.index)) {
            s_foot_sel = h.index;
            focus_to(MENU_FOCUS_FOOTER);
            s_need_draw = 1;
        }
        break;
    default:
        s_hover_row = -1;
        break;
    }
}

/* The wheel over a slider's or a choice's control (the track, the arrows,
 * the value) steps it; anywhere else, the label included, it scrolls, so
 * a page of sliders still scrolls under the pointer. */
static int wheel_steps(struct menu_hit h)
{
    const struct slot *sl;
    const struct enhance_item *it;
    if (h.region != MENU_HIT_ROW || h.index < 0 || h.index >= s_nrow || !s_row[h.index].sel)
        return 0;
    if (h.part != MENU_PART_TRACK && h.part != MENU_PART_PREV && h.part != MENU_PART_NEXT
        && h.part != MENU_PART_VALUE)
        return 0;
    it = row_item(&s_row[h.index], &sl);
    return it && (it->kind == ENHANCE_ITEM_RANGE || it->kind == ENHANCE_ITEM_CHOICE);
}

/* One pointer snapshot: motion past the threshold, the buttons' edges and
 * the wheel. modal: a capture or the name editor owns the input, so only
 * the on-screen keys take a click. */
static void pointer_step(int modal)
{
    struct xbox_pointer p;
    unsigned down, up;
    int x, y, lx, ly, px, py, w, h, moved, any;
    float s = s_lay_ok ? s_lay.s : 1.0f;
    xbox_InputPointerTake(&p);
    if (p.seq == s_ptr_seq && !p.wheel)
        return;
    s_ptr_seq = p.seq;
    /* A press and its release can both land between two steps (a tap on a
     * trackpad or a touch screen, a window pumped only at flips): the
     * snapshot's pressed bits keep it, at the place it was pressed. */
    down = (p.buttons & ~s_ptr_btn) | p.pressed;
    up = s_ptr_btn & ~p.buttons;
    s_ptr_btn = p.buttons;
    if (p.x < 0 || p.y < 0) {
        /* Off the window's top or left edge (the host captures the mouse
         * while a button is held). A release there still ends a drag, a
         * thumb's grab and a header press, or they stay stuck on; a live
         * drag follows the pointer clamped to the edge. */
        int dragging = (p.buttons & XBOX_POINTER_LEFT) && (s_drag_row >= 0 || s_sb_grab >= 0);
        if (up & XBOX_POINTER_LEFT) {
            s_drag_row = -1;
            s_sb_grab = -1;
            if (s_hb_press >= 0)
                s_need_draw = 1;
            s_hb_press = -1;
        }
        if (!dragging)
            return;
        p.x = p.x < 0 ? 0 : p.x;
        p.y = p.y < 0 ? 0 : p.y;
    }
    nv2a_overlay_placement(&px, &py, &w, &h);
    /* Window pixels to the output's (present.surface=internal scales the
     * output into the window after the present), then to the placement's. */
    x = p.x;
    y = p.y;
    nv2a_overlay_to_output(&x, &y);
    x -= px;
    y -= py;
    lx = x;
    ly = y;
    if (p.pressed & XBOX_POINTER_LEFT) {
        lx = p.press[0].x;
        ly = p.press[0].y;
        nv2a_overlay_to_output(&lx, &ly);
        lx -= px;
        ly -= py;
    }
    if (p.placed != s_ptr_placed) {
        /* D3: the host put the cursor here (the capture's warp, or its end
         * as the menu opened). That is where the resting cursor is, not
         * motion, so its hover takes nothing; the move Wine posts for it,
         * at the same place, is under the threshold from here. */
        MTRACE("pointer placed %d,%d (was %d,%d)\n", p.x, p.y, s_ptr_ax, s_ptr_ay);
        s_ptr_placed = p.placed;
        s_ptr_ax = p.x;
        s_ptr_ay = p.y;
        moved = 0;
    } else {
        moved = menu_pointer_moved(s_ptr_ax, s_ptr_ay, p.x, p.y, s);
        if (moved && !s_mouse)
            MTRACE("pointer moved %d,%d from %d,%d\n", p.x, p.y, s_ptr_ax, s_ptr_ay);
    }
    if (moved) {
        s_ptr_ax = p.x;
        s_ptr_ay = p.y;
    }
    s_ptr_x = x;
    s_ptr_y = y;
    if (up & XBOX_POINTER_LEFT) {
        s_drag_row = -1;
        s_sb_grab = -1;
        hb_release(x, y);
    }
    any = moved || down || p.wheel;
    if (!any)
        return;
    dev_mouse();
    if (modal) {
        int r, c;
        /* A capture takes a click as the input to bind (capture_step). */
        if (s_cap.phase == CAP_ARMED)
            s_cap.clicks |= down;
        if (s_cap.phase != CAP_OFF || !s_name_on)
            return;
        if ((down & XBOX_POINTER_LEFT) && s_osk.on && s_osk_lay_ok
            && enhance_osk_hit(&s_osk_lay, lx, ly, &r, &c)) {
            s_osk.row = r;
            s_osk.col = c;
            osk_press();
        } else if (down & XBOX_POINTER_RIGHT) {
            name_cancel();
        }
        s_need_draw = 1;
        return;
    }
    if (!s_lay_ok)
        return;
    {
        struct menu_hit ht = menu_hit(&s_lay, x, y);
        if (moved && s_drag_row >= 0 && (p.buttons & XBOX_POINTER_LEFT)) {
            drag_to(s_drag_row, x);
            s_need_draw = 1;
        } else if (moved && s_sb_grab >= 0 && (p.buttons & XBOX_POINTER_LEFT)) {
            /* The thumb follows the pointer; the selection stays (re_anchor). */
            s_scroll[s_page] = menu_layout_thumb_scroll(&s_lay, y - s_sb_grab);
            s_free_scroll = 1;
            s_need_draw = 1;
        } else if (moved && !p.buttons) {
            hover(ht);
        }
        if (down & XBOX_POINTER_LEFT)
            click(lx == x && ly == y ? ht : menu_hit(&s_lay, lx, ly), lx, ly);
        /* A tap's drag ended in the same step it began, and a tap on a
         * header button is its press and its release. */
        if (!(p.buttons & XBOX_POINTER_LEFT)) {
            s_drag_row = -1;
            s_sb_grab = -1;
            if (down & XBOX_POINTER_LEFT)
                hb_release(x, y);
        }
        if (down & XBOX_POINTER_RIGHT) {
            /* The pad's B: up a level, then out; in the dialog, Go Back. */
            MTRACE("right click\n");
            if (s_dlg.on) {
                if (dlg_ready())
                    dlg_activate(DLG_BACK);
            } else {
                enhance_menu_event(ENHANCE_EV_BACK, s_now);
            }
            s_need_draw = 1;
        }
        if (p.wheel && !s_dlg.on && wheel_steps(ht)) {
            /* Over a slider's or a choice's control: one step a notch,
             * away from the player up, as Left and Right on the pad. */
            int n = p.wheel < 0 ? -p.wheel : p.wheel;
            MTRACE("wheel %d step row %d\n", p.wheel, ht.index);
            focus_to(MENU_FOCUS_CONTENT);
            int type = s_row[ht.index].type, ref = s_row[ht.index].ref;
            for (int i = 0; i < n; i++) {
                s_sel[s_page] = ht.index;
                enhance_menu_event(p.wheel > 0 ? ENHANCE_EV_RIGHT : ENHANCE_EV_LEFT, s_now);
                /* A step can change the rows (a choice that shows or
                 * hides others): the hit's index may name another row
                 * now, so the rest of the notches stop here. */
                if (ht.index >= s_nrow || s_row[ht.index].type != type
                    || s_row[ht.index].ref != ref)
                    break;
            }
            s_need_draw = 1;
        } else if (p.wheel && !s_dlg.on && ht.region == MENU_HIT_DETAIL) {
            /* Over the pane, the help scrolls a line a notch (D5). */
            int n = p.wheel < 0 ? -p.wheel : p.wheel;
            for (int i = 0; i < n; i++)
                enhance_menu_event(p.wheel > 0 ? ENHANCE_EV_SCROLL_UP : ENHANCE_EV_SCROLL_DOWN,
                                   s_now);
            s_need_draw = 1;
        } else if (p.wheel && !s_dlg.on && ht.region != MENU_HIT_NONE
                   && ht.region != MENU_HIT_BACKDROP) {
            /* Away from the player scrolls up; the selection stays where it
             * is until a key or the pad moves it (re_anchor). The rows'
             * heights differ (D3): the layout says how far a scroll goes. */
            int max = s_lay.max_scroll, *sc = &s_scroll[s_page];
            *sc -= p.wheel;
            if (*sc > max)
                *sc = max;
            if (*sc < 0)
                *sc = 0;
            s_free_scroll = 1;
            MTRACE("wheel %d scroll %d\n", p.wheel, *sc);
            s_need_draw = 1;
        }
    }
}

/* The menu's keys (D7). enhance_menu_reads_key names them to the actions
 * layer, so a game binding on one (the free camera's Home and End) never
 * fires while the open menu takes it. */
static const struct { int vk; enum enhance_menu_event ev; } k_keys[] = {
    { 0x0D, ENHANCE_EV_OK }, { 0x20, ENHANCE_EV_OK },
    { 0x1B, ENHANCE_EV_BACK }, { 0x08, ENHANCE_EV_BACK },
    { 'Q', ENHANCE_EV_PAGE_PREV }, { 'E', ENHANCE_EV_PAGE_NEXT },
    { 0x21, ENHANCE_EV_PAGE_UP }, { 0x22, ENHANCE_EV_PAGE_DOWN },
    { 0x24, ENHANCE_EV_HOME }, { 0x23, ENHANCE_EV_END },
    { 0x74, ENHANCE_EV_SAVE }, { 0x2E, ENHANCE_EV_CLEAR },
    { 0x70, ENHANCE_EV_HINTS }, { 0x71, ENHANCE_EV_SIZE },
};
/* The dialog's Tab and access keys. */
static const int k_dlg_keys[] = { 0x09, 'N', 'S', 'R', 'G' };
/* An S that went down as the menu's (with Ctrl, or under the leave
 * dialog): the actions layer's to skip until it is let go. Poll thread. */
static int s_s_claim;

/* 1 when the open menu reads vk: k_keys, the arrows, Tab (Ctrl+Tab too)
 * and S with Ctrl; the dialog's access keys while it is up. Called from the
 * poll thread's action step: state reads only. */
static int enhance_menu_reads_key(int vk)
{
    int dlg, reset;
    if (__atomic_load_n(&s_state, __ATOMIC_RELAXED) != ST_OPEN)
        return 0;
    if ((vk >= 0x25 && vk <= 0x28) || vk == 0x09)
        return 1;
    for (unsigned i = 0; i < sizeof k_keys / sizeof k_keys[0]; i++)
        if (k_keys[i].vk == vk)
            return 1;
    dlg = __atomic_load_n(&s_dlg.on, __ATOMIC_RELAXED);
    reset = __atomic_load_n(&s_dlg.kind, __ATOMIC_RELAXED) == DLG_RESET;
    if (vk == 'S') {
        /* S is Ctrl+S's or the leave dialog's Save; a bare S is the
         * game's. Claimed per press: an S that went down as the menu's
         * stays the menu's until let go, though Ctrl goes first. */
        if (!xbox_FramebufferKeyDown('S'))
            s_s_claim = 0;
        else if ((dlg && !reset) || xbox_FramebufferKeyDown(XBOX_VK_CONTROL))
            s_s_claim = 1;
        return s_s_claim;
    }
    /* The dialog's access keys, the kind's own: N for the leave dialog,
     * R for Files' reset, G for both (dlg_key). */
    if (dlg)
        return vk == 'G' || (vk == 'N' && !reset) || (vk == 'R' && reset);
    return 0;
}

static void input_step(uint64_t now)
{
    uint32_t held = 0, press;
    int dir = 0, redraw = 0, n_pad;
    const struct menu_pad_event *pad_ev = menu_pad_events(&n_pad);
    for (int p = 0; p < PORTS; p++)
        held |= s_held[p];
    for (int src = 1; src < INPUT_SRC_COUNT; src++)
        if ((held & (1u << src)) & k_host_only)
            s_extra_t[src] = now ? now : 1;
    press = held & ~s_prev_held;

    if (s_cap.phase != CAP_OFF || s_name_on)
        pointer_step(1);
    if (capture_step(held, now) || name_step(held, press, now)) {
        /* A button that started there is no press of the menu's, and a
         * Cmd+S typed into a name or a capture is no later Save. */
        xbox_InputShortcutTake('S');
        s_rel_armed = s_rel_taint = 0;
        s_need_draw = 1;
        s_prev_held = held;
        keys_latch();
        return;
    }
    pointer_step(0);

    if (press)
        dev_set(0);
#define EV(e) do { redraw |= enhance_menu_event((e), now); } while (0)
    {
        /* D3's owner table: the pad's buttons and their events, the menu's
         * chord buttons on release (A.6). The directions repeat below. */
        uint32_t rel = release_step(held, press);
        for (int i = 0; i < n_pad; i++) {
            uint32_t b = 1u << pad_ev[i].src;
            if (pad_ev[i].repeat)
                continue;
            if (pad_ev[i].on_release ? (rel & b) : (press & b))
                EV((enum enhance_menu_event)pad_ev[i].ev);
        }
    }
    {
        int shift = xbox_FramebufferKeyDown(XBOX_VK_SHIFT) != 0;
        int ctrl = xbox_FramebufferKeyDown(XBOX_VK_CONTROL) != 0;
        /* The dialog's Tab and access keys first: N, S and G are its own. */
        int cmd_s = xbox_InputShortcutTake('S');
        for (unsigned i = 0; i < sizeof k_dlg_keys / sizeof k_dlg_keys[0]; i++)
            if (key_edge(k_dlg_keys[i]) && !(ctrl && k_dlg_keys[i] == 'S')
                && dlg_key(k_dlg_keys[i], shift)) {
                dev_set(1);
                redraw = 1;
            }
        /* Tab and Shift+Tab: the rail, the content and the footer, round
         * (D7); the dialog took it first when it is up. Ctrl+Tab and
         * Ctrl+Shift+Tab are LB and RB. */
        if (s_state == ST_OPEN && !s_dlg.on && ctrl && key_edge(0x09)) {
            dev_set(1);
            EV(shift ? ENHANCE_EV_PAGE_PREV : ENHANCE_EV_PAGE_NEXT);
        } else if (s_state == ST_OPEN && !s_dlg.on && key_edge(0x09)) {
            int f = menu_focus_cycle(s_focus, shift ? -1 : 1);
            dev_set(1);
            if (f == MENU_FOCUS_FOOTER && s_focus != MENU_FOCUS_FOOTER)
                s_foot_sel = enhance_menu_unsaved() > 0 ? MENU_FB_SAVE : MENU_FB_CANCEL;
            focus_to(f);
            redraw = 1;
        }
        for (unsigned i = 0; i < sizeof k_keys / sizeof k_keys[0]; i++)
            if (key_edge(k_keys[i].vk)) {
                dev_set(1);
                if (s_state == ST_OPEN)
                    /* Shift+Esc is Cancel: leave, asking first. */
                    EV(k_keys[i].vk == 0x1B && shift ? ENHANCE_EV_CANCEL : k_keys[i].ev);
            }
        /* Ctrl+S, and Cmd+S on macOS (posted by the host: the key table
         * never sees a Cmd key). In the dialog both are swallowed: the
         * save reflex is no answer to "leave?", only a bare S is. */
        if (s_state == ST_OPEN && !s_dlg.on && ((ctrl && key_edge('S')) || cmd_s)) {
            dev_set(1);
            EV(ENHANCE_EV_SAVE);
        }
    }
    /* Directions repeat while held. */
    if ((held & k_up) || xbox_FramebufferKeyDown(0x26))
        dir = ENHANCE_EV_UP;
    else if ((held & k_down) || xbox_FramebufferKeyDown(0x28))
        dir = ENHANCE_EV_DOWN;
    else if ((held & k_left) || xbox_FramebufferKeyDown(0x25))
        dir = ENHANCE_EV_LEFT;
    else if ((held & k_right) || xbox_FramebufferKeyDown(0x27))
        dir = ENHANCE_EV_RIGHT;
    if (dir && xbox_FramebufferKeyDown(dir == ENHANCE_EV_UP ? 0x26 : dir == ENHANCE_EV_DOWN ? 0x28
                                       : dir == ENHANCE_EV_LEFT ? 0x25 : 0x27))
        dev_set(1);
    if (dir != s_dir) {
        s_dir = dir;
        s_dir_next = now + REPEAT_FIRST;
        if (dir && s_state == ST_OPEN)
            EV((enum enhance_menu_event)dir);
    } else if (dir && now >= s_dir_next) {
        s_dir_next = now + REPEAT_NEXT;
        if (s_state == ST_OPEN)
            EV((enum enhance_menu_event)dir);
    }
    {
        /* The right stick scrolls the pane, repeating as the d-pad does. */
        int rs = (held & (1u << INPUT_SRC_RSTICK_UP)) ? ENHANCE_EV_SCROLL_UP
               : (held & (1u << INPUT_SRC_RSTICK_DOWN)) ? ENHANCE_EV_SCROLL_DOWN : 0;
        if (rs != s_rs_dir) {
            s_rs_dir = rs;
            s_rs_next = now + REPEAT_FIRST;
            if (rs && s_state == ST_OPEN)
                EV((enum enhance_menu_event)rs);
        } else if (rs && now >= s_rs_next) {
            s_rs_next = now + REPEAT_NEXT;
            if (s_state == ST_OPEN)
                EV((enum enhance_menu_event)rs);
        }
    }
#undef EV
    if (redraw)
        s_need_draw = 1;
    s_prev_held = held;
    keys_latch();
}

/* ---- drawing -------------------------------------------------------------- */

/* s as the theme cases the header role (D2: upper in the stock display
 * face), into out. Basic Latin and the Latin-1 letters, each the same
 * number of bytes cased, so the label's room holds it; anything else is
 * left as written. */
static const char *header_cased(const char *s, char *out, size_t n)
{
    size_t i;
    if (nv2a_ovl_theme()->header_case != OVL_CASE_UPPER || !n)
        return s;
    for (i = 0; s[i] && i + 1 < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'a' && c <= 'z')
            c = (unsigned char)(c - 'a' + 'A');
        /* U+00E0..U+00FE less U+00F7 (the division sign): C3 A0..BE. */
        else if (c >= 0xA0 && c <= 0xBE && c != 0xB7 && i > 0 && (unsigned char)s[i - 1] == 0xC3)
            c = (unsigned char)(c - 0x20);
        out[i] = (char)c;
    }
    /* Cut short by the buffer: back to a character's first byte. */
    while (s[i] && i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80)
        i--;
    out[i] = 0;
    return out;
}

static int text_w(mu_Font f, const char *s)
{
    return nv2a_ovl_text_width(f, s, -1);
}

/* s cut to fit w with an ellipsis; returns the bytes to draw (out holds
 * the cut text). */
static const char *fit(mu_Font f, const char *s, int w, char *out, size_t n)
{
    size_t len = strlen(s);
    if (text_w(f, s) <= w)
        return s;
    while (len > 0) {
        len--;
        /* Back to a UTF-8 lead byte. */
        while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80)
            len--;
        snprintf(out, n, "%.*s\xE2\x80\xA6", (int)len, s);
        if (text_w(f, out) <= w)
            return out;
    }
    snprintf(out, n, "\xE2\x80\xA6");
    return out;
}

/* fit for a row's label or value: nothing rather than a bare ellipsis,
 * which reads as a value of its own ("< ...>" on the Deck at ui 2). */
static const char *fit_some(mu_Font f, const char *s, int w, char *out, size_t n)
{
    const char *v = fit(f, s, w, out, n);
    return v == out && !strcmp(out, "\xE2\x80\xA6") && strcmp(s, out) ? "" : v;
}

/* The least fit_some shows of s: its first character and an ellipsis, or
 * all of s when that is narrower (the layout's row_*_min_w). */
static int cut_min_w(mu_Font f, const char *s)
{
    char b[16];
    size_t k = 1;
    int w = text_w(f, s), m;
    if (!*s)
        return 0;
    while (s[k] && ((unsigned char)s[k] & 0xC0) == 0x80 && k < 8)
        k++;
    snprintf(b, sizeof b, "%.*s\xE2\x80\xA6", (int)k, s);
    m = text_w(f, b);
    return m < w ? m : w;
}

/* fit for text with tokens: cut only outside a token, so a glyph is
 * whole or gone. */
static const char *tok_fit(mu_Font f, const char *s, int w, char *out, size_t n)
{
    size_t len = strlen(s);
    if (tok_w(f, s) <= w)
        return s;
    while (len > 0) {
        const char *open;
        len--;
        while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80)
            len--;
        /* Inside a token: back to its brace. */
        for (open = s + len; open > s && open[-1] != '{' && open[-1] != '}'; open--)
            ;
        if (open > s && open[-1] == '{')
            len = (size_t)(open - 1 - s);
        snprintf(out, n, "%.*s\xE2\x80\xA6", (int)len, s);
        if (tok_w(f, out) <= w)
            return out;
    }
    snprintf(out, n, "\xE2\x80\xA6");
    return out;
}

/* The pill (11u x 6u): its knob inset three quarters of a unit. On, an
 * accent fill and an on_accent knob; off, a 2 px line outline around the
 * row's own colour (under) and a text_dim knob (D8). The white knob on
 * the accent was 1.93:1, and the off state's fill all but vanished into
 * the panel. */
#define PILL_OUTLINE_PX 2
static void draw_pill(mu_Context *ctx, mu_Rect r, int on, int dim, int u, mu_Color under)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    int in = (3 * u + 2) / 4, k = r.h - 2 * in, kx = on ? r.x + r.w - k - in : r.x + in;
    int o = PILL_OUTLINE_PX;
    if (on) {
        nv2a_ovl_ui_rrect(ctx, r, r.h / 2, 1.0f, dim ? t->text_dim : t->accent);
    } else {
        nv2a_ovl_ui_rrect(ctx, r, r.h / 2, 1.0f, t->line);
        nv2a_ovl_ui_rrect(ctx, mu_rect(r.x + o, r.y + o, r.w - 2 * o, r.h - 2 * o), r.h / 2 - o,
                          1.0f, under);
    }
    nv2a_ovl_ui_rrect(ctx, mu_rect(kx, r.y + in, k, k), k / 2, 1.0f,
                      on ? t->on_accent : t->text_dim);
}

static mu_Rect mr(struct menu_rect r)
{
    return mu_rect(r.x, r.y, r.w, r.h);
}

/* The item a row sets, NULL for none; *sl its slot or NULL. */
static const struct enhance_item *row_item(const struct row *rw, const struct slot **sl)
{
    *sl = rw->type == R_SLOT ? &s_slot[rw->ref] : NULL;
    return *sl ? (*sl)->it : rw->type == R_PARAM ? &s_pitem[rw->ref]
         : rw->type == R_PROFILE ? &k_profile_item : NULL;
}

/* A row's value as drawn: with the setting's unit, a toggle's aside. */
static void row_uv(const struct row *rw, char *uv, size_t n)
{
    const struct slot *sl;
    const struct enhance_item *it = row_item(rw, &sl);
    const char *unit = NULL;
    if (sl && sl->dset >= 0) {
        int m;
        uint32_t k;
        unit = dset_of(it, &m, &k)->unit;
    }
    if (unit && *unit && it->kind != ENHANCE_ITEM_TOGGLE)
        snprintf(uv, n, "%s%s", rw->value, unit);
    else
        snprintf(uv, n, "%s", rw->value);
}

/* Decimals in a value's text: the digits after its point. */
static int text_decimals(const char *v)
{
    const char *d = strchr(v, '.');
    int n = 0;
    if (d)
        for (d++; *d >= '0' && *d <= '9'; d++)
            n++;
    return n;
}

/* The widest value a range row can show: its bounds at the step's
 * decimals (or the value's, when it shows more), with its unit. The track
 * narrows against this, not the value shown, so it stays put while the
 * value changes ("1" to "1.25"), and a drag maps the pointer through the
 * same rect at every step. Digits are tabular, so the bounds are the
 * widest. */
static int range_max_w(const struct row *rw, const struct enhance_item *it, mu_Font fv,
                       const char *uv)
{
    double x = it->step > 0 ? it->step : 1;
    int d = 0, w = text_w(fv, uv);
    const char *unit = uv + strlen(rw->value);
    char b[VAL_MAX + 40];
    while (d < 6 && fabs(x - floor(x + 0.5)) > 1e-6) {
        x *= 10;
        d++;
    }
    if (text_decimals(rw->value) > d)
        d = text_decimals(rw->value);
    for (int k = 0; k < 2; k++) {
        int bw;
        snprintf(b, sizeof b, "%.*f%s", d, k ? it->hi : it->lo, unit);
        bw = text_w(fv, b);
        w = bw > w ? bw : w;
    }
    return w;
}

/* The row's control for the layout, the value's width beside it and, for
 * a range, the widest value it can show. */
static int row_kind(const struct row *rw, mu_Font fv, int *vw, int *vmax)
{
    const struct slot *sl;
    const struct enhance_item *it = row_item(rw, &sl);
    char uv[VAL_MAX + 32];
    *vw = *vmax = 0;
    if (rw->type == R_HEADER)
        return MENU_ROW_HEADER;
    if (rw->type == R_TEXT)
        return rw->more ? MENU_ROW_PARA_MORE : MENU_ROW_PARA;
    if (rw->type == R_MOD || (it && it->kind == ENHANCE_ITEM_TOGGLE))
        return MENU_ROW_TOGGLE;
    if (it && (it->kind == ENHANCE_ITEM_RANGE || it->kind == ENHANCE_ITEM_CHOICE)) {
        row_uv(rw, uv, sizeof uv);
        *vw = *vmax = text_w(fv, uv);
        if (it->kind == ENHANCE_ITEM_RANGE && it->hi > it->lo)
            *vmax = range_max_w(rw, it, fv, uv);
        return it->kind == ENHANCE_ITEM_RANGE ? MENU_ROW_RANGE : MENU_ROW_CHOICE;
    }
    return MENU_ROW_PLAIN;
}

/* The words after a row's label: its class (who forced it, or when a
 * change applies; none for one that shows now) and its note. */
static void row_lead(const struct row *rw, const char **cls, const char **note, char *forced,
                     size_t n)
{
    const struct slot *sl;
    const struct enhance_item *it = row_item(rw, &sl);
    const char *envname = sl ? sl->envname : rw->type == R_PROFILE ? shader_edit_forced() : NULL;
    int ro = (sl && sl->env) || (rw->type == R_PROFILE && envname);
    *cls = *note = NULL;
    if (it && it->kind != ENHANCE_ITEM_INFO) {
        if (sl && sl->off) {
            *cls = "unavailable";
        } else if (sl && sl->forced_by) {
            snprintf(forced, n, "setting set by %s", sl->forced_by);
            *cls = forced;
        } else if (ro) {
            if (envname)
                snprintf(forced, n, "set by %s", envname);
            else
                snprintf(forced, n, "(environment)");
            *cls = forced;
        } else if (it->live == ENHANCE_LIVE || it->live == ENHANCE_LIVE_FLUSH
                   || (it->live == ENHANCE_LIVE_RESTART && !item_restart(it))) {
            /* Applies now: no mark (D10 keeps the dot for "unsaved"). */
        } else {
            *cls = it->live == ENHANCE_LIVE_RESTART ? "applies at restart"
                 : it->live == ENHANCE_LIVE_ACTIVATE ? "next activation"
                 : "next stage";
        }
        *note = it->note;
    } else if (rw->note && *rw->note) {
        *note = rw->note;   /* a control's "while flying" */
    }
}

/* The label and the words after it, with their gaps (draw_row's x before
 * the value): a choice's arrows stop there while the row holds both
 * (enhance_menu_layout.h, row_lead_w). */
static int row_lead_w(const struct row *rw, mu_Font fb, mu_Font fs, int u)
{
    char forced[96];
    const char *cls, *note;
    int w = text_w(fb, rw->label) + MENU_U_GAP * u;
    row_lead(rw, &cls, &note, forced, sizeof forced);
    if (cls)
        w += text_w(fs, cls) + MENU_U_GAP * u;
    if (note)
        w += text_w(fs, note) + MENU_U_GAP * u;
    return w;
}

/* f's text with its baseline on base (D2: every run of a row sits on the
 * row's). */
static void text_on(mu_Context *ctx, mu_Font f, const char *str, int x, int base, mu_Color c)
{
    mu_draw_text(ctx, f, str, -1, mu_vec2(x, top_for(f, base)), c);
}

/* An outline of w pixels inside r, rounded by rad: the focus ring. */
static void draw_ring(mu_Context *ctx, mu_Rect r, int w, int rad, mu_Color c, mu_Color fill)
{
    nv2a_ovl_ui_rrect(ctx, r, rad, 1.0f, c);
    nv2a_ovl_ui_rrect(ctx, mu_rect(r.x + w, r.y + w, r.w - 2 * w, r.h - 2 * w),
                      rad > w ? rad - w : 0, 1.0f, fill);
}

/* p wrapped to w in f, at most n lines, into out: the lines joined by
 * newlines. With cut, text left after the last line ends it in an
 * ellipsis (D11.7: never cut silently); a paragraph's rows hold all of
 * theirs. cut 2 leaves that last line and the rest joined but not fitted,
 * for the ctest: the fit cuts back inside a line a hard break filled, so
 * a join's mistake only shows there. Returns the lines. */
static int wrap_lines(mu_Font f, const char *p, int w, int n, int cut, char *out, size_t on)
{
    size_t o = 0;
    int i;
    out[0] = 0;
    for (i = 0; i < n && p && *p; i++) {
        char line[PARA_LEN], rest[PARA_LEN * 2 + 2];
        const char *v = line;
        size_t k = wrap_take(f, p, w, sizeof line - 1);
        int mid;
        if (!k && *p != '\n')
            break;
        /* A break inside a word (one wider than the line, cut at a
         * character) has no space to put back when the line is joined. */
        mid = k && p[k] && p[k] != ' ' && p[k] != '\n';
        snprintf(line, sizeof line, "%.*s", (int)k, p);
        p = wrap_next(p, k);
        if (cut && i == n - 1 && *p) {
            /* This line and the rest on one, cut to fit with an ellipsis. */
            snprintf(rest, sizeof rest, "%s%s%s", line, mid ? "" : " ", p);
            for (char *q = rest; *q; q++)
                if (*q == '\n')
                    *q = ' ';
            v = cut == 2 ? rest : tok_fit(f, rest, w, line, sizeof line);
        }
        o += (size_t)snprintf(out + o, o < on ? on - o : 0, "%s%s", i ? "\n" : "", v);
        if (o >= on)
            break;
    }
    return i;
}

/* A paragraph's or a hint's lines: wrap_lines's, from top, lh apart. */
static void draw_lines(mu_Context *ctx, mu_Font f, const char *p, int x, int top, int w, int lh,
                       int n, int cut, mu_Color c)
{
    char buf[PARA_LEN * 2];
    char *q = buf;
    n = wrap_lines(f, p, w, n, cut, buf, sizeof buf);
    for (int i = 0; i < n; i++) {
        char *e = strchr(q, '\n');
        if (e)
            *e = 0;
        tok_draw(ctx, f, q, x, top + i * lh, c);
        q = e ? e + 1 : q + strlen(q);
    }
}

static void draw_row(mu_Context *ctx, const struct row *rw, const struct menu_layout_row *vr,
                     int selected, const struct menu_layout *l)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    float s = l->s;
    int u = l->u;
    mu_Font fb = role_font(OVL_ROLE_BODY, s);
    mu_Font fs = role_font(OVL_ROLE_SMALL, s);
    /* Every value (a slider's, a choice's, a text one's) in tabular
     * digits, whose zero is plain (D2): the face's own is slashed, and a
     * choice drawn in the body font showed it (Anisotropic filtering 0). */
    mu_Font fv = nv2a_ovl_role_font(OVL_ROLE_BODY, s, 1);
    mu_Rect r = mr(vr->r);
    int base = vr->base, x = vr->line.x, right = vr->line.x + vr->line.w;
    const struct slot *sl;
    const struct enhance_item *it = row_item(rw, &sl);
    const char *envname = sl ? sl->envname : rw->type == R_PROFILE ? shader_edit_forced() : NULL;
    int ro = (sl && (sl->env || sl->off)) || (rw->type == R_PROFILE && envname);
    mu_Color tint = rw->tint == TINT_BAD ? t->bad : rw->tint == TINT_WARN ? t->warn : t->text_dim;
    char cut[VAL_MAX * 2], forced[96], uv[VAL_MAX + 32], lab_cut[sizeof rw->label + 4];
    const char *v, *cls, *note, *lab;
    int room;
    /* D10: a dot before the label while unsaved, and the value bright only
     * where it differs from stock, so a page shows what was changed. */
    int marked = rw->type == R_SLOT || rw->type == R_MOD || rw->type == R_BIND
              || rw->type == R_CTL || rw->type == R_PARAM || rw->type == R_PROFILE;
    int st = marked ? row_state(rw) : 0;
    mu_Color vcol = ro ? t->text_dim : !marked || (st & ENHANCE_ROW_NONDEFAULT) ? t->text
                                                                                : t->text_dim;

    if (rw->type == R_HEADER) {
        /* D11.11: 4u of air, the header line, 1u. */
        /* The display face, cased by the theme (D2, D8); the value after
         * it is small text on the same baseline. */
        mu_Font fh = role_font(OVL_ROLE_HEADER, s);
        char hcut[sizeof lab_cut + 4];
        /* Fitted to the line (D11.7): a mod's name, cased, ran under the
         * scrollbar and out of the panel. */
        const char *hl = fit_some(fh, header_cased(rw->label, lab_cut, sizeof lab_cut), right - x,
                                  hcut, sizeof hcut);
        text_on(ctx, fh, hl, x, base, t->header_text);
        /* Cut to the room the label leaves: the Chain header's error holds
         * a path, and drawn whole it ran over the label and out of the
         * panel. */
        if (rw->value[0]) {
            v = fit_some(fs, rw->value, right - x - text_w(fh, hl) - MENU_U_AIR * u, cut, sizeof cut);
            text_on(ctx, fs, v, right - text_w(fs, v), base, tint);
        }
        return;
    }
    if (rw->type == R_TEXT) {
        /* D11.2: the label on a caption line, the text under it at the
         * row's full width in para lines. */
        mu_Font fc = role_font(OVL_ROLE_CAPTION, s), fp = role_font(OVL_ROLE_PARA, s);
        if (!rw->more)
            text_on(ctx, fc, rw->label, x, base, t->text_dim);
        draw_lines(ctx, fp, rw->para ? rw->para : rw->value, vr->text.x, vr->text.y, vr->text.w,
                   l->lh[MENU_ROLE_PARA], rw->lines > 0 ? rw->lines : 1, 0,
                   rw->tint ? tint : t->text);
        return;
    }
    if (selected) {
        /* D6: the selection's fill; while the rows have the focus, a 1u
         * accent bar at its left and the max(2, 1u) ring on its edge too.
         * With the focus on the rail or the footer the row is only
         * remembered: an accent on it read as a second focus. Its inline
         * hint is the row's too. */
        if (s_focus == MENU_FOCUS_CONTENT) {
            draw_ring(ctx, r, l->ring, u, t->focus_ring, t->sel_fill);
            mu_draw_rect(ctx, mu_rect(r.x, r.y + u, MENU_U_RGAP * u, r.h - 2 * u), t->accent);
        } else {
            nv2a_ovl_ui_rrect(ctx, r, u, 1.0f, t->sel_fill);
        }
    }
    if (vr->hint.h > 0 && rw->help[0]) {
        s_tok_row = row_owner(rw);
        draw_lines(ctx, fs, rw->help, vr->hint.x, vr->hint.y, vr->hint.w, l->lh[MENU_ROLE_SMALL],
                   vr->hint.h / l->lh[MENU_ROLE_SMALL], 1, t->text_dim);
        s_tok_row = -2;
    }
    if (st & ENHANCE_ROW_UNSAVED) {
        /* A 2u dot centred in the 4u gutter left of the label. */
        int d = MENU_U_DOT * u, dx = x - (MENU_U_PAD + MENU_U_DOT) / 2 * u;
        nv2a_ovl_ui_rrect(ctx, mu_rect(dx, vr->line.y + (vr->line.h - d) / 2, d, d), d / 2, 1.0f,
                          t->accent);
    }
    /* The label, then its class: nothing for a change that shows now (the
     * common case), words for one that waits. Small runs take the row's
     * baseline (D11.8), so the words after a label sit on its line. */
    /* All of it inside the label's room, which ends before the value
     * controls (a Mods row's ">" too): the note goes first, then the
     * class, then the label is cut. */
    row_lead(rw, &cls, &note, forced, sizeof forced);
    room = vr->label.w - (rw->type == R_MOD ? text_w(fb, ">") + MENU_U_GAP * u : 0);
    /* A text value (a binding's names, an info line) has no rect of its
     * own: it takes what the lead leaves. It keeps its width, up to a
     * third of the line, so the note and then the label give way first
     * (ui 2 on the Deck at 4:3 drew "Toggle HUD while flying" and a bare
     * ellipsis for its keys). A third, not a choice's half: a binding's
     * names run long, and at half "Toggle flight" was cut for them. */
    if (rw->value[0] && vr->pill.w == 0 && vr->track.w == 0 && vr->next.w == 0) {
        int keep = text_w(fv, rw->value), lo = cut_min_w(fv, rw->value);
        if (rw->glyph[0] && tok_w(fb, rw->glyph) < keep)
            keep = tok_w(fb, rw->glyph);
        /* Its first character and an ellipsis before the third. */
        lo = lo > room / 3 ? lo : room / 3;
        keep = keep < lo ? keep : lo;
        room -= keep + MENU_U_GAP * u;
    }
    /* No room for a letter of it: no label, not a bare "…" (fit_some). */
    lab = text_w(fb, rw->label) <= room ? rw->label
        : fit_some(fb, rw->label, room, lab_cut, sizeof lab_cut);
    if (*lab)
        text_on(ctx, fb, lab, x, base, ro || rw->dim ? t->text_dim : t->text);
    room -= text_w(fb, lab) + MENU_U_GAP * u;
    x += text_w(fb, lab) + MENU_U_GAP * u;
    if (cls && text_w(fs, cls) > room)
        cls = note = NULL;
    if (cls) {
        text_on(ctx, fs, cls, x, base,
                !ro && it && item_restart(it) ? t->warn : t->text_dim);
        room -= text_w(fs, cls) + MENU_U_GAP * u;
        x += text_w(fs, cls) + MENU_U_GAP * u;
    }
    if (note && text_w(fs, note) > room)
        note = NULL;
    if (note) {
        text_on(ctx, fs, note, x, base, t->text_dim);
        room -= text_w(fs, note) + MENU_U_GAP * u;
        x += text_w(fs, note) + MENU_U_GAP * u;
    }
    row_uv(rw, uv, sizeof uv);

    if (rw->type == R_MOD || (it && it->kind == ENHANCE_ITEM_TOGGLE)) {
        int on = rw->type == R_MOD ? xbox_mod_switched(rw->ref) : on_text(rw->value);
        draw_pill(ctx, mr(vr->pill), on, ro, u, selected ? t->sel_fill : t->popup);
        if (rw->type == R_MOD) {
            enum xbox_mod_state st = xbox_mod_state(rw->ref);
            const char *w = st == XBOX_MOD_FAILED ? "failed"
                          : xbox_mod_net_off(rw->ref) ? "off online"
                          : st == XBOX_MOD_RESTART || !xbox_mod_has_on_enable(rw->ref)
                              ? "applies at restart" : NULL;
            if (w && text_w(fs, w) <= room)
                text_on(ctx, fs, w, x, base, st == XBOX_MOD_FAILED ? t->bad : t->warn);
            /* Every mod has a page (D5). */
            text_on(ctx, fb, ">", vr->pill.x - MENU_U_AIR * u - text_w(fb, ">"), base, t->text_dim);
        }
        return;
    }
    if (it && it->kind == ENHANCE_ITEM_RANGE) {
        struct menu_rect tr = vr->track;
        /* D3's knob: 3.5u rounded to a whole unit. */
        int kn = MENU_U_KNOB * u, cy = tr.y + tr.h / 2;
        double f = it->hi > it->lo ? (atof(rw->value) - it->lo) / (it->hi - it->lo) : 0;
        int fx;
        f = f < 0 ? 0 : f > 1 ? 1 : f;
        fx = tr.x + (int)(f * tr.w + 0.5);
        nv2a_ovl_ui_rrect(ctx, mr(tr), tr.h / 2, 1.0f, t->line);
        nv2a_ovl_ui_rrect(ctx, mu_rect(tr.x, tr.y, fx - tr.x, tr.h), tr.h / 2, 1.0f,
                          ro ? t->text_dim : t->accent);
        nv2a_ovl_ui_rrect(ctx, mu_rect(fx - kn / 2, cy - kn / 2, kn, kn), kn / 2, 1.0f, t->text);
        v = fit_some(fv, uv, vr->value.w, cut, sizeof cut);
        text_on(ctx, fv, v, vr->value.x + vr->value.w - text_w(fv, v), base, vcol);
        return;
    }
    if (it && it->kind == ENHANCE_ITEM_CHOICE) {
        /* The layout puts the arrows after the label (row_lead_w) while
         * the row holds both, else gives the value its own room first and
         * cuts the label; a value wider than its rect (a pack's path) is
         * cut there, and a tap lands on the arrow drawn. The
         * arrows sit in the middle of their 6u hit areas. */
        v = fit_some(fv, uv, vr->value.w, cut, sizeof cut);
        text_on(ctx, fb, ">", vr->next.x + (vr->next.w - text_w(fb, ">")) / 2, base, t->text_dim);
        text_on(ctx, fv, v, vr->value.x, base, ro ? t->text_dim : rw->tint ? tint : vcol);
        text_on(ctx, fb, "<", vr->prev.x + (vr->prev.w - text_w(fb, "<")) / 2, base, t->text_dim);
        return;
    }
    /* Text values (info, bindings, Save's path): right-aligned, cut to the
     * room the label left. */
    if (rw->type == R_CTL && s_cap.phase != CAP_OFF && s_cap.what != CAP_ACTION
        && s_cap.id == rw->ref) {
        /* fit_some: a narrow row shows the prompt's start, never a bare
         * ellipsis in the warn colour. */
        v = fit_some(fb, s_cap.what == CAP_CTL_STICK ? "push a stick\xE2\x80\xA6"
                                                    : "press a key, a click or a button\xE2\x80\xA6",
                     right - x, cut, sizeof cut);
        text_on(ctx, fb, v, right - text_w(fb, v), base, t->warn);
        return;
    }
    if (rw->type == R_BIND && s_cap.phase != CAP_OFF && s_cap.what == CAP_ACTION
        && s_cap.id == rw->ref) {
        v = fit_some(fb, "press a key or a chord\xE2\x80\xA6", right - x, cut, sizeof cut);
        text_on(ctx, fb, v, right - text_w(fb, v), base, t->warn);
        return;
    }
    if (!rw->value[0])
        return;
    /* A binding row: its glyphs while they fit, else the names. The glyphs
     * are boxes inside the body line (D2), on the row's line too. */
    if (rw->glyph[0] && tok_w(fb, rw->glyph) <= right - x) {
        tok_draw(ctx, fb, rw->glyph, right - tok_w(fb, rw->glyph), top_for(fb, base),
                 marked && !rw->tint ? vcol : tint);
        return;
    }
    v = fit_some(fv, rw->value, right - x, cut, sizeof cut);
    text_on(ctx, fv, v, right - text_w(fv, v), base, marked && !rw->tint ? vcol : tint);
}

/* D9a: the unsaved-changes dialog over a dimmed panel. Go Back has the
 * focus when it opens; the access letter of each button is underlined. */
static void draw_dialog(mu_Context *ctx, const struct menu_layout *l)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    float s = l->s;
    int u = l->u;
    mu_Font ft = role_font(OVL_ROLE_BODY, s);
    mu_Font fs = role_font(OVL_ROLE_SMALL, s);
    int pad = l->pad, ly = l->dlg_line_y, ul = u / 4 > 0 ? u / 4 : 1;
    struct menu_rect d = l->dlg;
    static const char k_access[DLG_BUTTONS] = {'N', 'S', 'G'};
    static const char k_reset_access[DLG_RESET_BUTTONS] = {'R', 'G'};
    int reset = s_dlg.kind == DLG_RESET;
    const char *c = s_dlg_shown;
    nv2a_ovl_ui_rrect(ctx, mr(l->panel), MENU_U_RADIUS * u, 1.0f, t->scrim);
    nv2a_ovl_ui_shadow(ctx, mr(d), MENU_U_RADIUS * u, nv2a_ovl_px(s, t->shadow), t->shadow_alpha);
    nv2a_ovl_ui_rrect(ctx, mr(d), MENU_U_RADIUS * u, 1.0f, t->surface_2);
    text_on(ctx, ft, reset ? "Reset everything?" : "Unsaved changes", l->dlg_title.x,
            l->dlg_title.y + l->base[MENU_ROLE_BODY], t->text);
    while (*c) {
        const char *e = strchr(c, '\n');
        char line[256], cut[300];
        size_t n = e ? (size_t)(e - c) : strlen(c);
        if (n >= sizeof line)
            n = sizeof line - 1;
        memcpy(line, c, n);
        line[n] = 0;
        /* One small line box for the dialog, the pane and the hints (D11.4).
         * The lines are wrapped to fit; a failed save's reason, wrapped
         * too, keeps its colour on each of its lines. */
        mu_draw_text(ctx, fs, fit(fs, line, d.w - 2 * pad, cut, sizeof cut), -1,
                     mu_vec2(d.x + pad, ly),
                     s_dlg.err[0] && line[0] && strstr(s_dlg.err, line) ? t->bad : t->text_dim);
        ly += l->dlg_line_h;
        c = e ? e + 1 : c + n;
    }
    /* The glyph hints (D7), in the latest device's family: no "A / Enter"
     * spelled out. */
    enhance_text_draw(ctx, fs, s_dlg_hint, d.x + pad, ly, t->text_dim, XBOX_PAD_FAMILY_AUTO,
                      menu_device());
    for (int b = 0; b < dlg_buttons(); b++) {
        struct menu_rect br = l->dlg_btn[b];
        int off = !reset && b == DLG_SAVE && dlg_save_dead(), foc = b == s_dlg.focus;
        const char *lab = dlg_button(b), *a = strchr(lab, reset ? k_reset_access[b] : k_access[b]);
        mu_Color tc = off ? t->text_dim : t->text;
        int tx = br.x + l->dlg_btn_pad;
        int base = br.y + (br.h - l->lh[MENU_ROLE_SMALL]) / 2 + l->base[MENU_ROLE_SMALL];
        nv2a_ovl_ui_rrect(ctx, mr(br), u, 1.0f,
                          foc ? off ? t->accent_soft : t->accent_wash : t->hover);
        if (foc)
            mu_draw_rect(ctx, mu_rect(br.x, br.y + br.h - u, br.w, u), t->accent);
        text_on(ctx, fs, lab, tx, base, tc);
        if (a) {
            /* Underline the access key: the width of the text before it. */
            char pre[64], one[2] = {*a, 0};
            size_t n = (size_t)(a - lab) < sizeof pre ? (size_t)(a - lab) : sizeof pre - 1;
            memcpy(pre, lab, n);
            pre[n] = 0;
            mu_draw_rect(ctx, mu_rect(tx + text_w(fs, pre), base + ul, text_w(fs, one), ul), tc);
        }
    }
}

static void draw_graph(mu_Context *ctx, mu_Rect g, int u)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    float ms[120], top = 33.4f;
    unsigned n = nv2a_stats_frames(ms, 120);
    /* The bars stand a half unit in from the graph's top and foot. */
    int bw, in = u / 2 > 0 ? u / 2 : 1;
    nv2a_ovl_ui_rrect(ctx, g, MENU_U_RADIUS_CTL * u, 1.0f, t->surface_2);
    if (!n)
        return;
    for (unsigned i = 0; i < n; i++)
        if (ms[i] > top)
            top = ms[i];
    bw = g.w / 120 > 0 ? g.w / 120 : 1;
    for (unsigned i = 0; i < n; i++) {
        int h = (int)(ms[i] / top * (float)(g.h - 2 * in) + 0.5f);
        mu_Color c = ms[i] < 17.5f ? t->good : ms[i] < 34.0f ? t->warn : t->bad;
        if (h < 1)
            h = 1;
        mu_draw_rect(ctx, mu_rect(g.x + g.w - (int)(n - i) * bw, g.y + g.h - in - h, bw - (bw > 2), h),
                     c);
    }
}

/* The section rail (D1, D6): icons, and their labels in the expanded mode,
 * at a width the focus never changes. The shown page has a 1u accent bar
 * at its left and an accent icon; with the rail focused the ring marks
 * the cursor, which may be another section (the preview). A dot marks a
 * section Save has not written (D10). */
static void draw_rail(mu_Context *ctx, const struct menu_layout *l, const int *pages)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    int u = l->u, d = MENU_U_DOT * u;
    mu_Font fb = role_font(OVL_ROLE_BODY, l->s);
    /* The rule between the rail and the section, inside the rail's edge. */
    mu_draw_rect(ctx, mu_rect(l->bar.x + l->bar.w - 1, l->bar.y, 1, l->bar.h), t->rule);
    for (int i = 0; i < l->nsec; i++) {
        int p = pages[i], on = p == s_page;
        struct menu_rect e = l->sec[i], ic = l->sec_icon[i];
        if (e.h <= 0)
            continue; /* scrolled out of a short rail */
        if (s_focus == MENU_FOCUS_TOOLBAR && p == s_rail_cur)
            draw_ring(ctx, mr(e), l->ring, u, t->focus_ring, t->sel_fill);
        else if (on)
            nv2a_ovl_ui_rrect(ctx, mr(e), u, 1.0f, t->sel_fill);
        if (on)
            mu_draw_rect(ctx, mu_rect(e.x, e.y + u, MENU_U_RGAP * u, e.h - 2 * u), t->accent);
        nv2a_ovl_ui_glyph(ctx, nv2a_ovl_glyph_icon(k_page_icon[p]), mr(ic),
                          on ? t->accent : t->text_dim);
        if (page_unsaved(p))
            nv2a_ovl_ui_rrect(ctx, mu_rect(ic.x + ic.w - d / 2, ic.y - d / 2, d, d), d / 2, 1.0f,
                              t->accent);
        if (l->sec_label[i].w > 0) {
            char cut[64];
            struct menu_rect lr = l->sec_label[i];
            text_on(ctx, fb, fit(fb, s_page_name[p], lr.w, cut, sizeof cut), lr.x,
                    lr.y + (lr.h - l->lh[MENU_ROLE_BODY]) / 2 + l->base[MENU_ROLE_BODY],
                    on ? t->text : t->text_dim);
        }
    }
}

/* The header (D1): the breadcrumb "Enhancements · <game> › <section>",
 * the section in the title role and the rest small and dim, always the
 * page the rows show (the section's name moved here from the tooltip
 * that covered the rows); narrow, the section alone. Then ?
 * (hints), the size and close as icons in control_h squares. */
static void draw_header(mu_Context *ctx, const struct menu_layout *l)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    mu_Font ft = role_font(OVL_ROLE_TITLE, l->s), fs = role_font(OVL_ROLE_SMALL, l->s);
    struct menu_rect c = l->crumb;
    int u = l->u, base = c.y + (c.h - l->lh[MENU_ROLE_TITLE]) / 2 + l->base[MENU_ROLE_TITLE];
    char pre[200], cut[260];
    const char *sec = s_page_name[s_page], *game = nv2a_overlay_game();
    static const uint32_t k_hb[MENU_HB_COUNT] = {
        NV2A_OVL_ICON_HELP, NV2A_OVL_ICON_MAXIMIZE, NV2A_OVL_ICON_CLOSE
    };
    static const char sep[] = " \xE2\x80\xBA ";
    int sw = text_w(ft, sec), pw = text_w(fs, sep);
    if (!l->narrow && sw + pw < c.w) {
        const char *p;
        if (game[0])
            snprintf(pre, sizeof pre, "Enhancements \xC2\xB7 %s", game);
        else
            snprintf(pre, sizeof pre, "Enhancements");
        /* The section stays whole and the separator before it; the trail
         * gives way first. */
        p = fit(fs, pre, c.w - sw - pw, cut, sizeof cut);
        text_on(ctx, fs, p, c.x, base, t->text_dim);
        text_on(ctx, fs, sep, c.x + text_w(fs, p), base, t->text_dim);
        text_on(ctx, ft, sec, c.x + text_w(fs, p) + pw, base, t->text);
    } else {
        text_on(ctx, ft, fit(ft, sec, c.w, cut, sizeof cut), c.x, base, t->text);
    }
    for (int b = 0; b < MENU_HB_COUNT; b++) {
        struct menu_rect br = l->hbtn[b];
        uint32_t cp = b == MENU_HB_SIZE && s_size == MENU_SIZE_EXPANDED ? NV2A_OVL_ICON_MINIMIZE
                                                                         : k_hb[b];
        /* The hints button is lit while they show inline; the pointer's
         * button is lit too, and filled while the left button is down on
         * it (D7). */
        int hov = b == s_hb_hover, prs = hov && b == s_hb_press;
        mu_Color col = (b == MENU_HB_HINTS && s_hints == MENU_HINTS_INLINE) || hov ? t->accent
                                                                                 : t->text_dim;
        if (br.w <= 0)
            continue;
        if (prs)
            nv2a_ovl_ui_rrect(ctx, mr(br), u, 1.0f, t->accent_wash);
        else if (hov)
            nv2a_ovl_ui_rrect(ctx, mr(br), u, 1.0f, t->hover);
        nv2a_ovl_ui_glyph(ctx, nv2a_ovl_glyph_icon(cp),
                          mu_rect(br.x + (br.w - MENU_U_CTRL * u) / 2,
                                  br.y + (br.h - MENU_U_CTRL * u) / 2, MENU_U_CTRL * u,
                                  MENU_U_CTRL * u),
                          col);
    }
}

/* The footer's control pairs (D7): what the focused thing's buttons do,
 * at most four, the first ones mattering most, as a narrow footer keeps
 * them and drops from the right. */
#define FOOT_PAIRS_MAX 4
static const char *const k_hint_name[] = {
    "Type a name", "{key:enter} Keep", "{key:esc} Cancel",
};

/* The buttons each device names in the pairs: A, B, X, LB/RB, Left,
 * Left/Right, Up/Down. The mouse's player has the keys at hand. */
enum { FK_A, FK_B, FK_X, FK_LR, FK_LEFT, FK_STEP, FK_UD, FK_COUNT };
static const char *const k_foot_keys[3][FK_COUNT] = {
    [ENHANCE_DEV_PAD] = { "{pad:south}", "{pad:east}", "{pad:west}", "{pad:lb}{pad:rb}",
                          "{pad:dpad_left}", "{pad:dpad_left}{pad:dpad_right}",
                          "{pad:dpad_up}{pad:dpad_down}" },
    [ENHANCE_DEV_KEYBOARD] = { "{key:enter}", "{key:esc}", "{key:delete}", "{key:q}{key:e}",
                               "{key:left}", "{key:left}{key:right}", "{key:up}{key:down}" },
    [ENHANCE_DEV_MOUSE] = { "{mouse:left}", "{mouse:right}", "{key:delete}", "{key:q}{key:e}",
                            "{key:left}", "{mouse:wheel_up}", "{mouse:wheel_up}" },
};

/* A row's value control as the layout draws it (row_kind without the
 * measures). */
static int row_kind_of(const struct row *r)
{
    const struct slot *sl;
    const struct enhance_item *it = row_item(r, &sl);
    if (r->type == R_MOD || (it && it->kind == ENHANCE_ITEM_TOGGLE))
        return MENU_ROW_TOGGLE;
    if (it && it->kind == ENHANCE_ITEM_RANGE)
        return MENU_ROW_RANGE;
    if (it && it->kind == ENHANCE_ITEM_CHOICE)
        return MENU_ROW_CHOICE;
    return MENU_ROW_PLAIN;
}

/* What A does on a row, for its pair. */
static const char *row_verb(const struct row *r)
{
    switch (r->type) {
    case R_MOD:
    case R_STAGE:
    case R_ADD:
        return "Open";
    case R_BIND:
    case R_CTL:
        return "Bind";
    case R_NAME:
    case R_FBNAME:
        return "Edit";
    default:
        return "Select";
    }
}

/* What X does on a row (D7), NULL for nothing. */
static const char *row_clear(const struct row *r)
{
    const struct slot *sl;
    const struct enhance_item *it = row_item(r, &sl);
    if (r->type == R_BIND || r->type == R_CTL)
        return "Clear";
    if (r->type == R_STAGE)
        return "Remove";
    if (sl && it && it->kind != ENHANCE_ITEM_INFO && it->kind != ENHANCE_ITEM_ACTION)
        return "Default";
    return NULL;
}

/* D7's pairs for the focus and the device into buf, pointed at by out;
 * returns how many. The rail's way back (B: Sections, with Left where
 * Left goes there too) is the second pair on every row, so it is the
 * last one but the first to drop. */
static int foot_hints(int dev, const char **out, char (*buf)[96])
{
    const char *const *k = k_foot_keys[dev >= 0 && dev < 3 ? dev : 0];
    const struct row *r = s_nrow ? &s_row[s_sel[s_page]] : NULL;
    int n = 0;
#define PAIR(...) do { snprintf(buf[n], sizeof buf[n], __VA_ARGS__); out[n] = buf[n]; n++; } while (0)
    if (s_focus == MENU_FOCUS_TOOLBAR) {
        PAIR("%s Open", k[FK_A]);
        PAIR("%s Back", k[FK_B]);
        if (dev != ENHANCE_DEV_MOUSE)
            PAIR("%s Preview", k[FK_UD]);
        PAIR("%s Section", k[FK_LR]);
        return n;
    }
    if (s_focus == MENU_FOCUS_FOOTER) {
        PAIR("%s Press", k[FK_A]);
        PAIR("%s Back", k[FK_B]);
        return n;
    }
    if (r && !r->sel)
        r = NULL;
    {
        int sub = sub_level(), kind = r ? row_kind_of(r) : -1, step = row_steps(r);
        const char *x = r ? row_clear(r) : NULL;
        char back[64];
        if (sub)
            snprintf(back, sizeof back, "%s Back", k[FK_B]);
        else if (!step && dev != ENHANCE_DEV_MOUSE)
            snprintf(back, sizeof back, "%s %s Sections", k[FK_LEFT], k[FK_B]);
        else
            snprintf(back, sizeof back, "%s Sections", k[FK_B]);
        if (!r)
            PAIR("%s Scroll", k[FK_UD]);
        else if (r->type == R_MOD)
            PAIR("%s Open", k[FK_A]);
        else if (kind == MENU_ROW_TOGGLE)
            PAIR("%s Toggle", k[FK_A]);
        else if ((kind == MENU_ROW_RANGE || kind == MENU_ROW_CHOICE) && dev != ENHANCE_DEV_MOUSE)
            PAIR("%s Adjust", k[FK_STEP]);
        else
            PAIR("%s %s", k[FK_A], row_verb(r));
        PAIR("%s", back);
        if (x)
            PAIR("%s %s", k[FK_X], x);
        else if (r && r->type == R_MOD && dev != ENHANCE_DEV_MOUSE)
            PAIR("%s Switch", k[FK_STEP]);
        PAIR("%s Section", k[FK_LR]);
    }
#undef PAIR
    return n;
}

/* Steam runs the game (Steam + X raises its keyboard, D4). */
static int steam_present(void)
{
    const char *id = recomp_env(RENV_STEAM_GAME_ID), *deck = recomp_env(RENV_STEAM_DECK);
    return (id && *id) || (deck && !strcmp(deck, "1"));
}

/* What the detail pane says (D5): the focused thing's text, in the text
 * colour, and its meta line, dim; *page names a section whose name heads
 * it (the rail's focus), else -1. */
static void detail_of(char *txt, size_t tn, char *meta, size_t mn, int *page)
{
    const struct row *r = s_nrow ? &s_row[s_sel[s_page]] : NULL;
    const char *intro = enhance_menu_page_intro_text(s_page);
    int n = enhance_menu_unsaved(), dev = menu_device();
    txt[0] = meta[0] = 0;
    *page = -1;
    if (s_hb_hover >= 0 && s_hb_hover < MENU_HB_COUNT) {
        /* The header's buttons are the mouse's (D6): the pane says what
         * each does and the pad's and keys' way to it. */
        static const char *const k_what[MENU_HB_COUNT] = {
            "Hints: the detail pane, under each row, or none",
            "Size: compact or expanded",
            "Close: leaves the menu, asking first when something is unsaved",
        };
        static const char *const k_how[MENU_HB_COUNT] = {
            "{pad:l3} \xC2\xB7 {key:F1}", "{pad:r3} \xC2\xB7 {key:F2}",
            "{pad:menu} \xC2\xB7 {key:F10}",
        };
        snprintf(txt, tn, "%s", k_what[s_hb_hover]);
        snprintf(meta, mn, "%s", k_how[s_hb_hover]);
        return;
    }
    if (s_focus == MENU_FOCUS_TOOLBAR) {
        /* The cursor's section, not the one shown (D6): the preview. */
        const char *ci = enhance_menu_page_intro_text(s_rail_cur);
        *page = s_rail_cur;
        snprintf(txt, tn, "%s", ci ? ci : "");
        snprintf(meta, mn, "%s Open \xC2\xB7 preview only",
                 dev == ENHANCE_DEV_PAD ? "{pad:south}"
                 : dev == ENHANCE_DEV_MOUSE ? "{mouse:left}" : "{key:enter}");
        return;
    }
    if (s_focus == MENU_FOCUS_FOOTER) {
        const char *path = enhance_cfg_user_path();
        if (s_foot_sel == MENU_FB_SAVE && n)
            snprintf(txt, tn, "Writes %d change%s to %s", n, n == 1 ? "" : "s",
                     path ? path : "the settings file");
        else if (s_foot_sel == MENU_FB_SAVE)
            snprintf(txt, tn, "Nothing to save: every setting is as it was written");
        else if (n)
            snprintf(txt, tn, "Leaves the menu; %d change%s %s dropped", n, n == 1 ? "" : "s",
                     n == 1 ? "is" : "are");
        else
            snprintf(txt, tn, "Leaves the menu");
        return;
    }
    if (r && r->sel && r->help[0]) {
        const struct slot *sl;
        const struct enhance_item *it = row_item(r, &sl);
        char forced[96], stock[VAL_MAX];
        const char *cls, *note;
        size_t at = 0;
        snprintf(txt, tn, "%s", r->help);
        /* Default · when it applies · who forced it: the parts that apply. */
        if (sl && it && it->kind != ENHANCE_ITEM_INFO && it->kind != ENHANCE_ITEM_ACTION
            && slot_stock(sl, stock, sizeof stock))
            at += (size_t)snprintf(meta, mn, "Default: %s",
                                   it->kind == ENHANCE_ITEM_TOGGLE ? (on_text(stock) ? "on" : "off")
                                                                   : stock);
        row_lead(r, &cls, &note, forced, sizeof forced);
        if (cls && at < mn)
            at += (size_t)snprintf(meta + at, mn - at, "%s%c%s", at ? " \xC2\xB7 " : "",
                                   toupper((unsigned char)cls[0]), cls + 1);
        return;
    }
    snprintf(txt, tn, "%s", intro ? intro : "");
    if (!r || !r->sel) {
        /* The page item (D6): a page with nothing to select, its count
         * of settings and of those unsaved. */
        int k = 0, un = 0;
        for (int i = 0; i < s_nrow; i++)
            if (s_row[i].type == R_SLOT) {
                k++;
                un += (row_state(&s_row[i]) & ENHANCE_ROW_UNSAVED) != 0;
            }
        if (k)
            snprintf(meta, mn, "%d setting%s \xC2\xB7 %d unsaved", k, k == 1 ? "" : "s", un);
    }
}

/* A line of the detail pane: a run of the text it was wrapped from, the
 * section's name in body or the help and the meta in small. */
struct detail_ln {
    const char *p;
    size_t n;
    int body, dim;
};
#define DETAIL_LINES 64

/* The pane's lines for what the focus is on, every one of them (txt and
 * meta hold the text they point into): the draw shows the first
 * detail_lines, the introspection all. Returns how many. */
static int detail_plan(const struct menu_layout *l, char *txt, size_t tn, char *meta, size_t mn,
                       struct detail_ln *ln)
{
    mu_Font fs = role_font(OVL_ROLE_SMALL, l->s);
    int page, nl = 0;
    detail_of(txt, tn, meta, mn, &page);
    /* The row's help names its owner's controls; the caller clears it. */
    s_tok_row = s_focus == MENU_FOCUS_CONTENT && s_nrow ? row_owner(&s_row[s_sel[s_page]]) : -2;
    if (page >= 0) {
        ln[nl].p = s_page_name[page];
        ln[nl].n = strlen(ln[nl].p);
        ln[nl].body = 1;
        ln[nl++].dim = 0;
    }
    for (int k = 0; k < 2; k++) {
        const char *p = k ? meta : txt;
        while (*p && nl < DETAIL_LINES) {
            size_t n = wrap_take(fs, p, l->detail_text.w, strlen(p));
            if (!n && *p != '\n')
                break;
            ln[nl].p = p;
            ln[nl].n = n;
            ln[nl].body = 0;
            ln[nl++].dim = k;
            p = wrap_next(p, n);
        }
    }
    return nl;
}

/* The bytes of line i the pane draws, and whether the overflow cue goes
 * on it: the last line shown, when there are more, keeps as much as fits
 * before the cue. */
static size_t detail_shown(const struct menu_layout *l, const struct detail_ln *ln, int i, int nl,
                           int top, int *cue)
{
    int cut_w = l->detail_text.w - l->detail_cue.w - l->gap;
    mu_Font f = role_font(ln[i].body ? OVL_ROLE_BODY : OVL_ROLE_SMALL, l->s);
    *cue = i == top + l->detail_lines - 1 && nl > top + l->detail_lines;
    if (!*cue)
        return ln[i].n;
    return cut_w > 0 ? wrap_take(f, ln[i].p, cut_w, ln[i].n) : 0;
}

/* D5's detail pane: what the focus is on, wrapped in small lines inside
 * the pane's insets; text past its last line ends in the overflow cue,
 * never cut silently (D11.7), and nothing of it covers a row (D1). */
static void draw_detail(mu_Context *ctx, const struct menu_layout *l)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    mu_Font fs = role_font(OVL_ROLE_SMALL, l->s), fb = role_font(OVL_ROLE_BODY, l->s);
    struct menu_rect d = l->detail, tr = l->detail_text;
    int lh = l->lh[MENU_ROLE_SMALL], nl, avail = l->detail_lines;
    char txt[PARA_LEN], meta[256];
    struct detail_ln ln[DETAIL_LINES];
    if (d.h <= 0 || avail <= 0)
        return;
    if (l->detail_col)
        mu_draw_rect(ctx, mu_rect(d.x, d.y, 1, d.h), t->rule);
    else
        mu_draw_rect(ctx, mu_rect(d.x, d.y, d.w, 1), t->rule);
    nl = detail_plan(l, txt, sizeof txt, meta, sizeof meta, ln);
    /* RS scrolled it (D5): from s_pane_top, held to the last full view. */
    s_pane_nl = nl;
    s_pane_vis = avail;
    if (s_pane_top > nl - avail)
        s_pane_top = nl - avail;
    if (s_pane_top < 0)
        s_pane_top = 0;
    /* detail_plan left the selected row's owner set for its help. */
    for (int i = s_pane_top; i < nl && i < s_pane_top + avail; i++) {
        char line[PARA_LEN];
        mu_Font f = ln[i].body ? fb : fs;
        int cue, base = tr.y + (i - s_pane_top) * lh + l->base[MENU_ROLE_SMALL];
        size_t n = detail_shown(l, ln, i, nl, s_pane_top, &cue);
        if (cue)
            enhance_text_draw_owned(ctx, fs, k_detail_cue, l->detail_cue.x,
                                    top_for(fs, l->detail_cue.y + l->base[MENU_ROLE_SMALL]),
                                    t->text_dim, XBOX_PAD_FAMILY_AUTO, ENHANCE_DEV_PAD, -1);
        snprintf(line, sizeof line, "%.*s", (int)n, ln[i].p);
        tok_draw(ctx, f, line, tr.x, top_for(f, base), ln[i].dim ? t->text_dim : t->text);
    }
    s_tok_row = -2;
}

/* D4's keyboard, docked under the name's row (above it near the foot). */
static void draw_osk(mu_Context *ctx, const struct menu_layout *l)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    float s = l->s;
    mu_Font fs = role_font(OVL_ROLE_SMALL, s);
    struct menu_rect f = sel_row_rect();
    int u = l->u, lh = nv2a_ovl_text_height(fs), rad = MENU_U_RADIUS_CTL * u;
    /* On the grid like the footer's buttons (D8): 11u keys a gap apart,
     * the control radius and the 1u focus bar. */
    enhance_osk_layout(f.x, f.y, f.w, f.h, l->place.w, l->place.h, MENU_U_OSK_KEY * u,
                       MENU_U_GAP * u, &s_osk_lay);
    s_osk_lay_ok = 1;
    {
        mu_Rect pr = mu_rect(s_osk_lay.panel.x, s_osk_lay.panel.y, s_osk_lay.panel.w,
                             s_osk_lay.panel.h);
        nv2a_ovl_ui_shadow(ctx, pr, rad, nv2a_ovl_px(s, t->shadow), t->shadow_alpha);
        nv2a_ovl_ui_rrect(ctx, pr, rad, 1.0f, t->popup);
    }
    for (int r = 0; r < OSK_ROWS; r++)
        for (int c = 0; c < OSK_COLS; c++) {
            const struct osk_rect *k = &s_osk_lay.cell[r][c];
            const char *lab;
            int first, kind, foc = r == s_osk.row && c == s_osk.col, lw;
            if (!s_osk_lay.span[r][c])
                continue;
            kind = enhance_osk_key(r, c, s_osk.shift, &first, &lab);
            nv2a_ovl_ui_rrect(ctx, mu_rect(k->x, k->y, k->w, k->h), rad, 1.0f,
                              foc ? t->accent_wash
                              : kind == OSK_KEY_SHIFT && s_osk.shift ? t->accent_soft
                              : t->surface_2);
            if (foc)
                mu_draw_rect(ctx, mu_rect(k->x, k->y + k->h - MENU_U_RGAP * u, k->w,
                                          MENU_U_RGAP * u), t->accent);
            if (!lab)
                continue;
            lw = text_w(fs, lab);
            mu_draw_text(ctx, fs, lab, -1, mu_vec2(k->x + (k->w - lw) / 2, k->y + (k->h - lh) / 2),
                         t->text);
        }
}

/* The rows' measures the last layout was computed from (s_lay_in points
 * at them), and its footer: the hint pairs and the summary. */
static unsigned char s_rkind[ROWS_MAX], s_rlines[ROWS_MAX];
static int s_rvw[ROWS_MAX], s_rvmax[ROWS_MAX], s_rlead[ROWS_MAX], s_rlmin[ROWS_MAX],
    s_rvmin[ROWS_MAX];
static struct {
    const char *pair[FOOT_PAIRS_MAX];
    char buf[FOOT_PAIRS_MAX][96];
    int n;
    char right[160];
    int news, un;
} s_foot;

/* The layout of the rows as they stand (D1-D4), into s_lay: the draw, the
 * wrap (text_rows), the hit test and the pad's moves share it, so two
 * copies cannot drift and clip or overlap a wrapped row, or page by rows
 * the player does not see. */
static void lay_compute(void)
{
    struct menu_layout_in *in = &s_lay_in;
    const struct menu_layout *l = &s_lay;
    int pages[PAGE_COUNT], nl = 1, u, hint_w = 0, dev = menu_device();
    float s;
    mu_Font fb, fs, fv;
    const char *one[1];

    build_rows();
    layout_base(in, pages);
    s = in->s;
    u = menu_layout_unit(s);
    fb = role_font(OVL_ROLE_BODY, s);
    fs = role_font(OVL_ROLE_SMALL, s);
    fv = nv2a_ovl_role_font(OVL_ROLE_BODY, s, 1);
    if (s_hints == MENU_HINTS_INLINE) {
        float hs;
        hint_w = row_text_w(&hs);
    }
    for (int i = 0; i < s_nrow; i++) {
        s_rkind[i] = (unsigned char)row_kind(&s_row[i], fv, &s_rvw[i], &s_rvmax[i]);
        s_rfoc[i] = s_row[i].sel != 0;
        s_rlead[i] = s_rkind[i] == MENU_ROW_HEADER || s_rkind[i] == MENU_ROW_PARA
                          || s_rkind[i] == MENU_ROW_PARA_MORE
                      ? 0 : row_lead_w(&s_row[i], fb, fs, u);
        s_rlmin[i] = s_rlead[i] ? cut_min_w(fb, s_row[i].label) : 0;
        /* Only a choice gives its value a minimum before the label any
         * (enhance_menu_layout.h, row_value_min_w); a range's track
         * narrows instead. */
        s_rvmin[i] = 0;
        if (s_rkind[i] == MENU_ROW_CHOICE) {
            char uv[VAL_MAX + 32];
            row_uv(&s_row[i], uv, sizeof uv);
            s_rvmin[i] = cut_min_w(fv, uv);
        }
        /* A paragraph's lines; under inline hints a row's hint, wrapped to
         * two lines at most (D11.5). */
        s_tok_row = row_owner(&s_row[i]);
        s_rlines[i] = s_row[i].type == R_TEXT
                        ? (unsigned char)(s_row[i].lines > 255 ? 255 : s_row[i].lines)
                    : hint_w > 0 && s_row[i].sel && s_row[i].help[0]
                        ? (unsigned char)wrap_count(fs, s_row[i].help, hint_w, 2) : 0;
        s_tok_row = -2;
    }
    in->nrow = s_nrow;
    in->scroll = s_scroll[s_page];
    in->sel = s_sel[s_page];
    in->free_scroll = s_free_scroll;
    if (s_top_once)
        in->first_sel = first_focusable();
    in->row_kind = s_rkind;
    in->row_value_w = s_rvw;
    in->row_value_max_w = s_rvmax;
    in->row_lead_w = s_rlead;
    in->row_label_min_w = s_rlmin;
    in->row_value_min_w = s_rvmin;
    in->row_lines = s_rlines;
    in->extra_h = s_page == PAGE_STATS ? MENU_U_GRAPH * menu_layout_unit(s) : 0;
    s_foot.un = enhance_menu_unsaved();
    /* Transient status (Saved, a failed write) goes only to the footer's
     * summary slot, never over the rows or into the pane (D5). */
    s_foot.news = s_status[0] && s_status_t && s_now - s_status_t < STATUS_MS;
    if (s_foot.news)
        snprintf(s_foot.right, sizeof s_foot.right, "%s", s_status);
    else if (s_foot.un)
        snprintf(s_foot.right, sizeof s_foot.right, "%d unsaved", s_foot.un);
    else
        snprintf(s_foot.right, sizeof s_foot.right, "All saved");
    in->summary_w = text_w(fs, s_foot.right);
    /* The footer's pairs for the focus and the device (or the name's),
     * dropped from the right by the layout. */
    if (s_name_on && s_osk.on) {
        s_foot.pair[0] = enhance_osk_hint(steam_present());
        s_foot.n = 1;
    } else if (s_name_on) {
        s_foot.n = (int)(sizeof k_hint_name / sizeof k_hint_name[0]);
        for (int i = 0; i < s_foot.n; i++)
            s_foot.pair[i] = k_hint_name[i];
    } else {
        s_foot.n = foot_hints(dev, s_foot.pair, s_foot.buf);
    }
    in->nhint = s_foot.n < MENU_LAYOUT_HINTS ? s_foot.n : MENU_LAYOUT_HINTS;
    for (int i = 0; i < in->nhint; i++)
        in->hint_w[i] = enhance_text_width(fs, s_foot.pair[i], XBOX_PAD_FAMILY_AUTO, dev);
    /* The dialog: its body's lines and one of glyph hints (D7). */
    in->dlg_on = s_dlg.on;
    for (const char *c = s_dlg.body; *c; c++)
        nl += *c == '\n';
    snprintf(s_dlg_hint, sizeof s_dlg_hint, "%s Choose \xC2\xB7 %s Go Back",
             k_foot_keys[dev][FK_A], k_foot_keys[dev][FK_B]);
    in->dlg_lines = nl + 1;
    in->dlg_nbtn = dlg_buttons();
    for (int b = 0; b < dlg_buttons(); b++)
        in->dlg_btn_w[b] = text_w(fs, dlg_button(b));
    menu_layout_compute(in, &s_lay);
    if (s_dlg.on) {
        /* The body wraps to the dialog's width, as a paragraph does: one
         * line a sentence cut the reset's warning in half at ui 2 on the
         * Deck's 4:3. The width comes from the panel and the
         * buttons, never the lines, so a second pass only grows it down. */
        int n = wrap_lines(fs, s_dlg.body, s_lay.dlg.w - 2 * s_lay.pad, DLG_LINES_MAX, 1,
                           s_dlg_shown, sizeof s_dlg_shown);
        if (n + 1 != in->dlg_lines) {
            in->dlg_lines = n + 1;
            menu_layout_compute(in, &s_lay);
        }
    }
    s_top_once = 0;
    if (!l->nhint && s_name_on && s_osk.on) {
        /* No room for Steam's own keyboard too: the keys alone. */
        one[0] = enhance_osk_hint(0);
        s_foot.pair[0] = one[0];
        in->hint_w[0] = enhance_text_width(fs, one[0], XBOX_PAD_FAMILY_AUTO, dev);
        menu_layout_compute(in, &s_lay);
    }
    s_lay_ok = 1;
    memcpy(s_lay_pages, pages, sizeof s_lay_pages);
    s_scroll[s_page] = l->scroll;
}

void enhance_menu_draw(uint64_t now_ms)
{
    const struct nv2a_ovl_theme *t = nv2a_ovl_theme();
    const struct menu_layout *l = &s_lay;
    mu_Context *ctx;
    int sel, u, dev = menu_device(), un, news;
    float s;
    mu_Font fs;

    s_now = now_ms;
    if (s_state != ST_OPEN)
        return;
    ctx = nv2a_overlay_ui_begin(NV2A_OVL_MENU);
    if (!ctx)
        return;
    rates(now_ms);
    lay_compute();
    s = l->s;
    u = l->u;
    fs = role_font(OVL_ROLE_SMALL, s);
    un = s_foot.un;
    news = s_foot.news;
    s_draw_w = s_lay_in.w;
    s_draw_h = s_lay_in.h;
    s_draw_atlas = nv2a_overlay_atlas_gen();
    sel = s_sel[s_page];
    {
        /* A new subject for the pane starts it at its top (D5). */
        int key[6] = { s_focus, s_page, s_focus == MENU_FOCUS_CONTENT ? sel : -1,
                       s_focus == MENU_FOCUS_TOOLBAR ? s_rail_cur : -1,
                       s_focus == MENU_FOCUS_FOOTER ? s_foot_sel : -1, s_hb_hover };
        if (memcmp(key, s_pane_key, sizeof key)) {
            memcpy(s_pane_key, key, sizeof key);
            s_pane_top = 0;
        }
    }

    /* Expanded (D1) covers the game; compact leaves it beside the panel,
     * so a live setting shows as it changes. */
    if (l->backdrop)
        mu_draw_rect(ctx, mr(l->place), t->backdrop);
    nv2a_ovl_ui_shadow(ctx, mr(l->panel), MENU_U_RADIUS * u, nv2a_ovl_px(s, t->shadow),
                       t->shadow_alpha);
    nv2a_ovl_ui_rrect(ctx, mr(l->panel), MENU_U_RADIUS * u, 1.0f, t->surface);
    draw_header(ctx, l);
    /* The rules: the header's foot and the footer's top, inside their
     * boxes (D2: rules are not boxes). */
    mu_draw_rect(ctx, mu_rect(l->panel.x, l->header.y + l->header.h - 1, l->panel.w, 1), t->rule);
    mu_draw_rect(ctx, mu_rect(l->panel.x, l->footer.y, l->panel.w, 1), t->rule);

    mu_push_clip_rect(ctx, mr(l->viewport));
    for (int i = 0; i < l->nvrow; i++) {
        int r = l->row[i].index;
        draw_row(ctx, &s_row[r], &l->row[i], r == sel && s_row[r].sel, l);
    }
    mu_pop_clip_rect(ctx);
    if (l->scrollbar)
        nv2a_ovl_ui_rrect(ctx, mr(l->sb_thumb), l->sb_thumb.w / 2, 1.0f, t->text_dim);
    if (l->extra.h > 0)
        draw_graph(ctx, mr(l->extra), u);
    draw_rail(ctx, l, s_lay_pages);
    draw_detail(ctx, l);

    /* The footer (D9): the device's controls on the left as glyph pairs,
     * as many as the layout kept, then the unsaved count (or a status for
     * STATUS_MS) and the Cancel and Save buttons with the shortcut that
     * presses each (Q11). Every run sits on the buttons' baseline. */
    {
        char cut[200];
        const char *rt;
        int fbase = l->fbtn[MENU_FB_SAVE].y + (l->ctrl_h - l->lh[MENU_ROLE_SMALL]) / 2
                  + l->base[MENU_ROLE_SMALL];
        int ftop = top_for(fs, fbase);
        int save_off = !un || dlg_save_off();
        for (int i = 0; i < l->nhint; i++)
            enhance_text_draw(ctx, fs, s_foot.pair[i], l->hint[i].x, ftop, t->text_dim,
                              XBOX_PAD_FAMILY_AUTO, dev);
        if (l->summary.w > 0) {
            rt = fit(fs, s_foot.right, l->summary.w, cut, sizeof cut);
            text_on(ctx, fs, rt, l->summary.x + l->summary.w - text_w(fs, rt), fbase,
                    news ? t->text : un ? t->accent : t->text_dim);
        }
        for (int b = 0; b < MENU_FB_COUNT; b++) {
            struct menu_rect br = l->fbtn[b];
            int off = b == MENU_FB_SAVE && save_off;
            int foc = s_focus == MENU_FOCUS_FOOTER && b == s_foot_sel;
            const char *lab = foot_label(b);
            int lw;
            if (br.w <= 0)
                continue;
            nv2a_ovl_ui_rrect(ctx, mr(br), u, 1.0f,
                              foc ? off ? t->accent_soft : t->accent_wash
                              : b == MENU_FB_SAVE && !off ? t->accent_soft : t->surface_2);
            if (foc)
                mu_draw_rect(ctx, mu_rect(br.x, br.y + br.h - u, br.w, u), t->accent);
            if (!l->foot_glyph) {
                /* No room for the glyph: the bare word, cut to the button. */
                lab = fit(fs, k_foot_bare[b], br.w - 2 * l->fbtn_pad, cut, sizeof cut);
                lw = text_w(fs, lab);
                text_on(ctx, fs, lab, br.x + (br.w - lw) / 2, fbase, off ? t->text_dim : t->text);
                continue;
            }
            lw = enhance_text_width(fs, lab, XBOX_PAD_FAMILY_AUTO, foot_device());
            enhance_text_draw(ctx, fs, lab, br.x + (br.w - lw) / 2, ftop,
                              off ? t->text_dim : t->text, XBOX_PAD_FAMILY_AUTO, foot_device());
        }
    }
    if (s_name_on && s_osk.on)
        draw_osk(ctx, l);
    else
        s_osk_lay_ok = 0;
    if (l->dlg_on)
        draw_dialog(ctx, l);
    nv2a_overlay_ui_publish(NV2A_OVL_MENU);
    s_draw_t = now_ms ? now_ms : 1;
    s_need_draw = 0;
}

/* ---- the hook --------------------------------------------------------------- */

static void neutral(unsigned port, XBOX_INPUT_STATE *st)
{
    memset(&st->Gamepad, 0, sizeof st->Gamepad);
    st->dwPacketNumber = s_fpkt[port];
}

void enhance_menu_hook(unsigned port, uint32_t held, XBOX_INPUT_STATE *st, uint64_t now_ms)
{
    int release = 0;
    if (port >= PORTS)
        return;
    if (!nv2a_overlay_menu_trylock()) {
        /* The other thread steps; the title still reads no pad. */
        if (st && __atomic_load_n(&s_state, __ATOMIC_RELAXED) != ST_CLOSED)
            neutral(port, st);
        return;
    }
    s_now = now_ms;
    s_held[port] = held;
    switch (s_state) {
    case ST_CLOSED:
        if (st)
            s_pkt[port] = st->dwPacketNumber;
        /* A Cmd+S while the menu is shut is the host's, not a later Save. */
        xbox_InputShortcutTake('S');
        if (enhance_actions_menu_request()) {
            uint32_t all = 0;
            for (int p = 0; p < PORTS; p++)
                all |= s_held[p];
            enhance_menu_open(now_ms);
            /* What is held as it opens (the chord that opened it) is no
             * press. */
            s_prev_held = all;
            s_dir = -1;
            s_rs_dir = -1;
            keys_latch();
        }
        break;
    case ST_OPEN:
        /* Quiet keeps menu.open from firing during a capture; the phase
         * test stays in case a request was queued before it began. */
        if (enhance_actions_menu_request() && s_cap.phase == CAP_OFF) {
            /* The toggle asks first, as B does; in the dialog it is Go
             * Back. What it held is spent: no Cancel when it lets go. */
            uint32_t all = 0;
            s_rel_taint |= s_rel_armed;
            /* input_step is skipped this frame, so what the toggle holds
             * would be a fresh press at the next: a bare release button
             * (menu.open = start) would arm and its release be Close. */
            for (int p = 0; p < PORTS; p++)
                all |= s_held[p];
            s_prev_held = all;
            if (s_dlg.on)
                dlg_event(ENHANCE_EV_CLOSE);
            else
                leave_request();
        } else {
            input_step(now_ms);
        }
        break;
    case ST_TOUCH_EDIT:
        xbox_InputShortcutTake('S');
        touch_edit_step(now_ms);
        break;
    case ST_CLOSING:
        /* A Cmd+S as the menu shuts is spent, not a Save when it reopens. */
        xbox_InputShortcutTake('S');
        if (enhance_actions_menu_request()) {
            enhance_menu_open(now_ms);
            keys_latch();
        }
        break;
    default:
        break;
    }
    /* LAN discovery browses only while the Netplay page shows. */
    if (s_state != ST_OPEN || s_page != PAGE_NETPLAY)
        enhance_net_browse_stop();
    /* A view the editor opened: the edit ended under it (the controls
     * turned off), so the menu closes. */
    if (s_state == ST_OPEN && s_touch_from_edit
        && enhance_touch_edit_poll() == ENHANCE_TOUCH_EDIT_END) {
        s_touch_view = TV_NONE;
        s_touch_from_edit = 0;
        enhance_menu_close();
    }
    /* The padrec.* shortcuts, on the thread a session starts from. */
    enhance_padrec_requests(s_state == ST_OPEN);
    if (s_state == ST_OPEN) {
        /* Shaders: the parameters appear once the backend built the chain. */
        int w, h, px, py, live = s_page == PAGE_STATS || s_page == PAGE_DEBUG
                                 || s_page == PAGE_SHADERS
                                 || s_page == PAGE_PACK || s_page == PAGE_CONTROLS
                                 || s_page == PAGE_RECORDINGS || s_page == PAGE_NETPLAY;
        nv2a_overlay_placement(&px, &py, &w, &h);
        if (w <= 0 || h <= 0)
            w = 1920, h = 1080;
        if (s_need_draw || w != s_draw_w || h != s_draw_h
            || nv2a_overlay_atlas_gen() != s_draw_atlas
            || (live && now_ms - s_draw_t >= LIVE_DRAW_MS)
            || (s_status_t && now_ms - s_status_t >= STATUS_MS && now_ms - s_draw_t >= STATUS_MS))
            enhance_menu_draw(now_ms);
    }
    if (s_state == ST_CLOSING) {
        uint32_t all = 0;
        for (int p = 0; p < PORTS; p++)
            all |= s_held[p];
        if ((!all && !any_key_down()) || now_ms - s_close_t >= CLOSE_MS) {
            s_state = ST_CLOSED;
            release = 1;
            /* A session the page armed starts with the title's pad, not
             * with the press that closed the menu. */
            enhance_padrec_menu_closed();
        }
    }
    /* The closing poll too: the filter took this poll's mask before the
     * release below marks the held buttons. */
    if (st && (s_state != ST_CLOSED || release))
        neutral(port, st);
    nv2a_overlay_menu_unlock();
    /* A button still down past the close is the title's again only once
     * it is let go, so the closing press never reaches the game. */
    if (release)
        for (unsigned p = 0; p < PORTS; p++)
            enhance_actions_mask_until_release(p, 0xFFFFFFFFu);
}

/* ---- the launch page (enhance_prelaunch.h) ---------------------------------- */

int enhance_menu_prelaunch_begin(uint64_t now_ms)
{
    int i;
    if (!nv2a_overlay_layer_armed(NV2A_OVL_MENU))
        return 0;
    if (!nv2a_overlay_menu_trylock())
        return -1;      /* held a moment (a rebake at boot): the caller retries */
    s_now = now_ms;
    s_prelaunch = 1;
    s_pl_saved = s_pl_started = 0;
    enhance_menu_open(now_ms);
    /* As the hook's open: what is held now (a key from the launch) is no
     * press. */
    {
        uint32_t all = 0;
        for (int p = 0; p < PORTS; p++)
            all |= s_held[p];
        s_prev_held = all;
    }
    s_dir = -1;
    s_rs_dir = -1;
    keys_latch();
    page_to(PAGE_START);
    s_sel[PAGE_START] = 0;
    /* The launch page is the screen, not a panel beside a game: expanded,
     * without writing overlay.menu_size (R3 still picks and keeps one). */
    s_pl_size = s_size;
    s_size = MENU_SIZE_EXPANDED;
    s_rail_cur = PAGE_START;
    /* The first launch (no prelaunch.seen, the switch on by a default):
     * the switch starts off as a change, so Start game writes
     * prelaunch.show = false. After it, a switch the player turned back on
     * stays on: the page at every launch. */
    i = slot_find("prelaunch.show");
    if (i >= 0 && !s_slot[i].env && !s_slot[i].off && on_text(s_slot[i].cur)
        && enhance_prelaunch_first(enhance_cfg_bool("prelaunch.seen", 0),
                                   enhance_cfg_source_of("prelaunch.show") == ENHANCE_SRC_FILE))
        slot_set(&s_slot[i], "false");
    s_need_draw = 1;
    nv2a_overlay_menu_unlock();
    return 1;
}

int enhance_menu_prelaunch_set(const char *key, const char *value)
{
    int i, ok = 0;
    if (!s_prelaunch || !key || !value || !nv2a_overlay_menu_trylock())
        return 0;
    i = slot_find(key);
    /* As the page offers it: not a row the backend does not draw. */
    if (i >= 0 && !s_slot[i].env && !s_slot[i].off && slot_saveable(&s_slot[i])
        && !enhance_backend_ignores(key, pb_backend_caps(), pb_backend())) {
        slot_set(&s_slot[i], value);
        s_need_draw = 1;
        ok = 1;
    }
    nv2a_overlay_menu_unlock();
    return ok;
}

int enhance_menu_prelaunch_finish(int start)
{
    int rc = 0;
    if (!s_prelaunch)
        return 0;
    if (!nv2a_overlay_menu_trylock())
        return -2;      /* held a moment: the caller retries */
    if (s_state == ST_OPEN) {
        if (start)
            rc = pl_start_game();
        else
            enhance_menu_revert();
        enhance_menu_close();
    }
    nv2a_overlay_menu_unlock();
    return rc;
}

int enhance_menu_prelaunch_running(void)
{
    return s_prelaunch && __atomic_load_n(&s_state, __ATOMIC_RELAXED) != ST_CLOSED;
}

/* prelaunch.seen = true, once: the player has been through the page.
 * Written apart from the rows (it has none), straight to the user file. */
static void pl_mark_seen(void)
{
    static const char *const key[] = { "prelaunch.seen" }, *const val[] = { "true" };
    const char *path = enhance_cfg_user_path();
    char err[512];
    int i = slot_find("prelaunch.show"), own = 0;
    if (!path || enhance_cfg_bool("prelaunch.seen", 0))
        return;
    /* RECOMP_PRELAUNCH drives the switch for this run only (no auto-off,
     * nothing saved): the run says nothing of the player's first launch,
     * unless their own file holds the switch too. */
    for (int f = 0; f < 2; f++)
        if (enhance_cfg_file(f) && recomp_cfg_type_of(enhance_cfg_file(f), "prelaunch.show")
                                       != RCFG_NONE)
            own = 1;
    if (i >= 0 && s_slot[i].env && !own)
        return;
    mkdir_parent(path);
    if (enhance_cfg_patch(path, key, val, 1, err, sizeof err) < 0)
        fprintf(stderr, LOGP "menu: writing prelaunch.seen to %s failed: %s\n", path, err);
}

int enhance_menu_prelaunch_end(void)
{
    int saved = s_pl_saved;
    if (s_prelaunch && (s_pl_saved || s_pl_started))
        pl_mark_seen();
    s_prelaunch = 0;
    s_pl_saved = s_pl_started = 0;
    if (s_pl_size >= 0)
        s_size = s_pl_size;
    s_pl_size = -1;
    if (s_page == PAGE_START)
        s_page = PAGE_RENDER;
    s_rail_cur = s_page;
    return saved;
}

/* ---- start ------------------------------------------------------------------ */

void enhance_menu_start(void)
{
    char binds[160], l[ENHANCE_ACTION_BINDS][ENHANCE_ACTION_TEXT];
    int id, n;
    size_t at = 0;
    /* Read before the off return: a menu that is off still owns the key,
     * so it is no "unused key". */
    s_size = enhance_cfg_choice("overlay.menu_size", k_menu_size, MENU_SIZE_COMPACT);
    /* The mods' panels and glyph names work with the menu off too. */
    enhance_mod_status_start();
    s_hints = hints_read();
    enhance_padrec_start();
    if (!enhance_actions_keyed("menu.enabled")) {
        fprintf(stderr, LOGP "menu.enabled=off\n");
        return;
    }
    if (nv2a_overlay_arm(1u << NV2A_OVL_MENU, 1080) < 0) {
        fprintf(stderr, LOGP "menu.enabled=on but the overlay could not arm; no menu\n");
        return;
    }
    enhance_actions_set_menu_hook(enhance_menu_hook);
    enhance_actions_set_menu_keys(enhance_menu_reads_key);
    id = enhance_action_find("menu.open");
    n = id >= 0 ? enhance_action_bindings(id, l, ENHANCE_ACTION_BINDS) : 0;
    binds[0] = 0;
    for (int i = 0; i < n && at < sizeof binds; i++)
        at += (size_t)snprintf(binds + at, sizeof binds - at, "%s%s", i ? ", " : "", l[i]);
    fprintf(stderr, LOGP "menu.enabled=on (%s)\n", n ? binds : "menu.open unbound");
}

/* ---- introspection ---------------------------------------------------------- */

int enhance_menu_page_count(void) { return PAGE_COUNT; }

const char *enhance_menu_page_name(int page)
{
    return page >= 0 && page < PAGE_COUNT ? s_page_name[page] : NULL;
}

int enhance_menu_page(void) { return s_page; }

int enhance_menu_page_unsaved(int page)
{
    return page >= 0 && page < PAGE_COUNT && page_unsaved(page);
}

int enhance_menu_page_shown(int page)
{
    return page >= 0 && page < PAGE_COUNT && page_shown(page);
}

int enhance_menu_set_page(const char *name)
{
    int p = page_by_name(name, -1);
    if (p < 0 || !page_shown(p))
        return 0;
    page_to(p);
    /* At the page's root: what page_to keeps for LB/RB (a mod's page, a
     * sub-list, the browser, a recording) is closed, as before D6. */
    s_mod_sub = -1;
    s_joy_key[0] = 0;
    /* A view the editor opened stays: closing it goes back to the editor. */
    if (!s_touch_from_edit)
        s_touch_view = TV_NONE;
    sh_reset_state();
    if (s_fb_page == p)
        files_close();
    if (p == PAGE_RECORDINGS)
        padrec_sub_close();
    return 1;
}

int enhance_menu_rows(void)
{
    build_rows();
    return s_nrow;
}

int enhance_menu_selected(void)
{
    build_rows();
    return s_sel[s_page];
}

int enhance_menu_row(int i, char *label, size_t ln, char *value, size_t vn, int *selectable)
{
    if (i < 0 || i >= s_nrow)
        return 0;
    if (label && ln)
        snprintf(label, ln, "%s", s_row[i].label);
    if (value && vn) {
        if (s_row[i].type == R_MOD)
            snprintf(value, vn, "%s", xbox_mod_switched(s_row[i].ref) ? "true" : "false");
        else
            snprintf(value, vn, "%s", s_row[i].para ? s_row[i].para : s_row[i].value);
    }
    if (selectable)
        *selectable = s_row[i].sel;
    return 1;
}

int enhance_menu_row_lines(int i)
{
    if (i < 0 || i >= s_nrow)
        return 0;
    return s_row[i].type == R_TEXT ? s_row[i].lines : 1;
}

int enhance_menu_row_hint_drawn(int i, char *out, size_t n)
{
    int got;
    if (!out || !n)
        return -1;
    out[0] = 0;
    if (i < 0 || i >= s_nrow || !s_lay_ok)
        return -1;
    for (int k = 0; k < s_lay.nvrow; k++) {
        const struct menu_layout_row *vr = &s_lay.row[k];
        int lh = s_lay.lh[MENU_ROLE_SMALL];
        if (vr->index != i)
            continue;
        if (vr->hint.h <= 0 || !s_row[i].help[0] || lh <= 0)
            return -1;
        s_tok_row = row_owner(&s_row[i]);
        got = wrap_lines(role_font(OVL_ROLE_SMALL, s_lay.s), s_row[i].help, vr->hint.w,
                         vr->hint.h / lh, 1, out, n);
        s_tok_row = -2;
        return got;
    }
    return -1;
}

int enhance_menu_detail_drawn(char *all, size_t an, char *shown, size_t sn, int *cue)
{
    char txt[PARA_LEN], meta[256];
    struct detail_ln ln[DETAIL_LINES];
    size_t ao = 0, so = 0;
    int nl, any = 0;
    if (!all || !an || !shown || !sn || !cue)
        return -1;
    all[0] = shown[0] = 0;
    *cue = 0;
    if (!s_lay_ok || s_lay.detail.h <= 0 || s_lay.detail_lines <= 0)
        return -1;
    nl = detail_plan(&s_lay, txt, sizeof txt, meta, sizeof meta, ln);
    for (int i = 0; i < nl; i++) {
        ao += (size_t)snprintf(all + ao, ao < an ? an - ao : 0, "%s%.*s", i ? "\n" : "",
                               (int)ln[i].n, ln[i].p);
        if (i >= s_pane_top && i < s_pane_top + s_lay.detail_lines) {
            int c;
            size_t n = detail_shown(&s_lay, ln, i, nl, s_pane_top, &c);
            so += (size_t)snprintf(shown + so, so < sn ? sn - so : 0, "%s%.*s",
                                   i > s_pane_top ? "\n" : "", (int)n, ln[i].p);
            any |= c;
        }
        if (ao >= an)
            ao = an - 1;
        if (so >= sn)
            so = sn - 1;
    }
    *cue = any;
    s_tok_row = -2;
    return nl;
}

int enhance_menu_wrap_for_test(const char *text, int w, int n, int cut, char *out, size_t on)
{
    if (!text || !out || !on)
        return -1;
    return wrap_lines(role_font(OVL_ROLE_SMALL, 1.0f), text, w, n, cut, out, on);
}

int enhance_menu_row_live(int i)
{
    if (i >= 0 && i < s_nrow && (s_row[i].type == R_PARAM || s_row[i].type == R_PROFILE
                                 || s_row[i].type == R_STAGE))
        return ENHANCE_LIVE;
    if (i < 0 || i >= s_nrow || s_row[i].type != R_SLOT)
        return -1;
    return (int)s_slot[s_row[i].ref].it->live;
}

const char *enhance_menu_row_help(int i)
{
    return i >= 0 && i < s_nrow ? s_row[i].help : NULL;
}

const char *enhance_menu_row_glyph(int i)
{
    return i >= 0 && i < s_nrow ? s_row[i].glyph : NULL;
}

int enhance_menu_select_row(const char *label)
{
    build_rows();
    for (int i = 0; i < s_nrow; i++)
        if (s_row[i].sel && !strcmp(s_row[i].label, label)) {
            s_sel[s_page] = i;
            return 1;
        }
    return 0;
}

const char *enhance_menu_status(void) { return s_status; }

int enhance_menu_footer_hints(char *out, size_t n)
{
    size_t at = 0;
    if (!out || !n)
        return -1;
    out[0] = 0;
    for (int i = 0; i < s_foot.n; i++) {
        at += (size_t)snprintf(out + at, at < n ? n - at : 0, "%s%s", i ? "\n" : "",
                               s_foot.pair[i]);
        if (at >= n)
            at = n - 1;
    }
    return s_foot.n;
}

int enhance_menu_rail_cursor(void)
{
    /* s_rail_cur is the rail's own only while it has the focus: LB and RB
     * from the rows move the page and leave it behind. */
    return s_focus == MENU_FOCUS_TOOLBAR ? s_rail_cur : s_page;
}

int enhance_menu_row_state(int i)
{
    return i >= 0 && i < s_nrow ? row_state(&s_row[i]) : 0;
}

int enhance_menu_dialog(void)
{
    return s_dlg.on ? s_dlg.focus : -1;
}

const char *enhance_menu_dialog_text(void)
{
    return s_dlg.on ? s_dlg.body : "";
}

const char *enhance_menu_dialog_shown(void)
{
    return s_dlg.on ? s_dlg_shown : "";
}

int enhance_menu_page_intro(const char *page, const char *text)
{
    int p = page_by_name(page, -1);
    if (p < 0)
        return 0;
    s_page_intro[p] = text;
    return 1;
}

const char *enhance_menu_page_intro_text(int page)
{
    if (page < 0 || page >= PAGE_COUNT)
        return NULL;
    return s_page_intro[page] ? s_page_intro[page] : k_page_intro[page];
}

int enhance_menu_hints_inline(void)
{
    return s_hints == MENU_HINTS_INLINE;
}

int enhance_menu_osk(void)
{
    return s_name_on && s_osk.on;
}

const struct menu_layout *enhance_menu_last_layout(void)
{
    return s_lay_ok ? &s_lay : NULL;
}

int enhance_menu_hints(void)
{
    return s_hints;
}

int enhance_menu_focus(void)
{
    return s_focus;
}

int enhance_menu_footer_selected(void)
{
    return s_focus == MENU_FOCUS_FOOTER ? s_foot_sel : -1;
}

int enhance_menu_device(void)
{
    return menu_device();
}

int enhance_menu_size(void)
{
    return s_size;
}

void enhance_menu_set_toolbar_focus(int on)
{
    focus_to(on ? MENU_FOCUS_TOOLBAR : MENU_FOCUS_CONTENT);
    s_need_draw = 1;
}

void enhance_menu_reset_for_test(void)
{
    if (s_snap_on)
        nv2a_tex_pack_snapshot_want(0);
    if (s_stats_on)
        nv2a_stats_use(NV2A_STATS_PAGE, 0);
    s_snap_on = s_stats_on = 0;
    s_prelaunch = s_pl_saved = s_pl_started = 0;
    s_pl_size = -1;
    enhance_input_menu_hold(0);
    xbox_FfbMute(XBOX_FFB_MUTE_MENU, 0);
    s_state = ST_CLOSED;
    s_page = 0;
    s_shaders_off = s_shaders_said = 0;
    memset(s_sel, 0, sizeof s_sel);
    memset(s_scroll, 0, sizeof s_scroll);
    s_mod_sub = -1;
    s_mods_list_sel = s_mods_list_scroll = 0;
    s_joy_key[0] = 0;
    s_joy_list_sel = s_joy_list_scroll = 0;
    s_touch_view = s_touch_from_edit = s_touch_pick = s_touch_conf = 0;
    s_touch_back_sel = s_touch_back_scroll = s_ntl = 0;
    s_rail_cur = 0;
    s_pane_top = s_pane_nl = s_pane_vis = 0;
    s_hb_hover = s_hb_press = -1;
    s_rail_hover = 0;
    s_sb_grab = -1;
    shader_edit_reset_for_test();
    sh_reset_state();
    s_name_on = 0;
    s_name_for = NAME_RENAME;
    files_close();
    s_fb_page = PAGE_FILES;
    s_saves_quit = 0;
    s_nkept = 0;
    s_rec_start[0] = 0;
    padrec_sub_close();
    padrec_relist();
    memset(&s_osk, 0, sizeof s_osk);
    s_osk_lay_ok = 0;
    xbox_InputTextReset();
    s_npick = 0;
    s_status[0] = 0;
    s_status_t = s_now = 0;
    s_nrow = 0;
    memset(&s_cap, 0, sizeof s_cap);
    enhance_actions_quiet(0);
    memset(s_held, 0, sizeof s_held);
    s_prev_held = 0;
    memset(s_kprev, 0, sizeof s_kprev);
    memset(s_pkt, 0, sizeof s_pkt);
    memset(s_fpkt, 0, sizeof s_fpkt);
    s_dir = 0;
    s_kbd = 0;
    s_mouse = 0;
    s_kbd_seen = 0;
    s_ptr_seq = 0;
    s_ptr_placed = 0;
    s_ptr_ax = s_ptr_ay = 0;
    s_ptr_x = s_ptr_y = -1;
    s_ptr_btn = 0;
    s_drag_row = -1;
    s_free_scroll = 0;
    s_hover_row = -1;
    s_lay_ok = 0;
    s_focus = MENU_FOCUS_CONTENT;
    s_foot_sel = MENU_FB_CANCEL;
    xbox_InputMouseCursorHide(0);
    s_dir_next = s_close_t = s_draw_t = 0;
    memset(s_extra_t, 0, sizeof s_extra_t);
    s_need_draw = 0;
    s_draw_w = s_draw_h = 0;
    s_rate_t0 = 0;
    memset(s_rate, 0, sizeof s_rate);
    memset(s_abase_have, 0, sizeof s_abase_have);
    memset(s_abase_n, 0, sizeof s_abase_n);
    memset(&s_dlg, 0, sizeof s_dlg);
    memset(s_page_intro, 0, sizeof s_page_intro);
    s_hints = MENU_HINTS_DETAIL;
    s_size = MENU_SIZE_COMPACT;
    s_rel_armed = s_rel_taint = 0;
    s_nslot = 0;
    s_nset = 0;
    s_nptab = 0;
    s_pkey_active[0] = 0;
    s_rw_done = 0;
    s_built = 0;
    s_ntitle = 0;
    s_pack_off = 0;
    memset(s_pack_name, 0, sizeof s_pack_name);
    memset(s_pack_choice, 0, sizeof s_pack_choice);
    s_pack_more = 0;
}
