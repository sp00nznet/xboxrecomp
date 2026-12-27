/**
 * xbox_input ffb_rec -- the recording force device (ffb.h; openspec
 * change wheel-page-ffb D11.2).
 *
 * A struct xbox_ffb_ops that drives no hardware: it reports the caps it was
 * given, so each fallback of D6 can be forced, keeps the effects' last
 * parameters (the virtual wheel's physics reads them back as the torque a
 * wheel's firmware would make), and writes one CSV row per tick per device
 * with the operations of that tick. Pure C and stdio, so it builds on every
 * host and tests/input_ffb counts its calls.
 */
#include "ffb.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* About 3 hours at 100 Hz: past it, one [FFB] line and no more rows. */
#define REC_CAP_BYTES (64ull << 20)

struct xbox_ffb_rec {
    uint32_t caps;
    int      running[XBOX_FFB_FX_COUNT];
    struct xbox_ffb_effect fx[XBOX_FFB_FX_COUNT];
    struct xbox_ffb_rec_counts n;
    int      writes;                    /* holds a reference on the file */
};

/* The one file of the run, shared by every recording device. */
static FILE    *g_file;
static int      g_refs;
static uint64_t g_bytes;
static int      g_capped;
static uint64_t g_flushed_t;
static char     g_path[512];

static const char *const k_caps[] = {
    "constant", "spring", "damper", "sine", "leftright", "rumble", "autocentre", "gain",
};

uint32_t xbox_FfbCapsFromNames(const char *names)
{
    uint32_t caps = 0;
    const char *p = names;

    while (p && *p) {
        size_t k = strcspn(p, "+,|");
        for (unsigned i = 0; i < sizeof k_caps / sizeof k_caps[0]; i++)
            if (strlen(k_caps[i]) == k && !strncmp(p, k_caps[i], k))
                caps |= 1u << i;
        p += k;
        if (*p)
            p++;
    }
    return caps;
}

int xbox_FfbFakeSpec(const char *spec, char *path, size_t n, uint32_t *caps, int *phantom)
{
    const char *p = spec;
    size_t k;

    if (!spec || !*spec)
        return 0;
    *caps = 0xFFu;
    *phantom = 0;
    k = strcspn(p, ";");
    snprintf(path, n, "%.*s", (int)(k < n ? k : n - 1), p);
    p += k;
    while (*p == ';') {
        p++;
        k = strcspn(p, ";");
        if (!strncmp(p, "caps=", 5) && k > 5) {
            char buf[160];
            snprintf(buf, sizeof buf, "%.*s", (int)(k - 5), p + 5);
            *caps = xbox_FfbCapsFromNames(buf);
        } else if (k == 7 && !strncmp(p, "phantom", 7)) {
            *phantom = 1;
        } else if (k) {
            fprintf(stderr, "[FFB] ffb_fake: unknown option '%.*s' (caps=..., phantom)\n",
                    (int)k, p);
        }
        p += k;
    }
    return 1;
}

static void row_header(void)
{
    static const char hdr[] =
        "t_ms,player,src,mute,req_force,req_spring,req_centre,req_damper,req_vib,"
        "req_vib_hz,jolt,pad_low,pad_high,out_constant,out_spring_k,out_spring_c,"
        "out_damper,out_vib_mag,out_vib_hz,out_lr_low,out_lr_high,out_rumble_low,"
        "out_rumble_high,angle_deg,steer,rate_dps,ops\n";
    g_bytes += fwrite(hdr, 1, sizeof hdr - 1, g_file);
}

struct xbox_ffb_rec *xbox_FfbRecOpen(const char *path, uint32_t caps)
{
    struct xbox_ffb_rec *r = calloc(1, sizeof *r);

    if (!r)
        return NULL;
    r->caps = caps;
    if (path && *path) {
        if (!g_file) {
            g_file = fopen(path, "w");
            if (!g_file) {
                fprintf(stderr, "[FFB] ffb_fake: %s would not open; recording nothing\n", path);
                fflush(stderr);
            } else {
                snprintf(g_path, sizeof g_path, "%s", path);
                g_bytes = 0;
                g_capped = 0;
                g_flushed_t = 0;
                row_header();
                fprintf(stderr, "[FFB] recording to %s\n", path);
                fflush(stderr);
            }
        }
        if (g_file) {
            g_refs++;
            r->writes = 1;
        }
    }
    return r;
}

static uint32_t rec_caps(void *dev)
{
    return ((struct xbox_ffb_rec *)dev)->caps;
}

static int rec_create(void *dev, int kind)
{
    struct xbox_ffb_rec *r = dev;
    if (kind < 0 || kind >= XBOX_FFB_FX_COUNT)
        return -1;
    memset(&r->fx[kind], 0, sizeof r->fx[kind]);
    r->n.create++;
    return 0;
}

static int rec_update(void *dev, int kind, const struct xbox_ffb_effect *e)
{
    struct xbox_ffb_rec *r = dev;
    if (kind < 0 || kind >= XBOX_FFB_FX_COUNT)
        return -1;
    r->fx[kind] = *e;
    r->n.update++;
    return 0;
}

static int rec_run(void *dev, int kind)
{
    struct xbox_ffb_rec *r = dev;
    if (kind < 0 || kind >= XBOX_FFB_FX_COUNT)
        return -1;
    r->running[kind] = 1;
    r->n.run++;
    return 0;
}

static int rec_stop_all(void *dev)
{
    struct xbox_ffb_rec *r = dev;
    memset(r->running, 0, sizeof r->running);
    r->n.stop_all++;
    return 0;
}

static int rec_rumble(void *dev, float low, float high, uint32_t ms)
{
    struct xbox_ffb_rec *r = dev;
    (void)ms;
    r->n.rumble++;
    r->n.rumble_low = low;
    r->n.rumble_high = high;
    return 0;
}

static int rec_autocentre(void *dev, int percent)
{
    struct xbox_ffb_rec *r = dev;
    r->n.autocentre++;
    r->n.last_autocentre = percent;
    return 0;
}

/* What the last device left behind as it closed (tests read it after a
 * detach has freed the device). Written under the model's device lock. */
static struct xbox_ffb_rec_counts g_last_closed;

void xbox_FfbRecLastClosed(struct xbox_ffb_rec_counts *out)
{
    *out = g_last_closed;
}

static void rec_close(void *dev)
{
    struct xbox_ffb_rec *r = dev;
    g_last_closed = r->n;
    if (r->writes && g_file && --g_refs <= 0) {
        fclose(g_file);
        g_file = NULL;
        g_refs = 0;
        fprintf(stderr, "[FFB] recording closed %s\n", g_path);
        fflush(stderr);
    }
    free(r);
}

static void src_letters(unsigned src, char *b)
{
    int k = 0;
    if (src & XBOX_FFB_SRC_MOD)  b[k++] = 'm';
    if (src & XBOX_FFB_SRC_PAD)  b[k++] = 'p';
    if (src & XBOX_FFB_SRC_BASE) b[k++] = 'b';
    if (src & XBOX_FFB_SRC_TEST) b[k++] = 't';
    b[k] = 0;
}

static void rec_record(void *dev, const struct xbox_ffb_tick_info *t)
{
    struct xbox_ffb_rec *r = dev;
    char src[8];
    int w;

    r->n.rows++;
    if (!r->writes || !g_file || g_capped)
        return;
    src_letters(t->src, src);
    w = fprintf(g_file,
                "%llu,%d,%s,%x,%.4f,%.4f,%.4f,%.4f,%.4f,%.1f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,"
                "%.4f,%.4f,%.1f,%.4f,%.4f,%.4f,%.4f,%.2f,%.4f,%.1f,%s\n",
                (unsigned long long)t->t_ms, t->player + 1, src, t->mute,
                (double)t->req.force, (double)t->req.spring, (double)t->req.spring_centre,
                (double)t->req.damper, (double)t->req.vibrate, (double)t->req.vibrate_hz,
                (double)t->jolt, (double)t->pad_low, (double)t->pad_high,
                (double)t->out.constant, (double)t->out.spring_k, (double)t->out.spring_c,
                (double)t->out.damper_b, (double)t->out.vib_mag, (double)t->out.vib_hz,
                (double)t->out.lr_low, (double)t->out.lr_high, (double)t->out.rumble_low,
                (double)t->out.rumble_high, (double)t->angle_deg, (double)t->steer,
                (double)t->rate_dps, t->ops ? t->ops : "");
    if (w > 0)
        g_bytes += (uint64_t)w;
    if (g_bytes >= REC_CAP_BYTES) {
        g_capped = 1;
        fprintf(stderr, "[FFB] ffb_fake: %s reached %llu MB; no more rows\n", g_path,
                (unsigned long long)(REC_CAP_BYTES >> 20));
        fflush(stderr);
        fflush(g_file);
    } else if (t->t_ms - g_flushed_t >= 1000) {
        g_flushed_t = t->t_ms;
        fflush(g_file);
    }
}

const struct xbox_ffb_ops xbox_ffb_rec_ops = {
    rec_caps, rec_create, rec_update, rec_run, rec_stop_all, rec_rumble, rec_autocentre,
    rec_close, rec_record,
};

float xbox_FfbRecTorque(const struct xbox_ffb_rec *r, float steer, float vel_norm)
{
    float t = 0.0f;

    if (!r)
        return 0.0f;
    if (r->running[XBOX_FFB_FX_CONSTANT])
        t += r->fx[XBOX_FFB_FX_CONSTANT].level;
    if (r->running[XBOX_FFB_FX_SPRING])
        t += -r->fx[XBOX_FFB_FX_SPRING].coeff * (steer - r->fx[XBOX_FFB_FX_SPRING].centre);
    if (r->running[XBOX_FFB_FX_DAMPER])
        t += -r->fx[XBOX_FFB_FX_DAMPER].coeff * vel_norm;
    return t > 1.0f ? 1.0f : t < -1.0f ? -1.0f : t;
}

void xbox_FfbRecCounts(const struct xbox_ffb_rec *r, struct xbox_ffb_rec_counts *out)
{
    if (r)
        *out = r->n;
    else
        memset(out, 0, sizeof *out);
}

void xbox_FfbRecFlush(void)
{
    if (g_file)
        fflush(g_file);
}
