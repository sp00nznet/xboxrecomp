/*
 * net_discover.c - see net_discover.h.
 */
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
typedef SOCKET sock_t;
#  define BAD_SOCK INVALID_SOCKET
#  define sock_close closesocket
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <net/if.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <pthread.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <time.h>
#  include <unistd.h>
#  if !defined(__ANDROID__) || __ANDROID_API__ >= 24
#    include <ifaddrs.h>
#    define HAVE_IFADDRS 1
#  endif
typedef int sock_t;
#  define BAD_SOCK (-1)
#  define sock_close close
#endif

#include "net_discover.h"
#include "../platform/host_thread.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── The wire ── */

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

/* magic 4, version 1, type 1, flags 1, pad 1, nonce 4 */
#define DISC_HDR 12
/* + instance 4, proto 1, open 1, slots 1, pad 1, port 2, title 4, xbe 8 */
#define REPLY_FIXED (DISC_HDR + 22)

static void put_hdr(uint8_t *out, int type, uint32_t nonce)
{
    put32(out, NET_DISC_MAGIC);
    out[4] = (uint8_t)NET_DISC_VERSION;
    out[5] = (uint8_t)type;
    out[6] = 0;
    out[7] = 0;
    put32(out + 8, nonce);
}

/* Any version from 1 on: later ones only append. */
static int get_hdr(const uint8_t *in, size_t len, int type, uint32_t *nonce)
{
    if (len < DISC_HDR || get32(in) != NET_DISC_MAGIC || in[4] < 1 || in[5] != type)
        return -1;
    *nonce = get32(in + 8);
    return 0;
}

size_t net_disc_enc_probe(uint8_t *out, size_t cap, uint32_t nonce)
{
    if (cap < NET_DISC_PROBE_BYTES)
        return 0;
    memset(out, 0, NET_DISC_PROBE_BYTES);
    put_hdr(out, NET_DISC_T_PROBE, nonce);
    return NET_DISC_PROBE_BYTES;
}

int net_disc_dec_probe(const uint8_t *in, size_t len, uint32_t *nonce)
{
    /* The padding keeps a reply at most ~4x its probe: a forged source
     * gets little for its bytes. */
    if (len < NET_DISC_PROBE_BYTES)
        return -1;
    return get_hdr(in, len, NET_DISC_T_PROBE, nonce);
}

static size_t put_str(uint8_t *out, size_t at, size_t cap, const char *s, size_t field)
{
    size_t n = strnlen(s, field - 1);
    if (at + 1 + n > cap)
        return 0;
    out[at] = (uint8_t)n;
    memcpy(out + at + 1, s, n);
    return at + 1 + n;
}

size_t net_disc_enc_reply(uint8_t *out, size_t cap, uint32_t nonce,
                          const struct net_disc_info *info)
{
    size_t at;

    if (cap < REPLY_FIXED)
        return 0;
    put_hdr(out, NET_DISC_T_REPLY, nonce);
    put32(out + 12, info->instance);
    out[16] = info->proto;
    out[17] = info->open;
    out[18] = info->slots;
    out[19] = 0;
    put16(out + 20, info->port);
    put32(out + 22, info->title);
    put64(out + 26, info->xbe);
    at = REPLY_FIXED;
    if (!(at = put_str(out, at, cap, info->slug, sizeof info->slug))
            || !(at = put_str(out, at, cap, info->toolkit, sizeof info->toolkit))
            || !(at = put_str(out, at, cap, info->game, sizeof info->game))
            || !(at = put_str(out, at, cap, info->name, sizeof info->name)))
        return 0;
    return at;
}

/* A length-prefixed string into field: one that does not fit its field,
 * or holds a NUL, is malformed. Control bytes become '?' (a name is
 * drawn as it came). */
static int get_str(const uint8_t *in, size_t len, size_t *at, char *field, size_t fn)
{
    size_t n;
    if (*at >= len)
        return -1;
    n = in[*at];
    if (n >= fn || *at + 1 + n > len)
        return -1;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = in[*at + 1 + i];
        if (!c)
            return -1;
        field[i] = c < 0x20 || c == 0x7F ? '?' : (char)c;
    }
    field[n] = 0;
    *at += 1 + n;
    return 0;
}

int net_disc_dec_reply(const uint8_t *in, size_t len, uint32_t *nonce,
                       struct net_disc_info *out)
{
    struct net_disc_info d;
    size_t at = REPLY_FIXED;

    if (len < REPLY_FIXED || get_hdr(in, len, NET_DISC_T_REPLY, nonce) != 0)
        return -1;
    memset(&d, 0, sizeof d);
    d.instance = get32(in + 12);
    d.proto = in[16];
    d.open = in[17];
    d.slots = in[18];
    d.port = get16(in + 20);
    d.title = get32(in + 22);
    d.xbe = get64(in + 26);
    if (d.port == 0 || d.open > d.slots)
        return -1;
    if (get_str(in, len, &at, d.slug, sizeof d.slug) != 0
            || get_str(in, len, &at, d.toolkit, sizeof d.toolkit) != 0
            || get_str(in, len, &at, d.game, sizeof d.game) != 0
            || get_str(in, len, &at, d.name, sizeof d.name) != 0)
        return -1;
    *out = d;
    return 0;
}

int net_disc_compat(const struct net_disc_info *mine, const struct net_disc_info *host,
                    char *why, size_t n)
{
    if (host->title != mine->title || strcmp(host->slug, mine->slug) != 0) {
        snprintf(why, n, "another game: %s", host->slug[0] ? host->slug : "unknown");
        return 0;
    }
    if (host->proto != mine->proto) {
        snprintf(why, n, "another netplay version: host %u, you %u", host->proto, mine->proto);
        return 0;
    }
    if (host->xbe != mine->xbe) {
        snprintf(why, n, "another copy of the game (its XBE differs)");
        return 0;
    }
    if (strcmp(host->game, mine->game) != 0) {
        snprintf(why, n, "another build: host %s, you %s", host->game, mine->game);
        return 0;
    }
    if (strcmp(host->toolkit, mine->toolkit) != 0) {
        snprintf(why, n, "another toolkit build: host %s, you %s", host->toolkit,
                 mine->toolkit);
        return 0;
    }
    if (host->open == 0) {
        snprintf(why, n, "full");
        return 0;
    }
    if (n)
        why[0] = 0;
    return 1;
}

/* ── Sockets ── */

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

void net_disc_default_name(char *out, size_t n)
{
    char h[256];
    char *dot;

    h[0] = 0;
    if (!wsa_ready() || gethostname(h, sizeof h) != 0)
        h[0] = 0;
    h[sizeof h - 1] = 0;
    if ((dot = strchr(h, '.')) != NULL)
        *dot = 0;
    snprintf(out, n, "%s", h[0] ? h : "player");
}

/* An IPv4 UDP socket bound to port (0: any). reuse lets several responders
 * on one machine share the port (two games for a local test): each gets
 * every broadcast. */
static sock_t open4(uint16_t port, int reuse, int broadcast, uint16_t *bound, char *why,
                    size_t n)
{
    struct sockaddr_in a;
    socklen_t sl = (socklen_t)sizeof a;
    int one = 1;
    sock_t fd;

    if (!wsa_ready()) {
        snprintf(why, n, "Winsock did not start");
        return BAD_SOCK;
    }
    fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd == BAD_SOCK) {
        snprintf(why, n, "socket: error %d", sock_err());
        return BAD_SOCK;
    }
    if (reuse) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
#ifdef SO_REUSEPORT
        /* The BSDs (macOS) share a unicast port only with SO_REUSEPORT. */
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, (const char *)&one, sizeof one);
#endif
    }
    if (broadcast
            && setsockopt(fd, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one) != 0) {
        snprintf(why, n, "SO_BROADCAST: error %d", sock_err());
        sock_close(fd);
        return BAD_SOCK;
    }
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        snprintf(why, n, "port %u is in use or not allowed (error %d)", port, sock_err());
        sock_close(fd);
        return BAD_SOCK;
    }
    {
        /* Non-blocking: a socket poll reports readable can still have
         * nothing to read (Linux drops a datagram with a bad checksum only
         * at recvfrom), and a blocking read would then freeze the menu
         * thread or hang the responder's stop. */
#ifdef _WIN32
        u_long nb = 1;
        int nbr = ioctlsocket(fd, FIONBIO, &nb);
#else
        int fl = fcntl(fd, F_GETFL, 0);
        int nbr = fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
        if (nbr != 0) {
            snprintf(why, n, "non-blocking mode: error %d", sock_err());
            sock_close(fd);
            return BAD_SOCK;
        }
    }
#ifdef _WIN32
    {
        /* A probe to a loopback port nobody holds makes Windows fail the
         * next receive with WSAECONNRESET: not an error here. */
        BOOL no = FALSE;
        DWORD ret = 0;
        WSAIoctl(fd, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &no, sizeof no, NULL,
                 0, &ret, NULL, NULL);
    }
#endif
    if (getsockname(fd, (struct sockaddr *)&a, &sl) != 0) {
        snprintf(why, n, "getsockname: error %d", sock_err());
        sock_close(fd);
        return BAD_SOCK;
    }
    *bound = ntohs(a.sin_port);
    return fd;
}

/* Up to timeout_ms for a datagram: its length, 0 none, -1 an error. */
static int recv4(sock_t fd, struct sockaddr_in *from, uint8_t *buf, size_t cap, int timeout_ms)
{
    socklen_t sl = (socklen_t)sizeof *from;
    int r;
#ifdef _WIN32
    fd_set rd;
    struct timeval tv;
    FD_ZERO(&rd);
    FD_SET(fd, &rd);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    r = select(0, &rd, NULL, NULL, &tv);
    if (r <= 0)
        return r < 0 ? -1 : 0;
#else
    struct pollfd pf;
    pf.fd = fd;
    pf.events = POLLIN;
    pf.revents = 0;
    r = poll(&pf, 1, timeout_ms);
    if (r <= 0)
        return r < 0 && errno != EINTR ? -1 : 0;
#endif
    r = (int)recvfrom(fd, (char *)buf, (int)cap, 0, (struct sockaddr *)from, &sl);
    if (r < 0) {
#ifdef _WIN32
        if (WSAGetLastError() == WSAEWOULDBLOCK)
            return 0;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return 0;
#endif
        return -1;
    }
    if (sl < (socklen_t)sizeof *from || from->sin_family != AF_INET)
        return -1;
    return r;
}

static void send4(sock_t fd, uint32_t ip_be, uint16_t port, const uint8_t *p, size_t len)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = ip_be;
    a.sin_port = htons(port);
    /* No route, no permission (macOS's local network privacy), a full
     * buffer: the next probe tries again. */
    (void)sendto(fd, (const char *)p, (int)len, 0, (struct sockaddr *)&a, sizeof a);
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

/* ── The responder ── */

#define LIMIT_SOURCES  8
#define LIMIT_GAP_MS   250u     /* one reply per source this often (a probe
                                 * burst reaches a host up to three ways) */
#define LIMIT_BURST    16       /* replies in hand, all sources */
#define LIMIT_RATE     8        /* replies back per second */

struct net_disc_responder {
    sock_t fd;
    uint16_t port;
    struct net_disc_info info;
    volatile int stop, quiet;
    uint32_t replies, limited;
    struct { uint32_t ip; uint16_t port; uint64_t t; } src[LIMIT_SOURCES];
    double tokens;
    uint64_t tokens_t;
#ifdef _WIN32
    HANDLE th;
#else
    pthread_t th;
#endif
};

/* 1 when this source may have a reply now. */
static int limit_ok(net_disc_responder *r, uint32_t ip, uint16_t port, uint64_t now)
{
    int k = -1, old = 0;
    r->tokens += (double)(now - r->tokens_t) * LIMIT_RATE / 1000.0;
    if (r->tokens > LIMIT_BURST)
        r->tokens = LIMIT_BURST;
    r->tokens_t = now;
    for (int i = 0; i < LIMIT_SOURCES; i++) {
        if (r->src[i].t && r->src[i].ip == ip && r->src[i].port == port) {
            k = i;
            break;
        }
        if (r->src[i].t < r->src[old].t)
            old = i;
    }
    if (k >= 0 && now - r->src[k].t < LIMIT_GAP_MS)
        return 0;
    if (r->tokens < 1.0)
        return 0;
    r->tokens -= 1.0;
    if (k < 0)
        k = old;
    r->src[k].ip = ip;
    r->src[k].port = port;
    r->src[k].t = now ? now : 1;
    return 1;
}

int net_disc_lan_source(uint32_t ip_be)
{
    uint32_t ip = ntohl(ip_be);
    return (ip >> 24) == 10                     /* 10/8 */
           || (ip >> 20) == (172u << 4 | 1)     /* 172.16/12 */
           || (ip >> 16) == (192u << 8 | 168)   /* 192.168/16 */
           || (ip >> 16) == (169u << 8 | 254)   /* 169.254/16 */
           || (ip >> 24) == 127                 /* 127/8 */
           || (ip >> 22) == (100u << 2 | 1);    /* 100.64/10 */
}

static void nap_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = { 0, (long)ms * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static void responder_run(net_disc_responder *r)
{
    uint8_t in[512], out[NET_DISC_REPLY_MAX];

    while (!__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
        struct sockaddr_in from;
        uint32_t nonce;
        size_t len;
        int got = recv4(r->fd, &from, in, sizeof in, 100);

        /* A socket error that returns at once (select or poll failing)
         * would otherwise spin a core until stop. */
        if (got < 0) {
            nap_ms(10);
            continue;
        }
        if (got == 0 || net_disc_dec_probe(in, (size_t)got, &nonce) != 0)
            continue;
        /* Silently: an answer to the internet would hand out the host's
         * name and build to anyone who asks (a public address, a
         * forwarded port). */
        if (!net_disc_lan_source(from.sin_addr.s_addr))
            continue;
        if (__atomic_load_n(&r->quiet, __ATOMIC_ACQUIRE))
            continue;
        if (!limit_ok(r, from.sin_addr.s_addr, from.sin_port, mono_ms())) {
            __atomic_add_fetch(&r->limited, 1, __ATOMIC_RELAXED);
            continue;
        }
        len = net_disc_enc_reply(out, sizeof out, nonce, &r->info);
        if (len) {
            send4(r->fd, from.sin_addr.s_addr, ntohs(from.sin_port), out, len);
            __atomic_add_fetch(&r->replies, 1, __ATOMIC_RELAXED);
        }
    }
}

#ifdef _WIN32
static DWORD WINAPI responder_main(LPVOID p)
{
    responder_run((net_disc_responder *)p);
    return 0;
}
#else
static void *responder_main(void *p)
{
    xbox_HostThreadStart();   /* not its creator's CPUs (host_thread.h) */
    responder_run((net_disc_responder *)p);
    return NULL;
}
#endif

net_disc_responder *net_disc_responder_start(uint16_t port, const struct net_disc_info *info,
                                             char *why, size_t n)
{
    net_disc_responder *r = (net_disc_responder *)calloc(1, sizeof *r);

    if (!r) {
        snprintf(why, n, "out of memory");
        return NULL;
    }
    r->fd = open4(port, 1, 0, &r->port, why, n);
    if (r->fd == BAD_SOCK) {
        free(r);
        return NULL;
    }
    r->info = *info;
    r->tokens = LIMIT_BURST;
    r->tokens_t = mono_ms();
#ifdef _WIN32
    r->th = CreateThread(NULL, 0, responder_main, r, 0, NULL);
    if (!r->th) {
#else
    if (pthread_create(&r->th, NULL, responder_main, r) != 0) {
#endif
        snprintf(why, n, "cannot start the discovery thread");
        sock_close(r->fd);
        free(r);
        return NULL;
    }
    return r;
}

net_disc_responder *net_disc_host_responder(uint16_t disc_port, const struct net_disc_info *info,
                                            char *why, size_t n)
{
    if (info->port == disc_port) {
        snprintf(why, n, "the session uses UDP %u, the discovery port; type the address to join",
                 disc_port);
        return NULL;
    }
    return net_disc_responder_start(disc_port, info, why, n);
}

void net_disc_responder_quiet(net_disc_responder *r)
{
    if (r)
        __atomic_store_n(&r->quiet, 1, __ATOMIC_RELEASE);
}

void net_disc_responder_stop(net_disc_responder *r)
{
    if (!r)
        return;
    __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    WaitForSingleObject(r->th, INFINITE);
    CloseHandle(r->th);
#else
    pthread_join(r->th, NULL);
#endif
    sock_close(r->fd);
    free(r);
}

uint16_t net_disc_responder_port(const net_disc_responder *r) { return r->port; }

uint32_t net_disc_responder_replies(const net_disc_responder *r)
{
    return __atomic_load_n(&r->replies, __ATOMIC_RELAXED);
}

uint32_t net_disc_responder_limited(const net_disc_responder *r)
{
    return __atomic_load_n(&r->limited, __ATOMIC_RELAXED);
}

/* ── The browser ── */

#define BCAST_MAX     8
#define IFACE_MS      5000u     /* the interfaces are listed again this often */
#define NONCE_WINDOW  4u        /* replies to the last this many probes count */

struct net_disc_browser {
    sock_t fd;
    uint16_t port;              /* where probes go */
    uint16_t bound;
    uint32_t target;            /* tests: the one address probed (network order); 0 none */
    uint32_t bcast[BCAST_MAX];  /* the directed broadcasts (network order) */
    int nbcast;
    uint64_t iface_t, probe_t;
    int probed;
    uint32_t nonce;
    struct net_disc_host host[NET_DISC_HOSTS_MAX];
    int nhost;
};

static void bcast_add(net_disc_browser *b, uint32_t be)
{
    if (be == htonl(INADDR_BROADCAST) || be == 0)
        return;
    for (int i = 0; i < b->nbcast; i++)
        if (b->bcast[i] == be)
            return;
    if (b->nbcast < BCAST_MAX)
        b->bcast[b->nbcast++] = be;
}

/* Each up, non-loopback IPv4 interface's directed broadcast: Windows sends
 * 255.255.255.255 out of one interface only, and a Mac with Wi-Fi and
 * Ethernet up reaches the second LAN only this way. */
static void list_ifaces(net_disc_browser *b)
{
    b->nbcast = 0;
#ifdef _WIN32
    {
        /* Virtual adapters (Hyper-V, VPNs, WSL) add up: too small a list
         * fails with WSAEFAULT and leaves only 255.255.255.255. */
        INTERFACE_INFO ii[64];
        DWORD got = 0;
        if (WSAIoctl(b->fd, SIO_GET_INTERFACE_LIST, NULL, 0, ii, sizeof ii, &got, NULL, NULL)
                != 0)
            return;
        for (DWORD i = 0; i < got / sizeof ii[0]; i++) {
            uint32_t ip, mask;
            if (!(ii[i].iiFlags & IFF_UP) || (ii[i].iiFlags & IFF_LOOPBACK)
                    || !(ii[i].iiFlags & IFF_BROADCAST)
                    || ii[i].iiAddress.Address.sa_family != AF_INET)
                continue;
            /* iiBroadcastAddress is 255.255.255.255 on Windows: made from
             * the address and the mask instead. */
            ip = ii[i].iiAddress.AddressIn.sin_addr.s_addr;
            mask = ii[i].iiNetmask.AddressIn.sin_addr.s_addr;
            bcast_add(b, ip | ~mask);
        }
    }
#elif defined(HAVE_IFADDRS)
    {
        struct ifaddrs *all = NULL, *it;
        if (getifaddrs(&all) != 0)
            return;
        for (it = all; it; it = it->ifa_next) {
            const struct sockaddr_in *ba;
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET
                    || !(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK)
                    || !(it->ifa_flags & IFF_BROADCAST) || !it->ifa_broadaddr
                    || it->ifa_broadaddr->sa_family != AF_INET)
                continue;
            ba = (const struct sockaddr_in *)(const void *)it->ifa_broadaddr;
            bcast_add(b, ba->sin_addr.s_addr);
        }
        freeifaddrs(all);
    }
#endif
}

net_disc_browser *net_disc_browser_open(uint16_t port, char *why, size_t n)
{
    net_disc_browser *b = (net_disc_browser *)calloc(1, sizeof *b);

    if (!b) {
        snprintf(why, n, "out of memory");
        return NULL;
    }
    b->fd = open4(0, 0, 1, &b->bound, why, n);
    if (b->fd == BAD_SOCK) {
        free(b);
        return NULL;
    }
    b->port = port;
    b->nonce = (uint32_t)mono_ms() * 2654435761u ^ (uint32_t)(uintptr_t)b;
    return b;
}

void net_disc_browser_close(net_disc_browser *b)
{
    if (!b)
        return;
    sock_close(b->fd);
    free(b);
}

uint16_t net_disc_browser_port(const net_disc_browser *b)
{
    return b->bound;
}

void net_disc_browser_target(net_disc_browser *b, uint32_t ipv4)
{
    b->target = htonl(ipv4);
}

static int is_loop(const struct net_addr *a)
{
    return a->ip[10] == 0xFF && a->ip[11] == 0xFF && a->ip[12] == 127;
}

static void heard(net_disc_browser *b, const struct sockaddr_in *from,
                  const struct net_disc_info *d, uint64_t now)
{
    struct net_addr a;
    int k = -1;

    memset(&a, 0, sizeof a);
    a.ip[10] = a.ip[11] = 0xFF;
    memcpy(a.ip + 12, &from->sin_addr, 4);
    a.port = d->port;
    for (int i = 0; i < b->nhost; i++)
        if (b->host[i].info.instance == d->instance) {
            k = i;
            break;
        }
    if (k < 0) {
        if (b->nhost >= NET_DISC_HOSTS_MAX)
            return;
        k = b->nhost++;
        b->host[k].addr = a;
    } else if (is_loop(&b->host[k].addr) || !is_loop(&a)) {
        /* One host heard by loopback and by its LAN address keeps the LAN
         * one: the address a player reads and could type elsewhere. */
        b->host[k].addr = a;
    }
    b->host[k].info = *d;
    b->host[k].seen_ms = now;
}

void net_disc_browser_tick(net_disc_browser *b, uint64_t now)
{
    uint8_t buf[512];

    if (!b->probed || now - b->probe_t >= NET_DISC_PROBE_MS) {
        size_t len = net_disc_enc_probe(buf, sizeof buf, ++b->nonce);
        b->probe_t = now;
        b->probed = 1;
        if (b->target) {
            send4(b->fd, b->target, b->port, buf, len);
        } else {
            if (!b->iface_t || now - b->iface_t >= IFACE_MS) {
                list_ifaces(b);
                b->iface_t = now ? now : 1;
            }
            send4(b->fd, htonl(INADDR_BROADCAST), b->port, buf, len);
            for (int i = 0; i < b->nbcast; i++)
                send4(b->fd, b->bcast[i], b->port, buf, len);
            /* A host on this machine (two games for a test), whatever the
             * OS does with its own broadcasts. */
            send4(b->fd, htonl(INADDR_LOOPBACK), b->port, buf, len);
        }
    }
    for (int i = 0; i < 64; i++) {
        struct sockaddr_in from;
        struct net_disc_info d;
        uint32_t nonce;
        int got = recv4(b->fd, &from, buf, sizeof buf, 0);
        if (got == 0)
            break;
        if (got < 0)
            continue;   /* a Windows reset for a probe nobody took: the next */
        /* Only an answer to one of the last few probes: a datagram nobody
         * asked for (or a forged one reusing a real host's instance to move
         * its row) is dropped. A probe goes once a second, so four cover a
         * reply that crossed the next probe. */
        if (net_disc_dec_reply(buf, (size_t)got, &nonce, &d) == 0 && b->probed
                && (uint32_t)(b->nonce - nonce) < NONCE_WINDOW)
            heard(b, &from, &d, now);
    }
    for (int i = 0; i < b->nhost;) {
        if (now - b->host[i].seen_ms >= NET_DISC_EXPIRE_MS) {
            memmove(&b->host[i], &b->host[i + 1], (size_t)(b->nhost - i - 1) * sizeof b->host[0]);
            b->nhost--;
        } else {
            i++;
        }
    }
}

int net_disc_browser_list(const net_disc_browser *b, struct net_disc_host *out, int max)
{
    int n = b->nhost < max ? b->nhost : max;
    if (n > 0)
        memcpy(out, b->host, (size_t)n * sizeof out[0]);
    return n < 0 ? 0 : n;
}
