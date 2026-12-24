/*
 * recomp_relaunch.c - see recomp_relaunch.h.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE     /* syscall() under a strict -std=c11 */
#endif
#include "recomp_relaunch.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <limits.h>
#include <dirent.h>
#include <sys/resource.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#include <mach-o/dyld.h>
#endif
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static int apply_env(const char *const *env, char *why, size_t n)
{
    for (size_t i = 0; env && env[i]; i++) {
        char name[128];
        const char *eq = strchr(env[i], '=');
        size_t len = eq ? (size_t)(eq - env[i]) : strlen(env[i]);
        if (!len || len >= sizeof name) {
            snprintf(why, n, "bad environment entry '%s'", env[i]);
            return -1;
        }
        memcpy(name, env[i], len);
        name[len] = 0;
#if defined(_WIN32)
        if (!SetEnvironmentVariableA(name, eq ? eq + 1 : NULL) && eq) {
            snprintf(why, n, "SetEnvironmentVariable %s failed (%lu)", name,
                     (unsigned long)GetLastError());
            return -1;
        }
        /* The CRT's copy too, which getenv reads in this process. */
        _putenv_s(name, eq ? eq + 1 : "");
#else
        if (eq ? setenv(name, eq + 1, 1) : unsetenv(name)) {
            snprintf(why, n, "setting %s failed: %s", name, strerror(errno));
            return -1;
        }
#endif
    }
    return 0;
}

#if defined(__ANDROID__) || (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE)

/* An app's process belongs to the system there: no exec over it. */
int recomp_relaunch_parent_token(char *out, size_t n)
{
    if (n)
        out[0] = 0;
    return 0;
}

void recomp_relaunch_wait_parent(const char *token, unsigned ms)
{
    (void)token;
    (void)ms;
}

int recomp_relaunch(const char *const *env, void (*before)(void), char *why, size_t n)
{
    (void)env;
    (void)before;
    snprintf(why, n, "this platform cannot restart the game itself; close and open it");
    return -1;
}

#elif defined(_WIN32)

static uint64_t process_created(HANDLE h)
{
    FILETIME c, e, k, u;
    if (!GetProcessTimes(h, &c, &e, &k, &u))
        return 0;
    return (uint64_t)c.dwHighDateTime << 32 | c.dwLowDateTime;
}

int recomp_relaunch_parent_token(char *out, size_t n)
{
    int w = snprintf(out, n, "%lu:%llu", (unsigned long)GetCurrentProcessId(),
                     (unsigned long long)process_created(GetCurrentProcess()));
    return w > 0 && (size_t)w < n;
}

void recomp_relaunch_wait_parent(const char *token, unsigned ms)
{
    unsigned long pid;
    unsigned long long created;
    HANDLE h;
    DWORD rc;
    if (!token || sscanf(token, "%lu:%llu", &pid, &created) != 2)
        return;
    h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h)
        return;                 /* gone already */
    /* A reused pid is another process: its start time differs. */
    if (process_created(h) != created) {
        CloseHandle(h);
        return;
    }
    {
        ULONGLONG t0 = GetTickCount64();
        rc = WaitForSingleObject(h, ms);
        CloseHandle(h);
        if (rc == WAIT_TIMEOUT)
            fprintf(stderr, "[RELAUNCH] the game being replaced (pid %lu) is still running after"
                    " %u ms; going on\n", pid, ms);
        else
            fprintf(stderr, "[RELAUNCH] waited %llu ms for the game being replaced (pid %lu)"
                    " to close\n", (unsigned long long)(GetTickCount64() - t0), pid);
    }
}

int recomp_relaunch(const char *const *env, void (*before)(void), char *why, size_t n)
{
    wchar_t exe[MAX_PATH * 2];
    const wchar_t *line = GetCommandLineW();
    wchar_t *cmd;
    size_t len;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD got;

    got = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof exe / sizeof exe[0]));
    if (!got || got >= sizeof exe / sizeof exe[0]) {
        snprintf(why, n, "the executable's path is not known");
        return -1;
    }
    len = wcslen(line);
    cmd = (wchar_t *)malloc((len + 1) * sizeof *cmd);   /* CreateProcessW writes it */
    if (!cmd) {
        snprintf(why, n, "out of memory");
        return -1;
    }
    memcpy(cmd, line, (len + 1) * sizeof *cmd);
    if (apply_env(env, why, n)) {
        free(cmd);
        return -1;
    }
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    /* Started at once (a suspended child would be orphaned, held for
     * good, if this process died before resuming it). The caller passes
     * recomp_relaunch_parent_token in env, and the new game waits on this
     * one (recomp_relaunch_wait_parent) before it takes the port or the
     * files. A failed start has shut nothing down. */
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        snprintf(why, n, "CreateProcess failed (%lu)", (unsigned long)GetLastError());
        free(cmd);
        return -1;
    }
    free(cmd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (before)
        before();
    fflush(NULL);
    ExitProcess(0);
    return 0;
}

#else

/* argv as this process got it. */
static char **own_argv(char *buf, size_t cap, char **slots, size_t nslots)
{
#if defined(__APPLE__)
    (void)buf;
    (void)cap;
    (void)slots;
    (void)nslots;
    return *_NSGetArgv();
#else
    /* /proc/self/cmdline: NUL-separated arguments. */
    FILE *f = fopen("/proc/self/cmdline", "rb");
    size_t len, k = 0;
    if (!f)
        return NULL;
    len = fread(buf, 1, cap - 1, f);
    fclose(f);
    if (!len || len >= cap - 1)
        return NULL;
    buf[len] = 0;
    for (size_t i = 0; i < len && k + 1 < nslots; i += strlen(buf + i) + 1)
        slots[k++] = buf + i;
    slots[k] = NULL;
    return k ? slots : NULL;
#endif
}

static int own_exe(char *out, size_t cap)
{
#if defined(__APPLE__)
    char raw[PATH_MAX];
    uint32_t sz = sizeof raw;
    if (_NSGetExecutablePath(raw, &sz) != 0)
        return 0;
    if (!realpath(raw, out)) {
        if (strlen(raw) >= cap)
            return 0;
        strcpy(out, raw);
    }
    return 1;
#else
    ssize_t r = readlink("/proc/self/exe", out, cap - 1);
    if (r <= 0)
        return 0;
    out[r] = 0;
    return 1;
#endif
}

static void cloexec_fd(int fd)
{
    int fl = fcntl(fd, F_GETFD);
    if (fl >= 0)
        fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

/* A socket, an audio device or a lock file must not live on in the new
 * image: the host's port would stay bound, for one. */
static void cloexec_all(void)
{
    struct rlimit rl;
    long top = 1024;
#if defined(__linux__) && defined(SYS_close_range)
    /* Linux 5.11+: one call. ENOSYS or EINVAL on an older kernel falls
     * through to the loop. */
    if (syscall(SYS_close_range, 3u, ~0u, 4u /* CLOSE_RANGE_CLOEXEC */) == 0)
        return;
#endif
#if defined(__APPLE__)
    {
        /* The open ones, from /dev/fd, collected first: the walk's own
         * descriptor must not be marked under it. */
        int fds[1024], nfd = 0, own;
        DIR *d = opendir("/dev/fd");
        struct dirent *e;
        if (d) {
            own = dirfd(d);
            while ((e = readdir(d)) != NULL && nfd < (int)(sizeof fds / sizeof fds[0])) {
                char *end;
                long fd = strtol(e->d_name, &end, 10);
                if (*end == 0 && end != e->d_name && fd > 2 && fd != own)
                    fds[nfd++] = (int)fd;
            }
            closedir(d);
            if (nfd < (int)(sizeof fds / sizeof fds[0])) {
                for (int i = 0; i < nfd; i++)
                    cloexec_fd(fds[i]);
                return;
            }
        }
    }
#endif
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY
            && rl.rlim_cur < 65536)
        top = (long)rl.rlim_cur;
    for (long fd = 3; fd < top; fd++)
        cloexec_fd((int)fd);
}

/* exec keeps the pid and drops the old image: nothing to wait for. */
int recomp_relaunch_parent_token(char *out, size_t n)
{
    if (n)
        out[0] = 0;
    return 0;
}

void recomp_relaunch_wait_parent(const char *token, unsigned ms)
{
    (void)token;
    (void)ms;
}

int recomp_relaunch(const char *const *env, void (*before)(void), char *why, size_t n)
{
    static char buf[65536];
    static char *slots[512];
    char exe[PATH_MAX];
    char **argv;

    if (!own_exe(exe, sizeof exe)) {
        snprintf(why, n, "the executable's path is not known");
        return -1;
    }
    if (access(exe, X_OK) != 0) {
        snprintf(why, n, "%s cannot be run: %s", exe, strerror(errno));
        return -1;
    }
    argv = own_argv(buf, sizeof buf, slots, sizeof slots / sizeof slots[0]);
    if (!argv) {
        snprintf(why, n, "the command line is not known");
        return -1;
    }
    if (apply_env(env, why, n))
        return -1;
    /* Everything is known: only now does this game shut down. */
    if (before)
        before();
    cloexec_all();
    fflush(NULL);
    execv(exe, argv);
    snprintf(why, n, "exec %s failed: %s", exe, strerror(errno));
    return -1;
}

#endif
