/*
 * enhance_net.h - netplay for a run: online co-op's LAN input lockstep
 * (openspec coop-p1-lockstep in the BLiNX 2 repo; the session engine is
 * src/net/net_session.h).
 *
 * Off unless a session is asked for (RECOMP_NET, or net.mode in the
 * config). Then, from xbox_enhance_init, before the memory layout:
 *   - the det profile is set in code (deterministic, portable_fp,
 *     occ_bool, det_pace=net, run_ahead=0): no DEBUG key is needed;
 *   - the path layer's ready hook is set: at the end of xbox_path_init,
 *     before any guest code, the handshake runs (build, settings, mods),
 *     the host's saves go to the joiner, both move to a scratch disk with
 *     those saves (xbox_path_reinit) and the lockstep is installed at the
 *     pad (usb_gamepad_set_lockstep).
 * A handshake that fails says why (log and toast) and the run goes on
 * alone on the player's own saves, still in the det profile.
 *
 * The game's part: its mods declare XBOX_MOD_LOCKSTEP_SAFE, and a game
 * that answers XInputGetState itself filters its connected mask through
 * usb_gamepad_game_mask. Nothing else.
 */
#ifndef ENHANCE_NET_H
#define ENHANCE_NET_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* From xbox_enhance_init, after the config files are read and before the
 * memory layout. Says nothing when no session is asked for. */
void enhance_net_configure(void);
/* A Windows netplay relaunch's new game: wait (15 s at most) for the game
 * it replaces to end. xbox_enhance_init calls it before the config. */
void enhance_net_wait_parent(void);

/* 1 while a session was asked for this run (the det profile is set). */
int enhance_net_wanted(void);
/* 1 when this run asks for a session (RECOMP_NET, or net.mode with what it
 * needs), as enhance_net_configure will find it, and says nothing.
 * xbox_mod_init asks it before the inits, before enhance_net_configure, to
 * hold off the mods that are not lockstep-safe (openspec net-mods-off). */
int enhance_net_asked(void);

enum { ENET_OFF = 0, ENET_WAITING, ENET_RUNNING, ENET_ENDED, ENET_FROZEN, ENET_FAILED };

/* The Netplay page's status row, and the state behind it (any thread). */
int  enhance_net_state(void);
void enhance_net_status_text(char *out, size_t n);
/* The Netplay page's Start: keep role, address and delay (net.role,
 * net.peer, net.delay; never net.mode) and restart the game into the
 * session, marked RECOMP_NET_RELAUNCH so its end restarts into normal
 * play. Returns only on failure: -1 with why. */
int  enhance_net_start(int join, const char *addr, int delay, char *why, size_t n);
/* Join a host LAN discovery found: as enhance_net_start(1, addr, ...) but
 * net.peer keeps the address the player typed (a remote friend's), as
 * net.role and net.delay are kept. */
int  enhance_net_join_found(const char *addr, int delay, char *why, size_t n);

/* LAN discovery (openspec net-lan-discovery): a host that waits for a
 * player answers probes; the Netplay page lists the hosts that answer.
 * net.discover (default off) turns both on; net.name is the name a host
 * shows (default: the computer's name). */
struct enhance_net_found {
    char name[64];          /* the host's display name */
    char addr[80];          /* "192.0.2.20:47960": what Join is given */
    char why[128];          /* why it cannot be joined, "" when it can */
    uint32_t id;            /* the host's instance: its row keeps the selection */
    int ok;
};
/* The page's list: call at each draw while the Netplay page shows and no
 * session runs. The first call starts browsing (a probe about once a
 * second); returns how many hosts are listed (<= max), -1 when discovery
 * is off or its socket failed (why in out[0].why when max > 0). */
int  enhance_net_browse(struct enhance_net_found *out, int max);
/* The page closed or a session shows: stop browsing (cheap when idle).
 * Any thread. */
void enhance_net_browse_stop(void);
/* net.discover live (the page's toggle) and as read. Any thread. */
void enhance_net_set_discover(int on);
int  enhance_net_discover_on(void);

/* A render-only guest range [lo, hi) the state hash leaves out (the mod
 * API's state_exclude), declared by mod index mod (-1: always
 * counts); it counts only while that mod is on. 0, or -1 (empty, or 8
 * already). Before the session starts. */
int  enhance_net_exclude(uint32_t lo, uint32_t hi, int mod);

/* The render scale a mod turns into guest state (BLiNX 2's detail table)
 * must be read here, not from render.scale: in a session it is the larger
 * of the two players' scales, the same on both, so each player may draw at
 * their own. Outside a session, render.scale. Any thread. */
#define ENHANCE_NET_SIM_SCALE 1
unsigned enhance_net_sim_scale(void);

/* Each player's own aspect (RECOMP_NET_OWN_ASPECT): 1 in a
 * session where display.aspect and the HUD keys are each player's (or under
 * the own_aspect_ab debug key). Then whatever of the aspect reaches guest
 * state (wide-screen culling planes, detail restores) follows
 * enhance_net_sim_aspect: the wider of the two players' aspects, the same
 * on both (W:H; 0:0 is stock 4:3), so the narrower player's game prepares
 * a little more than its picture shows. Outside such a session it is
 * display.aspect as the layer took it. Any thread, once the session has
 * started. */
#define ENHANCE_NET_OWN_ASPECT 1
/* A guest range [lo, hi) that only the player's own aspect or HUD keys
 * fill and no game logic reads (a 2D sprite queue the GPU draws), left out
 * of the state hash in a session where each player keeps their own aspect
 * (the game's RECOMP_NET_OWN_ASPECT) and the two players' aspects or HUD
 * keys differ, whatever mods are on. Shares
 * enhance_net_exclude's eight slots; before the session starts. 0, or -1. */
int  enhance_net_exclude_aspect(uint32_t lo, uint32_t hi);
int  enhance_net_own_aspect(void);
void enhance_net_sim_aspect(unsigned *w, unsigned *h);

/* Why a setting cannot change now, or NULL: while a session runs, every
 * key the handshake compared or decided from (render.scale, the sim and
 * render keys, and with mod_row set any row of a mod: its switch and
 * settings) stays as the session started: one side
 * changing it alone would part the pair. The menu shows the row locked.
 * Any thread. */
const char *enhance_net_locked(const char *key, int mod_row);

/* overlay.net_stats (coop-net-stats): the connection line in the stats
 * corner while a session runs, on by default; the Netplay page's toggle
 * sets it live. Any thread. */
void enhance_net_show_line(int on);
int  enhance_net_line_shown(void);

/* The page's actions: pause or resume this peer, leave the session. */
void enhance_net_pause_toggle(void);
/* The session ended out of step and this peer plays on alone (D5). */
int  enhance_net_desynced(void);
/* Quit the game (the menu's choice after a desync). Any thread. */
void enhance_net_quit(void);
void enhance_net_leave(void);

/* The settings and identity text the handshake compares, built from the
 * run's config, mods and det profile (for the ctest and the log). */
int enhance_net_info(char *out, size_t n);

/* Parse RECOMP_NET: "host[:port]", "join:<addr>[:port]", "off". Pure: 0
 * with *role (-1 off, 0 host, 1 join), the address part and the port
 * (def_port when none), -1 with why. */
int enhance_net_parse(const char *v, int *role, char *addr, size_t an, unsigned *port,
                      unsigned def_port, char *why, size_t wn);

#ifdef __cplusplus
}
#endif

#endif /* ENHANCE_NET_H */
