/**
 * recomp_env.c - per-game runtime switches from a file (recomp.env)
 *
 * The runtime reads every RECOMP_* switch with getenv(). This file puts a
 * game's chosen switches into the environment before anything reads them,
 * so a game repo can commit the switches its title needs instead of every
 * player setting them by hand. Nothing here names a game or a switch: the
 * file is the game's, the loader is the same for every title.
 */
#if !defined(_WIN32) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L   /* readlink, setenv under -std=c11 */
#endif
#include "recomp_env.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <stdint.h>
#else
#include <unistd.h>
#endif

/* Folder of the running executable, with a trailing separator. */
static int exe_dir(char *out, size_t cap)
{
    size_t n = 0;
    char *slash;
#ifdef _WIN32
    DWORD got = GetModuleFileNameA(NULL, out, (DWORD)cap);
    if (got == 0 || got >= cap)
        return 0;
    n = got;
#elif defined(__APPLE__)
    uint32_t size = (uint32_t)cap;
    if (_NSGetExecutablePath(out, &size) != 0)
        return 0;
    n = strlen(out);
#else
    ssize_t got = readlink("/proc/self/exe", out, cap - 1);
    if (got <= 0)
        return 0;
    n = (size_t)got;
#endif
    out[n] = 0;
    slash = strrchr(out, '/');
#ifdef _WIN32
    {
        char *back = strrchr(out, '\\');
        if (!slash || (back && back > slash))
            slash = back;
    }
#endif
    if (!slash)
        return 0;
    slash[1] = 0;
    return 1;
}

static char *trim(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s))
        s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = 0;
    return s;
}

static int valid_key(const char *k)
{
    if (!*k)
        return 0;
    for (; *k; k++)
        if (!isalnum((unsigned char)*k) && *k != '_')
            return 0;
    return 1;
}

/* A value copied from the generated table without filling it in:
 * <va>, N, 1..8, 8|16. Applying it would quietly mean "off" or garbage. */
static int placeholder(const char *v)
{
    size_t n = strlen(v);
    if (n >= 2 && v[0] == '<' && v[n - 1] == '>')
        return 1;
    if (strcmp(v, "N") == 0 || strchr(v, '|'))
        return 1;
    if (isdigit((unsigned char)v[0]) && strstr(v, "..") && isdigit((unsigned char)v[n - 1]))
        return 1;
    return 0;
}

int recomp_env_load(const char *path)
{
    char buf[1024];
    char line[2048];
    FILE *f;
    int applied = 0, lineno = 0;

    if (!path || !*path) {
        const char *override = getenv("RECOMP_ENV_FILE");
        if (override && *override) {
            path = override;
        } else {
            if (!exe_dir(buf, sizeof buf - 16))
                return -1;
            strcat(buf, "recomp.env");
            path = buf;
        }
    }

    f = fopen(path, "r");
    if (!f)
        return -1;
    fprintf(stderr, "[ENV] switches from %s\n", path);

    while (fgets(line, sizeof line, f)) {
        char *eq, *key, *val;
        size_t vlen;
        lineno++;
        key = line;
        if (lineno == 1) {
            const unsigned char *u = (const unsigned char *)line;

            if ((u[0] == 0xFF && u[1] == 0xFE) || (u[0] == 0xFE && u[1] == 0xFF)) {
                fprintf(stderr, "[ENV] the file is UTF-16: save it as UTF-8."
                                " No switch applied\n");
                break;
            }
            if (u[0] == 0xEF && u[1] == 0xBB && u[2] == 0xBF)
                key += 3;               /* the mark some editors save first */
        }
        key = trim(key);
        if (!*key || *key == '#')
            continue;
        eq = strchr(key, '=');
        if (!eq) {
            fprintf(stderr, "[ENV] line %d skipped: no '=' (want KEY=VALUE)\n", lineno);
            continue;
        }
        *eq = 0;
        key = trim(key);
        val = trim(eq + 1);
        vlen = strlen(val);
        if (vlen >= 2 && val[0] == '"' && val[vlen - 1] == '"') {
            val[vlen - 1] = 0;          /* allow "D:\My Games\x" */
            val++;
        }
        if (!valid_key(key)) {
            fprintf(stderr, "[ENV] line %d skipped: '%s' is not a variable name\n",
                    lineno, key);
            continue;
        }
        if (!*val)
            continue;                   /* KEY= means leave it unset */
        if (placeholder(val)) {
            fprintf(stderr, "[ENV] line %d skipped: %s=%s is a placeholder, put a real value\n",
                    lineno, key, val);
            continue;
        }
        if (getenv(key)) {
            fprintf(stderr, "[ENV] %s kept from the shell (file says %s)\n", key, val);
            continue;
        }
#ifdef _WIN32
        if (_putenv_s(key, val) != 0)
#else
        if (setenv(key, val, 1) != 0)
#endif
        {
            fprintf(stderr, "[ENV] line %d: could not set %s\n", lineno, key);
            continue;
        }
        fprintf(stderr, "[ENV] %s=%s\n", key, val);
        applied++;
    }
    fclose(f);
    return applied;
}
