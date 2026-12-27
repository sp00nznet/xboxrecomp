/* gles_warm.c - the GLES backend's compile thread and warm list (see
 * gles_warm.h, gles-warmup design D1-D3). No GL here: the backend's
 * callbacks do the GL work on the worker. */
#include "gles_warm.h"
#include "../platform/host_thread.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- the queue ------------------------------------------------------------- */

enum { J_QUEUED, J_RUNNING, J_DONE, J_FAILED, J_TAKEN, J_CLAIMED };

/* The jobs of one settings signature come from the list (gles_warm_drop
 * clears them at a change), so the list's cap is enough; a full table stops
 * new submissions, with one line. */
#define JOB_MAX GLES_WARM_LIST_MAX

typedef struct {
    uint64_t h;            /* both texts */
    uint64_t hv, hf;       /* each text, for gles_warm_text_ok */
    char    *vs, *fs;
    int      state;
    int      ok;           /* the worker made it: both texts compile here */
    unsigned prog;
    void    *fence;
} Job;

/* The longest the backend waits for the worker (a pause, a take), as long
 * as the backend's own fence waits: past it the worker is taken as stuck. */
#ifndef GLES_WARM_WAIT_MS
#define GLES_WARM_WAIT_MS 5000
#endif

static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_work = PTHREAD_COND_INITIALIZER;   /* the worker's */
static pthread_cond_t  s_done = PTHREAD_COND_INITIALIZER;   /* a waiting take's */
static pthread_t       s_thread;
static int             s_started, s_stop, s_paused, s_dead;
static int             s_busy;    /* the worker is making a program, outside the lock */
static int             s_stuck;   /* a wait for it ran out: no more waits or jobs */
static int             s_last = -1;   /* the job the worker finished last */
static int             s_full_said;
static struct gles_warm_ops s_ops;
static Job            *s_jobs;
static int             s_njobs, s_next;   /* s_next: no queued job below it */
static struct gles_warm_stats s_st;

static uint64_t fnv64(uint64_t h, const char *s)
{
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 0x100000001b3ull;
    }
    return h;
}

static uint64_t text_hash(const char *s)
{
    return fnv64(0xcbf29ce484222325ull, s);
}

static uint64_t pair_hash(const char *vs, const char *fs)
{
    uint64_t h = fnv64(0xcbf29ce484222325ull, vs);
    h = (h ^ 0xFFu) * 0x100000001b3ull;   /* no text holds 0xFF: the split stays */
    return fnv64(h, fs);
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

/* An absolute CLOCK_REALTIME time ms from now, for pthread_cond_timedwait
 * (the clock every host's condition variables take by default). */
static void deadline(struct timespec *t, int ms)
{
    clock_gettime(CLOCK_REALTIME, t);
    t->tv_sec += ms / 1000;
    t->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t->tv_nsec >= 1000000000L) {
        t->tv_sec++;
        t->tv_nsec -= 1000000000L;
    }
}

static Job *find(uint64_t h, const char *vs, const char *fs)
{
    int i;
    for (i = 0; i < s_njobs; i++)
        if (s_jobs[i].h == h && !strcmp(s_jobs[i].vs, vs) && !strcmp(s_jobs[i].fs, fs))
            return &s_jobs[i];
    return NULL;
}

static void *worker(void *arg)
{
    (void)arg;
    xbox_HostThreadStart();   /* not its creator's CPUs (host_thread.h) */
    if (!s_ops.bind(s_ops.ctx)) {
        pthread_mutex_lock(&s_mu);
        s_dead = 1;
        pthread_cond_broadcast(&s_done);
        pthread_mutex_unlock(&s_mu);
        return NULL;
    }
    pthread_mutex_lock(&s_mu);
    for (;;) {
        Job *j = NULL;
        unsigned prog;
        void *fence = NULL;
        int cached = 0;
        double t0;
        while (!s_stop) {
            if (!s_paused)
                for (; s_next < s_njobs; s_next++)
                    if (s_jobs[s_next].state == J_QUEUED) {
                        j = &s_jobs[s_next];
                        break;
                    }
            if (j)
                break;
            pthread_cond_wait(&s_work, &s_mu);
        }
        if (s_stop)
            break;
        j->state = J_RUNNING;
        s_busy = 1;
        pthread_mutex_unlock(&s_mu);
        /* The texts stay put while the job runs: only stop frees them, and
         * it waits for this thread first. */
        t0 = now_ms();
        prog = s_ops.build(s_ops.ctx, j->vs, j->fs, &fence, &cached);
        pthread_mutex_lock(&s_mu);
        s_st.work_ms += now_ms() - t0;
        j->prog = prog;
        j->fence = fence;
        j->ok = prog != 0;
        j->state = prog ? J_DONE : J_FAILED;
        if (!prog)
            s_st.failed++;
        else if (cached)
            s_st.cached++;
        else
            s_st.built++;
        s_busy = 0;
        s_last = (int)(j - s_jobs);
        pthread_cond_broadcast(&s_done);
    }
    pthread_mutex_unlock(&s_mu);
    s_ops.unbind(s_ops.ctx);
    return NULL;
}

int gles_warm_start(const struct gles_warm_ops *ops)
{
    if (s_started)
        return 1;
    if (!s_jobs && !(s_jobs = (Job *)calloc(JOB_MAX, sizeof *s_jobs)))
        return 0;
    s_ops = *ops;
    s_stop = s_paused = s_dead = s_busy = s_stuck = s_full_said = 0;
    s_njobs = s_next = 0;
    s_last = -1;
    if (pthread_create(&s_thread, NULL, worker, NULL) != 0)
        return 0;
    s_started = 1;
    return 1;
}

void gles_warm_stop(void)
{
    int i;
    if (!s_started)
        return;
    pthread_mutex_lock(&s_mu);
    s_stop = 1;
    pthread_cond_broadcast(&s_work);
    pthread_mutex_unlock(&s_mu);
    pthread_join(s_thread, NULL);
    for (i = 0; i < s_njobs; i++) {
        free(s_jobs[i].vs);
        free(s_jobs[i].fs);
    }
    memset(s_jobs, 0, (size_t)s_njobs * sizeof *s_jobs);
    s_njobs = s_next = 0;
    s_last = -1;
    s_started = 0;
    s_st.pending = 0;
}

int gles_warm_running(void)
{
    int r;
    pthread_mutex_lock(&s_mu);
    r = s_started && !s_dead && !s_stop;
    pthread_mutex_unlock(&s_mu);
    return r;
}

int gles_warm_pause(int on)
{
    struct timespec t;
    int r = 1;
    pthread_mutex_lock(&s_mu);
    s_paused = on != 0;
    if (!s_paused) {
        pthread_cond_broadcast(&s_work);
    } else if (s_busy && !s_dead && !s_stuck) {
        /* The program being made is GL work too: it ends before the
         * backend releases its context (gles-backend D10). */
        deadline(&t, GLES_WARM_WAIT_MS);
        while (s_busy && !s_dead
               && pthread_cond_timedwait(&s_done, &s_mu, &t) != ETIMEDOUT)
            ;
        if (s_busy && !s_dead) {
            s_stuck = 1;
            r = 0;
        }
    }
    pthread_mutex_unlock(&s_mu);
    return r;
}

void *gles_warm_last_fence(void)
{
    void *f = NULL;
    pthread_mutex_lock(&s_mu);
    if (s_last >= 0 && s_last < s_njobs && s_jobs[s_last].state == J_DONE)
        f = s_jobs[s_last].fence;
    pthread_mutex_unlock(&s_mu);
    return f;
}

int gles_warm_drop(void (*free_prog)(void *arg, unsigned prog, void *fence), void *arg)
{
    struct timespec t;
    int i, r = 1;
    if (!s_started)
        return 1;
    pthread_mutex_lock(&s_mu);
    /* The worker holds a pointer into the table while it builds: wait for
     * that build to end before the table changes. */
    if (s_busy && !s_dead && !s_stuck) {
        deadline(&t, GLES_WARM_WAIT_MS);
        while (s_busy && !s_dead
               && pthread_cond_timedwait(&s_done, &s_mu, &t) != ETIMEDOUT)
            ;
        if (s_busy && !s_dead)
            s_stuck = 1;
    }
    if (s_busy) {
        pthread_mutex_unlock(&s_mu);
        return 0;
    }
    for (i = 0; i < s_njobs; i++) {
        Job *j = &s_jobs[i];
        if (j->state == J_DONE && free_prog)
            free_prog(arg, j->prog, j->fence);
        free(j->vs);
        free(j->fs);
    }
    memset(s_jobs, 0, (size_t)s_njobs * sizeof *s_jobs);
    s_njobs = s_next = 0;
    s_last = -1;
    s_full_said = 0;
    if (s_stuck)
        r = 0;
    pthread_mutex_unlock(&s_mu);
    return r;
}

int gles_warm_submit(const char *vs, const char *fs)
{
    uint64_t h;
    Job *j;
    char *a, *b;
    if (!s_started || !vs || !fs)
        return 0;
    h = pair_hash(vs, fs);
    pthread_mutex_lock(&s_mu);
    if (s_njobs == JOB_MAX && !s_full_said) {
        s_full_said = 1;
        fprintf(stderr, "[gles] warm-up: the queue is full (%d programs): the rest are made"
                " at their first draw\n", JOB_MAX);
    }
    if (s_dead || s_stop || s_stuck || s_njobs == JOB_MAX || find(h, vs, fs)) {
        pthread_mutex_unlock(&s_mu);
        return 0;
    }
    pthread_mutex_unlock(&s_mu);
    a = strdup(vs);
    b = strdup(fs);
    if (!a || !b) {
        free(a);
        free(b);
        return 0;
    }
    pthread_mutex_lock(&s_mu);
    /* Only this thread submits, so nothing came in between. */
    j = &s_jobs[s_njobs];
    memset(j, 0, sizeof *j);
    j->h = h;
    j->hv = text_hash(a);
    j->hf = text_hash(b);
    j->vs = a;
    j->fs = b;
    j->state = J_QUEUED;
    s_njobs++;
    s_st.submitted++;
    pthread_cond_signal(&s_work);
    pthread_mutex_unlock(&s_mu);
    return 1;
}

int gles_warm_take(const char *vs, const char *fs, unsigned *prog, void **fence,
                   double *wait_ms)
{
    uint64_t h;
    Job *j;
    int r = GLES_WARM_NONE;
    *prog = 0;
    *fence = NULL;
    if (wait_ms)
        *wait_ms = 0.0;
    if (!s_started)
        return GLES_WARM_NONE;
    h = pair_hash(vs, fs);
    pthread_mutex_lock(&s_mu);
    j = find(h, vs, fs);
    if (!j) {
        pthread_mutex_unlock(&s_mu);
        return GLES_WARM_NONE;
    }
    if (j->state == J_QUEUED) {
        /* Not started: the caller makes it now, no sooner from here. */
        j->state = J_CLAIMED;
        s_st.claimed++;
    } else if (j->state == J_RUNNING) {
        /* Bounded as the backend's fence waits are: a build that never
         * ends (a hung driver) leaves the caller to make it here. */
        struct timespec t;
        double t0 = now_ms(), w;
        deadline(&t, GLES_WARM_WAIT_MS);
        while (j->state == J_RUNNING && !s_dead && !s_stuck
               && pthread_cond_timedwait(&s_done, &s_mu, &t) != ETIMEDOUT)
            ;
        if (j->state == J_RUNNING && !s_dead) {
            s_stuck = 1;
            r = GLES_WARM_STUCK;
        }
        w = now_ms() - t0;
        s_st.wait_ms += w;
        if (wait_ms)
            *wait_ms = w;
        if (j->state == J_DONE)
            s_st.waited++;
    }
    if (j->state == J_DONE) {
        j->state = J_TAKEN;
        *prog = j->prog;
        *fence = j->fence;
        j->fence = NULL;
        s_st.taken++;
        r = GLES_WARM_READY;
    }
    pthread_mutex_unlock(&s_mu);
    return r;
}

int gles_warm_text_ok(const char *src)
{
    uint64_t h;
    int i, r = 0;
    if (!s_started || !src)
        return 0;
    h = text_hash(src);
    pthread_mutex_lock(&s_mu);
    for (i = 0; i < s_njobs && !r; i++) {
        const Job *j = &s_jobs[i];
        if (!j->ok)
            continue;
        r = (j->hv == h && !strcmp(j->vs, src)) || (j->hf == h && !strcmp(j->fs, src));
    }
    pthread_mutex_unlock(&s_mu);
    return r;
}

void gles_warm_stats_get(struct gles_warm_stats *s)
{
    int i;
    pthread_mutex_lock(&s_mu);
    *s = s_st;
    s->pending = 0;
    for (i = s_next; i < s_njobs; i++)
        s->pending += s_jobs[i].state == J_QUEUED;
    pthread_mutex_unlock(&s_mu);
}

/* ---- the warm list --------------------------------------------------------- *
 *
 * A text file, so a player or a bug report can read it:
 *   # xboxrecomp gles warm list v2 <format>
 *   p <vertex identity> <fragment identity>
 * The identities are the backend's (gles-warmup D3); here they are only
 * words of [0-9a-z]. <format> is the backend's word for how it writes
 * them (the key size, its identity version): a file of another format is
 * replaced whole, as one of another version is. */

static char    s_lheader[128];
static char    s_lpath[1024];
static char  **s_lv, **s_lf;
static uint64_t *s_lh;
static int     s_ln;
static int     s_lrewrite;   /* not this format, or lines dropped: rewrite it whole */
static int     s_lfresh;     /* no file yet: the header goes first */

static int word_ok(const char *s, size_t n)
{
    size_t i;
    if (!n || n >= GLES_WARM_DESC_MAX)
        return 0;
    for (i = 0; i < n; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'z')))
            return 0;
    return 1;
}

static int list_find(uint64_t h, const char *vs, const char *fs)
{
    int i;
    for (i = 0; i < s_ln; i++)
        if (s_lh[i] == h && !strcmp(s_lv[i], vs) && !strcmp(s_lf[i], fs))
            return i;
    return -1;
}

static int list_add(const char *vs, size_t vn, const char *fs, size_t fn)
{
    char *a, *b;
    uint64_t h;
    if (s_ln == GLES_WARM_LIST_MAX)
        return 0;
    if (!s_lv) {
        s_lv = (char **)calloc(GLES_WARM_LIST_MAX, sizeof *s_lv);
        s_lf = (char **)calloc(GLES_WARM_LIST_MAX, sizeof *s_lf);
        s_lh = (uint64_t *)calloc(GLES_WARM_LIST_MAX, sizeof *s_lh);
        if (!s_lv || !s_lf || !s_lh)
            return 0;
    }
    a = (char *)malloc(vn + 1);
    b = (char *)malloc(fn + 1);
    if (!a || !b) {
        free(a);
        free(b);
        return 0;
    }
    memcpy(a, vs, vn);
    a[vn] = 0;
    memcpy(b, fs, fn);
    b[fn] = 0;
    h = pair_hash(a, b);
    if (list_find(h, a, b) >= 0) {
        free(a);
        free(b);
        return 0;
    }
    s_lv[s_ln] = a;
    s_lf[s_ln] = b;
    s_lh[s_ln++] = h;
    return 1;
}

void gles_warm_list_close(void)
{
    int i;
    for (i = 0; i < s_ln; i++) {
        free(s_lv[i]);
        free(s_lf[i]);
    }
    s_ln = 0;
    s_lpath[0] = 0;
    s_lheader[0] = 0;
    s_lrewrite = s_lfresh = 0;
}

int gles_warm_list_open(const char *path, const char *format)
{
    FILE *f;
    char *line;
    size_t cap = 2 * GLES_WARM_DESC_MAX + 16;
    int first = 1;

    gles_warm_list_close();
    if (!path || !*path || strlen(path) >= sizeof s_lpath || !format || strchr(format, '\n')
        || strlen(format) > 64)
        return 0;
    memcpy(s_lpath, path, strlen(path) + 1);
    snprintf(s_lheader, sizeof s_lheader, "# xboxrecomp gles warm list v2 %s\n", format);
    f = fopen(path, "rb");
    if (!f) {
        s_lfresh = 1;
        return 0;
    }
    if (!(line = (char *)malloc(cap))) {
        fclose(f);
        return 0;
    }
    while (fgets(line, (int)cap, f)) {
        size_t n = strlen(line);
        char *v, *sp;
        if (n && line[n - 1] != '\n' && feof(f)) {
            /* No newline at the end: a write cut short (a crash). Not read,
             * and the next new line rewrites the file, so it does not run
             * into this one. */
            s_lrewrite = 1;
            break;
        }
        if (n && line[n - 1] != '\n') {
            /* Longer than any identity: skip the rest of it. */
            int c;
            while ((c = fgetc(f)) != EOF && c != '\n')
                ;
            s_lrewrite = 1;
            if (first)
                break;   /* no header of ours: start over */
            continue;
        }
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = 0;
        if (first) {
            first = 0;
            size_t hn = strlen(s_lheader) - 1;
            if (n != hn || strncmp(line, s_lheader, hn)) {
                s_lrewrite = 1;   /* not ours, or another version: start over */
                break;
            }
            continue;
        }
        /* A line that does not read, or a duplicate, goes at the next
         * rewrite. */
        if (n < 5 || line[0] != 'p' || line[1] != ' ') {
            s_lrewrite = 1;
            continue;
        }
        v = line + 2;
        if (!(sp = strchr(v, ' ')) || strchr(sp + 1, ' ')
            || !word_ok(v, (size_t)(sp - v)) || !word_ok(sp + 1, strlen(sp + 1))
            || !list_add(v, (size_t)(sp - v), sp + 1, strlen(sp + 1)))
            s_lrewrite = 1;
    }
    if (first)
        s_lfresh = 1;   /* an empty file */
    free(line);
    fclose(f);
    return s_ln;
}

int gles_warm_list_count(void)
{
    return s_ln;
}

int gles_warm_list_get(int i, const char **vs, const char **fs)
{
    if (i < 0 || i >= s_ln)
        return 0;
    *vs = s_lv[i];
    *fs = s_lf[i];
    return 1;
}

void gles_warm_list_drop(int i)
{
    if (i < 0 || i >= s_ln)
        return;
    free(s_lv[i]);
    free(s_lf[i]);
    memmove(&s_lv[i], &s_lv[i + 1], (size_t)(s_ln - i - 1) * sizeof *s_lv);
    memmove(&s_lf[i], &s_lf[i + 1], (size_t)(s_ln - i - 1) * sizeof *s_lf);
    memmove(&s_lh[i], &s_lh[i + 1], (size_t)(s_ln - i - 1) * sizeof *s_lh);
    s_ln--;
    s_lrewrite = 1;
}

int gles_warm_list_note(const char *vs, const char *fs)
{
    FILE *f;
    int i, ok;
    if (!s_lpath[0] || !vs || !fs || !word_ok(vs, strlen(vs)) || !word_ok(fs, strlen(fs)))
        return 0;
    if (!list_add(vs, strlen(vs), fs, strlen(fs)))
        return 0;
    if (s_lrewrite) {
        /* Through a temporary and a rename, as shader_cache's stores: a
         * reader never sees half a list. */
        char tmp[1100];
        snprintf(tmp, sizeof tmp, "%s.tmp", s_lpath);
        if (!(f = fopen(tmp, "wb")))
            return 0;
        ok = fputs(s_lheader, f) >= 0;
        for (i = 0; i < s_ln && ok; i++)
            ok = fprintf(f, "p %s %s\n", s_lv[i], s_lf[i]) > 0;
        ok = (fclose(f) == 0) && ok;
        if (!ok || rename(tmp, s_lpath) != 0) {
            remove(tmp);
            return 0;
        }
        s_lrewrite = s_lfresh = 0;
        return 1;
    }
    if (!(f = fopen(s_lpath, "ab")))
        return 0;
    ok = !s_lfresh || fputs(s_lheader, f) >= 0;
    ok = ok && fprintf(f, "p %s %s\n", vs, fs) > 0;
    ok = (fclose(f) == 0) && ok;
    if (ok)
        s_lfresh = 0;
    return ok;
}
