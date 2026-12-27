/*
 * recomp_relaunch.h - start this game again, in place: the same
 * executable, arguments and working directory, with some environment
 * variables changed. The netplay page uses it to go into a session and,
 * when the session ends, back to normal play (openspec coop-p1-lockstep
 * D11), since a session starts only with the run.
 *
 *   POSIX (macOS, Linux): execv over this process, so the PID stays (Steam
 *   and gamescope keep tracking the game; a macOS .app keeps its bundle,
 *   which the executable's path inside Contents/MacOS names). Every file
 *   descriptor above stderr is closed on exec first.
 *   Windows (Wine and Proton too): CreateProcess with the same command
 *   line, then ExitProcess(0).
 *
 * before (or NULL) is the caller's shutdown (recomp_exit_hook_run): it
 * runs only once the executable and the arguments are resolved, right
 * before the exec (POSIX) or before the suspended new process resumes
 * (Windows). A failure found before it leaves the game as it was.
 */
#ifndef RECOMP_RELAUNCH_H
#define RECOMP_RELAUNCH_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* env: "NAME=value" sets, "NAME" unsets; NULL-terminated, or NULL. Does
 * not return on success. On failure, -1 with why (this process goes on;
 * the environment changes stay). An exec that fails after before ran is
 * the one failure that has shut the game down. */
int recomp_relaunch(const char *const *env, void (*before)(void), char *why, size_t n);

/* Windows starts the new game as a second process while this one shuts
 * down: the caller puts this token (this process's pid and start time)
 * in env, and the new game passes it to recomp_relaunch_wait_parent
 * before it takes a port or a file the old one held, which waits up to
 * ms for the old process to end. Elsewhere (exec keeps the pid) the token
 * is empty (returns 0) and the wait returns at once. */
int  recomp_relaunch_parent_token(char *out, size_t n);
void recomp_relaunch_wait_parent(const char *token, unsigned ms);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_RELAUNCH_H */
