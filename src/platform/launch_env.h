/*
 * launch_env.h - the launcher's KEY=value files, for hosts with no shell
 * launcher (iOS: src/platform/ios_host.m).
 *
 * The macOS app's launcher script exports Resources/launch.env.default, then
 * the player's config/launch.env, before the game reads its environment once
 * (recomp_env_init). A host that starts the game from its own main applies
 * the same files here first. Each key is set only when unset (setenv(k, v,
 * 0)), so the order of calls is the order of precedence: whatever set a key
 * first (the process environment, an Xcode scheme, devicectl, then the
 * earlier file) wins. Apply the player's file before the defaults.
 *
 * POSIX only. The files only set variables; every key is read through
 * recomp_env, LOG_KEEP included (a config row since the iOS entry).
 */
#ifndef LAUNCH_ENV_H
#define LAUNCH_ENV_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Apply one file: blank lines and lines starting with '#' are skipped, a
 * trailing CR is dropped, and every other line must be KEY=value with KEY
 * matching [A-Za-z_][A-Za-z0-9_]*; the value is the rest of the line, taken
 * as is (no quotes, no expansion), as the launcher's `export` takes it.
 * Returns the number of lines that named a key (set or already set), 0 for
 * a missing file, or -1 after applying the good lines when a line is not
 * KEY=value (err gets "<path>:<line>: not a KEY=value line") or is longer
 * than 4094 bytes (skipped whole; "... line longer than 4094 bytes"). */
int launch_env_apply(const char *path, char *err, size_t errn);

/* Delete the oldest <prefix>*<suffix> files in dir, by modification time,
 * so that at most keep - 1 remain: room for the log the run about to start
 * writes, as the launcher's `ls -1t | tail -n +keep` leaves (keep <= 1
 * deletes them all). Returns the number deleted, or -1 when dir cannot be read. */
int launch_env_keep_logs(const char *dir, const char *prefix, const char *suffix, int keep);

#ifdef __cplusplus
}
#endif

#endif /* LAUNCH_ENV_H */
