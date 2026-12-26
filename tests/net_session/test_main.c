/*
 * net_session ctest: two netplay peers in one process over loopback
 * (openspec coop-p1-lockstep, in the BLiNX 2 repo).
 *
 *   - the wire format: round trips, and what a peer must drop;
 *   - the settings compare and the delay rule;
 *   - a handshake with a save pack, the pack arriving whole;
 *   - a refusal naming the first differing setting, on both sides;
 *   - a link losing a quarter of each side's datagrams stays in step;
 *   - 3000 polls in step: both peers see the same two states every poll,
 *     each its own D polls late, and their hash windows match;
 *   - a forced desync: one byte of one peer's "RAM" changed, both freeze
 *     in the window that holds it, and the page vectors name its page;
 *   - a pulled cable: the lost note, then the end, then playing alone;
 *   - BYE ends the partner's session at once;
 *   - pause: the partner waits with "partner paused" and goes on after;
 *   - paced peers with the adaptive delay and the time sync on (openspec
 *     coop-pacing): a jittery host, a joiner starting late and hitching
 *     once; the delay rises, the ahead peer is told to slow and the late
 *     one to speed up, and both still see the same pair every poll.
 */
#include "net_proto.h"
#include "net_session.h"
#include "net_sock.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

/* ── a peer: its fake guest RAM and what the session told it ── */

#define PAGES 96
#define PAGE_BYTES 256

struct peer {
    int role;
    struct net_config c;
    net_session *s;
    char why[256];
    uint8_t ram[PAGES][PAGE_BYTES];
    int corrupt_at;             /* poll at which one byte is changed; -1 none */
    uint32_t polls;             /* to run */
    uint32_t stop_at;           /* stop polling here (0: run all) */
    /* Paced runs (coop-pacing): a poll every period_us, stretched by the
     * session's rate, its debt dropped after a wait (the det pacer's
     * rebase); jitter_us of noise until poll jitter_until (0: all run);
     * one hitch of hitch_us at poll hitch_at; start_us before the first.
     * The run notes the rate's extremes and this peer's own delay. */
    uint32_t period_us, jitter_us, jitter_until, hitch_at, hitch_us, start_us;
    int rate_max, rate_min, d_max, d_fell;
    uint8_t (*seen)[2][NET_PAD_BYTES];
    int rc_last, ended, frozen, desync_ev, lost_ev, wait_ev, paused_ev, ended_ev, peer_ev;
    char ended_why[256];
    pthread_mutex_t m;
};

static uint64_t page_hash(uint32_t page, void *user)
{
    struct peer *p = (struct peer *)user;
    return net_fnv64(p->ram[page], PAGE_BYTES, NET_FNV_INIT ^ page);
}

static void on_event(void *user, int ev, const char *text)
{
    struct peer *p = (struct peer *)user;
    pthread_mutex_lock(&p->m);
    switch (ev) {
    case NET_EV_DESYNC: p->desync_ev++; break;
    case NET_EV_LOST: p->lost_ev++; break;
    case NET_EV_PEER: p->peer_ev++; break;
    case NET_EV_WAITING:
        p->wait_ev++;
        if (strstr(text, "partner paused"))
            p->paused_ev++;
        break;
    case NET_EV_ENDED:
        p->ended_ev++;
        snprintf(p->ended_why, sizeof p->ended_why, "%s", text);
        break;
    default: break;
    }
    pthread_mutex_unlock(&p->m);
    if (getenv("NET_TEST_VERBOSE"))
        fprintf(stderr, "  [%s ev %d] %s\n", p->role == NET_HOST ? "host" : "join", ev, text);
}

/* The local pad for poll g: a different, repeatable state per role. */
static void local_state(int role, uint32_t g, uint8_t out[NET_PAD_BYTES])
{
    uint32_t x = g * 2654435761u ^ (uint32_t)(role + 1) * 40503u;
    for (int i = 0; i < NET_PAD_BYTES - 1; i++) {
        x = x * 1103515245u + 12345u;
        out[i] = (uint8_t)(x >> 16);
    }
    out[NET_PAD_BYTES - 1] = 1;
}

/* The "simulation": the poll's two states change the RAM the same way on
 * both peers. */
static void step_ram(struct peer *p, uint32_t g, uint8_t st[2][NET_PAD_BYTES])
{
    for (int k = 0; k < 4; k++) {
        uint32_t pg = (g * 7 + (uint32_t)k * 13) % PAGES;
        uint32_t off = (g * 31 + (uint32_t)k) % PAGE_BYTES;
        p->ram[pg][off] ^= st[k & 1][(g + (uint32_t)k) % NET_PAD_BYTES];
    }
}

static void *open_thread(void *arg)
{
    struct peer *p = (struct peer *)arg;
    p->s = net_session_open(&p->c, p->why, sizeof p->why);
    return NULL;
}

static void *poll_thread(void *arg)
{
    struct peer *p = (struct peer *)arg;
    uint8_t loc[NET_PAD_BYTES], out[2][NET_PAD_BYTES];

    for (uint32_t g = 0; g < p->polls; g++) {
        int rc;
        if (p->stop_at && g == p->stop_at)
            break;
        if (p->corrupt_at >= 0 && g == (uint32_t)p->corrupt_at)
            p->ram[40][7] ^= 0x5A;
        local_state(p->role, g, loc);
        rc = net_session_poll(p->s, g, loc, out);
        p->rc_last = rc;
        if (rc == NET_POLL_FROZEN) {
            p->frozen = 1;
            break;
        }
        if (rc == NET_POLL_ALONE) {
            p->ended = 1;
            break;
        }
        /* port 1 of the same poll reads the latch */
        {
            uint8_t again[2][NET_PAD_BYTES];
            net_session_poll(p->s, g, loc, again);
            if (memcmp(again, out, sizeof out) != 0) {
                fprintf(stderr, "FAIL: the second call of poll %u differs\n", g);
                g_fail++;
            }
        }
        memcpy(p->seen[g], out, sizeof out);
        step_ram(p, g, out);
    }
    return NULL;
}

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* A paced peer, as the det pacer and enhance_net drive one. */
static void *paced_thread(void *arg)
{
    struct peer *p = (struct peer *)arg;
    uint8_t loc[NET_PAD_BYTES], out[2][NET_PAD_BYTES];
    uint32_t rng = 99u + (uint32_t)p->role;
    uint64_t due;

    usleep(p->start_us);
    due = mono_us();
    for (uint32_t g = 0; g < p->polls; g++) {
        int rc, rate;
        uint64_t now = mono_us();
        if (now < due)
            usleep((useconds_t)(due - now));
        if (p->hitch_us && g == p->hitch_at)
            usleep(p->hitch_us);
        local_state(p->role, g / 7, loc);      /* held states, so a step down can come */
        rc = net_session_poll(p->s, g, loc, out);
        p->rc_last = rc;
        if (rc != NET_POLL_OK) {
            p->ended = 1;
            break;
        }
        memcpy(p->seen[g], out, sizeof out);
        step_ram(p, g, out);
        rate = net_session_pace_rate(p->s);
        if (rate > p->rate_max)
            p->rate_max = rate;
        if (rate < p->rate_min)
            p->rate_min = rate;
        {
            int d = net_session_delay(p->s);
            if (d < p->d_max)
                p->d_fell = 1;
            if (d > p->d_max)
                p->d_max = d;
        }
        rng = rng * 1103515245u + 12345u;
        /* kernel_guest_det.c's rebase: a wait drops the debt, not the
         * period in hand. */
        if (net_session_last_waited(p->s)) {
            uint64_t t = mono_us();
            if (t > due)
                due = t;
        }
        /* Zero-mean noise: both peers run the same speed on average. */
        due += (uint64_t)((int64_t)p->period_us + (int64_t)p->period_us * rate / 1000000
                          + (p->jitter_us && (!p->jitter_until || g < p->jitter_until)
                                 ? (int64_t)((rng >> 16) % p->jitter_us)
                                       - (int64_t)p->jitter_us / 2
                                 : 0));
    }
    return NULL;
}

static void peer_init(struct peer *p, int role, uint16_t port, const char *info)
{
    memset(p, 0, sizeof *p);
    pthread_mutex_init(&p->m, NULL);
    p->role = role;
    p->corrupt_at = -1;
    p->c.role = role;
    p->c.port = role == NET_HOST ? port : 0;
    net_addr_loopback(port, &p->c.peer);
    p->c.delay = 2;
    p->c.info = info;
    p->c.handshake_ms = 5000;
    p->c.window = 30;
    p->c.pages = PAGES;
    p->c.page_hash = page_hash;
    p->c.event = on_event;
    p->c.user = p;
    for (int i = 0; i < PAGES; i++)
        for (int j = 0; j < PAGE_BYTES; j++)
            p->ram[i][j] = (uint8_t)(i * 3 + j);
}

static void peer_free(struct peer *p)
{
    free(p->seen);
    p->seen = NULL;
}

/* An ephemeral port the host can bind on the wildcard address. The kernel
 * may hand out a port another process holds on one interface address only
 * (a server bound to one LAN address does that), which the host's own
 * wildcard bind then refuses; so bind the port as the host will, and draw
 * again when that fails. */
static uint16_t free_port(void)
{
    char why[128];
    for (int tries = 0; tries < 32; tries++) {
        net_sock *s = net_sock_open(0, why, sizeof why);
        uint16_t port = s ? net_sock_port(s) : 0;
        net_sock_close(s);
        if (!port)
            continue;
        net_sock *t = net_sock_open(port, why, sizeof why);
        if (t) {
            net_sock_close(t);
            return port;
        }
    }
    return 47999;
}

static int open_pair(struct peer *h, struct peer *j)
{
    pthread_t th, tj;
    pthread_create(&th, NULL, open_thread, h);
    usleep(20000);
    pthread_create(&tj, NULL, open_thread, j);
    pthread_join(th, NULL);
    pthread_join(tj, NULL);
    return h->s && j->s;
}

static void run_pair(struct peer *h, struct peer *j, uint32_t polls)
{
    pthread_t th, tj;
    h->polls = j->polls = polls;
    h->seen = calloc(polls, sizeof *h->seen);
    j->seen = calloc(polls, sizeof *j->seen);
    pthread_create(&th, NULL, poll_thread, h);
    pthread_create(&tj, NULL, poll_thread, j);
    pthread_join(th, NULL);
    pthread_join(tj, NULL);
}

/* ── the tests ── */

static void test_proto(void)
{
    uint8_t buf[NET_MAX_DATAGRAM], data[NET_BLOB_CHUNK];
    struct net_hdr h = { NET_T_INPUT, NET_F_PAUSED, 0x1122334455667788ull, 77 }, h2;
    struct net_input in, in2;
    struct net_blob b = { NET_BLOB_SAVES, 2500, 2, 2500 - 2048, data }, b2;
    struct net_small sm = { 0xDEADBEEFCAFEull, 9 }, sm2;
    char why[64];
    size_t n;

    memset(&in, 0, sizeof in);
    in.first = 1000;
    in.n = 8;
    for (int i = 0; i < 8; i++)
        local_state(0, 1000 + (uint32_t)i, in.states[i]);
    in.ack = 999;
    in.window = 33;
    in.hash = 0x0123456789ABCDEFull;
    in.slack_us = -123456;              /* the pace fields (coop-pacing D3, D4) */
    in.spread_100us = 61;
    in.delay = 3;
    in.pace_flags = NET_PACE_F_SLACK;
    n = net_enc_input(buf, sizeof buf, &h, &in);
    CHECK(n == NET_HDR_BYTES + 5 + 8 * NET_PAD_BYTES + 24, "input size %zu", n);
    CHECK(net_get_hdr(buf, n, &h2) == 0 && h2.type == NET_T_INPUT && h2.flags == NET_F_PAUSED
          && h2.session == h.session && h2.seq == 77, "header round trip");
    CHECK(net_dec_input(buf, n, &in2) == 0 && memcmp(&in, &in2, sizeof in) == 0,
          "input round trip");
    CHECK(net_dec_input(buf, n - 1, &in2) != 0, "a short input is dropped");
    buf[NET_HDR_BYTES + 5 + NET_PAD_BYTES - 1] = 7;
    CHECK(net_dec_input(buf, n, &in2) != 0, "a connected byte other than 0/1 is dropped");
    buf[4] = 9;
    CHECK(net_get_hdr(buf, n, &h2) != 0, "another protocol version is dropped");
    buf[4] = NET_PROTO_VERSION;
    buf[0] ^= 1;
    CHECK(net_get_hdr(buf, n, &h2) != 0, "another magic is dropped");

    for (int i = 0; i < NET_BLOB_CHUNK; i++)
        data[i] = (uint8_t)i;
    h.type = NET_T_BLOB;
    n = net_enc_blob(buf, sizeof buf, &h, &b);
    CHECK(n && net_dec_blob(buf, n, &b2) == 0 && b2.len == b.len && b2.chunk == 2
          && memcmp(b2.data, data, b.len) == 0, "blob round trip");
    b.chunk = 1;   /* a middle chunk must be full */
    n = net_enc_blob(buf, sizeof buf, &h, &b);
    CHECK(n && net_dec_blob(buf, n, &b2) != 0, "a short middle chunk is dropped");

    h.type = NET_T_HELLO;
    n = net_enc_small(buf, sizeof buf, &h, &sm);
    CHECK(net_dec_small(buf, n, &sm2) == 0 && sm2.a == sm.a && sm2.b == sm.b, "small round trip");
    n = net_enc_reason(buf, sizeof buf, &h, "bad\nkey");
    CHECK(net_dec_reason(buf, n, why, sizeof why) == 0 && strcmp(why, "bad key") == 0,
          "a reason loses its control bytes: '%s'", why);
}

static void test_info(void)
{
    char why[256];
    CHECK(net_info_diff("a=1\nb=2\n~name=x\n", "b=2\na=1\n~name=y\n", "host", "you", why,
                        sizeof why) == 0, "order and ~ lines do not matter");
    CHECK(net_info_diff("render.scale=1\n", "render.scale=2\n", "host", "you", why,
                        sizeof why) == 1 && strcmp(why, "render.scale: host 1, you 2") == 0,
          "diff: '%s'", why);
    CHECK(net_info_diff("a=1\n", "a=1\nmods.speed=on\n", "host", "you", why, sizeof why) == 1
          && strstr(why, "mods.speed") && strstr(why, "(none)"), "a key only one side has: '%s'",
          why);
    /* Each player's own render scale; the session's guest state
     * follows the larger, the same answer on both sides. */
    CHECK(net_info_diff("a=1\n~render.scale=1\n", "a=1\n~render.scale=3\n", "host", "you",
                        why, sizeof why) == 0, "the scale is not compared");
    CHECK(net_info_uint("a=1\n~render.scale=3\nb=2\n", "~render.scale", 65535) == 3,
          "the scale line is read");
    CHECK(net_info_uint("~render.scale=\n", "~render.scale", 65535) == 0
          && net_info_uint("~render.scale=2x\n", "~render.scale", 65535) == 0
          && net_info_uint("~render.scale=0\n", "~render.scale", 65535) == 0
          && net_info_uint("~render.scale=70000\n", "~render.scale", 65535) == 0
          && net_info_uint("~render.scale.x=4\n", "~render.scale", 65535) == 0
          && net_info_uint(NULL, "~render.scale", 65535) == 0,
          "empty, junk, 0, out-of-range, a longer key and no text read as none");
    CHECK(net_info_sim_scale("~render.scale=1\n", "~render.scale=3\n") == 3
          && net_info_sim_scale("~render.scale=3\n", "~render.scale=1\n") == 3,
          "the larger scale, whichever side has it");
    CHECK(net_info_sim_scale("~render.scale=12\n", "~render.scale=2\n") == NET_SIM_SCALE_MAX,
          "the session's scale stops at %u", NET_SIM_SCALE_MAX);
    /* R2: the visibility rule reads the asked and the drawn scales. */
    {
        static const char eq[] = "~render.scale=2\n~render.scale_drawn=2\n";
        CHECK(!net_info_scales_mixed(eq, eq), "same asked, same drawn: the GPUs' answers");
        CHECK(net_info_scales_mixed(eq, "~render.scale=3\n~render.scale_drawn=3\n")
              && net_info_scales_mixed("~render.scale=3\n~render.scale_drawn=3\n", eq),
              "asked differ, both ways");
        CHECK(net_info_scales_mixed("~render.scale=4\n~render.scale_drawn=3\n",
                                    "~render.scale=4\n~render.scale_drawn=4\n"),
              "asked equal, drawn differ (one fitted to its GPU)");
        CHECK(net_info_scales_mixed("~render.scale=4\n~render.scale_drawn=3\n",
                                    "~render.scale=4\n~render.scale_drawn=3\n"),
              "both fitted the same: a later refit may still part them");
        CHECK(net_info_scales_mixed(eq, "~render.scale=2\n")
              && net_info_scales_mixed("a=1\n", eq)
              && net_info_scales_mixed(eq, "~render.scale=2\n~render.scale_drawn=x\n")
              && net_info_scales_mixed(NULL, NULL),
              "a missing or junk line counts as mixed");
    }
    CHECK(net_info_sim_scale("a=1\n", "b=2\n") == 1
          && net_info_sim_scale("~render.scale=2\n", "b=2\n") == 2,
          "1 when neither says, the one that does otherwise");
    /* Each player's own aspect, the session's the wider. */
    {
        unsigned w = 0, h = 0;
        CHECK(net_info_aspect("~display.aspect=16:9\n", "~display.aspect", &w, &h) && w == 16
              && h == 9, "an aspect line reads as W:H");
        CHECK(net_info_aspect("~display.aspect=0:0\n", "~display.aspect", &w, &h) && w == 4
              && h == 3, "0:0 (stock) reads as 4:3");
        CHECK(!net_info_aspect("~display.aspect=16\n", "~display.aspect", &w, &h)
              && !net_info_aspect("~display.aspect=16:0\n", "~display.aspect", &w, &h)
              && !net_info_aspect("~display.aspect=16:x\n", "~display.aspect", &w, &h)
              && !net_info_aspect("~display.aspect=70000:9\n", "~display.aspect", &w, &h)
              && !net_info_aspect("a=1\n", "~display.aspect", &w, &h),
              "no colon, a zero side, junk, out of range and no line read as none");
        net_info_sim_aspect("~display.aspect=4:3\n", "~display.aspect=16:9\n", &w, &h);
        CHECK(w == 16 && h == 9, "the wider: 16:9 over 4:3");
        net_info_sim_aspect("~display.aspect=16:9\n", "~display.aspect=4:3\n", &w, &h);
        CHECK(w == 16 && h == 9, "whichever side has it");
        net_info_sim_aspect("~display.aspect=32:18\n", "~display.aspect=16:9\n", &w, &h);
        CHECK(w == 16 && h == 9, "a tie: the smaller numbers");
        net_info_sim_aspect("~display.aspect=16:9\n", "~display.aspect=32:18\n", &w, &h);
        CHECK(w == 16 && h == 9, "a tie either way round");
        net_info_sim_aspect("a=1\n", "b=1\n", &w, &h);
        CHECK(w == 4 && h == 3, "4:3 when neither says");
        net_info_sim_aspect("a=1\n", "~display.aspect=21:9\n", &w, &h);
        CHECK(w == 21 && h == 9, "the one that does otherwise");
        CHECK(!net_info_aspects_mixed("~display.aspect=16:9\n", "~display.aspect=32:18\n"),
              "equal ratios are not mixed");
        CHECK(net_info_aspects_mixed("~display.aspect=16:9\n", "~display.aspect=16:10\n")
              && net_info_aspects_mixed("~display.aspect=16:10\n", "~display.aspect=16:9\n"),
              "different ratios are, both ways");
        CHECK(net_info_aspects_mixed("~display.aspect=16:9\n", "a=1\n")
              && net_info_aspects_mixed(NULL, NULL), "a missing line counts as mixed");
        net_info_sim_aspect("~display.aspect=32:9\n", "~display.aspect=16:9\n", &w, &h);
        CHECK(w == NET_SIM_ASPECT_MAX_W && h == NET_SIM_ASPECT_MAX_H,
              "the session's aspect stops at %u:%u", NET_SIM_ASPECT_MAX_W, NET_SIM_ASPECT_MAX_H);
        net_info_sim_aspect("~display.aspect=4:3\n", "~display.aspect=21:9\n", &w, &h);
        CHECK(w == 21 && h == 9, "21:9 itself is kept");
        CHECK(!net_info_line_differs("~display.hud_margin=8\n", "x=1\n~display.hud_margin=8\n",
                                     "~display.hud_margin"),
              "the same HUD line, wherever it sits, does not differ");
        CHECK(net_info_line_differs("~display.hud_margin=8\n", "~display.hud_margin=80\n",
                                    "~display.hud_margin")
              && net_info_line_differs("~display.hud_margin=8\n", "a=1\n", "~display.hud_margin")
              && net_info_line_differs("a=1\n", "~display.hud_margin=8\n", "~display.hud_margin")
              && net_info_line_differs(NULL, NULL, "~display.hud_margin"),
              "another value, or a missing line on either side, differs");
    }
    {
        char why[256];
        CHECK(net_info_diff("render.own_aspect=1\n", "a=1\n", "host", "you", why, sizeof why)
              && strstr(why, "same build") != NULL, "a build without the opt-in gets a plain reason");
    }
    CHECK(net_info_diff("render.backend_class=gpu\n", "render.backend_class=cpu\n", "host",
                        "joiner", why, sizeof why) == 1
          && strstr(why, "CPU rasteriser") && strstr(why, "host gpu, joiner cpu"),
          "a GPU peer refuses a CPU one, saying why: '%s'", why);
    CHECK(net_delay_for_rtt(60, 0, 33) == 2 && net_delay_for_rtt(120, 0, 33) == 3
          && net_delay_for_rtt(2, 0, 33) == 2 && net_delay_for_rtt(0, 0, 33) == 1,
          "the spike's delay rule: 60 ms -> 2, 120 ms -> 3");
}

static const char *k_info = "proto=1\ntoolkit=abc\nrender.scale=1\n~host=mac\n";

static void test_handshake_and_saves(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    static uint8_t pack[50000];
    const uint8_t *got;
    uint32_t len = 0;

    for (size_t i = 0; i < sizeof pack; i++)
        pack[i] = (uint8_t)(i * 7 + (i >> 9));
    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, "proto=1\ntoolkit=abc\nrender.scale=1\n~host=pc\n");
    h.c.saves = pack;
    h.c.saves_len = sizeof pack;
    CHECK(open_pair(&h, &j), "handshake: host '%s', joiner '%s'", h.why, j.why);
    if (h.s && j.s) {
        got = net_session_saves(j.s, &len);
        CHECK(got && len == sizeof pack && memcmp(got, pack, len) == 0,
              "the save pack arrives whole (%u bytes)", len);
        CHECK(net_session_id(h.s) == net_session_id(j.s), "one session id");
        CHECK(net_session_delay(j.s) == 2, "the joiner takes the host's delay");
        CHECK(strstr(net_session_peer_info(j.s), "~host=mac") != NULL, "peer info");
        /* LAN discovery goes quiet on it (net-lan-discovery). */
        CHECK(h.peer_ev == 1 && j.peer_ev == 0, "the pinned joiner told once, to the host"
              " (host %d, joiner %d)", h.peer_ev, j.peer_ev);
    }
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
}

static void test_refused(void)
{
    struct peer h, j;
    uint16_t port = free_port();

    peer_init(&h, NET_HOST, port, "proto=1\nrender.scale=2\n");
    peer_init(&j, NET_JOIN, port, "proto=1\nrender.scale=1\n");
    CHECK(!open_pair(&h, &j), "different settings refuse");
    CHECK(strstr(j.why, "render.scale: host 2") != NULL, "joiner's reason: '%s'", j.why);
    CHECK(strstr(h.why, "render.scale") != NULL, "host's reason: '%s'", h.why);
    net_session_close(h.s, "test");
    net_session_close(j.s, "test");
}

static void test_lockstep(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    const uint32_t N = 3000;
    struct net_status st;
    int bad = 0;

    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    if (!open_pair(&h, &j)) {
        CHECK(0, "lockstep handshake: '%s' '%s'", h.why, j.why);
        return;
    }
    run_pair(&h, &j, N);
    CHECK(!h.frozen && !j.frozen && !h.ended && !j.ended, "no freeze, no end (rc %d %d)",
          h.rc_last, j.rc_last);
    for (uint32_t g = 0; g < N && bad < 5; g++) {
        uint8_t exp[2][NET_PAD_BYTES];
        if (memcmp(h.seen[g], j.seen[g], sizeof exp) != 0) {
            CHECK(0, "poll %u: the peers saw different states", g);
            bad++;
            continue;
        }
        if (g < 2) {
            memset(exp, 0, sizeof exp);
            exp[0][NET_PAD_BYTES - 1] = exp[1][NET_PAD_BYTES - 1] = 1;
        } else {
            local_state(NET_HOST, g - 2, exp[0]);
            local_state(NET_JOIN, g - 2, exp[1]);
        }
        if (memcmp(h.seen[g], exp, sizeof exp) != 0) {
            CHECK(0, "poll %u: not each side's state from 2 polls before", g);
            bad++;
        }
    }
    CHECK(memcmp(h.ram, j.ram, sizeof h.ram) == 0, "the two RAMs end equal");
    net_session_status(h.s, &st);
    CHECK(st.windows_ok >= N / 30 - 3, "hash windows matched: %u", st.windows_ok);
    {
        uint32_t polls = 0;
        const uint8_t *log = net_session_inputs(j.s, &polls);
        CHECK(polls == N && log && memcmp(log + (size_t)100 * 2 * NET_PAD_BYTES, h.seen[100],
                                          2 * NET_PAD_BYTES) == 0, "the input log: %u", polls);
    }
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
    peer_free(&h);
    peer_free(&j);
}

/* One paced run: lockstep is checked every time (CHECK); what depends on
 * the wall clock (a loaded host can starve the threads) is returned, 1
 * when it held, with why in why. */
static int paced_run(int loss_pct, char *why, size_t why_n)
{
    struct peer h, j;
    uint16_t port = free_port();
    /* With loss the resends keep the arrivals spread, so the delay need not
     * come down: that run checks the lockstep only, and is shorter. */
    const uint32_t N = loss_pct ? 700 : 1500;
    char sh[512], sj[512];
    pthread_t th, tj;
    int bad = 0, ok = 1;

    why[0] = 0;
    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    h.c.delay = 1;
    h.c.delay_auto = 1;
    if (!open_pair(&h, &j)) {
        CHECK(0, "paced handshake: '%s' '%s'", h.why, j.why);
        return 1;
    }
    if (loss_pct) {
        net_session_test_loss(h.s, loss_pct);
        net_session_test_loss(j.s, loss_pct);
    }
    h.polls = j.polls = N;
    h.seen = calloc(N, sizeof *h.seen);
    j.seen = calloc(N, sizeof *j.seen);
    h.period_us = j.period_us = 8000;
    h.jitter_us = 16000;                    /* the host's frames vary: spread */
    h.jitter_until = 600;                   /* then calm: the delay comes down */
    j.start_us = 30000;                     /* the joiner starts behind */
    j.hitch_at = 400;
    j.hitch_us = 150000;
    pthread_create(&th, NULL, paced_thread, &h);
    pthread_create(&tj, NULL, paced_thread, &j);
    pthread_join(th, NULL);
    pthread_join(tj, NULL);
    CHECK(!h.ended && !j.ended, "paced (loss %d%%): no end (rc %d %d)", loss_pct, h.rc_last,
          j.rc_last);
    for (uint32_t g = 0; g < N && bad < 5; g++)
        if (memcmp(h.seen[g], j.seen[g], sizeof h.seen[0]) != 0) {
            CHECK(0, "paced (loss %d%%) poll %u: the peers saw different states", loss_pct, g);
            bad++;
        }
    CHECK(memcmp(h.ram, j.ram, sizeof h.ram) == 0, "paced (loss %d%%): the two RAMs end equal",
          loss_pct);
    net_session_pace_summary(h.s, sh, sizeof sh);
    net_session_pace_summary(j.s, sj, sizeof sj);
    if (getenv("NET_TEST_VERBOSE"))
        fprintf(stderr, "  loss %d%%: delay max %d fell %d\n  host: %s\n  join: %s\n", loss_pct,
                j.d_max, j.d_fell, sh, sj);
    if (loss_pct)
        ;
    else if (!(strstr(sj, "auto") && j.d_max > 1))
        ok = 0, snprintf(why, why_n, "the joiner's delay never rose: %s", sj);
    else if (!j.d_fell)
        ok = 0, snprintf(why, why_n, "the joiner's delay never came down: %s", sj);
    else if (h.rate_max <= 0)
        ok = 0, snprintf(why, why_n, "the host, ahead, was never slowed: max %d", h.rate_max);
    else if (j.rate_min >= 0)
        ok = 0, snprintf(why, why_n, "the joiner, behind, never sped up: min %d", j.rate_min);
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
    peer_free(&h);
    peer_free(&j);
    return ok;
}

/* Paced peers with adaptive delay: the joiner's delay rises with the
 * host's jitter and comes back down in the calm after it, the time sync
 * slows the peer ahead and speeds the one behind, and the pads stay in
 * step; then a fifth of each side's datagrams lost, with the delay moving
 * as it will (it is sender-local, so loss cannot split the peers). The
 * timing checks get a second try: a busy host can starve these threads. */
static void test_paced(void)
{
    static const int loss[2] = { 0, 20 };
    for (int i = 0; i < 2; i++) {
        char why[640];
        int ok = paced_run(loss[i], why, sizeof why);
        if (!ok) {
            fprintf(stderr, "  paced (loss %d%%): %s; once more\n", loss[i], why);
            ok = paced_run(loss[i], why, sizeof why);
        }
        CHECK(ok, "paced (loss %d%%): %s", loss[i], why);
    }
}

static void test_lossy(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    const uint32_t N = 1500;

    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    if (!open_pair(&h, &j)) {
        CHECK(0, "lossy handshake");
        return;
    }
    /* A quarter of each side's datagrams lost: the 8-state history and the
     * keepalive resend carry the lockstep through. */
    net_session_test_loss(h.s, 25);
    net_session_test_loss(j.s, 25);
    run_pair(&h, &j, N);
    CHECK(!h.frozen && !j.frozen && !h.ended && !j.ended, "lossy: no freeze or end");
    CHECK(memcmp(h.seen[N - 1], j.seen[N - 1], sizeof h.seen[0]) == 0
          && memcmp(h.ram, j.ram, sizeof h.ram) == 0, "lossy: still in step");
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
    peer_free(&h);
    peer_free(&j);
}

static void test_desync(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    struct net_desync dh, dj;
    int diff_pages = 0, diff_40 = 0;

    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    j.corrupt_at = 500;
    if (!open_pair(&h, &j)) {
        CHECK(0, "desync handshake");
        return;
    }
    run_pair(&h, &j, 2000);
    CHECK(h.frozen && j.frozen, "both freeze (%d %d)", h.frozen, j.frozen);
    for (int i = 0; i < 400 && (!h.desync_ev || !j.desync_ev); i++)
        usleep(10000);
    CHECK(h.desync_ev == 1 && j.desync_ev == 1, "one report each (%d %d)", h.desync_ev,
          j.desync_ev);
    if (net_session_desync_info(h.s, &dh) == 0 && net_session_desync_info(j.s, &dj) == 0) {
        /* Page 40 is hashed at polls p % 30 == 10: the byte changed at 500
         * shows in the window of polls 510-539, window 17. */
        CHECK(dh.window == 17 && dj.window == 17, "window %u / %u (polls %u-%u)", dh.window,
              dj.window, dh.first_poll, dh.last_poll);
        CHECK(dh.mine && dh.theirs && dj.mine && dj.theirs, "both page vectors on both sides");
        if (dh.mine && dh.theirs) {
            for (uint32_t i = 0; i < dh.pages; i++)
                if (dh.mine[i] != dh.theirs[i]) {
                    diff_pages++;
                    diff_40 += i == 40;
                }
            CHECK(diff_40 == 1, "the changed page is named (%d pages differ)", diff_pages);
        }
    } else
        CHECK(0, "desync info");
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
    peer_free(&h);
    peer_free(&j);
}

static void test_desync_event(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    uint8_t loc[NET_PAD_BYTES], out[2][NET_PAD_BYTES];

    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    if (!open_pair(&h, &j)) {
        CHECK(0, "guess handshake");
        return;
    }
    net_session_desync(h.s, "occlusion result guessed");
    usleep(200000);     /* poll 0 needs no packet: let the DESYNC land first */
    local_state(NET_JOIN, 0, loc);
    CHECK(net_session_poll(j.s, 0, loc, out) == NET_POLL_FROZEN,
          "the partner of a guess freezes too");
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
}

static void *mute_after(void *arg)
{
    struct peer *j = (struct peer *)arg;
    usleep(300000);
    net_session_test_loss(j->s, 100);
    return NULL;
}

static void test_pulled_cable(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    pthread_t tm, th;

    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    h.c.lost_note_ms = 150;
    h.c.lost_end_ms = 900;
    h.c.wait_note_ms = 50;
    if (!open_pair(&h, &j)) {
        CHECK(0, "cable handshake");
        return;
    }
    /* The joiner polls a little and then its cable goes: no BYE, no
     * keepalive. The host polls on alone. */
    j.polls = 50;
    j.seen = calloc(50, sizeof *j.seen);
    h.polls = 100000;
    h.seen = calloc(100000, sizeof *h.seen);
    pthread_create(&th, NULL, poll_thread, &h);
    poll_thread(&j);
    pthread_create(&tm, NULL, mute_after, &j);
    pthread_join(tm, NULL);
    pthread_join(th, NULL);
    CHECK(h.ended && h.rc_last == NET_POLL_ALONE, "the host plays alone (rc %d)", h.rc_last);
    CHECK(h.lost_ev >= 1, "the lost note showed (%d)", h.lost_ev);
    CHECK(h.ended_ev == 1 && strstr(h.ended_why, "connection lost"), "ended: '%s'",
          h.ended_why);
    {
        struct net_status st;
        net_session_status(h.s, &st);
        CHECK(st.end_kind == NET_END_LOST, "a lost link is no clean end (%d)", st.end_kind);
    }
    {
        uint8_t loc[NET_PAD_BYTES], out[2][NET_PAD_BYTES];
        local_state(NET_HOST, 7, loc);
        CHECK(net_session_poll(h.s, 99999, loc, out) == NET_POLL_ALONE
              && memcmp(out[0], loc, NET_PAD_BYTES) == 0 && out[1][NET_PAD_BYTES - 1] == 0,
              "alone: own pad at once, the partner's port unplugged");
    }
    net_session_close(j.s, NULL);
    net_session_close(h.s, "test");
    peer_free(&h);
    peer_free(&j);
}

static void test_bye(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    pthread_t th;

    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    if (!open_pair(&h, &j)) {
        CHECK(0, "bye handshake");
        return;
    }
    h.polls = 100000;
    h.seen = calloc(100000, sizeof *h.seen);
    pthread_create(&th, NULL, poll_thread, &h);
    usleep(100000);
    net_session_close(j.s, "window closed");
    j.s = NULL;
    pthread_join(th, NULL);
    CHECK(h.ended && strstr(h.ended_why, "window closed"), "BYE ends the host: '%s'",
          h.ended_why);
    net_session_close(h.s, "test");
    peer_free(&h);
}

/* Leaving from the menu: the partner hears why, this side plays alone. */
static void test_leave(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    pthread_t th;
    uint8_t loc[NET_PAD_BYTES], out[2][NET_PAD_BYTES];

    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    if (!open_pair(&h, &j)) {
        CHECK(0, "leave handshake");
        return;
    }
    h.polls = 100000;
    h.seen = calloc(100000, sizeof *h.seen);
    pthread_create(&th, NULL, poll_thread, &h);
    usleep(1300000);
    {
        struct net_status st;
        net_session_status(j.s, &st);
        CHECK(st.rtt_ms >= 0, "the joiner measures the round trip while playing: %d", st.rtt_ms);
    }
    net_session_leave(j.s, "left from the menu");
    memset(loc, 0, sizeof loc);
    CHECK(net_session_poll(j.s, 0, loc, out) == NET_POLL_ALONE, "after leave the poll plays alone");
    pthread_join(th, NULL);
    CHECK(h.ended && strstr(h.ended_why, "left from the menu"), "leave ends the host: '%s'",
          h.ended_why);
    CHECK(j.ended_ev && strstr(j.ended_why, "you left"), "leave ends the joiner: '%s'",
          j.ended_why);
    {
        struct net_status hs, js;
        net_session_status(h.s, &hs);
        net_session_status(j.s, &js);
        CHECK(js.end_kind == NET_END_LEFT && hs.end_kind == NET_END_BYE,
              "end kinds: joiner %d (left), host %d (bye)", js.end_kind, hs.end_kind);
    }
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
    peer_free(&h);
    peer_free(&j);
}

static void test_pause(void)
{
    struct peer h, j;
    uint16_t port = free_port();
    pthread_t th;
    uint8_t loc[NET_PAD_BYTES], out[2][NET_PAD_BYTES];
    uint32_t g;

    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    h.c.wait_note_ms = 50;
    h.c.window = j.c.window = 0;    /* the joiner below runs no simulation */
    if (!open_pair(&h, &j)) {
        CHECK(0, "pause handshake");
        return;
    }
    /* The joiner pauses at once: the host's poll 2 needs its poll 0. */
    net_session_pause(j.s, 1);
    h.polls = 40;
    h.seen = calloc(40, sizeof *h.seen);
    pthread_create(&th, NULL, poll_thread, &h);
    usleep(400000);
    CHECK(h.paused_ev >= 1, "the host says the partner paused (%d)", h.paused_ev);
    net_session_pause(j.s, 0);
    for (g = 0; g < 40; g++) {
        local_state(NET_JOIN, g, loc);
        if (net_session_poll(j.s, g, loc, out) != NET_POLL_OK)
            break;
    }
    pthread_join(th, NULL);
    CHECK(g == 40 && !h.ended && !h.frozen, "both go on after resume (%u)", g);
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
    peer_free(&h);
}


/* A third socket floods HELLOs at the host (a spoofed or hostile source
 * that never echoes the sid): the host answers it but pins only the real
 * joiner, which echoes the sid, and the session runs.
 *
 * With reflect set, it also plays the reflection attack: it learns a sid
 * from the HELLO_ACK to its own HELLOs, then sends, from a second socket
 * standing for a spoofed victim address it cannot read, a HELLO and a
 * packet carrying that sid. With one sid for every candidate the victim
 * got pinned; each candidate's own sid must refuse it. */
struct spoof {
    uint16_t port, own, victim;
    volatile int stop;
    int reflect, sent, acks, reflected;
};

static void *spoof_thread(void *arg)
{
    struct spoof *sp = (struct spoof *)arg;
    char why[128];
    net_sock *k = net_sock_open(0, why, sizeof why);
    net_sock *v = sp->reflect ? net_sock_open(0, why, sizeof why) : NULL;
    struct net_addr to;
    uint8_t p[64], in[2048];
    uint64_t learned = 0;
    if (!k)
        return NULL;
    sp->own = net_sock_port(k);
    if (v)
        sp->victim = net_sock_port(v);
    net_addr_loopback(sp->port, &to);
    while (!sp->stop) {
        struct net_hdr h = { NET_T_HELLO, 0, 0, (uint32_t)sp->sent };
        struct net_small sm = { 0x5bad5bad5badull, 0 };
        struct net_addr from;
        size_t len = net_enc_small(p, sizeof p, &h, &sm);
        net_sock_send(k, &to, p, len);
        sp->sent++;
        int n;
        while ((n = net_sock_recv(k, &from, in, sizeof in, 20)) > 0) {
            struct net_hdr rh;
            struct net_small rs;
            if (net_get_hdr(in, (size_t)n, &rh) == 0 && rh.type == NET_T_HELLO_ACK) {
                sp->acks++;
                if (net_dec_small(in, (size_t)n, &rs) == 0)
                    learned = rs.a;
            }
        }
        if (v && learned) {
            /* "From the victim": its HELLO, then the learned sid. */
            struct net_hdr vh = { NET_T_HELLO, 0, 0, 0 };
            struct net_small vs = { 0x71c71c71c71cull, 0 };
            struct net_hdr ph = { NET_T_PING, 0, learned, 1 };
            struct net_small ps = { 1, 0 };
            net_sock_send(v, &to, p, net_enc_small(p, sizeof p, &vh, &vs));
            net_sock_send(v, &to, p, net_enc_small(p, sizeof p, &ph, &ps));
            sp->reflected++;
        }
    }
    net_sock_close(v);
    net_sock_close(k);
    return NULL;
}

static void spoofed_hello(int reflect)
{
    struct peer h, j;
    struct spoof sp;
    pthread_t ts;
    uint16_t port = free_port();

    memset(&sp, 0, sizeof sp);
    sp.port = port;
    sp.reflect = reflect;
    peer_init(&h, NET_HOST, port, k_info);
    peer_init(&j, NET_JOIN, port, k_info);
    h.c.handshake_ms = 8000;
    j.c.handshake_ms = 8000;
    {
        pthread_t th, tj;
        pthread_create(&th, NULL, open_thread, &h);
        usleep(20000);
        pthread_create(&ts, NULL, spoof_thread, &sp);
        usleep(300000);         /* the spoofer's HELLOs come first */
        pthread_create(&tj, NULL, open_thread, &j);
        pthread_join(th, NULL);
        pthread_join(tj, NULL);
    }
    sp.stop = 1;
    pthread_join(ts, NULL);
    CHECK(h.s && j.s, "the joiner gets in past a HELLO flood: host '%s', joiner '%s'", h.why,
          j.why);
    if (h.s) {
        struct net_addr a;
        net_session_peer_addr(h.s, &a);
        CHECK(a.port != sp.own && a.port != sp.victim,
              "the host pinned the joiner, not the flooder or its victim (port %u)",
              (unsigned)a.port);
    }
    CHECK(sp.sent > 5 && sp.acks > 0, "the flooder was answered, not pinned (%d sent, %d acks)",
          sp.sent, sp.acks);
    if (reflect)
        CHECK(sp.reflected > 5, "the reflection was tried (%d times)", sp.reflected);
    if (h.s && j.s) {
        run_pair(&h, &j, 300);
        CHECK(h.rc_last == NET_POLL_OK && j.rc_last == NET_POLL_OK, "the session runs after");
    }
    net_session_close(j.s, "test");
    net_session_close(h.s, "test");
    peer_free(&h);
    peer_free(&j);
}

/* No CSPRNG (the seam): a joiner refuses to open and a host answers no
 * HELLO, rather than run a session on a guessable id. */
static void test_random_fail(void)
{
    struct peer h, j;
    struct spoof sp;
    pthread_t th, ts;
    uint16_t port = free_port();

    net_session_test_random_fail(1);
    peer_init(&j, NET_JOIN, port, k_info);
    j.s = net_session_open(&j.c, j.why, sizeof j.why);
    CHECK(!j.s && strstr(j.why, "random source"), "a joiner without randomness: '%s'", j.why);
    memset(&sp, 0, sizeof sp);
    sp.port = port;
    peer_init(&h, NET_HOST, port, k_info);
    h.c.handshake_ms = 1500;
    pthread_create(&th, NULL, open_thread, &h);
    usleep(20000);
    pthread_create(&ts, NULL, spoof_thread, &sp);
    pthread_join(th, NULL);
    sp.stop = 1;
    pthread_join(ts, NULL);
    net_session_test_random_fail(0);
    CHECK(!h.s && sp.sent > 5 && sp.acks == 0,
          "a host without randomness answers no HELLO (%d sent, %d acks, host '%s')", sp.sent,
          sp.acks, h.why);
}

static void test_spoofed_hello(void)
{
    spoofed_hello(0);
    spoofed_hello(1);
}

int main(void)
{
    setvbuf(stderr, NULL, _IONBF, 0);
    test_proto();
    test_info();
    test_handshake_and_saves();
    test_refused();
    test_lockstep();
    test_lossy();
    test_paced();
    test_desync();
    test_desync_event();
    test_pulled_cable();
    test_bye();
    test_leave();
    test_pause();
    test_spoofed_hello();
    test_random_fail();
    printf("net_session: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
