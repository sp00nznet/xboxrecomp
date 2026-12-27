/*
 * net_session.c - see net_session.h.
 */
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <bcrypt.h>
#else
#  include <pthread.h>
#  include <time.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <sys/random.h>     /* getentropy */
#  endif
#endif

#include "net_session.h"
#include "../platform/host_thread.h"
#include "net_pace.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Threads and time, kept local so the library needs only libc ── */

#ifdef _WIN32
typedef CRITICAL_SECTION net_mutex;
typedef CONDITION_VARIABLE net_cond;
static void mx_init(net_mutex *m) { InitializeCriticalSection(m); }
static void mx_free(net_mutex *m) { DeleteCriticalSection(m); }
static void mx_lock(net_mutex *m) { EnterCriticalSection(m); }
static void mx_unlock(net_mutex *m) { LeaveCriticalSection(m); }
static void cv_init(net_cond *c) { InitializeConditionVariable(c); }
static void cv_free(net_cond *c) { (void)c; }
static void cv_wake(net_cond *c) { WakeAllConditionVariable(c); }
static void cv_wait(net_cond *c, net_mutex *m, unsigned ms) { SleepConditionVariableCS(c, m, ms); }
static uint64_t now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / (f.QuadPart / 1000));
}
static uint64_t now_us(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    /* Whole seconds and the rest apart: QuadPart * 1e6 can overflow. */
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000u
         + (uint64_t)(c.QuadPart % f.QuadPart) * 1000000u / (uint64_t)f.QuadPart;
}
typedef HANDLE net_thread;
static DWORD WINAPI thread_trampoline(LPVOID p);
#else
typedef pthread_mutex_t net_mutex;
typedef pthread_cond_t net_cond;
static void mx_init(net_mutex *m) { pthread_mutex_init(m, NULL); }
static void mx_free(net_mutex *m) { pthread_mutex_destroy(m); }
static void mx_lock(net_mutex *m) { pthread_mutex_lock(m); }
static void mx_unlock(net_mutex *m) { pthread_mutex_unlock(m); }
static void cv_init(net_cond *c)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
#if !defined(__APPLE__)
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}
static void cv_free(net_cond *c) { pthread_cond_destroy(c); }
static void cv_wake(net_cond *c) { pthread_cond_broadcast(c); }
static void cv_wait(net_cond *c, net_mutex *m, unsigned ms)
{
#if defined(__APPLE__)
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    pthread_cond_timedwait_relative_np(c, m, &ts);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(c, m, &ts);
#endif
}
static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
typedef pthread_t net_thread;
#endif

/* ── The session ── */

#define RING            256     /* polls of states kept per side (>= 2 * D + 2) */
#define WINDOW_SEND     64      /* blob chunks in flight */
#define RESEND_MS       150     /* a blob chunk or a handshake packet again */
#define KEEPALIVE_MS    50      /* the latest INPUT again while nothing else went */
#define WAIT_RESEND_MS  10      /* ...and every 10 ms while a poll waits (coop-pacing D5) */
#define LONG_WAIT_US    250000  /* a wait this long restarts the slack windows */
#define SYNC_HOLD_MS    2000    /* ...and the rate stays 0 this long after it */
#define PEER_PACE_MS    1000    /* the partner's slack goes stale after this */
#define INPUT_LOG_MAX   (2u << 20)   /* polls kept for the report: 9 hours at 60 Hz */

struct blob_tx {
    uint8_t id;
    uint8_t *data;
    uint32_t total, chunks, acked_n;
    uint8_t *acked;
    uint64_t *sent_at;
    int active;
};

struct blob_rx {
    uint8_t id;
    uint8_t *data;
    uint32_t total, chunks, got_n;
    uint8_t *got;
    int done;
};

struct window {
    uint32_t w;                 /* the window's index + 1; 0 empty */
    uint64_t hash;
};

#define NET_CANDIDATES 8   /* HELLO sources the host answers, not yet pinned */

struct net_session {
    struct net_config c;
    char *info;                 /* ours, owned */
    net_sock *sock;
    net_mutex mx;
    net_cond cv;
    net_thread th;
    int th_up;
    volatile int stop;
    volatile int loss;          /* the ctest's lossy link, percent */
    uint32_t loss_rng;

    int state;                  /* NET_S_* */
    int hs_step;                /* the handshake's progress, below */
    char why[NET_REASON_MAX + 1];
    struct net_addr peer;
    int have_peer;              /* written once, release, after peer: recv_loop reads it unlocked */
    /* The host's candidate: the latest HELLO's source, answered but not
     * pinned until a packet from it echoes the sid HELLO_ACK carried (a
     * return-routability check: a spoofed source never sees the sid), and
     * dropped after 3 s without one. */
    /* sid: this candidate's own session id, sent only to its source and
     * taken on at the pin. One id for every candidate let a source learn
     * it from its own HELLO and then pin a spoofed address with it. */
    struct { struct net_addr a; uint64_t nonce, t, sid; int on; } cand[NET_CANDIDATES];
    int said_random;            /* the random-source failure, logged once */
    uint64_t sid;
    uint32_t seq;
    int delay;
    uint64_t last_rx, last_tx_input, t_open, t_hs_send, t_ping;
    int end_kind;               /* NET_END_*, once ENDED */
    uint8_t bye_pkt[NET_REASON_MAX + 64];   /* net_session_bye_now's, built at start */
    size_t bye_len;
    int rtt_ms;
    uint64_t nonce;

    /* handshake */
    struct blob_tx info_tx, saves_tx, pages_tx;
    struct blob_rx info_rx, saves_rx, pages_rx;
    int peer_ready, me_ready, start_acked;

    /* lockstep */
    uint8_t local[RING][NET_PAD_BYTES];
    uint8_t remote[RING][NET_PAD_BYTES];
    uint32_t local_newest;      /* polls queued locally: [0, local_newest) */
    uint32_t remote_have;       /* polls of the partner's held, contiguous */
    uint32_t peer_ack;          /* polls of ours the partner holds */
    uint32_t cur_poll;          /* the last poll handed out + 1; 0 none */
    uint8_t cur[2][NET_PAD_BYTES];
    int paused, peer_paused;
    uint32_t waits;
    uint64_t wait_ms;
    uint64_t t_wait0;           /* when the poll in flight began to wait; 0: none */
    uint8_t last_input_pkt[NET_MAX_DATAGRAM];
    size_t last_input_len;

    /* hash windows */
    uint64_t *acc;              /* this window's page hashes, in progress */
    uint32_t acc_hashed;        /* polls of the window hashed so far */
    uint64_t *vec[NET_WINDOWS_KEPT];   /* finished windows' page vectors */
    struct window mine[NET_WINDOWS_KEPT], theirs[NET_WINDOWS_KEPT];
    uint32_t windows_ok, last_checked;
    uint32_t mine_newest;       /* newest finished window + 1 */

    /* desync */
    struct net_desync ds;
    uint64_t *ds_theirs;
    /* The partner's PAGES, when it came before this side froze (it saw the
     * window first): kept for freeze_locked. */
    uint64_t *early_pages;
    uint32_t early_w;
    uint64_t ds_at;
    int ds_reported;

    /* pacing (coop-pacing D1-D5) */
    struct net_pace pace;
    uint64_t arr_us[RING];      /* when the partner's state for a poll came in */
    uint64_t tx_ms[RING];       /* when our state for a poll first went out */
    uint64_t t_poll_us;         /* the last poll's entry */
    int64_t poll_ema_us;        /* the poll interval, smoothed (EMA over 32) */
    struct net_pace_delay dh;   /* dh.d: the live delay of our own inputs */
    int delay_auto, delay_lo, delay_hi;
    int peer_slack_ok, peer_delay;
    int32_t peer_slack_us, peer_spread_us;
    uint64_t t_peer_pace;       /* ms: the partner's last pace fields */
    int slack_ok;
    int32_t slack_us, spread_us;
    volatile int rate_ppm;
    struct net_pace_sync sync;
    int last_waited;
    uint64_t sync_hold_until;   /* ms */
    int rtts[16], rtt_n;        /* the last round trips, for the p95 */
    struct net_pace_last last;

    /* the input log */
    uint8_t *log;
    uint32_t log_n, log_cap;
};

enum { HS_HELLO = 0, HS_INFO, HS_SAVES, HS_START, HS_DONE };

static void emit(net_session *s, int ev, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

static void emit(net_session *s, int ev, const char *fmt, ...)
{
    char buf[512];
    va_list ap;

    if (!s->c.event)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    s->c.event(s->c.user, ev, buf);
}

static void send_raw(net_session *s, const uint8_t *p, size_t len)
{
    if (s->loss) {
        s->loss_rng = s->loss_rng * 1103515245u + 12345u;
        if ((int)((s->loss_rng >> 16) % 100) < s->loss)
            return;
    }
    if (len && s->have_peer)
        net_sock_send(s->sock, &s->peer, p, len);
}

static struct net_hdr hdr(net_session *s, int type, int flags)
{
    struct net_hdr h;
    h.type = (uint8_t)type;
    h.flags = (uint8_t)flags;
    h.session = s->sid;
    h.seq = s->seq++;
    return h;
}

static void send_small(net_session *s, int type, uint64_t a, uint32_t b)
{
    uint8_t p[64];
    struct net_hdr h = hdr(s, type, 0);
    struct net_small sm = { a, b };
    send_raw(s, p, net_enc_small(p, sizeof p, &h, &sm));
}

static uint64_t random64(void);

/* The host's delay as HELLO_ACK and START carry it: D in the low byte, the
 * adaptive switch above it (coop-pacing D4), so one setting governs both. */
#define DELAY_AUTO_BIT 0x100u
static uint32_t delay_word(const net_session *s)
{
    return (uint32_t)s->delay | (s->delay_auto ? DELAY_AUTO_BIT : 0);
}

/* To a candidate, before any peer is pinned, under its own sid. */
static void send_small_to(net_session *s, const struct net_addr *to, uint64_t sid, int type,
                          uint64_t a, uint32_t b)
{
    uint8_t p[64];
    struct net_hdr h = hdr(s, type, 0);
    struct net_small sm = { a, b };
    h.session = sid;
    size_t len = net_enc_small(p, sizeof p, &h, &sm);
    if (len)
        net_sock_send(s->sock, to, p, len);
}

static void send_reason(net_session *s, int type, const char *why)
{
    uint8_t p[NET_MAX_DATAGRAM];
    struct net_hdr h = hdr(s, type, 0);
    send_raw(s, p, net_enc_reason(p, sizeof p, &h, why));
}

/* The handshake is over: the first D polls of each side are released and
 * connected on both, so the title's first polls need no packet. */
static void go_running_locked(net_session *s)
{
    if (s->state != NET_S_HANDSHAKE)
        return;
    {
        struct net_hdr h = hdr(s, NET_T_BYE, 0);
        s->bye_len = net_enc_reason(s->bye_pkt, sizeof s->bye_pkt, &h, "the game was closed");
    }
    for (int i = 0; i < s->delay; i++) {
        memset(s->local[i], 0, NET_PAD_BYTES);
        s->local[i][NET_PAD_BYTES - 1] = 1;
        memcpy(s->remote[i], s->local[i], NET_PAD_BYTES);
    }
    s->local_newest = (uint32_t)s->delay;
    s->remote_have = (uint32_t)s->delay;
    s->peer_ack = (uint32_t)s->delay;
    s->dh.d = s->delay_lo = s->delay_hi = s->delay;
    s->state = NET_S_RUNNING;
    s->hs_step = HS_DONE;
    s->last_rx = now_ms();
    cv_wake(&s->cv);
}

/* ── Blobs: chunks with acks, resent until acked ── */

static int blob_tx_start(struct blob_tx *b, uint8_t id, const uint8_t *data, uint32_t total)
{
    memset(b, 0, sizeof *b);
    b->id = id;
    b->total = total;
    b->chunks = total ? (total + NET_BLOB_CHUNK - 1) / NET_BLOB_CHUNK : 1;
    b->data = (uint8_t *)malloc(total ? total : 1);
    b->acked = (uint8_t *)calloc(b->chunks, 1);
    b->sent_at = (uint64_t *)calloc(b->chunks, sizeof *b->sent_at);
    if (!b->data || !b->acked || !b->sent_at)
        return -1;
    if (total)
        memcpy(b->data, data, total);
    b->active = 1;
    return 0;
}

static void blob_tx_free(struct blob_tx *b)
{
    free(b->data);
    free(b->acked);
    free(b->sent_at);
    memset(b, 0, sizeof *b);
}

static int blob_tx_done(const struct blob_tx *b) { return b->active && b->acked_n == b->chunks; }

static void blob_tx_pump(net_session *s, struct blob_tx *b, uint64_t now)
{
    uint32_t i, inflight = 0;
    uint8_t p[NET_MAX_DATAGRAM];

    if (!b->active || blob_tx_done(b))
        return;
    for (i = 0; i < b->chunks && inflight < WINDOW_SEND; i++) {
        struct net_blob bl;
        struct net_hdr h;
        if (b->acked[i])
            continue;
        inflight++;
        if (b->sent_at[i] && now - b->sent_at[i] < RESEND_MS)
            continue;
        bl.id = b->id;
        bl.total = b->total;
        bl.chunk = i;
        bl.len = (uint16_t)(i + 1 < b->chunks ? NET_BLOB_CHUNK : b->total - i * NET_BLOB_CHUNK);
        bl.data = b->data + (size_t)i * NET_BLOB_CHUNK;
        h = hdr(s, NET_T_BLOB, 0);
        send_raw(s, p, net_enc_blob(p, sizeof p, &h, &bl));
        b->sent_at[i] = now;
    }
}

static void blob_tx_ack(struct blob_tx *b, uint32_t chunk)
{
    if (b->active && chunk < b->chunks && !b->acked[chunk]) {
        b->acked[chunk] = 1;
        b->acked_n++;
    }
}

static void blob_rx_free(struct blob_rx *b)
{
    free(b->data);
    free(b->got);
    memset(b, 0, sizeof *b);
}

/* 1 when this chunk completed the blob. */
static int blob_rx_add(struct blob_rx *b, const struct net_blob *bl)
{
    if (b->done)
        return 0;
    if (!b->data) {
        b->id = bl->id;
        b->total = bl->total;
        b->chunks = bl->total ? (bl->total + NET_BLOB_CHUNK - 1) / NET_BLOB_CHUNK : 1;
        b->data = (uint8_t *)malloc(bl->total + 1);
        b->got = (uint8_t *)calloc(b->chunks, 1);
        if (!b->data || !b->got) {
            blob_rx_free(b);
            return 0;
        }
    }
    if (bl->total != b->total || bl->chunk >= b->chunks || b->got[bl->chunk])
        return 0;
    memcpy(b->data + (size_t)bl->chunk * NET_BLOB_CHUNK, bl->data, bl->len);
    b->got[bl->chunk] = 1;
    if (++b->got_n == b->chunks) {
        b->data[b->total] = 0;      /* a text blob reads as a string */
        b->done = 1;
        return 1;
    }
    return 0;
}

/* ── Info texts ── */

/* The value of key in a "key=value" text, or NULL; len gets its length. */
static const char *info_get(const char *t, const char *key, size_t klen, size_t *len)
{
    while (t && *t) {
        const char *e = strchr(t, '\n');
        size_t n = e ? (size_t)(e - t) : strlen(t);
        if (n > klen && t[klen] == '=' && memcmp(t, key, klen) == 0) {
            *len = n - klen - 1;
            return t + klen + 1;
        }
        t = e ? e + 1 : NULL;
    }
    return NULL;
}

static int info_diff_one(const char *a, const char *b, const char *an, const char *bn,
                         char *out, size_t n)
{
    const char *t = a;

    while (t && *t) {
        const char *e = strchr(t, '\n');
        size_t len = e ? (size_t)(e - t) : strlen(t);
        const char *eq = memchr(t, '=', len);
        if (eq && t[0] != '~' && t[0] != '#') {
            size_t klen = (size_t)(eq - t), vb = 0;
            const char *va = eq + 1, *v = info_get(b, t, klen, &vb);
            size_t la = len - klen - 1;
            if (!v || vb != la || memcmp(v, va, la) != 0) {
                static const char cls[] = "render.backend_class";
                static const char own[] = "render.own_aspect";
                const char *hint = klen == sizeof cls - 1 && !memcmp(t, cls, klen)
                    ? "one game draws on the GPU and the other with the CPU rasteriser,"
                      " which do not stay in step; set both to a GPU backend ("
                    : klen == sizeof own - 1 && !memcmp(t, own, klen)
                    ? "the two builds differ in whether each player keeps their own"
                      " aspect; update both players to the same build (" : "";
                snprintf(out, n, "%s%.*s: %s %.*s, %s %.*s%s", hint, (int)klen, t, an, (int)la,
                         va, bn, v ? (int)vb : 6, v ? v : "(none)", *hint ? ")" : "");
                return 1;
            }
        }
        t = e ? e + 1 : NULL;
    }
    return 0;
}

unsigned net_info_uint(const char *info, const char *key, unsigned max)
{
    size_t kl = strlen(key), vl = 0;
    const char *v = info_get(info, key, kl, &vl);
    unsigned long long x = 0;
    size_t i;

    if (!v || vl == 0 || vl > 10)
        return 0;
    for (i = 0; i < vl; i++) {
        if (v[i] < '0' || v[i] > '9')
            return 0;
        x = x * 10u + (unsigned)(v[i] - '0');
    }
    return x >= 1 && x <= max ? (unsigned)x : 0u;
}

unsigned net_info_sim_scale(const char *a, const char *b)
{
    unsigned x = net_info_uint(a, "~render.scale", NET_SCALE_LIMIT);
    unsigned y = net_info_uint(b, "~render.scale", NET_SCALE_LIMIT);
    unsigned s = x > y ? x : y;
    return s ? (s < NET_SIM_SCALE_MAX ? s : NET_SIM_SCALE_MAX) : 1u;
}

int net_info_scales_mixed(const char *a, const char *b)
{
    unsigned aa = net_info_uint(a, "~render.scale", NET_SCALE_LIMIT);
    unsigned ad = net_info_uint(a, "~render.scale_drawn", NET_SCALE_LIMIT);
    unsigned ba = net_info_uint(b, "~render.scale", NET_SCALE_LIMIT);
    unsigned bd = net_info_uint(b, "~render.scale_drawn", NET_SCALE_LIMIT);

    if (!aa || !ad || !ba || !bd)
        return 1;
    return aa != ba || ad != bd || ad != aa || bd != ba;
}

static void net_info_sim_aspect_uncapped(const char *a, const char *b, unsigned *w, unsigned *h);

static int parse_u16(const char *v, size_t n, unsigned *out)
{
    unsigned x = 0;
    if (n == 0 || n > 5)
        return 0;
    for (size_t i = 0; i < n; i++) {
        if (v[i] < '0' || v[i] > '9')
            return 0;
        x = x * 10u + (unsigned)(v[i] - '0');
    }
    if (x > 65535u)
        return 0;
    *out = x;
    return 1;
}

int net_info_aspect(const char *info, const char *key, unsigned *w, unsigned *h)
{
    size_t vl = 0, c;
    const char *v = info_get(info, key, strlen(key), &vl);
    unsigned x, y;

    if (!v)
        return 0;
    for (c = 0; c < vl && v[c] != ':'; c++)
        ;
    if (c == vl || !parse_u16(v, c, &x) || !parse_u16(v + c + 1, vl - c - 1, &y))
        return 0;
    if (!x && !y) {
        x = 4;
        y = 3;
    }
    if (!x || !y)
        return 0;
    *w = x;
    *h = y;
    return 1;
}

/* The session's aspect stops at 21:9 (NET_SIM_ASPECT_MAX_W:H): a 32:9
 * player would otherwise make the partner prepare a scene that wide. A side
 * past the cap then prepares less than its picture shows, which costs
 * pop-in at its edges, never a desync. */
void net_info_sim_aspect(const char *a, const char *b, unsigned *w, unsigned *h)
{
    net_info_sim_aspect_uncapped(a, b, w, h);
    if ((unsigned long long)*w * NET_SIM_ASPECT_MAX_H
            > (unsigned long long)NET_SIM_ASPECT_MAX_W * *h) {
        *w = NET_SIM_ASPECT_MAX_W;
        *h = NET_SIM_ASPECT_MAX_H;
    }
}

static void net_info_sim_aspect_uncapped(const char *a, const char *b, unsigned *w, unsigned *h)
{
    unsigned aw, ah, bw, bh;
    int ha = net_info_aspect(a, "~display.aspect", &aw, &ah);
    int hb = net_info_aspect(b, "~display.aspect", &bw, &bh);
    /* aw/ah against bw/bh, in integers (65535 squared fits 32 bits). */
    unsigned long long l, r;

    if (!ha && !hb) {
        *w = 4;
        *h = 3;
        return;
    }
    if (!ha || (hb && ((l = (unsigned long long)bw * ah) > (r = (unsigned long long)aw * bh)
                       || (l == r && bw + bh < aw + ah)))) {
        *w = bw;
        *h = bh;
    } else {
        *w = aw;
        *h = ah;
    }
}

int net_info_line_differs(const char *a, const char *b, const char *key)
{
    size_t kl = strlen(key), la = 0, lb = 0;
    const char *va = info_get(a, key, kl, &la), *vb = info_get(b, key, kl, &lb);

    return !va || !vb || la != lb || memcmp(va, vb, la) != 0;
}

int net_info_aspects_mixed(const char *a, const char *b)
{
    unsigned aw, ah, bw, bh;

    if (!net_info_aspect(a, "~display.aspect", &aw, &ah)
            || !net_info_aspect(b, "~display.aspect", &bw, &bh))
        return 1;
    return (unsigned long long)aw * bh != (unsigned long long)bw * ah;
}

int net_info_diff(const char *a, const char *b, const char *an, const char *bn,
                  char *out, size_t n)
{
    char tmp[NET_REASON_MAX + 1];

    if (info_diff_one(a, b, an, bn, out, n))
        return 1;
    /* A key only b has: say it from a's side as well. */
    if (info_diff_one(b, a, bn, an, tmp, sizeof tmp)) {
        snprintf(out, n, "%s", tmp);
        return 1;
    }
    return 0;
}

int net_delay_for_rtt(int rtt_ms, int jitter_ms, int frame_ms)
{
    int num = rtt_ms / 2 + jitter_ms, d;

    if (frame_ms <= 0)
        frame_ms = 33;
    if (num < 0)
        num = 0;
    d = (num + frame_ms - 1) / frame_ms + 1;
    return d < 1 ? 1 : d > NET_DELAY_MAX ? NET_DELAY_MAX : d;
}

/* ── State changes (lock held) ── */

static void fail_locked(net_session *s, const char *why)
{
    if (s->state == NET_S_HANDSHAKE) {
        s->state = NET_S_FAILED;
        snprintf(s->why, sizeof s->why, "%s", why);
        cv_wake(&s->cv);
    }
}

static void end_locked(net_session *s, int kind, const char *why, int *ended)
{
    if (s->state == NET_S_RUNNING) {
        s->state = NET_S_ENDED;
        s->end_kind = kind;
        snprintf(s->why, sizeof s->why, "%s", why);
        cv_wake(&s->cv);
        *ended = 1;
    }
}

static void freeze_locked(net_session *s, uint32_t window, const char *why)
{
    uint32_t k;

    if (s->state != NET_S_RUNNING)
        return;
    s->state = NET_S_FROZEN;
    snprintf(s->why, sizeof s->why, "%s", why);
    memset(&s->ds, 0, sizeof s->ds);
    s->ds.window = window;
    snprintf(s->ds.reason, sizeof s->ds.reason, "%s", why);
    s->ds.pages = s->c.pages;
    s->ds_at = now_ms();
    if (s->early_pages && s->early_w == window && !s->ds_theirs) {
        s->ds_theirs = s->early_pages;
        s->ds.theirs = s->ds_theirs;
        s->early_pages = NULL;
    }
    if (window != ~0u && s->c.window) {
        s->ds.first_poll = window * s->c.window;
        s->ds.last_poll = s->ds.first_poll + s->c.window - 1;
        k = window % NET_WINDOWS_KEPT;
        if (s->mine[k].w == window + 1 && s->vec[k]) {
            uint8_t *buf = (uint8_t *)malloc(4 + (size_t)s->c.pages * 8);
            s->ds.mine = s->vec[k];
            if (buf) {
                buf[0] = (uint8_t)window;
                buf[1] = (uint8_t)(window >> 8);
                buf[2] = (uint8_t)(window >> 16);
                buf[3] = (uint8_t)(window >> 24);
                for (uint32_t i = 0; i < s->c.pages; i++)
                    for (int b = 0; b < 8; b++)
                        buf[4 + i * 8 + b] = (uint8_t)(s->vec[k][i] >> (8 * b));
                if (blob_tx_start(&s->pages_tx, NET_BLOB_PAGES, buf, 4 + s->c.pages * 8) != 0)
                    blob_tx_free(&s->pages_tx);
                free(buf);
            }
        }
    }
    cv_wake(&s->cv);
}

static void check_windows_locked(net_session *s)
{
    /* In window order: an older window that differs must not hide behind a
     * newer one that matched. Both sides finish windows in order, and the
     * partner is within 2D polls, so the next one to check is kept. */
    for (;;) {
        uint32_t w = s->last_checked + 1, k = (w - 1) % NET_WINDOWS_KEPT;
        const struct window *m = &s->mine[k], *t = &s->theirs[k];
        if (m->w != w || t->w != w)
            return;
        if (m->hash == t->hash) {
            s->windows_ok++;
            s->last_checked = w;
        } else {
            char why[96];
            snprintf(why, sizeof why, "guest RAM differs in hash window %u (polls %u-%u)",
                     w - 1, (w - 1) * s->c.window, w * s->c.window - 1);
            send_small(s, NET_T_DESYNC, w - 1, 0);
            freeze_locked(s, w - 1, why);
            return;
        }
    }
}

/* ── INPUT ── */

static void send_input_locked(net_session *s)
{
    struct net_input in;
    struct net_hdr h;
    uint32_t first, n, newest = s->local_newest;   /* polls [0, newest) queued */

    if (!newest)
        return;
    if (s->peer_ack < newest) {
        first = s->peer_ack;
        n = newest - first;
    } else {
        n = newest < NET_HISTORY ? newest : NET_HISTORY;
        first = newest - n;
    }
    if (n > NET_HISTORY)
        n = NET_HISTORY;
    if (newest - first > RING)          /* cannot happen: the partner is within 2D */
        first = newest - RING;
    memset(&in, 0, sizeof in);
    in.first = first;
    in.n = (uint8_t)n;
    for (uint32_t i = 0; i < n; i++)
        memcpy(in.states[i], s->local[(first + i) % RING], NET_PAD_BYTES);
    in.ack = s->remote_have;
    in.window = s->mine_newest;
    in.hash = s->mine_newest ? s->mine[(s->mine_newest - 1) % NET_WINDOWS_KEPT].hash : 0;
    in.slack_us = s->slack_ok ? s->slack_us : 0;
    in.pace_flags = s->slack_ok ? NET_PACE_F_SLACK : 0;
    in.spread_100us = (uint16_t)(s->spread_us / 100 > 65535 ? 65535 : s->spread_us / 100);
    in.delay = (uint8_t)s->dh.d;
    for (uint32_t i = 0; i < n; i++)
        if (!s->tx_ms[(first + i) % RING])
            s->tx_ms[(first + i) % RING] = now_ms();
    h = hdr(s, NET_T_INPUT, (s->paused ? NET_F_PAUSED : 0));
    s->last_input_len = net_enc_input(s->last_input_pkt, sizeof s->last_input_pkt, &h, &in);
    send_raw(s, s->last_input_pkt, s->last_input_len);
    s->last_tx_input = now_ms();
}

static void on_input_locked(net_session *s, const struct net_hdr *h, const struct net_input *in)
{
    uint32_t i;
    /* A reordered, older packet: its states still count, its pace fields
     * are older than the ones held. */
    int stale = in->ack < s->peer_ack;

    s->peer_paused = (h->flags & NET_F_PAUSED) != 0;
    if (in->ack > s->peer_ack && in->ack <= s->local_newest)
        s->peer_ack = in->ack;
    for (i = 0; i < in->n; i++) {
        uint32_t p = in->first + i;
        if (p < s->remote_have || p >= s->remote_have + RING - 1)
            continue;
        /* Contiguous only: a gap waits for the resend that fills it. */
        if (p == s->remote_have) {
            memcpy(s->remote[p % RING], in->states[i], NET_PAD_BYTES);
            s->arr_us[p % RING] = now_us();
            s->remote_have++;
        }
    }
    if (!stale) {
        s->peer_slack_ok = (in->pace_flags & NET_PACE_F_SLACK) != 0;
        s->peer_slack_us = in->slack_us;
        s->peer_spread_us = (int32_t)in->spread_100us * 100;
        s->peer_delay = in->delay;
        s->t_peer_pace = now_ms();
    }
    /* The partner still lacks a state of ours that went out longer than a
     * round trip ago: it was lost, send again now rather than at the next
     * poll or keepalive (AoE's "a late ack is a resend"; coop-pacing D5). */
    if (s->state == NET_S_RUNNING && s->peer_ack < s->local_newest && !s->c.pace_legacy) {
        uint64_t now = now_ms(), sent = s->tx_ms[s->peer_ack % RING];
        int rtt = s->rtt_ms < 0 ? 50 : s->rtt_ms;
        if (sent && now - sent > (uint64_t)rtt + 5 && now - s->last_tx_input >= 5)
            send_input_locked(s);
    }
    if (in->window) {
        struct window *t = &s->theirs[(in->window - 1) % NET_WINDOWS_KEPT];
        if (t->w != in->window) {
            t->w = in->window;
            t->hash = in->hash;
            check_windows_locked(s);
        }
    }
    cv_wake(&s->cv);
}

/* ── The receive thread ── */

static void start_info_tx_locked(net_session *s)
{
    if (!s->info_tx.active)
        blob_tx_start(&s->info_tx, NET_BLOB_INFO, (const uint8_t *)s->info,
                      (uint32_t)strlen(s->info));
}

static void on_blob_locked(net_session *s, const struct net_blob *bl)
{
    struct blob_rx *rx = bl->id == NET_BLOB_INFO ? &s->info_rx
                       : bl->id == NET_BLOB_SAVES ? &s->saves_rx : &s->pages_rx;

    send_small(s, NET_T_BLOB_ACK, bl->id, bl->chunk);
    if (bl->id == NET_BLOB_SAVES && s->c.role != NET_JOIN)
        return;
    if (!blob_rx_add(rx, bl))
        return;
    if (bl->id == NET_BLOB_INFO) {
        char why[NET_REASON_MAX + 1];
        const char *me = s->c.role == NET_HOST ? "host" : "you";
        const char *them = s->c.role == NET_HOST ? "joiner" : "host";
        /* The joiner words it for its player ("host 2, you 1"). */
        if (s->c.role == NET_JOIN
                ? net_info_diff((const char *)rx->data, s->info, them, me, why, sizeof why)
                : net_info_diff(s->info, (const char *)rx->data, me, them, why, sizeof why)) {
            for (int i = 0; i < 3; i++)
                send_reason(s, NET_T_REFUSE, why);
            fail_locked(s, why);
            return;
        }
        s->me_ready = 1;
        send_small(s, NET_T_READY, 0, 0);
    } else if (bl->id == NET_BLOB_PAGES && rx->total >= 4) {
        const uint8_t *d = rx->data;
        uint32_t w = d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24;
        uint32_t np = (rx->total - 4) / 8;
        int now_frozen = s->state == NET_S_FROZEN && w == s->ds.window && !s->ds_theirs;
        int early = s->state == NET_S_RUNNING && !s->early_pages;
        if (np == s->c.pages && (now_frozen || early)) {
            uint64_t *v8 = (uint64_t *)malloc((size_t)np * 8);
            if (v8) {
                for (uint32_t i = 0; i < np; i++) {
                    uint64_t v = 0;
                    for (int b = 7; b >= 0; b--)
                        v = v << 8 | d[4 + i * 8 + b];
                    v8[i] = v;
                }
                if (now_frozen) {
                    s->ds_theirs = v8;
                    s->ds.theirs = s->ds_theirs;
                } else {
                    s->early_pages = v8;
                    s->early_w = w;
                }
            }
        }
    }
}

static void handle_locked(net_session *s, const struct net_addr *from, const uint8_t *p,
                          size_t len, int *ended)
{
    struct net_hdr h;
    struct net_small sm;

    if (net_get_hdr(p, len, &h) != 0)
        return;
    if (!s->have_peer) {
        /* The host answers a HELLO with the sid, and pins its source only
         * when a packet from there carries that sid back. */
        if (s->c.role != NET_HOST || s->state != NET_S_HANDSHAKE)
            return;
        if (h.type == NET_T_HELLO) {
            if (net_dec_small(p, len, &sm) != 0)
                return;
            /* Its slot, else a free one, else the oldest: a source that
             * floods HELLOs holds one slot, not the table. */
            int k = -1, old = 0;
            for (int i = 0; i < NET_CANDIDATES; i++) {
                if (s->cand[i].on && net_addr_equal(from, &s->cand[i].a)) {
                    k = i;
                    break;
                }
                if (!s->cand[i].on && (k < 0 || s->cand[k].on))
                    k = i;
                if (s->cand[i].t < s->cand[old].t)
                    old = i;
            }
            if (k < 0 || (s->cand[k].on && !net_addr_equal(from, &s->cand[k].a)))
                k = old;
            /* A new source, or a new joiner behind the same one (another
             * nonce), gets a fresh id; a resent HELLO keeps its own. */
            if (!s->cand[k].on || !net_addr_equal(from, &s->cand[k].a)
                    || s->cand[k].nonce != sm.a) {
                uint64_t sid = random64();
                if (!sid) {
                    /* No session on a weak id: the HELLO goes unanswered
                     * (the joiner times out) and the log says why, once. */
                    if (!s->said_random++)
                        emit(s, NET_EV_LOG, "the system's random source failed: a player's"
                                            " hello was not answered");
                    return;
                }
                s->cand[k].sid = sid;
            }
            s->cand[k].a = *from;
            s->cand[k].nonce = sm.a;
            s->cand[k].t = now_ms();
            s->cand[k].on = 1;
            send_small_to(s, from, s->cand[k].sid, NET_T_HELLO_ACK, s->cand[k].sid,
                          delay_word(s));
            return;
        }
        {
            int k = -1;
            for (int i = 0; i < NET_CANDIDATES && k < 0; i++)
                if (s->cand[i].on && net_addr_equal(from, &s->cand[i].a))
                    k = i;
            if (k < 0 || h.session != s->cand[k].sid)
                return;
            s->sid = s->cand[k].sid;
            s->peer = s->cand[k].a;
            s->nonce = s->cand[k].nonce;
            memset(s->cand, 0, sizeof s->cand);
        }
        __atomic_store_n(&s->have_peer, 1, __ATOMIC_RELEASE);
        {
            char a[80];
            net_addr_format(from, a, sizeof a);
            emit(s, NET_EV_LOG, "player joining from %s", a);
        }
    }
    if (!net_addr_equal(from, &s->peer))
        return;
    /* Before HELLO_ACK the joiner's packets carry session 0. */
    if (h.session != s->sid && !(h.type == NET_T_HELLO && s->c.role == NET_HOST)
            && !(h.type == NET_T_HELLO_ACK && s->c.role == NET_JOIN))
        return;
    s->last_rx = now_ms();

    switch (h.type) {
    case NET_T_HELLO:
        if (s->c.role == NET_HOST && net_dec_small(p, len, &sm) == 0 && sm.a == s->nonce)
            send_small(s, NET_T_HELLO_ACK, s->sid, delay_word(s));
        break;
    case NET_T_HELLO_ACK:
        if (s->c.role == NET_JOIN && s->hs_step == HS_HELLO && net_dec_small(p, len, &sm) == 0) {
            if ((sm.b & 0xFF) < 1 || (sm.b & 0xFF) > NET_DELAY_MAX) {
                fail_locked(s, "the host sent a bad input delay");
                break;
            }
            s->sid = sm.a;
            s->delay = (int)(sm.b & 0xFF);
            /* net_pace_legacy keeps a fixed delay on this side too, whatever
             * the host runs: the A/B's legacy leg is legacy on both. */
            s->delay_auto = (sm.b & DELAY_AUTO_BIT) != 0 && !s->c.pace_legacy;
            s->hs_step = HS_INFO;
            start_info_tx_locked(s);
        }
        break;
    case NET_T_PING:
        if (net_dec_small(p, len, &sm) == 0)
            send_small(s, NET_T_PONG, sm.a, 0);
        break;
    case NET_T_PONG:
        if (net_dec_small(p, len, &sm) == 0 && sm.a <= now_ms()) {
            int r = (int)(now_ms() - sm.a);
            s->rtt_ms = s->rtt_ms < 0 ? r : (s->rtt_ms * 3 + r) / 4;
            s->rtts[s->rtt_n++ % 16] = r;
        }
        break;
    case NET_T_BLOB: {
        struct net_blob bl;
        if (net_dec_blob(p, len, &bl) == 0)
            on_blob_locked(s, &bl);
        break;
    }
    case NET_T_BLOB_ACK:
        if (net_dec_small(p, len, &sm) == 0) {
            struct blob_tx *b = sm.a == NET_BLOB_INFO ? &s->info_tx
                              : sm.a == NET_BLOB_SAVES ? &s->saves_tx : &s->pages_tx;
            blob_tx_ack(b, sm.b);
        }
        break;
    case NET_T_READY:
        s->peer_ready = 1;
        break;
    case NET_T_REFUSE: {
        char why[NET_REASON_MAX + 1], msg[NET_REASON_MAX + 32];
        if (net_dec_reason(p, len, why, sizeof why) == 0) {
            snprintf(msg, sizeof msg, "refused by the %s: %s",
                     s->c.role == NET_HOST ? "joiner" : "host", why);
            fail_locked(s, msg);
        }
        break;
    }
    case NET_T_START:
        if (s->c.role == NET_JOIN && s->saves_rx.done && s->me_ready) {
            send_small(s, NET_T_START_ACK, 0, 0);
            go_running_locked(s);
        }
        break;
    case NET_T_START_ACK:
        if (s->c.role == NET_HOST && s->hs_step == HS_START)
            go_running_locked(s);
        break;
    case NET_T_INPUT: {
        struct net_input in;
        if (net_dec_input(p, len, &in) != 0)
            break;
        /* An INPUT before START_ACK: the joiner booted, the ack was lost. */
        if (s->c.role == NET_HOST && s->hs_step == HS_START)
            go_running_locked(s);
        if (s->state == NET_S_RUNNING || s->state == NET_S_FROZEN)
            on_input_locked(s, &h, &in);
        break;
    }
    case NET_T_DESYNC:
        if (net_dec_small(p, len, &sm) == 0 && s->state == NET_S_RUNNING) {
            char why[96];
            if (sm.b == 1)
                snprintf(why, sizeof why, "the partner guessed an occlusion result");
            else
                snprintf(why, sizeof why, "guest RAM differs in hash window %u (the partner saw it)",
                         (unsigned)sm.a);
            freeze_locked(s, sm.b == 1 ? ~0u : (uint32_t)sm.a, why);
        }
        break;
    case NET_T_BYE: {
        char why[NET_REASON_MAX + 1], msg[NET_REASON_MAX + 32];
        if (net_dec_reason(p, len, why, sizeof why) != 0)
            snprintf(why, sizeof why, "left");
        snprintf(msg, sizeof msg, "the partner left (%s)", why);
        if (s->state == NET_S_HANDSHAKE)
            fail_locked(s, msg);
        else
            end_locked(s, NET_END_BYE, msg, ended);
        break;
    }
    default:
        break;
    }
}

/* Timed work: handshake resends and steps, keepalives, the lost clock. */
static void tick_locked(net_session *s, uint64_t now, int *ended, int *report)
{
    if (s->state == NET_S_HANDSHAKE) {
        for (int i = 0; i < NET_CANDIDATES; i++)
            if (s->cand[i].on && now - s->cand[i].t > 3000)
                s->cand[i].on = 0;
        if (s->c.handshake_ms && now - s->t_open > s->c.handshake_ms) {
            fail_locked(s, s->c.role == NET_HOST ? "no player joined in time"
                                                 : "the host did not answer");
            return;
        }
        if (now - s->t_hs_send >= 250) {
            s->t_hs_send = now;
            if (s->c.role == NET_JOIN && s->hs_step == HS_HELLO)
                send_small(s, NET_T_HELLO, s->nonce, 0);
            if (s->have_peer)
                send_small(s, NET_T_PING, now, 0);
            if (s->me_ready)
                send_small(s, NET_T_READY, 0, 0);
            if (s->c.role == NET_HOST && s->hs_step == HS_START)
                send_small(s, NET_T_START, s->sid, delay_word(s));
        }
        if (s->c.role == NET_HOST && s->hs_step == HS_HELLO && s->have_peer) {
            s->hs_step = HS_INFO;
            start_info_tx_locked(s);
        }
        blob_tx_pump(s, &s->info_tx, now);
        if (s->c.role == NET_HOST && s->hs_step == HS_INFO && s->me_ready && s->peer_ready
                && blob_tx_done(&s->info_tx)) {
            s->hs_step = HS_SAVES;
            if (blob_tx_start(&s->saves_tx, NET_BLOB_SAVES, s->c.saves, s->c.saves_len) != 0)
                fail_locked(s, "out of memory for the save pack");
        }
        if (s->hs_step == HS_SAVES) {
            blob_tx_pump(s, &s->saves_tx, now);
            if (blob_tx_done(&s->saves_tx)) {
                s->hs_step = HS_START;
                s->t_hs_send = 0;
            }
        }
        return;
    }
    if (s->state == NET_S_RUNNING) {
        uint64_t quiet = now - s->last_rx;
        if (s->last_input_len && now - s->last_tx_input >= KEEPALIVE_MS)
            send_input_locked(s);
        /* Both sides measure the round trip while playing: the page and
         * the minute line show it, and a joiner never pinged before. */
        if (now - s->t_ping >= 1000) {
            s->t_ping = now;
            send_small(s, NET_T_PING, now, 0);
        }
        if (quiet >= s->c.lost_end_ms)
            end_locked(s, NET_END_LOST, "connection lost", ended);
    }
    if (s->state == NET_S_FROZEN) {
        blob_tx_pump(s, &s->pages_tx, now);
        if (!s->ds_reported && (s->ds.theirs || now - s->ds_at > 3000
                                || s->ds.window == ~0u || !s->ds.mine)) {
            s->ds_reported = 1;
            *report = 1;
        }
        /* The partner may not have seen the DESYNC yet: say it again. */
        if (now - s->ds_at < 3000 && now - s->t_hs_send >= 250) {
            s->t_hs_send = now;
            send_small(s, NET_T_DESYNC, s->ds.window, s->ds.window == ~0u ? 1 : 0);
        }
    }
}

static void recv_loop(net_session *s)
{
    uint8_t buf[2048];
    struct net_addr from;

    while (!s->stop) {
        int n = net_sock_recv(s->sock, &from, buf, sizeof buf, 10);
        int ended = 0, report = 0;
        int had_peer = __atomic_load_n(&s->have_peer, __ATOMIC_ACQUIRE);
        char why[NET_REASON_MAX + 1];
        /* Once pinned, another source's packets never take the lock: a
         * flood from elsewhere cannot stall the poll. */
        if (n > 0 && __atomic_load_n(&s->have_peer, __ATOMIC_ACQUIRE)
                && !net_addr_equal(&from, &s->peer))
            n = 0;
        mx_lock(&s->mx);
        if (n > 0)
            handle_locked(s, &from, buf, (size_t)n, &ended);
        tick_locked(s, now_ms(), &ended, &report);
        snprintf(why, sizeof why, "%s", s->why);
        mx_unlock(&s->mx);
        if (!had_peer && s->c.role == NET_HOST
                && __atomic_load_n(&s->have_peer, __ATOMIC_ACQUIRE)) {
            /* Pinned by this datagram: told outside the lock, once. */
            char a[80];
            net_addr_format(&from, a, sizeof a);
            emit(s, NET_EV_PEER, "%s", a);
        }
        if (ended)
            emit(s, NET_EV_ENDED, "%s", why);
        if (report)
            emit(s, NET_EV_DESYNC, "%s", why);
    }
}

#ifdef _WIN32
static DWORD WINAPI thread_trampoline(LPVOID p)
{
    recv_loop((net_session *)p);
    return 0;
}
#else
static void *thread_trampoline(void *p)
{
    xbox_HostThreadStart();   /* not its creator's CPUs (host_thread.h) */
    recv_loop((net_session *)p);
    return NULL;
}
#endif

/* ── Open, close ── */

/* Tests only (net_session_test_random_fail): the OS source fails. */
static volatile int s_random_fail;

void net_session_test_random_fail(int on) { s_random_fail = on; }

/* From the OS's CSPRNG, or 0 when it fails: a session id an off-path
 * source could guess would let it inject into the session, so the callers
 * refuse rather than fall back to anything weaker. */
static uint64_t random64(void)
{
    uint64_t v = 0;
    if (s_random_fail)
        return 0;
#ifdef _WIN32
    if (BCryptGenRandom(NULL, (PUCHAR)&v, sizeof v, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        v = 0;
#elif defined(__APPLE__) || defined(__OpenBSD__)
    if (getentropy(&v, sizeof v) != 0)
        v = 0;
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, &v, sizeof v) != (ssize_t)sizeof v)
            v = 0;
        close(fd);
    }
#endif
    return v;
}

static void free_all(net_session *s)
{
    blob_tx_free(&s->info_tx);
    blob_tx_free(&s->saves_tx);
    blob_tx_free(&s->pages_tx);
    blob_rx_free(&s->info_rx);
    blob_rx_free(&s->saves_rx);
    blob_rx_free(&s->pages_rx);
    for (int k = 0; k < NET_WINDOWS_KEPT; k++)
        free(s->vec[k]);
    free(s->acc);
    free(s->ds_theirs);
    free(s->early_pages);
    free(s->log);
    free(s->info);
    if (s->sock)
        net_sock_close(s->sock);
    mx_free(&s->mx);
    cv_free(&s->cv);
    free(s);
}

static void stop_thread(net_session *s)
{
    if (!s->th_up)
        return;
    s->stop = 1;
#ifdef _WIN32
    WaitForSingleObject(s->th, INFINITE);
    CloseHandle(s->th);
#else
    pthread_join(s->th, NULL);
#endif
    s->th_up = 0;
}

net_session *net_session_open(const struct net_config *c, char *why, size_t n)
{
    net_session *s = (net_session *)calloc(1, sizeof *s);
    char err[160];

    if (!s) {
        snprintf(why, n, "out of memory");
        return NULL;
    }
    s->c = *c;
    if (!s->c.wait_note_ms)
        s->c.wait_note_ms = 250;
    if (!s->c.lost_note_ms)
        s->c.lost_note_ms = 5000;
    if (!s->c.lost_end_ms)
        s->c.lost_end_ms = 20000;
    s->info = strdup(c->info ? c->info : "");
    s->rtt_ms = -1;
    s->last_checked = 0;
    mx_init(&s->mx);
    cv_init(&s->cv);
    if (!s->info) {
        snprintf(why, n, "out of memory");
        free_all(s);
        return NULL;
    }
    if (s->c.window && s->c.pages) {
        s->acc = (uint64_t *)calloc(s->c.pages, sizeof *s->acc);
        for (int k = 0; k < NET_WINDOWS_KEPT && s->acc; k++)
            if (!(s->vec[k] = (uint64_t *)calloc(s->c.pages, sizeof(uint64_t))))
                break;
        if (!s->acc || !s->vec[NET_WINDOWS_KEPT - 1]) {
            snprintf(why, n, "out of memory for the hash");
            free_all(s);
            return NULL;
        }
    }
    if (c->role == NET_HOST) {
        if (c->delay < 1 || c->delay > NET_DELAY_MAX) {
            snprintf(why, n, "input delay %d out of range 1-%d", c->delay, NET_DELAY_MAX);
            free_all(s);
            return NULL;
        }
        s->delay = c->delay;
        s->delay_auto = c->delay_auto != 0;
        s->sid = 0;             /* the pinned candidate's, at the pin */
    } else {
        s->peer = c->peer;
        s->have_peer = 1;
        s->nonce = random64();
        if (!s->nonce) {
            snprintf(why, n, "the system's random source failed");
            free_all(s);
            return NULL;
        }
    }
    s->sock = net_sock_open(c->role == NET_HOST ? c->port : 0, err, sizeof err);
    if (!s->sock) {
        snprintf(why, n, "%s", err);
        free_all(s);
        return NULL;
    }
    if (c->role == NET_HOST)
        emit(s, NET_EV_LOG, "hosting on port %u, input delay %d", net_sock_port(s->sock),
             s->delay);
    else {
        char a[80];
        net_addr_format(&c->peer, a, sizeof a);
        emit(s, NET_EV_LOG, "joining %s", a);
    }
    s->t_open = s->last_rx = now_ms();
#ifdef _WIN32
    s->th = CreateThread(NULL, 0, thread_trampoline, s, 0, NULL);
    s->th_up = s->th != NULL;
#else
    s->th_up = pthread_create(&s->th, NULL, thread_trampoline, s) == 0;
#endif
    if (!s->th_up) {
        snprintf(why, n, "cannot start the network thread");
        free_all(s);
        return NULL;
    }
    mx_lock(&s->mx);
    while (s->state == NET_S_HANDSHAKE) {
        cv_wait(&s->cv, &s->mx, 100);
        if (s->state == NET_S_HANDSHAKE && s->c.cancel) {
            int stop;
            mx_unlock(&s->mx);
            stop = s->c.cancel(s->c.user);
            mx_lock(&s->mx);
            if (stop)
                fail_locked(s, "cancelled");
        }
    }
    if (s->state != NET_S_RUNNING) {
        snprintf(why, n, "%s", s->why);
        if (s->have_peer && strcmp(s->why, "cancelled") == 0)
            send_reason(s, NET_T_BYE, "cancelled");
        mx_unlock(&s->mx);
        stop_thread(s);
        free_all(s);
        return NULL;
    }
    {
        int d = net_delay_for_rtt(s->rtt_ms < 0 ? 0 : s->rtt_ms, 0, 33);
        emit(s, NET_EV_LOG, "session %016llx started: %s, input delay %d, round trip %d ms"
                            " (the spike's rule gives %d at 30 fps)",
             (unsigned long long)s->sid, s->c.role == NET_HOST ? "host (port 0)"
                                                               : "joiner (port 1)",
             s->delay, s->rtt_ms, d);
    }
    mx_unlock(&s->mx);
    return s;
}

void net_session_leave(net_session *s, const char *why)
{
    int ended = 0;
    mx_lock(&s->mx);
    if (s->state == NET_S_RUNNING) {
        for (int i = 0; i < 3; i++)
            send_reason(s, NET_T_BYE, why ? why : "left");
        end_locked(s, NET_END_LEFT, "you left", &ended);
    }
    mx_unlock(&s->mx);
    if (ended)
        emit(s, NET_EV_ENDED, "you left");
}

void net_session_bye_now(net_session *s)
{
    /* Async-signal-safe: no lock, no allocation, three sendto calls. */
    if (!s || !s->bye_len || !s->have_peer)
        return;
    for (int i = 0; i < 3; i++)
        net_sock_send(s->sock, &s->peer, s->bye_pkt, s->bye_len);
}

void net_session_close(net_session *s, const char *why)
{
    if (!s)
        return;
    mx_lock(&s->mx);
    if (s->state == NET_S_RUNNING || s->state == NET_S_FROZEN) {
        for (int i = 0; i < 3; i++)
            send_reason(s, NET_T_BYE, why ? why : "left");
    }
    mx_unlock(&s->mx);
    stop_thread(s);
    free_all(s);
}

int net_session_role(const net_session *s) { return s->c.role; }
int net_session_delay(const net_session *s) { return s->dh.d ? s->dh.d : s->delay; }
int net_session_delay_floor(const net_session *s) { return s->delay; }
uint64_t net_session_id(const net_session *s) { return s->sid; }

const char *net_session_peer_info(const net_session *s)
{
    return s->info_rx.done ? (const char *)s->info_rx.data : "";
}

void net_session_peer_addr(const net_session *s, struct net_addr *out) { *out = s->peer; }

const uint8_t *net_session_saves(const net_session *s, uint32_t *len)
{
    if (s->c.role != NET_JOIN || !s->saves_rx.done || !s->saves_rx.total) {
        *len = 0;
        return NULL;
    }
    *len = s->saves_rx.total;
    return s->saves_rx.data;
}

/* ── The poll ── */

static void hash_slice(net_session *s, uint32_t g)
{
    uint32_t w = s->c.window, slot = g % w, wi = g / w;

    for (uint32_t p = slot; p < s->c.pages; p += w)
        s->acc[p] = s->c.page_hash(p, s->c.user);
    s->acc_hashed = slot == 0 ? 1 : s->acc_hashed + 1;
    if (slot == w - 1 && s->acc_hashed == w) {
        uint32_t k = wi % NET_WINDOWS_KEPT;
        uint64_t h = NET_FNV_INIT;
        for (uint32_t p = 0; p < s->c.pages; p++)
            h = net_fnv64(&s->acc[p], 8, h);
        memcpy(s->vec[k], s->acc, (size_t)s->c.pages * 8);
        mx_lock(&s->mx);
        s->mine[k].w = wi + 1;
        s->mine[k].hash = h;
        s->mine_newest = wi + 1;
        check_windows_locked(s);
        mx_unlock(&s->mx);
    }
}

static void log_pair(net_session *s, uint32_t g, uint8_t pair[2][NET_PAD_BYTES])
{
    if (g != s->log_n || g >= INPUT_LOG_MAX)
        return;
    if (s->log_n == s->log_cap) {
        uint32_t cap = s->log_cap ? s->log_cap * 2 : 4096;
        uint8_t *p = (uint8_t *)realloc(s->log, (size_t)cap * 2 * NET_PAD_BYTES);
        if (!p)
            return;
        s->log = p;
        s->log_cap = cap;
    }
    memcpy(s->log + (size_t)s->log_n * 2 * NET_PAD_BYTES, pair, 2 * NET_PAD_BYTES);
    s->log_n++;
}

/* p95 of the kept round trips, in us; -1 none. */
static int32_t rtt95_us_locked(const net_session *s)
{
    int v[16], n = s->rtt_n < 16 ? s->rtt_n : 16;
    if (!n)
        return s->rtt_ms < 0 ? -1 : s->rtt_ms * 1000;
    memcpy(v, s->rtts, sizeof(int) * (size_t)n);
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) {
            int t = v[j];
            v[j] = v[j - 1];
            v[j - 1] = t;
        }
    return v[(n * 95) / 100 < n ? (n * 95) / 100 : n - 1] * 1000;
}

/* File this poll's local state under poll g + D (the live delay), after a
 * delay step: a step up repeats the state into the extra slot, a step down
 * files nothing (the slot it would take holds the same state). */
static void queue_local_locked(net_session *s, uint32_t g, const uint8_t *local)
{
    uint32_t want;

    if (s->delay_auto) {
        int unchanged = memcmp(s->local[(s->local_newest - 1) % RING], local, NET_PAD_BYTES) == 0;
        int32_t spread = s->spread_us > s->peer_spread_us ? s->spread_us : s->peer_spread_us;
        int32_t rtt = rtt95_us_locked(s);
        int64_t poll = s->poll_ema_us ? s->poll_ema_us : 33333;
        int target = net_pace_delay_target(spread, rtt < 0 ? 0 : rtt, (int32_t)poll, s->delay,
                                           NET_PACE_DELAY_CAP);
        net_pace_delay_step(&s->dh, target, unchanged);
        if (s->dh.d < s->delay_lo)
            s->delay_lo = s->dh.d;
        if (s->dh.d > s->delay_hi)
            s->delay_hi = s->dh.d;
    }
    want = g + (uint32_t)s->dh.d;
    if (s->local_newest > want)
        return;
    while (s->local_newest <= want) {
        uint32_t k = s->local_newest % RING;
        memcpy(s->local[k], local, NET_PAD_BYTES);
        s->tx_ms[k] = 0;
        s->local_newest++;
    }
    send_input_locked(s);
}

/* After a poll that returned the pair: its timing sample, the slack the
 * partner gets, and the pacer's rate (coop-pacing D1, D3). */
static void pace_after_locked(net_session *s, uint32_t g, uint64_t t_need, uint64_t wait_us)
{
    int32_t interval = s->t_poll_us ? (int32_t)(t_need - s->t_poll_us) : -1;
    int64_t slack;
    uint64_t now = now_ms();
    int ok = 0;

    s->t_poll_us = t_need;
    /* The first D polls' states were never sent: no arrival to time. */
    if (g < (uint32_t)s->delay || !s->arr_us[g % RING])
        return;
    slack = (int64_t)t_need - (int64_t)s->arr_us[g % RING];
    if (slack > 10000000)
        slack = 10000000;
    if (slack < -10000000)
        slack = -10000000;
    if (s->paused || s->peer_paused) {
        net_pace_restart(&s->pace);
        s->sync_hold_until = now + SYNC_HOLD_MS;
    } else {
        net_pace_add(&s->pace, interval, (int32_t)wait_us, (int32_t)slack);
    }
    if (interval > 0) {
        int32_t iv = interval > 200000 ? 200000 : interval;
        s->poll_ema_us = s->poll_ema_us ? s->poll_ema_us + (iv - s->poll_ema_us) / 32 : iv;
    }
    if (wait_us >= LONG_WAIT_US) {
        net_pace_restart(&s->pace);
        s->sync_hold_until = now + SYNC_HOLD_MS;
    }
    s->slack_us = net_pace_slack(&s->pace, NET_PACE_SYNC_N, &ok);
    s->slack_ok = ok;
    s->spread_us = net_pace_spread(&s->pace, NET_PACE_SPREAD_N);
    /* Without both slacks fresh, or in the hold after a long wait, only the
     * speed difference learned so far applies. */
    if (ok && s->peer_slack_ok && now - s->t_peer_pace < PEER_PACE_MS) {
        /* Each slack holds its sender's delay (an input sent D polls ahead
         * comes D polls early): take it out, or a peer whose partner
         * raised its own delay would read itself as behind. */
        int64_t poll = s->poll_ema_us ? s->poll_ema_us : 33333;
        int64_t me = (int64_t)s->slack_us - (int64_t)s->peer_delay * poll;
        int64_t them = (int64_t)s->peer_slack_us - (int64_t)s->dh.d * poll;
        s->rate_ppm = net_pace_sync_step(&s->sync, (int32_t)me, (int32_t)them,
                                         now < s->sync_hold_until);
    }
    else
        s->rate_ppm = net_pace_sync_step(&s->sync, 0, 0, 1);
    s->last.poll = g;
    s->last.interval_us = interval;
    s->last.wait_us = (int32_t)wait_us;
    s->last.slack_us = (int32_t)slack;
    s->last.peer_slack_us = s->peer_slack_ok ? s->peer_slack_us : INT32_MIN;
    s->last.rate_ppm = s->rate_ppm;
    s->last.delay = s->dh.d;
}

int net_session_poll(net_session *s, uint32_t g, const uint8_t *local,
                     uint8_t out[2][NET_PAD_BYTES])
{
    int role = s->c.role, rc = NET_POLL_OK, ev_wait = 0, ev_lost = 0;
    uint64_t t0 = 0, waited = 0, next_note = 0, next_lost = 0, t_need = 0;
    char why[NET_REASON_MAX + 1];

    if (s->cur_poll == g + 1) {         /* port 1 of the same poll, or a repeat */
        memcpy(out, s->cur, sizeof s->cur);
        mx_lock(&s->mx);
        rc = s->state == NET_S_FROZEN ? NET_POLL_FROZEN
           : s->state == NET_S_RUNNING ? NET_POLL_OK : NET_POLL_ALONE;
        mx_unlock(&s->mx);
        return rc;
    }
    if (s->c.window && s->c.pages && s->state == NET_S_RUNNING)
        hash_slice(s, g);

    mx_lock(&s->mx);
    t_need = now_us();
    if (s->state == NET_S_RUNNING)
        queue_local_locked(s, g, local);
    for (;;) {
        uint64_t now;
        if (s->state == NET_S_FROZEN) {
            rc = NET_POLL_FROZEN;
            break;
        }
        if (s->state != NET_S_RUNNING) {
            rc = NET_POLL_ALONE;
            break;
        }
        if (!s->paused && s->remote_have > g && s->local_newest > g)
            break;
        now = now_ms();
        if (!t0) {
            t0 = now;
            s->t_wait0 = now;
            next_note = now + s->c.wait_note_ms;
            next_lost = s->last_rx + s->c.lost_note_ms;
        }
        waited = now - t0;
        /* Waiting: our ack tells the partner what it still owes; say it
         * often, so a lost packet costs a round trip, not a keepalive. */
        if (!s->paused && !s->c.pace_legacy && s->last_input_len
                && now - s->last_tx_input >= WAIT_RESEND_MS)
            send_input_locked(s);
        if (now >= next_note) {
            next_note = now + 2000;
            ev_wait = 1;
        }
        if (now >= next_lost && now - s->last_rx >= s->c.lost_note_ms) {
            next_lost = now + 2000;
            ev_lost = 1;
        }
        if (ev_wait || ev_lost) {
            int pp = s->peer_paused, lp = s->paused;
            uint64_t quiet = now - s->last_rx;
            mx_unlock(&s->mx);
            if (ev_lost)
                emit(s, NET_EV_LOST, "connection lost, waiting (%llu s)",
                     (unsigned long long)(quiet / 1000));
            else if (ev_wait)
                emit(s, NET_EV_WAITING, "%s", lp ? "paused" : pp ? "partner paused"
                                                            : "waiting for the partner");
            ev_wait = ev_lost = 0;
            mx_lock(&s->mx);
            continue;
        }
        cv_wait(&s->cv, &s->mx, WAIT_RESEND_MS);
    }
    s->last_waited = t0 != 0;
    if (t0) {
        s->t_wait0 = 0;
        s->wait_ms += waited;
        if (waited >= s->c.wait_note_ms)
            s->waits++;
    }
    if (rc == NET_POLL_OK) {
        memcpy(out[role], s->local[g % RING], NET_PAD_BYTES);
        memcpy(out[1 - role], s->remote[g % RING], NET_PAD_BYTES);
        pace_after_locked(s, g, t_need, t0 ? now_us() - t_need : 0);
    } else if (rc == NET_POLL_ALONE) {
        memcpy(out[role], local, NET_PAD_BYTES);
        memset(out[1 - role], 0, NET_PAD_BYTES);
        s->rate_ppm = 0;
    } else {
        memcpy(out, s->cur, sizeof s->cur);
        s->rate_ppm = 0;
    }
    snprintf(why, sizeof why, "%s", s->why);
    mx_unlock(&s->mx);
    if (rc != NET_POLL_FROZEN) {
        memcpy(s->cur, out, sizeof s->cur);
        s->cur_poll = g + 1;
        if (rc == NET_POLL_OK)
            log_pair(s, g, out);
    }
    if (t0 && waited >= s->c.wait_note_ms && rc == NET_POLL_OK)
        emit(s, NET_EV_RESUMED, "in step again after %llu ms", (unsigned long long)waited);
    return rc;
}

int net_session_pace_rate(const net_session *s)
{
    return s->rate_ppm;
}

int net_session_last_waited(const net_session *s)
{
    return s->last_waited;
}

int net_session_pace_summary(net_session *s, char *out, size_t n)
{
    int k;
    mx_lock(&s->mx);
    k = net_pace_summary(&s->pace, out, n);
    if (k >= 0 && (size_t)k < n)
        k += snprintf(out + k, n - (size_t)k,
                      "; slack %.1f ms (spread %.1f), partner %s%.1f; delay %d (%d-%d)%s;"
                      " rate %+.1f%%",
                      s->slack_ok ? s->slack_us / 1000.0 : 0.0, s->spread_us / 1000.0,
                      s->peer_slack_ok ? "" : "~", s->peer_slack_us / 1000.0, s->dh.d,
                      s->delay_lo, s->delay_hi, s->delay_auto ? " auto" : "",
                      s->rate_ppm / 10000.0);
    mx_unlock(&s->mx);
    return k;
}

int net_session_pace_last(net_session *s, struct net_pace_last *out)
{
    int ok;
    mx_lock(&s->mx);
    *out = s->last;
    ok = s->t_poll_us != 0;
    mx_unlock(&s->mx);
    return ok;
}

void net_session_desync(net_session *s, const char *reason)
{
    mx_lock(&s->mx);
    if (s->state == NET_S_RUNNING) {
        send_small(s, NET_T_DESYNC, ~0u, 1);
        freeze_locked(s, ~0u, reason);
    }
    mx_unlock(&s->mx);
}

void net_session_pause(net_session *s, int on)
{
    mx_lock(&s->mx);
    s->paused = on ? 1 : 0;
    if (s->state == NET_S_RUNNING)
        send_input_locked(s);
    cv_wake(&s->cv);
    mx_unlock(&s->mx);
}

void net_session_status(net_session *s, struct net_status *out)
{
    mx_lock(&s->mx);
    memset(out, 0, sizeof *out);
    out->state = s->state;
    out->role = s->c.role;
    out->delay = s->dh.d ? s->dh.d : s->delay;
    out->delay_floor = s->delay;
    out->delay_auto = s->delay_auto;
    out->peer_delay = s->peer_delay;
    out->slack_us = s->slack_ok ? s->slack_us : INT32_MIN;
    out->peer_slack_us = s->peer_slack_ok ? s->peer_slack_us : INT32_MIN;
    out->rate_ppm = s->rate_ppm;
    out->poll = s->cur_poll ? s->cur_poll - 1 : 0;
    out->windows_ok = s->windows_ok;
    out->rtt_ms = s->rtt_ms;
    out->end_kind = s->end_kind;
    out->peer_paused = s->peer_paused;
    out->paused = s->paused;
    out->waits = s->waits;
    out->wait_ms = s->wait_ms;
    {
        uint64_t now = now_ms();
        out->quiet_ms = now > s->last_rx ? (uint32_t)(now - s->last_rx) : 0;
        out->wait_now_ms = s->t_wait0 && now > s->t_wait0 ? now - s->t_wait0 : 0;
    }
    snprintf(out->why, sizeof out->why, "%s", s->why);
    mx_unlock(&s->mx);
}

int net_session_desync_info(net_session *s, struct net_desync *out)
{
    int rc = -1;
    mx_lock(&s->mx);
    if (s->state == NET_S_FROZEN) {
        *out = s->ds;
        rc = 0;
    }
    mx_unlock(&s->mx);
    return rc;
}

const uint8_t *net_session_inputs(net_session *s, uint32_t *polls)
{
    *polls = s->log_n;
    return s->log;
}

void net_session_test_loss(net_session *s, int pct)
{
    s->loss_rng = 12345u + (uint32_t)s->c.role;
    s->loss = pct;
}
