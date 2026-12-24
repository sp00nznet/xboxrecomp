/*
 * recomp_exit_hook.c - the hook a window runs before ExitProcess
 * (recomp_exit_hook.h).
 */
#include "recomp_exit_hook.h"

#include <stddef.h>
#include <stdio.h>
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <time.h>
#endif

/* Set by whichever thread notes the first miss, read by the window thread:
 * an aligned pointer store, so the reader sees the old or the new hook. */
static recomp_exit_hook_fn volatile s_hook;

void recomp_exit_hook_set(recomp_exit_hook_fn fn)
{
    s_hook = fn;
}

/* The kernel's summary, the present trace, the mouse's clip, the mods,
 * the [MEM] exit line, the profiler, the pad recorder and session, the
 * texture dump and the image writer's drain take one each: ten, most added
 * lazily, so the last ones in were the first left out of the eight there
 * were. 16 leaves room. A full table says so on stderr. */
#define MORE 16
static recomp_exit_hook_fn s_more[MORE];

int recomp_exit_hook_add(recomp_exit_hook_fn fn)
{
    for (int i = 0; i < MORE; i++) {
        recomp_exit_hook_fn cur = NULL;
        if (__atomic_compare_exchange_n(&s_more[i], &cur, fn, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)
            || cur == fn)
            return 1;
    }
    fprintf(stderr, "[EXIT] hook table full (%d); one exit hook left out\n", MORE);
    return 0;
}

#define BEGIN 4
static recomp_exit_hook_fn s_begin[BEGIN];
static int s_begun, s_begin_done, s_ran, s_ran_done;

/* How long a second caller of recomp_exit_begin (or of
 * recomp_exit_hook_run) waits for the first to finish: past the netplay
 * hook's own bound (10 s), so a window closing during a relaunch's
 * shutdown does not exit under it. */
#define BEGIN_WAIT_MS 15000

static void sleep_10ms(void)
{
#ifdef _WIN32
    Sleep(10);
#else
    struct timespec ts = { 0, 10 * 1000 * 1000 };
    nanosleep(&ts, NULL);
#endif
}

/* Bounded: a hook that never returns must not hold the window for good. */
static void wait_flag(int *flag)
{
    for (int t = 0; t < BEGIN_WAIT_MS / 10 && !__atomic_load_n(flag, __ATOMIC_ACQUIRE); t++)
        sleep_10ms();
}

int recomp_exit_begin_add(recomp_exit_hook_fn fn)
{
    for (int i = 0; i < BEGIN; i++) {
        recomp_exit_hook_fn cur = NULL;
        if (__atomic_compare_exchange_n(&s_begin[i], &cur, fn, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)
            || cur == fn)
            return 1;
    }
    fprintf(stderr, "[EXIT] begin hook table full (%d); one left out\n", BEGIN);
    return 0;
}

void recomp_exit_begin(const char *why)
{
    if (__atomic_exchange_n(&s_begun, 1, __ATOMIC_ACQ_REL)) {
        /* Another thread is running the hooks (a relaunch's shutdown while
         * the window closes): its exit must not overtake them. */
        wait_flag(&s_begin_done);
        return;
    }
    for (int i = 0; i < BEGIN; i++) {
        recomp_exit_hook_fn fn = __atomic_load_n(&s_begin[i], __ATOMIC_ACQUIRE);
        if (fn != NULL)
            fn(why);
    }
    __atomic_store_n(&s_begin_done, 1, __ATOMIC_RELEASE);
}

#ifdef RECOMP_EXIT_HOOK_TEST_SEAM
void recomp_exit_hook_rearm(void)
{
    __atomic_store_n(&s_ran_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_ran, 0, __ATOMIC_RELEASE);
}
#endif

void recomp_exit_hook_run(const char *why)
{
    recomp_exit_hook_fn fn;
    recomp_exit_begin(why);
    /* Once: the window's close and a relaunch's shutdown may both get
     * here, and a hook (a recorder's flush, a report) runs once; the
     * second waits for the first's hooks, then exits as it was going to. */
    if (__atomic_exchange_n(&s_ran, 1, __ATOMIC_ACQ_REL)) {
        wait_flag(&s_ran_done);
        return;
    }
    fn = s_hook;
    if (fn != NULL)
        fn(why);
    for (int i = 0; i < MORE; i++) {
        fn = __atomic_load_n(&s_more[i], __ATOMIC_ACQUIRE);
        if (fn != NULL)
            fn(why);
    }
    /* The ExitProcess or TerminateProcess that follows skips the CRT's own
     * flush, and the streams may be buffered (recomp_stdio.h): the hooks'
     * reports and the lines before them go out here. */
    fflush(stdout);
    fflush(stderr);
    __atomic_store_n(&s_ran_done, 1, __ATOMIC_RELEASE);
}

static recomp_quit_fn volatile s_quit;

void recomp_quit_set(recomp_quit_fn fn)
{
    __atomic_store_n(&s_quit, fn, __ATOMIC_RELEASE);
}

int recomp_quit_post(const char *why)
{
    recomp_quit_fn fn = __atomic_load_n(&s_quit, __ATOMIC_ACQUIRE);
    if (fn == NULL)
        return 0;
    return fn(why) ? 1 : 0;
}

static recomp_prelaunch_fn volatile s_prelaunch;

void recomp_prelaunch_set(recomp_prelaunch_fn fn)
{
    __atomic_store_n(&s_prelaunch, fn, __ATOMIC_RELEASE);
}

void recomp_prelaunch_run(const char *unsupported)
{
    recomp_prelaunch_fn fn = __atomic_load_n(&s_prelaunch, __ATOMIC_ACQUIRE);
    if (fn != NULL)
        fn(unsupported);
}
