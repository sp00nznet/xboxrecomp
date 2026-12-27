/*
 * enhance_net.c - see enhance_net.h.
 */
#include "enhance_net.h"
#include "../platform/host_thread.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#if defined(__APPLE__)
#include <ifaddrs.h>
#include <net/if.h>
#endif
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <dirent.h>
#  include <pthread.h>
#  include <unistd.h>
#endif

#include "../apu/apu.h"
#include "../apu/apu_gain.h"
#include "../apu/apu_xaudio2.h"
#include "../kernel/guest_det_device.h"
#include "enhance_cfg.h"
#include "file_browser.h"
#include "mod.h"
#include "net_discover.h"
#include "net_session.h"
#include "net_occ.h"
#include "net_stats.h"
#include "nv2a_backend_common.h"
#include "nv2a_overlay.h"
#include "nv2a_view.h"
#include "pad_script.h"
#include "pb_backend.h"
#include "recomp_env.h"
#include "recomp_cfg.h"
#include "recomp_exit_hook.h"
#include "recomp_relaunch.h"
#include "saves_store.h"
#include "saves_zip.h"
#include "shader_profile.h"
#include "usb_gamepad.h"
#include "xbr_build_id.h"

#define LOGP "[NET] "
/* RECOMP_DEBUG=net_desync_exit's exit code: a desync, told apart from a
 * window closed (0) by a harness that waits on the process. */
#define NET_DESYNC_EXIT_CODE 3

/* kernel.h's side, declared here as the menu's are: the layer takes no
 * kernel header. */
uint32_t xbox_path_title_id(void);
const char *xbox_path_title_name(void);
int xbox_path_save_root(int tdata, char *out, size_t n);
int xbox_path_hdd_root(char *out, size_t n);
void xbox_path_reinit(const char *hdd_dir);
extern void (*g_xbox_path_ready_hook)(void);
const char *xbox_saves_keys_id(void);
uint64_t xbox_XbeContentHash(void);
extern size_t g_xbox_total_ram;
extern ptrdiff_t g_xbox_mem_offset;
uint64_t xbox_GuestStateHashPage(const void *p, uint32_t va);
int xbox_GuestStateHashExclude(uint32_t lo, uint32_t hi);
int xbox_saves_busy(void);
unsigned xbox_saves_gen(void);

#ifndef XBR_TOOLKIT_VERSION
#define XBR_TOOLKIT_VERSION ""
#endif

#define PAGE_SHIFT 16
#define MARKER ".xbr-netplay"
/* Written by the host once the session's saves are on the scratch disk
 * (it names their two roots), removed once they are copied back: a session
 * that ended without the copy leaves it, and the next one zips those saves
 * before it empties the disk. */
#define PENDING ".xbr-netplay-pending"

static struct {
    int want;                   /* a session asked for */
    int role;                   /* NET_HOST, NET_JOIN */
    char peer[256];
    unsigned port, delay, timeout_s;
    int delay_auto;             /* net.delay_auto: each peer sizes its own delay */
    int trace_pace;             /* RECOMP_TRACE=net_pace: a line per poll */
    int pace_legacy;            /* RECOMP_DEBUG=net_pace_legacy: the old pacing, for A/B */
    char dir[FB_PATH_MAX];      /* the scratch root */
    net_session *s;
    int state;                  /* ENET_*: the guest, the receive thread and the menu share it;
                                 * every access is atomic (st_get, st_set) */
    int own;                    /* this peer's port */
    uint8_t latch[2][NET_PAD_BYTES];
    uint32_t desync_at;         /* net_desync_at + 1; 0 none */
    uint32_t guesses0;
    unsigned drawn0;            /* the drawn render scale at the handshake */
    int occ_fixed;              /* the session's fixed visibility rule is on */
    int occ_grid;               /* both count at guest resolution (occ_grid) */
    int frozen_note;
    int desynced;               /* atomic: the session ended out of step (D5) */
    int reported;               /* atomic: the desync report is written (or was skipped) */
    uint32_t polls;
    char why[NET_REASON_MAX + 1];
    char peer_text[96];
    int relaunch;               /* RECOMP_NET_RELAUNCH: back to normal play at the end */
    struct saves_paths real;    /* the player's own save roots, before the scratch disk */
    char real_hdd[FB_PATH_MAX];
    int have_real;
    int end_started;            /* atomic: end_start's once */
    int end_done;               /* atomic: end_work finished the copy (or had none) */
    int exiting;                /* atomic: the process is closing; no relaunch */
    int hold;                   /* atomic: the guest waits at its next poll (D13) */
    int held;                   /* atomic: the guest is waiting there */
} g;

static int st_get(void)
{
    return __atomic_load_n(&g.state, __ATOMIC_ACQUIRE);
}

/* net.own_view for this session (kept apart from g, which configure
 * clears first). */
static int s_own_view;

/* The own view follows the session (coop-p4-fullscreen-view D4): this
 * peer's port while it runs, off once it stops, so a peer playing on alone
 * sees the split screen the game asks to fill. */
static void view_follow(void)
{
    int st;

    if (!s_own_view)
        return;
    /* The session thread and the pad thread both move the state: after the
     * store, a state that moved on is followed again, so the last store
     * matches the last state. */
    do {
        st = st_get();
        nv2a_view_set_local(st == ENET_RUNNING ? g.own : -1);
    } while (st_get() != st);
}

static void st_set(int st)
{
    __atomic_store_n(&g.state, st, __ATOMIC_RELEASE);
    /* The scale is fixed at the handshake: no request from
     * any path while the session runs. */
    nv2a_host_scale_lock(st == ENET_RUNNING || st == ENET_FROZEN);
    view_follow();
}

/* The render-only ranges the mods declared (state_exclude), kept apart
 * from g, which enhance_net_configure clears after the mods' init. */
static uint32_t s_excl_lo[8], s_excl_hi[8];
static int s_excl_mod[8];       /* the declaring mod's index; only an ON mod's range counts;
                                 * EXCL_ASPECT: enhance_net_exclude_aspect's */
static int s_nexcl;

/* Range i counts: its mod is on now (a mod switched off live writes
 * nothing there, and its range must not blind the check). */
#define EXCL_ASPECT (-2)
static int own_aspect_opt(void);

static int excl_on(int i)
{
    if (s_excl_mod[i] == EXCL_ASPECT)
        return own_aspect_opt();
    return s_excl_mod[i] < 0 || xbox_mod_state(s_excl_mod[i]) == XBOX_MOD_ON;
}

static void toast(unsigned ms, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

static void toast(unsigned ms, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    nv2a_overlay_toast_for(ms, "%s", buf);
}

static void sleep_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    usleep(ms * 1000u);
#endif
}

static uint64_t mono_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

/* ── The connection line (coop-net-stats) ──
 *
 * The overlay's presenting thread asks for it at 2 Hz; it reads the
 * session's status (counters under the session's lock, held only for the
 * copy) and never anything the lockstep or the hash reads, so showing it
 * changes no frame. g.s is set before the line is handed to the overlay
 * and the session is never freed while the process runs (exit_hook
 * leaves, never closes). */
static struct net_stats_meter s_meter;      /* the presenting thread's */
static int s_line_on = 1;                   /* atomic: overlay.net_stats */
static int s_line_set;                      /* atomic: handed to the overlay */

/* The session runs at the det profile's 30 polls/s, as net_session's own
 * delay advice assumes. */
#define NET_FRAME_MS 33

static int net_line(char *out, size_t n)
{
    struct net_status st;
    if (!g.s)
        return NET_Q_NONE;
    net_session_status(g.s, &st);
    return net_stats_meter_line(&s_meter, &st, mono_ms(), NET_FRAME_MS, out, n);
}

static void line_apply(void)
{
    int want = __atomic_load_n(&s_line_on, __ATOMIC_ACQUIRE) && g.s
               && __atomic_load_n(&s_line_set, __ATOMIC_ACQUIRE);
    nv2a_overlay_set_net(want ? net_line : NULL);
}

void enhance_net_show_line(int on)
{
    __atomic_store_n(&s_line_on, on ? 1 : 0, __ATOMIC_RELEASE);
    line_apply();
}

int enhance_net_line_shown(void)
{
    return __atomic_load_n(&s_line_on, __ATOMIC_ACQUIRE);
}

/* ── RECOMP_NET ── */

int enhance_net_parse(const char *v, int *role, char *addr, size_t an, unsigned *port,
                      unsigned def_port, char *why, size_t wn)
{
    *role = -1;
    *port = def_port;
    if (an)
        addr[0] = 0;
    if (!v || !*v || !strcmp(v, "off") || !strcmp(v, "0"))
        return 0;
    if (!strncmp(v, "host", 4) && (v[4] == 0 || v[4] == ':')) {
        *role = NET_HOST;
        if (v[4] == ':') {
            char *end;
            unsigned long p = strtoul(v + 5, &end, 10);
            if (!v[5] || *end || p == 0 || p > 65535) {
                snprintf(why, wn, "RECOMP_NET=%s: the port is not 1-65535", v);
                *role = -1;
                return -1;
            }
            *port = (unsigned)p;
        }
        return 0;
    }
    if (!strncmp(v, "join:", 5) && v[5]) {
        *role = NET_JOIN;
        snprintf(addr, an, "%s", v + 5);
        return 0;
    }
    snprintf(why, wn, "RECOMP_NET=%s: want host[:port], join:<address>[:port] or off", v);
    return -1;
}

int enhance_net_wanted(void) { return g.want; }

/* ── The settings and identity the handshake compares ── */

/* Toolkit keys the handshake compares (design D3). The rest of the config
 * is the player's own: present.*, overlay.*, audio, input deadzones (those
 * shape the local pad before it is sent).
 *
 * Sim keys change what the game computes and must always match. Render
 * keys only change the picture in principle, but today they reach guest
 * state (the HUD layer with the aspect, the Hor+ side planes the game's
 * logic culls read), so they must match too; once their guest memory is
 * excluded from the hash (state_exclude) or made canonical, each player
 * may keep their own.
 *
 * render.scale is the first one each player keeps, in a
 * game that says so (RECOMP_NET_OWN_SCALE, BLiNX 2): it reaches guest
 * state only through what a mod computes from it (BLiNX 2's detail table),
 * and occlusion with the session's visible/hidden rule. It goes out as the
 * informational ~render.scale and ~render.scale_drawn lines (net_info_diff
 * skips '~' keys), and a mod that turns the scale into guest state reads
 * enhance_net_sim_scale(), the same on both peers, instead. Another game
 * compares render.scale until its scale readers are audited. */
static const char *const k_sim_keys[] = {
    "input.pad_square_left", "fps.mode", "system.language", NULL
};
static const char *const k_render_keys[] = {
    "display.aspect", "display.hud_aspect", "display.hud_margin", NULL
};

_Static_assert(NET_SCALE_LIMIT == NV2A_HOST_SCALE_LIMIT,
               "net_session's scale bound is the toolkit's");

/* Whether this game lets each player keep their own render.scale. */
static int own_scale(void)
{
    return recomp_env_on(RENV_NET_OWN_SCALE);
}

/* Whether this game keeps the aspect and the HUD keys out of guest state
 * in a session. */
static int own_aspect_opt(void)
{
    return recomp_env_on(RENV_NET_OWN_ASPECT);
}

/* Render keys a game with own_aspect_opt sends as informational lines:
 * each player's own. */
static int player_key(const char *key)
{
    return own_aspect_opt() && (!strcmp(key, "display.aspect") || !strcmp(key, "display.hud_aspect")
                                || !strcmp(key, "display.hud_margin"));
}

/* The session's aspect (enhance_net_sim_aspect): the wider of the two
 * players', set from the handshake before any guest code, or own_aspect_ab's
 * for an A/B outside a session. 0:0: neither (display.aspect then). */
static unsigned s_sim_aw, s_sim_ah;
static int s_own_aspect = -1;       /* -1: own_aspect_ab not read yet */

static void own_aspect_ab(void)
{
    const char *v;
    unsigned w = 0, h = 0;
    char line[64];

    if (__atomic_load_n(&s_own_aspect, __ATOMIC_ACQUIRE) >= 0)
        return;
    v = recomp_env(RENV_OWN_ASPECT_AB);
    snprintf(line, sizeof line, "a=%s\n", v ? v : "");
    if (v && net_info_aspect(line, "a", &w, &h)) {
        s_sim_aw = w;
        s_sim_ah = h;
        fprintf(stderr, LOGP "own_aspect_ab: as in a session that keeps each aspect, at %u:%u\n",
                w, h);
        __atomic_store_n(&s_own_aspect, 1, __ATOMIC_RELEASE);
        return;
    }
    if (v)
        fprintf(stderr, LOGP "own_aspect_ab=%s: want W:H; ignored\n", v);
    /* A session sets it again at its handshake (enhance_net_configure
     * runs first). */
    __atomic_store_n(&s_own_aspect, 0, __ATOMIC_RELEASE);
}

int enhance_net_own_aspect(void)
{
    own_aspect_ab();
    return __atomic_load_n(&s_own_aspect, __ATOMIC_ACQUIRE) == 1;
}

void enhance_net_sim_aspect(unsigned *w, unsigned *h)
{
    const struct nv2a_host_opts *o;

    if (enhance_net_own_aspect()) {
        *w = s_sim_aw;
        *h = s_sim_ah;
        return;
    }
    o = nv2a_host_opts();
    *w = o ? o->aspect_w : 0;
    *h = o ? o->aspect_h : 0;
}

/* The scale the session's guest state follows (enhance_net_sim_scale):
 * the larger of the two players' render.scale, set from the handshake
 * before any guest code, and kept for the rest of the run (a partner who
 * leaves changes nothing the guest has computed). 0: no session yet. */
static unsigned s_sim_scale;

const char *enhance_net_locked(const char *key, int mod_row)
{
    int st = st_get();

    if (!key || (st != ENET_RUNNING && st != ENET_FROZEN))
        return NULL;
    if (mod_row || !strcmp(key, "render.scale"))
        return "Can't change during an online session";
    for (int i = 0; k_sim_keys[i]; i++)
        if (!strcmp(key, k_sim_keys[i]))
            return "Can't change during an online session";
    for (int i = 0; k_render_keys[i]; i++)
        if (!strcmp(key, k_render_keys[i]))
            return "Can't change during an online session";
    return NULL;
}

unsigned enhance_net_sim_scale(void)
{
    unsigned s = __atomic_load_n(&s_sim_scale, __ATOMIC_ACQUIRE);
    return s ? s : nv2a_host_render_scale();
}

static int appendf(char *out, size_t n, size_t *at, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 4, 5)))
#endif
    ;

static int appendf(char *out, size_t n, size_t *at, const char *fmt, ...)
{
    va_list ap;
    int w;
    if (*at >= n)
        return -1;
    va_start(ap, fmt);
    w = vsnprintf(out + *at, n - *at, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= n - *at) {
        *at = n;
        return -1;
    }
    *at += (size_t)w;
    return 0;
}

static const char *host_os(void)
{
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__ANDROID__)
    return "android";
#else
    return "linux";
#endif
}

/* "gpu" for Metal, D3D11 and GLES, "cpu" for the CPU rasteriser (and a
 * D3D11 run that will be demoted to it for want of a window). */
static const char *backend_class(void)
{
    if (pb_backend_is("metal") || pb_backend_is("gles"))
        return "gpu";
    if (pb_backend_is("d3d11") && !recomp_env_on(RENV_HEADLESS))
        return "gpu";
    return "cpu";
}

/* A backend det.pipe splits the walk for (nv2a_pb_exec_pipe_ok): Metal or
 * D3D11, but not a headless dxvk-native D3D11 run, which run_headless
 * demotes to the CPU rasteriser before the first walk (det-pipe-speed D6;
 * native Windows keeps D3D11 headless). */
static int det_pipe_backend(void)
{
    if (pb_backend_is("metal"))
        return 1;
    if (!pb_backend_is("d3d11"))
        return 0;
#ifdef XBOXRECOMP_DXVK_NATIVE
    if (recomp_env_on(RENV_HEADLESS))
        return 0;
#endif
    return 1;
}

int enhance_net_info(char *out, size_t n)
{
    size_t at = 0;
    int nm = xbox_mod_count();

    out[0] = 0;
    appendf(out, n, &at, "proto=%u\n", NET_PROTO_VERSION);
    appendf(out, n, &at, "toolkit=%s\n", XBR_TOOLKIT_COMMIT);
    appendf(out, n, &at, "game=%s\n", XBR_GAME_COMMIT);
    appendf(out, n, &at, "xbe=%016llx\n", (unsigned long long)xbox_XbeContentHash());
    appendf(out, n, &at, "title=%08x\n", (unsigned)xbox_path_title_id());
    appendf(out, n, &at, "ram=%llu\n", (unsigned long long)g_xbox_total_ram);
    appendf(out, n, &at, "det.deterministic=%s\n", recomp_env_on(RENV_DETERMINISTIC) ? "1" : "0");
    {
        const char *v = recomp_env(RENV_PORTABLE_FP);
        appendf(out, n, &at, "det.portable_fp=%s\n", v ? v : "");
        v = recomp_env(RENV_OCC_BOOL);
        appendf(out, n, &at, "det.occ_bool=%s\n", v ? v : "");
        /* A debug rule on one side only parts the pair at its first
         * differing result. */
        v = recomp_env(RENV_OCC_FIXED);
        appendf(out, n, &at, "det.occ_fixed=%s\n", v ? v : "");
        /* Not compared: a pair where both count on the guest grid keeps
         * the GPU's answer at mixed scales, any other the fixed rule. 0
         * when the backend's grid shader did not build (counted whole). */
        appendf(out, n, &at, "~det.occ_grid=%d\n",
                nv2a_occ_grid_advertise(recomp_env(RENV_OCC_GRID), pb_backend_is("gles")));
        /* The pipelined walk as it will run (Metal and D3D11 only): guest
         * state matches the stock walk's except where a backend writes
         * guest memory back, which then lands a grant later, so both
         * players run it or neither (openspec det-pipe D4). With no pipe
         * thread it still runs, on the ack thread (det-pipe-speed D6). */
        appendf(out, n, &at, "det.pipe=%d\n",
                enhance_cfg_bool("det.pipe", 0) && det_pipe_backend());
    }
    for (int i = 0; k_sim_keys[i]; i++)
        appendf(out, n, &at, "sim.%s=%s\n", k_sim_keys[i], enhance_cfg_string(k_sim_keys[i], ""));
    /* A key already under render. is not prefixed twice. */
    for (int i = 0; k_render_keys[i]; i++) {
        if (player_key(k_render_keys[i]))
            continue;
        appendf(out, n, &at, "%s%s=%s\n",
                strncmp(k_render_keys[i], "render.", 7) ? "render." : "", k_render_keys[i],
                enhance_cfg_string(k_render_keys[i], ""));
    }
    if (own_aspect_opt()) {
        /* Each player's own: the aspect as the layer took it
         * (0:0 is stock 4:3), net_info_sim_aspect; the HUD keys shown. The
         * opt-in itself is compared, so a game without it refuses. */
        const struct nv2a_host_opts *o = nv2a_host_opts();
        appendf(out, n, &at, "render.own_aspect=1\n");
        appendf(out, n, &at, "~display.aspect=%u:%u\n", o ? o->aspect_w : 0, o ? o->aspect_h : 0);
        appendf(out, n, &at, "~display.hud_aspect=%s\n", enhance_cfg_string("display.hud_aspect", ""));
        appendf(out, n, &at, "~display.hud_margin=%lld\n", enhance_cfg_int("display.hud_margin", 0));
    }
    /* The CPU rasteriser and the GPU backends do not compute the same
     * guest RAM (write-backs, occlusion): such a pair desyncs (a headless
     * peer against Metal at hash window 124), so it is refused here. */
    appendf(out, n, &at, "render.backend_class=%s\n", backend_class());
    {
        /* The scale as asked (the detail table follows it) and as drawn
         * (the GPU's visibility answers follow that, and a device fit may
         * lower it): net_info_sim_scale, net_info_scales_mixed. */
        unsigned asked = nv2a_host_render_scale_asked() ? nv2a_host_render_scale_asked() : 1u;
        if (own_scale()) {
            appendf(out, n, &at, "~render.scale=%u\n", asked);
            appendf(out, n, &at, "~render.scale_drawn=%u\n", nv2a_host_render_scale());
        } else {
            appendf(out, n, &at, "render.scale=%u\n", asked);
        }
    }
    for (int i = 0, k = 0; i < s_nexcl; i++)
        if (excl_on(i))
            appendf(out, n, &at, "exclude.%d=%08x-%08x\n", k++, (unsigned)s_excl_lo[i],
                    (unsigned)s_excl_hi[i]);
    for (int i = 0; i < nm; i++) {
        const char *name = xbox_mod_name(i);
        const struct xbox_mod_desc *d = xbox_mod_desc_of(i);
        enum xbox_mod_state st = xbox_mod_state(i);
        if (!name)
            continue;
        /* Held off for the session on both sides by the same rule (same
         * build): its switch and settings are the player's normal play, so
         * a difference there must not refuse (net-mods-off). */
        if (xbox_mod_net_off(i)) {
            appendf(out, n, &at, "~mod.%s=off for the session\n", name);
            continue;
        }
        appendf(out, n, &at, "mod.%s=%s%s\n", name, xbox_mod_state_name(st),
                xbox_mod_lockstep_safe(i) ? ",lockstep" : "");
        if (d && d->version_text)
            appendf(out, n, &at, "mod.%s.version=%s\n", name, d->version_text);
        for (uint32_t k = 0; d && k < d->n_settings; k++)
            appendf(out, n, &at, "mod.%s.%s=%.17g\n", name, d->settings[k].name,
                    xbox_mod_setting_value(i, k));
    }
    appendf(out, n, &at, "~os=%s\n", host_os());
    if (at >= n) {
        out[n - 1] = 0;
        return -1;
    }
    return 0;
}

/* An enabled mod that does not keep peers in step: its name, or NULL.
 * Only the game's hidden glue can be one now: xbox_mod_init holds every
 * other such mod off in a session's run (net-mods-off). */
static const char *unsafe_mod(void)
{
    int nm = xbox_mod_count();
    for (int i = 0; i < nm; i++)
        if (xbox_mod_state(i) == XBOX_MOD_ON && !xbox_mod_lockstep_safe(i))
            return xbox_mod_name(i);
    return NULL;
}

/* ── The scratch disk ── */

static void prune_backups(const char *dir, const char *prefix);
static void manifest_base(struct saves_manifest *m);

/* <hdd>/netplay-backups/<prefix>YYYYmmdd-HHMMSS.zip, then the folder's
 * keep-3 for that prefix. 0, or -1 with why. */
static int backup_write(const char *hdd, const char *prefix, const unsigned char *zip,
                        size_t zlen, char *path, size_t pn, char *why, size_t wn)
{
    char dir[FB_PATH_MAX], name[64], stamp[32];
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    snprintf(name, sizeof name, "%s%s.zip", prefix, stamp);
    if (fb_path_join(hdd, "netplay-backups", dir, sizeof dir) != FB_OK || fb_mkdirs(dir) != 0
            || fb_path_join(dir, name, path, pn) != FB_OK
            || fb_write_atomic(path, zip, zlen) != 0) {
        snprintf(why, wn, "the backup could not be written under %s", hdd);
        return -1;
    }
    prune_backups(dir, prefix);
    return 0;
}

/* A host session that ended without its copy back (a lost link, a crash,
 * a refused copy) left PENDING: its saves are zipped into the player's
 * netplay-backups before the disk is emptied, never dropped. 0, or -1
 * with why (the disk is then left as it is). */
static int scratch_keep_pending(const char *dir, char *why, size_t wn)
{
    char pend[FB_PATH_MAX], hdd[FB_PATH_MAX], path[FB_PATH_MAX], err[SZ_ERR_MAX];
    struct saves_paths p;
    struct saves_manifest base;
    unsigned char *zip = NULL;
    char *text = NULL, *b, *c, *e;
    size_t zlen = 0, tl = 0;
    int n;

    if (fb_path_join(dir, PENDING, pend, sizeof pend) != FB_OK || !fb_exists(pend))
        return 0;
    if (!xbox_path_hdd_root(hdd, sizeof hdd)) {
        snprintf(why, wn, "the hard disk folder is not known");
        return -1;
    }
    /* "<tid hex>\n<UDATA root>\n<TDATA root>\n" */
    memset(&p, 0, sizeof p);
    if (fb_read_file(pend, 3 * FB_PATH_MAX, &text, &tl) != FB_OK) {
        snprintf(why, wn, "cannot read %s", pend);
        return -1;
    }
    b = strchr(text, '\n');
    c = b ? strchr(b + 1, '\n') : NULL;
    e = c ? strchr(c + 1, '\n') : NULL;
    if (!e) {
        free(text);
        snprintf(why, wn, "%s is not readable; move the folder aside to go on", pend);
        return -1;
    }
    *b = *c = *e = 0;
    p.tid = (uint32_t)strtoul(text, NULL, 16);
    snprintf(p.root[0], sizeof p.root[0], "%s", b + 1);
    snprintf(p.root[1], sizeof p.root[1], "%s", c + 1);
    free(text);
    manifest_base(&base);
    base.title_id = p.tid;
    n = saves_export(&p, &base, &zip, &zlen, err, sizeof err);
    if (n < 0) {
        snprintf(why, wn, "the last session's saves could not be kept: %s", err);
        return -1;
    }
    if (n > 0) {
        if (backup_write(hdd, "session-", zip, zlen, path, sizeof path, why, wn) != 0) {
            free(zip);
            return -1;
        }
        fprintf(stderr, LOGP "the last session's saves were never copied back; kept in %s\n",
                path);
        toast(8000, "Netplay: the last session's saves were not copied; kept in"
              " netplay-backups");
    }
    free(zip);
    remove(pend);
    return 0;
}

/* Empty dir for a session: made, or emptied when it holds our marker (or
 * nothing). A folder of the player's that is not ours is never touched. */
static int scratch_prepare(const char *dir, char *why, size_t wn)
{
    char marker[FB_PATH_MAX], sub[FB_PATH_MAX];
    if (fb_mkdirs(dir) != 0) {
        snprintf(why, wn, "cannot make %s", dir);
        return -1;
    }
    if (fb_path_join(dir, MARKER, marker, sizeof marker) != FB_OK) {
        snprintf(why, wn, "%s: path too long", dir);
        return -1;
    }
    if (!fb_exists(marker)) {
        /* Not ours: only an empty one may become ours. */
        if (fb_path_join(dir, "hdd", sub, sizeof sub) == FB_OK && fb_exists(sub)) {
            snprintf(why, wn, "%s holds files that are not a netplay session's; set net.dir",
                     dir);
            return -1;
        }
        if (fb_write_atomic(marker, "netplay scratch disk\n", 21) != 0) {
            snprintf(why, wn, "cannot write %s", marker);
            return -1;
        }
    }
    if (scratch_keep_pending(dir, why, wn) != 0)
        return -1;
    if (fb_path_join(dir, "hdd", sub, sizeof sub) == FB_OK && saves_remove_tree(sub) != 0) {
        snprintf(why, wn, "cannot empty %s", sub);
        return -1;
    }
    return 0;
}

/* ── The host's saves ── */

static void manifest_base(struct saves_manifest *m)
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
    snprintf(m->title, sizeof m->title, "%.*s", (int)sizeof m->title - 1, xbox_path_title_name());
    strftime(m->created, sizeof m->created, "%Y-%m-%dT%H:%M:%SZ", &tm);
    snprintf(m->keys, sizeof m->keys, "%s", xbox_saves_keys_id());
    snprintf(m->toolkit, sizeof m->toolkit, "%s", XBR_TOOLKIT_VERSION);
}

static int live_paths(struct saves_paths *p)
{
    memset(p, 0, sizeof *p);
    p->tid = xbox_path_title_id();
    return p->tid && xbox_path_save_root(0, p->root[0], sizeof p->root[0])
        && xbox_path_save_root(1, p->root[1], sizeof p->root[1]);
}

/* The session's saves into the scratch disk's trees (after the reinit). */
static int saves_unpack(const uint8_t *zip, uint32_t len, char *why, size_t wn)
{
    struct sz_archive a;
    struct saves_manifest m;
    struct saves_paths p;
    int trees = 0;
    char err[SZ_ERR_MAX];

    if (!len)
        return 0;
    memset(&a, 0, sizeof a);
    if (sz_read(zip, len, &a, err, sizeof err) != 0
            || saves_zip_check(&a, xbox_path_title_id(), xbox_saves_keys_id(), &m, &trees, err,
                               sizeof err) != 0) {
        snprintf(why, wn, "the host's saves: %s", err);
        sz_archive_free(&a);
        return -1;
    }
    if (saves_zip_keys_differ(&m, xbox_saves_keys_id())) {
        snprintf(why, wn, "the host's saves were made under other console keys");
        sz_archive_free(&a);
        return -1;
    }
    if (!live_paths(&p) || saves_import(&p, &a, trees, NULL, NULL, err, sizeof err) != 0) {
        snprintf(why, wn, "the host's saves could not be written: %s", err);
        sz_archive_free(&a);
        return -1;
    }
    sz_archive_free(&a);
    return 0;
}

/* ── The lockstep at the pad ── */

static uint64_t page_hash(uint32_t page, void *user)
{
    uint32_t va = page << PAGE_SHIFT;
    (void)user;
    return xbox_GuestStateHashPage((const uint8_t *)(uintptr_t)g_xbox_mem_offset + va, va);
}

static uint32_t ls_ports(void)
{
    int st = st_get();
    if (st == ENET_RUNNING || st == ENET_FROZEN)
        return 0x3u;
    return 1u << g.own;
}

static void pace_summary(const char *what, uint32_t poll);

/* A desync ends the session the way a partner who left does
 * (det-apu-wallclock D5): this peer's guest state is whole on
 * its own, only the two no longer agree, so it plays on alone with the
 * partner's port unplugged. It used to stop here for good, holding the det
 * scheduler's token, so both windows froze with no way out but closing
 * them. The session's saves are not copied (end_work), the report stays,
 * and the menu's Netplay page offers to quit. Pad thread only. */
static void leave_desynced(void)
{
    int st = st_get();

    if (st == ENET_ENDED)
        return;
    __atomic_store_n(&g.desynced, 1, __ATOMIC_RELEASE);
    pace_summary("desync, polls", g.polls);
    xbox_GuestDetPaceRate(0);
    xa2_session(0);
    st_set(ENET_ENDED);
    fprintf(stderr, LOGP "out of step: the session is over; playing alone\n");
    fflush(stderr);
}

/* The guest's side of the hold (D13): while the session's saves are read
 * and copied, the guest writes none, so the copy is whole. */
static void guest_wait_hold(void)
{
    if (!__atomic_load_n(&g.hold, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&g.held, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&g.hold, __ATOMIC_ACQUIRE))
        sleep_ms(10);
    __atomic_store_n(&g.held, 0, __ATOMIC_RELEASE);
}

/* "[NETPACE] polls N: <the session's timing>; audio ...": every minute
 * and at the end, on each peer (openspec coop-pacing D1). */
static void pace_summary(const char *what, uint32_t poll)
{
    char line[640];
    struct xa2_stats a;
    unsigned held, expired;

    if (!g.s)
        return;
    net_session_pace_summary(g.s, line, sizeof line);
    xa2_get_stats(&a);
    mcpx_apu_det_seq_counts(&held, &expired);
    fprintf(stderr, "[NETPACE] %s %u: %s; audio underruns %u, starved %llu ms, tails %u,"
            " refused %u, dropped %u, queue max %d ms, ratio %.4f, tempo %.3f, splices %u;"
            " apu seq held %u, expired %u\n",
            what, poll, line, a.underruns, (unsigned long long)(a.starved_frames / 48), a.tails,
            a.refused, a.dropped, a.queued_max / 48, a.ratio, a.tempo, a.splices, held, expired);
}

/* macOS: AWDL (AirDrop, Handoff) takes the Wi-Fi radio off channel for
 * 80-90 ms every second or two, longer than the input delay's slack, so a
 * Mac on Wi-Fi with awdl0 up waits on its partner in a steady rhythm
 * (openspec coop-pacing D6). One line says so; nothing is changed. */
static void awdl_note(void)
{
#if defined(__APPLE__)
    struct ifaddrs *all, *i;
    int up = 0;
    if (getifaddrs(&all) != 0)
        return;
    for (i = all; i; i = i->ifa_next)
        if (i->ifa_name && !strcmp(i->ifa_name, "awdl0") && (i->ifa_flags & IFF_UP)
                && (i->ifa_flags & IFF_RUNNING))
            up = 1;
    freeifaddrs(all);
    if (up)
        fprintf(stderr, LOGP "AirDrop/Handoff Wi-Fi (awdl0) is on: over Wi-Fi it can pause the"
                             " link for ~80 ms every second or two; a cable or AirDrop off"
                             " avoids it\n");
#endif
}

/* After each port-0 poll: the time sync's rate to the det pacer, and a
 * fresh schedule after a wait (coop-pacing D2, D3). Host timing only. */
static void pace_apply(int rc)
{
    struct net_pace_last l;

    if (rc != NET_POLL_OK) {
        xbox_GuestDetPaceRate(0);
        return;
    }
    if (!g.pace_legacy) {
        xbox_GuestDetPaceRate(net_session_pace_rate(g.s));
        if (net_session_last_waited(g.s))
            xbox_GuestDetPaceRebase();
    }
    if (g.trace_pace && net_session_pace_last(g.s, &l)) {
        struct xa2_stats a;
        xa2_get_stats(&a);
        fprintf(stderr, "[NETPACE] g %u t %llu iv %.2f wait %.2f slack %.2f peer %.2f"
                " rate %d d %d aq %d hw %d ar %.4f tails %u starved %llu drop %u tempo %.3f"
                " spl %u\n", l.poll,
                (unsigned long long)mono_ms(), l.interval_us / 1000.0,
                l.wait_us / 1000.0, l.slack_us / 1000.0,
                l.peer_slack_us == INT32_MIN ? -999.0 : l.peer_slack_us / 1000.0, l.rate_ppm,
                l.delay, a.queued, xa2_queue_peak(), a.ratio, a.tails,
                (unsigned long long)a.starved_frames, a.dropped, a.tempo, a.splices);
    }
}

/* The drawn scale moved while the session runs: only the device refit can
 * do that (requests are refused, R1), when the frame grows past the GPU's
 * texture limit. Without the fixed visibility rule the two GPUs may now
 * answer differently; after the first flip, the targets dropped at the old
 * scale are written back into guest memory on Metal and GLES. Neither can
 * be agreed with the partner at a common frame (each side sees its refit
 * at its own time), so the session ends as a desync, saying why. Before
 * the first flip under the fixed rule, nothing of it reaches the guest. */
static void drawn_check(void)
{
    static int said;
    unsigned now = nv2a_host_render_scale();

    if (now == g.drawn0 || said)
        return;
    if ((g.occ_fixed || g.occ_grid) && !nv2a_host_scale_live()) {
        fprintf(stderr, LOGP "drawn render scale %u -> %u before the first frame; the fixed"
                " visibility rule covers it\n", g.drawn0, now);
        g.drawn0 = now;
        return;
    }
    said = 1;
    fprintf(stderr, LOGP "drawn render scale %u -> %u during the session (the frame grew past"
            " this GPU's texture limit)\n", g.drawn0, now);
    net_session_desync(g.s, "this player's render scale was lowered to fit the GPU during the"
                            " session; pick a scale the GPU takes and connect again");
}

static int ls_exchange(int pad, uint8_t report[20], uint32_t poll)
{
    if (pad == 0)
        guest_wait_hold();
    if (pad == 0) {
        uint8_t local[NET_PAD_BYTES], out[2][NET_PAD_BYTES];
        int rc;
        uint32_t guesses = __atomic_load_n(&nv2a_occ_guesses, __ATOMIC_RELAXED);
        memcpy(local, report + 2, NET_PAD_BYTES - 1);
        local[NET_PAD_BYTES - 1] = 1;
        if (g.desync_at && poll + 1 == g.desync_at && g_xbox_total_ram) {
            /* RECOMP_DEBUG=net_desync_at: one byte of this peer's guest RAM,
             * the last one, which no title uses: the detection's test. */
            uint8_t *b = (uint8_t *)(uintptr_t)g_xbox_mem_offset + g_xbox_total_ram - 1;
            *b ^= 0x5A;
            fprintf(stderr, LOGP "net_desync_at: guest RAM's last byte flipped at poll %u\n",
                    poll);
        }
        if (st_get() == ENET_RUNNING)
            drawn_check();
        if (guesses != g.guesses0 && st_get() == ENET_RUNNING) {
            g.guesses0 = guesses;
            net_session_desync(g.s, "an occlusion result was guessed (the GPU did not answer"
                                    " in time)");
        }
        rc = net_session_poll(g.s, poll, local, out);
        g.polls = poll + 1;
        pace_apply(rc);
        /* One line a minute at 30 polls/s: the long sessions' trail (the
         * LAN gate reads it) without a line per window. */
        if (rc == NET_POLL_OK && poll && poll % 1800 == 0) {
            struct net_status st;
            net_session_status(g.s, &st);
            fprintf(stderr, LOGP "poll %u: %u checks in step, round trip %d ms, %u waits"
                    " (%llu ms blocked)\n", poll, st.windows_ok, st.rtt_ms, st.waits,
                    (unsigned long long)st.wait_ms);
            pace_summary("polls", poll);
            fflush(stderr);
        }
        if (rc == NET_POLL_FROZEN) {
            /* The session stays frozen, so every later poll lands here:
             * the pads are this peer's own and an unplugged partner, as
             * net_session_poll gives them once a session ended. The first
             * one waits for the report (the receive thread writes it once
             * the partner's page hashes come, at most 3 s after the
             * freeze): this thread holds the det token, so the guest stays
             * where the window caught it and the page dumps show that
             * state, not one solo play has moved on. 4 s bounds the wait
             * under the scheduler's 10 s token warning. */
            if (!__atomic_load_n(&g.desynced, __ATOMIC_ACQUIRE))
                for (int t = 0; t < 4000 && !__atomic_load_n(&g.reported, __ATOMIC_ACQUIRE);
                     t += 10)
                    sleep_ms(10);
            leave_desynced();
            memcpy(out[g.own], local, NET_PAD_BYTES);
            memset(out[1 - g.own], 0, NET_PAD_BYTES);
        }
        if (rc == NET_POLL_ALONE) {
            int run = ENET_RUNNING;
            if (__atomic_compare_exchange_n(&g.state, &run, ENET_ENDED, 0, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                nv2a_host_scale_lock(0);
            view_follow();
        }
        memcpy(g.latch, out, sizeof g.latch);
    }
    if (pad > 1 || !(ls_ports() & (1u << pad)))
        return 0;
    memcpy(report + 2, g.latch[pad], NET_PAD_BYTES - 1);
    return g.latch[pad][NET_PAD_BYTES - 1] != 0;
}

static const UsbLockstep k_lockstep = { ls_exchange, ls_ports };

/* ── Reports ── */

static void write_inputs(const char *path)
{
    uint32_t polls = 0;
    const uint8_t *log = net_session_inputs(g.s, &polls);
    PadRecorder rec[2];
    char lines[1024];
    FILE *f = fopen(path, "w");

    if (!f)
        return;
    memset(rec, 0, sizeof rec);
    for (int p = 0; p < 2; p++) {
        rec[p].pad = p;
        rec[p].poll = 1;
    }
    fprintf(f, "# pad_record: pad_script steps timed by the title's pad polls"
               " (g<poll>:<buttons>:<hold polls>, sticks lx=<v>, analog depth lt=<v>)\n"
               "# a netplay session's two pads, as both peers' titles got them\n");
    for (uint32_t i = 0; i < polls; i++)
        for (int p = 0; p < 2; p++) {
            uint8_t r[20];
            memset(r, 0, sizeof r);
            r[1] = 20;
            memcpy(r + 2, log + ((size_t)i * 2 + (size_t)p) * NET_PAD_BYTES, NET_PAD_BYTES - 1);
            if (pad_recorder_feed(&rec[p], pad_bits_from_report(r), i, lines, sizeof lines))
                fputs(lines, f);
        }
    if (pad_recorder_end_line(rec, 2, polls, lines, sizeof lines) > 0)
        fputs(lines, f);
    for (int p = 0; p < 2; p++)
        if (pad_recorder_end(&rec[p], polls, lines, sizeof lines))
            fputs(lines, f);
    fclose(f);
}

static void write_report(void)
{
    struct net_desync d;
    char dir[FB_PATH_MAX], sub[FB_PATH_MAX], path[FB_PATH_MAX], name[96];
    FILE *f;
    int differ = 0;

    if (net_session_desync_info(g.s, &d) != 0)
        return;
    snprintf(name, sizeof name, "desync-%016llx-%s", (unsigned long long)net_session_id(g.s),
             g.role == NET_HOST ? "host" : "join");
    if (fb_path_join(g.dir, "reports", sub, sizeof sub) != FB_OK
            || fb_path_join(sub, name, dir, sizeof dir) != FB_OK || fb_mkdirs(dir) != 0
            || fb_path_join(dir, "report.txt", path, sizeof path) != FB_OK
            || !(f = fopen(path, "w"))) {
        fprintf(stderr, LOGP "desync: the report could not be written under %s\n", g.dir);
        return;
    }
    fprintf(f, "netplay desync report (kept on this machine; nothing is sent)\n");
    fprintf(f, "reason: %s\n", d.reason);
    if (d.window != ~0u)
        fprintf(f, "window: %u (polls %u-%u)\n", d.window, d.first_poll, d.last_poll);
    fprintf(f, "role: %s, session %016llx, polls played %u\n",
            g.role == NET_HOST ? "host" : "joiner", (unsigned long long)net_session_id(g.s),
            g.polls);
    if (d.mine && d.theirs) {
        fprintf(f, "\npages that differ (64 KB, guest address: mine theirs):\n");
        for (uint32_t i = 0; i < d.pages; i++)
            if (d.mine[i] != d.theirs[i]) {
                differ++;
                fprintf(f, "  0x%08x %016llx %016llx\n", i << PAGE_SHIFT,
                        (unsigned long long)d.mine[i], (unsigned long long)d.theirs[i]);
            }
        fprintf(f, "%d page(s) differ; page-<address>.bin holds this peer's bytes of each"
                   " (up to 8), to compare with the partner's report\n", differ);
    } else if (d.mine)
        fprintf(f, "\nthe partner's page hashes did not arrive\n");
    {
        static char info[16384];
        enhance_net_info(info, sizeof info);
        fprintf(f, "\n--- this peer ---\n%s\n--- the partner ---\n%s\n", info,
                net_session_peer_info(g.s));
    }
    fprintf(f, "\ninputs.pad holds both pads on the poll clock. To replay the session on\n"
               "one machine: import saves.zip into an empty hard disk, then run with\n"
               "RECOMP_DEBUG=deterministic,portable_fp,occ_bool and\n"
               "RECOMP_PAD_SCRIPT=inputs.pad.\n");
    fclose(f);
    if (fb_path_join(dir, "inputs.pad", path, sizeof path) == FB_OK)
        write_inputs(path);
    {
        char src[FB_PATH_MAX];
        char *data = NULL;
        size_t len = 0;
        if (fb_path_join(g.dir, "saves.zip", src, sizeof src) == FB_OK
                && fb_read_file(src, NET_BLOB_MAX, &data, &len) == FB_OK
                && fb_path_join(dir, "saves.zip", path, sizeof path) == FB_OK)
            fb_write_atomic(path, data, len);
        free(data);
    }
    /* This peer's bytes of each page that differs (up to 8), so the two
     * reports can be compared byte for byte: the hashes name the page, not
     * the variable. The pad thread waits at its first frozen poll until
     * this is written (bounded at 4 s), so the guest has not run past that
     * poll; it may still be a window or so past the one that differed. */
    if (d.mine && d.theirs) {
        int kept = 0;
        for (uint32_t i = 0; i < d.pages && kept < 8; i++) {
            char pn[32];
            if (d.mine[i] == d.theirs[i])
                continue;
            snprintf(pn, sizeof pn, "page-%08x.bin", i << PAGE_SHIFT);
            if (fb_path_join(dir, pn, path, sizeof path) == FB_OK
                    && fb_write_atomic(path, (const char *)(uintptr_t)g_xbox_mem_offset
                                       + ((size_t)i << PAGE_SHIFT), (size_t)1 << PAGE_SHIFT) == 0)
                kept++;
        }
    }
    fprintf(stderr, LOGP "desync report: %s (%d page(s) differ)\n", dir, differ);
    toast(15000, "Netplay: out of step (%s). Report: %s", d.reason, dir);
}

/* ── The session's end ── */

/* The host's own saves, brought up to date from the session's (a clean end
 * only: this side left, or the partner said goodbye). The old saves go to
 * a zip beside the hard disk's save folders first, <hdd>/netplay-backups/,
 * the newest 3 kept. A desync or a lost link never copies: the session's
 * saves stay on the scratch disk, for the report. 0, or -1 with why. */
#define BACKUPS_KEPT 3

static int backup_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)b, *(const char *const *)a);   /* newest first */
}

static void prune_backups(const char *dir, const char *prefix)
{
    /* Names are <prefix>YYYYmmdd-HHMMSS.zip: the order of the names is the
     * order of the times. Each prefix keeps its own three. */
    char *names[64];
    int n = 0;
    size_t pl = strlen(prefix);
#ifdef _WIN32
    char pat[FB_PATH_MAX];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof pat, "%s\\%s*.zip", dir, prefix);
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (n < 64)
                names[n++] = strdup(fd.cFileName);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL)
        if (!strncmp(e->d_name, prefix, pl) && strstr(e->d_name, ".zip") && n < 64)
            names[n++] = strdup(e->d_name);
    if (d)
        closedir(d);
#endif
    qsort(names, (size_t)n, sizeof names[0], backup_cmp);
    for (int i = 0; i < n; i++) {
        char path[FB_PATH_MAX];
        if (i >= BACKUPS_KEPT && names[i] && fb_path_join(dir, names[i], path, sizeof path) == FB_OK)
            remove(path);
        free(names[i]);
    }
}

/* Busy, or touched since *ctx was read: the guest wrote a save. */
static int scratch_busy_cb(void *ctx)
{
    return xbox_saves_busy() || xbox_saves_gen() != *(const unsigned *)ctx;
}

/* The guest stops at its next poll (D13). 1 once it waits there, 0 when
 * it did not come within ms (a load with no pad read): the copy then
 * leans on the busy checks alone. */
static int guest_hold(unsigned ms)
{
    __atomic_store_n(&g.hold, 1, __ATOMIC_RELEASE);
    for (unsigned t = 0; t < ms; t += 10) {
        if (__atomic_load_n(&g.held, __ATOMIC_ACQUIRE))
            return 1;
        sleep_ms(10);
    }
    return __atomic_load_n(&g.held, __ATOMIC_ACQUIRE);
}

static void guest_release(void)
{
    __atomic_store_n(&g.hold, 0, __ATOMIC_RELEASE);
}

/* The session's saves into the player's own, with a backup of those
 * first. The guest is held by the caller. 1 copied, 0 nothing to copy,
 * -1 with why (the player's saves are then as they were). */
static int copy_back(char *why, size_t wn)
{
    struct saves_paths scratch;
    struct saves_manifest base;
    struct sz_archive a;
    struct saves_manifest m;
    unsigned char *zip = NULL;
    size_t zlen = 0;
    char err[SZ_ERR_MAX], path[FB_PATH_MAX], pend[FB_PATH_MAX];
    int trees = 0, n;
    unsigned gen;

    if (!g.have_real || !live_paths(&scratch)) {
        snprintf(why, wn, "the save folders are not known");
        return -1;
    }
    for (int i = 0; i < 50 && xbox_saves_busy(); i++)
        sleep_ms(100);
    if (xbox_saves_busy()) {
        snprintf(why, wn, "the game was still saving");
        return -1;
    }
    gen = xbox_saves_gen();
    manifest_base(&base);
    /* The backup of the player's own saves. */
    n = saves_export(&g.real, &base, &zip, &zlen, err, sizeof err);
    if (n < 0) {
        snprintf(why, wn, "the backup failed: %s", err);
        return -1;
    }
    if (n > 0) {
        if (backup_write(g.real_hdd, "saves-", zip, zlen, path, sizeof path, why, wn) != 0) {
            free(zip);
            return -1;
        }
        fprintf(stderr, LOGP "your saves before the session: %s\n", path);
    }
    free(zip);
    zip = NULL;
    /* The session's saves, into the player's folders. */
    n = saves_export(&scratch, &base, &zip, &zlen, err, sizeof err);
    if (n <= 0) {
        free(zip);
        snprintf(why, wn, n < 0 ? "the session's saves could not be read" :
                 "the session has no saves");
        if (n == 0 && fb_path_join(g.dir, PENDING, pend, sizeof pend) == FB_OK)
            remove(pend);
        return n < 0 ? -1 : 0;
    }
    if (scratch_busy_cb(&gen)) {   /* a torn read: the guest saved under it */
        free(zip);
        snprintf(why, wn, "the game saved while the session's saves were read");
        return -1;
    }
    memset(&a, 0, sizeof a);
    if (sz_read(zip, zlen, &a, err, sizeof err) != 0
            || saves_zip_check(&a, scratch.tid, xbox_saves_keys_id(), &m, &trees, err,
                               sizeof err) != 0
            || saves_import(&g.real, &a, trees, scratch_busy_cb, &gen, err, sizeof err) != 0) {
        sz_archive_free(&a);
        free(zip);
        snprintf(why, wn, "%s", err);
        return -1;
    }
    sz_archive_free(&a);
    free(zip);
    if (fb_path_join(g.dir, PENDING, pend, sizeof pend) == FB_OK)
        remove(pend);
    fprintf(stderr, LOGP "the session's saves copied to your own (%d file(s))\n", n);
    return 1;
}

/* RECOMP_NET_RELAUNCH_PARENT=<token> for a Windows relaunch's new game,
 * or the variable's unset elsewhere (so a stale one is not inherited). */
static void parent_env(char *out, size_t n)
{
    char tok[64];
    if (recomp_relaunch_parent_token(tok, sizeof tok))
        snprintf(out, n, "RECOMP_NET_RELAUNCH_PARENT=%s", tok);
    else
        snprintf(out, n, "RECOMP_NET_RELAUNCH_PARENT");
}

/* RECOMP_STDIO_LOG for the relaunched game: the new game truncates its
 * log at start, while this one (on Windows, a second process) may still
 * be writing; so it gets the other of two names, <log> and
 * <log>.relaunch.log, in turn. Without a log, the variable stays unset. */
#define RELAUNCH_LOG_SUFFIX ".relaunch.log"
static void stdio_log_env(char *out, size_t n)
{
    const char *log = recomp_env(RENV_STDIO_LOG);
    size_t len = log ? strlen(log) : 0, sl = sizeof RELAUNCH_LOG_SUFFIX - 1;
    if (!len) {
        snprintf(out, n, "RECOMP_STDIO_LOG");   /* unset, as it was */
        return;
    }
    if (len > sl && !strcmp(log + len - sl, RELAUNCH_LOG_SUFFIX))
        snprintf(out, n, "RECOMP_STDIO_LOG=%.*s", (int)(len - sl), log);
    else
        snprintf(out, n, "RECOMP_STDIO_LOG=%s" RELAUNCH_LOG_SUFFIX, log);
}

static void exit_hooks_now(void)
{
    recomp_exit_hook_run("netplay relaunch");
}

/* Back to normal play: the same exe without a session (D11). The exit
 * hooks run only once the relaunch can go ahead. */
static void relaunch_normal(void)
{
    char parent[80], log[1100];
    /* No '=' unsets: the session's delay and Find games pick would
     * otherwise outrank config for the rest of this process lineage, and a
     * Saved change to either would not survive the game restarting itself. */
    const char *env[] = { "RECOMP_NET=off", "RECOMP_NET_RELAUNCH", "RECOMP_NET_DELAY",
                          "RECOMP_NET_DISCOVER", parent, log, NULL };
    char why[256];
    parent_env(parent, sizeof parent);
    stdio_log_env(log, sizeof log);
    fprintf(stderr, LOGP "relaunching into normal play\n");
    fflush(stderr);
    if (recomp_relaunch(env, exit_hooks_now, why, sizeof why) != 0) {
        fprintf(stderr, LOGP "relaunch failed: %s; close the game and open it again\n", why);
        toast(15000, "Netplay: could not restart the game (%s); close it and open it again", why);
        guest_release();
    }
}

#define DESYNC_ALONE " Playing on alone; Netplay > Quit the game ends it."

/* Off the receive thread (which must not wait) and the guest's: copy the
 * saves back on a clean end, say how it ended, then go back to normal
 * play when the session came from the page. */
static void end_work(int desync)
{
    char why[256];
    int clean = 0, copied = 0, exiting;
    if (!desync && g.s) {
        struct net_status st;
        net_session_status(g.s, &st);
        clean = st.end_kind == NET_END_LEFT || st.end_kind == NET_END_BYE;
    }
    /* The guest stops writing the scratch disk for the copy, and stays
     * stopped until the relaunch when one follows. A desync copies nothing,
     * so the game plays on alone until its relaunch instead (D5). */
    if ((g.role == NET_HOST && clean) || (g.relaunch && !desync))
        guest_hold(2000);
    if (g.role == NET_HOST) {
        if (clean) {
            copied = copy_back(why, sizeof why);
            if (copied < 0) {
                fprintf(stderr, LOGP "the session's saves were not copied: %s; the next session"
                        " keeps them in netplay-backups\n", why);
                toast(10000, "Netplay: %s. Saves not copied (%s); the next session keeps them in"
                      " netplay-backups", g.why, why);
            } else
                toast(8000, "Netplay: %s. Your saves now hold the session's progress.", g.why);
        } else {
            fprintf(stderr, LOGP "%s: the session's saves are not copied to yours; the next"
                    " session keeps them in netplay-backups\n",
                    desync ? "a desync" : "the link was lost");
            toast(10000, "Netplay: %s. Not saved to your games: the next session keeps them in"
                   " netplay-backups.%s", g.why, desync && !g.relaunch ? DESYNC_ALONE : "");
        }
    } else {
        toast(8000, "Netplay: %s.%s", g.why, desync && !g.relaunch ? DESYNC_ALONE : "");
    }
    fflush(stderr);
    /* Nothing is copied on a desync, so the work is done here: netplay's
     * own exit hook (run below) must not wait for it. */
    __atomic_store_n(&g.end_done, 1, __ATOMIC_RELEASE);
    if (desync && recomp_env_on(RENV_NET_DESYNC_EXIT)) {
        /* RECOMP_DEBUG=net_desync_exit: a harness's run ends here, the
         * report written, with its own exit code. TerminateProcess, as the
         * window's close: the guest threads still run. */
        fprintf(stderr, LOGP "net_desync_exit: exiting (%d)\n", NET_DESYNC_EXIT_CODE);
        recomp_exit_hook_run("netplay desync");
        fflush(stdout);
        fflush(stderr);
        TerminateProcess(GetCurrentProcess(), NET_DESYNC_EXIT_CODE);
    }
    exiting = __atomic_load_n(&g.exiting, __ATOMIC_ACQUIRE);
    if (g.relaunch && !exiting) {
        sleep_ms(desync ? 20000 : 6000);
        if (!__atomic_load_n(&g.exiting, __ATOMIC_ACQUIRE))
            relaunch_normal();
    } else if (!exiting)
        guest_release();
}

#ifdef _WIN32
static DWORD WINAPI end_thread(LPVOID arg)
{
    end_work(arg != NULL);
    return 0;
}
#else
static void *end_thread(void *arg)
{
    xbox_HostThreadStart();   /* not its creator's CPUs (host_thread.h) */
    end_work(arg != NULL);
    return NULL;
}
#endif

static void end_start(int desync)
{
    if (__atomic_exchange_n(&g.end_started, 1, __ATOMIC_ACQ_REL))
        return;
#ifdef _WIN32
    {
        HANDLE h = CreateThread(NULL, 0, end_thread, desync ? (LPVOID)1 : NULL, 0, NULL);
        if (h)
            CloseHandle(h);
    }
#else
    {
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_create(&t, &at, end_thread, desync ? (void *)1 : NULL);
        pthread_attr_destroy(&at);
    }
#endif
}

/* LAN discovery's state (its code is with the handshake, below). */
static int s_disc_on = 1;               /* atomic: net.discover (on by default) */
static char s_disc_name[64];            /* net.name, or the computer's */
static net_disc_responder *s_resp;      /* atomic: the waiting host's responder */

/* ── Events from the session ── */

static void on_event(void *user, int ev, const char *text)
{
    (void)user;
    switch (ev) {
    case NET_EV_LOG:
        fprintf(stderr, LOGP "%s\n", text);
        break;
    case NET_EV_WAITING:
        toast(2000, "Netplay: %s...", text);
        break;
    case NET_EV_LOST:
        fprintf(stderr, LOGP "%s\n", text);
        toast(2000, "Netplay: %s", text);
        break;
    case NET_EV_ENDED:
        pace_summary("end, polls", g.polls);
        xbox_GuestDetPaceRate(0);
        xa2_session(0);
        st_set(ENET_ENDED);
        snprintf(g.why, sizeof g.why, "%s", text);
        fprintf(stderr, LOGP "session over: %s; %s\n", text,
                g.relaunch ? "back to normal play" : "playing alone");
        end_start(0);
        break;
    case NET_EV_DESYNC:
        /* The pad thread may already have played on alone (D5). */
        {
            int run = ENET_RUNNING;
            /* The CAS sets the state: a second store could put FROZEN
             * back over the pad thread's ENDED. */
            if (__atomic_compare_exchange_n(&g.state, &run, ENET_FROZEN, 0, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                nv2a_host_scale_lock(1);
                view_follow();
            }
        }
        snprintf(g.why, sizeof g.why, "%s", text);
        fprintf(stderr, LOGP "desync: %s\n", text);
        write_report();
        __atomic_store_n(&g.reported, 1, __ATOMIC_RELEASE);
        end_start(1);
        break;
    case NET_EV_RESUMED:
        fprintf(stderr, LOGP "%s\n", text);
        break;
    case NET_EV_PEER:
        /* The session has its player: no more answers to LAN probes (the
         * responder itself stops when the handshake returns). s_resp cannot
         * be freed under this load: disc_host_stop runs only once
         * net_session_open returns, and this event comes from the receive
         * thread inside it. On success the handshake still needs datagrams
         * from this same thread; on failure the session joins its receive
         * thread before net_session_open returns. */
        net_disc_responder_quiet(__atomic_load_n(&s_resp, __ATOMIC_ACQUIRE));
        break;
    default:
        break;
    }
    fflush(stderr);
}

static int s_cancel_seen;

/* SIGTERM and SIGINT (a launcher's stop, Ctrl-C): the partner hears at
 * once, not after 20 s. Then whatever handler was there. */
#ifdef _WIN32
static BOOL WINAPI ctrl_bye(DWORD type)
{
    (void)type;
    net_session_bye_now(g.s);
    return FALSE;
}
#else
static struct sigaction s_old_int, s_old_term;

static void signal_bye(int sig)
{
    net_session_bye_now(g.s);
    sigaction(sig, sig == SIGINT ? &s_old_int : &s_old_term, NULL);
    raise(sig);
}
#endif

static void bye_on_signals(void)
{
#ifdef _WIN32
    SetConsoleCtrlHandler(ctrl_bye, TRUE);
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = signal_bye;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &s_old_int);
    sigaction(SIGTERM, &sa, &s_old_term);
#endif
}

/* The window closed (or the title quit): a handshake still waiting stops,
 * a running session tells the partner, and a clean end's copy back
 * finishes before the process goes (bounded: a copy that hangs must not
 * keep a closed window's process alive). */
static void exit_hook(const char *why)
{
    net_session *s = g.s;
    s_cancel_seen = 1;
    __atomic_store_n(&g.exiting, 1, __ATOMIC_RELEASE);
    /* The page's relaunch runs these hooks itself, after its end_work. */
    if (why && !strcmp(why, "netplay relaunch"))
        return;
    /* Leave, never close: the guest thread may be inside a poll, and the
     * process exit frees everything anyway. */
    if (s && st_get() == ENET_RUNNING)
        net_session_leave(s, "the window closed");
    if (__atomic_load_n(&g.end_started, __ATOMIC_ACQUIRE)) {
        for (int t = 0; t < 10000 && !__atomic_load_n(&g.end_done, __ATOMIC_ACQUIRE); t += 20)
            sleep_ms(20);
        if (!__atomic_load_n(&g.end_done, __ATOMIC_ACQUIRE))
            fprintf(stderr, LOGP "closing before the copy back finished; the next session"
                    " keeps the saves in netplay-backups\n");
    }
}

/* ── LAN discovery (openspec net-lan-discovery) ──
 *
 * A host answers probes from net_boot until its partner is pinned
 * (NET_EV_PEER) and stops at the handshake's end; the Netplay page browses
 * while it shows. net.discover is on by default (an exception to
 * opt-in), yet no socket opens in plain play: the responder
 * lives only while a host waits, the browser only while the page shows.
 * Both off with net.discover = false. */

void enhance_net_set_discover(int on)
{
    __atomic_store_n(&s_disc_on, on ? 1 : 0, __ATOMIC_RELEASE);
    if (!on)
        enhance_net_browse_stop();
}

int enhance_net_discover_on(void) { return __atomic_load_n(&s_disc_on, __ATOMIC_ACQUIRE); }

/* This build as a reply says it: the lines the handshake compares first
 * (proto, toolkit, game, xbe, title) and who to show. */
static void disc_info(struct net_disc_info *d, unsigned port)
{
    /* Set once, from the boot thread or the menu's, whichever is first;
     * never 0, which found_id reads as "not a found row". */
    static uint32_t instance;
    uint32_t id = __atomic_load_n(&instance, __ATOMIC_ACQUIRE);
    memset(d, 0, sizeof *d);
    if (!id) {
        uint32_t want = (uint32_t)(mono_ms() * 2654435761u) ^ (uint32_t)(uintptr_t)&instance
                        ^ (uint32_t)time(NULL);
        if (!want)
            want = 1;
        if (__atomic_compare_exchange_n(&instance, &id, want, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            id = want;
    }
    d->instance = id;
    d->proto = (uint8_t)NET_PROTO_VERSION;
    d->open = 1;
    d->slots = 2;
    d->port = (uint16_t)port;
    d->title = xbox_path_title_id();
    d->xbe = xbox_XbeContentHash();
    if (!shader_profile_slug(xbox_path_title_name() ? xbox_path_title_name() : "", d->slug,
                             sizeof d->slug))
        snprintf(d->slug, sizeof d->slug, "%08x", (unsigned)d->title);
    snprintf(d->toolkit, sizeof d->toolkit, "%s", XBR_TOOLKIT_COMMIT);
    snprintf(d->game, sizeof d->game, "%s", XBR_GAME_COMMIT);
    snprintf(d->name, sizeof d->name, "%s", s_disc_name);
}

static void disc_configure(void)
{
    const char *nm;
    enhance_cfg_bind_env("net.discover", RENV_NET_DISCOVER);
    enhance_cfg_bind_env("net.name", RENV_NET_NAME);
    __atomic_store_n(&s_disc_on, enhance_cfg_bool("net.discover", 1), __ATOMIC_RELEASE);
    nm = enhance_cfg_string("net.name", "");
    if (nm && *nm)
        snprintf(s_disc_name, sizeof s_disc_name, "%s", nm);
    else
        net_disc_default_name(s_disc_name, sizeof s_disc_name);
}

static void disc_host_start(void)
{
    struct net_disc_info d;
    char why[160];
    net_disc_responder *r;
    if (g.role != NET_HOST || !enhance_net_discover_on())
        return;
    disc_info(&d, g.port);
    r = net_disc_host_responder(NET_DISC_PORT, &d, why, sizeof why);
    if (!r) {
        /* Joiners can still type the address. */
        fprintf(stderr, LOGP "LAN discovery off: %s\n", why);
        return;
    }
    __atomic_store_n(&s_resp, r, __ATOMIC_RELEASE);
    fprintf(stderr, LOGP "answering LAN discovery on UDP %u as \"%s\"\n", NET_DISC_PORT, d.name);
}

static void disc_host_stop(void)
{
    net_disc_responder *r = __atomic_exchange_n(&s_resp, NULL, __ATOMIC_ACQ_REL);
    net_disc_responder_stop(r);
}

#ifdef _WIN32
static SRWLOCK s_browse_mx = SRWLOCK_INIT;
static void browse_lock(void) { AcquireSRWLockExclusive(&s_browse_mx); }
static void browse_unlock(void) { ReleaseSRWLockExclusive(&s_browse_mx); }
#else
static pthread_mutex_t s_browse_mx = PTHREAD_MUTEX_INITIALIZER;
static void browse_lock(void) { pthread_mutex_lock(&s_browse_mx); }
static void browse_unlock(void) { pthread_mutex_unlock(&s_browse_mx); }
#endif
static net_disc_browser *s_browser;     /* under s_browse_mx */
static int s_browsing;                  /* atomic: s_browser is open (the cheap stop test) */
static char s_browse_err[128];          /* the socket's failure, said once per page visit */

int enhance_net_browse(struct enhance_net_found *out, int max)
{
    struct net_disc_host h[NET_DISC_HOSTS_MAX];
    struct net_disc_info mine;
    int n;

    /* Every -1 says why in out[0], so a previous host's reason never
     * stands in for the search line. */
    if (max > 0)
        out[0].why[0] = '\0';
    if (!enhance_net_discover_on())
        return -1;
    browse_lock();
    if (!s_browser && !s_browse_err[0]) {
        char why[128];
        s_browser = net_disc_browser_open(NET_DISC_PORT, why, sizeof why);
        if (!s_browser) {
            snprintf(s_browse_err, sizeof s_browse_err, "%s", why);
            fprintf(stderr, LOGP "LAN discovery: %s\n", why);
        }
        __atomic_store_n(&s_browsing, 1, __ATOMIC_RELEASE);
    }
    if (!s_browser) {
        if (max > 0)
            snprintf(out[0].why, sizeof out[0].why, "%s", s_browse_err);
        browse_unlock();
        return -1;
    }
    net_disc_browser_tick(s_browser, mono_ms());
    n = net_disc_browser_list(s_browser, h, NET_DISC_HOSTS_MAX);
    browse_unlock();
    disc_info(&mine, 0);
    if (n > max)
        n = max;
    for (int i = 0; i < n; i++) {
        struct enhance_net_found *f = &out[i];
        memset(f, 0, sizeof *f);
        snprintf(f->name, sizeof f->name, "%s", h[i].info.name[0] ? h[i].info.name : "?");
        net_addr_format(&h[i].addr, f->addr, sizeof f->addr);
        f->id = h[i].info.instance;
        f->ok = net_disc_compat(&mine, &h[i].info, f->why, sizeof f->why);
    }
    return n;
}

void enhance_net_browse_stop(void)
{
    if (!__atomic_load_n(&s_browsing, __ATOMIC_ACQUIRE))
        return;
    browse_lock();
    net_disc_browser_close(s_browser);
    s_browser = NULL;
    s_browse_err[0] = 0;
    __atomic_store_n(&s_browsing, 0, __ATOMIC_RELEASE);
    browse_unlock();
}

/* RECOMP_DEBUG=net_browse=<s>: the Netplay page's browse without the page,
 * for live LAN tests from scripts (no menu to drive). From xbox_path_init,
 * so the title and XBE the compat check reads are known; each host is
 * logged once, when it first answers, with the time it took. */
#define NET_FOUND_DBG_MAX 16
static unsigned s_browse_dbg_s;

static void browse_dbg_work(void)
{
    struct enhance_net_found f[NET_FOUND_DBG_MAX];
    uint32_t seen[NET_FOUND_DBG_MAX];
    int nseen = 0;
    uint64_t t0 = mono_ms(), end = t0 + (uint64_t)s_browse_dbg_s * 1000u;
    fprintf(stderr, LOGP "net_browse: browsing for %u s\n", s_browse_dbg_s);
    /* No exit hook in a run without a session: exit ends the detached
     * thread with the process. */
    while (mono_ms() < end) {
        int n = enhance_net_browse(f, NET_FOUND_DBG_MAX);
        if (n < 0) {
            fprintf(stderr, LOGP "net_browse: %s\n", f[0].why[0] ? f[0].why : "discovery off");
            break;
        }
        for (int i = 0; i < n; i++) {
            int k = 0;
            while (k < nseen && seen[k] != f[i].id)
                k++;
            if (k < nseen || nseen == NET_FOUND_DBG_MAX)
                continue;
            seen[nseen++] = f[i].id;
            fprintf(stderr, LOGP "net_browse: found \"%s\" at %s after %llu ms (%s)\n",
                    f[i].name, f[i].addr, (unsigned long long)(mono_ms() - t0),
                    f[i].ok ? "joinable" : f[i].why);
        }
        sleep_ms(100);
    }
    enhance_net_browse_stop();
    fprintf(stderr, LOGP "net_browse: done, %d host(s) found\n", nseen);
}

#ifdef _WIN32
static DWORD WINAPI browse_dbg_thread(LPVOID arg)
{
    (void)arg;
    browse_dbg_work();
    return 0;
}
#else
static void *browse_dbg_thread(void *arg)
{
    xbox_HostThreadStart();   /* not its creator's CPUs (host_thread.h) */
    (void)arg;
    browse_dbg_work();
    return NULL;
}
#endif

static void browse_dbg_boot(void)
{
    int ok;
    g_xbox_path_ready_hook = NULL;     /* once, as net_boot */
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, browse_dbg_thread, NULL, 0, NULL);
    ok = h != NULL;
    if (h)
        CloseHandle(h);
#else
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    ok = pthread_create(&t, &at, browse_dbg_thread, NULL) == 0;
    pthread_attr_destroy(&at);
#endif
    if (!ok)
        fprintf(stderr, LOGP "net_browse: no thread; not browsing\n");
}

/* ── The handshake, at the end of xbox_path_init ── */

/* The handshake's note ("waiting for a player", "joining"): shown 3 s and
 * pushed again every 2.5 s while the handshake waits (net_session_open asks
 * on_cancel every 100 ms), so it goes within 3 s of the session starting
 * instead of staying up for the whole net.timeout. */
#define HS_NOTE_MS   3000u
#define HS_AGAIN_MS  2500u
static char s_hs_note[160];
static uint64_t s_hs_note_t;

static void hs_note(const char *text)
{
    snprintf(s_hs_note, sizeof s_hs_note, "%s", text);
    s_hs_note_t = mono_ms();
    toast(HS_NOTE_MS, "%s", s_hs_note);
}

static int on_cancel(void *user)
{
    uint64_t now = mono_ms();
    (void)user;
    if (s_hs_note[0] && now - s_hs_note_t >= HS_AGAIN_MS) {
        s_hs_note_t = now;
        nv2a_overlay_toast_again_for(HS_NOTE_MS, "%s", s_hs_note);
    }
    return s_cancel_seen;
}

static void net_boot(void)
{
    static char info[16384];
    struct net_config c;
    char why[256], hdd[FB_PATH_MAX], zpath[FB_PATH_MAX];
    unsigned char *zip = NULL;
    size_t zlen = 0;
    const char *unsafe;
    uint32_t got_len = 0;
    const uint8_t *got;
    int scale_mixed = 0;        /* the players' render scales may differ (asked, drawn, fit) */
    int aspect_mixed = 0;       /* their aspects differ as ratios */
    int hud_mixed = 0;          /* aspect_mixed, or their HUD keys differ */
    int mixed;                  /* the fixed visibility rule is for different pictures */

    g_xbox_path_ready_hook = NULL;
    st_set(ENET_WAITING);
    recomp_exit_begin_add(exit_hook);
    if (!g.dir[0]) {
        char root[FB_PATH_MAX];
        if (!xbox_path_hdd_root(root, sizeof root)
                || fb_path_join(root, "netplay", g.dir, sizeof g.dir) != FB_OK) {
            snprintf(g.why, sizeof g.why, "the hard disk folder is not known");
            goto fail;
        }
    }
    {
        char off[256];
        if (xbox_mod_net_off_list(off, sizeof off) > 0)
            toast(8000, "Netplay: switched off for the session: %s (not co-op safe)", off);
    }
    if ((unsafe = unsafe_mod()) != NULL) {
        snprintf(g.why, sizeof g.why, "turn off the %s mod for netplay (it does not keep two"
                 " games in step)", unsafe);
        goto fail;
    }
    if (scratch_prepare(g.dir, why, sizeof why) != 0) {
        snprintf(g.why, sizeof g.why, "%s", why);
        goto fail;
    }
    if (enhance_net_info(info, sizeof info) != 0) {
        snprintf(g.why, sizeof g.why, "the settings list is too long");
        goto fail;
    }
    if (g.role == NET_HOST) {
        struct saves_paths p;
        struct saves_manifest base;
        char err[SZ_ERR_MAX];
        int nfiles;
        manifest_base(&base);
        if (!live_paths(&p)) {
            snprintf(g.why, sizeof g.why, "the save folders are not known");
            goto fail;
        }
        nfiles = saves_export(&p, &base, &zip, &zlen, err, sizeof err);
        if (nfiles < 0) {
            snprintf(g.why, sizeof g.why, "your saves could not be packed: %s", err);
            goto fail;
        }
        if (zlen > NET_BLOB_MAX) {
            snprintf(g.why, sizeof g.why, "your saves are over %u MB", NET_BLOB_MAX >> 20);
            goto fail;
        }
        fprintf(stderr, LOGP "host saves: %d file(s), %zu bytes\n", nfiles, zlen);
    }

    memset(&c, 0, sizeof c);
    c.role = g.role;
    c.port = (uint16_t)g.port;
    c.delay = (int)g.delay;
    c.delay_auto = g.delay_auto;
    c.pace_legacy = g.pace_legacy;
    c.info = info;
    c.saves = zip;
    c.saves_len = (uint32_t)zlen;
    c.handshake_ms = g.timeout_s * 1000u;
    c.window = 30;
    c.pages = (uint32_t)(g_xbox_total_ram >> PAGE_SHIFT);
    c.page_hash = page_hash;
    c.event = on_event;
    c.cancel = on_cancel;
    if (g.role == NET_JOIN
            && net_addr_parse(g.peer, (uint16_t)g.port, &c.peer, why, sizeof why) != 0) {
        snprintf(g.why, sizeof g.why, "%s", why);
        goto fail;
    }
    {
        char note[160];
        if (g.role == NET_HOST)
            snprintf(note, sizeof note, "Netplay: waiting for a player on port %u...", g.port);
        else
            snprintf(note, sizeof note, "Netplay: joining %s...", g.peer);
        hs_note(note);
    }
    disc_host_start();
    fflush(stderr);
    g.s = net_session_open(&c, why, sizeof why);
    disc_host_stop();
    s_hs_note[0] = 0;
    if (!g.s) {
        snprintf(g.why, sizeof g.why, "%s", why);
        goto fail;
    }
    {
        struct net_addr a;
        net_session_peer_addr(g.s, &a);
        net_addr_format(&a, g.peer_text, sizeof g.peer_text);
    }

    /* The session's saves: the host's own pack, or what it sent. Kept
     * beside the disk, for a desync report's replay. */
    got = g.role == NET_HOST ? zip : net_session_saves(g.s, &got_len);
    if (g.role == NET_HOST)
        got_len = (uint32_t)zlen;
    if (fb_path_join(g.dir, "saves.zip", zpath, sizeof zpath) == FB_OK) {
        if (got_len)
            fb_write_atomic(zpath, got, got_len);
        else
            saves_remove_tree(zpath);
    }
    /* The player's own folders, for the copy back at a clean end. */
    g.have_real = live_paths(&g.real) && xbox_path_hdd_root(g.real_hdd, sizeof g.real_hdd);
    if (fb_path_join(g.dir, "hdd", hdd, sizeof hdd) != FB_OK || fb_mkdirs(hdd) != 0) {
        snprintf(g.why, sizeof g.why, "cannot make the scratch disk under %s", g.dir);
        net_session_close(g.s, "the partner's scratch disk failed");
        g.s = NULL;
        goto fail;
    }
    xbox_path_reinit(hdd);
    if (saves_unpack(got, got_len, why, sizeof why) != 0) {
        snprintf(g.why, sizeof g.why, "%s", why);
        net_session_close(g.s, "the save hand-over failed");
        g.s = NULL;
        goto fail;
    }
    if (g.role == NET_HOST) {
        /* From here until the copy back, the session's progress lives only
         * on the scratch disk: PENDING names its roots for the next
         * session's backup should this one end without the copy. */
        struct saves_paths sp;
        char pend[FB_PATH_MAX], text[3 * FB_PATH_MAX + 16];
        int tl;
        if (live_paths(&sp) && fb_path_join(g.dir, PENDING, pend, sizeof pend) == FB_OK) {
            tl = snprintf(text, sizeof text, "%08x\n%s\n%s\n", sp.tid, sp.root[0], sp.root[1]);
            if (tl > 0 && (size_t)tl < sizeof text)
                fb_write_atomic(pend, text, (size_t)tl);
        }
    }
    free(zip);
    g.own = g.role == NET_HOST ? 0 : 1;
    {
        const char *peer = net_session_peer_info(g.s);
        g.drawn0 = nv2a_host_render_scale();
        if (own_scale()) {
            unsigned mine = net_info_uint(info, "~render.scale", NET_SCALE_LIMIT);
            unsigned theirs = net_info_uint(peer, "~render.scale", NET_SCALE_LIMIT);
            unsigned sim = net_info_sim_scale(info, peer);
            scale_mixed = net_info_scales_mixed(info, peer);
            __atomic_store_n(&s_sim_scale, sim, __ATOMIC_RELEASE);
            fprintf(stderr, LOGP "render scale: mine %u (drawn %u), the partner's %u (drawn"
                    " %u); the session's guest state follows %u\n", mine, g.drawn0, theirs,
                    net_info_uint(peer, "~render.scale_drawn", NET_SCALE_LIMIT), sim);
        }
        if (own_aspect_opt()) {
            unsigned w, h, mw = 4, mh = 3, tw = 4, th = 3;
            net_info_sim_aspect(info, peer, &w, &h);
            net_info_aspect(info, "~display.aspect", &mw, &mh);
            net_info_aspect(peer, "~display.aspect", &tw, &th);
            s_sim_aw = w;
            s_sim_ah = h;
            __atomic_store_n(&s_own_aspect, 1, __ATOMIC_RELEASE);
            /* Each side draws what its own frame shows, so the two GPUs may
             * see a flare covered differently: the session's visibility
             * rule as for mixed scales. The HUD layer's output differs when
             * the aspects or the HUD keys do (a missing line: differs). */
            aspect_mixed = net_info_aspects_mixed(info, peer);
            hud_mixed = aspect_mixed || net_info_line_differs(info, peer, "~display.hud_aspect")
                        || net_info_line_differs(info, peer, "~display.hud_margin");
            fprintf(stderr, LOGP "aspect: mine %u:%u, the partner's %u:%u; the session's guest"
                    " state follows %u:%u\n", mw, mh, tw, th, w, h);
        } else {
            /* own_aspect_ab is for runs alone: in a session whose game does
             * not opt in, display.aspect is compared and the guest follows
             * it, never the debug key's aspect. */
            __atomic_store_n(&s_own_aspect, 0, __ATOMIC_RELEASE);
        }
        /* occ_grid on both: a test counts the same guest pixels at every
         * scale (nv2a_occ_grid_fit), so with equal aspects the GPU's answer,
         * under occ_bool, is the same on both and no rule is needed.
         * Different aspects stay on the fixed rule: occ_grid
         * counts the padded width, so the wider picture sees a flare in its
         * pads that the narrower one clips (coop-indep-settings D4). */
        g.occ_grid = net_info_uint(info, "~det.occ_grid", 1) && net_info_uint(peer, "~det.occ_grid", 1);
        mixed = aspect_mixed || scale_mixed;
        g.occ_fixed = net_occ_session_rule(aspect_mixed || (scale_mixed && !g.occ_grid));
        if (scale_mixed && !aspect_mixed && g.occ_grid && !g.occ_fixed)
            fprintf(stderr, LOGP "visibility results: the GPU's, counted at guest resolution"
                    " on both (occ_grid), though the scales differ\n");
        if (g.occ_fixed && mixed)
            fprintf(stderr, LOGP "visibility results: fixed (visible) on both, as the"
                    " two pictures differ (scale, aspect, or a GPU fit)\n");
        else if (g.occ_fixed)
            fprintf(stderr, LOGP "visibility results: fixed by occ_fixed\n");
    }
    g.guesses0 = __atomic_load_n(&nv2a_occ_guesses, __ATOMIC_RELAXED);
    /* An aspect range is left out only when the two HUD layers can differ
     * (the info lines list it whenever the game opts in: compared, static). */
    for (int i = 0; i < s_nexcl; i++)
        if (s_excl_mod[i] == EXCL_ASPECT ? hud_mixed : excl_on(i))
            xbox_GuestStateHashExclude(s_excl_lo[i], s_excl_hi[i]);
    xa2_session(!g.pace_legacy);
    st_set(ENET_RUNNING);
    usb_gamepad_set_lockstep(&k_lockstep);
    __atomic_store_n(&s_line_set, 1, __ATOMIC_RELEASE);
    line_apply();
    bye_on_signals();
    fprintf(stderr, LOGP "playing with %s as %s (port %d), input delay %d, scratch disk %s\n",
            g.peer_text, g.role == NET_HOST ? "host" : "joiner", g.own + 1,
            net_session_delay(g.s), hdd);
    awdl_note();
    /* The one thing a player sees of the mixed scales. */
    mixed = mixed && g.occ_fixed;
    toast(mixed ? 7000 : 4000, "Netplay: connected to %s. You are player %d.%s", g.peer_text,
          g.own + 1, mixed ? " Your pictures differ: flares show through walls." : "");
    fflush(stderr);
    return;

fail:
    free(zip);
    st_set(ENET_FAILED);
    fprintf(stderr, LOGP "no session: %s; playing alone\n", g.why);
    toast(8000, "Netplay: %s. Playing alone.", g.why);
    fflush(stderr);
    /* From the page: the game it relaunched holds the scratch disk's
     * nothing; back to the player's own game. */
    if (g.relaunch) {
        sleep_ms(6000);
        relaunch_normal();
    }
}

/* ── Start ── */

void enhance_net_wait_parent(void)
{
    recomp_relaunch_wait_parent(recomp_env(RENV_NET_RELAUNCH_PARENT), 15000);
}

static void bind_keys(void);
static int asked_role(int quiet, char *addr, size_t an, unsigned *port);

void enhance_net_configure(void)
{
    char addr[256];
    int role = -1;
    unsigned port;
    long long v;

    memset(&g, 0, sizeof g);
    s_own_view = 0;
    net_occ_configure();
    {
        /* RECOMP_DEBUG=own_view=<n>: the view without a session, for tests
         * (the target bands are made from the first one, so armed now). */
        const char *ov = recomp_env(RENV_OWN_VIEW);
        if (ov && *ov && !(pb_backend_is("metal") || pb_backend_is("d3d11"))) {
            fprintf(stderr, "[VIEW] own_view: Metal and D3D11 only\n");
        } else if (ov && *ov) {
            nv2a_host_set_view_band(2u);
            nv2a_view_set_local(atoi(ov));
            fprintf(stderr, "[VIEW] own view forced: view %d (own_view)\n", atoi(ov));
        }
    }
    bind_keys();
    disc_configure();
    __atomic_store_n(&s_line_on, enhance_cfg_bool("overlay.net_stats", 1), __ATOMIC_RELEASE);
    s_browse_dbg_s = 0;
    if ((role = asked_role(0, addr, sizeof addr, &port)) < 0) {
        v = recomp_env_int(RENV_NET_BROWSE_DEBUG, 0);
        if (v > 0) {
            s_browse_dbg_s = v < 3600 ? (unsigned)v : 3600u;
            g_xbox_path_ready_hook = browse_dbg_boot;
        }
        return;
    }
    g.want = 1;
    g.relaunch = recomp_env_on(RENV_NET_RELAUNCH);
    g.role = role;
    g.port = port;
    snprintf(g.peer, sizeof g.peer, "%s", addr);
    v = enhance_cfg_int("net.delay", 2);
    g.delay = v >= 1 && v <= NET_DELAY_MAX ? (unsigned)v : 2;
    g.delay_auto = enhance_cfg_bool("net.delay_auto", 1);
    g.trace_pace = recomp_env_on(RENV_NET_PACE_TRACE);
    g.pace_legacy = recomp_env_on(RENV_NET_PACE_LEGACY);
    if (g.pace_legacy) {
        g.delay_auto = 0;
        fprintf(stderr, LOGP "net_pace_legacy: the pacing before coop-pacing (A/B)\n");
    }
    v = enhance_cfg_int("net.timeout", role == NET_HOST ? 300 : 60);
    g.timeout_s = v >= 0 && v <= 86400 ? (unsigned)v : 60;
    snprintf(g.dir, sizeof g.dir, "%s", enhance_cfg_string("net.dir", ""));
    {
        long long at = recomp_env_int(RENV_NET_DESYNC_AT, -1);
        if (at >= 0 && at < 0xFFFFFFFFll)
            g.desync_at = (uint32_t)at + 1;
    }
    /* The det profile (P0, coop-p0-determinism): every host computes the
     * same guest state from the same pads. Set before the memory layout
     * reads it; the DEBUG rows stay for replays. */
    recomp_env_set(RENV_DETERMINISTIC, "1");
    recomp_env_set(RENV_PORTABLE_FP, "1");
    recomp_env_set(RENV_OCC_BOOL, "1");
    recomp_env_set(RENV_DET_PACE, "net");
    recomp_env_set(RENV_RUN_AHEAD, "0");
    if (enhance_cfg_bool("net.own_view", 0)) {
        /* Render-only (coop-p4-fullscreen-view D3): not in the handshake.
         * Armed now, before the backend makes a target; the view follows
         * the session's state (view_follow). */
        if (pb_backend_is("metal") || pb_backend_is("d3d11")) {
            s_own_view = 1;
            nv2a_host_set_view_band(2u);
            fprintf(stderr, LOGP "own full-screen view on: the window shows this player's"
                                 " view in split screen\n");
        } else {
            fprintf(stderr, LOGP "own full-screen view: Metal and D3D11 only; the split"
                                 " screen stays\n");
        }
    }
    g_xbox_path_ready_hook = net_boot;
    if (role == NET_HOST)
        fprintf(stderr, LOGP "session asked: host on port %u, input delay %u\n", port, g.delay);
    else
        fprintf(stderr, LOGP "session asked: join %s\n", addr);
    fprintf(stderr, LOGP "det profile set: deterministic, portable_fp, occ_bool,"
                         " det_pace=net, run_ahead=0\n");
    {
        /* xbox_mod_init held these off (enhance_net_asked); the toast
         * follows at net_boot, once the overlay shows one. */
        char off[256];
        if (xbox_mod_net_off_list(off, sizeof off) > 0)
            fprintf(stderr, LOGP "switched off for the session: %s (not lockstep-safe; the"
                                 " config is unchanged)\n", off);
    }
    fflush(stderr);
}

/* The net.* keys' env rows (idempotent: enhance_net_asked binds them
 * before enhance_net_configure does). */
static void bind_keys(void)
{
    enhance_cfg_bind_env("net.mode", RENV_NET_MODE);
    enhance_cfg_bind_env("net.own_view", RENV_NET_OWN_VIEW);
    enhance_cfg_bind_env("net.peer", RENV_NET_PEER);
    enhance_cfg_bind_env("net.port", RENV_NET_PORT);
    enhance_cfg_bind_env("net.delay", RENV_NET_DELAY);
    enhance_cfg_bind_env("net.delay_auto", RENV_NET_DELAY_AUTO);
    enhance_cfg_bind_env("net.dir", RENV_NET_DIR);
    enhance_cfg_bind_env("net.timeout", RENV_NET_TIMEOUT);
    enhance_cfg_bind_env("overlay.net_stats", RENV_OVERLAY_NET_STATS);
}

/* The session this run asks for: RECOMP_NET, else net.mode with net.peer.
 * The role (NET_HOST, NET_JOIN), with the address and port, or -1 for
 * none; quiet says nothing about why (enhance_net_asked asks first, and
 * enhance_net_configure says it). */
static int asked_role(int quiet, char *addr, size_t an, unsigned *port)
{
    const char *env = recomp_env(RENV_NET);
    char why[256];
    int role = -1;
    long long v;

    bind_keys();
    v = enhance_cfg_int("net.port", NET_DEFAULT_PORT);
    *port = v >= 1 && v <= 65535 ? (unsigned)v : NET_DEFAULT_PORT;
    if (env && *env) {
        if (enhance_net_parse(env, &role, addr, an, port, *port, why, sizeof why)) {
            if (!quiet)
                fprintf(stderr, LOGP "%s; no session\n", why);
            return -1;
        }
    } else {
        static const char *const modes[] = { "off", "host", "join", NULL };
        int m = enhance_cfg_choice("net.mode", modes, 0);
        role = m == 1 ? NET_HOST : m == 2 ? NET_JOIN : -1;
        snprintf(addr, an, "%s", enhance_cfg_string("net.peer", ""));
    }
    if (role < 0)
        return -1;
    if (role == NET_JOIN && !addr[0]) {
        if (!quiet)
            fprintf(stderr, LOGP "join needs the host's address (net.peer); no session\n");
        return -1;
    }
    {
        const char *occ = recomp_env(RENV_OCC_BOOL);
        if (occ && (*occ == '0' || !strcmp(occ, "off"))) {
            if (!quiet) {
                fprintf(stderr, LOGP "occ_bool=0 keeps exact occlusion counts, which part a Mac"
                                     " and a PC; co-op needs visible/hidden: no session\n");
                nv2a_overlay_toast_for(8000, "Netplay: occ_bool=0 is set; no session");
            }
            return -1;
        }
    }
    return role;
}

int enhance_net_asked(void)
{
    char addr[256];
    unsigned port;
    return asked_role(1, addr, sizeof addr, &port) >= 0;
}

/* ── The page's side ── */

int enhance_net_state(void) { return st_get(); }

void enhance_net_status_text(char *out, size_t n)
{
    struct net_status st;
    switch (st_get()) {
    case ENET_OFF:
        snprintf(out, n, "Off");
        return;
    case ENET_WAITING:
        snprintf(out, n, g.role == NET_HOST ? "Waiting for a player" : "Joining");
        return;
    case ENET_FAILED:
        snprintf(out, n, "No session: %s", g.why);
        return;
    default:
        break;
    }
    if (!g.s) {
        snprintf(out, n, "Over: %s", g.why);
        return;
    }
    net_session_status(g.s, &st);
    if (st_get() == ENET_ENDED && __atomic_load_n(&g.desynced, __ATOMIC_ACQUIRE))
        snprintf(out, n, "Out of step, playing alone: %s", g.why);
    else if (st_get() == ENET_ENDED)
        snprintf(out, n, "Over: %s", g.why);
    else if (st_get() == ENET_FROZEN)
        snprintf(out, n, "Out of step: %s", g.why);
    else
        snprintf(out, n, "%s with %s, player %d, delay %d, ping %d ms, %u checks in step%s",
                 g.role == NET_HOST ? "Hosting" : "Joined", g.peer_text, g.own + 1, st.delay,
                 st.rtt_ms, st.windows_ok,
                 st.paused ? ", paused" : st.peer_paused ? ", partner paused" : "");
}

int enhance_net_desynced(void)
{
    return __atomic_load_n(&g.desynced, __ATOMIC_ACQUIRE);
}

void enhance_net_quit(void)
{
    /* The window closes as its close button does, on its own thread; with
     * no window (or a refused post) the run ends from here. */
    if (recomp_quit_post("netplay quit"))
        return;
    recomp_exit_hook_run("netplay quit");
    fflush(stdout);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 0);
}

void enhance_net_pause_toggle(void)
{
    struct net_status st;
    if (!g.s || st_get() != ENET_RUNNING)
        return;
    net_session_status(g.s, &st);
    net_session_pause(g.s, !st.paused);
}

void enhance_net_leave(void)
{
    if (g.s && st_get() == ENET_RUNNING)
        net_session_leave(g.s, "left from the Netplay page");
}

int enhance_net_exclude(uint32_t lo, uint32_t hi, int mod)
{
    if (hi <= lo || s_nexcl == 8)
        return -1;
    s_excl_lo[s_nexcl] = lo;
    s_excl_hi[s_nexcl] = hi;
    s_excl_mod[s_nexcl] = mod;
    s_nexcl++;
    return 0;
}

int enhance_net_exclude_aspect(uint32_t lo, uint32_t hi)
{
    return enhance_net_exclude(lo, hi, EXCL_ASPECT);
}

/* save_peer 0: a discovered host's address is not the one the player
 * typed, so net.peer is left as it was. */
static int net_start(int join, const char *addr, int delay, int save_peer, char *why, size_t n)
{
    static const char *const keys[] = { "net.role", "net.delay", "net.discover", "net.peer" };
    char q_role[16], q_peer[300], q_delay[16], env_net[300], env_delay[32];
    const char *disc = enhance_net_discover_on() ? "true" : "false";
    const char *vals[4] = { q_role, q_delay, disc, q_peer };
    char parent[80], log[1100];
    /* The page's discovery toggle is an unsaved menu change until Save,
     * and the relaunched host reads net.discover afresh: without it here
     * a host the player made findable would answer no probes. */
    const char *env_disc =
        enhance_net_discover_on() ? "RECOMP_NET_DISCOVER=1" : "RECOMP_NET_DISCOVER=0";
    const char *env[7] = { env_net, env_delay, env_disc, "RECOMP_NET_RELAUNCH=1", parent, log, NULL };
    const char *path = enhance_cfg_user_path();
    unsigned port = (unsigned)enhance_cfg_int("net.port", NET_DEFAULT_PORT);
    char err[512];

    if (st_get() == ENET_RUNNING || st_get() == ENET_WAITING) {
        snprintf(why, n, "a session is running; leave it first");
        return -1;
    }
    /* The relaunch ends this process: a save being written now would be
     * torn, as the Saves page refuses then too. */
    if (xbox_saves_busy()) {
        snprintf(why, n, "saving, try again");
        return -1;
    }
    if (join && (!addr || !*addr)) {
        snprintf(why, n, "type the host's address first");
        return -1;
    }
    if (delay < 1 || delay > NET_DELAY_MAX)
        delay = 2;
    if (port < 1 || port > 65535)
        port = NET_DEFAULT_PORT;
    recomp_cfg_quote(join ? "join" : "host", q_role, sizeof q_role);
    recomp_cfg_quote(addr ? addr : "", q_peer, sizeof q_peer);
    snprintf(q_delay, sizeof q_delay, "%d", delay);
    /* The page's picks, kept for next time; never net.mode, which would
     * start a session at every launch. */
    if (path && enhance_cfg_patch(path, keys, vals, save_peer ? 4 : 3, err, sizeof err) != 0)
        fprintf(stderr, LOGP "keeping the Netplay page's settings failed: %s\n", err);
    if (join)
        snprintf(env_net, sizeof env_net, "RECOMP_NET=join:%s", addr);
    else
        snprintf(env_net, sizeof env_net, "RECOMP_NET=host:%u", port);
    /* The delay through the environment too: a RECOMP_NET_DELAY the
     * player set would otherwise win over the page's. */
    snprintf(env_delay, sizeof env_delay, "RECOMP_NET_DELAY=%d", delay);
    parent_env(parent, sizeof parent);
    stdio_log_env(log, sizeof log);
    fprintf(stderr, LOGP "relaunching into a session: %s\n", env_net + 11);
    fflush(stderr);
    if (recomp_relaunch(env, exit_hooks_now, why, n) != 0) {
        fprintf(stderr, LOGP "relaunch failed: %s\n", why);
        return -1;
    }
    return 0;
}

int enhance_net_start(int join, const char *addr, int delay, char *why, size_t n)
{
    return net_start(join, addr, delay, 1, why, n);
}

int enhance_net_join_found(const char *addr, int delay, char *why, size_t n)
{
    return net_start(1, addr, delay, 0, why, n);
}
