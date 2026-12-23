/* The runtime's host threads carry their role as a name, so a profiler or a
 * debugger shows which one is busy.
 *
 * Starts a guest thread and the APU, then lists the names of this process's
 * threads as the host reports them. The main thread keeps its own. */
#if !defined(_WIN32)
#define _GNU_SOURCE
#endif
#include "kernel/kernel.h"
#include "apu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <tlhelp32.h>
#elif defined(__linux__)
#include <dirent.h>
#endif

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

int  xa2_init(void)            { return 1; }
void xa2_shutdown(void)        {}
int  xa2_is_active(void)       { return 1; }
int  xa2_get_buffer_size(void) { return 512; }
int  xa2_get_buffer_count(void) { return 4; }
unsigned xa2_underruns(void)   { return 0; }
int  xa2_queued_samples(void)  { return 0; }
uint64_t xa2_samples_played(void) { return 0; }
void xa2_expect_drain(void)    {}
int  xa2_submit_samples(const int16_t *s, int n) { (void)s; (void)n; return 1; }

static char s_names[64][64];
static int s_count;

/* 0 where this host offers no list of names. */
static int list_names(void)
{
    s_count = 0;
#if defined(_WIN32)
    typedef HRESULT (WINAPI *get_fn)(HANDLE, wchar_t **);
    get_fn get = (get_fn)(void (*)(void))GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    HANDLE snap;
    THREADENTRY32 e;
    BOOL more;

    if (!get)
        return 0;
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    e.dwSize = sizeof e;
    for (more = Thread32First(snap, &e); more; more = Thread32Next(snap, &e)) {
        wchar_t *w = NULL;
        HANDLE t;
        if (e.th32OwnerProcessID != GetCurrentProcessId() || s_count == 64)
            continue;
        t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, e.th32ThreadID);
        if (t && SUCCEEDED(get(t, &w)) && w) {
            snprintf(s_names[s_count++], sizeof s_names[0], "%ls", w);
            LocalFree(w);
        }
        if (t)
            CloseHandle(t);
    }
    CloseHandle(snap);
    return 1;
#elif defined(__linux__)
    DIR *d = opendir("/proc/self/task");
    struct dirent *e;

    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL && s_count < 64) {
        char path[300];
        FILE *f;
        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof path, "/proc/self/task/%s/comm", e->d_name);
        f = fopen(path, "r");
        if (f && fgets(s_names[s_count], sizeof s_names[0], f)) {
            s_names[s_count][strcspn(s_names[s_count], "\n")] = 0;
            s_count++;
        }
        if (f)
            fclose(f);
    }
    closedir(d);
    return 1;
#else
    return 0;
#endif
}

static int has(const char *name)
{
    int i;
    for (i = 0; i < s_count; i++)
        if (strcmp(s_names[i], name) == 0)
            return 1;
    return 0;
}

static volatile int s_stop;

static VOID __stdcall routine(PVOID context)
{
    (void)context;
    while (!s_stop)
        Sleep(1);
}

int main(void)
{
    static const char *const want[] = { "guest", "apu-frame" };
    uint8_t *ram = calloc(1, 256u << 10);
    MCPXAPUState *apu = mcpx_apu_init_standalone(ram);
    HANDLE thread = NULL;
    int i, tries, fail = 0;

    /* 1 MB: the runtime's thread-local data alone outgrows a 64 KB stack
     * where the two share a mapping (glibc). */
    if (!apu || xbox_PsCreateSystemThreadEx(&thread, 0, 1u << 20, 0, NULL, NULL,
                                            NULL, FALSE, FALSE, routine) != 0) {
        printf("FAIL cannot start the threads\n");
        return 1;
    }
    /* Each thread names itself: give it a moment to get there. */
    for (tries = 0; tries < 200; tries++) {
        if (!list_names()) {
            printf("no thread names on this host: skipped\n");
            return 0;
        }
        if (has(want[0]) && has(want[1]))
            break;
        Sleep(10);
    }
    printf("threads:");
    for (i = 0; i < s_count; i++)
        printf(" [%s]", s_names[i]);
    printf("\n");
    for (i = 0; i < 2; i++) {
        int ok = has(want[i]);
        printf("  a thread named %-12s %s\n", want[i], ok ? "PASS" : "FAIL");
        fail |= !ok;
    }
    s_stop = 1;
    WaitForSingleObject(thread, INFINITE);
    mcpx_apu_shutdown(apu);
    return fail;
}
