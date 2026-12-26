/*
 * gles_warm_test - the GLES shader warm-up's GL-free half (src/d3d/gles_warm.c).
 *
 * The draw path may only ever get the program made from its own two texts,
 * and never waits for one it could make sooner itself: programs are made
 * in submission order, handed over once, a program being made is waited
 * for, a queued one is taken out of the queue and left to the caller (and
 * never made by the worker after that), a failed one is the caller's to
 * fail again, a paused worker starts nothing, a stop drops the queue and
 * the worker's context goes with the thread. And the warm list: a missing
 * file, appends with the header first, no duplicates, damaged lines and
 * identities skipped, another version's file replaced whole.
 */
#include "gles_warm.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        failures++;
}

static double now_ms_test(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

static void sleep_ms(int ms)
{
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

/* ---- the fake GL side ---- */

static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static char   s_order[64][16];   /* the vertex texts built, in order */
static int    s_nbuilt;
static int    s_bound, s_unbound, s_bind_ok = 1;
static volatile int s_gate;      /* a build of "slow" waits until set */
static unsigned s_next_prog = 100;

static int f_bind(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&s_mu);
    s_bound++;
    pthread_mutex_unlock(&s_mu);
    return s_bind_ok;
}

static void f_unbind(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&s_mu);
    s_unbound++;
    pthread_mutex_unlock(&s_mu);
}

static unsigned f_build(void *ctx, const char *vs, const char *fs, void **fence, int *cached)
{
    unsigned p;
    (void)ctx;
    if (!strncmp(vs, "slow", 4))
        while (!__atomic_load_n(&s_gate, __ATOMIC_ACQUIRE))
            sleep_ms(1);
    pthread_mutex_lock(&s_mu);
    if (s_nbuilt < 64)
        snprintf(s_order[s_nbuilt], sizeof s_order[0], "%s", vs);
    s_nbuilt++;
    p = s_next_prog++;
    pthread_mutex_unlock(&s_mu);
    *cached = !strncmp(fs, "cached", 6);
    if (!strcmp(fs, "bad"))
        return 0;
    *fence = (void *)(uintptr_t)(p + 1000);
    return p;
}

static int built(void)
{
    int n;
    pthread_mutex_lock(&s_mu);
    n = s_nbuilt;
    pthread_mutex_unlock(&s_mu);
    return n;
}

/* Waits (bounded) until the worker has built n programs in all. */
static int wait_built(int n)
{
    int i;
    for (i = 0; i < 2000 && built() < n; i++)
        sleep_ms(1);
    return built() >= n;
}

static unsigned s_freed[8];
static void    *s_freed_fence[8];
static int      s_nfreed;

static void f_free(void *arg, unsigned prog, void *fence)
{
    (void)arg;
    if (s_nfreed < 8) {
        s_freed[s_nfreed] = prog;
        s_freed_fence[s_nfreed] = fence;
    }
    s_nfreed++;
}

static const struct gles_warm_ops k_ops = { f_bind, f_unbind, f_build, NULL };

struct releaser { int ms; };
static void *release_later(void *arg)
{
    sleep_ms(((struct releaser *)arg)->ms);
    __atomic_store_n(&s_gate, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_queue(void)
{
    unsigned p;
    void *f;
    double w;
    struct gles_warm_stats st;

    printf("queue:\n");
    check(gles_warm_take("a", "x", &p, &f, &w) == GLES_WARM_NONE, "take before start: none");
    check(!gles_warm_submit("a", "x"), "submit before start: refused");
    check(gles_warm_start(&k_ops), "start");
    check(gles_warm_start(&k_ops), "a second start changes nothing");
    check(gles_warm_submit("a", "x") && gles_warm_submit("b", "x") && gles_warm_submit("c",
          "cached1"), "three programs queued");
    check(!gles_warm_submit("a", "x"), "the same two texts again: refused");
    check(gles_warm_submit("a", "y"), "the same vertex text, another fragment: queued");
    check(wait_built(4), "the worker made all four");
    check(!strcmp(s_order[0], "a") && !strcmp(s_order[1], "b") && !strcmp(s_order[2], "c"),
          "in submission order");
    check(gles_warm_take("b", "x", &p, &f, &w) == GLES_WARM_READY && p == 101
          && f == (void *)(uintptr_t)1101 && w == 0.0, "take b: its program and fence, no wait");
    check(gles_warm_take("b", "x", &p, &f, &w) == GLES_WARM_NONE && p == 0 && !f,
          "take b again: handed over once");
    check(gles_warm_take("a", "z", &p, &f, &w) == GLES_WARM_NONE, "unknown pair: none");
    check(gles_warm_text_ok("a") && gles_warm_text_ok("x") && gles_warm_text_ok("cached1"),
          "the texts it made are known good");
    check(!gles_warm_text_ok("z") && !gles_warm_text_ok("ax"), "others are not");
    gles_warm_stats_get(&st);
    check(st.submitted == 4 && st.built == 3 && st.cached == 1 && st.taken == 1
          && st.failed == 0 && st.pending == 0, "counts: 4 queued, 3 built, 1 cached, 1 taken");

    /* A failure: the caller fails it itself, and its texts are not good. */
    check(gles_warm_submit("f", "bad"), "a program whose build fails, queued");
    check(wait_built(5), "built (and failed)");
    check(gles_warm_take("f", "bad", &p, &f, &w) == GLES_WARM_NONE && !p, "take: none");
    check(!gles_warm_text_ok("f") && !gles_warm_text_ok("bad"), "its texts are not good");

    /* Paused: nothing starts; a queued program asked for is the caller's. */
    gles_warm_pause(1);
    check(gles_warm_submit("q", "x"), "queued while paused");
    sleep_ms(30);
    check(built() == 5, "paused: nothing built");
    check(gles_warm_take("q", "x", &p, &f, &w) == GLES_WARM_NONE, "take of a queued one: none");
    gles_warm_stats_get(&st);
    check(st.claimed == 1 && st.pending == 0, "counted as made by the caller");
    check(!gles_warm_submit("q", "x"), "and not queued again");
    gles_warm_pause(0);
    sleep_ms(30);
    check(built() == 5, "unpaused: the claimed one is never built");

    /* Being made: the take waits for it. */
    {
        pthread_t t;
        struct releaser r = { 60 };
        __atomic_store_n(&s_gate, 0, __ATOMIC_RELEASE);
        check(gles_warm_submit("slow", "x"), "a slow program queued");
        sleep_ms(20);   /* the worker is inside its build now */
        pthread_create(&t, NULL, release_later, &r);
        check(gles_warm_take("slow", "x", &p, &f, &w) == GLES_WARM_READY && p == 105,
              "take while it is made: waits, then its program");
        check(w >= 20.0, "the wait is measured");
        pthread_join(t, NULL);
        gles_warm_stats_get(&st);
        check(st.waited == 1 && st.wait_ms >= 20.0, "counted as waited for");
    }

    /* Stop: the queue goes, the context is released with the thread. */
    gles_warm_pause(1);
    check(gles_warm_submit("s1", "x") && gles_warm_submit("s2", "x"), "two queued, paused");
    gles_warm_stop();
    check(!gles_warm_running(), "stopped");
    check(s_bound == 1 && s_unbound == 1, "bound once, released once");
    check(built() == 6, "the queued two were never built");
    check(gles_warm_take("a", "y", &p, &f, &w) == GLES_WARM_NONE, "after stop: every take none");
    check(!gles_warm_text_ok("a"), "and no text is known");
    gles_warm_stop();   /* twice is safe */

    check(gles_warm_start(&k_ops) && gles_warm_running(), "start again");
    check(gles_warm_submit("s1", "x") && wait_built(7), "a new worker builds");

    /* A pause waits for the program being made (no GL work after it). */
    {
        pthread_t t;
        struct releaser r = { 80 };
        double t0;
        unsigned p0;
        __atomic_store_n(&s_gate, 0, __ATOMIC_RELEASE);
        check(gles_warm_last_fence() != NULL, "s1 made, not taken: its fence is the last");
        check(gles_warm_submit("slow2", "x"), "a slow program queued");
        sleep_ms(20);
        pthread_create(&t, NULL, release_later, &r);
        t0 = now_ms_test();
        check(gles_warm_pause(1) == 1, "pause while it is made: 1");
        check(now_ms_test() - t0 >= 40.0 && built() == 8, "returned only once it was made");
        pthread_join(t, NULL);
        p0 = s_next_prog - 1;
        check(gles_warm_last_fence() == (void *)(uintptr_t)(p0 + 1000),
              "the last fence is the slow program's");
        check(gles_warm_take("slow2", "x", &p, &f, &w) == GLES_WARM_READY && p == p0,
              "taken");
        check(gles_warm_last_fence() == NULL, "handed over: no last fence");
        gles_warm_pause(0);
    }
    /* A build that never ends: the pause gives up, the worker is stuck. */
    {
        double t0;
        __atomic_store_n(&s_gate, 0, __ATOMIC_RELEASE);
        check(gles_warm_submit("slow3", "x"), "a program that hangs, queued");
        sleep_ms(20);
        t0 = now_ms_test();
        check(gles_warm_pause(1) == 0, "pause: 0 after the time limit");
        check(now_ms_test() - t0 >= GLES_WARM_WAIT_MS - 20, "after the limit, not before");
        check(!gles_warm_submit("s9", "x"), "stuck: nothing more queued");
        __atomic_store_n(&s_gate, 1, __ATOMIC_RELEASE);
    }
    gles_warm_stop();
    check(gles_warm_start(&k_ops) && gles_warm_submit("s9", "x") && wait_built(10),
          "a restart clears it");

    /* A take of a build that never ends: it gives up, the worker is stuck. */
    {
        double t0;
        unsigned n0 = (unsigned)built();
        __atomic_store_n(&s_gate, 0, __ATOMIC_RELEASE);
        check(gles_warm_submit("slow4", "x"), "a program that hangs, queued");
        sleep_ms(20);
        t0 = now_ms_test();
        check(gles_warm_take("slow4", "x", &p, &f, &w) == GLES_WARM_STUCK && !p,
              "take: stuck after the time limit, no program");
        check(now_ms_test() - t0 >= GLES_WARM_WAIT_MS - 20 && w >= GLES_WARM_WAIT_MS - 20,
              "after the limit, measured");
        t0 = now_ms_test();
        check(gles_warm_take("slow4", "x", &p, &f, &w) != GLES_WARM_READY
              && now_ms_test() - t0 < 50.0, "a second take does not wait again");
        check(!gles_warm_submit("s10", "x"), "nothing more queued");
        __atomic_store_n(&s_gate, 1, __ATOMIC_RELEASE);
        gles_warm_stop();
        check(gles_warm_start(&k_ops) && gles_warm_submit("s9", "x")
              && wait_built((int)n0 + 2), "a restart clears it");
    }

    /* A settings change: made-but-unused programs freed, queued ones dropped. */
    {
        unsigned p9, pd;
        int n1 = built();
        check(gles_warm_submit("d1", "x") && wait_built(n1 + 1), "d1 made");
        pd = s_next_prog - 1;
        p9 = pd - 1;   /* s9's */
        check(gles_warm_take("d1", "x", &p, &f, &w) == GLES_WARM_READY && p == pd, "d1 taken");
        gles_warm_pause(1);
        check(gles_warm_submit("d2", "x"), "d2 queued, paused");
        s_nfreed = 0;
        check(gles_warm_drop(f_free, NULL) == 1, "drop: 1");
        check(s_nfreed == 1 && s_freed[0] == p9 && s_freed_fence[0] == (void *)(uintptr_t)(p9 + 1000),
              "only the made, untaken one (s9) freed, with its fence");
        check(gles_warm_take("s9", "x", &p, &f, &w) == GLES_WARM_NONE
              && gles_warm_take("d2", "x", &p, &f, &w) == GLES_WARM_NONE, "every job forgotten");
        check(!gles_warm_text_ok("s9") && gles_warm_last_fence() == NULL, "texts and fence too");
        gles_warm_pause(0);
        check(gles_warm_submit("d1", "x") && wait_built(n1 + 2), "the same texts queue again");
    }
    gles_warm_stop();

    /* No context: the worker stops, takes say none. */
    s_bind_ok = 0;
    check(gles_warm_start(&k_ops), "start with a context that will not bind");
    sleep_ms(30);
    check(!gles_warm_running(), "not running");
    check(!gles_warm_submit("n", "x"), "submit refused");
    gles_warm_stop();
    s_bind_ok = 1;
}

/* ---- the list ---- */

static char s_dir[256];
#define FMT "k39 i1"
#define HDR "# xboxrecomp gles warm list v2 k39 i1\n"

static int lines_in(const char *path)
{
    FILE *f = fopen(path, "rb");
    int n = 0, c;
    if (!f)
        return -1;
    while ((c = fgetc(f)) != EOF)
        n += c == '\n';
    fclose(f);
    return n;
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static void test_list(void)
{
    char path[512];
    const char *v, *f;
    FILE *fp;
    char head[64] = { 0 };
    int i;

    printf("list:\n");
    snprintf(path, sizeof path, "%s/warm.txt", s_dir);
    check(gles_warm_list_open(path, FMT) == 0 && gles_warm_list_count() == 0,
          "a missing file: an empty list");
    check(gles_warm_list_note("v00ff", "b0"), "a program noted");
    check(gles_warm_list_note("pass", "c0000000a"), "a second one");
    check(!gles_warm_list_note("v00ff", "b0"), "the first again: not appended");
    check(!gles_warm_list_note("v00 ff", "b0") && !gles_warm_list_note("V00", "b0")
          && !gles_warm_list_note("", "b0"), "identities with a space, capitals or empty: refused");
    check(lines_in(path) == 3, "the file: a header and two lines");
    if ((fp = fopen(path, "rb")) != NULL) {
        if (!fgets(head, sizeof head, fp))
            head[0] = 0;
        fclose(fp);
    }
    check(!strcmp(head, HDR), "the header first");

    check(gles_warm_list_open(path, FMT) == 2, "read back: two programs");
    check(gles_warm_list_get(0, &v, &f) && !strcmp(v, "v00ff") && !strcmp(f, "b0")
          && gles_warm_list_get(1, &v, &f) && !strcmp(v, "pass") && !strcmp(f, "c0000000a"),
          "in the order noted");
    check(!gles_warm_list_get(2, &v, &f), "nothing past the end");
    check(!gles_warm_list_note("pass", "c0000000a"), "a listed one: not appended");
    check(gles_warm_list_note("ov01", "ob1") && lines_in(path) == 4, "a new one appended");

    /* Damaged lines are skipped, the rest read. */
    {
        char *big = (char *)malloc(3 * GLES_WARM_DESC_MAX);
        char *text = (char *)malloc(4 * GLES_WARM_DESC_MAX);
        memset(big, 'a', 3 * GLES_WARM_DESC_MAX - 1);
        big[3 * GLES_WARM_DESC_MAX - 1] = 0;
        snprintf(text, 4 * GLES_WARM_DESC_MAX,
                 HDR
                 "p v01 b0\n"
                 "p v02\n"                    /* one identity */
                 "p v03 b0 b1\n"              /* three */
                 "q v04 b0\n"                 /* not a program line */
                 "p v0-5 b0\n"                /* a bad character */
                 "p %s b0\n"                  /* longer than any identity */
                 "p v06 b1\r\n"               /* CRLF */
                 "p v01 b0\n"                 /* a duplicate */
                 "p v07 b0",                  /* no final newline: a cut write */
                 big);
        write_file(path, text);
        free(big);
        free(text);
    }
    check(gles_warm_list_open(path, FMT) == 2, "damaged file: the two good, whole lines");
    check(gles_warm_list_get(0, &v, &f) && !strcmp(v, "v01")
          && gles_warm_list_get(1, &v, &f) && !strcmp(v, "v06") && !strcmp(f, "b1")
          && !gles_warm_list_get(2, &v, &f), "v01 and v06, not the cut v07");
    check(lines_in(path) == 9, "left alone until a program is noted");
    check(gles_warm_list_note("v08", "b0") && lines_in(path) == 4,
          "then rewritten: the header, the two good lines and the new one");
    check(gles_warm_list_open(path, FMT) == 3 && gles_warm_list_get(2, &v, &f)
          && !strcmp(v, "v08"), "which read back whole (v08 on its own line)");
    /* An identity the backend cannot read: off the list at the next write. */
    gles_warm_list_drop(0);
    check(gles_warm_list_count() == 2 && gles_warm_list_get(0, &v, &f) && !strcmp(v, "v06"),
          "dropped: the rest move down");
    check(gles_warm_list_note("v0a", "b0") && gles_warm_list_open(path, FMT) == 3
          && gles_warm_list_get(0, &v, &f) && !strcmp(v, "v06"), "and gone from the file");

    /* Another format of the same version: replaced whole. */
    write_file(path, "# xboxrecomp gles warm list v2 k40 i1\np v01 b0\n");
    check(gles_warm_list_open(path, FMT) == 0, "another format: nothing read");
    check(gles_warm_list_open(path, "k40 i1") == 1, "read by its own format");
    check(gles_warm_list_open(path, "bad\nformat") == 0 && !gles_warm_list_note("v1", "b0"),
          "a format with a newline: refused");

    /* Another version's file: replaced whole at the first new line. */
    write_file(path, "# xboxrecomp gles warm list v0\np v01 b0\n");
    check(gles_warm_list_open(path, FMT) == 0, "another version: nothing read");
    check(lines_in(path) == 2, "and left alone until a program is noted");
    check(gles_warm_list_note("v09", "b0"), "a program noted");
    check(lines_in(path) == 2 && gles_warm_list_open(path, FMT) == 1
          && gles_warm_list_get(0, &v, &f) && !strcmp(v, "v09"), "the file rewritten: header and it");

    /* Full: no more appends. */
    snprintf(path, sizeof path, "%s/full.txt", s_dir);
    gles_warm_list_open(path, FMT);
    for (i = 0; i < GLES_WARM_LIST_MAX; i++) {
        char id[16];
        snprintf(id, sizeof id, "v%x", (unsigned)i);
        if (!gles_warm_list_note(id, "b0"))
            break;
    }
    check(i == GLES_WARM_LIST_MAX && !gles_warm_list_note("vffffff", "b0"),
          "at the cap, a new program is not noted");
    gles_warm_list_close();
    check(!gles_warm_list_note("v1", "b0"), "closed: nothing noted");
}

int main(void)
{
    char cmd[300];
    snprintf(s_dir, sizeof s_dir, "%s/gles_warm_test.XXXXXX",
             getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(s_dir)) {
        perror("mkdtemp");
        return 1;
    }
    test_queue();
    test_list();
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", s_dir);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", s_dir);
    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
