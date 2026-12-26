/*
 * net_discover ctest: netplay's LAN host discovery (openspec
 * net-lan-discovery, in the BLiNX 2 repo).
 *
 *   - the probe and the reply round-trip, strings cut to their fields;
 *   - what must be dropped: short, foreign magic, the wrong type, version
 *     0, a string past the datagram or its field, a NUL inside one, port 0,
 *     more open slots than slots, an unpadded probe; a later version with
 *     extra bytes still decodes, and control bytes in a name become '?';
 *   - the join check: joinable, and each reason a row is greyed with;
 *   - a responder and a browser over loopback: the host is listed with its
 *     name, the session's port and 127.0.0.1; junk sent to the responder
 *     gets no reply; a burst from one source gets one reply (rate limit);
 *   - quiet: a host that has its player stops answering, and a browser
 *     drops it NET_DISC_EXPIRE_MS after its last reply;
 *   - a second responder shares the port (two games on one machine);
 *   - replies without the nonce of a recent probe are not listed;
 *   - a host whose session port is the discovery port starts no responder,
 *     and its session socket still binds there;
 *   - the responder answers only LAN sources (private, link-local,
 *     loopback, CGNAT), each range checked at its edges.
 */
#include "net_discover.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int g_fail, g_checks;

#define CHECK(c, ...)                                                       \
    do {                                                                    \
        g_checks++;                                                         \
        if (!(c)) {                                                         \
            g_fail++;                                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fputc('\n', stderr);                                            \
        }                                                                   \
    } while (0)

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static struct net_disc_info sample(void)
{
    struct net_disc_info d;
    memset(&d, 0, sizeof d);
    d.instance = 0x12345678u;
    d.proto = 2;
    d.open = 1;
    d.slots = 2;
    d.port = 47960;
    d.title = 0x4D530064u;
    d.xbe = 0x0123456789ABCDEFull;
    snprintf(d.slug, sizeof d.slug, "blinx-2");
    snprintf(d.toolkit, sizeof d.toolkit, "1ce0c4cd0a1b");
    snprintf(d.game, sizeof d.game, "a1df80c2ffee-dirty");
    snprintf(d.name, sizeof d.name, "Deck");
    return d;
}

static int same(const struct net_disc_info *a, const struct net_disc_info *b)
{
    return a->instance == b->instance && a->proto == b->proto && a->open == b->open
           && a->slots == b->slots && a->port == b->port && a->title == b->title
           && a->xbe == b->xbe && !strcmp(a->slug, b->slug) && !strcmp(a->toolkit, b->toolkit)
           && !strcmp(a->game, b->game) && !strcmp(a->name, b->name);
}

static void test_wire(void)
{
    uint8_t buf[NET_DISC_REPLY_MAX + 64], tmp[sizeof buf];
    struct net_disc_info d = sample(), o;
    uint32_t nonce = 0;
    size_t len;

    len = net_disc_enc_probe(buf, sizeof buf, 0xCAFEF00Du);
    CHECK(len == NET_DISC_PROBE_BYTES, "probe is %zu bytes", len);
    CHECK(net_disc_dec_probe(buf, len, &nonce) == 0 && nonce == 0xCAFEF00Du, "probe round trip");
    CHECK(net_disc_dec_probe(buf, len - 1, &nonce) != 0, "an unpadded probe is dropped");
    CHECK(net_disc_enc_probe(buf, NET_DISC_PROBE_BYTES - 1, 1) == 0, "probe into a short buffer");
    CHECK(net_disc_dec_reply(buf, len, &nonce, &o) != 0, "a probe is no reply");

    len = net_disc_enc_reply(buf, sizeof buf, 77, &d);
    CHECK(len > 0 && len <= NET_DISC_REPLY_MAX, "reply is %zu bytes", len);
    memset(&o, 0xAA, sizeof o);
    CHECK(net_disc_dec_reply(buf, len, &nonce, &o) == 0 && nonce == 77 && same(&d, &o),
          "reply round trip");
    CHECK(net_disc_dec_probe(buf, len, &nonce) != 0, "a reply is no probe");
    for (size_t cut = 0; cut < len; cut++)
        CHECK(net_disc_dec_reply(buf, cut, &nonce, &o) != 0, "a reply cut to %zu decodes", cut);
    CHECK(net_disc_enc_reply(buf, len - 1, 77, &d) == 0, "reply into a short buffer");

    /* A later version: extra bytes after the known fields. */
    len = net_disc_enc_reply(buf, sizeof buf, 5, &d);
    memcpy(tmp, buf, len);
    tmp[4] = 9;
    memset(tmp + len, 0x5A, 20);
    CHECK(net_disc_dec_reply(tmp, len + 20, &nonce, &o) == 0 && same(&d, &o),
          "a later version's reply still decodes");

    memcpy(tmp, buf, len);
    tmp[0] ^= 1;
    CHECK(net_disc_dec_reply(tmp, len, &nonce, &o) != 0, "foreign magic");
    memcpy(tmp, buf, len);
    tmp[4] = 0;
    CHECK(net_disc_dec_reply(tmp, len, &nonce, &o) != 0, "version 0");
    memcpy(tmp, buf, len);
    tmp[5] = 3;
    CHECK(net_disc_dec_reply(tmp, len, &nonce, &o) != 0, "unknown type");
    memcpy(tmp, buf, len);
    tmp[20] = tmp[21] = 0;
    CHECK(net_disc_dec_reply(tmp, len, &nonce, &o) != 0, "port 0");
    memcpy(tmp, buf, len);
    tmp[17] = 3;
    CHECK(net_disc_dec_reply(tmp, len, &nonce, &o) != 0, "more open slots than slots");
    memcpy(tmp, buf, len);
    tmp[34] = 200;      /* the slug's length: past the datagram */
    CHECK(net_disc_dec_reply(tmp, len, &nonce, &o) != 0, "a string past the end");
    memcpy(tmp, buf, len);
    tmp[35] = 0;        /* the slug's first byte */
    CHECK(net_disc_dec_reply(tmp, len, &nonce, &o) != 0, "a NUL inside a string");

    /* A string longer than its field on the wire (a foreign encoder). */
    {
        uint8_t big[400];
        size_t at = 34;
        memcpy(big, buf, 34);
        big[at++] = 40;     /* slug field is 32: 31 bytes at most */
        memset(big + at, 'a', 40);
        at += 40;
        big[at++] = 0;
        big[at++] = 0;
        big[at++] = 0;
        CHECK(net_disc_dec_reply(big, at, &nonce, &o) != 0, "a string over its field");
    }

    /* Cut on encode; control bytes shown as '?'. */
    {
        struct net_disc_info l = d;
        memset(l.name, 'n', sizeof l.name - 1);
        l.name[sizeof l.name - 1] = 0;
        l.name[3] = '\n';
        len = net_disc_enc_reply(buf, sizeof buf, 1, &l);
        CHECK(len > 0 && net_disc_dec_reply(buf, len, &nonce, &o) == 0, "long name");
        CHECK(strlen(o.name) == sizeof o.name - 1 && o.name[3] == '?',
              "name '%s' cut and cleaned", o.name);
    }

    /* Random junk never decodes as either. */
    {
        unsigned s = 1;
        int bad = 0;
        for (int k = 0; k < 20000; k++) {
            size_t n = (size_t)(k % 300);
            for (size_t i = 0; i < n; i++) {
                s = s * 1103515245u + 12345u;
                tmp[i] = (uint8_t)(s >> 16);
            }
            bad += net_disc_dec_reply(tmp, n, &nonce, &o) == 0;
            bad += net_disc_dec_probe(tmp, n, &nonce) == 0;
        }
        CHECK(bad == 0, "%d random datagrams decoded", bad);
    }
}

static void test_compat(void)
{
    struct net_disc_info me = sample(), h = sample();
    char why[160];

    CHECK(net_disc_compat(&me, &h, why, sizeof why) == 1 && !why[0], "same build joins");
    h.title ^= 1;
    snprintf(h.slug, sizeof h.slug, "burnout-3");
    CHECK(!net_disc_compat(&me, &h, why, sizeof why) && strstr(why, "another game: burnout-3"),
          "other game: '%s'", why);
    h = sample();
    h.proto = 3;
    CHECK(!net_disc_compat(&me, &h, why, sizeof why) && strstr(why, "netplay version"),
          "other proto: '%s'", why);
    h = sample();
    h.xbe ^= 1;
    CHECK(!net_disc_compat(&me, &h, why, sizeof why) && strstr(why, "XBE"), "other xbe: '%s'",
          why);
    h = sample();
    snprintf(h.game, sizeof h.game, "deadbeef0000");
    CHECK(!net_disc_compat(&me, &h, why, sizeof why) && strstr(why, "host deadbeef0000")
              && strstr(why, "you a1df80c2ffee-dirty"),
          "other game build: '%s'", why);
    h = sample();
    snprintf(h.toolkit, sizeof h.toolkit, "x");
    CHECK(!net_disc_compat(&me, &h, why, sizeof why) && strstr(why, "toolkit"),
          "other toolkit: '%s'", why);
    h = sample();
    h.open = 0;
    CHECK(!net_disc_compat(&me, &h, why, sizeof why) && !strcmp(why, "full"), "full: '%s'", why);
    h = sample();
    h.instance = 1;
    snprintf(h.name, sizeof h.name, "other");
    h.port = 5000;
    CHECK(net_disc_compat(&me, &h, why, sizeof why) == 1, "name, port, instance not compared");
}

/* Browse until want hosts are listed or ms pass; the count. */
static int browse(net_disc_browser *b, int want, unsigned ms, struct net_disc_host *out)
{
    uint64_t end = now_ms() + ms;
    int n = 0;
    do {
        net_disc_browser_tick(b, now_ms());
        n = net_disc_browser_list(b, out, NET_DISC_HOSTS_MAX);
        if (n >= want)
            break;
        sleep_ms(10);
    } while (now_ms() < end);
    return n;
}

static void raw_send(uint16_t port, const void *p, size_t len)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    sendto(fd, p, len, 0, (struct sockaddr *)&a, sizeof a);
    close(fd);
}

static void test_loopback(void)
{
    struct net_disc_info d = sample();
    struct net_disc_host h[NET_DISC_HOSTS_MAX];
    char why[160];
    net_disc_responder *r, *r2;
    net_disc_browser *b;
    uint16_t port;
    uint32_t rep;
    int n;

    snprintf(d.name, sizeof d.name, "Loop host");
    d.port = 51234;
    r = net_disc_responder_start(0, &d, why, sizeof why);
    CHECK(r != NULL, "responder: %s", why);
    if (!r)
        return;
    port = net_disc_responder_port(r);
    CHECK(port != 0, "responder port");

    b = net_disc_browser_open(port, why, sizeof why);
    CHECK(b != NULL, "browser: %s", why);
    if (!b) {
        net_disc_responder_stop(r);
        return;
    }
    net_disc_browser_target(b, 0x7F000001u);
    n = browse(b, 1, 3000, h);
    CHECK(n == 1, "%d hosts listed over loopback", n);
    if (n == 1) {
        char a[64];
        net_addr_format(&h[0].addr, a, sizeof a);
        CHECK(!strcmp(a, "127.0.0.1:51234"), "host address %s", a);
        CHECK(same(&h[0].info, &d), "host info as sent");
    }
    rep = net_disc_responder_replies(r);
    CHECK(rep >= 1, "replies %u", rep);

    /* Junk to the responder: no reply. */
    {
        uint8_t junk[NET_DISC_PROBE_BYTES];
        memset(junk, 0x41, sizeof junk);
        raw_send(port, junk, sizeof junk);
        net_disc_enc_probe(junk, sizeof junk, 9);
        raw_send(port, junk, 20);           /* unpadded */
        junk[5] = NET_DISC_T_REPLY;
        raw_send(port, junk, sizeof junk);  /* a reply sent to a host */
        sleep_ms(300);
        CHECK(net_disc_responder_replies(r) == rep, "junk got %u replies",
              net_disc_responder_replies(r) - rep);
    }

    /* A burst of probes from one source: one reply. */
    {
        net_disc_browser *f = net_disc_browser_open(port, why, sizeof why);
        uint64_t t = 1000000;
        uint32_t before = net_disc_responder_replies(r);
        uint32_t lim = net_disc_responder_limited(r);
        net_disc_browser_target(f, 0x7F000001u);
        for (int i = 0; i < 20; i++, t += NET_DISC_PROBE_MS)
            net_disc_browser_tick(f, t);
        sleep_ms(300);
        CHECK(net_disc_responder_replies(r) - before == 1, "a burst of 20 got %u replies",
              net_disc_responder_replies(r) - before);
        CHECK(net_disc_responder_limited(r) - lim == 19, "%u limited",
              net_disc_responder_limited(r) - lim);
        net_disc_browser_close(f);
    }

    /* A second game on this machine shares the port. */
    r2 = net_disc_responder_start(port, &d, why, sizeof why);
    CHECK(r2 != NULL, "second responder on port %u: %s", port, why);
    net_disc_responder_stop(r2);

    /* Quiet: no more replies, and the browser drops the host. */
    net_disc_responder_quiet(r);
    sleep_ms(150);
    rep = net_disc_responder_replies(r);
    {
        net_disc_browser *c = net_disc_browser_open(port, why, sizeof why);
        net_disc_browser_target(c, 0x7F000001u);
        n = browse(c, 1, 1500, h);
        CHECK(n == 0, "a quiet host listed (%d)", n);
        net_disc_browser_close(c);
    }
    CHECK(net_disc_responder_replies(r) == rep, "quiet host replied");
    {
        uint64_t t = net_disc_browser_list(b, h, NET_DISC_HOSTS_MAX) == 1 ? h[0].seen_ms : 0;
        net_disc_browser_tick(b, t + NET_DISC_EXPIRE_MS - 100);
        CHECK(net_disc_browser_list(b, h, NET_DISC_HOSTS_MAX) == 1, "dropped too early");
        net_disc_browser_tick(b, t + NET_DISC_EXPIRE_MS);
        CHECK(net_disc_browser_list(b, h, NET_DISC_HOSTS_MAX) == 0, "kept past expiry");
    }
    net_disc_browser_close(b);
    net_disc_responder_stop(r);
    net_disc_responder_stop(NULL);
}

/* A reply nobody asked for: the wrong nonce, or a forged copy of a real
 * host's reply (its instance) from elsewhere, is not listed and moves no
 * row. */
static void test_nonce(void)
{
    struct net_disc_info d = sample();
    struct net_disc_host h[NET_DISC_HOSTS_MAX];
    uint8_t buf[NET_DISC_REPLY_MAX];
    char why[160];
    net_disc_browser *b = net_disc_browser_open(9 /* discard: nobody answers */, why,
                                                sizeof why);
    uint16_t bp;
    size_t len;
    int n;

    CHECK(b != NULL, "browser: %s", why);
    if (!b)
        return;
    bp = net_disc_browser_port(b);
    CHECK(bp != 0, "browser port");
    net_disc_browser_target(b, 0x7F000001u);
    /* Sent before any probe, so none can carry a nonce the browser used. */
    for (uint32_t k = 1; k <= 0x100; k <<= 1) {
        len = net_disc_enc_reply(buf, sizeof buf, 0xDEAD0000u + k, &d);
        raw_send(bp, buf, len);
    }
    sleep_ms(50);
    net_disc_browser_tick(b, 1000);
    n = net_disc_browser_list(b, h, NET_DISC_HOSTS_MAX);
    CHECK(n == 0, "%d unsolicited replies listed", n);
    net_disc_browser_close(b);
}

/* A host whose session port is the discovery port answers nothing, and its
 * session socket still binds that port (the responder's shared bind would
 * have taken it). */
static void test_port_clash(void)
{
    struct net_disc_info d = sample();
    char why[160];
    net_sock *s = net_sock_open(0, why, sizeof why);
    net_disc_responder *r;
    uint16_t p;

    CHECK(s != NULL, "probe socket: %s", why);
    if (!s)
        return;
    p = net_sock_port(s);
    net_sock_close(s);
    d.port = p;
    r = net_disc_host_responder(p, &d, why, sizeof why);
    CHECK(r == NULL && strstr(why, "discovery port"), "responder on the session's port: '%s'",
          why);
    net_disc_responder_stop(r);
    s = net_sock_open(p, why, sizeof why);
    CHECK(s != NULL, "session socket on %u after the skipped responder: %s", p, why);
    net_sock_close(s);

    /* Any other session port: the responder starts. */
    d.port = (uint16_t)(p == 47960 ? 47962 : 47960);
    r = net_disc_host_responder(p, &d, why, sizeof why);
    CHECK(r != NULL, "responder beside session port %u: %s", d.port, why);
    net_disc_responder_stop(r);
}

static void test_lan_source(void)
{
    static const struct { const char *ip; int lan; } c[] = {
        { "10.0.0.1", 1 },        { "10.255.255.255", 1 },  { "9.255.255.255", 0 },
        { "11.0.0.0", 0 },        { "172.16.0.1", 1 },      { "172.31.255.255", 1 },
        { "172.15.255.255", 0 },  { "172.32.0.0", 0 },      { "192.168" ".1.27", 1 },
        { "192.167.255.255", 0 }, { "192.169.0.0", 0 },     { "169.254.10.20", 1 },
        { "169.253.0.1", 0 },     { "169.255.0.1", 0 },     { "127.0.0.1", 1 },
        { "127.255.0.1", 1 },     { "128.0.0.1", 0 },       { "100.64.0.1", 1 },
        { "100.127.255.255", 1 }, { "100.63.255.255", 0 },  { "100.128.0.0", 0 },
        { "8.8.8.8", 0 },         { "1.1.1.1", 0 },         { "203.0.113.5", 0 },
        { "0.0.0.0", 0 },         { "255.255.255.255", 0 }, { "224.0.0.251", 0 },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        struct in_addr a;
        CHECK(inet_pton(AF_INET, c[i].ip, &a) == 1, "parse %s", c[i].ip);
        CHECK(net_disc_lan_source(a.s_addr) == c[i].lan, "%s: lan %d, want %d", c[i].ip,
              net_disc_lan_source(a.s_addr), c[i].lan);
    }
}

static void test_name(void)
{
    char n[64];
    net_disc_default_name(n, sizeof n);
    CHECK(n[0] && !strchr(n, '.'), "default name '%s'", n);
}

int main(void)
{
    test_wire();
    test_compat();
    test_name();
    test_loopback();
    test_nonce();
    test_port_clash();
    test_lan_source();
    printf("net_discover_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
