/*
 * launch_env: the launcher files the iOS entry applies before the game
 * reads its environment (src/platform/launch_env.c).
 *
 * The macOS launcher exports the bundle's launch.env.default, then the
 * player's config/launch.env, so the player's lines win. The shim sets each
 * key only when unset, so it applies the player's file first: these cases
 * pin that precedence, the line format the launcher accepts, and the log
 * rotation that leaves room for the run's new log.
 */
#include "launch_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static int g_fail;

#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            g_fail = 1;                                                       \
        }                                                                     \
    } while (0)

static char g_dir[256];

static void write_file(const char *name, const char *text)
{
    char p[512];
    FILE *f;

    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    f = fopen(p, "w");
    if (!f) {
        perror(p);
        exit(1);
    }
    fputs(text, f);
    fclose(f);
}

static const char *path(const char *name)
{
    static char p[512];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    return p;
}

static int str_is(const char *v, const char *want)
{
    return v && !strcmp(v, want);
}

static void test_format(void)
{
    char err[256] = "";

    unsetenv("LE_A");
    unsetenv("LE_B");
    unsetenv("LE_EMPTY");
    unsetenv("_LE9");
    write_file("fmt.env",
               "# a comment\n"
               "\n"
               "LE_A=one two  # not a comment: the value is the rest\n"
               "LE_B=x=y\r\n"
               "LE_EMPTY=\n"
               "_LE9=ok");                       /* no final newline */
    CHECK(launch_env_apply(path("fmt.env"), err, sizeof err) == 4);
    CHECK(str_is(getenv("LE_A"), "one two  # not a comment: the value is the rest"));
    CHECK(str_is(getenv("LE_B"), "x=y"));
    CHECK(str_is(getenv("LE_EMPTY"), ""));
    CHECK(str_is(getenv("_LE9"), "ok"));
    CHECK(err[0] == '\0');
    /* A prefix of a set key is not that key. */
    CHECK(getenv("LE_") == NULL);
}

static void test_bad_lines(void)
{
    char err[256] = "";

    unsetenv("LE_GOOD");
    unsetenv("LE_AFTER");
    write_file("bad.env",
               "LE_GOOD=1\n"
               "export LE_X=2\n"                 /* the launcher refuses it too */
               "9LE=3\n"
               "=4\n"
               "LE_AFTER=5\n");
    CHECK(launch_env_apply(path("bad.env"), err, sizeof err) == -1);
    CHECK(strstr(err, "bad.env:2: not a KEY=value line") != NULL);
    /* The good lines still apply, before and after the bad ones. */
    CHECK(str_is(getenv("LE_GOOD"), "1"));
    CHECK(str_is(getenv("LE_AFTER"), "5"));
    CHECK(getenv("9LE") == NULL);
}

static void test_long_line(void)
{
    /* Over the 4 KB buffer: the whole line is refused, and its tail, which
     * here reads as KEY=value, is not taken as a line of its own. */
    char err[256] = "";
    char *text = malloc(6000);
    size_t n = 0;

    unsetenv("LE_LONG");
    unsetenv("LE_TAIL");
    unsetenv("LE_NEXT");
    n += sprintf(text + n, "LE_LONG=");
    while (n < 4095)              /* exactly what one fgets takes */
        text[n++] = 'v';
    n += sprintf(text + n, "LE_TAIL=bogus\nLE_NEXT=1\n");
    write_file("long.env", text);
    free(text);
    CHECK(launch_env_apply(path("long.env"), err, sizeof err) == -1);
    CHECK(strstr(err, "long.env:1: line longer than 4094 bytes") != NULL);
    CHECK(getenv("LE_LONG") == NULL);
    CHECK(getenv("LE_TAIL") == NULL);
    CHECK(str_is(getenv("LE_NEXT"), "1"));
}

static void test_missing(void)
{
    char err[64] = "";
    CHECK(launch_env_apply(path("nope.env"), err, sizeof err) == 0);
    CHECK(err[0] == '\0');
}

static void test_precedence(void)
{
    /* The process environment (a scheme, devicectl) beats both files; the
     * player's file, applied first, beats the bundle's defaults. */
    setenv("LE_PB", "cpu", 1);
    unsetenv("LE_KEEP");
    unsetenv("LE_KB");
    write_file("user.env", "LE_PB=d3d11\nLE_KEEP=3\n");
    write_file("default.env", "LE_PB=metal\nLE_KEEP=10\nLE_KB=1\n");
    CHECK(launch_env_apply(path("user.env"), NULL, 0) == 2);
    CHECK(launch_env_apply(path("default.env"), NULL, 0) == 3);
    CHECK(str_is(getenv("LE_PB"), "cpu"));
    CHECK(str_is(getenv("LE_KEEP"), "3"));
    CHECK(str_is(getenv("LE_KB"), "1"));
}

static void touch_at(const char *name, long sec)
{
    struct timeval tv[2];

    write_file(name, "log\n");
    tv[0].tv_sec = tv[1].tv_sec = sec;
    tv[0].tv_usec = tv[1].tv_usec = 0;
    utimes(path(name), tv);
}

static int exists(const char *name)
{
    struct stat st;
    return stat(path(name), &st) == 0;
}

static void test_rotation(void)
{
    char sub[512];
    char save[256];

    snprintf(sub, sizeof sub, "%s/logs", g_dir);
    mkdir(sub, 0755);
    strcpy(save, g_dir);
    snprintf(g_dir, sizeof g_dir, "%s", sub);
    touch_at("game-a.log", 1000);
    touch_at("game-b.log", 4000);
    touch_at("game-c.log", 2000);
    touch_at("game-d.log", 3000);
    touch_at("xbox_kernel.log", 10);          /* not a game log: kept */
    touch_at("game-e.txt", 10);               /* wrong suffix: kept */
    /* keep 3: the two newest stay, room for the new one. */
    CHECK(launch_env_keep_logs(sub, "game-", ".log", 3) == 2);
    CHECK(exists("game-b.log") && exists("game-d.log"));
    CHECK(!exists("game-a.log") && !exists("game-c.log"));
    CHECK(exists("xbox_kernel.log") && exists("game-e.txt"));
    /* keep 1 leaves none, as `tail -n +1` lists them all. */
    CHECK(launch_env_keep_logs(sub, "game-", ".log", 1) == 2);
    CHECK(!exists("game-b.log") && !exists("game-d.log"));
    CHECK(launch_env_keep_logs(sub, "game-", ".log", 10) == 0);
    strcpy(g_dir, save);
    CHECK(launch_env_keep_logs(path("absent"), "game-", ".log", 3) == -1);
}

/* The Android entry's asset list and the path its first-run dialog shows. */
static void test_android_helpers(void)
{
    char buf[128];

    CHECK(str_is(launch_env_asset_name("ab12 launch.env.default"), "launch.env.default"));
    CHECK(launch_env_asset_name("# ab12 launch.env.default") == NULL);
    CHECK(launch_env_asset_name("ab12") == NULL);
    CHECK(launch_env_asset_name("ab12 ") == NULL);
    CHECK(launch_env_asset_name("ab12 ../x") == NULL);
    CHECK(launch_env_asset_name("ab12 a..b") == NULL);
    CHECK(launch_env_asset_name("ab12 sub/x") == NULL);
    CHECK(str_is(launch_env_adb_path("/storage/emulated/0/Android/data/p/files/game_files",
                                     buf, sizeof buf),
                 "/sdcard/Android/data/p/files/game_files"));
    CHECK(str_is(launch_env_adb_path("/data/user/0/p/files", buf, sizeof buf),
                 "/data/user/0/p/files"));
    CHECK(str_is(launch_env_adb_path("/storage/emulated/0", buf, sizeof buf),
                 "/storage/emulated/0"));
}

int main(void)
{
    /* TMPDIR first: Android has no /tmp (the device runs use
     * /data/local/tmp), and macOS points it at the per-user dir. */
    const char *base = getenv("TMPDIR");
    char tmpl[sizeof g_dir];

    snprintf(tmpl, sizeof tmpl, "%s/launch_env.XXXXXX", base && *base ? base : "/tmp");
    if (!mkdtemp(tmpl)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(g_dir, sizeof g_dir, "%s", tmpl);
    test_format();
    test_bad_lines();
    test_long_line();
    test_missing();
    test_precedence();
    test_rotation();
    test_android_helpers();
    printf("%s\n", g_fail ? "launch_env: FAIL" : "launch_env: all passed");
    return g_fail;
}
