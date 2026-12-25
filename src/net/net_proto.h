/*
 * net_proto.h - the netplay wire format (online co-op, openspec
 * coop-p1-lockstep D3-D6).
 *
 * Every datagram starts with one header; the body depends on its type.
 * All integers are little-endian on the wire, whatever the host, since a
 * Mac, a PC and a phone play together (cross-play). Encoders write into a
 * caller's buffer and return the bytes written, 0 when it does not fit;
 * decoders return 0 or -1 for a datagram that is short, from another
 * protocol or version, or malformed, and never read past len. A peer drops
 * what does not decode, so a stray packet on the port is never an input.
 *
 * Pure: no sockets, no threads, no clock. The session (net_session.h)
 * and the P2 handshake server's tests use it as it is.
 */
#ifndef XBOX_NET_PROTO_H
#define XBOX_NET_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NET_MAGIC         0x4E524258u   /* "XBRN" as the first four bytes */
#define NET_PROTO_VERSION 2u   /* 2: INPUT's pace fields, 16 states (coop-pacing) */

/* The largest datagram either side sends: under the 1280 bytes of IPv6's
 * minimum MTU less its headers, so nothing is fragmented on any path the
 * relay (P3) or a phone's carrier gives us. */
#define NET_MAX_DATAGRAM  1200

/* One pad state on the wire: the 20-byte report's bytes 2..19 (buttons,
 * the eight analog buttons, the four stick axes) and a connected byte. */
#define NET_PAD_BYTES     19
/* States per INPUT packet: every one the partner has not acked, up to 16,
 * so one packet after a burst of loss (Wi-Fi retries, an 80-90 ms AWDL
 * off-channel period: three polls) fills every gap (coop-pacing D5). */
#define NET_HISTORY       16

enum net_type {
    NET_T_HELLO = 1,    /* joiner -> host, repeated until HELLO_ACK */
    NET_T_HELLO_ACK,    /* host -> joiner: the session id */
    NET_T_BLOB,         /* a chunk of a reliable blob (info, saves, pages) */
    NET_T_BLOB_ACK,     /* one chunk received */
    NET_T_READY,        /* the peer's info matched ours */
    NET_T_REFUSE,       /* the peer's info did not: a reason */
    NET_T_START,        /* host -> joiner: boot */
    NET_T_START_ACK,
    NET_T_INPUT,        /* the lockstep's one packet per poll */
    NET_T_DESYNC,       /* freeze: a hash window differs (or a guess) */
    NET_T_BYE,          /* the peer leaves */
    NET_T_PING,         /* RTT probe during the handshake */
    NET_T_PONG,
    NET_T_COUNT
};

/* Blob ids. */
enum { NET_BLOB_INFO = 1, NET_BLOB_SAVES = 2, NET_BLOB_PAGES = 3 };
#define NET_BLOB_CHUNK    1024
#define NET_BLOB_MAX      (16u << 20)   /* the save pack's cap (spike D3) */

struct net_hdr {
    uint8_t  type;          /* enum net_type */
    uint8_t  flags;         /* NET_F_* (INPUT; 0 elsewhere) */
    uint64_t session;       /* 0 before HELLO_ACK */
    uint32_t seq;           /* the sender's datagram count */
};
#define NET_HDR_BYTES     20

/* INPUT flags: what the partner's toasts say while a poll waits. */
#define NET_F_PAUSED      0x01
#define NET_F_WAITING     0x02

struct net_input {
    uint32_t first;         /* the poll of states[0] */
    uint8_t  n;             /* 1..NET_HISTORY */
    uint8_t  states[NET_HISTORY][NET_PAD_BYTES];
    uint32_t ack;           /* the partner's polls held, contiguous from 0 */
    uint32_t window;        /* the newest finished hash window + 1; 0 none */
    uint64_t hash;          /* its hash */
    /* Pacing (coop-pacing D3, D4): the sender's slack (the trimmed mean of
     * how early this side's inputs reached it, us; minus a wait), its
     * spread (p50 - p5, 0.1 ms units) and the delay of its own inputs. */
    int32_t  slack_us;
    uint16_t spread_100us;
    uint8_t  delay;
    uint8_t  pace_flags;    /* NET_PACE_F_* */
};
#define NET_PACE_F_SLACK  0x01  /* slack_us holds a measurement */

struct net_blob {
    uint8_t  id;            /* NET_BLOB_* */
    uint32_t total;         /* the blob's bytes */
    uint32_t chunk;         /* this chunk's index */
    uint16_t len;           /* its bytes, at most NET_BLOB_CHUNK */
    const uint8_t *data;    /* decode: points into the datagram */
};

/* HELLO, HELLO_ACK, BLOB_ACK, READY, START, START_ACK, DESYNC, BYE, PING,
 * PONG: a header and up to two words (a nonce, a chunk, a window, a time). */
struct net_small {
    uint64_t a;
    uint32_t b;
};

/* REFUSE and BYE's reason: UTF-8, cut to fit. */
#define NET_REASON_MAX    240

size_t net_put_hdr(uint8_t *out, size_t cap, const struct net_hdr *h);
int    net_get_hdr(const uint8_t *in, size_t len, struct net_hdr *h);

size_t net_enc_input(uint8_t *out, size_t cap, const struct net_hdr *h,
                     const struct net_input *in);
int    net_dec_input(const uint8_t *in, size_t len, struct net_input *out);

size_t net_enc_blob(uint8_t *out, size_t cap, const struct net_hdr *h,
                    const struct net_blob *b);
int    net_dec_blob(const uint8_t *in, size_t len, struct net_blob *out);

size_t net_enc_small(uint8_t *out, size_t cap, const struct net_hdr *h,
                     const struct net_small *s);
int    net_dec_small(const uint8_t *in, size_t len, struct net_small *out);

size_t net_enc_reason(uint8_t *out, size_t cap, const struct net_hdr *h, const char *why);
/* out gets the reason, NUL-terminated and cut to n - 1 bytes. */
int    net_dec_reason(const uint8_t *in, size_t len, char *out, size_t n);

/* A 64-bit FNV-1a over bytes: the settings and identity text's hash. */
uint64_t net_fnv64(const void *p, size_t n, uint64_t h);
#define NET_FNV_INIT 0xCBF29CE484222325ull

#ifdef __cplusplus
}
#endif

#endif /* XBOX_NET_PROTO_H */
