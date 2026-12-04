/*
 * pad_movie.c -- recorded pad input, keyed by frame, with checkpoints.
 * See pad_movie.h for the file format.
 */
#include "pad_movie.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct { const char *name; uint8_t bit; } k_digital[] = {
    {"up", 0x01}, {"down", 0x02}, {"left", 0x04}, {"right", 0x08},
    {"start", 0x10}, {"back", 0x20}, {"lthumb", 0x40}, {"rthumb", 0x80},
};
static const char *const k_analog[8] = {
    "a", "b", "x", "y", "black", "white", "lt", "rt",
};
static const char *const k_axis[4] = { "lx", "ly", "rx", "ry" };

static void set_err(char *err, size_t n, int line, const char *fmt, ...)
{
    va_list ap;
    int k;
    if (!err || !n)
        return;
    k = snprintf(err, n, "line %d: ", line);
    if (k < 0 || (size_t)k >= n)
        return;
    va_start(ap, fmt);
    vsnprintf(err + k, n - (size_t)k, fmt, ap);
    va_end(ap);
}

static int word_is(const char *w, size_t n, const char *name)
{
    size_t i;
    if (strlen(name) != n)
        return 0;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)w[i]) != name[i])
            return 0;
    return 1;
}

/* One token of an input line into `in`. 0 if it is not one. */
static int parse_token(const char *w, size_t n, PadMovieInput *in)
{
    size_t key = n, i;
    long v = -1;
    const char *eq = memchr(w, '=', n);

    if (eq) {
        char num[16], *end;
        size_t vn = n - (size_t)(eq - w) - 1;
        key = (size_t)(eq - w);
        if (vn == 0 || vn >= sizeof num)
            return 0;
        memcpy(num, eq + 1, vn);
        num[vn] = 0;
        v = strtol(num, &end, 0);
        if (*end)
            return 0;
    }
    for (i = 0; i < 4; i++)
        if (word_is(w, key, k_axis[i])) {
            if (!eq || v < -32768 || v > 32767)
                return 0;
            in->axis[i] = (int16_t)v;
            return 1;
        }
    for (i = 0; i < 8; i++)
        if (word_is(w, key, k_analog[i])) {
            if (eq && (v < 0 || v > 255))
                return 0;
            in->analog[i] = (uint8_t)(eq ? v : 255);
            return 1;
        }
    if (eq)
        return 0;
    for (i = 0; i < sizeof k_digital / sizeof k_digital[0]; i++)
        if (word_is(w, key, k_digital[i].name)) {
            in->digital |= k_digital[i].bit;
            return 1;
        }
    return 0;
}

static int push(PadMovie *m, const PadMovieEvent *e)
{
    if (m->n == m->cap) {
        int cap = m->cap ? m->cap * 2 : 256;
        PadMovieEvent *p = (PadMovieEvent *)realloc(m->ev, (size_t)cap * sizeof *p);
        if (!p)
            return 0;
        m->ev = p;
        m->cap = cap;
    }
    m->ev[m->n++] = *e;
    return 1;
}

int pad_movie_parse(PadMovie *m, const char *text, char *err, size_t errlen)
{
    const char *p = text;
    int line = 0;

    memset(m, 0, sizeof *m);
    if (err && errlen)
        err[0] = 0;
    while (*p) {
        const char *eol = p + strcspn(p, "\n");
        const char *q = p, *hash;
        PadMovieEvent e;
        char *end;
        size_t n;

        line++;
        hash = memchr(p, '#', (size_t)(eol - p));
        if (hash)
            eol = hash;             /* a comment runs to the end of the line */
        while (q < eol && isspace((unsigned char)*q))
            q++;
        if (q == eol)
            goto next;

        memset(&e, 0, sizeof e);
        if (!isdigit((unsigned char)*q)) {
            set_err(err, errlen, line, "expected a frame number");
            goto fail;
        }
        e.frame = (uint32_t)strtoul(q, &end, 10);
        q = end;
        while (q < eol && isspace((unsigned char)*q))
            q++;
        n = 0;
        while (q + n < eol && !isspace((unsigned char)q[n]))
            n++;
        if (n == 0) {
            set_err(err, errlen, line, "nothing after the frame number");
            goto fail;
        }

        if (word_is(q, n, "wait") || word_is(q, n, "mark")) {
            size_t k = 0;
            e.kind = (uint8_t)(word_is(q, n, "wait") ? PAD_MOVIE_WAIT
                                                     : PAD_MOVIE_MARK);
            q += n;
            while (q < eol && isspace((unsigned char)*q))
                q++;
            while (q + k < eol && !isspace((unsigned char)q[k]))
                k++;
            if (k == 0 || k >= PAD_MOVIE_NAME) {
                set_err(err, errlen, line, "%s needs a name (up to %d chars)",
                        e.kind == PAD_MOVIE_WAIT ? "wait" : "mark",
                        PAD_MOVIE_NAME - 1);
                goto fail;
            }
            memcpy(e.name, q, k);
            q += k;
        } else if (word_is(q, n, "end")) {
            e.kind = PAD_MOVIE_END;
            q += n;
        } else if ((q[0] == 'p' || q[0] == 'P') && n == 2
                   && q[1] >= '1' && q[1] <= '4') {
            e.kind = PAD_MOVIE_INPUT;
            e.pad = (uint8_t)(q[1] - '1');
            q += n;
            for (;;) {
                while (q < eol && isspace((unsigned char)*q))
                    q++;
                if (q == eol)
                    break;
                n = 0;
                while (q + n < eol && !isspace((unsigned char)q[n]))
                    n++;
                if (!(n == 1 && q[0] == '-')
                    && !parse_token(q, n, &e.in)) {
                    set_err(err, errlen, line, "unknown input \"%.*s\"",
                            (int)n, q);
                    goto fail;
                }
                q += n;
            }
        } else {
            set_err(err, errlen, line, "unknown line \"%.*s\"", (int)n, q);
            goto fail;
        }
        while (q < eol && isspace((unsigned char)*q))
            q++;
        if (q != eol) {
            set_err(err, errlen, line, "extra text \"%.*s\"",
                    (int)(eol - q), q);
            goto fail;
        }
        if (!push(m, &e)) {
            set_err(err, errlen, line, "out of memory");
            goto fail;
        }
    next:
        p = eol + strcspn(eol, "\n");
        if (*p == '\n')
            p++;
    }
    return m->n;

fail:
    pad_movie_free(m);
    return -1;
}

void pad_movie_free(PadMovie *m)
{
    free(m->ev);
    memset(m, 0, sizeof *m);
}

int pad_movie_step(PadMovie *m, uint32_t frame, const PadMovieHooks *h)
{
    if (m->state == PAD_MOVIE_DONE)
        return m->state;
    if (!m->started) {
        m->started = 1;
        m->base = frame;
        m->state = PAD_MOVIE_PLAYING;
    }
    m->last_frame = frame;

    while (m->idx < m->n) {
        const PadMovieEvent *e = &m->ev[m->idx];
        uint32_t rel = frame - m->base;

        if (rel < e->frame)
            break;
        if (e->kind == PAD_MOVIE_INPUT) {
            /* One state per frame per pad: a press and its release in the
             * same recorded frame would otherwise cancel out. */
            if (m->applied[e->pad] && m->applied[e->pad] - 1 >= rel)
                break;
            m->cur[e->pad] = e->in;
            m->applied[e->pad] = rel + 1;
        } else if (e->kind == PAD_MOVIE_WAIT) {
            int i;
            if (!m->announced) {
                m->announced = 1;
                if (h && h->event)
                    h->event(PAD_MOVIE_WAIT, e->name, frame, rel, h->user);
            }
            if (h && h->sync && !h->sync(e->name, h->user)) {
                m->state = PAD_MOVIE_WAITING;
                return m->state;
            }
            /* Met: the next segment counts from this frame. */
            m->announced = 0;
            m->base = frame;
            for (i = 0; i < PAD_MOVIE_PADS; i++)
                m->applied[i] = 0;
            m->state = PAD_MOVIE_PLAYING;
        } else if (e->kind == PAD_MOVIE_MARK) {
            if (h && h->event)
                h->event(PAD_MOVIE_MARK, e->name, frame, rel, h->user);
        } else {
            m->idx = m->n;
            goto done;
        }
        m->idx++;
    }
    /* Out of lines with no "end": the last state still gets its frame. */
    if (m->idx >= m->n && m->n > 0
        && m->ev[m->n - 1].kind == PAD_MOVIE_INPUT
        && m->applied[m->ev[m->n - 1].pad] == frame - m->base + 1)
        return m->state;
done:
    if (m->idx >= m->n) {
        memset(m->cur, 0, sizeof m->cur);
        m->state = PAD_MOVIE_DONE;
        if (h && h->event)
            h->event(PAD_MOVIE_END, "", frame, frame - m->base, h->user);
    }
    return m->state;
}

void pad_movie_input(const PadMovie *m, int pad, PadMovieInput *out)
{
    if (pad < 0 || pad >= PAD_MOVIE_PADS || m->state != PAD_MOVIE_PLAYING)
        memset(out, 0, sizeof *out);
    else
        *out = m->cur[pad];
}

int pad_movie_input_equal(const PadMovieInput *a, const PadMovieInput *b)
{
    return a->digital == b->digital
        && memcmp(a->analog, b->analog, sizeof a->analog) == 0
        && memcmp(a->axis, b->axis, sizeof a->axis) == 0;
}

int pad_movie_format_input(char *buf, size_t n, uint32_t frame, int pad,
                           const PadMovieInput *in)
{
    size_t len = 0, i;
    int any = 0;
#define PUT(...) do { int k_ = snprintf(buf + len, n > len ? n - len : 0, \
                       __VA_ARGS__); if (k_ > 0) len += (size_t)k_; } while (0)
    if (!n)
        return 0;
    buf[0] = 0;
    PUT("%lu p%d", (unsigned long)frame, pad + 1);
    for (i = 0; i < sizeof k_digital / sizeof k_digital[0]; i++)
        if (in->digital & k_digital[i].bit) {
            PUT(" %s", k_digital[i].name);
            any = 1;
        }
    for (i = 0; i < 8; i++) {
        if (in->analog[i] == 255)
            PUT(" %s", k_analog[i]);
        else if (in->analog[i])
            PUT(" %s=%u", k_analog[i], (unsigned)in->analog[i]);
        any |= in->analog[i] != 0;
    }
    for (i = 0; i < 4; i++)
        if (in->axis[i]) {
            PUT(" %s=%d", k_axis[i], (int)in->axis[i]);
            any = 1;
        }
    if (!any)
        PUT(" -");
#undef PUT
    if (len >= n)
        len = n - 1;
    return (int)len;
}

static void rec_start(PadMovieRec *r, uint32_t frame)
{
    if (r->started)
        return;
    r->started = 1;
    r->base = frame;
    if (r->write)
        r->write("# xboxrecomp pad movie 1\n", r->user);
}

void pad_movie_rec_input(PadMovieRec *r, uint32_t frame, int pad,
                         const PadMovieInput *in)
{
    char line[256];
    int k;

    if (pad < 0 || pad >= PAD_MOVIE_PADS)
        return;
    rec_start(r, frame);
    if (r->have[pad] && pad_movie_input_equal(&r->last[pad], in))
        return;
    r->have[pad] = 1;
    r->last[pad] = *in;
    k = pad_movie_format_input(line, sizeof line - 1, frame - r->base, pad, in);
    line[k] = '\n';
    line[k + 1] = 0;
    if (r->write)
        r->write(line, r->user);
}

void pad_movie_rec_directive(PadMovieRec *r, uint32_t frame, int kind,
                             const char *name)
{
    char line[128];

    rec_start(r, frame);
    snprintf(line, sizeof line, "%lu %s%s%.*s\n",
             (unsigned long)(frame - r->base),
             kind == PAD_MOVIE_WAIT ? "wait" : kind == PAD_MOVIE_MARK ? "mark"
                                                                      : "end",
             kind == PAD_MOVIE_END ? "" : " ",
             PAD_MOVIE_NAME - 1, kind == PAD_MOVIE_END ? "" : name);
    if (r->write)
        r->write(line, r->user);
    if (kind == PAD_MOVIE_WAIT) {
        /* The replay holds every pad neutral through the wait and then
         * resumes the held states; restate them so a reader of the file
         * (and an edit that moves the wait) does not have to look back. */
        int i;
        r->base = frame;
        for (i = 0; i < PAD_MOVIE_PADS; i++)
            if (r->have[i]) {
                PadMovieInput held = r->last[i];
                r->have[i] = 0;
                pad_movie_rec_input(r, frame, i, &held);
            }
    }
}
