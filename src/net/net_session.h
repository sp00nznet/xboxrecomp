/*
 * net_session.h - one netplay session: two peers in input lockstep
 * (online co-op, openspec coop-p1-lockstep D3-D10).
 *
 * The host listens, the joiner sends HELLO to its address. Both then
 * exchange an info text (build identity and the settings that feed the
 * simulation, "key=value" lines) and refuse on the first line that
 * differs; the host sends its save pack; START boots both. From then on
 * net_session_poll is called once per port-0 poll of the title: the
 * local state goes out for poll g + D, the call returns the two states
 * for poll g, blocking until the partner's is in. Every `window` polls
 * both compare a hash of guest RAM; a mismatch freezes both.
 *
 * No globals: the ctest runs two sessions in one process over loopback.
 * Each session has a receive thread that answers the partner, resends what
 * it lacks and keeps the disconnect clock while the title blocks.
 *
 * Threads: open and close on one thread; poll, desync, pause and status
 * from the title's polling thread (or any one thread); the event callback
 * runs on that thread or on the receive thread, never under the session's
 * lock, and must not call back into the session except for the getters
 * marked "any thread".
 */
#ifndef XBOX_NET_SESSION_H
#define XBOX_NET_SESSION_H

#include <stddef.h>
#include <stdint.h>

#include "net_proto.h"
#include "net_sock.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { NET_HOST = 0, NET_JOIN = 1 };

#define NET_DEFAULT_PORT  47960
#define NET_DELAY_MAX     8
#define NET_WINDOWS_KEPT  16

enum net_event {
    NET_EV_LOG = 0,         /* a line for the log */
    NET_EV_WAITING,         /* the poll waits for the partner (text: why) */
    NET_EV_LOST,            /* no packet for lost_note_ms; repeats every 2 s */
    NET_EV_ENDED,           /* the session is over: playing alone (text: why) */
    NET_EV_DESYNC,          /* frozen; net_session_desync_info has the data */
    NET_EV_RESUMED,         /* a poll that waited past wait_note_ms moved on */
    NET_EV_PEER             /* host: a joiner is pinned, the handshake goes on
                             * with it (text: its address); LAN discovery
                             * stops answering (net_discover.h) */
};

struct net_config {
    int role;                   /* NET_HOST or NET_JOIN */
    uint16_t port;              /* host: the port to listen on; join: 0 (any) */
    struct net_addr peer;       /* join: the host */
    int delay;                  /* host: D in polls, 1..NET_DELAY_MAX; with
                                 * delay_auto the floor of each peer's own */
    int delay_auto;             /* host: each peer sizes its own inputs' delay
                                 * from the link (coop-pacing D4); sent with D */
    int pace_legacy;            /* A/B: no early resends (coop-pacing D5 off) */
    /* Identity and settings, "key=value" lines. Lines starting with '~'
     * are shown, never compared (a host name). */
    const char *info;
    const uint8_t *saves;       /* host: the save pack (NULL: none) */
    uint32_t saves_len;
    uint32_t handshake_ms;      /* 0: wait for a partner until cancelled */
    uint32_t wait_note_ms;      /* 250 */
    uint32_t lost_note_ms;      /* 5000 */
    uint32_t lost_end_ms;       /* 20000 */
    uint32_t window;            /* polls per hash window (30); 0: no hash */
    uint32_t pages;             /* pages hashed, spread over the window */
    uint64_t (*page_hash)(uint32_t page, void *user);
    void (*event)(void *user, int ev, const char *text);
    int (*cancel)(void *user);  /* non-zero ends the handshake (the window closed) */
    void *user;
};

typedef struct net_session net_session;

/* Opens the socket and runs the handshake to START. NULL with why: a
 * refusal names the first differing setting, from the joiner's side
 * ("render.scale: host 2, you 1"). */
net_session *net_session_open(const struct net_config *c, char *why, size_t n);
/* Sends BYE (why shown to the partner) and frees everything. */
void net_session_close(net_session *s, const char *why);
/* End a running session from this side (any thread): the partner gets a
 * BYE saying why, the next poll plays alone, NET_EV_ENDED fires ("you
 * left"). The session
 * stays allocated (a poll may be in flight); close it at exit. */
void net_session_leave(net_session *s, const char *why);
/* For a signal handler (SIGTERM, SIGINT): send the BYE built when the
 * session started ("the game was closed"), so the partner ends at once
 * instead of after lost_end_ms. Async-signal-safe; changes no state. */
void net_session_bye_now(net_session *s);

int net_session_role(const net_session *s);       /* any thread */
/* Any thread: the live delay of this peer's own inputs. With delay_auto it
 * moves during play and differs per peer (each sizes its own), so it is
 * host timing: never for anything that reaches guest state. */
int net_session_delay(const net_session *s);
/* Any thread: the host's net.delay, the same on both peers once the session
 * runs (HELLO_ACK) and constant for the session. A lag that reaches guest
 * state (a fixed-lag feed of one peer's results) counts from this. */
int net_session_delay_floor(const net_session *s);
uint64_t net_session_id(const net_session *s);    /* any thread */
/* Tests only: with on set, the OS random source "fails" (a host answers
 * no HELLO, a joiner's open fails), as it would with no CSPRNG. */
void net_session_test_random_fail(int on);
/* The partner's info text and address (any thread). */
const char *net_session_peer_info(const net_session *s);
void net_session_peer_addr(const net_session *s, struct net_addr *out);
/* Joiner: the host's save pack, NULL when it sent none. */
const uint8_t *net_session_saves(const net_session *s, uint32_t *len);

enum { NET_POLL_OK = 0, NET_POLL_ALONE, NET_POLL_FROZEN };

/* Poll g of the title: local is this peer's pad (NET_PAD_BYTES), out gets
 * the two ports' states, the host's in out[0], the joiner's in out[1].
 * The first call for a g hashes its slice of the pages and sends; a second
 * call for the same g returns the same states. ALONE: the session ended,
 * out[role] is local, the partner's port is all zero (unplugged). FROZEN:
 * a desync; the title must not go on. */
int net_session_poll(net_session *s, uint32_t g, const uint8_t *local,
                     uint8_t out[2][NET_PAD_BYTES]);
/* A local desync event (an occlusion result guessed): freeze both. */
void net_session_desync(net_session *s, const char *reason);
/* Stop at the next poll until resumed; the partner waits with a note. */
void net_session_pause(net_session *s, int on);

/* How a session ended: a clean end (this side left, or the partner's BYE)
 * may keep its saves (enhance_net.c copies the host's back); a lost link
 * may not, nor may a desync (FROZEN, not ENDED). */
enum { NET_END_NONE = 0, NET_END_LEFT, NET_END_BYE, NET_END_LOST };
enum { NET_S_HANDSHAKE = 0, NET_S_RUNNING, NET_S_ENDED, NET_S_FROZEN, NET_S_FAILED };

struct net_status {
    int state;                  /* NET_S_* */
    int role, delay;
    uint32_t poll;              /* the last poll returned */
    uint32_t windows_ok;        /* hash windows that matched */
    int rtt_ms;                 /* -1 unknown */
    int peer_paused, paused;
    uint32_t waits;             /* polls that waited past wait_note_ms */
    uint64_t wait_ms;           /* time blocked in polls, all told */
    uint32_t quiet_ms;          /* since the partner's last datagram */
    uint64_t wait_now_ms;       /* the poll in flight's wait so far (not yet in wait_ms) */
    char why[NET_REASON_MAX + 1];   /* ENDED, FROZEN, FAILED */
    int end_kind;               /* NET_END_*: how an ENDED session ended */
    /* Pacing (coop-pacing): delay above is the live one of this peer's
     * own inputs; delay_floor the host's setting. */
    int delay_floor, delay_auto, peer_delay;
    int slack_us, peer_slack_us;    /* trimmed means; INT32_MIN unknown */
    int rate_ppm;               /* the det pacer's rate: + slower */
};
void net_session_status(net_session *s, struct net_status *out);   /* any thread */

struct net_desync {
    uint32_t window;            /* the first differing window; ~0u for none */
    uint32_t first_poll, last_poll;
    char reason[NET_REASON_MAX + 1];
    uint32_t pages;
    const uint64_t *mine;       /* pages hashes, or NULL */
    const uint64_t *theirs;     /* NULL when the partner's did not arrive */
};
/* After NET_EV_DESYNC: pointers stay valid until close. 0, or -1 when not
 * frozen. */
int net_session_desync_info(net_session *s, struct net_desync *out);

/* Every poll's two states so far, in poll order from 0 (2 x NET_PAD_BYTES
 * each); for the report's replay. Valid until the next poll. */
const uint8_t *net_session_inputs(net_session *s, uint32_t *polls);

/* The det pacer's rate the time sync asks for, in ppm of the vblank
 * period (positive: slower), from the last poll (any thread). */
int net_session_pace_rate(const net_session *s);
/* Whether the poll that last returned waited for the partner (the pacer's
 * schedule restarts after one: coop-pacing D2). Poll thread. */
int net_session_last_waited(const net_session *s);

/* The pacing summary: "interval p50 ...; waits ...; slack ... (spread
 * ...), partner ...; delay d (lo-hi); rate +x%". Any thread (takes the
 * session lock): the poll thread's minute lines, and the receive or menu
 * thread's at NET_EV_ENDED. */
int net_session_pace_summary(net_session *s, char *out, size_t n);
/* One per-poll trace line's numbers for the last poll (poll thread):
 * interval, wait and slack in us. 0 when there is none yet. */
struct net_pace_last {
    uint32_t poll;
    int32_t interval_us, wait_us, slack_us, peer_slack_us;
    int rate_ppm, delay;
};
int net_session_pace_last(net_session *s, struct net_pace_last *out);

/* For the ctest: drop this share (0-100) of the datagrams this session
 * would send; 100 is a cable pulled out (no BYE). */
void net_session_test_loss(net_session *s, int pct);

/* The input delay the spike's rule gives for a round trip at a frame of
 * frame_ms: ceil((rtt/2 + jitter) / frame) + 1, at least 1. */
int net_delay_for_rtt(int rtt_ms, int jitter_ms, int frame_ms);

/* The largest render scale an info text may say: the toolkit's
 * NV2A_HOST_SCALE_LIMIT (enhance_net.c checks they agree). */
#define NET_SCALE_LIMIT     65535u
/* The top of the scale a session's guest state follows: a peer saying
 * more cannot make both keep top detail everywhere (a slowdown, not a
 * desync, but one player's choice). */
#define NET_SIM_SCALE_MAX   8u

/* The decimal value of the line "key=<n>" in an info text, 0 when the
 * text has no such line or the value is not 1..max. Pure. */
unsigned net_info_uint(const char *info, const char *key, unsigned max);
/* The render scale a session's guest state follows: the larger
 * of the two info texts' ~render.scale, at most NET_SIM_SCALE_MAX, 1 when
 * neither has one. Both peers get the same answer from the same pair of
 * texts. Pure. */
unsigned net_info_sim_scale(const char *a, const char *b);
/* Whether the two players' GPUs may answer visibility tests differently,
 * so the session fixes every result: the asked scales
 * (~render.scale) differ, the drawn ones (~render.scale_drawn) differ, or
 * either side draws below what it asked (a device fit, which may fit again
 * later). A text missing either line counts as mixed: the safe answer.
 * Symmetric and pure, so both peers decide the same. */
int net_info_scales_mixed(const char *a, const char *b);

/* A line "key=W:H" (an aspect): 1 with *w, *h, or 0 when the
 * text has none or the value is not two decimals 1..65535 (0:0, the stock
 * 4:3 with no padding, reads as 4:3). Pure. */
int net_info_aspect(const char *info, const char *key, unsigned *w, unsigned *h);
/* The aspect a session's guest state follows: the wider of
 * the two info texts' ~display.aspect (a tie: the smaller numbers, so the
 * answer is symmetric), 4:3 when neither has one, at most
 * NET_SIM_ASPECT_MAX_W:H (21:9). Pure. */
#define NET_SIM_ASPECT_MAX_W 21u
#define NET_SIM_ASPECT_MAX_H 9u
void net_info_sim_aspect(const char *a, const char *b, unsigned *w, unsigned *h);
/* Whether the line key differs between the two texts as text (a line
 * only one has, or neither, counts as different: the safe answer). Pure,
 * symmetric. */
int net_info_line_differs(const char *a, const char *b, const char *key);
/* Whether the two texts' ~display.aspect lines differ as ratios (a missing
 * or junk line counts as different, the safe answer). Pure, symmetric. */
int net_info_aspects_mixed(const char *a, const char *b);

/* The first line of a that b lacks or holds with another value, as
 * "key: <a's value>, <b's>"; 0 when every compared line agrees. Pure. */
int net_info_diff(const char *a, const char *b, const char *a_name, const char *b_name,
                  char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_NET_SESSION_H */
