/*
 * enhance.c - see enhance.h. Reads the toolkit's keys once and stores them
 * as nv2a_host_opts; the per-frame paths only ever read that struct.
 */
#include "enhance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <direct.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "../apu/apu_gain.h"
#include "enhance_actions.h"
#include "enhance_cfg.h"
#include "enhance_net.h"
#include "enhance_display.h"
#include "enhance_input.h"
#include "enhance_menu.h"
#include "enhance_prelaunch.h"
#include "enhance_touch.h"
#include "enhance_tilt.h"
#include "enhance_joy.h"
#include "hud_anchor.h"
#include "kernel_language.h"
#include "kernel_pacing.h"
#include "kernel_ramfs.h"
#include "nv2a_pb_state.h"   /* nv2a_pb_det_pipe_set */
#include "mod.h"
#include "nv2a_backend_common.h"
#include "nv2a_overlay.h"
#include "nv2a_present_chain.h"
#include "nv2a_scene_ao.h"
#include "nv2a_glyph_pages.h"
#include "nv2a_tex_pack.h"
#include "recomp_env.h"
#include "recomp_exe_dir.h"
#include "shader_profile.h"

#define LOGP "[ENHANCE] "

static int path_is_absolute(const char *p)
{
    return p[0] == '/' || p[0] == '\\'
        || (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':');
}

/* display.hud_aspect and display.hud_margin (hud_anchor.h): the HUD
 * layer's edge, read whether or not a mod registers a HUD table so they are
 * never reported unused. hud_aspect "display" follows display.aspect; a
 * W:H no wider than 4:3 keeps the HUD in the 4:3 columns. */
static void read_hud_keys(char *txt, size_t len)
{
    const char *v = enhance_cfg_string("display.hud_aspect", "display");
    long long margin = enhance_cfg_int("display.hud_margin", 0);
    unsigned aw = 0, ah = 0;

    if (strcmp(v, "display") != 0) {
        int end = 0;
        if (sscanf(v, "%u:%u%n", &aw, &ah, &end) != 2 || v[end] || !aw || !ah) {
            fprintf(stderr, LOGP "display.hud_aspect=%s is not display or a W:H ratio;"
                    " using display\n", v);
            aw = ah = 0;
            v = "display";
        } else if ((unsigned long long)aw * 3u < (unsigned long long)ah * 4u) {
            fprintf(stderr, LOGP "display.hud_aspect=%s is narrower than 4:3; using 4:3\n", v);
            aw = 4;
            ah = 3;
            v = "4:3";
        }
    }
    if (margin < 0 || margin > 64) {
        long long c = margin < 0 ? 0 : 64;
        fprintf(stderr, LOGP "display.hud_margin=%lld out of range 0..64; using %lld\n",
                margin, c);
        margin = c;
    }
    hud_layer_set_keys(aw, ah, (int)margin);
    snprintf(txt, len, "display.hud_aspect=%s display.hud_margin=%lld", v, margin);
}

#define SHADER_PARAMS "present.shader_params."

/* [present.shader_params.<preset>] <param> = <number>: the overrides of
 * every preset, defaults file first so the user and title files win. No env
 * tier: there is one key per parameter of a preset the code does not know
 * until the chain is built. A key with a name the preset lacks stays
 * harmless (librashader ignores an unknown parameter). */
static void load_shader_params(void)
{
    for (int f = 2; f >= 0; f--) {
        const recomp_cfg *c = enhance_cfg_file(f);
        const char *k;
        for (size_t i = 0; c && (k = recomp_cfg_key_at(c, i)); i++) {
            const char *rest, *dot;
            char key[64];
            recomp_cfg_type t;
            if (strncmp(k, SHADER_PARAMS, sizeof SHADER_PARAMS - 1))
                continue;
            enhance_cfg_lookup(k);   /* read here, not unused */
            rest = k + sizeof SHADER_PARAMS - 1;
            dot = strchr(rest, '.');
            t = recomp_cfg_type_of(c, k);
            if (!dot || dot == rest || !dot[1] || strchr(dot + 1, '.')
                || (size_t)(dot - rest) >= sizeof key || (t != RCFG_FLOAT && t != RCFG_INT)) {
                fprintf(stderr, LOGP "config warning: %s:%d: %s is not"
                        " present.shader_params.<preset>.<param> = <number>\n",
                        recomp_cfg_name(c), recomp_cfg_line(c, k), k);
                continue;
            }
            memcpy(key, rest, (size_t)(dot - rest));
            key[dot - rest] = 0;
            nv2a_present_chain_override_load(key, dot + 1, (float)recomp_cfg_float(c, k, 0));
        }
    }
}

/* The user data root xbox_enhance_init was given: where the packs folder
 * sits when there is no config folder to put it beside. */
static char s_root[1024] = ".";

/* The process's working folder, UTF-8 (wide on Windows, so a non-ASCII
 * user name survives). */
static int cwd_utf8(char *out, size_t n)
{
#ifdef _WIN32
    wchar_t w[1024];
    return _wgetcwd(w, 1024)
        && WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)n, NULL, NULL) > 0;
#else
    return getcwd(out, n) != NULL;
#endif
}

/* `d` made absolute against the working folder, for a row a player reads:
 * "./textures" says nothing when the launcher's cwd is a logs folder. */
static void abs_dir(const char *d, char *out, size_t n)
{
    char cwd[1024];
    if (path_is_absolute(d) || !cwd_utf8(cwd, sizeof cwd)) {
        snprintf(out, n, "%s", d);
        return;
    }
    while (d[0] == '.' && (d[1] == '/' || d[1] == '\\'))
        d += 2;
    if (!*d || !strcmp(d, "."))
        snprintf(out, n, "%s", cwd);
    else
        snprintf(out, n, "%s/%s", cwd, d);
}

/* The folder the config folder sits in: the parent of the user config's
 * directory (RECOMP_CONFIG's, or <root>/config), so a pack goes in a
 * textures folder beside config/ wherever the launcher keeps it (the
 * macOS bundle and the SteamOS launcher run from a logs folder, a Windows
 * shortcut from its Start-in). <root> when there is no user config. */
static void user_base(char *out, size_t n)
{
    char d[1024];
    size_t len;
    if (!enhance_cfg_user_dir(d, sizeof d) || !d[0]) {
        abs_dir(s_root, out, n);
        return;
    }
    len = strlen(d);
    while (len > 1 && (d[len - 1] == '/' || d[len - 1] == '\\'))
        d[--len] = 0;
    while (len > 0 && d[len - 1] != '/' && d[len - 1] != '\\')
        len--;
    if (!len)
        snprintf(d, sizeof d, ".");
    else
        /* Keep a root's own slash: "/" or "C:\\". */
        d[len > 1 && d[len - 2] != ':' ? len - 1 : len] = 0;
    abs_dir(d, out, n);
}

static int file_present(const char *path)
{
    return nv2a_tex_pack_is_file(path);
}

int xbox_enhance_pack_dirs(char *user, char *exe, size_t n)
{
    const char *x = recomp_exe_dir();
    char base[1024];
    if (user && n) {
        user_base(base, sizeof base);
        snprintf(user, n, "%s/textures", base);
    }
    if (exe && n)
        snprintf(exe, n, "%s/textures", x && *x ? x : ".");
    return 0;
}

/* textures.pack's value to a file. A path (absolute, or relative with a
 * folder in it) keeps the rule it always had: relative to the executable's
 * directory, where config.default.toml (which --hud-pack writes the key
 * into) and a bundle's enhance/hud.pack ship; never relative to the user
 * data root. A bare file name, which the menu's picker writes, is looked
 * for in the textures folder beside the config folder, then <exe
 * dir>/textures, then beside the executable as before, so an older bare
 * value still finds its file. */
int xbox_enhance_pack_path(const char *v, char *out, size_t n)
{
    const char *root = recomp_exe_dir();
    char user[1024], exe[1024];

    if (!v || !*v || !strcmp(v, "none"))
        return 0;
    if (path_is_absolute(v)) {
        snprintf(out, n, "%s", v);
        return 1;
    }
    if (!strchr(v, '/') && !strchr(v, '\\')) {
        xbox_enhance_pack_dirs(user, exe, sizeof user);
        snprintf(out, n, "%s/%s", user, v);
        if (file_present(out))
            return 1;
        snprintf(out, n, "%s/%s", exe, v);
        if (file_present(out))
            return 1;
    }
    if (root && *root)
        snprintf(out, n, "%s/%s", root, v);
    else
        snprintf(out, n, "%s", v);
    return 1;
}

/* textures.edits after the pack's line, which keeps its shape for the
 * tools that parse it: said only when the key is set. */
static void log_edits(const char *edits, const char *path, int base)
{
    if (!edits)
        return;
    if (!base)
        fprintf(stderr, LOGP "textures.edits=%s ignored: no base pack\n", edits);
    else if (nv2a_tex_pack_edits_loaded())
        fprintf(stderr, LOGP "textures.edits=%s (%u entries: %u replace, %u new)\n", edits,
                nv2a_tex_pack_edits_count(), nv2a_tex_pack_edits_replaced(),
                nv2a_tex_pack_edits_count() - nv2a_tex_pack_edits_replaced());
    else
        fprintf(stderr, LOGP "textures.edits=%s: %s (%s); base pack alone\n", edits,
                nv2a_tex_pack_edits_error(), path);
}

/* textures.pack (xbox_enhance_pack_path): a bad or missing pack is said
 * and the run stays stock; nothing in the backends runs until
 * nv2a_tex_pack_count() > 0. Only the key loads a pack: a file in a
 * textures folder is listed by the menu, never loaded for being there. */
static void load_tex_pack(const struct nv2a_host_opts *o)
{
    const char *pack = enhance_cfg_string("textures.pack", "");
    const char *edits = enhance_cfg_string("textures.edits", "");
    char path[1024], epath[1024], err[128];
    int n;

    /* Before the "none" return: a pack the menu loads later keeps it too. */
    nv2a_tex_pack_set_keep(recomp_env_on(RENV_TEX_PACK_KEEP));
    nv2a_tex_pack_set_exact_only(recomp_env_on(RENV_TEX_PACK_EXACT));
    /* The edit pack layers over whatever pack loads, this one or the
     * menu's pick; unset, nothing of it runs (stock). */
    if (xbox_enhance_pack_path(edits, epath, sizeof epath))
        nv2a_tex_pack_set_edits(epath);
    else {
        nv2a_tex_pack_set_edits(NULL);
        edits = NULL;
    }
    if (!xbox_enhance_pack_path(pack, path, sizeof path)) {
        nv2a_tex_pack_unload();     /* a re-init's "none" is true too */
        fprintf(stderr, LOGP "textures.pack=none\n");
        log_edits(edits, epath, 0);
        return;
    }
    n = nv2a_tex_pack_load(path, err, sizeof err);
    if (n < 0)
        fprintf(stderr, LOGP "textures.pack=%s: %s (%s); no pack\n", pack, err, path);
    else
        fprintf(stderr, LOGP "textures.pack=%s (%d entries: %u ui, %u font, %u text, %u world;"
                " v%u; scale %u, text %u; %u bc1, %u bc3) textures.art=%s textures.font=%s"
                " textures.text=%s textures.world=%s\n",
                pack, n, nv2a_tex_pack_kind_count(XRTP_KIND_ART),
                nv2a_tex_pack_kind_count(XRTP_KIND_FONT),
                nv2a_tex_pack_kind_count(XRTP_KIND_TEXT),
                nv2a_tex_pack_kind_count(XRTP_KIND_WORLD), nv2a_tex_pack_version(),
                nv2a_tex_pack_scale(), nv2a_tex_pack_text_scale(), nv2a_tex_pack_bc1_count(),
                nv2a_tex_pack_bc3_count(),
                (o->pack_off & NV2A_PACK_OFF_ART) ? "off" : "on",
                (o->pack_off & NV2A_PACK_OFF_FONT) ? "off" : "on",
                (o->pack_off & NV2A_PACK_OFF_TEXT) ? "off" : "on",
                (o->pack_off & NV2A_PACK_OFF_WORLD) ? "off" : "on");
    log_edits(edits, epath, n >= 0);
    if (n >= 0 && o->detile)
        fprintf(stderr, LOGP "textures.detile=on (%u entries marked)\n",
                nv2a_tex_pack_detile_count());
    /* A line of its own, so the load line a tool parses keeps its shape. */
    if (n >= 0 && nv2a_tex_pack_recolour_count())
        fprintf(stderr, LOGP "textures.pack: %u recolour entries (P8 planes, any palette)\n",
                nv2a_tex_pack_recolour_count());
    if (n >= 0 && nv2a_tex_pack_blend_count())
        fprintf(stderr, LOGP "textures.pack: %u entries blend their mips when drawn minified\n",
                nv2a_tex_pack_blend_count());
}

/* textures.stock (nv2a_tex_pack_load_stock), resolved as textures.pack:
 * the game's own textures re-encoded for a GPU without the guest's codec
 * (ASTC for a phone without BC), at their own size. Independent of the
 * pack and its switches; only the GLES backend reads it. Unset, nothing is
 * opened or said. */
static void load_tex_stock(void)
{
    const char *v = enhance_cfg_string("textures.stock", "");
    char path[1024], err[128];
    int n;

    if (!xbox_enhance_pack_path(v, path, sizeof path)) {
        nv2a_tex_pack_unload_stock();
        return;
    }
    n = nv2a_tex_pack_load_stock(path, err, sizeof err);
    if (n < 0)
        fprintf(stderr, LOGP "textures.stock=%s: %s (%s); textures decoded as stock\n", v, err,
                path);
    else
        fprintf(stderr, LOGP "textures.stock=%s (%d entries; v%u; ASTC %u 4x4, %u 5x5, %u 6x6,"
                " %u 8x8)\n", v, n, nv2a_tex_pack_stock_version(),
                nv2a_tex_pack_stock_astc_count(XRTP_ASTC_4X4),
                nv2a_tex_pack_stock_astc_count(XRTP_ASTC_5X5),
                nv2a_tex_pack_stock_astc_count(XRTP_ASTC_6X6),
                nv2a_tex_pack_stock_astc_count(XRTP_ASTC_8X8));
}

/* textures.glyphs (nv2a_glyph_pages.h), resolved as textures.pack: a
 * glyph file registers the provider that draws the game's glyph-cache
 * pages at render.scale; unset, or a file that fails, leaves the run
 * stock. Independent of the pack: either can be on alone. */
static void load_glyphs(void)
{
    const char *v = enhance_cfg_string("textures.glyphs", "");
    char path[1024], err[128];
    unsigned sc[NV2A_GLYPH_SCALES], ns, k;
    uint32_t cw, ch;
    int n, at;
    char scales[48];

    nv2a_glyph_pages_set_trace(recomp_env_on(RENV_GLYPHS_TRACE));
    if (!xbox_enhance_pack_path(v, path, sizeof path)) {
        nv2a_glyph_pages_unload();
        return;     /* stock says nothing: the golden check's log stays */
    }
    n = nv2a_glyph_pages_load(path, err, sizeof err);
    if (n < 0) {
        fprintf(stderr, LOGP "textures.glyphs=%s: %s (%s); stock text\n", v, err, path);
        return;
    }
    nv2a_glyph_pages_geometry(&cw, &ch);
    ns = nv2a_glyph_pages_scales(sc, NV2A_GLYPH_SCALES);
    for (k = 0, at = 0, scales[0] = 0; k < ns && at < (int)sizeof scales; k++)
        at += snprintf(scales + at, sizeof scales - (size_t)at, k ? ",%u" : "%u", sc[k]);
    fprintf(stderr, LOGP "textures.glyphs=%s (%d glyphs, cell %ux%u, scales %s)\n", v, n, cw,
            ch, scales);
}

static const char *const s_filters[] = { "nearest", "linear", "integer", NULL };
/* Indexes match XBOX_PACING_SPIN / XBOX_PACING_SLEEP. */
static const char *const s_pacing[] = { "spin", "sleep", NULL };
/* present.shader_lines, in NV2A_PRESENT_LINES_* order. */
static const char *const s_shader_lines[] = { "auto", "guest", "host", NULL };
/* present.vsync: indexes match enum nv2a_vsync. */
static const char *const s_vsync[] = { "stock", "on", "off", NULL };
/* present.surface: "auto" (index 0) is resolved here, never stored. */
static const char *const s_surface[] = { "auto", "window", "internal", NULL };
/* textures.art, .font, .text and .world: words, as the menu shows them. */
static const char *const s_onoff[] = { "off", "on", NULL };
/* Indexes match enum nv2a_movie_mode. */
static const char *const s_movie[] = { "black", "fit", "fill", NULL };

/* render.ao (nv2a_scene_ao.h): off is stock, and the backends then never
 * call the trigger, make a pass or a samplable depth buffer. Read either
 * way so the keys are never reported unused; named only when on. A game
 * whose art the effect does not suit (cel-shaded) sets render.ao_suited =
 * false in its config.default.toml: the menu says so, the default stays
 * off as everywhere. */
static void load_ao(void)
{
    struct nv2a_ao_cfg c;
    double v, r, vc, rc;
    nv2a_ao_cfg_default(&c);
    c.on = enhance_cfg_bool("render.ao", 0);
    v = enhance_cfg_float("render.ao_strength", c.strength);
    r = enhance_cfg_float("render.ao_radius", c.radius);
    vc = v < 0.0 ? 0.0 : v > 2.0 ? 2.0 : v;
    rc = r < 2.0 ? 2.0 : r > 32.0 ? 32.0 : r;
    c.strength = (float)vc;
    c.radius = (float)rc;
    if (vc != v || rc != r)
        fprintf(stderr, LOGP "render.ao_strength=%g render.ao_radius=%g out of range:"
                " clamped to %g and %g (0..2, 2..32)\n", v, r, vc, rc);
    (void)enhance_cfg_bool("render.ao_suited", 1);
    c.view = recomp_env_on(RENV_AO_VIEW);
    c.fb_force = recomp_env_on(RENV_AO_FB_FORCE);
    nv2a_ao_cfg_set(&c);
    if (c.on)
        fprintf(stderr, LOGP "render.ao=1 render.ao_strength=%g render.ao_radius=%g%s\n",
                c.strength, c.radius, c.view ? " (ao_view)" : "");
}

int xbox_enhance_init(const char *root, const char *title)
{
    struct nv2a_host_opts o;
    const char *aspect, *shader_lib;
    long long scale, aniso, overscan;
    int rc, pacing, surface, shader_lines;
    char surface_txt[48], overscan_txt[64] = "", hud_txt[96] = "", shader[512];

    /* A Windows netplay relaunch: the game it replaces may still be
     * shutting down (its config, saves, port); wait for it before any of
     * them is read. */
    enhance_net_wait_parent();
    snprintf(s_root, sizeof s_root, "%s", root && *root ? root : ".");
    rc = enhance_cfg_init(root, title) < 0 ? -1 : 0;
    memset(&o, 0, sizeof o);

    scale = enhance_cfg_int("render.scale", 1);
    /* No top of its own: the GPU's texture limit lowers it
     * where the backend makes its device (nv2a_host_set_max_dim). */
    if (scale < 1 || scale > NV2A_HOST_SCALE_LIMIT) {
        long long c = scale < 1 ? 1 : NV2A_HOST_SCALE_LIMIT;
        fprintf(stderr, LOGP "render.scale=%lld out of range 1..%u; using %lld\n",
                scale, NV2A_HOST_SCALE_LIMIT, c);
        scale = c;
    }
    o.render_scale = (unsigned)scale;
    /* Anisotropic filtering: 0 or 1 off (stock), else 2..16. */
    aniso = enhance_cfg_int("render.aniso", 0);
    if (aniso < 0 || aniso > 16) {
        long long c = aniso < 0 ? 0 : 16;
        fprintf(stderr, LOGP "render.aniso=%lld out of range 0..16; using %lld\n",
                aniso, c);
        aniso = c;
    }
    o.aniso = aniso < 2 ? 0 : (unsigned)aniso;
    /* 2D on the guest grid above scale 1 (nv2a_snap_2d_on): off is stock,
     * and scale 1 ignores it. */
    o.snap_2d = enhance_cfg_bool("render.snap_2d", 0);
    /* Indexes match enum nv2a_present_filter. */
    o.present_filter = enhance_cfg_choice("present.filter", s_filters, NV2A_PRESENT_NEAREST);
    o.fullscreen = enhance_cfg_bool("present.fullscreen", 0);
    /* How lowered guest spin waits wait (kernel_pacing.h): only titles
     * generated with --spin-waits have any. Set before the guest starts.
     * The default sleeps: the wait frees a host core and the frames and
     * pace match the spin. "spin" is the console-original timing, where
     * the wait holds a core as on the Xbox; a title's config.default.toml
     * can keep it, and without this layer the kernel stays at spin. */
    pacing = enhance_cfg_choice("present.pacing", s_pacing, XBOX_PACING_SLEEP);
    xbox_PacingSetMode(pacing);
    /* The cache partition in memory (kernel_ramfs.h): on by default, an
     * exception to stock-off. Titles rewrite their cache partition as they
     * play, gigabytes an hour of host SSD writes for data the console's
     * dashboard throws away anyway. Set before the guest opens a
     * file; the store fixes on or off at its first use. */
    xbox_RamCacheEnable(enhance_cfg_bool("storage.ram_cache", 1));
    /* The dashboard language (kernel_language.h): English is stock. Set
     * before the guest, since titles read it once at boot; the menu's
     * choice applies at the next start. */
    xbox_SetLanguage(enhance_cfg_string("system.language", "en"));
    /* The deterministic mode's pipelined walk (nv2a_pb_scan.c, openspec
     * det-pipe): opt-in, off is stock, and a session does not turn it on.
     * Read by the ack thread at its first deterministic walk, after this;
     * a session's handshake compares it (enhance_net_info). */
    nv2a_pb_det_pipe_set(enhance_cfg_bool("det.pipe", 0));
    /* The master volume (apu_gain.h): 100 is stock and touches
     * no sample. A line only when it is set, so the stock log stays as it
     * was; the menu's slider changes it live. The default is
     * APU_MASTER_VOLUME_MAX written as a literal, since the CLI's
     * config-defaults check reads each default from the call as written. */
    {
        _Static_assert(APU_MASTER_VOLUME_MAX == 100, "audio.volume's literal default");
        long long vol = enhance_cfg_int("audio.volume", 100);
        int got = apu_master_volume_set(vol < 0 ? 0 : vol > APU_MASTER_VOLUME_MAX
                                                      ? APU_MASTER_VOLUME_MAX : (int)vol);
        if (got != vol)
            fprintf(stderr, LOGP "audio.volume=%lld out of range 0..%d; using %d\n", vol,
                    APU_MASTER_VOLUME_MAX, got);
        else if (enhance_cfg_source_of("audio.volume") != ENHANCE_SRC_DEFAULT)
            fprintf(stderr, LOGP "audio.volume=%d\n", got);
    }
    /* Whether a present waits for the display (nv2a_host_vsync).
     * "stock" leaves each presenter's own answer: the SDL window and the
     * CAMetalLayer wait, the D3D11 backend does not. RECOMP_PRESENT_VSYNC
     * is the key's env tier and keeps its older 1 and 0. A game or host
     * picks another default with enhance_cfg_set_code_default before
     * xbox_enhance_init (a Deck build on: `if (xbox_host_is_deck())
     * enhance_cfg_set_code_default("present.vsync", "on");`). Named only when not stock, so the stock log
     * stays as it was; the menu changes it live. */
    {
        const char *ev = enhance_cfg_env("present.vsync");
        int vs;
        if (ev && (!strcmp(ev, "1") || !strcmp(ev, "0")))
            vs = ev[0] == '1' ? NV2A_VSYNC_ON : NV2A_VSYNC_OFF;
        else if (ev && strcmp(ev, "stock") && strcmp(ev, "on") && strcmp(ev, "off")) {
            /* Any other value is an older spelling ("yes", "", "00"): it
             * still wins over the file, and each presenter reads it as it
             * always did (nv2a_host_vsync_stock), so stock here. */
            vs = NV2A_VSYNC_STOCK;
            fprintf(stderr, LOGP "present.vsync: RECOMP_PRESENT_VSYNC=\"%s\" read as"
                    " before by each presenter\n", ev);
        } else
            vs = enhance_cfg_choice("present.vsync", s_vsync, NV2A_VSYNC_STOCK);
        nv2a_host_vsync_set(vs);
        if (vs != NV2A_VSYNC_STOCK)
            fprintf(stderr, LOGP "present.vsync=%s\n", s_vsync[vs]);
    }
    /* Who scales the frame to the screen. Under gamescope the compositor
     * should: its filter (Steam's FSR) upscales only a surface smaller than
     * its output, and a window at the screen size leaves it nothing to do.
     * The runtime does not look for gamescope itself; the SteamOS launcher
     * says so through RECOMP_HOST_GAMESCOPE, and auto follows it. */
    surface = enhance_cfg_choice("present.surface", s_surface, 0);
    if (surface == 0) {
        int gs = recomp_env_on(RENV_HOST_GAMESCOPE);
        o.present_surface = gs ? NV2A_PRESENT_SURFACE_INTERNAL : NV2A_PRESENT_SURFACE_WINDOW;
        snprintf(surface_txt, sizeof surface_txt, "%s(auto%s)",
                 gs ? "internal" : "window", gs ? ": gamescope" : "");
    } else {
        o.present_surface = surface == 2 ? NV2A_PRESENT_SURFACE_INTERNAL
                                         : NV2A_PRESENT_SURFACE_WINDOW;
        snprintf(surface_txt, sizeof surface_txt, "%s", s_surface[surface]);
    }

    /* Hor+: "W:H" wider than 4:3 pads the 4:3-shaped and square targets (nv2a_host_pad)
     * and the title's frame sits centred in them; 4:3 is stock. The GPU
     * backends honour it; the CPU rasteriser draws 4:3 (it says so). The
     * HUD keeps its 4:3 layout: there is no option for it. The movie key
     * only matters with a wide aspect, but is read either way so it is
     * never reported unused. */
    aspect = enhance_cfg_string("display.aspect", "4:3");
    if (strcmp(aspect, "4:3") != 0) {
        unsigned aw = 0, ah = 0;
        int end = 0;
        /* the whole value: "16:9x" is a typo, not 16:9 */
        if (sscanf(aspect, "%u:%u%n", &aw, &ah, &end) == 2 && !aspect[end]
                && aw && ah && aw * 3u > ah * 4u) {
            o.aspect_w = aw;
            o.aspect_h = ah;
        } else {
            fprintf(stderr, LOGP "display.aspect=%s is not a W:H ratio wider than"
                    " 4:3; using 4:3\n", aspect);
            aspect = "4:3";
        }
    }
    o.movie_mode = enhance_cfg_choice("display.movie", s_movie, NV2A_MOVIE_BLACK);
    read_hud_keys(hud_txt, sizeof hud_txt);
    /* A TV's overscan: guest px cut from each side edge at present, the
     * top and bottom in proportion (nv2a_present_crop), for a title that
     * left a border its CRT hid. Under hor+ the 4:3 edges sit inside the
     * padded frame, where no source rectangle can cut them: refused. */
    overscan = enhance_cfg_int("display.overscan", 0);
    if (overscan < 0 || overscan > NV2A_OVERSCAN_MAX) {
        long long c = overscan < 0 ? 0 : NV2A_OVERSCAN_MAX;
        fprintf(stderr, LOGP "display.overscan=%lld out of range 0..%u; using %lld\n",
                overscan, NV2A_OVERSCAN_MAX, c);
        overscan = c;
    }
    if (overscan && o.aspect_w) {
        fprintf(stderr, LOGP "display.overscan=%lld ignored with display.aspect=%s:"
                " the 4:3 edges are inside the padded frame; using 0\n", overscan, aspect);
        overscan = 0;
    }
    o.overscan = (unsigned)overscan;
    if (o.overscan)
        snprintf(overscan_txt, sizeof overscan_txt, " display.overscan=%u", o.overscan);
    /* Named only when on, as the overscan: the stock line stays as it was. */
    if (o.snap_2d)
        snprintf(overscan_txt + strlen(overscan_txt), sizeof overscan_txt - strlen(overscan_txt),
                 " render.snap_2d=1");

    /* The pack's kinds a player can turn off; read whether or not a pack
     * is configured, so the keys are never reported unused. */
    if (!enhance_cfg_choice("textures.art", s_onoff, 1))
        o.pack_off |= NV2A_PACK_OFF_ART;
    if (!enhance_cfg_choice("textures.font", s_onoff, 1))
        o.pack_off |= NV2A_PACK_OFF_FONT;
    if (!enhance_cfg_choice("textures.text", s_onoff, 1))
        o.pack_off |= NV2A_PACK_OFF_TEXT;
    if (!enhance_cfg_choice("textures.world", s_onoff, 1))
        o.pack_off |= NV2A_PACK_OFF_WORLD;
    /* Hex tiling of the entries the pack marks (nv2a_hex_tile.h): off is
     * stock, and a pack that marks entries does not turn it on: it is the
     * player's own switch (the user, 2026-11-08). Named in the pack line
     * only when on. */
    o.detile = enhance_cfg_choice("textures.detile", s_onoff, 0);

    nv2a_host_opts_set(&o);
    fprintf(stderr, LOGP "render.scale=%u render.aniso=%u present.filter=%s"
            " present.fullscreen=%d present.pacing=%s present.surface=%s"
            " (display.aspect=%s%s)\n", o.render_scale, o.aniso,
            s_filters[o.present_filter], o.fullscreen, s_pacing[pacing], surface_txt, aspect,
            overscan_txt);
    if (o.aspect_w)
        fprintf(stderr, LOGP "display.aspect=%s display.movie=%s\n", aspect,
                s_movie[o.movie_mode]);
    /* A slang preset or a shader profile in place of the present draw
     * (nv2a_present_chain.h, shader_profile.h). Only the request is stored
     * here: the library loads at the first present that wants it, so a
     * stock start never touches it, nor any profile file. */
    shader_lib = enhance_cfg_string("present.shader_lib", "");
    nv2a_present_chain_set_lib(shader_lib);
    /* A config key only, no env row: it matters only with a shader on,
     * and a preset the name test misses is a config fix, not a debug one.
     * Said only when set, so the stock start line stays as it was. */
    shader_lines = enhance_cfg_choice("present.shader_lines", s_shader_lines,
                                      NV2A_PRESENT_LINES_AUTO);
    nv2a_present_chain_set_lines(shader_lines);
    if (shader_lines != NV2A_PRESENT_LINES_AUTO)
        fprintf(stderr, LOGP "present.shader_lines=%s\n", s_shader_lines[shader_lines]);
    load_shader_params();
    switch (shader_profile_start(root, shader, sizeof shader)) {
    case 1:
        fprintf(stderr, LOGP "present.shader=%s%s%s\n", shader,
                shader_lib && *shader_lib ? " present.shader_lib=" : "",
                shader_lib && *shader_lib ? shader_lib : "");
        break;
    case 2:
        /* Logged only when chosen, as present.shader: the golden check
         * reads "[ENHANCE] present.profile=" for its stock value. */
        shader_profile_start_slug(shader, sizeof shader);
        fprintf(stderr, LOGP "present.profile=%s\n", shader);
        break;
    }
    load_tex_pack(&o);
    load_tex_stock();
    load_glyphs();
    load_ao();
    enhance_input_init();
    /* The toolkit's host actions before the mods register theirs. */
    enhance_actions_init();
    /* The descriptor dump (RECOMP_MODS_DESCRIBE=json, mod.h): every value and
     * binding resolved as a start would, then the JSON and exit, with no
     * mod init, no hook and no hook line. Before any window, audio or guest,
     * which the title opens after this call. */
    if (xbox_mod_describe_wanted()) {
        xbox_mod_init_describe();
        enhance_actions_rebuild();
        exit(xbox_mod_describe_write(recomp_env(RENV_MODS_DESCRIBE_OUT)));
    }
    /* Last: a mod's init reads its keys over every file and the [input]
     * keys already applied (mod.h). */
    xbox_mod_init();
    /* Netplay (enhance_net.h): with a session asked for, the det profile
     * before the memory layout reads it, and the handshake's hook on the
     * path layer. Nothing, not even a line, without one. */
    enhance_net_configure();
    /* The HUD keys only mean something once a mod registered a HUD table,
     * so they are named only then: the stock line stays as it was. */
    /* Only with a wide aspect (a pad): a HUD mod at 4:3 adds no line, so
     * the goldens' startup log is the same with the mod loaded. */
    if (hud_layer_has_mod_table() && hud_layer_pad() > 0)
        fprintf(stderr, LOGP "%s hud_pad=%d\n", hud_txt, hud_layer_pad_hud());
    /* [input.actions] once every action is registered (the key map of
     * rule 2 is the one enhance_input_init applied), then the hook line. */
    enhance_actions_start();
    /* The stats strip (R2) and the toasts. Both layers are armed here, on
     * the init thread, whenever the actions hook is (a feature key is on,
     * rule 6): the overlay.stats action and a mod's toast can then show
     * them later without arming under a running presenter. Stock leaves
     * both the hook and the overlay disarmed, so a golden run has no atlas
     * line; a toast from a mod's init, before this, is its log line only.
     * Armed but hidden, nothing is drawn; the cost is the font bake and
     * two layers' lists. overlay.stats is read once, by the hook's arming
     * (enhance_actions_start). */
    /* overlay.ui_scale (D2) before any arm, so the first bake has it; the
     * menu changes it live after. A line only when it is set,
     * so the stock log stays as it was. */
    {
        double want = enhance_cfg_float("overlay.ui_scale", 1.0);
        float got = nv2a_overlay_set_ui_scale((float)want);
        if (enhance_cfg_source_of("overlay.ui_scale") != ENHANCE_SRC_DEFAULT)
            fprintf(stderr, LOGP "overlay.ui_scale=%g%s\n", got,
                    (float)want != got ? " (clamped to 0.75..2.0)" : "");
    }
    /* overlay.ui_fit before any arm, for the same reason. */
    enhance_display_start();
    {
        int stats = enhance_actions_keyed("overlay.stats");
        fprintf(stderr, LOGP "overlay.stats=%s\n", stats ? "on" : "off");
        if (enhance_actions_armed()
            && nv2a_overlay_arm((1u << NV2A_OVL_STATS) | (1u << NV2A_OVL_TOAST), 1080) == 0
            && stats)
            nv2a_overlay_set_stats(1);
        /* A session's notes (waiting, lost, ended) are toasts. */
        else if (!enhance_actions_armed() && enhance_net_wanted())
            nv2a_overlay_arm(1u << NV2A_OVL_TOAST, 1080);
    }
    /* The menu (menu.enabled) arms its own layer and the actions hook's
     * menu step; off, it logs that and nothing more. */
    enhance_menu_start();
    /* The touch controls after the menu's arm (their glyphs ride its
     * atlas) and before the window loop, which reads their config. */
    enhance_touch_start();
    /* Tilt steering after the touch controls, whose tilt_centre button
     * it shows; also before the window loop, which opens its sensors. */
    enhance_tilt_start();
    /* Wheels and joysticks: their tables, published before the first
     * poll, whose rescan opens the bound devices (input-wheel). */
    enhance_joy_start();
    /* The launch page (prelaunch.show) once the menu and the touch
     * controls are armed: it is the menu, and its rows ask for touch. */
    enhance_prelaunch_start();
    /* After the toast layer's arm, so the warning shows as well as logs. */
    enhance_display_steam_hint();
    /* No enhance_cfg_report_unused() here: the title reads its own keys
     * (game.mode, say) after this, and calls it then. */
    return rc;
}

void xbox_enhance_set_pacing(int mode)
{
    if (mode != XBOX_PACING_SPIN && mode != XBOX_PACING_SLEEP)
        return;
    xbox_PacingSetMode(mode);
    fprintf(stderr, LOGP "present.pacing=%s (live)\n", s_pacing[mode]);
}
