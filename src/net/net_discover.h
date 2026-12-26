/*
 * net_discover.h - netplay's LAN host discovery (openspec net-lan-discovery,
 * in the BLiNX 2 repo).
 *
 * A host waiting for a player runs a responder on NET_DISC_PORT: it answers
 * each probe with a small reply naming the game, the build the session's
 * handshake compares, the host's display name and its session port. The
 * Netplay page runs a browser while it is open: it broadcasts a probe about
 * once a second (255.255.255.255, each interface's directed broadcast, and
 * loopback) and lists the hosts that answered, each dropped a few seconds
 * after its last reply.
 *
 * IPv4 only: broadcast has no IPv6 form, and link-local multicast would need
 * a group joined on every interface for one LAN game. Its own port and magic,
 * apart from the session's socket: the lockstep's receive path never sees a
 * probe, and a host on another net.port is still found.
 *
 * A probe never changes a host's state. Malformed datagrams and probes
 * from outside the LAN are dropped; replies are rate-limited (per source
 * and overall), and a probe must be
 * padded to NET_DISC_PROBE_BYTES so a reply is never much larger than what
 * asked for it.
 *
 * Wire: little-endian, as net_proto.h. The encoders and decoders are pure
 * (no sockets); a later version only appends fields, so a decoder reads the
 * fields it knows from any version >= 1 and ignores the rest.
 */
#ifndef XBOX_NET_DISCOVER_H
#define XBOX_NET_DISCOVER_H

#include <stddef.h>
#include <stdint.h>

#include "net_sock.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NET_DISC_PORT        47961        /* the session's default + 1 */
#define NET_DISC_MAGIC       0x44524258u  /* "XBRD" as the first four bytes */
#define NET_DISC_VERSION     1u
#define NET_DISC_PROBE_BYTES 64           /* a probe's size, padded with zeros */
#define NET_DISC_REPLY_MAX   256          /* the largest reply */
#define NET_DISC_PROBE_MS    1000u        /* the browser probes this often */
#define NET_DISC_EXPIRE_MS   3500u        /* a host not heard from this long goes */
#define NET_DISC_HOSTS_MAX   16

enum { NET_DISC_T_PROBE = 1, NET_DISC_T_REPLY = 2 };

/* A host's reply: who it is and what a joiner must match. The strings are
 * NUL-terminated; a decoded one has its control bytes replaced by '?'. */
struct net_disc_info {
    uint32_t instance;      /* random per responder: one host reached two ways is one row */
    uint8_t  proto;         /* the session's NET_PROTO_VERSION */
    uint8_t  open;          /* free player slots (1 while waiting) */
    uint8_t  slots;         /* players a session holds (2) */
    uint16_t port;          /* the session's UDP port */
    uint32_t title;         /* the XBE's title id */
    uint64_t xbe;           /* the XBE's content hash */
    char slug[32];          /* the game, as a slug ("blinx-2") */
    char toolkit[48];       /* the toolkit and game commits the handshake compares */
    char game[48];
    char name[64];          /* the host's display name (net.name) */
};

size_t net_disc_enc_probe(uint8_t *out, size_t cap, uint32_t nonce);
int    net_disc_dec_probe(const uint8_t *in, size_t len, uint32_t *nonce);
/* Strings longer than their field are cut. 0 when cap is too small. */
size_t net_disc_enc_reply(uint8_t *out, size_t cap, uint32_t nonce,
                          const struct net_disc_info *info);
int    net_disc_dec_reply(const uint8_t *in, size_t len, uint32_t *nonce,
                          struct net_disc_info *out);

/* Whether this build may join host: 1, or 0 with why for the greyed row
 * ("another game: <slug>", "another build: host <commit>, you <commit>",
 * "full"). The fields are those the session's handshake compares first
 * (proto, title, xbe, toolkit, game): settings and mods are left to the
 * handshake, which names the first that differs. Pure. */
int net_disc_compat(const struct net_disc_info *mine, const struct net_disc_info *host,
                    char *why, size_t n);

/* The computer's name, cut at its first dot ("Players-PC.local"
 * gives "Players-PC"), "player" when the host has none. */
void net_disc_default_name(char *out, size_t n);

/* 1 when a probe from ip_be (network order) may get a reply: a LAN
 * source, i.e. private (10/8, 172.16/12, 192.168/16), link-local
 * (169.254/16), loopback (127/8) or CGNAT (100.64/10). Anything else is
 * dropped unanswered, so a host with a public address or a forwarded
 * port never tells the internet its name and build. Pure. */
int net_disc_lan_source(uint32_t ip_be);

/* ── The responder: a thread answering probes on a host that waits ── */

typedef struct net_disc_responder net_disc_responder;

/* Bound to port on every IPv4 interface, shared with other responders on
 * this machine (SO_REUSEADDR); 0 binds any free port (tests). NULL with why. */
net_disc_responder *net_disc_responder_start(uint16_t port, const struct net_disc_info *info,
                                             char *why, size_t n);
/* The waiting host's responder on disc_port (NET_DISC_PORT in the game).
 * NULL with why, and nothing bound, when the session's own port
 * (info->port) is disc_port: the responder's shared bind would make the
 * session socket's plain bind on that port fail, and hosting matters more
 * than being found (a joiner still types the address). */
net_disc_responder *net_disc_host_responder(uint16_t disc_port, const struct net_disc_info *info,
                                            char *why, size_t n);
/* Stops answering at once (any thread, never blocks): the session has its
 * player. The thread runs on until stop. */
void     net_disc_responder_quiet(net_disc_responder *r);
/* Ends the thread (within ~100 ms) and frees r. NULL is fine. */
void     net_disc_responder_stop(net_disc_responder *r);
uint16_t net_disc_responder_port(const net_disc_responder *r);
/* Replies sent and probes dropped by the rate limit so far (any thread). */
uint32_t net_disc_responder_replies(const net_disc_responder *r);
uint32_t net_disc_responder_limited(const net_disc_responder *r);

/* ── The browser: the Netplay page's list, ticked by its caller ── */

struct net_disc_host {
    struct net_addr addr;   /* the reply's source, with the session's port */
    struct net_disc_info info;
    uint64_t seen_ms;       /* the tick's clock at its last reply */
};

typedef struct net_disc_browser net_disc_browser;

/* An unbound IPv4 socket that may broadcast; probes go to port. NULL with
 * why. */
net_disc_browser *net_disc_browser_open(uint16_t port, char *why, size_t n);
void net_disc_browser_close(net_disc_browser *b);
/* The browser's own port, where replies come back (tests). */
uint16_t net_disc_browser_port(const net_disc_browser *b);
/* Tests: probe only this IPv4 address (host order, 0x7F000001 loopback)
 * instead of the broadcasts. */
void net_disc_browser_target(net_disc_browser *b, uint32_t ipv4);
/* Never blocks: a probe when NET_DISC_PROBE_MS have passed since the last
 * (the first tick probes at once), every reply waiting read (only replies
 * that carry the nonce of one of the last few probes count), and hosts not
 * heard from in NET_DISC_EXPIRE_MS dropped. now_ms is any monotonic clock. */
void net_disc_browser_tick(net_disc_browser *b, uint64_t now_ms);
/* The hosts heard, in the order first heard. Returns how many (<= max). */
int  net_disc_browser_list(const net_disc_browser *b, struct net_disc_host *out, int max);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_NET_DISCOVER_H */
