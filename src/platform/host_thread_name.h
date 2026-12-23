/*
 * host_thread_name.h - name the calling host thread for debuggers and profilers
 *
 * The runtime runs up to a dozen threads beside the title's own: the
 * pushbuffer executor, the kernel timer, the APU frame, the window. Named, a
 * profiler, a debugger or `top -H` shows which one is busy without symbols.
 *
 * Keep names to 15 characters: Linux refuses or cuts longer ones.
 */
#ifndef XBOX_HOST_THREAD_NAME_H
#define XBOX_HOST_THREAD_NAME_H

#if defined(_WIN32)
#include <windows.h>

static inline void xbox_HostThreadName(const char *name)
{
    /* Windows 10 1607 and later: looked up, so older systems still start. */
    typedef HRESULT (WINAPI *set_description_fn)(HANDLE, const wchar_t *);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    set_description_fn set = k32 ? (set_description_fn)(void (*)(void))
        GetProcAddress(k32, "SetThreadDescription") : NULL;
    wchar_t wide[16];
    int i;

    if (!set)
        return;
    for (i = 0; i < 15 && name[i]; i++)
        wide[i] = (wchar_t)(unsigned char)name[i];
    wide[i] = 0;
    set(GetCurrentThread(), wide);
}
#elif defined(__linux__)
#include <sys/prctl.h>

static inline void xbox_HostThreadName(const char *name)
{
    prctl(PR_SET_NAME, name, 0, 0, 0);
}
#elif defined(__APPLE__)
#include <pthread.h>

static inline void xbox_HostThreadName(const char *name)
{
    pthread_setname_np(name);
}
#else
static inline void xbox_HostThreadName(const char *name) { (void)name; }
#endif

#endif /* XBOX_HOST_THREAD_NAME_H */
