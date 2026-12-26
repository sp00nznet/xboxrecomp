/*
 * android_host.c - the process entry on Android, for every title.
 *
 * The APK's Java side is SDL's SDLActivity (cmake/android/XbrActivity.java
 * over it): it loads libSDL3.so and the title's libmain.so, then calls
 * SDL_main, defined here, on SDL's main thread. A title's main.c names its
 * entry recomp_title_main on Android as on iOS, and xboxrecomp_android_app
 * (cmake/android_app.cmake) compiles this file into it. In order, as
 * ios_host.m does:
 *
 *  1. Hold the 4 GB guest window (xbox_MemoryReserveWindowEarly), before
 *     SDL makes its renderer; layout init adopts it. If it cannot be held,
 *     say why in a dialog and run no guest code: there is no fallback
 *     layout. A 16 KB-page device is refused the same way.
 *  2. Lay out the app's external files dir (Android/data/<package>/files:
 *     game_files, hdd, config, logs), which adb push and pull reach without
 *     root or a storage permission. The internal files dir stands in when
 *     no external storage is mounted.
 *  3. Copy the APK's assets (launch.env.default, config.default.toml, what
 *     the title stages beside its executable) to <internal files>/app/ and
 *     point recomp_exe_dir there: /proc/self/exe is the system's
 *     app_process64, so "beside the executable" means nothing here.
 *  4. Do what the macOS launcher script does: config/launch.env, then the
 *     app's launch.env.default, each key only if unset (XbrActivity has set
 *     the intent's xbr.env keys before this, so they win); the four path
 *     keys; the newest LOG_KEEP game logs; the open-file limit; the working
 *     directory logs/, where xbox_kernel.log opens.
 *  5. If the game's XBE is not in its folder yet, a dialog says where to
 *     push it; then the title's entry, on this thread, as on Linux.
 *
 * The host's own lines go to logcat (tag xbr) as well as stderr: until the
 * title opens its log (RECOMP_STDIO_LOG), stderr goes nowhere on Android.
 *
 * Nothing here names a game: the label comes from the APK and the files
 * from the title's own keys.
 */
#if defined(__ANDROID__)

#include <SDL3/SDL.h>

#include <android/log.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "launch_env.h"
#include "recomp_env.h"
#include "recomp_exe_dir.h"

/* xbox_memory_layout.h's (a BOOL is an int). */
int xbox_MemoryReserveWindowEarly(void);
int recomp_title_main(int argc, char *argv[]);

/* SDL's Java side finds this by name in libmain.so (dlsym). */
__attribute__((visibility("default"))) int SDL_main(int argc, char *argv[]);

#define TAG "xbr"

static char s_env_err[512];
static char s_root[1024];         /* game_files, hdd, config, logs live here */
static char s_app[1024];          /* the APK's assets, copied out */
static char s_xbe[1100];
static char s_first_note[1400];   /* what the first-run dialog waited for */
static char s_logs[1100];

/* One line to logcat and to stderr, prefixed [ANDROID]. */
static void say(const char *fmt, ...)
{
    char line[1600];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, TAG, "%s", line);
    fprintf(stderr, "[ANDROID] %s\n", line);
    fflush(stderr);
}

static void make_dir(const char *path)
{
    if (mkdir(path, 0700) != 0 && errno != EEXIST)
        say("mkdir %s: %s", path, strerror(errno));
}

/* A /proc/self/status or /proc/meminfo field, in kB; -1 when missing. */
static long proc_kb(const char *file, const char *field)
{
    char line[256];
    size_t n = strlen(field);
    long v = -1;
    FILE *f = fopen(file, "r");

    if (!f)
        return -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, field, n) && line[n] == ':') {
            v = strtol(line + n + 1, NULL, 10);
            break;
        }
    fclose(f);
    return v;
}

/* The largest unmapped gap in the address space, from /proc/self/maps, for
 * the failure dialog: whether 4 GB was ever there tells a library that got
 * in first from a process limit. */
static uint64_t largest_gap(void)
{
    char line[512];
    uint64_t prev_end = 0x100000000ull, best = 0;
    FILE *f = fopen("/proc/self/maps", "r");

    if (!f)
        return 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long lo, hi;
        if (sscanf(line, "%llx-%llx", &lo, &hi) != 2)
            continue;
        if (lo > prev_end && lo - prev_end > best)
            best = lo - prev_end;
        if (hi > prev_end)
            prev_end = hi;
    }
    fclose(f);
    return best;
}

/* The memory figures every 30 s, into the game's log (stderr is the log
 * once the title has opened RECOMP_STDIO_LOG): PSS as Android's low-memory
 * killer weighs it, and what the system has left. The first line repeats
 * what happened before the log existed. */
static void *mem_log(void *arg)
{
    (void)arg;
    sleep(5);
    fprintf(stderr, "[ANDROID] early window: 4096 MB held before SDL made its renderer\n");
    if (s_env_err[0])
        fprintf(stderr, "[ANDROID] %s (line skipped)\n", s_env_err);
    if (s_first_note[0])
        fprintf(stderr, "[ANDROID] %s\n", s_first_note);
    for (;;) {
        long pss = proc_kb("/proc/self/smaps_rollup", "Pss");
        fprintf(stderr, "[ANDROID] memory: PSS %ld MB, RSS %ld MB, MemAvailable %ld MB\n",
                pss >= 0 ? pss >> 10 : -1, proc_kb("/proc/self/status", "VmRSS") >> 10,
                proc_kb("/proc/meminfo", "MemAvailable") >> 10);
        fflush(stderr);
        sleep(30);
    }
    return NULL;
}

static void start_mem_log(void)
{
    pthread_t th;
    pthread_attr_t at;

    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, mem_log, NULL) == 0)
        pthread_setname_np(th, "xbr-memlog");
    pthread_attr_destroy(&at);
}

/* Read a whole APK asset (SDL_IOFromFile reads assets/ for a relative
 * path). NULL when missing; *n gets the length. */
static char *asset_read(const char *name, size_t *n)
{
    return (char *)SDL_LoadFile(name, n);
}

static int write_file(const char *path, const void *data, size_t n)
{
    char tmp[1200];
    FILE *f;

    snprintf(tmp, sizeof tmp, "%s.part", path);
    f = fopen(tmp, "wb");
    if (!f)
        return 0;
    if (fwrite(data, 1, n, f) != n) {
        fclose(f);
        unlink(tmp);
        return 0;
    }
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

/* Step 3. xbr-assets.txt lists "<sha256> <name>" per asset (the build
 * writes it); the copy is redone when it differs from the one copied last
 * time (an install of another build), and is otherwise left alone. */
static void copy_assets(const char *internal)
{
    char stamp[1200], *list, *line, *save = NULL, *copy;
    size_t n = 0, have_n = 0;
    char *have;
    int copied = 0, failed = 0;

    snprintf(s_app, sizeof s_app, "%s/app", internal);
    make_dir(s_app);
    if (!recomp_exe_dir_set(s_app))
        say("app files dir %s: path too long", s_app);
    list = asset_read("xbr-assets.txt", &n);
    if (!list) {
        say("no xbr-assets.txt in the APK: no launch.env.default or config.default.toml");
        return;
    }
    snprintf(stamp, sizeof stamp, "%s/xbr-assets.txt", s_app);
    have = (char *)SDL_LoadFile(stamp, &have_n);
    if (have && have_n == n && !memcmp(have, list, n)) {
        SDL_free(have);
        SDL_free(list);
        return;
    }
    SDL_free(have);
    copy = SDL_strdup(list);
    /* CR too: a list written with CRLF line ends (cmake on a Windows host
     * before the fix) left a CR on every name, and every asset failed. */
    for (line = strtok_r(copy, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        const char *name = launch_env_asset_name(line);
        char path[1200];
        size_t an = 0;
        char *data;

        if (!name) {
            if (line[0] != '#')
                say("xbr-assets.txt: %s: not \"<sha256> <plain file name>\"; skipped", line);
            continue;
        }
        data = asset_read(name, &an);
        snprintf(path, sizeof path, "%s/%s", s_app, name);
        if (data && write_file(path, data, an))
            copied++;
        else {
            failed++;
            say("asset %s: could not copy to %s", name, path);
        }
        SDL_free(data);
    }
    SDL_free(copy);
    /* The stamp last: a copy cut short is redone at the next start. */
    if (!failed && !write_file(stamp, list, n))
        say("could not write %s", stamp);
    say("app files: %d copied to %s%s", copied, s_app, failed ? " (some failed)" : "");
    SDL_free(list);
}

/* Steps 2 and 4. */
static void storage_setup(void)
{
    const char *ext = SDL_GetAndroidExternalStoragePath();
    const char *internal = SDL_GetAndroidInternalStoragePath();
    Uint32 state = SDL_GetAndroidExternalStorageState();
    char files[1100], hdd[1100], cfg[1100], path[1200], log[1200], stamp[32];
    const char *keep_s;
    time_t now = time(NULL);
    struct tm tm;
    struct rlimit rl;
    int keep;

    if (!internal)
        internal = ".";
    if (ext && (state & SDL_ANDROID_EXTERNAL_STORAGE_WRITE)) {
        snprintf(s_root, sizeof s_root, "%s", ext);
    } else {
        /* No emulated storage mounted: adb cannot reach the files, but the
         * game still runs. */
        snprintf(s_root, sizeof s_root, "%s", internal);
        say("external storage not writable (%s); using the internal files dir %s",
            ext ? "not mounted" : SDL_GetError(), internal);
    }
    copy_assets(internal);

    snprintf(files, sizeof files, "%s/game_files", s_root);
    snprintf(hdd, sizeof hdd, "%s/hdd", s_root);
    snprintf(cfg, sizeof cfg, "%s/config", s_root);
    snprintf(s_logs, sizeof s_logs, "%s/logs", s_root);
    make_dir(s_root);
    make_dir(files);
    make_dir(hdd);
    make_dir(cfg);
    make_dir(s_logs);

    /* The player's file first: with set-if-unset, the first to set a key
     * wins, as the launcher's later export does on macOS. */
    snprintf(path, sizeof path, "%s/launch.env", cfg);
    if (launch_env_apply(path, s_env_err, sizeof s_env_err) < 0)
        say("%s (line skipped)", s_env_err);
    snprintf(path, sizeof path, "%s/launch.env.default", s_app);
    launch_env_apply(path, s_env_err[0] ? NULL : s_env_err, sizeof s_env_err);

    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    snprintf(log, sizeof log, "%s/game-%s.log", s_logs, stamp);
    setenv("RECOMP_GAME_FILES", files, 0);
    setenv("RECOMP_HDD_DIR", hdd, 0);
    snprintf(path, sizeof path, "%s/config.toml", cfg);
    setenv("RECOMP_CONFIG", path, 0);
    setenv("RECOMP_STDIO_LOG", log, 0);

    /* The first read of the environment, so after every key above: the
     * title's recomp_env_init then finds it read. Empty is the default, as
     * the launcher's ${LOG_KEEP:-10}. */
    keep_s = recomp_env(RENV_LOG_KEEP);
    keep = keep_s && *keep_s ? atoi(keep_s) : 10;
    launch_env_keep_logs(s_logs, "game-", ".log", keep);

    /* A title can keep a host file open per cache record (Burnout 3 does). */
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rlim_t want = rl.rlim_max == RLIM_INFINITY || rl.rlim_max > 10240 ? 10240 : rl.rlim_max;
        if (rl.rlim_cur < want) {
            rl.rlim_cur = want;
            setrlimit(RLIMIT_NOFILE, &rl);
        }
    }
    if (chdir(s_logs) != 0)
        say("chdir %s: %s", s_logs, strerror(errno));
}

/* A dialog with one button: no guest code has run. */
static int show_failure(const char *msg)
{
    say("%s", msg);
    SDL_Init(SDL_INIT_VIDEO);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Cannot start", msg, NULL);
    SDL_Quit();
    return 1;
}

static int xbe_present(void)
{
    return access(s_xbe, R_OK) == 0;
}

/* The first run. The player pushes game_files with adb, so the XBE can be
 * missing on any launch: then, in place of the other hosts' fatal error, a
 * dialog says where it goes, and checks again on "Check again". Android's
 * Files app cannot write to Android/data since Android 11, so adb is the
 * route; this is a self-build. Returns 1 to start the title, 0 to quit. */
static int first_run(void)
{
    const SDL_MessageBoxButtonData buttons[] = {
        { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Check again" },
        { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Quit" },
    };
    char dir[1200], msg[3000];
    SDL_MessageBoxData box;
    int checks = 0;
    time_t t0 = time(NULL);
    const char *files = recomp_env(RENV_GAME_FILES);

    launch_env_adb_path(files && *files ? files : ".", dir, sizeof dir);
    snprintf(msg, sizeof msg,
             "This app needs the game files from your own copy of the game.\n\n"
             "Copy the game's files into its game_files folder from a computer "
             "with adb:\n\n"
             "adb push <your game_files>/. %s/\n\n"
             "It looks for %s.\n\n"
             "Then tap Check again.",
             dir, s_xbe);
    memset(&box, 0, sizeof box);
    box.flags = SDL_MESSAGEBOX_INFORMATION;
    box.title = "Game files needed";
    box.message = msg;
    box.numbuttons = 2;
    box.buttons = buttons;
    say("first run: %s is missing; showing where to copy the game files", s_xbe);
    SDL_Init(SDL_INIT_VIDEO);
    while (!xbe_present()) {
        int hit = 0;
        if (!SDL_ShowMessageBox(&box, &hit)) {
            say("first run: no dialog (%s)", SDL_GetError());
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            return 0;
        }
        checks++;
        if (hit != 1) {
            say("first run: quit after %d check(s)", checks);
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            return 0;
        }
        if (!xbe_present())
            say("first run: check %d, still missing", checks);
    }
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    /* The game's log opens with the title: the memory thread's first line
     * repeats this there. */
    snprintf(s_first_note, sizeof s_first_note,
             "first run: waited %lld s for %s (%d checks); starting the game",
             (long long)(time(NULL) - t0), s_xbe, checks + 1);
    say("%s", s_first_note);
    return 1;
}

/* Every way out of SDL_main ends the process. SDL's Java side would
 * finish the activity and leave the process alive, and the next launch's
 * onCreate would only System.exit() it: the player's tap would seem to do
 * nothing (fb_present_sdl.c's android_end, for the quit while running). */
static int leave(int rc)
{
    say("SDL_main ends (%d): ending the process", rc);
    exit(rc);
}

int SDL_main(int argc, char *argv[])
{
    char msg[1024];
    const char *files;
    long page = sysconf(_SC_PAGESIZE);

    if (!xbox_MemoryReserveWindowEarly()) {
        snprintf(msg, sizeof msg,
                 "Could not reserve the 4 GB guest window (4096 MB asked).\n"
                 "Address space in use: %ld MB. Largest free address range: %llu MB.\n"
                 "Close other apps and try again.",
                 proc_kb("/proc/self/status", "VmSize") >> 10,
                 (unsigned long long)(largest_gap() >> 20));
        return leave(show_failure(msg));
    }
    if (page != 4096) {
        snprintf(msg, sizeof msg,
                 "This device uses %ld KB memory pages; the game needs 4 KB pages.\n"
                 "16 KB-page devices are not supported yet.", page / 1024);
        return leave(show_failure(msg));
    }
    /* Back opens the toolkit's menu (fb_present_sdl.c) instead of ending
     * the activity; landscape either way up. */
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    storage_setup();

    /* The player's launch.env may move the folder; the key is read. */
    files = recomp_env(RENV_GAME_FILES);
    snprintf(s_xbe, sizeof s_xbe, "%s/default.xbe", files && *files ? files : ".");
    say("files in %s; game log %s", s_root, recomp_env(RENV_STDIO_LOG));
    if (!xbe_present() && !first_run())
        return leave(0);
    start_mem_log();
    return leave(recomp_title_main(argc, argv));
}

#endif /* __ANDROID__ */
