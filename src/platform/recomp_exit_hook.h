/*
 * recomp_exit_hook.h - work that must run when a window ends the process.
 *
 * The Win32 windows end the run with ExitProcess, which skips atexit. The
 * kernel's exit-time reports (the missing-file summary) register here, and
 * each window calls recomp_exit_hook_run before ExitProcess. It lives in the
 * platform layer because the D3D library is linked without the kernel in
 * its standalone tests, so it cannot call the kernel by name.
 */
#ifndef RECOMP_EXIT_HOOK_H
#define RECOMP_EXIT_HOOK_H

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*recomp_exit_hook_fn)(const char *why);

/* One hook; a second call replaces the first. Any thread. */
void recomp_exit_hook_set(recomp_exit_hook_fn fn);

/* More hooks that run after it, for state outside the process that the OS
 * may not undo on a Wine exit (the mouse's cursor clip). Up to sixteen; adding
 * one twice keeps one. Returns 0 when the table is full. Any thread. */
int recomp_exit_hook_add(recomp_exit_hook_fn fn);

/* Calls the begin hooks (below, once), the hook, if one is set, then the
 * added ones, with why ("window"). Once per process: a later call (a
 * relaunch's shutdown and the window's close both reaching here) returns
 * after the begin stage's wait. */
void recomp_exit_hook_run(const char *why);
#ifdef RECOMP_EXIT_HOOK_TEST_SEAM
/* Tests only (built with RECOMP_EXIT_HOOK_TEST_SEAM): lets
 * recomp_exit_hook_run run its hooks again. */
void recomp_exit_hook_rearm(void);
#endif
/* Hooks that must act while the run is still whole: a window calls
 * recomp_exit_begin as soon as it sees its close, before it stops
 * presenting (a stalled present changes what the guest sees, which a
 * netplay session's partner would take for a desync). Up to four; they
 * run once per process, from recomp_exit_begin or else first thing in
 * recomp_exit_hook_run. Any thread. */
int  recomp_exit_begin_add(recomp_exit_hook_fn fn);
void recomp_exit_begin(const char *why);

/* A quit asked for by code that is not the window's (RECOMP_DEBUG=pad_quit,
 * on a game's pad thread): the window sets a poster while its loop runs,
 * which posts its own close (SDL_EVENT_QUIT, WM_CLOSE) so the run ends on
 * the window's thread as its close button ends it. The poster returns
 * nonzero when the close was posted. NULL takes it away. Any thread. */
typedef int (*recomp_quit_fn)(const char *why);
void recomp_quit_set(recomp_quit_fn fn);

/* Posts the quit through the window's poster: 1 when one took it, 0 when
 * there is no window (a headless run) or the post failed, and the caller
 * ends the run itself. */
int recomp_quit_post(const char *why);

/* Work a window runs on the guest's thread before the title's main: the
 * enhancements layer's launch page (enhance_prelaunch.h), which the
 * window shows over a frame the guest has not drawn yet. Lives here for
 * the same reason as the exit hook: the video library does not link the
 * enhancements layer. unsupported is NULL when the window can show the
 * overlay before the game's first frame, else why not, and the hook only
 * says so. NULL takes it away. Any thread. */
typedef void (*recomp_prelaunch_fn)(const char *unsupported);
void recomp_prelaunch_set(recomp_prelaunch_fn fn);

/* Calls the hook, if one is set, and returns once it has. */
void recomp_prelaunch_run(const char *unsupported);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_EXIT_HOOK_H */
