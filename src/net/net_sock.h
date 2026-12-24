/*
 * net_sock.h - one UDP socket for netplay, over BSD sockets or Winsock.
 *
 * Dual stack where the host allows it: an IPv6 socket that also takes
 * IPv4 (v4-mapped), else IPv4 alone. Addresses are kept as IPv6, an IPv4
 * one as ::ffff:a.b.c.d, so a peer compares one form whatever it was
 * typed as. Sends never block; a receive waits up to its timeout.
 */
#ifndef XBOX_NET_SOCK_H
#define XBOX_NET_SOCK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct net_addr {
    uint8_t  ip[16];        /* IPv6, or v4-mapped */
    uint16_t port;          /* host order */
};

/* "192.0.2.20", "fe80::1", "[::1]:47960", "host.lan" (resolved, the first
 * address); a port in text wins over def_port. 0, or -1 with why. */
int  net_addr_parse(const char *text, uint16_t def_port, struct net_addr *out,
                    char *why, size_t n);
/* "192.0.2.20:47960" or "[fe80::1]:47960". */
void net_addr_format(const struct net_addr *a, char *out, size_t n);
int  net_addr_equal(const struct net_addr *a, const struct net_addr *b);
/* The loopback address (::ffff:127.0.0.1) on port. */
void net_addr_loopback(uint16_t port, struct net_addr *out);

typedef struct net_sock net_sock;

/* Bound to port on every interface (0: any free port). NULL with why. */
net_sock *net_sock_open(uint16_t port, char *why, size_t n);
void      net_sock_close(net_sock *s);
uint16_t  net_sock_port(const net_sock *s);
/* 0, or -1 (the datagram is dropped: UDP gives no promise anyway). */
int       net_sock_send(net_sock *s, const struct net_addr *to, const void *p, size_t len);
/* The bytes of one datagram (cut to cap), 0 when none came within
 * timeout_ms, -1 on an error. A peer gone from a connected path makes
 * some stacks report an error for a later receive (ICMP port unreachable):
 * that is not fatal here, the caller just times the peer out. */
int       net_sock_recv(net_sock *s, struct net_addr *from, void *buf, size_t cap,
                        int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_NET_SOCK_H */
