/*
 * recomp.env loader (recomp_env.c): KEY=VALUE lines become environment
 * variables, the shell wins over the file, bad lines are skipped, and a
 * missing file is reported, not fatal. Cross-platform.
 */
#include "recomp_env.h"

#if !defined(_WIN32) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static void set_shell(const char *k, const char *v)
{
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

static int same(const char *k, const char *want)
{
    const char *v = getenv(k);
    return v && strcmp(v, want) == 0;
}

int main(int argc, char **argv)
{
    const char *path = "recomp_env_test.env";
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return 1; }
    fputs("# comment line\n"
          "\n"
          "RECOMP_T_FLAG=1\n"
          "  RECOMP_T_SPACED  =  42  \n"
          "RECOMP_T_QUOTED=\"C:\\My Games\\x\"\n"
          "RECOMP_T_CMD=+map intro\n"
          "RECOMP_T_SHELL=from_file\n"
          "RECOMP_T_EMPTY=\n"
          "#RECOMP_T_OFF=1\n"
          "$env:RECOMP_T_BAD = 1\n"
          "no equals sign here\n"
          "RECOMP_T_PH1=<va>\n"
          "RECOMP_T_PH2=N\n"
          "RECOMP_T_PH3=8|16\n"
          "RECOMP_T_PH4=1..8\n"
          "RECOMP_T_PATH=..\\saves\n", f);
    fclose(f);

    set_shell("RECOMP_T_SHELL", "from_shell");

    CHECK(recomp_env_load(path) == 5);
    CHECK(same("RECOMP_T_FLAG", "1"));
    CHECK(same("RECOMP_T_SPACED", "42"));
    CHECK(same("RECOMP_T_QUOTED", "C:\\My Games\\x"));
    CHECK(same("RECOMP_T_CMD", "+map intro"));
    CHECK(same("RECOMP_T_SHELL", "from_shell"));   /* shell wins */
    CHECK(getenv("RECOMP_T_EMPTY") == NULL);
    CHECK(getenv("RECOMP_T_OFF") == NULL);
    CHECK(getenv("RECOMP_T_BAD") == NULL);
    CHECK(getenv("RECOMP_T_PH1") == NULL);
    CHECK(getenv("RECOMP_T_PH2") == NULL);
    CHECK(getenv("RECOMP_T_PH3") == NULL);
    CHECK(getenv("RECOMP_T_PH4") == NULL);
    CHECK(same("RECOMP_T_PATH", "..\\saves"));

    CHECK(recomp_env_load("no_such_file.env") == -1);

    /* RECOMP_ENV_FILE points the default lookup somewhere else. */
    set_shell("RECOMP_ENV_FILE", path);
    CHECK(recomp_env_load(NULL) == 0);   /* all already set now */

    /* Default lookup: recomp.env beside the exe (argv[0] is a full path
     * under ctest). */
    {
        char beside[1024];
        char *slash;
        (void)argc;
        snprintf(beside, sizeof beside, "%s", argv[0]);
        slash = strrchr(beside, '/');
#ifdef _WIN32
        { char *b = strrchr(beside, '\\'); if (!slash || (b && b > slash)) slash = b; }
#endif
        if (slash) {
            strcpy(slash + 1, "recomp.env");
            f = fopen(beside, "w");
            if (f) {
                fputs("RECOMP_T_BESIDE=yes\n", f);
                fclose(f);
                set_shell("RECOMP_ENV_FILE", "");
#ifndef _WIN32
                unsetenv("RECOMP_ENV_FILE");
#endif
                CHECK(recomp_env_load(NULL) == 1);
                CHECK(same("RECOMP_T_BESIDE", "yes"));
                remove(beside);
            }
        }
    }

    /* Saved by an editor that marks UTF-8: the first line still counts. */
    f = fopen(path, "wb");
    if (f) {
        fputs("\xEF\xBB\xBFRECOMP_T_BOM1=1\r\nRECOMP_T_BOM2=2\r\n", f);
        fclose(f);
        CHECK(recomp_env_load(path) == 2);
        CHECK(same("RECOMP_T_BOM1", "1"));
        CHECK(same("RECOMP_T_BOM2", "2"));
    }
    /* UTF-16 cannot be read: nothing applied, and it says so. */
    f = fopen(path, "wb");
    if (f) {
        fwrite("\xFF\xFER\0_\0=\0" "1\0\n\0", 1, 12, f);
        fclose(f);
        CHECK(recomp_env_load(path) == 0);
    }

    remove(path);
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    puts("recomp_env_test: ok");
    return 0;
}
