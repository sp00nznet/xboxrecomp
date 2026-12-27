/*
 * recomp_exit_begin ctest: begin hooks run once, before the hook and the
 * added ones, whether a window called recomp_exit_begin first or the run
 * reached recomp_exit_hook_run directly; a full table says so. A second
 * caller of recomp_exit_begin waits for the first's hooks to finish, and
 * recomp_exit_hook_run runs its hooks once.
 */
#include "recomp_exit_hook.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int fails;
static char order[32];
static int n;

#define CHECK(c)                                                       \
    do {                                                               \
        if (!(c)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                   \
        }                                                              \
    } while (0)

static volatile int s_slow_in, s_slow_out;

static void nap(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* The first begin hook takes a while, as the netplay leave does. */
static void begin_a(const char *w)
{
    (void)w;
    s_slow_in = 1;
    nap(200);
    order[n++] = 'a';
    s_slow_out = 1;
}
static void begin_b(const char *w) { (void)w; order[n++] = 'b'; }
static void added(const char *w) { (void)w; order[n++] = 'x'; }
static void set_one(const char *w) { (void)w; order[n++] = 's'; }
static void spare(const char *w) { (void)w; }

static void *first_caller(void *arg)
{
    (void)arg;
    recomp_exit_begin("netplay relaunch");
    return NULL;
}

int main(void)
{
    CHECK(recomp_exit_begin_add(begin_a) == 1);
    CHECK(recomp_exit_begin_add(begin_a) == 1);     /* twice keeps one */
    CHECK(recomp_exit_begin_add(begin_b) == 1);
    CHECK(recomp_exit_begin_add(spare) == 1);
    CHECK(recomp_exit_begin_add(set_one) == 1);
    CHECK(recomp_exit_begin_add(added) == 0);       /* four, full */
    recomp_exit_hook_set(set_one);
    recomp_exit_hook_add(added);
    /* A relaunch's shutdown runs the begin stage on its own thread; the
     * window's close meanwhile waits for it rather than going ahead. */
    {
        pthread_t t;
        pthread_create(&t, NULL, first_caller, NULL);
        while (!s_slow_in)
            nap(1);
        recomp_exit_begin("window");
        CHECK(s_slow_out);
        pthread_join(t, NULL);
    }
    CHECK(!strcmp(order, "abs"));
    recomp_exit_begin("window");                    /* once */
    CHECK(!strcmp(order, "abs"));
    recomp_exit_hook_run("window");
    CHECK(!strcmp(order, "abssx"));
    recomp_exit_hook_run("window");                 /* once */
    CHECK(!strcmp(order, "abssx"));
    printf("recomp_exit_begin: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
