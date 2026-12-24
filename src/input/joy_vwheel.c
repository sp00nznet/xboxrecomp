/**
 * xbox_input joy_vwheel -- the virtual wheel's script and physics
 * (joy_vwheel.h; openspec change wheel-page-ffb D11.1).
 */
#include "joy_vwheel.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PI_F 3.14159265f

int xbox_VWheelPreset(struct xbox_vwheel *vw, const char *name)
{
    memset(vw, 0, sizeof *vw);
    vw->clock_g = -1;
    vw->hands_on = 1;
    /* A DFGT-class wheel (D11.1): the rim and motor's inertia, the gear
     * train's friction, about 2 N m at the rim. */
    vw->inertia = 0.02f;
    vw->friction = 0.05f;
    vw->torque = 2.0f;
    vw->degrees = 900;
    vw->nhats = 1;
    vw->nbuttons = 25;
    vw->vid = 0x046d;
    if (name && !strcmp(name, "dfgt")) {
        vw->pid = 0xc29a;
        vw->naxes = 3;
        snprintf(vw->name, sizeof vw->name, "Driving Force GT");
        return 0;
    }
    if (name && !strcmp(name, "g29")) {
        vw->pid = 0xc24f;
        vw->naxes = 4;
        snprintf(vw->name, sizeof vw->name, "G29 Driving Force Racing Wheel");
        return 0;
    }
    return -1;
}

static int fail(char *err, size_t n, const char *file, int line, const char *fmt, const char *a)
{
    char msg[160];
    snprintf(msg, sizeof msg, fmt, a);
    if (err && n)
        snprintf(err, n, "%s:%d: %s", file ? file : "script", line, msg);
    return -1;
}

static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

/* "key=value" words after a device or physics line. */
static int kv_float(const char *w, const char *key, float *out)
{
    size_t k = strlen(key);
    char *end;
    double v;
    if (strncmp(w, key, k) || w[k] != '=')
        return 0;
    v = strtod(w + k + 1, &end);
    if (end == w + k + 1)
        return -1;
    *out = (float)v;
    return 1;
}

static int hat_bits(const char *v, size_t k)
{
    static const struct { const char *n; int b; } t[] = {
        { "centre", 0 }, { "center", 0 }, { "up", 1 }, { "right", 2 }, { "down", 4 },
        { "left", 8 }, { "upright", 3 }, { "downright", 6 }, { "downleft", 12 },
        { "upleft", 9 },
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (strlen(t[i].n) == k && !strncmp(v, t[i].n, k))
            return t[i].b;
    return -1;
}

/* One "<clock>:<what>" word. */
static int parse_step(struct xbox_vwheel *vw, const char *w, size_t len, const char *file,
                      int line, char *err, size_t n)
{
    char buf[96], *colon, *eq, *what, *val, *tilde, *end;
    struct xbox_vwheel_step st;
    int g = 0;

    if (len >= sizeof buf)
        return fail(err, n, file, line, "step too long: %s", "");
    memcpy(buf, w, len);
    buf[len] = 0;
    memset(&st, 0, sizeof st);
    st.line = line;
    if (!(colon = strchr(buf, ':')))
        return fail(err, n, file, line, "'%s': a step is <ms>:<what> or g<poll>:<what>", buf);
    *colon = 0;
    what = colon + 1;
    if (buf[0] == 'g') {
        g = 1;
        st.at = strtoull(buf + 1, &end, 10);
        if (end == buf + 1 || *end)
            return fail(err, n, file, line, "'%s' is not a poll count", buf);
    } else {
        st.at = strtoull(buf, &end, 10);
        if (end == buf || *end)
            return fail(err, n, file, line, "'%s' is not a time in ms", buf);
    }
    /* One clock per script: mixing them would order steps by two
     * unrelated counts. */
    if (vw->clock_g >= 0 && vw->clock_g != g)
        return fail(err, n, file, line, "'%s': one clock per script (ms or g<poll>)", buf);
    vw->clock_g = g;
    if (!strcmp(what, "@end")) {
        st.kind = XBOX_VW_END;
    } else {
        if (!(eq = strchr(what, '=')))
            return fail(err, n, file, line, "'%s': a step sets name=value", what);
        *eq = 0;
        val = eq + 1;
        if ((tilde = strchr(val, '~'))) {
            *tilde = 0;
            st.ramp_ms = (uint32_t)strtoul(tilde + 1, &end, 10);
            if (end == tilde + 1 || *end)
                return fail(err, n, file, line, "'~%s' is not a ramp in ms", tilde + 1);
        }
        if (!strcmp(what, "steer") || !strcmp(what, "throttle") || !strcmp(what, "brake")) {
            st.kind = what[0] == 's' ? XBOX_VW_STEER : what[0] == 't' ? XBOX_VW_THROTTLE
                                                                     : XBOX_VW_BRAKE;
            st.value = (float)strtod(val, &end);
            if (end == val || *end)
                return fail(err, n, file, line, "'%s' is not a number", val);
            if (st.kind != XBOX_VW_STEER && (st.value < 0.0f || st.value > 1.0f))
                return fail(err, n, file, line, "%s is 0 to 1", what);
        } else if (!strncmp(what, "button", 6)) {
            st.kind = XBOX_VW_BUTTON;
            st.idx = (int)strtol(what + 6, &end, 10);
            if (end == what + 6 || *end || st.idx < 0 || st.idx >= XBOX_VWHEEL_BUTTONS)
                return fail(err, n, file, line, "'%s': buttons are button0 to button31", what);
            if (strcmp(val, "0") && strcmp(val, "1"))
                return fail(err, n, file, line, "'%s': a button is 0 or 1", val);
            st.value = (float)(val[0] - '0');
        } else if (!strncmp(what, "hat", 3)) {
            int b;
            st.kind = XBOX_VW_HAT;
            st.idx = (int)strtol(what + 3, &end, 10);
            if (end == what + 3 || *end || st.idx < 0 || st.idx >= XBOX_VWHEEL_HATS)
                return fail(err, n, file, line, "'%s': hats are hat0 and hat1", what);
            if ((b = hat_bits(val, strlen(val))) < 0)
                return fail(err, n, file, line, "'%s': a hat is centre, up, down, left, right"
                            " or a diagonal (upleft ...)", val);
            st.value = (float)b;
        } else if (!strcmp(what, "hands")) {
            st.kind = XBOX_VW_HANDS;
            if (strcmp(val, "on") && strcmp(val, "off"))
                return fail(err, n, file, line, "'%s': hands are on or off", val);
            st.value = !strcmp(val, "on");
        } else {
            return fail(err, n, file, line, "'%s': steps are steer, throttle, brake, buttonN,"
                        " hatN, hands and @end", what);
        }
    }
    if (vw->nsteps >= XBOX_VWHEEL_STEPS)
        return fail(err, n, file, line, "more than %s steps", "512");
    vw->step[vw->nsteps++] = st;
    return 0;
}

static int parse_device(struct xbox_vwheel *vw, const char *p, const char *file, int line,
                        char *err, size_t n)
{
    unsigned v, d;
    char *end;

    p = skip_ws(p);
    v = (unsigned)strtoul(p, &end, 16);
    if (end == p || *end != ':')
        return fail(err, n, file, line, "device wants vvvv:pppp, got '%s'", p);
    d = (unsigned)strtoul(end + 1, &end, 16);
    vw->vid = (uint16_t)v;
    vw->pid = (uint16_t)d;
    p = skip_ws(end);
    if (*p == '"') {
        const char *q = strchr(p + 1, '"');
        if (!q)
            return fail(err, n, file, line, "device: the name's quote is not closed%s", "");
        snprintf(vw->name, sizeof vw->name, "%.*s", (int)(q - p - 1), p + 1);
        p = q + 1;
    }
    while (*(p = skip_ws(p))) {
        size_t k = strcspn(p, " \t");
        char w[48];
        float f = 0.0f;
        snprintf(w, sizeof w, "%.*s", (int)(k < sizeof w ? k : sizeof w - 1), p);
        if (kv_float(w, "degrees", &f) > 0 && f >= 90.0f && f <= 2520.0f)
            vw->degrees = (int)f;
        else if (kv_float(w, "axes", &f) > 0 && f >= 1.0f && f <= 6.0f)
            vw->naxes = (int)f;
        else if (kv_float(w, "buttons", &f) > 0 && f >= 0.0f && f <= XBOX_VWHEEL_BUTTONS)
            vw->nbuttons = (int)f;
        else if (kv_float(w, "hats", &f) > 0 && f >= 0.0f && f <= XBOX_VWHEEL_HATS)
            vw->nhats = (int)f;
        else
            return fail(err, n, file, line, "device: '%s' (degrees=90..2520, axes=1..6,"
                        " buttons=0..32, hats=0..2)", w);
        p += k;
    }
    return 0;
}

static int parse_physics(struct xbox_vwheel *vw, const char *p, const char *file, int line,
                         char *err, size_t n)
{
    while (*(p = skip_ws(p))) {
        size_t k = strcspn(p, " \t");
        char w[48];
        float f = 0.0f;
        snprintf(w, sizeof w, "%.*s", (int)(k < sizeof w ? k : sizeof w - 1), p);
        if (kv_float(w, "inertia", &f) > 0 && f > 0.0f)
            vw->inertia = f;
        else if (kv_float(w, "friction", &f) > 0 && f >= 0.0f)
            vw->friction = f;
        else if (kv_float(w, "torque", &f) > 0 && f >= 0.0f)
            vw->torque = f;
        else
            return fail(err, n, file, line, "physics: '%s' (inertia=, friction=, torque=,"
                        " positive)", w);
        p += k;
    }
    return 0;
}

int xbox_VWheelParse(struct xbox_vwheel *vw, const char *text, const char *name, char *err,
                     size_t n)
{
    int line = 0;
    const char *p = text;

    while (p && *p) {
        size_t len = strcspn(p, "\r\n");
        char buf[512];
        const char *q;
        line++;
        snprintf(buf, sizeof buf, "%.*s", (int)(len < sizeof buf ? len : sizeof buf - 1), p);
        p += len;
        if (*p == '\r')
            p++;
        if (*p == '\n')
            p++;
        {
            char *hash = strchr(buf, '#');
            if (hash)
                *hash = 0;
        }
        q = skip_ws(buf);
        if (!*q)
            continue;
        if (!strncmp(q, "device", 6) && (q[6] == ' ' || q[6] == '\t')) {
            if (parse_device(vw, q + 6, name, line, err, n))
                return -1;
            continue;
        }
        if (!strncmp(q, "physics", 7) && (q[7] == ' ' || q[7] == '\t')) {
            if (parse_physics(vw, q + 7, name, line, err, n))
                return -1;
            continue;
        }
        while (*(q = skip_ws(q))) {
            size_t k = strcspn(q, " \t");
            if (parse_step(vw, q, k, name, line, err, n))
                return -1;
            q += k;
        }
    }
    /* Steps run in time order; a stable sort keeps a line's order for a
     * tie. */
    for (int i = 1; i < vw->nsteps; i++) {
        struct xbox_vwheel_step s = vw->step[i];
        int j = i;
        while (j > 0 && vw->step[j - 1].at > s.at) {
            vw->step[j] = vw->step[j - 1];
            j--;
        }
        vw->step[j] = s;
    }
    return 0;
}

int xbox_VWheelLoad(struct xbox_vwheel *vw, const char *spec, char *err, size_t n)
{
    FILE *f;
    char *text;
    long len;
    int rc;

    if (!spec || !*spec)
        return fail(err, n, "joy_virtual", 0, "empty%s", "");
    if (spec[0] != '@') {
        if (xbox_VWheelPreset(vw, spec) == 0)
            return 0;
        return fail(err, n, "joy_virtual", 0, "'%s': dfgt, g29 or @<script>", spec);
    }
    xbox_VWheelPreset(vw, "dfgt");
    if (!(f = fopen(spec + 1, "rb")))
        return fail(err, n, spec + 1, 0, "would not open%s", "");
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0 || len > (1 << 20) || !(text = malloc((size_t)len + 1))) {
        fclose(f);
        return fail(err, n, spec + 1, 0, "too large%s", "");
    }
    len = (long)fread(text, 1, (size_t)len, f);
    fclose(f);
    text[len] = 0;
    rc = xbox_VWheelParse(vw, text, spec + 1, err, n);
    free(text);
    return rc;
}

static float ramp_value(const struct xbox_vwheel *vw, int ch, uint64_t now)
{
    uint64_t dt;
    if (!vw->ramp[ch].ms || now <= vw->ramp[ch].t0)
        return now >= vw->ramp[ch].t0 && !vw->ramp[ch].ms ? vw->ramp[ch].to : vw->ramp[ch].from;
    dt = now - vw->ramp[ch].t0;
    if (dt >= vw->ramp[ch].ms)
        return vw->ramp[ch].to;
    return vw->ramp[ch].from
         + (vw->ramp[ch].to - vw->ramp[ch].from) * (float)dt / (float)vw->ramp[ch].ms;
}

void xbox_VWheelStep(struct xbox_vwheel *vw, uint64_t now_ms, uint64_t polls,
                     xbox_vwheel_torque_fn torque, void *ud)
{
    uint64_t clock = vw->clock_g == 1 ? polls : now_ms;
    float half = (float)vw->degrees * 0.5f;

    while (vw->next < vw->nsteps && vw->step[vw->next].at <= clock) {
        const struct xbox_vwheel_step *s = &vw->step[vw->next++];
        int ch;
        switch (s->kind) {
        case XBOX_VW_STEER: case XBOX_VW_THROTTLE: case XBOX_VW_BRAKE:
            ch = s->kind == XBOX_VW_STEER ? 0 : s->kind == XBOX_VW_THROTTLE ? 1 : 2;
            /* A ramp runs on wall time: from its own time on the ms
             * clock, from now on the poll clock, which has no ms. */
            vw->ramp[ch].from = ch ? vw->pedal[ch - 1] : vw->target;
            vw->ramp[ch].to = s->value;
            vw->ramp[ch].t0 = vw->clock_g == 1 ? now_ms : s->at;
            vw->ramp[ch].ms = s->ramp_ms;
            break;
        case XBOX_VW_BUTTON:
            if (s->value != 0.0f)
                vw->buttons |= 1u << s->idx;
            else
                vw->buttons &= ~(1u << s->idx);
            break;
        case XBOX_VW_HAT:
            vw->hat[s->idx] = (uint8_t)s->value;
            break;
        case XBOX_VW_HANDS:
            /* Taking hold again, the hand starts from where the wheel is. */
            if (s->value != 0.0f && !vw->hands_on) {
                vw->target = vw->angle;
                vw->ramp[0].from = vw->ramp[0].to = vw->angle;
                vw->ramp[0].ms = 0;
                vw->ramp[0].t0 = now_ms;
            }
            vw->hands_on = s->value != 0.0f;
            break;
        case XBOX_VW_END:
            vw->ended = 1;
            break;
        }
    }
    vw->target = ramp_value(vw, 0, now_ms);
    vw->pedal[0] = ramp_value(vw, 1, now_ms);
    vw->pedal[1] = ramp_value(vw, 2, now_ms);
    if (!vw->last_ms) {
        vw->last_ms = now_ms ? now_ms : 1;
        if (vw->hands_on)
            vw->angle = vw->target;
        return;
    }
    /* 1 ms substeps: the hand and the physics stay stable at any frame
     * rate the caller steps at. */
    while (vw->last_ms < now_ms) {
        const float dt = 0.001f;
        if (vw->hands_on) {
            /* A stiff hand: within 20 ms of the target, so steps and ramps
             * land where the script writes them. */
            float prev = vw->angle;
            vw->angle += (vw->target - vw->angle) * (dt / 0.02f);
            vw->vel = (vw->angle - prev) / dt;
        } else {
            float w = vw->vel * PI_F / 180.0f;
            float tau = torque ? torque(ud, vw->angle, vw->vel) : 0.0f;
            float acc = (vw->torque * tau - vw->friction * w) / vw->inertia;
            w += acc * dt;
            vw->vel = w * 180.0f / PI_F;
            vw->angle += vw->vel * dt;
        }
        if (vw->angle > half) {
            vw->angle = half;
            if (vw->vel > 0.0f) vw->vel = 0.0f;
        } else if (vw->angle < -half) {
            vw->angle = -half;
            if (vw->vel < 0.0f) vw->vel = 0.0f;
        }
        vw->last_ms++;
    }
}

int16_t xbox_VWheelAxis(const struct xbox_vwheel *vw, int axis)
{
    if (axis == 0) {
        /* The DFGT reports 14 bits; SDL scales them to 16. */
        float u = vw->angle / ((float)vw->degrees * 0.5f);
        long q = lroundf((u > 1.0f ? 1.0f : u < -1.0f ? -1.0f : u) * 8191.0f);
        long v = q * 4;
        return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    if (axis == 1 || axis == 2) {
        /* Separate pedals in native mode rest at +32767, pressed toward
         * -32768. */
        long v = lroundf(32767.0f - vw->pedal[axis - 1] * 65535.0f);
        return (int16_t)(v < -32768 ? -32768 : v);
    }
    return axis == 3 ? 32767 : 0;
}
