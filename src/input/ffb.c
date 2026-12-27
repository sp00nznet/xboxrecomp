/**
 * xbox_input ffb -- force feedback's model, the pure half (ffb.h; cat
 * openspec change wheel-page-ffb D6 to D8, D10, D11.3).
 */
#include "ffb.h"
#include "recomp_env.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef SRWLOCK ffb_lock;
#define FFB_LOCK_INIT SRWLOCK_INIT
static void lk(ffb_lock *l) { AcquireSRWLockExclusive(l); }
static void ulk(ffb_lock *l) { ReleaseSRWLockExclusive(l); }
static int try_lk(ffb_lock *l) { return TryAcquireSRWLockExclusive(l) != 0; }
#else
#include <pthread.h>
typedef pthread_mutex_t ffb_lock;
#define FFB_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
static void lk(ffb_lock *l) { pthread_mutex_lock(l); }
static void ulk(ffb_lock *l) { pthread_mutex_unlock(l); }
static int try_lk(ffb_lock *l) { return pthread_mutex_trylock(l) == 0; }
#endif

#define PLAYERS 4
#define KEY_LEN 40
#define OPS_LEN 256

/* ── the inputs: any thread, under g_in_lock, held for a copy ────────── */

struct jolt { float force; uint32_t ms; uint64_t t0; };
struct in_player {
    struct xbox_ffb_frame frame;
    uint64_t frame_t;
    int      has_frame;
    struct jolt jolt[XBOX_FFB_JOLTS];
    float    pad_low, pad_high;
};
struct in_cfg { char key[KEY_LEN]; struct xbox_ffb_cfg c; };
struct inputs {
    struct in_player p[PLAYERS];
    int      test_kind;
    uint64_t test_t0;
    char     test_key[KEY_LEN];         /* "": every device */
    unsigned mutes;
    int      claimed;
    int      enabled;
    int      ncfg;
    struct in_cfg cfg[XBOX_FFB_MAX_DEV + 4];
};
static struct inputs g_in = { .enabled = 1 };
static ffb_lock g_in_lock = FFB_LOCK_INIT;

/* ── the devices: under g_dev_lock, which a tick holds across the ops ── */

struct ffb_dev {
    int      used;
    const struct xbox_ffb_ops *ops;
    void    *dev;
    int      player;
    char     key[KEY_LEN];
    uint32_t caps;
    xbox_ffb_pos_fn pos;
    void    *pos_ud;
    int      created[XBOX_FFB_FX_COUNT];
    struct xbox_ffb_effect sent[XBOX_FFB_FX_COUNT];
    float    rumble_low, rumble_high;
    uint64_t rumble_t;
    uint64_t last_t;
    float    prev_angle, prev_steer, rate;
    float    vel[3];
    int      nvel;
    unsigned last_mute;
    int      was_fresh;
    /* the runaway guard (XBOX_FFB_RUNAWAY_TICKS) */
    float    prev_vel;
    int      run_n;
    int      emu_held, held_invert;
    char     ops_log[OPS_LEN];
    /* the trace's second */
    float    peak;
    unsigned nupd[XBOX_FFB_FX_COUNT];
    uint64_t stat_t;
};
static struct ffb_dev g_dev[XBOX_FFB_MAX_DEV];
static ffb_lock g_dev_lock = FFB_LOCK_INIT;

/* What wheel_read and the menu read without the device lock: the caps and
 * the mutes per player, atomics. */
static uint32_t g_pcaps[PLAYERS];
static uint32_t g_pmute[PLAYERS];
static int g_pheld[PLAYERS];

/* The scope per player (D11.3): one writer (the tick), readers check the
 * sequence. Static, never freed, so a reader never races a close. */
struct scope {
    unsigned seq;                       /* odd while a point is written */
    uint32_t n;                         /* points written */
    struct xbox_ffb_scope_pt pt[XBOX_FFB_SCOPE];
};
static struct scope g_scope[PLAYERS];

static uint64_t (*g_clock)(void);

static int trace_on(void)
{
    return recomp_env(RENV_FFB_TRACE) != NULL;
}

static float clampf(float v, float lo, float hi)
{
    if (!(v == v))
        return 0.0f;
    return v < lo ? lo : v > hi ? hi : v;
}

static const char *const k_kind[XBOX_FFB_FX_COUNT] = {
    "constant", "spring", "damper", "sine", "leftright",
};

const char *xbox_FfbKindName(int kind)
{
    return kind >= 0 && kind < XBOX_FFB_FX_COUNT ? k_kind[kind] : "?";
}

void xbox_FfbSetClock(uint64_t (*now_ms)(void))
{
    __atomic_store_n(&g_clock, now_ms, __ATOMIC_RELEASE);
}

uint64_t xbox_FfbNow(void)
{
    uint64_t (*fn)(void) = __atomic_load_n(&g_clock, __ATOMIC_ACQUIRE);
    return fn ? fn() : 0;
}

/* ── the mapping (D6) ────────────────────────────────────────────────── */

void xbox_FfbMap(uint32_t caps, const struct xbox_ffb_cfg *cfg, const struct xbox_ffb_out *want,
                 float steer, float vel_norm, uint64_t t_ms, struct xbox_ffb_out *out)
{
    int has_const = (caps & XBOX_FFB_HW_CONSTANT) != 0;
    float c = has_const ? want->constant : 0.0f;
    float s = clampf((float)cfg->strength / 100.0f, 0.0f, 1.0f);

    memset(out, 0, sizeof *out);
    if (caps & XBOX_FFB_HW_SPRING) {
        out->spring_k = want->spring_k;
        out->spring_c = want->spring_c;
    } else if (has_const && want->spring_k > 0.0f) {
        /* The in-kernel Linux driver gives a DFGT constant force only: the
         * spring is drawn in the constant from the wheel's own axis. */
        float k = want->spring_k < XBOX_FFB_EMU_SPRING_MAX ? want->spring_k
                                                           : XBOX_FFB_EMU_SPRING_MAX;
        c += -k * (steer - want->spring_c);
    }
    if (caps & XBOX_FFB_HW_DAMPER) {
        out->damper_b = want->damper_b;
    } else if (has_const && want->damper_b > 0.0f) {
        float b = want->damper_b < XBOX_FFB_EMU_DAMPER_MAX ? want->damper_b
                                                           : XBOX_FFB_EMU_DAMPER_MAX;
        c += -b * vel_norm;
    }
    if (caps & XBOX_FFB_HW_LEFTRIGHT) {
        out->lr_low = want->lr_low;
        out->lr_high = want->lr_high;
    } else if (caps & XBOX_FFB_HW_SINE) {
        out->vib_mag = want->vib_mag;
        out->vib_hz = want->vib_hz;
    } else if (has_const && want->vib_mag > 0.0f) {
        /* A square at the tick's reach, added to the pull. */
        float hz = want->vib_hz > XBOX_FFB_EMU_VIB_HZ_MAX ? XBOX_FFB_EMU_VIB_HZ_MAX
                   : want->vib_hz > 0.0f                  ? want->vib_hz
                                                          : XBOX_FFB_LOW_HZ;
        double ph = fmod((double)t_ms * (double)hz / 1000.0, 1.0);
        c += ph < 0.5 ? want->vib_mag : -want->vib_mag;
        out->vib_mag = want->vib_mag;
        out->vib_hz = hz;
    } else if (caps & XBOX_FFB_HW_RUMBLE) {
        out->rumble_low = want->lr_low;
        out->rumble_high = want->lr_high;
    }
    c = clampf(c, -1.0f, 1.0f);
    out->constant = c * s;
    out->spring_k = clampf(out->spring_k, 0.0f, 1.0f) * s;
    out->spring_c = clampf(out->spring_c, -1.0f, 1.0f);
    out->damper_b = clampf(out->damper_b, 0.0f, 1.0f) * s;
    out->vib_mag = clampf(out->vib_mag, 0.0f, 1.0f) * s;
    out->lr_low = clampf(out->lr_low, 0.0f, 1.0f) * s;
    out->lr_high = clampf(out->lr_high, 0.0f, 1.0f) * s;
    out->rumble_low = clampf(out->rumble_low, 0.0f, 1.0f) * s;
    out->rumble_high = clampf(out->rumble_high, 0.0f, 1.0f) * s;
    /* The constant only: a hardware spring's centre is a place on the
     * axis, the same whichever way the motor's sign runs. */
    if (cfg->invert)
        out->constant = -out->constant;
    if (out->constant == 0.0f)
        out->constant = 0.0f;           /* no -0 in the record */
    if (out->spring_c == 0.0f)
        out->spring_c = 0.0f;
}

/* ── devices ─────────────────────────────────────────────────────────── */

static void ops_note(struct ffb_dev *d, const char *op, int kind)
{
    size_t n = strlen(d->ops_log);
    if (n + 24 < sizeof d->ops_log)
        snprintf(d->ops_log + n, sizeof d->ops_log - n, "%s%s%s%s", n ? ";" : "", op,
                 kind == -2 ? "" : ":", kind >= 0 ? xbox_FfbKindName(kind) : kind == -1 ? "all" : "");
}

static void publish_caps(void)
{
    uint32_t pc[PLAYERS] = { 0 };
    for (int i = 0; i < XBOX_FFB_MAX_DEV; i++)
        if (g_dev[i].used && g_dev[i].player >= 0 && g_dev[i].player < PLAYERS
            && !pc[g_dev[i].player])
            pc[g_dev[i].player] = g_dev[i].caps;
    for (int p = 0; p < PLAYERS; p++)
        __atomic_store_n(&g_pcaps[p], pc[p], __ATOMIC_RELEASE);
}

/* Each effect kind's cap bit. */
static const uint32_t k_hw[XBOX_FFB_FX_COUNT] = {
    XBOX_FFB_HW_CONSTANT, XBOX_FFB_HW_SPRING, XBOX_FFB_HW_DAMPER, XBOX_FFB_HW_SINE,
    XBOX_FFB_HW_LEFTRIGHT,
};

/* The kinds the model uses on a device with caps: one vibration at most,
 * left/right before a sine. */
static int kind_used(uint32_t caps, int kind)
{
    switch (kind) {
    case XBOX_FFB_FX_CONSTANT:  return (caps & XBOX_FFB_HW_CONSTANT) != 0;
    case XBOX_FFB_FX_SPRING:    return (caps & XBOX_FFB_HW_SPRING) != 0;
    case XBOX_FFB_FX_DAMPER:    return (caps & XBOX_FFB_HW_DAMPER) != 0;
    case XBOX_FFB_FX_LEFTRIGHT: return (caps & XBOX_FFB_HW_LEFTRIGHT) != 0;
    case XBOX_FFB_FX_SINE:
        return (caps & XBOX_FFB_HW_SINE) && !(caps & XBOX_FFB_HW_LEFTRIGHT);
    }
    return 0;
}

static void describe_caps(uint32_t caps, char *buf, size_t n)
{
    int has_const = (caps & XBOX_FFB_HW_CONSTANT) != 0;
    size_t k = 0;

    buf[0] = 0;
    if (!caps)
        return;
#define ADD(...) do { if (k < n) k += (size_t)snprintf(buf + k, n - k, __VA_ARGS__); } while (0)
    if (has_const)
        ADD("constant force");
    if (caps & XBOX_FFB_HW_SPRING)
        ADD("%sspring", k ? ", " : "");
    else if (has_const)
        ADD(", spring (emulated)");
    if (caps & XBOX_FFB_HW_DAMPER)
        ADD("%sdamper", k ? ", " : "");
    else if (has_const)
        ADD(", damper (emulated)");
    if (caps & (XBOX_FFB_HW_LEFTRIGHT | XBOX_FFB_HW_SINE))
        ADD("%svibration", k ? ", " : "");
    else if (has_const)
        ADD(", vibration (emulated)");
    else if (caps & XBOX_FFB_HW_RUMBLE)
        ADD("%s", k ? ", rumble" : "rumble only");
#undef ADD
}

int xbox_FfbOpen(const struct xbox_ffb_ops *ops, void *dev, int player, const char *key,
                 xbox_ffb_pos_fn pos, void *pos_ud)
{
    static const struct xbox_ffb_effect zero;
    struct ffb_dev *d = NULL;
    uint32_t caps;
    int h = -1;

    if (!ops || !ops->caps || player < 0 || player >= PLAYERS)
        return -1;
    caps = ops->caps(dev);
    if (!(caps & (XBOX_FFB_HW_CONSTANT | XBOX_FFB_HW_SPRING | XBOX_FFB_HW_DAMPER
                  | XBOX_FFB_HW_SINE | XBOX_FFB_HW_LEFTRIGHT | XBOX_FFB_HW_RUMBLE)))
        return -1;
    lk(&g_dev_lock);
    for (int i = 0; i < XBOX_FFB_MAX_DEV && !d; i++)
        if (!g_dev[i].used) {
            d = &g_dev[i];
            h = i;
        }
    if (!d) {
        ulk(&g_dev_lock);
        return -1;
    }
    memset(d, 0, sizeof *d);
    d->used = 1;
    d->ops = ops;
    d->dev = dev;
    d->player = player;
    snprintf(d->key, sizeof d->key, "%s", key ? key : "");
    d->caps = caps;
    d->pos = pos;
    d->pos_ud = pos_ud;
    /* Created once and only updated after (D8): a create per change would
     * cost a USB round trip and a gap in the force. A kind that will not
     * create leaves the caps, so the mapping emulates it in the constant
     * instead of sending it to an effect that is not there; a left/right
     * that failed lets a sine take the vibration. */
    for (int k = 0; k < XBOX_FFB_FX_COUNT; k++) {
        if (!kind_used(d->caps, k) || d->created[k])
            continue;
        if (!ops->create || ops->create(dev, k) != 0) {
            d->caps &= ~k_hw[k];
            if (k == XBOX_FFB_FX_LEFTRIGHT && kind_used(d->caps, XBOX_FFB_FX_SINE))
                k = XBOX_FFB_FX_SINE - 1;
            continue;
        }
        ops_note(d, "create", k);
        d->created[k] = 1;
        d->sent[k] = zero;
        if (ops->update && ops->update(dev, k, &zero) == 0)
            ops_note(d, "update", k);
        if (ops->run && ops->run(dev, k) == 0)
            ops_note(d, "run", k);
    }
    caps = d->caps;
    /* The base spring at ffb_centring replaces the wheel's own autocentre,
     * so the centring is the player's and is muted with the rest (D7). */
    if ((caps & XBOX_FFB_HW_AUTOCENTRE) && ops->autocentre) {
        ops->autocentre(dev, 0);
        ops_note(d, "autocentre:0", -2);
    }
    publish_caps();
    if (trace_on()) {
        char what[160];
        describe_caps(caps, what, sizeof what);
        fprintf(stderr, "[FFB] open %s player %d: caps 0x%02x (%s); effects %s%s%s%s%s\n",
                d->key, player + 1, caps, what, d->created[0] ? "constant " : "",
                d->created[1] ? "spring " : "", d->created[2] ? "damper " : "",
                d->created[3] ? "sine " : "", d->created[4] ? "leftright" : "");
        fflush(stderr);
    }
    ulk(&g_dev_lock);
    return h;
}

/* g_dev_lock held. block 0: the input lock is only tried (an exit whose
 * force thread may have died holding it), the defaults standing in. */
static void close_dev(struct ffb_dev *d, int restore, int block)
{
    if (!d->used)
        return;
    if (d->ops->stop_all)
        d->ops->stop_all(d->dev);
    if (restore && (d->caps & XBOX_FFB_HW_AUTOCENTRE) && d->ops->autocentre) {
        struct xbox_ffb_cfg c;
        int found = 0;
        if (block) {
            lk(&g_in_lock);
        } else if (!try_lk(&g_in_lock)) {
            block = -1;
        }
        for (int i = 0; block >= 0 && i < g_in.ncfg && !found; i++)
            if (!strcmp(g_in.cfg[i].key, d->key)) {
                c = g_in.cfg[i].c;
                found = 1;
            }
        if (block >= 0)
            ulk(&g_in_lock);
        if (!found)
            xbox_FfbCfgDefaults(&c);
        /* Neither limp nor heavy after the game: the wheel's own centring
         * at the player's strength of it. */
        d->ops->autocentre(d->dev, c.centring);
    }
    if (d->ops->close)
        d->ops->close(d->dev);
    if (trace_on()) {
        fprintf(stderr, "[FFB] close %s player %d\n", d->key, d->player + 1);
        fflush(stderr);
    }
    __atomic_store_n(&g_pmute[d->player], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pheld[d->player], 0, __ATOMIC_RELEASE);
    memset(d, 0, sizeof *d);
}

void xbox_FfbClose(int h, int restore)
{
    if (h < 0 || h >= XBOX_FFB_MAX_DEV)
        return;
    lk(&g_dev_lock);
    close_dev(&g_dev[h], restore, 1);
    publish_caps();
    ulk(&g_dev_lock);
}

void xbox_FfbShutdown(void)
{
    lk(&g_dev_lock);
    for (int i = 0; i < XBOX_FFB_MAX_DEV; i++)
        close_dev(&g_dev[i], 1, 1);
    publish_caps();
    ulk(&g_dev_lock);
}

int xbox_FfbShutdownTry(void)
{
    if (!try_lk(&g_dev_lock))
        return -1;
    for (int i = 0; i < XBOX_FFB_MAX_DEV; i++)
        close_dev(&g_dev[i], 1, 0);
    publish_caps();
    ulk(&g_dev_lock);
    return 0;
}

int xbox_FfbCount(void)
{
    int n = 0;
    lk(&g_dev_lock);
    for (int i = 0; i < XBOX_FFB_MAX_DEV; i++)
        n += g_dev[i].used;
    ulk(&g_dev_lock);
    return n;
}

int xbox_FfbHandleOf(int player)
{
    int h = -1;
    lk(&g_dev_lock);
    for (int i = 0; i < XBOX_FFB_MAX_DEV && h < 0; i++)
        if (g_dev[i].used && g_dev[i].player == player)
            h = i;
    ulk(&g_dev_lock);
    return h;
}

void xbox_FfbReset(void)
{
    lk(&g_dev_lock);
    memset(g_dev, 0, sizeof g_dev);
    publish_caps();
    ulk(&g_dev_lock);
    lk(&g_in_lock);
    memset(&g_in, 0, sizeof g_in);
    g_in.enabled = 1;
    ulk(&g_in_lock);
    memset(g_pmute, 0, sizeof g_pmute);
    memset(g_pheld, 0, sizeof g_pheld);
    memset(g_scope, 0, sizeof g_scope);
}

/* ── inputs ──────────────────────────────────────────────────────────── */

void xbox_FfbSetConfig(const char *key, const struct xbox_ffb_cfg *c)
{
    if (!key || !c)
        return;
    lk(&g_in_lock);
    int i = 0;
    while (i < g_in.ncfg && strcmp(g_in.cfg[i].key, key))
        i++;
    if (i == g_in.ncfg && g_in.ncfg < (int)(sizeof g_in.cfg / sizeof g_in.cfg[0])) {
        snprintf(g_in.cfg[i].key, sizeof g_in.cfg[i].key, "%s", key);
        g_in.ncfg++;
    }
    if (i < g_in.ncfg)
        g_in.cfg[i].c = *c;
    ulk(&g_in_lock);
}

void xbox_FfbSetEnabled(int on)
{
    lk(&g_in_lock);
    g_in.enabled = on != 0;
    ulk(&g_in_lock);
}

int xbox_FfbEnabled(void)
{
    int on;
    lk(&g_in_lock);
    on = g_in.enabled;
    ulk(&g_in_lock);
    return on;
}

int xbox_FfbModFrame(uint32_t player, const struct xbox_ffb_frame *f, uint64_t now)
{
    struct xbox_ffb_frame c;

    if (player >= PLAYERS || !f)
        return -1;
    memset(&c, 0, sizeof c);
    c.size = sizeof c;
    c.force = clampf(f->force, -1.0f, 1.0f);
    c.spring = clampf(f->spring, 0.0f, 1.0f);
    c.spring_centre = clampf(f->spring_centre, -1.0f, 1.0f);
    c.damper = clampf(f->damper, 0.0f, 1.0f);
    c.vibrate = clampf(f->vibrate, 0.0f, 1.0f);
    c.vibrate_hz = clampf(f->vibrate_hz, 0.0f, 200.0f);
    c.flags = f->flags;
    lk(&g_in_lock);
    g_in.p[player].frame = c;
    g_in.p[player].frame_t = now;
    g_in.p[player].has_frame = 1;
    ulk(&g_in_lock);
    return 0;
}

int xbox_FfbJolt(uint32_t player, float force, uint32_t ms, uint64_t now)
{
    struct in_player *p;
    int slot = 0;

    if (player >= PLAYERS)
        return -1;
    if (ms < XBOX_FFB_JOLT_MIN_MS)
        ms = XBOX_FFB_JOLT_MIN_MS;
    if (ms > XBOX_FFB_JOLT_MAX_MS)
        ms = XBOX_FFB_JOLT_MAX_MS;
    lk(&g_in_lock);
    p = &g_in.p[player];
    /* A free (or ended) slot, else the oldest. */
    for (int i = 0; i < XBOX_FFB_JOLTS; i++) {
        const struct jolt *j = &p->jolt[i];
        if (!j->ms || now - j->t0 >= j->ms) {
            slot = i;
            break;
        }
        if (j->t0 < p->jolt[slot].t0)
            slot = i;
    }
    p->jolt[slot].force = clampf(force, -1.0f, 1.0f);
    p->jolt[slot].ms = ms;
    p->jolt[slot].t0 = now;
    ulk(&g_in_lock);
    return 0;
}

int xbox_FfbPadRumble(uint32_t port, uint16_t low, uint16_t high)
{
    int took;

    if (port >= PLAYERS)
        return 0;
    lk(&g_in_lock);
    g_in.p[port].pad_low = (float)low / 65535.0f;
    g_in.p[port].pad_high = (float)high / 65535.0f;
    ulk(&g_in_lock);
    took = __atomic_load_n(&g_pcaps[port], __ATOMIC_ACQUIRE) != 0;
    return took;
}

void xbox_FfbTest(int kind, const char *key, uint64_t now)
{
    lk(&g_in_lock);
    g_in.test_kind = kind;
    g_in.test_t0 = now;
    snprintf(g_in.test_key, sizeof g_in.test_key, "%s", key ? key : "");
    ulk(&g_in_lock);
}

void xbox_FfbMute(unsigned bit, int on)
{
    unsigned was, now;
    lk(&g_in_lock);
    was = g_in.mutes;
    if (on)
        g_in.mutes |= bit;
    else
        g_in.mutes &= ~bit;
    now = g_in.mutes;
    ulk(&g_in_lock);
    if (was != now && trace_on()) {
        fprintf(stderr, "[FFB] mute 0x%02x -> 0x%02x\n", was, now);
        fflush(stderr);
    }
}

unsigned xbox_FfbMutes(void)
{
    unsigned m;
    lk(&g_in_lock);
    m = g_in.mutes;
    ulk(&g_in_lock);
    return m;
}

int xbox_FfbClaim(void)
{
    int rc;
    lk(&g_in_lock);
    rc = g_in.claimed ? -1 : 0;
    g_in.claimed = 1;
    ulk(&g_in_lock);
    return rc;
}

void xbox_FfbUnclaim(void)
{
    lk(&g_in_lock);
    g_in.claimed = 0;
    for (int p = 0; p < PLAYERS; p++) {
        g_in.p[p].has_frame = 0;
        memset(g_in.p[p].jolt, 0, sizeof g_in.p[p].jolt);
    }
    ulk(&g_in_lock);
}

int xbox_FfbClaimed(void)
{
    int c;
    lk(&g_in_lock);
    c = g_in.claimed;
    ulk(&g_in_lock);
    return c;
}

/* ── the tick ────────────────────────────────────────────────────────── */

static const struct xbox_ffb_cfg *cfg_of(const struct inputs *in, const char *key,
                                         struct xbox_ffb_cfg *def)
{
    for (int i = 0; i < in->ncfg; i++)
        if (!strcmp(in->cfg[i].key, key))
            return &in->cfg[i].c;
    xbox_FfbCfgDefaults(def);
    return def;
}

/* One sine for pad rumble (D8): the stronger of low and 0.6 * high picks
 * the period, and its value is the magnitude. */
static void pad_vib(float low, float high, float *mag, float *hz)
{
    float h = 0.6f * high;
    if (low >= h) {
        *mag = low;
        *hz = XBOX_FFB_LOW_HZ;
    } else {
        *mag = h;
        *hz = XBOX_FFB_HIGH_HZ;
    }
}

/* The sources into want (D7, D10). Returns the src bits; *mute gains
 * STALE while a claiming mod is quiet. */
static unsigned sources(const struct inputs *in, const struct ffb_dev *d,
                        const struct xbox_ffb_cfg *c, uint64_t now, unsigned *mute,
                        struct xbox_ffb_out *want, struct xbox_ffb_tick_info *ti, int *fresh_out)
{
    const struct in_player *p = &in->p[d->player];
    unsigned src = 0, silenced;
    int fresh = 0;
    float fade = 0.0f, mod_k = 0.0f, mod_c = 0.0f, base_k = 0.0f;
    float pl = 0.0f, ph = 0.0f, vib = 0.0f, vib_hz = 0.0f, jolt = 0.0f;

    memset(want, 0, sizeof *want);
    if (in->claimed && p->has_frame) {
        uint64_t age = now >= p->frame_t ? now - p->frame_t : 0;
        if (age <= XBOX_FFB_STALE_MS) {
            fresh = 1;
            fade = 1.0f;
        } else if (age < XBOX_FFB_STALE_MS + XBOX_FFB_FADE_MS) {
            fade = 1.0f - (float)(age - XBOX_FFB_STALE_MS) / (float)XBOX_FFB_FADE_MS;
        }
    }
    if (in->claimed && !fresh)
        *mute |= XBOX_FFB_MUTE_STALE;
    *fresh_out = fresh;
    /* STALE fades the mod and lets the base in; every other reason
     * silences the game's sources. */
    silenced = *mute & ~XBOX_FFB_MUTE_STALE;
    if (fade > 0.0f)
        ti->req = p->frame;
    if (!silenced) {
        if (fade > 0.0f) {
            const struct xbox_ffb_frame *f = &p->frame;
            src |= XBOX_FFB_SRC_MOD;
            want->constant += f->force * fade;
            mod_k = f->spring * (float)c->spring / 100.0f * fade;
            mod_c = f->spring_centre;
            want->damper_b = f->damper * (float)c->damper / 100.0f * fade;
            vib = f->vibrate * (float)c->rumble / 100.0f * fade;
            vib_hz = f->vibrate_hz > 0.0f ? f->vibrate_hz : XBOX_FFB_LOW_HZ;
        }
        for (int i = 0; in->claimed && i < XBOX_FFB_JOLTS; i++) {
            const struct jolt *j = &p->jolt[i];
            if (j->ms && now >= j->t0 && now - j->t0 < j->ms) {
                jolt += j->force * (1.0f - (float)(now - j->t0) / (float)j->ms);
                src |= XBOX_FFB_SRC_MOD;
            }
        }
        want->constant += jolt;
        if ((!in->claimed || (fresh && (p->frame.flags & XBOX_FFB_PASS_PAD_RUMBLE)))
            && (p->pad_low > 0.0f || p->pad_high > 0.0f)) {
            src |= XBOX_FFB_SRC_PAD;
            pl = p->pad_low * (float)c->rumble / 100.0f;
            ph = p->pad_high * (float)c->rumble / 100.0f;
        }
        if (!in->claimed || !fresh) {
            base_k = (float)c->centring / 100.0f * (1.0f - fade);
            if (base_k > 0.0f)
                src |= XBOX_FFB_SRC_BASE;
        }
    }
    want->spring_k = mod_k + base_k;
    /* The base pulls to the middle; a fading mod's spring hands over. */
    want->spring_c = want->spring_k > 0.0f ? mod_k * mod_c / want->spring_k : 0.0f;
    {
        float pm = 0.0f, phz = 0.0f;
        pad_vib(pl, ph, &pm, &phz);
        if (pm >= vib) {
            want->vib_mag = pm;
            want->vib_hz = pm > 0.0f ? phz : 0.0f;
        } else {
            want->vib_mag = vib;
            want->vib_hz = vib_hz;
        }
        want->lr_low = pl > vib ? pl : vib;
        want->lr_high = ph;
    }
    /* The menu's test, through the whole pipeline at the player's
     * strength: muted by every reason but the menu it runs from. */
    if (in->test_kind && now >= in->test_t0 && now - in->test_t0 < XBOX_FFB_TEST_MS
        && (!in->test_key[0] || !strcmp(in->test_key, d->key))
        && !(*mute & ~(XBOX_FFB_MUTE_MENU | XBOX_FFB_MUTE_STALE))) {
        src |= XBOX_FFB_SRC_TEST;
        switch (in->test_kind) {
        case XBOX_FFB_TEST_LEFT:  want->constant += -0.6f; break;
        case XBOX_FFB_TEST_RIGHT: want->constant += 0.6f;  break;
        default:
            want->vib_mag = 0.8f;
            want->vib_hz = XBOX_FFB_LOW_HZ;
            want->lr_low = 0.8f;
            want->lr_high = 0.4f;
            break;
        }
    }
    ti->jolt = jolt;
    ti->pad_low = p->pad_low;
    ti->pad_high = p->pad_high;
    return src;
}

#define STEP_CONST (1.0f / 512.0f)
#define STEP_COEF  (1.0f / 256.0f)

static int moved(float a, float b, float step)
{
    return fabsf(a - b) > step;
}

/* g_dev_lock held. The diffing (D8): an effect is updated only past its
 * step, so a steady force sends nothing. */
static void apply(struct ffb_dev *d, const struct xbox_ffb_out *o, uint64_t now)
{
    struct xbox_ffb_effect e;
    const struct xbox_ffb_ops *ops = d->ops;

    for (int k = 0; k < XBOX_FFB_FX_COUNT; k++) {
        int upd = 0;
        if (!d->created[k])
            continue;
        e = d->sent[k];
        switch (k) {
        case XBOX_FFB_FX_CONSTANT:
            e.level = o->constant;
            upd = moved(e.level, d->sent[k].level, STEP_CONST)
                  || (e.level == 0.0f && d->sent[k].level != 0.0f);
            break;
        case XBOX_FFB_FX_SPRING:
            e.coeff = o->spring_k;
            e.centre = o->spring_c;
            upd = moved(e.coeff, d->sent[k].coeff, STEP_COEF)
                  || moved(e.centre, d->sent[k].centre, STEP_COEF)
                  || (e.coeff == 0.0f && d->sent[k].coeff != 0.0f);
            break;
        case XBOX_FFB_FX_DAMPER:
            e.coeff = o->damper_b;
            upd = moved(e.coeff, d->sent[k].coeff, STEP_COEF)
                  || (e.coeff == 0.0f && d->sent[k].coeff != 0.0f);
            break;
        case XBOX_FFB_FX_SINE:
            e.magnitude = o->vib_mag;
            e.period_ms = o->vib_hz > 0.0f ? (uint32_t)lroundf(1000.0f / o->vib_hz)
                                           : d->sent[k].period_ms;
            upd = moved(e.magnitude, d->sent[k].magnitude, STEP_COEF)
                  || (e.magnitude == 0.0f && d->sent[k].magnitude != 0.0f)
                  || (e.magnitude > 0.0f && e.period_ms != d->sent[k].period_ms);
            break;
        case XBOX_FFB_FX_LEFTRIGHT:
            e.large = o->lr_low;
            e.small = o->lr_high;
            upd = moved(e.large, d->sent[k].large, STEP_COEF)
                  || moved(e.small, d->sent[k].small, STEP_COEF)
                  || ((e.large == 0.0f && d->sent[k].large != 0.0f)
                      || (e.small == 0.0f && d->sent[k].small != 0.0f));
            break;
        }
        if (upd && ops->update && ops->update(d->dev, k, &e) == 0) {
            d->sent[k] = e;
            d->nupd[k]++;
            ops_note(d, "update", k);
        }
    }
    if ((d->caps & XBOX_FFB_HW_RUMBLE) && ops->rumble
        && !(d->caps & (XBOX_FFB_HW_LEFTRIGHT | XBOX_FFB_HW_SINE | XBOX_FFB_HW_CONSTANT))) {
        int chg = moved(o->rumble_low, d->rumble_low, STEP_COEF)
                  || moved(o->rumble_high, d->rumble_high, STEP_COEF)
                  || ((o->rumble_low == 0.0f) != (d->rumble_low == 0.0f))
                  || ((o->rumble_high == 0.0f) != (d->rumble_high == 0.0f));
        int held = (o->rumble_low > 0.0f || o->rumble_high > 0.0f) && now - d->rumble_t >= 200;
        /* SDL rumble needs a duration: 250 ms, renewed while held, so a
         * lost stop ends on its own. */
        if (chg || held) {
            int on = o->rumble_low > 0.0f || o->rumble_high > 0.0f;
            ops->rumble(d->dev, o->rumble_low, o->rumble_high, on ? 250u : 0u);
            d->rumble_low = o->rumble_low;
            d->rumble_high = o->rumble_high;
            d->rumble_t = now;
            ops_note(d, "rumble", -1);
        }
    }
}

static void scope_put(int player, const struct xbox_ffb_out *o, float steer, unsigned mute)
{
    struct scope *s = &g_scope[player];
    unsigned q = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    struct xbox_ffb_scope_pt pt;

    pt.force = o->constant;
    pt.angle = steer;
    pt.vib = o->vib_mag > o->lr_low ? o->vib_mag : o->lr_low;
    if (o->rumble_low > pt.vib)
        pt.vib = o->rumble_low;
    pt.mute = (mute & ~XBOX_FFB_MUTE_STALE) != 0;
    __atomic_store_n(&s->seq, q + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s->pt[s->n % XBOX_FFB_SCOPE] = pt;
    __atomic_store_n(&s->n, s->n + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s->seq, q + 2, __ATOMIC_RELEASE);
}

/* g_dev_lock held. The runaway guard (XBOX_FFB_RUNAWAY_TICKS): a rim
 * speeding away from the spring's centre while the force commanded pulls
 * the other way is a motor running backwards, so the emulated terms, which
 * would then push it to the stop and damp negatively, are held off. A
 * correct wheel released or let go only ever accelerates with the command,
 * and a hand turning the rim against the spring decelerates before the
 * lock. Hardware conditions need no guard: their sign is the firmware's. */
static void runaway(struct ffb_dev *d, const struct xbox_ffb_cfg *c, const struct xbox_ffb_out *want,
                    const struct xbox_ffb_out *out, float steer, float vel)
{
    float acc = vel - d->prev_vel;
    int emu = (d->caps & XBOX_FFB_HW_CONSTANT)
              && ((!(d->caps & XBOX_FFB_HW_SPRING) && want->spring_k > 0.0f)
                  || (!(d->caps & XBOX_FFB_HW_DAMPER) && want->damper_b > 0.0f));

    d->prev_vel = vel;
    if (!emu || d->emu_held) {
        d->run_n = 0;
        return;
    }
    if ((steer - want->spring_c) * vel > 0.0f && vel * acc > 0.0f && out->constant * acc < 0.0f
        && fabsf(out->constant) > 0.02f && fabsf(vel) > 0.01f) {
        d->run_n++;
    } else {
        d->run_n = 0;
        return;
    }
    if (d->run_n < XBOX_FFB_RUNAWAY_TICKS || fabsf(steer) < XBOX_FFB_RUNAWAY_STEER)
        return;
    d->emu_held = 1;
    d->held_invert = c->invert;
    d->run_n = 0;
    __atomic_store_n(&g_pheld[d->player], 1, __ATOMIC_RELEASE);
    fprintf(stderr, "[FFB] %s: the rim ran to the lock against its centring spring, so this"
            " wheel's force looks reversed: its emulated spring and damper are off until"
            " Invert force changes (Wheel page)\n", d->key);
    fflush(stderr);
}

void xbox_FfbTick(uint64_t now)
{
    static struct inputs in;            /* the tick's copy; one ticker */

    lk(&g_in_lock);
    in = g_in;
    ulk(&g_in_lock);
    lk(&g_dev_lock);
    for (int i = 0; i < XBOX_FFB_MAX_DEV; i++) {
        struct ffb_dev *d = &g_dev[i];
        struct xbox_ffb_cfg def;
        const struct xbox_ffb_cfg *c;
        struct xbox_ffb_out want, out;
        struct xbox_ffb_tick_info ti;
        float angle = 0.0f, steer = 0.0f, vel_norm = 0.0f;
        unsigned mute, src;
        int fresh = 0;

        if (!d->used)
            continue;
        c = cfg_of(&in, d->key, &def);
        memset(&ti, 0, sizeof ti);
        if (d->pos && !d->pos(d->pos_ud, &angle, &steer))
            angle = steer = 0.0f;
        if (d->last_t && now > d->last_t) {
            float dt = (float)(now - d->last_t) / 1000.0f;
            float a = dt / 0.05f;       /* the rate smoothed over 50 ms */
            float sv = (steer - d->prev_steer) / dt;
            d->rate += ((angle - d->prev_angle) / dt - d->rate) * (a > 1.0f ? 1.0f : a);
            /* The emulated damper's velocity: steer a second over 10,
             * averaged over 3 ticks against the axis' quantisation. */
            d->vel[d->nvel++ % 3] = sv / 10.0f;
        }
        for (int k = 0; k < 3 && k < d->nvel; k++)
            vel_norm += d->vel[k];
        if (d->nvel)
            vel_norm /= (float)(d->nvel < 3 ? d->nvel : 3);
        d->prev_angle = angle;
        d->prev_steer = steer;
        d->last_t = now;

        mute = in.mutes | ((!in.enabled || !c->on) ? XBOX_FFB_MUTE_OFF : 0u);
        src = sources(&in, d, c, now, &mute, &want, &ti, &fresh);
        if (d->emu_held && c->invert != d->held_invert) {
            d->emu_held = 0;
            __atomic_store_n(&g_pheld[d->player], 0, __ATOMIC_RELEASE);
        }
        if (d->emu_held) {
            if (!(d->caps & XBOX_FFB_HW_SPRING))
                want.spring_k = 0.0f;
            if (!(d->caps & XBOX_FFB_HW_DAMPER))
                want.damper_b = 0.0f;
        }
        xbox_FfbMap(d->caps, c, &want, steer, vel_norm, now, &out);
        runaway(d, c, &want, &out, steer, vel_norm);
        apply(d, &out, now);
        if (trace_on()) {
            if (d->was_fresh && !fresh)
                fprintf(stderr, "[FFB] player %d: the mod's frames went stale; fading over"
                        " %d ms\n", d->player + 1, XBOX_FFB_FADE_MS);
            if ((mute ^ d->last_mute) & ~XBOX_FFB_MUTE_STALE)
                fprintf(stderr, "[FFB] player %d mute 0x%02x\n", d->player + 1, mute);
            if (fabsf(out.constant) > d->peak)
                d->peak = fabsf(out.constant);
            if (now - d->stat_t >= 1000) {
                if (d->stat_t && (d->peak > 0.0f || d->nupd[0] || d->nupd[1]))
                    fprintf(stderr, "[FFB] player %d: peak %.2f, updates const %u spring %u"
                            " damper %u sine %u lr %u, mute 0x%02x\n", d->player + 1,
                            (double)d->peak, d->nupd[0], d->nupd[1], d->nupd[2], d->nupd[3],
                            d->nupd[4], mute);
                d->stat_t = now;
                d->peak = 0.0f;
                memset(d->nupd, 0, sizeof d->nupd);
            }
        }
        d->was_fresh = fresh;
        d->last_mute = mute;
        __atomic_store_n(&g_pmute[d->player], mute, __ATOMIC_RELEASE);
        scope_put(d->player, &out, steer, mute);
        if (d->ops->record) {
            ti.t_ms = now;
            ti.player = d->player;
            ti.src = src;
            ti.mute = mute;
            ti.out = out;
            ti.angle_deg = angle;
            ti.steer = steer;
            ti.rate_dps = d->rate;
            ti.ops = d->ops_log;
            d->ops->record(d->dev, &ti);
        }
        d->ops_log[0] = 0;
    }
    ulk(&g_dev_lock);
}

/* ── readers ─────────────────────────────────────────────────────────── */

uint32_t xbox_FfbCaps(uint32_t player)
{
    return player < PLAYERS ? __atomic_load_n(&g_pcaps[player], __ATOMIC_ACQUIRE) : 0;
}

uint32_t xbox_FfbCanMask(uint32_t player)
{
    uint32_t caps, m = 0;
    unsigned mute;

    if (player >= PLAYERS)
        return 0;
    caps = __atomic_load_n(&g_pcaps[player], __ATOMIC_ACQUIRE);
    mute = __atomic_load_n(&g_pmute[player], __ATOMIC_ACQUIRE);
    if (!caps || (mute & ~XBOX_FFB_MUTE_STALE))
        return 0;
    if (caps & XBOX_FFB_HW_CONSTANT)
        m |= XBOX_FFB_CAN_FORCE | XBOX_FFB_CAN_SPRING | XBOX_FFB_CAN_DAMPER
           | XBOX_FFB_CAN_VIBRATE;
    if (caps & XBOX_FFB_HW_SPRING)
        m |= XBOX_FFB_CAN_SPRING;
    if (caps & XBOX_FFB_HW_DAMPER)
        m |= XBOX_FFB_CAN_DAMPER;
    if (caps & (XBOX_FFB_HW_SINE | XBOX_FFB_HW_LEFTRIGHT | XBOX_FFB_HW_RUMBLE))
        m |= XBOX_FFB_CAN_VIBRATE;
    return m;
}

int xbox_FfbEmuHeld(uint32_t player)
{
    return player < PLAYERS ? __atomic_load_n(&g_pheld[player], __ATOMIC_ACQUIRE) : 0;
}

void xbox_FfbDescribe(uint32_t player, char *buf, size_t n)
{
    if (!n)
        return;
    describe_caps(xbox_FfbCaps(player), buf, n);
}

int xbox_FfbScope(uint32_t player, struct xbox_ffb_scope_pt *out, int max)
{
    struct scope *s;

    if (player >= PLAYERS || max <= 0)
        return 0;
    s = &g_scope[player];
    for (int tries = 0; tries < 8; tries++) {
        unsigned q = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        uint32_t n, have;
        int cnt;
        if (q & 1)
            continue;
        n = __atomic_load_n(&s->n, __ATOMIC_RELAXED);
        have = n < XBOX_FFB_SCOPE ? n : XBOX_FFB_SCOPE;
        cnt = (int)(have < (uint32_t)max ? have : (uint32_t)max);
        for (int i = 0; i < cnt; i++)
            out[i] = s->pt[(n - (uint32_t)cnt + (uint32_t)i) % XBOX_FFB_SCOPE];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) == q)
            return cnt;
    }
    return 0;
}

uint32_t xbox_FfbScopeSeq(uint32_t player)
{
    return player < PLAYERS ? __atomic_load_n(&g_scope[player].n, __ATOMIC_ACQUIRE) : 0;
}
