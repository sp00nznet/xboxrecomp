/**
 * recomp_env.h - per-game runtime switches from a file (recomp.env)
 *
 * Every RECOMP_* switch is an environment variable. A game repo keeps the
 * ones its title needs in recomp.env, one KEY=VALUE per line, and the exe
 * applies them at start, so nobody has to set them in the shell by hand.
 * See docs/runtime/environment-variables.md for the full list.
 */
#ifndef RECOMP_ENV_H
#define RECOMP_ENV_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Apply KEY=VALUE lines from a switch file to this process's environment.
 * Call it first thing in main, before any other runtime call.
 *
 * path: the file to read. NULL means RECOMP_ENV_FILE if set, otherwise
 *       recomp.env beside the .exe.
 *
 * Blank lines and lines starting with # are skipped. A variable already set
 * in the shell wins over the file, so one run can still override it.
 * An empty value is skipped. Each line applied is printed to stderr.
 *
 * Returns the number of variables applied, or -1 if there is no file.
 */
int recomp_env_load(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_ENV_H */
