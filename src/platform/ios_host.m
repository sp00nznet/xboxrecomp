/*
 * ios_host.m - the process entry on iOS and iPadOS, for every title.
 *
 * A title's main.c names its entry recomp_title_main under TARGET_OS_IPHONE
 * and this file owns main (xboxrecomp_ios_app, cmake/ios_app.cmake, compiles
 * it into the app). Before UIKit, Metal or SDL map anything, in order:
 *
 *  1. Hold the 4 GB guest window (xbox_MemoryReserveWindowEarly); layout
 *     init adopts it. If it cannot be held, show why and run no guest code:
 *     there is no fallback layout.
 *  2. Lay out Documents/ (game_files, hdd, config, logs), which the Files app
 *     and Finder show (UIFileSharingEnabled). game_files is kept out of
 *     backups: it is the player's own dump, 1 GB and more.
 *  3. Do what the macOS launcher script does: Documents/config/launch.env,
 *     then the bundle's launch.env.default, each key only if unset; the
 *     four path keys; the newest LOG_KEEP game logs; the open-file limit;
 *     the working directory logs/, where xbox_kernel.log opens.
 *  4. SDL_RunApp, which starts UIKit and calls the title's entry on the
 *     main thread, as macOS's main would run it. If the game's XBE is not
 *     in its folder yet, the first-run screen comes first and says where
 *     to copy it; the title starts once it is there.
 *
 * Nothing here names a game: the display name comes from the bundle and the
 * files from the title's own keys.
 */
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <os/proc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "ios_notice.h"
#include "launch_env.h"
#include "recomp_env.h"

/* xbox_memory_layout.h's, which this file cannot include: its NT BOOL (int)
 * clashes with Objective-C's (bool). The return is a BOOL, an int. */
int xbox_MemoryReserveWindowEarly(void);
int recomp_title_main(int argc, char *argv[]);

static char s_env_err[512];
static char s_first_note[1200];   /* what the first-run screen waited for */
static dispatch_source_t s_mem_timer;

static uint64_t footprint(void)
{
    task_vm_info_data_t vi;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;

    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n) != KERN_SUCCESS)
        return 0;
    return vi.phys_footprint;
}

/* The largest unmapped gap in the address space, for the failure screen:
 * whether 4 GB was ever there tells a framework that got in first from a
 * process limit. */
static uint64_t largest_gap(void)
{
    vm_address_t addr = 0, prev_end = 0x100000000ull;
    uint64_t best = 0;

    for (;;) {
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;

        if (vm_region_64(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
                         (vm_region_info_t)&info, &n, &obj) != KERN_SUCCESS)
            break;
        if (addr > prev_end && addr - prev_end > best)
            best = addr - prev_end;
        if (addr + size > prev_end)
            prev_end = addr + size;
        addr += size;
    }
    return best;
}

/* The memory figures every 30 s, into the game's log (stderr is the log
 * once the title has opened RECOMP_STDIO_LOG). The first tick also repeats
 * what happened before the log existed. */
static void start_mem_log(void)
{
    __block int first = 1;

    s_mem_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                         dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    if (!s_mem_timer)
        return;
    dispatch_source_set_timer(s_mem_timer, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                              30 * NSEC_PER_SEC, NSEC_PER_SEC);
    dispatch_source_set_event_handler(s_mem_timer, ^{
        if (first) {
            first = 0;
            fprintf(stderr, "[IOS] early window: 4096 MB held before UIKit started\n");
            if (s_env_err[0])
                fprintf(stderr, "[IOS] %s (line skipped)\n", s_env_err);
            if (s_first_note[0])
                fprintf(stderr, "[IOS] %s\n", s_first_note);
        }
        fprintf(stderr, "[IOS] memory: os_proc_available_memory %llu MB, phys_footprint %llu MB\n",
                (unsigned long long)(os_proc_available_memory() >> 20),
                (unsigned long long)(footprint() >> 20));
    });
    dispatch_resume(s_mem_timer);
}

static void make_dir(NSString *path)
{
    [[NSFileManager defaultManager] createDirectoryAtPath:path withIntermediateDirectories:YES
                                               attributes:nil error:NULL];
}

/* Steps 2 and 3. */
static void documents_setup(void)
{
    NSString *docs = [NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask,
                                                          YES) firstObject];
    NSString *files = [docs stringByAppendingPathComponent:@"game_files"];
    NSString *hdd = [docs stringByAppendingPathComponent:@"hdd"];
    NSString *cfg = [docs stringByAppendingPathComponent:@"config"];
    NSString *logs = [docs stringByAppendingPathComponent:@"logs"];
    NSString *dflt = [[[NSBundle mainBundle] bundlePath]
        stringByAppendingPathComponent:@"launch.env.default"];
    const char *keep_s;
    char stamp[32], log[1024];
    time_t now = time(NULL);
    struct tm tm;
    struct rlimit rl;
    int keep;

    make_dir(files);
    make_dir(hdd);
    make_dir(cfg);
    make_dir(logs);
    [[NSURL fileURLWithPath:files] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey
                                              error:NULL];

    /* The player's file first: with set-if-unset, the first to set a key
     * wins, as the launcher's later export does on macOS. */
    if (launch_env_apply([[cfg stringByAppendingPathComponent:@"launch.env"] fileSystemRepresentation],
                         s_env_err, sizeof s_env_err) < 0)
        fprintf(stderr, "[IOS] %s (line skipped)\n", s_env_err);
    launch_env_apply([dflt fileSystemRepresentation], s_env_err[0] ? NULL : s_env_err,
                     sizeof s_env_err);

    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    snprintf(log, sizeof log, "%s/game-%s.log", [logs fileSystemRepresentation], stamp);
    setenv("RECOMP_GAME_FILES", [files fileSystemRepresentation], 0);
    setenv("RECOMP_HDD_DIR", [hdd fileSystemRepresentation], 0);
    setenv("RECOMP_CONFIG",
           [[cfg stringByAppendingPathComponent:@"config.toml"] fileSystemRepresentation], 0);
    setenv("RECOMP_STDIO_LOG", log, 0);

    /* The first read of the environment, so after every key above: the
     * title's recomp_env_init then finds it read. Empty is the default, as
     * the launcher's ${LOG_KEEP:-10}. */
    keep_s = recomp_env(RENV_LOG_KEEP);
    keep = keep_s && *keep_s ? atoi(keep_s) : 10;
    launch_env_keep_logs([logs fileSystemRepresentation], "game-", ".log", keep);

    /* A title can keep a host file open per cache record (Burnout 3 does);
     * the default soft limit is far lower than a terminal's. */
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rlim_t want = rl.rlim_max == RLIM_INFINITY || rl.rlim_max > 10240 ? 10240 : rl.rlim_max;
        if (rl.rlim_cur < want) {
            rl.rlim_cur = want;
            setrlimit(RLIMIT_NOFILE, &rl);
        }
    }
    if (chdir([logs fileSystemRepresentation]) != 0)
        fprintf(stderr, "[IOS] chdir %s: %s\n", [logs fileSystemRepresentation], strerror(errno));
}

static char s_fail_msg[1024];

/* No window: say so on screen and stop. SDL brings UIKit up for the
 * message box; no guest code has run. */
static int show_failure(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    SDL_Init(SDL_INIT_VIDEO);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Cannot start", s_fail_msg, NULL);
    SDL_Quit();
    return 1;
}

/* The first run. The player copies game_files in with the Files app or
 * Finder, so the XBE can be missing on any launch: then, in place of the
 * other hosts' fatal error, a screen says where it goes. It checks again
 * when the app comes back to the foreground (the Files app was in front)
 * and on a tap, a key or a pad button (Finder copies while the app is in
 * front; a check on a timer could start the title on a half-copied
 * folder). */
static char s_xbe[1024];

static int xbe_present(void)
{
    return access(s_xbe, R_OK) == 0;
}

static int first_run(int argc, char *argv[])
{
    NSString *name = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleDisplayName"]
                  ?: [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleName"]
                  ?: @"this app";
    NSString *docs = [NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask,
                                                          YES) firstObject];
    NSString *xbe = [NSString stringWithUTF8String:s_xbe];
    /* "iPad" or "iPhone": Files says "On My iPhone" on a phone. */
    NSString *dev = UIDevice.currentDevice.model;
    NSString *shown = xbe, *msg;
    SDL_Window *win;
    int checks = 0;
    time_t t0 = time(NULL);

    /* Documents/ is what Files and Finder show, so the path from there. */
    if ([xbe hasPrefix:[docs stringByAppendingString:@"/"]])
        shown = [xbe substringFromIndex:docs.length + 1];
    msg = [NSString stringWithFormat:
        @"%@ needs the game files from your own copy of the game.\n\n"
         "Copy the game's files into the game_files folder of this app:\n"
         "• On the %@: Files › On My %@ › %@ › game_files\n"
         "• From a Mac: Finder › this %@ › Files › %@ › game_files\n\n"
         "It looks for %@.\n\n"
         "Come back to this app when the copy is done, or tap to check again.",
        name, dev, dev, name, dev, name, shown];

    SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    win = SDL_CreateWindow([name UTF8String], 0, 0, SDL_WINDOW_BORDERLESS);
    if (!win) {
        fprintf(stderr, "[IOS] first run: no window (%s)\n", SDL_GetError());
        return 1;
    }
    xbox_IosNotice(win, XBOX_IOS_NOTICE_SCREEN, [msg UTF8String]);
    fprintf(stderr, "[IOS] first run: %s is missing; showing where to copy the game files\n",
            s_xbe);
    fflush(stderr);
    while (!xbe_present()) {
        SDL_Event ev;
        int check = 0;

        if (!SDL_WaitEvent(&ev))
            continue;
        do {
            switch (ev.type) {
            case SDL_EVENT_DID_ENTER_FOREGROUND:
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_MOUSE_BUTTON_UP:
            case SDL_EVENT_KEY_UP:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                check = 1;
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                SDL_OpenGamepad(ev.gdevice.which);   /* for its buttons */
                break;
            default:
                break;
            }
        } while (SDL_PollEvent(&ev));
        if (check && !xbe_present())
            fprintf(stderr, "[IOS] first run: check %d, still missing\n", ++checks);
        fflush(stderr);
    }
    /* The game's log opens with the title: the timer's first line repeats
     * this there. */
    snprintf(s_first_note, sizeof s_first_note,
             "first run: waited %lld s for %s (%d checks); starting the game",
             (long long)(time(NULL) - t0), s_xbe, checks + 1);
    fprintf(stderr, "[IOS] %s\n", s_first_note);
    fflush(stderr);
    start_mem_log();
    /* The title makes its own window. SDL stays up under it: on iOS the
     * subsystems are only counted down, and UIKit keeps the app's scene. */
    xbox_IosNotice(win, XBOX_IOS_NOTICE_SCREEN, NULL);
    SDL_DestroyWindow(win);
    return recomp_title_main(argc, argv);
}

int main(int argc, char *argv[])
{
    int rc;
    const char *files;

    if (!xbox_MemoryReserveWindowEarly()) {
        snprintf(s_fail_msg, sizeof s_fail_msg,
                 "Could not reserve the 4 GB guest window (4096 MB asked).\n"
                 "Available memory: %llu MB. Largest free address range: %llu MB.\n"
                 "Close other apps and try again. A paid developer team can sign "
                 "the app with Extended Virtual Addressing.",
                 (unsigned long long)(os_proc_available_memory() >> 20),
                 (unsigned long long)(largest_gap() >> 20));
        fprintf(stderr, "[IOS] %s\n", s_fail_msg);
        return SDL_RunApp(argc, argv, show_failure, NULL);
    }
    @autoreleasepool {
        documents_setup();
    }
    /* The player's launch.env may move the folder; the key is read. */
    files = recomp_env(RENV_GAME_FILES);
    snprintf(s_xbe, sizeof s_xbe, "%s/default.xbe", files && *files ? files : ".");
    if (!xbe_present())
        return SDL_RunApp(argc, argv, first_run, NULL);
    start_mem_log();
    rc = SDL_RunApp(argc, argv, recomp_title_main, NULL);
    return rc;
}

#endif /* TARGET_OS_IPHONE */
