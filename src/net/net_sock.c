/*
 * net_sock.c - see net_sock.h.
 */
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
typedef SOCKET sock_t;
#  define BAD_SOCK INVALID_SOCKET
#  define sock_close closesocket
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <unistd.h>
typedef int sock_t;
#  define BAD_SOCK (-1)
#  define sock_close close
#endif

#include "net_sock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct net_sock {
    sock_t fd;
    int v6;                 /* an AF_INET6 dual-stack socket */
    uint16_t port;
};

#ifdef _WIN32
static int wsa_ready(void)
{
    static volatile long state;   /* 0 unread, 1 up, 2 failed */
    if (state == 0) {
        WSADATA w;
        state = WSAStartup(MAKEWORD(2, 2), &w) == 0 ? 1 : 2;
    }
    return state == 1;
}
static int sock_err(void) { return WSAGetLastError(); }
#else
static int wsa_ready(void) { return 1; }
static int sock_err(void) { return errno; }
#endif

static const uint8_t k_v4map[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF };

static int is_v4(const struct net_addr *a)
{
    return memcmp(a->ip, k_v4map, 12) == 0;
}

void net_addr_loopback(uint16_t port, struct net_addr *out)
{
    memset(out, 0, sizeof *out);
    memcpy(out->ip, k_v4map, 12);
    out->ip[12] = 127;
    out->ip[15] = 1;
    out->port = port;
}

int net_addr_equal(const struct net_addr *a, const struct net_addr *b)
{
    return a->port == b->port && memcmp(a->ip, b->ip, 16) == 0;
}

void net_addr_format(const struct net_addr *a, char *out, size_t n)
{
    char ip[64];

    if (is_v4(a)) {
        snprintf(out, n, "%u.%u.%u.%u:%u", a->ip[12], a->ip[13], a->ip[14], a->ip[15],
                 a->port);
        return;
    }
    if (!inet_ntop(AF_INET6, a->ip, ip, sizeof ip))
        snprintf(ip, sizeof ip, "?");
    snprintf(out, n, "[%s]:%u", ip, a->port);
}

static void from_sockaddr(const struct sockaddr_storage *ss, struct net_addr *out)
{
    memset(out, 0, sizeof *out);
    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)ss;
        memcpy(out->ip, k_v4map, 12);
        memcpy(out->ip + 12, &s4->sin_addr, 4);
        out->port = ntohs(s4->sin_port);
    } else if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;
        memcpy(out->ip, &s6->sin6_addr, 16);
        out->port = ntohs(s6->sin6_port);
    }
}

static socklen_t to_sockaddr(const struct net_addr *a, int v6, struct sockaddr_storage *ss)
{
    memset(ss, 0, sizeof *ss);
    if (!v6) {
        struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
        s4->sin_family = AF_INET;
        memcpy(&s4->sin_addr, a->ip + 12, 4);
        s4->sin_port = htons(a->port);
        return (socklen_t)sizeof *s4;
    }
    {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
        s6->sin6_family = AF_INET6;
        memcpy(&s6->sin6_addr, a->ip, 16);
        s6->sin6_port = htons(a->port);
        return (socklen_t)sizeof *s6;
    }
}

int net_addr_parse(const char *text, uint16_t def_port, struct net_addr *out,
                   char *why, size_t n)
{
    char host[256];
    const char *port_txt = NULL;
    unsigned long port = def_port;
    struct addrinfo hints, *res = NULL;
    size_t len;
    int rc;

    if (!text || !*text) {
        snprintf(why, n, "no address");
        return -1;
    }
    if (!wsa_ready()) {
        snprintf(why, n, "Winsock did not start");
        return -1;
    }
    if (text[0] == '[') {                      /* [v6]:port */
        const char *e = strchr(text, ']');
        if (!e) {
            snprintf(why, n, "'%s': no closing ]", text);
            return -1;
        }
        len = (size_t)(e - text - 1);
        if (e[1] == ':')
            port_txt = e + 2;
        else if (e[1]) {
            snprintf(why, n, "'%s': text after ]", text);
            return -1;
        }
        text++;
    } else {
        const char *c = strchr(text, ':');
        len = strlen(text);
        if (c && !strchr(c + 1, ':')) {        /* host:port, not a bare v6 */
            len = (size_t)(c - text);
            port_txt = c + 1;
        }
    }
    if (len == 0 || len >= sizeof host) {
        snprintf(why, n, "bad address");
        return -1;
    }
    memcpy(host, text, len);
    host[len] = 0;
    if (port_txt) {
        char *end;
        port = strtoul(port_txt, &end, 10);
        if (!*port_txt || *end || port == 0 || port > 65535) {
            snprintf(why, n, "bad port '%s'", port_txt);
            return -1;
        }
    }
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    rc = getaddrinfo(host, NULL, &hints, &res);
    if (rc != 0 || !res) {
        snprintf(why, n, "cannot resolve '%s'", host);
        if (res)
            freeaddrinfo(res);
        return -1;
    }
    {
        struct sockaddr_storage ss;
        memset(&ss, 0, sizeof ss);
        memcpy(&ss, res->ai_addr, res->ai_addrlen < sizeof ss ? res->ai_addrlen : sizeof ss);
        from_sockaddr(&ss, out);
    }
    freeaddrinfo(res);
    out->port = (uint16_t)port;
    return 0;
}

net_sock *net_sock_open(uint16_t port, char *why, size_t n)
{
    net_sock *s;
    struct sockaddr_storage ss;
    socklen_t sl;
    sock_t fd;
    int v6 = 1;

    if (!wsa_ready()) {
        snprintf(why, n, "Winsock did not start");
        return NULL;
    }
    fd = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (fd != BAD_SOCK) {
        int off = 0;
        /* Dual stack: IPv4 peers arrive v4-mapped. A host that will not
         * clear V6ONLY (rare) gets an IPv4 socket instead. */
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&off, sizeof off) != 0) {
            sock_close(fd);
            fd = BAD_SOCK;
        }
    }
    if (fd == BAD_SOCK) {
        v6 = 0;
        fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    }
    if (fd == BAD_SOCK) {
        snprintf(why, n, "socket: error %d", sock_err());
        return NULL;
    }
    memset(&ss, 0, sizeof ss);
    if (v6) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
        s6->sin6_family = AF_INET6;
        s6->sin6_addr = in6addr_any;
        s6->sin6_port = htons(port);
        sl = (socklen_t)sizeof *s6;
    } else {
        struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
        s4->sin_family = AF_INET;
        s4->sin_addr.s_addr = htonl(INADDR_ANY);
        s4->sin_port = htons(port);
        sl = (socklen_t)sizeof *s4;
    }
    if (bind(fd, (struct sockaddr *)&ss, sl) != 0) {
        snprintf(why, n, "port %u is in use or not allowed (error %d)", port, sock_err());
        sock_close(fd);
        return NULL;
    }
#ifdef _WIN32
    {
        /* A send to a peer that is gone makes Windows fail the next
         * receive with WSAECONNRESET; the peer is timed out instead. */
        BOOL no = FALSE;
        DWORD ret = 0;
        WSAIoctl(fd, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &no, sizeof no, NULL,
                 0, &ret, NULL, NULL);
    }
#endif
    sl = (socklen_t)sizeof ss;
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) != 0) {
        snprintf(why, n, "getsockname: error %d", sock_err());
        sock_close(fd);
        return NULL;
    }
    s = (net_sock *)calloc(1, sizeof *s);
    if (!s) {
        sock_close(fd);
        snprintf(why, n, "out of memory");
        return NULL;
    }
    s->fd = fd;
    s->v6 = v6;
    s->port = ntohs(ss.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&ss)->sin6_port
                                             : ((struct sockaddr_in *)&ss)->sin_port);
    return s;
}

void net_sock_close(net_sock *s)
{
    if (!s)
        return;
    sock_close(s->fd);
    free(s);
}

uint16_t net_sock_port(const net_sock *s) { return s->port; }

int net_sock_send(net_sock *s, const struct net_addr *to, const void *p, size_t len)
{
    struct sockaddr_storage ss;
    socklen_t sl;

    if (!s->v6 && !is_v4(to))
        return -1;
    sl = to_sockaddr(to, s->v6, &ss);
    return sendto(s->fd, (const char *)p, (int)len, 0, (struct sockaddr *)&ss, sl)
           == (int)len ? 0 : -1;
}

int net_sock_recv(net_sock *s, struct net_addr *from, void *buf, size_t cap, int timeout_ms)
{
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    int r;

#ifdef _WIN32
    {
        fd_set rd;
        struct timeval tv;
        FD_ZERO(&rd);
        FD_SET(s->fd, &rd);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        r = select(0, &rd, NULL, NULL, &tv);
        if (r <= 0)
            return r < 0 ? -1 : 0;
    }
#else
    {
        struct pollfd pf;
        pf.fd = s->fd;
        pf.events = POLLIN;
        pf.revents = 0;
        r = poll(&pf, 1, timeout_ms);
        if (r <= 0)
            return r < 0 && errno != EINTR ? -1 : 0;
    }
#endif
    r = (int)recvfrom(s->fd, (char *)buf, (int)cap, 0, (struct sockaddr *)&ss, &sl);
    if (r < 0)
        return -1;
    from_sockaddr(&ss, from);
    return r;
}
