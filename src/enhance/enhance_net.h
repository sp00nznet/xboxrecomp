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

enum { ENET_OFF = 0, ENET_WAITING, ENET_RUNNING, ENET_ENDED, ENET_FROZEN, ENET_FAILED };

/* The Netplay page's status row, and the state behind it (any thread). */
int  enhance_net_state(void);
void enhance_net_status_text(char *out, size_t n);
/* The Netplay page's Start: keep role, address and delay (net.role,
 * net.peer, net.delay; never net.mode) and restart the game into the
 * session, marked RECOMP_NET_RELAUNCH so its end restarts into normal
 * play. Returns only on failure: -1 with why. */
int  enhance_net_start(int join, const char *addr, int delay, char *why, size_t n);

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
