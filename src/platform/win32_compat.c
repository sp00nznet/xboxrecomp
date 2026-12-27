/*
 * win32_compat.c - POSIX implementation of generic Win32 host primitives.
 *
 * See win32_compat.h. This is deliberately a *generic* OS-primitive layer
 * (threads/events/mutexes/atomics/heap/timers) -- it carries no Xbox
 * semantics. The Xbox kernel HLE in src/kernel builds on top of it.
 *
 * POSIX (Linux/MacOS) only.
 */

#if !defined(_WIN32)

/* Enable memfd_create, MAP_FIXED_NOREPLACE, timegm. Must precede all #includes. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Darwin: exposes memset_s, its explicit_bzero equivalent. */
#define __STDC_WANT_LIB_EXT1__ 1

#include "win32_compat.h"
#include "host_thread.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <time.h>
#include <signal.h>
#include <errno.h>
#include <unistd.h>
#include <sched.h>
#include <fenv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <limits.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <mach/mach.h>
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
/* The iOS SDK refuses <mach/mach_vm.h> outright (#error "unsupported"). On a
 * 64-bit task vm_map is the same call with vm_address_t, which is 64 bits on
 * arm64, so VM_FLAGS_FIXED keeps its refuse-rather-than-displace meaning. */
#include <mach/vm_map.h>
#define mach_vm_map(task, addr, size, mask, flags, obj, off, copy, cur, max, inh) \
    vm_map((task), (vm_address_t *)(addr), (vm_size_t)(size), (mask), (flags), \
           (obj), (vm_offset_t)(off), (copy), (cur), (max), (inh))
#else
#include <mach/mach_vm.h>
#endif
#else
#include <sys/sysinfo.h>
#endif
#if defined(__ANDROID__)
/* ASharedMemory: the guest RAM's backing when memfd_create is refused. */
#include <android/sharedmem.h>
#endif

#if defined(__ANDROID__)
/* bionic has no pthread_[gs]etaffinity_np; sched_[gs]etaffinity on the
 * thread's kernel id is the same call. */
#define pthread_setaffinity_np(th, n, set) \
    (sched_setaffinity(pthread_gettid_np(th), (n), (set)) == 0 ? 0 : errno)
#define pthread_getaffinity_np(th, n, set) \
    (sched_getaffinity(pthread_gettid_np(th), (n), (set)) == 0 ? 0 : errno)
#endif

/* ===================================================================== */
/* Last-error (thread-local)                                             */
/* ===================================================================== */

static __thread DWORD t_last_error = 0;

DWORD GetLastError(void)            { return t_last_error; }
VOID  SetLastError(DWORD code)      { t_last_error = code; }

/* ===================================================================== */
/* Interlocked atomics                                                   */
/* ===================================================================== */

LONG InterlockedIncrement(volatile LONG *p)        { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
LONG InterlockedDecrement(volatile LONG *p)        { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
LONG InterlockedExchange(volatile LONG *p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
LONG InterlockedExchangeAdd(volatile LONG *p, LONG v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
LONG InterlockedAnd(volatile LONG *p, LONG v)      { return __atomic_fetch_and(p, v, __ATOMIC_SEQ_CST); }
LONG InterlockedOr(volatile LONG *p, LONG v)       { return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST); }

LONG InterlockedCompareExchange(volatile LONG *p, LONG xchg, LONG cmp)
{
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}

LONGLONG InterlockedCompareExchange64(volatile LONGLONG *p, LONGLONG xchg, LONGLONG cmp)
{
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}

PVOID InterlockedCompareExchangePointer(PVOID volatile *p, PVOID xchg, PVOID cmp)
{
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}

/* ===================================================================== */
/* Critical sections (recursive pthread mutex)                           */
/* ===================================================================== */

VOID InitializeCriticalSection(LPCRITICAL_SECTION cs)
{
    memset(cs, 0, sizeof(*cs));
    pthread_mutex_t *m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
    cs->LockSemaphore = m;
}

VOID InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD spin)
{
    InitializeCriticalSection(cs);
    cs->SpinCount = spin;
}

VOID EnterCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs->LockSemaphore) InitializeCriticalSection(cs);
    pthread_mutex_lock((pthread_mutex_t *)cs->LockSemaphore);
    cs->RecursionCount++;
}

VOID LeaveCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs->LockSemaphore) return;
    cs->RecursionCount--;
    pthread_mutex_unlock((pthread_mutex_t *)cs->LockSemaphore);
}

BOOL TryEnterCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs->LockSemaphore) InitializeCriticalSection(cs);
    if (pthread_mutex_trylock((pthread_mutex_t *)cs->LockSemaphore) == 0) {
        cs->RecursionCount++;
        return TRUE;
    }
    return FALSE;
}

VOID DeleteCriticalSection(LPCRITICAL_SECTION cs)
{
    if (cs->LockSemaphore) {
        pthread_mutex_destroy((pthread_mutex_t *)cs->LockSemaphore);
        free(cs->LockSemaphore);
        cs->LockSemaphore = NULL;
    }
}

/* ===================================================================== */
/* Slim reader/writer locks                                              */
/* ===================================================================== */

/* An SRWLOCK is usable straight from SRWLOCK_INIT, so the pthread_rwlock_t
 * behind it has to appear on first use. Unlike the condition variables below
 * -- whose lazy init is covered by the caller holding the paired CRITICAL
 * SECTION -- an SRWLOCK is by definition taken from several threads at once
 * with nothing else held, so first use genuinely races. Serialise just that:
 * once Ptr is published, every acquire is a plain atomic load. */
static pthread_rwlock_t *srw_lazy_init(PSRWLOCK lock)
{
    pthread_rwlock_t *rw = __atomic_load_n((pthread_rwlock_t **)&lock->Ptr,
                                           __ATOMIC_ACQUIRE);
    if (!rw) {
        static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&init_lock);
        rw = (pthread_rwlock_t *)lock->Ptr;
        if (!rw) {
            rw = (pthread_rwlock_t *)malloc(sizeof(*rw));
            pthread_rwlock_init(rw, NULL);
            __atomic_store_n((pthread_rwlock_t **)&lock->Ptr, rw, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&init_lock);
    }
    return rw;
}

VOID InitializeSRWLock(PSRWLOCK lock)
{
    lock->Ptr = NULL;
    srw_lazy_init(lock);
}

VOID AcquireSRWLockShared(PSRWLOCK lock)     { pthread_rwlock_rdlock(srw_lazy_init(lock)); }
VOID ReleaseSRWLockShared(PSRWLOCK lock)     { pthread_rwlock_unlock(srw_lazy_init(lock)); }
VOID AcquireSRWLockExclusive(PSRWLOCK lock)  { pthread_rwlock_wrlock(srw_lazy_init(lock)); }
VOID ReleaseSRWLockExclusive(PSRWLOCK lock)  { pthread_rwlock_unlock(srw_lazy_init(lock)); }

/* ===================================================================== */
/* One-time initialisation                                               */
/* ===================================================================== */

/* Win32 semantics: the callback runs at most once for a given INIT_ONCE, and
 * a callback returning FALSE leaves it un-run so a later call retries. Ptr
 * doubles as the "done" flag. One global mutex covers every INIT_ONCE --
 * initialisation is rare, and the fast path never touches it. */
BOOL InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN fn, PVOID param, PVOID *context)
{
    static pthread_mutex_t once_lock = PTHREAD_MUTEX_INITIALIZER;

    if (__atomic_load_n(&once->Ptr, __ATOMIC_ACQUIRE))
        return TRUE;

    pthread_mutex_lock(&once_lock);
    BOOL ok = TRUE;
    if (!once->Ptr) {
        ok = fn(once, param, context);
        if (ok)
            __atomic_store_n(&once->Ptr, (PVOID)1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&once_lock);
    return ok;
}

/* ===================================================================== */
/* Condition variables (paired with a CRITICAL_SECTION)                  */
/* ===================================================================== */

/* Forward decl; the definition lives further down with the wait helpers. */
static void deadline_from_ms(DWORD ms, struct timespec *ts);

static void cv_lazy_init(PCONDITION_VARIABLE cv)
{
    if (!cv->Ptr) {
        pthread_cond_t *c = (pthread_cond_t *)malloc(sizeof(pthread_cond_t));
        pthread_cond_init(c, NULL);
        /* Race window OK for typical Win32 usage (the CS is held). */
        cv->Ptr = c;
    }
}

VOID InitializeConditionVariable(PCONDITION_VARIABLE cv)
{
    cv->Ptr = NULL;
    cv_lazy_init(cv);
}

BOOL SleepConditionVariableCS(PCONDITION_VARIABLE cv, PCRITICAL_SECTION cs, DWORD ms)
{
    cv_lazy_init(cv);
    if (!cs->LockSemaphore) InitializeCriticalSection(cs);
    pthread_cond_t  *c = (pthread_cond_t  *)cv->Ptr;
    pthread_mutex_t *m = (pthread_mutex_t *)cs->LockSemaphore;
    if (ms == INFINITE) {
        pthread_cond_wait(c, m);
        return TRUE;
    }
    struct timespec ts;
    deadline_from_ms(ms, &ts);
    int rc = pthread_cond_timedwait(c, m, &ts);
    if (rc == ETIMEDOUT) { SetLastError(WAIT_TIMEOUT); return FALSE; }
    return TRUE;
}

VOID WakeConditionVariable(PCONDITION_VARIABLE cv)
{
    cv_lazy_init(cv);
    pthread_cond_signal((pthread_cond_t *)cv->Ptr);
}

VOID WakeAllConditionVariable(PCONDITION_VARIABLE cv)
{
    cv_lazy_init(cv);
    pthread_cond_broadcast((pthread_cond_t *)cv->Ptr);
}

/* ===================================================================== */
/* Waitable kernel objects                                               */
/* ===================================================================== */

typedef enum { K_EVENT, K_SEM, K_MUTEX, K_THREAD, K_TIMER, K_HEAP,
               K_FILEMAP, K_FILE, K_WAITABLE_TIMER } w32_kind;

#define W32_MAX_APC 16

typedef struct w32_object {
    w32_kind        kind;
    LONG            refcount;
    uint32_t        handle_id;   /* its slot in the handle table, (slot+1)*4 */
    pthread_mutex_t lock;
    pthread_cond_t  cond;

    /* event */
    int             signaled;
    int             manual_reset;
    unsigned        set_gen;        /* SetEvent/PulseEvent count */
    int             release_on_set; /* see w32_event_release_on_set */
    /* An abort event of w32_wait_abortable: the object its thread waits on
     * now (a reference held), whose waiters a set must wake. */
    struct w32_object *abort_wait;

    /* semaphore */
    long            sem_count;
    long            sem_max;

    /* mutex */
    DWORD           mtx_owner;
    int             mtx_recursion;

    /* thread */
    pthread_t       thread;
    int             thread_joinable;
    DWORD           tid;
    int             exited;
    DWORD           exit_code;
    int             suspend_count;
    pthread_cond_t  gate;
    LPTHREAD_START_ROUTINE start;
    LPVOID          start_param;
    int             priority;
    PAPCFUNC        apc_func[W32_MAX_APC];
    ULONG_PTR       apc_data[W32_MAX_APC];
    int             apc_count;

    /* timer-queue timer */
    int             timer_cancel;
    DWORD           timer_due;
    DWORD           timer_period;
    WAITORTIMERCALLBACK timer_cb;
    PVOID           timer_param;

    /* waitable timer */
    int             waitable_manual_reset;
    struct timespec waitable_due_time;
    int             waitable_triggered;
    int             waitable_armed;
    LONG            waitable_period_ms;   /* > 0: re-arms itself after each expiry */

    /* file mapping / fd-backed file handle */
    int             fd;
    SIZE_T          map_size;
    char           *file_path;
#if defined(__APPLE__)
    /* Named memory entry backing a file mapping when shm_open is unavailable
     * (fd is then -1); MACH_PORT_NULL otherwise. */
    mach_port_t     mem_entry;
#endif
#if defined(__ANDROID__)
    /* The fd is an ASharedMemory region (memfd_create refused), not a memfd. */
    int             ashmem;
#endif
} w32_object;

/* pseudo handles for "current thread"/"current process" */
#define PSEUDO_CURRENT_PROCESS ((HANDLE)(LONG_PTR)-1)
#define PSEUDO_CURRENT_THREAD  ((HANDLE)(LONG_PTR)-2)

/*
 * A HANDLE is an index into this table, not the object's address.
 *
 * The guest is 32-bit code: every handle it receives is stored in a 32-bit
 * slot and handed back later, which the kernel bridge does literally --
 * `sp[1] = (uint32_t)(uintptr_t)h`. Returning the w32_object pointer means
 * handing out values like 0x1038dffd0, because macOS heap allocations sit
 * above 4 GB. The guest keeps the low half, gives it back, and the shim
 * dereferences an address that was never an object: a SIGSEGV with nothing
 * to say it came from a truncated handle.
 *
 * Windows has no such problem -- a Win32 HANDLE is an index into the process
 * handle table, small even in a 64-bit process, which is why handles are
 * documented as 32-bit-significant for interop. This is the same trick.
 *
 * Values are HTAB_TAG | (slot + 1) * 4, so no live handle is NULL, -1, -2 or
 * INVALID_HANDLE_VALUE, and all of them fit in 32 bits.
 *
 * The tag is not decoration. A bare (slot + 1) * 4 makes the first handles 4,
 * 8, 12 -- and the kernel bridge turns any guest word it does not recognise
 * into a HANDLE by cast (bridge_resolve_handle's "untagged: synthetic/dummy
 * handle" path). A title passing a small bogus value would then land on a live
 * object and quietly operate on someone else's event, where the old pointer
 * handles made it a fault at address 4. The tag keeps the two apart, and is
 * distinct from the bridge's own 0x48000000 token tag so neither is mistaken
 * for the other. */
#define HTAB_TAG    0x5A000000u
#define HTAB_MASK   0x00FFFFFFu
#define HTAB_STRIDE 4u

static w32_object    **s_htab;
static uint32_t        s_htab_len;
static pthread_mutex_t s_htab_lock = PTHREAD_MUTEX_INITIALIZER;

/* Register o and return its handle. Idempotent: an object keeps one id for
 * its lifetime, so DuplicateHandle and repeated GetCurrentThread() agree. */
static HANDLE obj_handle(w32_object *o)
{
    uint32_t slot;
    HANDLE h;

    if (!o) return NULL;
    pthread_mutex_lock(&s_htab_lock);
    if (o->handle_id) {
        HANDLE existing = (HANDLE)(uintptr_t)o->handle_id;
        pthread_mutex_unlock(&s_htab_lock);
        return existing;
    }
    for (slot = 0; slot < s_htab_len; slot++)
        if (!s_htab[slot]) break;
    if (slot == s_htab_len) {
        uint32_t grown = s_htab_len ? s_htab_len * 2 : 256;
        w32_object **t = (w32_object **)realloc(s_htab, grown * sizeof *t);
        if (!t) { pthread_mutex_unlock(&s_htab_lock); return NULL; }
        memset(t + s_htab_len, 0, (grown - s_htab_len) * sizeof *t);
        s_htab = t;
        s_htab_len = grown;
    }
    s_htab[slot] = o;
    o->handle_id = HTAB_TAG | ((slot + 1) * HTAB_STRIDE);
    h = (HANDLE)(uintptr_t)o->handle_id;
    pthread_mutex_unlock(&s_htab_lock);
    return h;
}

/* The inverse. NULL for anything that is not a live handle, which is what
 * callers already expect from a bad one. */
static w32_object *obj_from_handle(HANDLE h)
{
    uintptr_t v = (uintptr_t)h;
    uint32_t slot;
    w32_object *o;

    if ((v & ~(uintptr_t)0xFFFFFFFFu) != 0) return NULL;   /* not a handle id */
    if (((uint32_t)v & ~HTAB_MASK) != HTAB_TAG) return NULL;
    v &= HTAB_MASK;
    if (!v || v % HTAB_STRIDE) return NULL;
    slot = (uint32_t)(v / HTAB_STRIDE) - 1;
    pthread_mutex_lock(&s_htab_lock);
    o = (slot < s_htab_len) ? s_htab[slot] : NULL;
    pthread_mutex_unlock(&s_htab_lock);
    return o;
}

static void obj_unregister(w32_object *o)
{
    uint32_t slot;

    if (!o || !o->handle_id) return;
    pthread_mutex_lock(&s_htab_lock);
    slot = (o->handle_id & HTAB_MASK) / HTAB_STRIDE - 1;
    if (slot < s_htab_len && s_htab[slot] == o) s_htab[slot] = NULL;
    o->handle_id = 0;
    pthread_mutex_unlock(&s_htab_lock);
}
#define STILL_ACTIVE 259u

static __thread w32_object *t_self_obj = NULL;
static __thread DWORD       t_tid      = 0;
static volatile LONG        s_next_tid = 1000;

DWORD GetCurrentThreadId(void)
{
    if (t_tid == 0)
        t_tid = (DWORD)InterlockedIncrement(&s_next_tid);
    return t_tid;
}

DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }

/* errno -> the Win32 code a caller would test for. Only the handful that
 * callers actually branch on; everything else is a generic failure. */
static DWORD w32_error_from_errno(int e)
{
    switch (e) {
    case ENOENT:  return ERROR_FILE_NOT_FOUND;
    case EEXIST:  return ERROR_ALREADY_EXISTS;
    case EACCES:
    case EPERM:   return ERROR_ACCESS_DENIED;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case ENOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    default:      return ERROR_GEN_FAILURE;
    }
}

/* ── Directories and the temp path ──────────────────────────────────────
 *
 * Thin enough to be obviously right. A test or a title that wants a
 * scratch directory should not have to bracket itself in #ifdef to get one.
 */
/* Win32 accepts either separator, and callers mix them freely -- the kernel
 * tests build paths as "<posix dir>\\Child". Without this the backslash is
 * just another filename character on POSIX, so the call quietly operates on a
 * sibling with a backslash in its name instead of the child it named. */
static const char *norm_path(const char *in, char *buf, size_t n)
{
    snprintf(buf, n, "%s", in);
    xbox_path_normalize(buf);
    return buf;
}

BOOL CreateDirectoryA(LPCSTR path, LPSECURITY_ATTRIBUTES sa)
{
    (void)sa;
    if (!path) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    char norm[1024];
    if (mkdir(norm_path(path, norm, sizeof norm), 0777) == 0)
        return TRUE;
    /* Win32 reports an existing directory as a failure with this code, and
     * callers test for it rather than treating every failure as fatal. */
    SetLastError(errno == EEXIST ? ERROR_ALREADY_EXISTS
                                 : w32_error_from_errno(errno));
    return FALSE;
}

BOOL RemoveDirectoryA(LPCSTR path)
{
    if (!path) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    char norm[1024];
    if (rmdir(norm_path(path, norm, sizeof norm)) == 0) return TRUE;
    SetLastError(w32_error_from_errno(errno));
    return FALSE;
}

/* Win32 returns the length written and guarantees a trailing separator. */
DWORD GetTempPathA(DWORD buflen, LPSTR buf)
{
    const char *tmp = getenv("TMPDIR");
    size_t n;

    if (!tmp || !*tmp) tmp = "/tmp";
    n = strlen(tmp);
    if (!buf || buflen < n + 2)
        return (DWORD)(n + 2);          /* needed size, including the '/' */
    memcpy(buf, tmp, n);
    if (n && buf[n - 1] != '/') buf[n++] = '/';
    buf[n] = 0;
    return (DWORD)n;
}

DWORD GetFileAttributesA(LPCSTR path)
{
    struct stat st;
    char norm[1024];

    if (!path || stat(norm_path(path, norm, sizeof norm), &st) != 0) {
        SetLastError(w32_error_from_errno(path ? errno : EINVAL));
        return INVALID_FILE_ATTRIBUTES;
    }
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY
                               : FILE_ATTRIBUTE_NORMAL;
}

BOOL DeleteFileA(LPCSTR path)
{
    if (!path) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    char norm[1024];
    if (unlink(norm_path(path, norm, sizeof norm)) == 0) return TRUE;
    SetLastError(w32_error_from_errno(errno));
    return FALSE;
}
HANDLE GetCurrentThread(void)   { return t_self_obj ? obj_handle(t_self_obj) : PSEUDO_CURRENT_THREAD; }
HANDLE GetCurrentProcess(void)  { return PSEUDO_CURRENT_PROCESS; }

/* Live fd-backed file handles, for the out-of-descriptors message
 * (kernel_file.c). The handle table (obj_from_handle) is what keeps a bad
 * guest value from being dereferenced: INVALID_HANDLE_VALUE or a synthetic
 * 0xDEAD0001 used to fault on o->kind (BLiNX 2 on a first boot). */
static volatile LONG s_open_files;

int w32_open_file_handles(void)
{
    return (int)InterlockedCompareExchange(&s_open_files, 0, 0);
}

static w32_object *obj_alloc(w32_kind kind)
{
    w32_object *o = (w32_object *)calloc(1, sizeof(w32_object));
    o->kind     = kind;
    o->refcount = 1;
    pthread_mutex_init(&o->lock, NULL);
    pthread_cond_init(&o->cond, NULL);
    pthread_cond_init(&o->gate, NULL);
    return o;
}

static void obj_release(w32_object *o)
{
    /* obj_from_handle() returns NULL for a handle the table never issued --
     * a stale or invented guest value. Closing one is a no-op, not a fault. */
    if (!o) return;
    if (InterlockedDecrement(&o->refcount) > 0)
        return;
    if (o->kind == K_FILE) {
        if (o->handle_id)
            InterlockedDecrement(&s_open_files);
        if (o->fd >= 0) close(o->fd);
        free(o->file_path);
    } else if (o->kind == K_FILEMAP) {
        if (o->fd >= 0) close(o->fd);
#if defined(__APPLE__)
        if (o->mem_entry != MACH_PORT_NULL)
            mach_port_deallocate(mach_task_self(), o->mem_entry);
#endif
    } else if (o->kind == K_WAITABLE_TIMER) {
        /* Waitable timers: no special cleanup needed */
    }
    /* Before the memory goes: a stale slot would hand a later caller a
     * dangling pointer under a handle that looks live. */
    obj_unregister(o);
    pthread_mutex_destroy(&o->lock);
    pthread_cond_destroy(&o->cond);
    pthread_cond_destroy(&o->gate);
    free(o);
}

/* ---- fd-backed file handle (for the file-I/O HLE) -------------------- */
HANDLE w32_open_handle(int fd, const char *host_path)
{
    w32_object *o = obj_alloc(K_FILE);
    o->fd        = fd;
    o->file_path = host_path ? strdup(host_path) : NULL;
    {
        HANDLE h = obj_handle(o);
        if (!h) {
            /* No table slot: fail the open. The release closes the fd. */
            obj_release(o);
            return NULL;
        }
        InterlockedIncrement(&s_open_files);
        return h;
    }
}

int w32_handle_fd(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    return (o && o->kind == K_FILE) ? o->fd : -1;
}

const char *w32_handle_path(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    return (o && o->kind == K_FILE) ? o->file_path : NULL;
}

void w32_handle_set_path(HANDLE h, const char *host_path)
{
    w32_object *o = obj_from_handle(h);
    char *old;

    if (!o || o->kind != K_FILE) return;
    pthread_mutex_lock(&o->lock);
    old = o->file_path;
    o->file_path = host_path ? strdup(host_path) : NULL;
    pthread_mutex_unlock(&o->lock);
    free(old);
}

#define W32_FD_LIMIT_CAP 65536

/* Raise the soft open-file limit to the hard one, at most W32_FD_LIMIT_CAP.
 *
 * A title may keep a file open for every entry of its Z: cache, as the
 * console's kernel has no per-process limit: one title keeps 363 open for
 * a full cache. macOS gives an app launched from Finder a soft limit of
 * 256, so that title's first boot failed its 247th open (EMFILE). There the
 * hard limit is usually RLIM_INFINITY, which setrlimit may refuse for
 * RLIMIT_NOFILE and which the kernel caps at kern.maxfilesperproc anyway, so
 * the target is that, then OPEN_MAX if even that is refused. Linux hard
 * limits from systemd run from 524288 to about 2^30 in containers, and the
 * raised limit reaches every child too, where select() (FD_SETSIZE) and fd
 * sweeps up to the limit break or crawl. A title needs a few hundred, so the
 * target is capped. Returns 1 when the limit changed, 0 when it was already
 * there, -1 on failure; *after is the limit in force, read back. */
int w32_raise_fd_limit(unsigned long long *before, unsigned long long *after)
{
    struct rlimit rl;
    rlim_t was, want;

    /* 0 until read, so a failed getrlimit is told apart from a limit. */
    if (before) *before = 0;
    if (after)  *after  = 0;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        return -1;
    was = rl.rlim_cur;
    if (before) *before = (unsigned long long)was;
    if (after)  *after  = (unsigned long long)was;
    want = rl.rlim_max;
    if (want == RLIM_INFINITY || want > W32_FD_LIMIT_CAP)
        want = W32_FD_LIMIT_CAP;
#if defined(__APPLE__)
    {
        int per_proc = 0;
        size_t len = sizeof per_proc;
        if (sysctlbyname("kern.maxfilesperproc", &per_proc, &len, NULL, 0) == 0
                && per_proc > 0 && (rlim_t)per_proc < want)
            want = (rlim_t)per_proc;
    }
#endif
    if (want <= was)
        return 0;
    rl.rlim_cur = want;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
#if defined(__APPLE__)
        rl.rlim_cur = OPEN_MAX < rl.rlim_max ? OPEN_MAX : rl.rlim_max;
        if (rl.rlim_cur <= was || setrlimit(RLIMIT_NOFILE, &rl) != 0)
            return -1;
#else
        return -1;
#endif
    }
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        return -1;
    if (after) *after = (unsigned long long)rl.rlim_cur;
    return rl.rlim_cur > was ? 1 : -1;
}

BOOL CloseHandle(HANDLE h)
{
    if (!h || h == PSEUDO_CURRENT_THREAD || h == PSEUDO_CURRENT_PROCESS ||
        h == INVALID_HANDLE_VALUE)
        return TRUE;
    obj_release(obj_from_handle(h));
    return TRUE;
}

BOOL DuplicateHandle(HANDLE srcProc, HANDLE src, HANDLE dstProc, PHANDLE dst,
                     DWORD access, BOOL inherit, DWORD options)
{
    (void)srcProc; (void)dstProc; (void)access; (void)inherit;
    if (!dst) return FALSE;
    if (src == PSEUDO_CURRENT_THREAD)  src = GetCurrentThread();
    if (src == PSEUDO_CURRENT_PROCESS) { *dst = src; return TRUE; }
    if (src == PSEUDO_CURRENT_THREAD || !src) { *dst = src; return TRUE; }
    w32_object *o = obj_from_handle(src);
    if (!o) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    InterlockedIncrement(&o->refcount);
    *dst = src;
    if (options & DUPLICATE_CLOSE_SOURCE)
        obj_release(o);
    return TRUE;
}

/* ---- deadline helper -------------------------------------------------- */
static void deadline_from_ms(DWORD ms, struct timespec *ts)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec  += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

/* Run any pending user-APCs for the calling thread. Returns count run. */
static int drain_apcs(void)
{
    w32_object *o = t_self_obj;
    int run = 0;
    if (!o) return 0;
    pthread_mutex_lock(&o->lock);
    while (o->apc_count > 0) {
        PAPCFUNC  f = o->apc_func[0];
        ULONG_PTR d = o->apc_data[0];
        memmove(o->apc_func, o->apc_func + 1, sizeof(PAPCFUNC) * (o->apc_count - 1));
        memmove(o->apc_data, o->apc_data + 1, sizeof(ULONG_PTR) * (o->apc_count - 1));
        o->apc_count--;
        pthread_mutex_unlock(&o->lock);
        f(d);
        run++;
        pthread_mutex_lock(&o->lock);
    }
    pthread_mutex_unlock(&o->lock);
    return run;
}

static int timespec_before(const struct timespec *a, const struct timespec *b)
{
    return a->tv_sec != b->tv_sec ? a->tv_sec < b->tv_sec : a->tv_nsec < b->tv_nsec;
}

/* Signalled once the due time passes; latched, so a manual-reset timer stays
 * signalled until it is set or cancelled again. Caller holds o->lock. */
static int waitable_due(w32_object *o)
{
    struct timespec now;
    if (o->waitable_triggered) return 1;
    if (!o->waitable_armed) return 0;
    clock_gettime(CLOCK_REALTIME, &now);
    if (timespec_before(&now, &o->waitable_due_time)) return 0;
    o->waitable_triggered = 1;
    return 1;
}

/* w32_wait_abortable's: the abort event is set. Read without its lock;
 * the set wakes the waiter through the waited object's lock (SetEvent). */
static int abort_set(w32_object *ab)
{
    return ab && __atomic_load_n(&ab->signaled, __ATOMIC_ACQUIRE);
}

#define W32_WAIT_ABORTED 0xFFFF0001u

/*
 * Wait on a single object. The object lock must NOT be held.
 * Returns WAIT_OBJECT_0 / WAIT_TIMEOUT, or W32_WAIT_ABORTED once ab (an
 * event, or NULL) is set.
 */
static DWORD wait_single(w32_object *o, DWORD ms, w32_object *ab)
{
    struct timespec ts;
    int timed = (ms != INFINITE);
    if (timed) deadline_from_ms(ms, &ts);

    pthread_mutex_lock(&o->lock);
    DWORD result = WAIT_OBJECT_0;
    unsigned gen0 = o->set_gen;

    for (;;) {
        int ready = 0;
        switch (o->kind) {
        case K_EVENT:
            ready = o->signaled ||
                    (o->release_on_set && o->manual_reset && o->set_gen != gen0);
            break;
        case K_THREAD: ready = o->exited;   break;
        case K_SEM:    ready = (o->sem_count > 0); break;
        case K_MUTEX:
            ready = (o->mtx_owner == 0 || o->mtx_owner == GetCurrentThreadId());
            break;
        case K_WAITABLE_TIMER: ready = waitable_due(o); break;
        default:       ready = 1; break;
        }
        if (ready) break;
        if (abort_set(ab)) { result = W32_WAIT_ABORTED; break; }

        /* An armed timer has its own deadline. Waiting on the caller's alone
         * would sleep straight past the due time, so take whichever comes
         * first and re-test. */
        struct timespec until = ts;
        int bounded = timed;
        if (o->kind == K_WAITABLE_TIMER && o->waitable_armed &&
            (!timed || timespec_before(&o->waitable_due_time, &ts))) {
            until = o->waitable_due_time;
            bounded = 1;
        }
        int rc = bounded ? pthread_cond_timedwait(&o->cond, &o->lock, &until)
                         : pthread_cond_wait(&o->cond, &o->lock);
        if (rc == ETIMEDOUT && timed && !timespec_before(&until, &ts)) {
            result = WAIT_TIMEOUT; break;
        }
    }

    if (result == WAIT_OBJECT_0) {
        switch (o->kind) {
        case K_EVENT: if (!o->manual_reset) o->signaled = 0; break;
        case K_WAITABLE_TIMER:
            if (!o->waitable_manual_reset && o->waitable_period_ms > 0) {
                /* Periodic synchronization timer: the next expiry is one
                 * period after the last due time (on the grid, catching up
                 * if the waiter was late), and it stays armed. */
                struct timespec now;
                clock_gettime(CLOCK_REALTIME, &now);
                do {
                    long long ns = o->waitable_due_time.tv_nsec + (long long)o->waitable_period_ms * 1000000LL;
                    o->waitable_due_time.tv_sec += (time_t)(ns / 1000000000LL);
                    o->waitable_due_time.tv_nsec = (long)(ns % 1000000000LL);
                } while (!timespec_before(&now, &o->waitable_due_time));
                o->waitable_triggered = 0;
            } else if (!o->waitable_manual_reset) {
                o->waitable_triggered = 0; o->waitable_armed = 0;
            }
            break;
        case K_SEM:   o->sem_count--; break;
        case K_MUTEX: o->mtx_owner = GetCurrentThreadId(); o->mtx_recursion++; break;
        default: break;
        }
    }
    pthread_mutex_unlock(&o->lock);
    return result;
}

DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
    if (!h || h == PSEUDO_CURRENT_THREAD || h == PSEUDO_CURRENT_PROCESS)
        return WAIT_OBJECT_0;
    w32_object *o = obj_from_handle(h);
    if (!o) { SetLastError(ERROR_INVALID_HANDLE); return WAIT_FAILED; }
    return wait_single(o, ms, NULL);
}

DWORD WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL alertable)
{
    if (alertable && drain_apcs() > 0)
        return WAIT_IO_COMPLETION;
    return WaitForSingleObject(h, ms);
}

/*
 * WaitForMultipleObjects: polling implementation. Adequate for the light
 * multi-object waits the Xbox kernel HLE issues; not a high-throughput path.
 */
DWORD WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL waitAll, DWORD ms)
{
    return WaitForMultipleObjectsEx(count, handles, waitAll, ms, FALSE);
}

/* A handle the table knows, or one of the pseudo-handles. NULL is not one:
 * the single-object wait answers it as signalled, a convenience for callers
 * that pass an optional event, but Win32 rejects the whole multiple wait for
 * it -- and the kernel's own regression pins that, because a NULL slot means
 * the title named an object the runtime did not resolve. */
static int wait_handle_ok(HANDLE h)
{
    if (h == PSEUDO_CURRENT_THREAD || h == PSEUDO_CURRENT_PROCESS)
        return 1;
    return obj_from_handle(h) != NULL;
}

/* The set generation of a manual-reset event marked by
 * w32_event_release_on_set, or 0 when h is anything else. */
static int marked_event_gen(HANDLE h, unsigned *gen)
{
    w32_object *o = obj_from_handle(h);
    int marked;
    if (!o || o->kind != K_EVENT) return 0;
    pthread_mutex_lock(&o->lock);
    marked = o->release_on_set && o->manual_reset;
    *gen = o->set_gen;
    pthread_mutex_unlock(&o->lock);
    return marked;
}

/* One poll of handle i: ready now, or (marked events) set at any point since
 * the wait began. The poll runs every millisecond, and a set followed by a
 * reset inside one gap would otherwise be lost, as wait_single's generation
 * check prevents for a single-object wait. */
static int multi_ready(HANDLE h, int marked, unsigned gen0)
{
    unsigned gen;
    if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) return 1;
    return marked && marked_event_gen(h, &gen) && gen != gen0;
}

static DWORD wait_multi(DWORD count, const HANDLE *handles, BOOL waitAll,
                        DWORD ms, BOOL alertable, w32_object *ab)
{
    struct timespec ts;
    int timed = (ms != INFINITE);
    /* MAXIMUM_WAIT_OBJECTS; handles past it just go without the snapshot. */
    unsigned gen0[64];
    int marked[64];
    DWORD snap = count < 64 ? count : 64;
    DWORD k;

    /* Win32 rejects the whole call when any handle is not one, before waiting
     * on any of them. Polling each with a zero timeout instead -- which is how
     * the loop below asks -- never reports a bad handle as anything but "not
     * signalled", so the call used to sit out its timeout and answer
     * STATUS_TIMEOUT where a title expects STATUS_UNSUCCESSFUL. A title that
     * reads a timeout as "not yet" retries forever. */
    if (!handles && count)
        { SetLastError(ERROR_INVALID_HANDLE); return WAIT_FAILED; }
    for (k = 0; k < count; k++)
        if (!wait_handle_ok(handles[k]))
            { SetLastError(ERROR_INVALID_HANDLE); return WAIT_FAILED; }

    if (timed) deadline_from_ms(ms, &ts);
    for (DWORD i = 0; i < snap; i++)
        marked[i] = marked_event_gen(handles[i], &gen0[i]);

    for (;;) {
        if (alertable && drain_apcs() > 0)
            return WAIT_IO_COMPLETION;

        if (waitAll) {
            DWORD got = 0;
            for (DWORD i = 0; i < count; i++)
                if (multi_ready(handles[i], i < snap && marked[i],
                                i < snap ? gen0[i] : 0)) got++;
            if (got == count) return WAIT_OBJECT_0;
        } else {
            for (DWORD i = 0; i < count; i++)
                if (multi_ready(handles[i], i < snap && marked[i],
                                i < snap ? gen0[i] : 0))
                    return WAIT_OBJECT_0 + i;
        }

        if (timed) {
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            if (now.tv_sec > ts.tv_sec ||
                (now.tv_sec == ts.tv_sec && now.tv_nsec >= ts.tv_nsec))
                return WAIT_TIMEOUT;
        }
        if (abort_set(ab))
            return WAIT_OBJECT_0 + count;
        usleep(1000);
    }
}

DWORD WaitForMultipleObjectsEx(DWORD count, const HANDLE *handles, BOOL waitAll,
                               DWORD ms, BOOL alertable)
{
    return wait_multi(count, handles, waitAll, ms, alertable, NULL);
}

/* A wait that also ends, as index count, when abort_ev is set: what Win32
 * gives by adding the event to a WaitAny, for a WaitAll too. The single
 * object waits on its condition variable as before; the event's set wakes
 * it through abort_wait. */
DWORD w32_wait_abortable(HANDLE abort_ev, DWORD count, const HANDLE *handles,
                         BOOL waitAll, DWORD ms, BOOL alertable)
{
    w32_object *ab = obj_from_handle(abort_ev), *o;
    DWORD r;

    if (!ab || ab->kind != K_EVENT)
        ab = NULL;
    if (count != 1)
        return wait_multi(count, handles, waitAll, ms, alertable, ab);
    if (alertable && drain_apcs() > 0)
        return WAIT_IO_COMPLETION;
    if (abort_set(ab))
        return WAIT_OBJECT_0 + 1;
    if (!handles[0] || handles[0] == PSEUDO_CURRENT_THREAD
            || handles[0] == PSEUDO_CURRENT_PROCESS)
        return WAIT_OBJECT_0;
    o = obj_from_handle(handles[0]);
    if (!o) { SetLastError(ERROR_INVALID_HANDLE); return WAIT_FAILED; }
    if (!ab)
        return wait_single(o, ms, NULL);
    pthread_mutex_lock(&ab->lock);
    InterlockedIncrement(&o->refcount);
    ab->abort_wait = o;
    pthread_mutex_unlock(&ab->lock);
    r = wait_single(o, ms, ab);
    pthread_mutex_lock(&ab->lock);
    ab->abort_wait = NULL;
    pthread_mutex_unlock(&ab->lock);
    obj_release(o);
    return r == W32_WAIT_ABORTED ? WAIT_OBJECT_0 + 1 : r;
}

/* ===================================================================== */
/* Events                                                                */
/* ===================================================================== */

HANDLE CreateEventA(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, BOOL initialState, LPCSTR name)
{
    (void)sa; (void)name;
    w32_object *o = obj_alloc(K_EVENT);
    o->manual_reset = manualReset ? 1 : 0;
    o->signaled     = initialState ? 1 : 0;
    return obj_handle(o);
}
HANDLE CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, BOOL initialState, LPCWSTR name)
{
    (void)name;
    return CreateEventA(sa, manualReset, initialState, NULL);
}

BOOL SetEvent(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_EVENT) return FALSE;
    pthread_mutex_lock(&o->lock);
    __atomic_store_n(&o->signaled, 1, __ATOMIC_RELEASE);
    o->set_gen++;
    pthread_cond_broadcast(&o->cond);
    /* An abort event: its thread re-reads it under the lock of the object
     * it waits on, so wake that one's waiters too. */
    if (o->abort_wait) {
        w32_object *t = o->abort_wait;
        pthread_mutex_lock(&t->lock);
        pthread_cond_broadcast(&t->cond);
        pthread_mutex_unlock(&t->lock);
    }
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

BOOL ResetEvent(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_EVENT) return FALSE;
    pthread_mutex_lock(&o->lock);
    o->signaled = 0;
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* Win32 and the NT kernel release every waiter of a manual-reset event when
 * it is set, there and then. Here a waiter only wakes from the condition
 * variable later and re-reads `signaled`, so a reset in between -- by the
 * first waiter to run, typically -- sends the others back to sleep with the
 * set lost. XDK D3D's BlockUntilVerticalBlank does exactly that: it writes 0
 * to the vblank event's SignalState before each wait, so of two threads
 * waiting on vblank one runs every frame and the other never does (JSRF's
 * CRI file server thread). Marked events count a set that happened during the
 * wait as satisfying it, as the kernel does. Opt-in per event so the shared
 * shim's behaviour changes only where the kernel layer asks for it. */
void w32_event_release_on_set(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_EVENT) return;
    pthread_mutex_lock(&o->lock);
    o->release_on_set = 1;
    pthread_mutex_unlock(&o->lock);
}

BOOL PulseEvent(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_EVENT) return FALSE;
    pthread_mutex_lock(&o->lock);
    o->signaled = 1;
    o->set_gen++;
    pthread_cond_broadcast(&o->cond);
    o->signaled = 0;
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* ===================================================================== */
/* Semaphores                                                            */
/* ===================================================================== */

HANDLE CreateSemaphoreA(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCSTR name)
{
    (void)sa; (void)name;
    w32_object *o = obj_alloc(K_SEM);
    o->sem_count = initial;
    o->sem_max   = maximum;
    return obj_handle(o);
}
HANDLE CreateSemaphoreW(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCWSTR name)
{
    (void)name;
    return CreateSemaphoreA(sa, initial, maximum, NULL);
}

BOOL ReleaseSemaphore(HANDLE h, LONG releaseCount, PLONG previousCount)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_SEM) return FALSE;
    pthread_mutex_lock(&o->lock);
    if (previousCount) *previousCount = (LONG)o->sem_count;
    o->sem_count += releaseCount;
    if (o->sem_max && o->sem_count > o->sem_max) o->sem_count = o->sem_max;
    pthread_cond_broadcast(&o->cond);
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* ===================================================================== */
/* Mutexes                                                               */
/* ===================================================================== */

HANDLE CreateMutexA(LPSECURITY_ATTRIBUTES sa, BOOL initialOwner, LPCSTR name)
{
    (void)sa; (void)name;
    w32_object *o = obj_alloc(K_MUTEX);
    if (initialOwner) { o->mtx_owner = GetCurrentThreadId(); o->mtx_recursion = 1; }
    return obj_handle(o);
}
HANDLE CreateMutexW(LPSECURITY_ATTRIBUTES sa, BOOL initialOwner, LPCWSTR name)
{
    (void)name;
    return CreateMutexA(sa, initialOwner, NULL);
}

BOOL ReleaseMutex(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_MUTEX) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    pthread_mutex_lock(&o->lock);
    if (o->mtx_owner != GetCurrentThreadId()) {
        pthread_mutex_unlock(&o->lock);
        SetLastError(ERROR_NOT_OWNER);
        return FALSE;
    }
    if (--o->mtx_recursion <= 0) {
        o->mtx_owner = 0;
        o->mtx_recursion = 0;
        pthread_cond_broadcast(&o->cond);
    }
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* ===================================================================== */
/* Threads                                                               */
/* ===================================================================== */

/* Win32 gives a new thread the process's CPU mask; pthread_create copies
 * the creator's. A guest thread pinned to one core (xbox_GuestThreadPin)
 * would otherwise hand that core to every host thread it creates, the
 * kernel timer thread from KeSetTimer among them. The mask is taken once,
 * from the first thread to ask, before any pin. */
static DWORD_PTR s_process_mask;

static DWORD_PTR process_mask_capture(void)
{
    DWORD_PTR mask = 0;
    DWORD_PTR seen = __atomic_load_n(&s_process_mask, __ATOMIC_ACQUIRE);
    if (seen)
        return seen;
#if defined(__linux__)
    {
        cpu_set_t set;
        int i;
        if (sched_getaffinity(0, sizeof set, &set) == 0)
            for (i = 0; i < (int)(8 * sizeof mask) && i < CPU_SETSIZE; i++)
                if (CPU_ISSET(i, &set))
                    mask |= (DWORD_PTR)1 << i;
    }
#endif
    if (!mask) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n < 1) n = 1;
        if (n >= (long)(8 * sizeof mask)) n = (long)(8 * sizeof mask) - 1;
        mask = ((DWORD_PTR)1 << n) - 1;
    }
    __atomic_store_n(&s_process_mask, mask, __ATOMIC_RELEASE);
    return mask;
}

#if defined(__linux__)
/* The calling thread onto the process mask (host_thread.h), when one was
 * taken: until a thread asks for a pin nobody is narrower than it. */
void xbox_HostThreadUnpin(void)
{
    /* Atomic: any raw pthread thread reads it, the first pin writes it. */
    DWORD_PTR m = __atomic_load_n(&s_process_mask, __ATOMIC_ACQUIRE);

    if (m) {
        cpu_set_t set;
        int i;
        CPU_ZERO(&set);
        for (i = 0; i < (int)(8 * sizeof m) && i < CPU_SETSIZE; i++)
            if (m & ((DWORD_PTR)1 << i))
                CPU_SET(i, &set);
        pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    }
}
#endif

static void *thread_trampoline(void *arg)
{
    w32_object *o = (w32_object *)arg;
    t_self_obj = o;
    t_tid      = o->tid;

    /* The process mask, not the creator's: see process_mask_capture. */
    xbox_HostThreadStart();

    /* CREATE_SUSPENDED gate */
    pthread_mutex_lock(&o->lock);
    while (o->suspend_count > 0)
        pthread_cond_wait(&o->gate, &o->lock);
    pthread_mutex_unlock(&o->lock);

    DWORD rc = o->start ? o->start(o->start_param) : 0;

    pthread_mutex_lock(&o->lock);
    o->exit_code = rc;
    o->exited    = 1;
    o->signaled  = 1;
    pthread_cond_broadcast(&o->cond);
    pthread_mutex_unlock(&o->lock);

    obj_release(o);   /* drop the trampoline's reference */
    return NULL;
}

HANDLE CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stackSize,
                    LPTHREAD_START_ROUTINE start, LPVOID param,
                    DWORD flags, LPDWORD threadId)
{
    (void)sa;
    w32_object *o = obj_alloc(K_THREAD);
    o->start         = start;
    o->start_param   = param;
    o->tid           = (DWORD)InterlockedIncrement(&s_next_tid);
    o->suspend_count = (flags & CREATE_SUSPENDED) ? 1 : 0;
    o->refcount      = 2;   /* one for caller, one for the trampoline */

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (stackSize)
        pthread_attr_setstacksize(&attr, stackSize < 65536 ? 65536 : stackSize);

    if (pthread_create(&o->thread, &attr, thread_trampoline, o) != 0) {
        pthread_attr_destroy(&attr);
        o->refcount = 1;
        obj_release(o);
        SetLastError(8 /* ERROR_NOT_ENOUGH_MEMORY */);
        return NULL;
    }
    pthread_attr_destroy(&attr);
    o->thread_joinable = 1;

    if (threadId) *threadId = o->tid;
    return obj_handle(o);
}

VOID ExitThread(DWORD exitCode)
{
    w32_object *o = t_self_obj;
    if (o) {
        pthread_mutex_lock(&o->lock);
        o->exit_code = exitCode;
        o->exited    = 1;
        o->signaled  = 1;
        pthread_cond_broadcast(&o->cond);
        pthread_mutex_unlock(&o->lock);
        obj_release(o);
    }
    pthread_exit(NULL);
}

BOOL GetExitCodeThread(HANDLE h, LPDWORD exitCode)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_THREAD || !exitCode) return FALSE;
    pthread_mutex_lock(&o->lock);
    *exitCode = o->exited ? o->exit_code : STILL_ACTIVE;
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

DWORD ResumeThread(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_THREAD) return (DWORD)-1;
    pthread_mutex_lock(&o->lock);
    DWORD prev = (DWORD)o->suspend_count;
    if (o->suspend_count > 0 && --o->suspend_count == 0)
        pthread_cond_broadcast(&o->gate);
    pthread_mutex_unlock(&o->lock);
    return prev;
}

DWORD SuspendThread(HANDLE h)
{
    /* POSIX cannot stop another thread at an arbitrary point, so suspending
     * one only counts, for ResumeThread. A thread suspending *itself* is a
     * different matter: it is at a known point, and it parks on the same gate
     * CREATE_SUSPENDED uses until a ResumeThread brings the count to zero.
     * Worker pools idle that way; returning at once turned one title's pool
     * into a suspend/check spin of millions of calls a second. A thread
     * another one suspended parks at its next w32_suspend_point. */
    if (h == PSEUDO_CURRENT_THREAD) h = GetCurrentThread();
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_THREAD)
        return (DWORD)-1;
    pthread_mutex_lock(&o->lock);
    DWORD prev = (DWORD)o->suspend_count;
    o->suspend_count++;
    if (o == t_self_obj)
        while (o->suspend_count > 0)
            pthread_cond_wait(&o->gate, &o->lock);
    pthread_mutex_unlock(&o->lock);
    return prev;
}

int w32_suspend_point(void)
{
    w32_object *o = t_self_obj;
    int parked = 0;

    /* Threads the shim did not create (the host main thread) have no
     * object and no count. */
    if (!o || o->kind != K_THREAD)
        return 0;
    pthread_mutex_lock(&o->lock);
    while (o->suspend_count > 0) {
        parked = 1;
        pthread_cond_wait(&o->gate, &o->lock);
    }
    pthread_mutex_unlock(&o->lock);
    return parked;
}

BOOL TerminateThread(HANDLE h, DWORD exitCode)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_THREAD) return FALSE;
#if defined(__ANDROID__)
    /* bionic has no pthread_cancel: the thread is only marked exited, and
     * keeps running until it returns. No title's boot path calls this. */
    fprintf(stderr, "[W32] TerminateThread(tid %lu): no pthread_cancel on Android;"
                    " marked exited, left running\n", (unsigned long)o->tid);
#else
    pthread_cancel(o->thread);
#endif
    pthread_mutex_lock(&o->lock);
    o->exit_code = exitCode;
    o->exited    = 1;
    o->signaled  = 1;
    pthread_cond_broadcast(&o->cond);
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

BOOL SetThreadPriority(HANDLE h, int priority)
{
    w32_object *o = (h == PSEUDO_CURRENT_THREAD) ? t_self_obj : obj_from_handle(h);
    if (o && o->kind == K_THREAD) o->priority = priority;
    return TRUE;   /* real RT priorities need privileges; tracked only */
}

int GetThreadPriority(HANDLE h)
{
    w32_object *o = (h == PSEUDO_CURRENT_THREAD) ? t_self_obj : obj_from_handle(h);
    return (o && o->kind == K_THREAD) ? o->priority : THREAD_PRIORITY_NORMAL;
}

DWORD_PTR xbox_host_cpus_by_capacity(int big)
{
    DWORD_PTR mask = 0;
#if defined(__linux__)
    unsigned long cap[8 * sizeof(DWORD_PTR)], top = 0;
    int cpu, n = 0;
    for (cpu = 0; cpu < (int)(8 * sizeof mask); cpu++) {
        char path[80];
        FILE *f;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
        if (!(f = fopen(path, "r")))
            break;
        if (fscanf(f, "%lu", &cap[cpu]) != 1)
            cap[cpu] = 0;
        fclose(f);
        if (cap[cpu] > top)
            top = cap[cpu];
        n = cpu + 1;
    }
    for (cpu = 0; cpu < n; cpu++)
        if ((cap[cpu] == top) == (big != 0))
            mask |= (DWORD_PTR)1 << cpu;
    if (mask == (n < (int)(8 * sizeof mask) ? ((DWORD_PTR)1 << n) - 1 : ~(DWORD_PTR)0))
        mask = 0;   /* every core alike */
#else
    (void)big;
#endif
    return mask;
}

DWORD_PTR SetThreadAffinityMask(HANDLE h, DWORD_PTR mask)
{
    w32_object *o = (h == PSEUDO_CURRENT_THREAD) ? t_self_obj : obj_from_handle(h);
    pthread_t th = (o && o->kind == K_THREAD) ? o->thread : pthread_self();
    (void)th;
    if (!mask)
        return 0;
    process_mask_capture();   /* before this thread's mask shrinks */
#if defined(__linux__)
    {
        DWORD_PTR prev = 0;
        cpu_set_t set;
        int i;
        if (pthread_getaffinity_np(th, sizeof set, &set) == 0)
            for (i = 0; i < (int)(8 * sizeof prev) && i < CPU_SETSIZE; i++)
                if (CPU_ISSET(i, &set))
                    prev |= (DWORD_PTR)1 << i;
        CPU_ZERO(&set);
        for (i = 0; i < (int)(8 * sizeof mask) && i < CPU_SETSIZE; i++)
            if (mask & ((DWORD_PTR)1 << i))
                CPU_SET(i, &set);
        if (pthread_setaffinity_np(th, sizeof set, &set) != 0)
            return 0;
        return prev ? prev : mask;
    }
#else
    /* No thread affinity on this host: macOS has only affinity tags, a
     * hint, so the guest threads' one-core pin (RECOMP_GUEST_CPUS) does
     * nothing here and returns 0 as a failed call would. */
    return 0;
#endif
}

BOOL GetProcessAffinityMask(HANDLE process, DWORD_PTR *process_mask,
                            DWORD_PTR *system_mask)
{
    /* The process's mask, captured before any thread shrank its own:
     * sched_getaffinity(0) would answer for the calling thread. */
    DWORD_PTR mask = process_mask_capture();
    (void)process;
    if (process_mask) *process_mask = mask;
    if (system_mask)  *system_mask  = mask;
    return TRUE;
}

VOID SwitchToThread(void) { sched_yield(); }

DWORD QueueUserAPC(PAPCFUNC func, HANDLE thread, ULONG_PTR data)
{
    w32_object *o = (thread == PSEUDO_CURRENT_THREAD) ? t_self_obj : obj_from_handle(thread);
    if (!o || o->kind != K_THREAD) return 0;
    pthread_mutex_lock(&o->lock);
    DWORD ok = 0;
    if (o->apc_count < W32_MAX_APC) {
        o->apc_func[o->apc_count] = func;
        o->apc_data[o->apc_count] = data;
        o->apc_count++;
        ok = 1;
    }
    pthread_mutex_unlock(&o->lock);
    return ok;
}

/* ===================================================================== */
/* Sleep                                                                 */
/* ===================================================================== */

VOID Sleep(DWORD ms)
{
    if (ms == 0) { sched_yield(); return; }
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) { }
}

DWORD SleepEx(DWORD ms, BOOL alertable)
{
    if (alertable && drain_apcs() > 0)
        return WAIT_IO_COMPLETION;
    Sleep(ms);
    if (alertable && drain_apcs() > 0)
        return WAIT_IO_COMPLETION;
    return 0;
}

/* ===================================================================== */
/* Timer queues (one helper thread per timer)                            */
/* ===================================================================== */

static void *timer_thread(void *arg)
{
    w32_object *o = (w32_object *)arg;
    int once = (o->timer_period == 0);

    /* initial due time */
    if (o->timer_due) Sleep(o->timer_due);
    if (!o->timer_cancel && o->timer_cb)
        o->timer_cb(o->timer_param, TRUE);

    while (!once && !o->timer_cancel) {
        Sleep(o->timer_period);
        if (o->timer_cancel) break;
        if (o->timer_cb) o->timer_cb(o->timer_param, TRUE);
    }
    obj_release(o);
    return NULL;
}

HANDLE CreateTimerQueue(void)
{
    /* A timer queue is just a grouping token here. */
    return obj_handle(obj_alloc(K_TIMER));
}

BOOL DeleteTimerQueue(HANDLE timerQueue)
{
    return CloseHandle(timerQueue);
}

BOOL CreateTimerQueueTimer(PHANDLE newTimer, HANDLE timerQueue,
                           WAITORTIMERCALLBACK callback, PVOID param,
                           DWORD dueTime, DWORD period, ULONG flags)
{
    (void)timerQueue;
    if (flags & WT_EXECUTEONLYONCE) period = 0;
    w32_object *o = obj_alloc(K_TIMER);
    o->timer_cb     = callback;
    o->timer_param  = param;
    o->timer_due    = dueTime;
    o->timer_period = period;
    o->refcount     = 2;   /* caller + timer thread */

    if (pthread_create(&o->thread, NULL, timer_thread, o) != 0) {
        o->refcount = 1;
        obj_release(o);
        return FALSE;
    }
    pthread_detach(o->thread);
    if (newTimer) *newTimer = obj_handle(o);
    return TRUE;
}

BOOL ChangeTimerQueueTimer(HANDLE timerQueue, HANDLE timer, ULONG dueTime, ULONG period)
{
    (void)timerQueue;
    w32_object *o = obj_from_handle(timer);
    if (!o || o->kind != K_TIMER) return FALSE;
    o->timer_due    = dueTime;
    o->timer_period = period;
    return TRUE;
}

BOOL DeleteTimerQueueTimer(HANDLE timerQueue, HANDLE timer, HANDLE completionEvent)
{
    (void)timerQueue;
    w32_object *o = obj_from_handle(timer);
    if (!o || o->kind != K_TIMER) return FALSE;
    o->timer_cancel = 1;
    if (completionEvent) SetEvent(completionEvent);
    obj_release(o);
    return TRUE;
}

struct w32_tp_args { PTP_SIMPLE_CALLBACK cb; PVOID ctx; };

static void *w32_tp_trampoline(void *arg)
{
    struct w32_tp_args *a = (struct w32_tp_args *)arg;
    a->cb(NULL, a->ctx);
    free(a);
    return NULL;
}

BOOL TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK callback,
                                 PVOID context, PVOID env)
{
    (void)env;
    /* Run on a throwaway detached thread. */
    struct w32_tp_args *a = (struct w32_tp_args *)malloc(sizeof(*a));
    a->cb = callback; a->ctx = context;
    pthread_t th;
    if (pthread_create(&th, NULL, w32_tp_trampoline, a) != 0) { free(a); return FALSE; }
    pthread_detach(th);
    return TRUE;
}

/* ===================================================================== */
/* Waitable timers                                                       */
/* ===================================================================== */

HANDLE CreateWaitableTimerW(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, LPCWSTR name)
{
    (void)sa;
    (void)name;
    w32_object *o = obj_alloc(K_WAITABLE_TIMER);
    o->waitable_manual_reset = manualReset;
    return obj_handle(o);
}

BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *dueTime, LONG period,
                      PTIMERAPCROUTINE completion, PVOID arg, BOOL resume)
{
    w32_object *o = obj_from_handle(h);
    (void)completion; (void)arg; (void)resume;
    if (!o || o->kind != K_WAITABLE_TIMER || !dueTime) return FALSE;
    pthread_mutex_lock(&o->lock);
    /* Win32 100ns units: negative is relative to now, positive is an absolute
     * FILETIME. A period re-arms a synchronization timer as its waiter takes
     * each expiry (wait_single); a periodic manual-reset timer stays
     * signalled after the first expiry, which is the same to a waiter. */
    if (dueTime->QuadPart <= 0) {
        clock_gettime(CLOCK_REALTIME, &o->waitable_due_time);
        LONGLONG ns = -dueTime->QuadPart * 100LL;
        o->waitable_due_time.tv_sec  += (time_t)(ns / 1000000000LL);
        o->waitable_due_time.tv_nsec += (long)(ns % 1000000000LL);
        if (o->waitable_due_time.tv_nsec >= 1000000000L) {
            o->waitable_due_time.tv_sec++;
            o->waitable_due_time.tv_nsec -= 1000000000L;
        }
    } else {
        /* FILETIME epoch is 1601-01-01; Unix is 1970-01-01. */
        LONGLONG unix100ns = dueTime->QuadPart - 116444736000000000LL;
        o->waitable_due_time.tv_sec  = (time_t)(unix100ns / 10000000LL);
        o->waitable_due_time.tv_nsec = (long)((unix100ns % 10000000LL) * 100LL);
    }
    o->waitable_period_ms = period > 0 ? period : 0;
    o->waitable_armed = 1;
    o->waitable_triggered = 0;
    pthread_mutex_unlock(&o->lock);
    pthread_cond_broadcast(&o->cond);
    return TRUE;
}

BOOL CancelWaitableTimer(HANDLE h)
{
    w32_object *o = obj_from_handle(h);
    if (!o || o->kind != K_WAITABLE_TIMER) return FALSE;
    pthread_mutex_lock(&o->lock);
    o->waitable_triggered = 0;
    o->waitable_armed = 0;
    o->waitable_period_ms = 0;
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* ===================================================================== */
/* Heap (thin wrapper over malloc; the single process heap)              */
/* ===================================================================== */

static w32_object s_process_heap = { .kind = K_HEAP };

HANDLE GetProcessHeap(void)                       { return (HANDLE)&s_process_heap; }
HANDLE HeapCreate(DWORD o, SIZE_T i, SIZE_T m)    { (void)o;(void)i;(void)m; return (HANDLE)&s_process_heap; }
BOOL   HeapDestroy(HANDLE h)                      { (void)h; return TRUE; }

LPVOID HeapAlloc(HANDLE heap, DWORD flags, SIZE_T bytes)
{
    (void)heap;
    return (flags & HEAP_ZERO_MEMORY) ? calloc(1, bytes ? bytes : 1)
                                      : malloc(bytes ? bytes : 1);
}
LPVOID HeapReAlloc(HANDLE heap, DWORD flags, LPVOID mem, SIZE_T bytes)
{
    (void)heap; (void)flags;
    return realloc(mem, bytes ? bytes : 1);
}
BOOL HeapFree(HANDLE heap, DWORD flags, LPVOID mem)
{
    (void)heap; (void)flags;
    free(mem);
    return TRUE;
}
SIZE_T HeapSize(HANDLE heap, DWORD flags, LPCVOID mem)
{
    (void)heap; (void)flags; (void)mem;
    return 0;   /* glibc malloc_usable_size could be used; not needed yet */
}

/* ===================================================================== */
/* Virtual memory                                                        */
/* ===================================================================== */

/* The guest's PAGE_EXECUTE* requests map without PROT_EXEC. Static
 * recompilation never runs guest bytes: the title's code is host code in the
 * executable, and nothing here generates code at run time. Asking for exec
 * only costs: Apple silicon refuses a writable+executable mapping without
 * MAP_JIT (macOS and iOS alike), so a guest PAGE_EXECUTE_READWRITE used to
 * come back NULL. The read/write sense is kept; on x86 an executable page is
 * always readable, so PAGE_EXECUTE alone is read-only. Logged once. */
static void exec_dropped(DWORD protect)
{
    static int said;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[win32_compat] guest asked for executable memory "
                "(protect 0x%02X); mapped without execute, since recompiled "
                "code never runs guest pages (logged once)\n",
                (unsigned)(protect & 0xFF));
}

static int prot_from_page(DWORD protect)
{
    switch (protect & 0xFF) {
    case PAGE_NOACCESS:          return PROT_NONE;
    case PAGE_READONLY:          return PROT_READ;
    case PAGE_READWRITE:         return PROT_READ | PROT_WRITE;
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:      exec_dropped(protect); return PROT_READ;
    case PAGE_EXECUTE_READWRITE: exec_dropped(protect); return PROT_READ | PROT_WRITE;
    default:                     return PROT_READ | PROT_WRITE;
    }
}

/* Length registry, defined with the view helpers below. Win32 frees by address
 * alone -- UnmapViewOfFile takes no length and VirtualFree(MEM_RELEASE) is
 * documented to take size 0 -- so the length has to be recoverable here or
 * munmap cannot be called at all. */
void view_register(void *addr, size_t len);
size_t view_take(const void *addr);

#if defined(__APPLE__)
/* Darwin has no MAP_FIXED_NOREPLACE, and the two mmap options are both wrong
 * for VirtualAlloc: MAP_FIXED silently unmaps whatever already occupies the
 * range, and a bare address hint can be relocated by the kernel for reasons
 * other than the range being taken -- so "we got a different address" is only
 * an approximation of "it was occupied", and a racy one.
 *
 * mach_vm_map with VM_FLAGS_FIXED is the exact primitive: it maps at the
 * address given, and returns KERN_NO_SPACE rather than displacing an existing
 * mapping. That is what Win32 promises, and this layer exists to keep the Xbox
 * HLE above it honest -- a VirtualAlloc that quietly replaced a live mapping
 * would corrupt whatever held it, far from the call that did it.
 *
 * Memory from mach_vm_map is released by munmap like any other, because the
 * BSD and Mach halves of Darwin share one VM map, so VirtualFree is unchanged.
 */
static void *mach_map_fixed(void *address, size_t size, int prot)
{
    mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)address;
    mach_vm_size_t len = (size + vm_page_size - 1) & ~((mach_vm_size_t)vm_page_size - 1);
    vm_prot_t vmprot = VM_PROT_NONE;

    if (prot & PROT_READ)  vmprot |= VM_PROT_READ;
    if (prot & PROT_WRITE) vmprot |= VM_PROT_WRITE;
    if (prot & PROT_EXEC)  vmprot |= VM_PROT_EXECUTE;

    kern_return_t kr = mach_vm_map(
        mach_task_self(),
        &addr,
        len,
        0,
        VM_FLAGS_FIXED,
        MEMORY_OBJECT_NULL,
        0,
        FALSE,
        vmprot,
        VM_PROT_ALL,
        VM_INHERIT_DEFAULT
    );
    if (kr != KERN_SUCCESS) {
        return MAP_FAILED;
    }
    return (void *)(uintptr_t)addr;
}
#endif

/* Length registry, defined with the view helpers below. Win32 frees by address
 * alone -- UnmapViewOfFile takes no length and VirtualFree(MEM_RELEASE) is
 * documented to take size 0 -- so the length has to be recoverable here or
 * munmap cannot be called at all. */
void view_register(void *addr, size_t len);
size_t view_take(const void *addr);

LPVOID VirtualAlloc(LPVOID address, SIZE_T size, DWORD allocationType, DWORD protect)
{
    int prot  = prot_from_page(protect);
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;

    /* MEM_COMMIT on a region already reserved by a prior VirtualAlloc:
     * just adjust protection. */
    if ((allocationType & MEM_COMMIT) && !(allocationType & MEM_RESERVE) && address) {
        if (mprotect(address, size, prot) == 0)
            return address;
        /* fall through to a fresh mapping */
    }

#if defined(MAP_FIXED_NOREPLACE)
    if (address) flags |= MAP_FIXED_NOREPLACE;
#endif

    void *p;
#if defined(__APPLE__)
    if (address) {
        p = mach_map_fixed(address, size, prot ? prot : PROT_READ | PROT_WRITE);
    } else
#endif
    p = mmap(address, size, prot ? prot : PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
#if !defined(__APPLE__)
    /* A kernel before 4.17 takes MAP_FIXED_NOREPLACE as an unknown flag and
     * the address as a hint, and a build without the macro passes only the
     * hint: either way another address back means "taken", as
     * MapViewOfFileEx treats it. Plain MAP_FIXED would have unmapped
     * whatever lived there. Apple goes through mach_map_fixed above, which
     * reports that properly instead of inferring it. */
    if (address && p != address) {
        munmap(p, size);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
#endif
    /* Remember the length: VirtualFree(MEM_RELEASE) is passed size 0 by every
     * Win32 caller, and munmap cannot be called without one. */
    view_register(p, size);
    return p;
}

BOOL VirtualFree(LPVOID address, SIZE_T size, DWORD freeType)
{
    if (freeType & MEM_RELEASE) {
        /* Win32 MEM_RELEASE passes size 0 and frees the whole allocation, so
         * the length comes from the registry VirtualAlloc filled in. Returning
         * TRUE without unmapping -- as this used to -- made every release a
         * silent no-op: the caller believed the address was free, the next
         * allocation there failed, and nothing connected the two. */
        size_t len = view_take(address);
        if (size == 0) size = len;
        if (size == 0) return FALSE;
        return munmap(address, size) == 0;
    }
    if (freeType & MEM_DECOMMIT)
        return mprotect(address, size, PROT_NONE) == 0;
    return TRUE;
}

BOOL VirtualProtect(LPVOID address, SIZE_T size, DWORD newProtect, PDWORD oldProtect)
{
    if (oldProtect) *oldProtect = PAGE_READWRITE;
    return mprotect(address, size, prot_from_page(newProtect)) == 0;
}

/* ===================================================================== */
/* Time                                                                  */
/* ===================================================================== */

/* 100-ns intervals between 1601-01-01 and 1970-01-01 */
#define FILETIME_EPOCH_DIFF 116444736000000000ULL

VOID GetSystemTimeAsFileTime(LPFILETIME ft)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ULONGLONG t = FILETIME_EPOCH_DIFF
                + (ULONGLONG)ts.tv_sec * 10000000ULL
                + (ULONGLONG)ts.tv_nsec / 100ULL;
    ft->dwLowDateTime  = (DWORD)(t & 0xFFFFFFFFULL);
    ft->dwHighDateTime = (DWORD)(t >> 32);
}

static void fill_systemtime(LPSYSTEMTIME st, const struct tm *tm, long nsec)
{
    st->wYear         = (WORD)(tm->tm_year + 1900);
    st->wMonth        = (WORD)(tm->tm_mon + 1);
    st->wDayOfWeek    = (WORD)tm->tm_wday;
    st->wDay          = (WORD)tm->tm_mday;
    st->wHour         = (WORD)tm->tm_hour;
    st->wMinute       = (WORD)tm->tm_min;
    st->wSecond       = (WORD)tm->tm_sec;
    st->wMilliseconds = (WORD)(nsec / 1000000L);
}

VOID GetSystemTime(LPSYSTEMTIME st)
{
    struct timespec ts; struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tm);
    fill_systemtime(st, &tm, ts.tv_nsec);
}

VOID GetLocalTime(LPSYSTEMTIME st)
{
    struct timespec ts; struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    fill_systemtime(st, &tm, ts.tv_nsec);
}

ULONGLONG GetTickCount64(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (ULONGLONG)ts.tv_sec * 1000ULL + (ULONGLONG)ts.tv_nsec / 1000000ULL;
}

DWORD GetTickCount(void) { return (DWORD)GetTickCount64(); }

BOOL QueryPerformanceCounter(PLARGE_INTEGER count)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    count->QuadPart = (LONGLONG)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    return TRUE;
}

BOOL QueryPerformanceFrequency(PLARGE_INTEGER freq)
{
    freq->QuadPart = 1000000000LL;   /* QPC is in nanoseconds */
    return TRUE;
}

/* ===================================================================== */
/* Misc                                                                  */
/* ===================================================================== */

VOID OutputDebugStringA(LPCSTR str)
{
    if (str) fputs(str, stderr);
}

VOID ExitProcess(UINT exitCode) { exit((int)exitCode); }

BOOL IsDebuggerPresent(void)
{
#if defined(__APPLE__)
    /* Darwin: KERN_PROC_PID reports P_TRACED when a debugger is attached. */
    struct kinfo_proc info;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    size_t size = sizeof(info);
    memset(&info, 0, size);
    if (sysctl(mib, sizeof(mib), &info, &size, NULL, 0) != 0) return FALSE;
    return (info.kp_proc.p_flag & P_TRACED) != 0;
#else
    /* Linux: a non-zero TracerPid in /proc/self/status means ptrace is attached. */
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return FALSE;
    char line[256];
    BOOL traced = FALSE;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "TracerPid:", 10) == 0) {
            traced = strtol(line + 10, NULL, 10) != 0;
            break;
        }
    }
    fclose(f);
    return traced;
#endif
}

VOID DebugBreak(void) {
    /* Not __debugbreak(): that is an MSVC intrinsic, and this file is the
     * half that MSVC never compiles. SIGTRAP is the POSIX equivalent --
     * continuable under a debugger, fatal without one, as on Windows. */
    raise(SIGTRAP);
}

VOID SecureZeroMemory(PVOID ptr, SIZE_T cnt)
{
#if defined(__APPLE__)
    memset_s(ptr, cnt, 0, cnt);
#elif defined(__ANDROID__)
    /* Bionic has no explicit_bzero, and memset_explicit only from API 34
     * (the floor is 30): a plain memset the empty asm keeps, since the
     * compiler must assume the asm reads the zeroed bytes. */
    memset(ptr, 0, cnt);
    __asm__ __volatile__("" : : "r"(ptr) : "memory");
#else
    explicit_bzero(ptr, cnt);
#endif
}

unsigned int _clearfp(void)
{
    feclearexcept(FE_ALL_EXCEPT);
    return 0;
}

/* ===================================================================== */
/* Win32 file API on POSIX (open/read/write/fstat-backed)                */
/* ===================================================================== */

#include <fcntl.h>
#include <sys/stat.h>

HANDLE CreateFileA(LPCSTR name, DWORD access, DWORD share,
                   LPSECURITY_ATTRIBUTES sa, DWORD disp,
                   DWORD flags, HANDLE templ)
{
    (void)share; (void)sa; (void)flags; (void)templ;
    if (!name) { SetLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }

    int rw = O_RDONLY;
    int wantW = (access & (GENERIC_WRITE | GENERIC_ALL)) != 0;
    int wantR = (access & (GENERIC_READ  | GENERIC_ALL)) != 0;
    if (wantW && wantR) rw = O_RDWR;
    else if (wantW)     rw = O_WRONLY;

    int extra = 0;
    switch (disp) {
    case CREATE_NEW:        extra = O_CREAT | O_EXCL;  break;
    case CREATE_ALWAYS:     extra = O_CREAT | O_TRUNC; break;
    case OPEN_EXISTING:     extra = 0;                 break;
    case OPEN_ALWAYS:       extra = O_CREAT;           break;
    case TRUNCATE_EXISTING: extra = O_TRUNC;           break;
    default:                extra = 0;                 break;
    }
    if ((extra & (O_CREAT | O_TRUNC)) && rw == O_RDONLY) rw = O_RDWR;

    /* Normalise embedded Windows-style backslashes before open(). */
    char norm[1024];
    snprintf(norm, sizeof(norm), "%s", name);
    xbox_path_normalize(norm);
    int fd = open(norm, rw | extra, 0644);
    if (fd < 0) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    return w32_open_handle(fd, name);
}

HANDLE CreateFileW(LPCWSTR name, DWORD access, DWORD share,
                   LPSECURITY_ATTRIBUTES sa, DWORD disp,
                   DWORD flags, HANDLE templ)
{
    /* Basic UTF-16 -> UTF-8 (ASCII path of WideCharToMultiByte). */
    char buf[1024];
    int len = WideCharToMultiByte(CP_UTF8, 0, name, -1, buf, sizeof(buf), NULL, NULL);
    if (len <= 0) buf[0] = '\0';
    return CreateFileA(buf, access, share, sa, disp, flags, templ);
}

BOOL ReadFile(HANDLE h, LPVOID buf, DWORD len, LPDWORD nread, void *overlapped)
{
    (void)overlapped;
    int fd = w32_handle_fd(h);
    if (fd < 0) { if (nread) *nread = 0; SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    ssize_t n = read(fd, buf, len);
    if (n < 0)  { if (nread) *nread = 0; SetLastError(ERROR_GEN_FAILURE);    return FALSE; }
    if (nread)  *nread = (DWORD)n;
    return TRUE;
}

BOOL WriteFile(HANDLE h, LPCVOID buf, DWORD len, LPDWORD nwritten, void *overlapped)
{
    (void)overlapped;
    int fd = w32_handle_fd(h);
    if (fd < 0) { if (nwritten) *nwritten = 0; SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    ssize_t n = write(fd, buf, len);
    if (n < 0)  { if (nwritten) *nwritten = 0; SetLastError(ERROR_GEN_FAILURE);    return FALSE; }
    if (nwritten) *nwritten = (DWORD)n;
    return TRUE;
}

DWORD GetFileSize(HANDLE h, LPDWORD high)
{
    int fd = w32_handle_fd(h);
    if (fd < 0) return INVALID_FILE_SIZE;
    struct stat st;
    if (fstat(fd, &st) != 0) return INVALID_FILE_SIZE;
    if (high) *high = (DWORD)(((uint64_t)st.st_size >> 32) & 0xFFFFFFFFu);
    return (DWORD)(st.st_size & 0xFFFFFFFFu);
}

BOOL GetFileSizeEx(HANDLE h, PLARGE_INTEGER size)
{
    int fd = w32_handle_fd(h);
    if (fd < 0 || !size) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    struct stat st;
    if (fstat(fd, &st) != 0) { SetLastError(ERROR_GEN_FAILURE); return FALSE; }
    size->QuadPart = (LONGLONG)st.st_size;
    return TRUE;
}

BOOL FlushFileBuffers(HANDLE h)
{
    int fd = w32_handle_fd(h);
    if (fd < 0) return FALSE;
    return fsync(fd) == 0;
}

/* ===================================================================== */
/* Keyboard + window helpers -- stubs. Real keyboard polling will come   */
/* via SDL_GetKeyboardState when main.c gets its SDL port.              */
/* ===================================================================== */

SHORT GetAsyncKeyState(int vKey)          { (void)vKey; return 0; }
HWND  FindWindowA(LPCSTR c, LPCSTR w)     { (void)c; (void)w; return NULL; }
HWND  GetActiveWindow(void)               { return NULL; }
BOOL  SetWindowTextA(HWND h, LPCSTR t)    { (void)h; (void)t; return TRUE; }
int   GetWindowTextA(HWND h, LPSTR t, int n) { (void)h; (void)t; (void)n; return 0; }
BOOL  EnumWindows(WNDENUMPROC p, LPARAM l) { (void)p; (void)l; return FALSE; }

int MessageBoxA(HWND h, LPCSTR text, LPCSTR caption, UINT type)
{
    (void)h; (void)type;
    fprintf(stderr, "[%s] %s\n", caption ? caption : "MessageBox",
                                   text    ? text    : "");
    return 1;   /* IDOK */
}

/* Message-loop stubs: no Win32 messages on POSIX (SDL events drive the
 * d3d8_gl backend; this layer is just for the game's Win32 message pump). */
BOOL    PeekMessageA(LPMSG m, HWND w, UINT a, UINT b, UINT f)
{ (void)m; (void)w; (void)a; (void)b; (void)f; return FALSE; }
BOOL    TranslateMessage(const MSG *m) { (void)m; return TRUE; }
LRESULT DispatchMessageA(const MSG *m) { (void)m; return 0; }

/* XInput stub: real gamepad is wired through input_compat (SDL). */
DWORD XInputGetState(DWORD idx, XINPUT_STATE *state)
{ (void)idx; if (state) memset(state, 0, sizeof(*state)); return ERROR_DEVICE_NOT_CONNECTED; }

BOOL TerminateProcess(HANDLE process, UINT exitCode)
{
    (void)process;
    exit((int)exitCode);
}

VOID OutputDebugStringW(LPCWSTR str)
{
    if (!str) return;
    for (const WCHAR *p = str; *p; p++)
        fputc((*p < 128) ? (int)*p : '?', stderr);
}

/*
 * Minimal MultiByteToWideChar / WideCharToMultiByte. Handles UTF-8 and a
 * latin-1 interpretation of CP_ACP -- enough for path/name strings.
 */
int MultiByteToWideChar(UINT cp, DWORD flags, LPCSTR mb, int mbCount,
                        LPWSTR wide, int wideCount)
{
    (void)flags;
    if (!mb) return 0;
    int srcLen = (mbCount < 0) ? (int)strlen(mb) + 1 : mbCount;
    int out = 0;

    for (int i = 0; i < srcLen; ) {
        unsigned int cpval;
        unsigned char c = (unsigned char)mb[i];

        if (cp == CP_UTF8 && c >= 0x80) {
            if ((c & 0xE0) == 0xC0 && i + 1 < srcLen) {
                cpval = ((c & 0x1F) << 6) | (mb[i+1] & 0x3F); i += 2;
            } else if ((c & 0xF0) == 0xE0 && i + 2 < srcLen) {
                cpval = ((c & 0x0F) << 12) | ((mb[i+1] & 0x3F) << 6) |
                        (mb[i+2] & 0x3F); i += 3;
            } else if ((c & 0xF8) == 0xF0 && i + 3 < srcLen) {
                cpval = ((c & 0x07) << 18) | ((mb[i+1] & 0x3F) << 12) |
                        ((mb[i+2] & 0x3F) << 6) | (mb[i+3] & 0x3F); i += 4;
            } else { cpval = c; i += 1; }
        } else {
            cpval = c; i += 1;   /* ASCII / latin-1 */
        }

        if (cpval > 0xFFFF) cpval = '?';   /* no surrogate pairs */
        if (wideCount > 0) {
            if (out >= wideCount) return 0;
            wide[out] = (WCHAR)cpval;
        }
        out++;
    }
    return out;
}

int WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR wide, int wideCount,
                        LPSTR mb, int mbCount, LPCSTR defChar, PBOOL usedDef)
{
    (void)flags; (void)defChar; (void)usedDef;
    if (!wide) return 0;
    int srcLen = wideCount;
    if (srcLen < 0) { srcLen = 0; while (wide[srcLen]) srcLen++; srcLen++; }
    int out = 0;

    for (int i = 0; i < srcLen; i++) {
        unsigned int cpval = wide[i];
        char buf[4]; int n;
        if (cp == CP_UTF8 && cpval >= 0x80) {
            if (cpval < 0x800) {
                buf[0] = (char)(0xC0 | (cpval >> 6));
                buf[1] = (char)(0x80 | (cpval & 0x3F)); n = 2;
            } else {
                buf[0] = (char)(0xE0 | (cpval >> 12));
                buf[1] = (char)(0x80 | ((cpval >> 6) & 0x3F));
                buf[2] = (char)(0x80 | (cpval & 0x3F)); n = 3;
            }
        } else {
            buf[0] = (char)(cpval > 0xFF ? '?' : cpval); n = 1;
        }
        if (mbCount > 0) {
            if (out + n > mbCount) return 0;
            for (int k = 0; k < n; k++) mb[out + k] = buf[k];
        }
        out += n;
    }
    return out;
}

/* ===================================================================== */
/* File mapping (memfd-backed) -- true aliased mirror views              */
/* ===================================================================== */

/* Registry of active views: UnmapViewOfFile takes no length, so we must
 * recover the mapping length here for munmap. */
typedef struct { void *addr; size_t len; } w32_view;
static w32_view        s_views[512];
static pthread_mutex_t s_views_lock = PTHREAD_MUTEX_INITIALIZER;

void view_register(void *addr, size_t len)
{
    pthread_mutex_lock(&s_views_lock);
    for (int i = 0; i < 512; i++)
        if (!s_views[i].addr) { s_views[i].addr = addr; s_views[i].len = len; break; }
    pthread_mutex_unlock(&s_views_lock);
}

/* Non-destructive counterpart to view_take, and interior-aware: VirtualQuery
 * is asked about addresses *within* a region at least as often as about its
 * base -- a translated guest VA lands in the middle of the 64 MB window.
 * Picks the containing region and reports where it starts. */
int view_lookup(const void *addr, void **base_out, size_t *len_out)
{
    int found = 0;
    pthread_mutex_lock(&s_views_lock);
    for (int i = 0; i < 512; i++) {
        if (!s_views[i].addr)
            continue;
        uintptr_t lo = (uintptr_t)s_views[i].addr;
        uintptr_t hi = lo + s_views[i].len;
        if ((uintptr_t)addr >= lo && (uintptr_t)addr < hi) {
            if (base_out) *base_out = s_views[i].addr;
            if (len_out)  *len_out  = s_views[i].len;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&s_views_lock);
    return found;
}

/* Start of the lowest registered view above addr, or 0 when there is none.
 * VirtualQuery's answer for memory the shim does not own: the free run it
 * reports ends where the next mapping it knows of begins. */
static uintptr_t view_next_above(const void *addr)
{
    uintptr_t next = 0;
    pthread_mutex_lock(&s_views_lock);
    for (int i = 0; i < 512; i++) {
        uintptr_t lo = (uintptr_t)s_views[i].addr;
        if (lo > (uintptr_t)addr && (!next || lo < next))
            next = lo;
    }
    pthread_mutex_unlock(&s_views_lock);
    return next;
}

size_t view_take(const void *addr)
{
    size_t len = 0;
    pthread_mutex_lock(&s_views_lock);
    for (int i = 0; i < 512; i++)
        if (s_views[i].addr == addr) { len = s_views[i].len; s_views[i].addr = NULL; break; }
    pthread_mutex_unlock(&s_views_lock);
    return len;
}

/* An unnamed file descriptor that ftruncate and mmap both accept. Linux has
 * memfd_create for this; elsewhere an immediately-unlinked temp file does. */
static int anon_map_fd(const char *name)
{
#if defined(__APPLE__)
    static volatile LONG map_counter = 0;
    /* The pid keeps two instances apart: with a bare counter, both open
     * "/xbox_map_1" and the second O_EXCL loses. macOS caps the name at 31. */
    char shm_name[32];
    LONG seq = InterlockedIncrement(&map_counter);
    const char *base = name ? name : "xbox_map";
    snprintf(shm_name, sizeof(shm_name), "/%.12s_%d_%ld", base, (int)getpid(), (long)seq);
    int fd = shm_open(shm_name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd >= 0) shm_unlink(shm_name);
    return fd;
#else
    return memfd_create(name ? name : "xbox_map", 0);
#endif
}

#if defined(__APPLE__)
/* The iOS app sandbox denies shm_open with EPERM (ipados-spike M0, iPad Pro
 * M4), and without it there is no fd to mmap twice. A Mach named memory entry
 * is the same thing without a name: every vm_map of the entry shares its
 * pages, so mirrors and the tiled aperture still alias RAM. */
static int s_filemap_force_mach;

void w32_filemap_force_mach(int on) { s_filemap_force_mach = on; }

int w32_filemap_is_mach(HANDLE mapping)
{
    w32_object *o = obj_from_handle(mapping);
    return o && o->kind == K_FILEMAP && o->mem_entry != MACH_PORT_NULL;
}

static HANDLE filemap_mach_create(SIZE_T size)
{
    memory_object_size_t len = size;
    mach_port_t entry = MACH_PORT_NULL;
    kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &len, 0,
        MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }

    w32_object *o = obj_alloc(K_FILEMAP);
    o->fd        = -1;
    o->map_size  = size;
    o->mem_entry = entry;
    return obj_handle(o);
}
#endif

#if defined(__ANDROID__)
/* An Android vendor's seccomp or SELinux policy may refuse memfd_create
 * (EPERM, or ENOSYS on an old kernel). ASharedMemory (libandroid, API 26)
 * is the same thing for this purpose: its fd maps MAP_SHARED any number of
 * times, so mirrors and the tiled aperture still alias RAM. Its size is
 * fixed when it is made, so there is no ftruncate. The Darwin Mach entry
 * above is the pattern, force switch included (the ctest). */
static int s_filemap_force_ashmem;

void w32_filemap_force_ashmem(int on) { s_filemap_force_ashmem = on; }

static HANDLE filemap_ashmem_create(const char *name, SIZE_T size)
{
    int fd = ASharedMemory_create(name ? name : "xbox_map", size);
    if (fd < 0) {
        /* Where libcutils backs ashmem with memfd itself (sys.use_memfd,
         * Android 14 and later), this hits the same refusal: say so, as
         * the caller's error alone would read as plain lack of memory. */
        fprintf(stderr, "[MEMORY] ASharedMemory_create(%zu MB) failed (%s): where ashmem"
                " is itself memfd-backed (Android 14+), memfd_create's refusal applies"
                " here too\n", (size_t)(size >> 20), strerror(errno));
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    w32_object *o = obj_alloc(K_FILEMAP);
    o->fd       = fd;
    o->map_size = size;
    o->ashmem   = 1;
    return obj_handle(o);
}
#endif

const char *w32_filemap_backing(HANDLE mapping)
{
    w32_object *o = obj_from_handle(mapping);
    if (!o || o->kind != K_FILEMAP)
        return "none";
#if defined(__APPLE__)
    if (o->mem_entry != MACH_PORT_NULL)
        return "Mach memory entry";
    return "shm_open";
#else
#if defined(__ANDROID__)
    if (o->ashmem)
        return "ASharedMemory";
#endif
    return "memfd";
#endif
}

HANDLE CreateFileMappingA(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect,
                          DWORD maxSizeHigh, DWORD maxSizeLow, LPCSTR name)
{
    (void)file; (void)sa; (void)protect;
    SIZE_T size = ((SIZE_T)maxSizeHigh << 32) | maxSizeLow;
    if (size == 0) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }

#if defined(__APPLE__)
    if (s_filemap_force_mach)
        return filemap_mach_create(size);
#endif
    int fd = anon_map_fd(name);
#if TARGET_OS_IPHONE
    if (fd < 0)
        return filemap_mach_create(size);
#endif
#if defined(__ANDROID__)
    if (s_filemap_force_ashmem) {
        if (fd >= 0) close(fd);
        return filemap_ashmem_create(name, size);
    }
    if (fd < 0)
        return filemap_ashmem_create(name, size);
#endif
    if (fd < 0) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    w32_object *o = obj_alloc(K_FILEMAP);
    o->fd       = fd;
    o->map_size = size;
    return obj_handle(o);
}

HANDLE CreateFileMappingW(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect,
                          DWORD maxSizeHigh, DWORD maxSizeLow, LPCWSTR name)
{
    (void)name;
    return CreateFileMappingA(file, sa, protect, maxSizeHigh, maxSizeLow, NULL);
}

LPVOID MapViewOfFileEx(HANDLE mapping, DWORD access, DWORD offHigh, DWORD offLow,
                       SIZE_T count, LPVOID baseAddr)
{
    w32_object *o = obj_from_handle(mapping);
    if (!o || o->kind != K_FILEMAP) { SetLastError(ERROR_INVALID_HANDLE); return NULL; }

    off_t  off = ((off_t)offHigh << 32) | offLow;
    SIZE_T len = count ? count : (o->map_size - (SIZE_T)off);
    int prot   = PROT_READ | ((access != FILE_MAP_READ) ? PROT_WRITE : 0);
    int flags  = MAP_SHARED;
    int placeholder = 0;

#if defined(__APPLE__)
    if (o->mem_entry != MACH_PORT_NULL) {
        /* copy=FALSE shares the entry's pages instead of snapshotting them.
         * VM_FLAGS_FIXED refuses an occupied range, as Win32 does, so no
         * placeholder claim is needed. Max protection stays RW: nothing in
         * the guest window is ever executable. Inherited shared, as a
         * MAP_SHARED view of the shm_open path is: a forked child (the
         * layout ctest's fault probe) sees the same pages, not a hole. */
        mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)baseAddr;
        vm_prot_t cur = VM_PROT_READ | ((prot & PROT_WRITE) ? VM_PROT_WRITE : 0);
        kern_return_t kr = mach_vm_map(mach_task_self(), &addr, len, 0,
            baseAddr ? VM_FLAGS_FIXED : VM_FLAGS_ANYWHERE, o->mem_entry, off, FALSE,
            cur, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_SHARE);
        if (kr != KERN_SUCCESS) {
            SetLastError(kr == KERN_NO_SPACE ? ERROR_INVALID_ADDRESS : ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        view_register((void *)(uintptr_t)addr, len);
        return (void *)(uintptr_t)addr;
    }
#endif

    /* Win32 MapViewOfFileEx *fails* when the requested address is unavailable.
     * Plain MAP_FIXED does the opposite: it silently unmaps whatever is there
     * and succeeds. The Xbox memory model asks for 28 mirror views at computed
     * addresses, so with a base the OS chose rather than one we picked, that
     * difference is the process quietly destroying its own libraries and heap
     * and dying somewhere unrelated a moment later. */
    if (baseAddr) {
#if defined(MAP_FIXED_NOREPLACE)
        flags |= MAP_FIXED_NOREPLACE;
#elif defined(__APPLE__)
        /* Darwin has no MAP_FIXED_NOREPLACE. Claim the range first with
         * mach_vm_map(VM_FLAGS_FIXED), which refuses rather than displaces;
         * MAP_FIXED below can then only replace the placeholder we now own. */
        if (mach_map_fixed(baseAddr, len, PROT_READ | PROT_WRITE) == MAP_FAILED) {
            SetLastError(ERROR_INVALID_ADDRESS);
            return NULL;
        }
        placeholder = 1;
        flags |= MAP_FIXED;
#else
        flags |= MAP_FIXED;
#endif
    }

    void *p = mmap(baseAddr, len, prot, flags, o->fd, off);
    if (p == MAP_FAILED) {
        /* A failed MAP_FIXED leaves the placeholder where it was. Nothing has
         * registered it, so UnmapViewOfFile could never free it, and every
         * later attempt at this address would be refused as occupied. */
        if (placeholder) munmap(baseAddr, len);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (baseAddr && p != baseAddr) {
        /* MAP_FIXED_NOREPLACE hands back a different address instead of
         * failing on some kernels; treat that as the refusal it means. */
        munmap(p, len);
        SetLastError(ERROR_INVALID_ADDRESS);
        return NULL;
    }
    view_register(p, len);
    return p;
}

LPVOID MapViewOfFile(HANDLE mapping, DWORD access, DWORD offHigh, DWORD offLow, SIZE_T count)
{
    return MapViewOfFileEx(mapping, access, offHigh, offLow, count, NULL);
}

#if !defined(__APPLE__)
/* A view, or zeroed memory, at an address inside a reservation the caller
 * holds (the memory layout's span), in one mmap with MAP_FIXED: the kernel
 * replaces the reservation's pages there in the same step. Releasing the
 * slice first and then mapping it with MAP_FIXED_NOREPLACE left a gap in
 * which another thread's mmap could take the hole, and with top-down
 * placement a fresh hole is often the first fit. On Android, where the
 * allocator and the runtime's own threads map memory while the layout is
 * built, one or two of the 28 RAM mirrors failed on most inits. Only for
 * ranges the caller owns: MAP_FIXED over anyone else's would destroy it. */
LPVOID w32_map_view_over(HANDLE mapping, SIZE_T count, LPVOID addr)
{
    w32_object *o = obj_from_handle(mapping);
    if (!o || o->kind != K_FILEMAP || !addr) { SetLastError(ERROR_INVALID_HANDLE); return NULL; }
    /* Past the end of the backing, mmap still succeeds and the first touch
     * of the tail raises SIGBUS, far from here. */
    if (count == 0 || count > o->map_size) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    void *p = mmap(addr, count, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, o->fd, 0);
    if (p == MAP_FAILED) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    /* A reservation that started here is replaced at its head: drop its
     * length, so UnmapViewOfFile on this view frees the view and not the
     * whole reservation. The caller frees the rest with an explicit size,
     * as the layout does with its span. */
    view_take(p);
    view_register(p, count);
    return p;
}

LPVOID w32_alloc_over(LPVOID addr, SIZE_T size, DWORD protect)
{
    /* MAP_FIXED at NULL would map page zero, or replace whatever is there. */
    if (!addr || size == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    void *p = mmap(addr, size, prot_from_page(protect),
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    view_take(p);
    view_register(p, size);
    return p;
}
#endif

BOOL UnmapViewOfFile(LPCVOID baseAddr)
{
    size_t len = view_take(baseAddr);
    if (len == 0) return FALSE;
    return munmap((void *)baseAddr, len) == 0;
}

/* ===================================================================== */
/* VirtualQuery                                                           */
/* ===================================================================== */

/*
 * Answers from the view registry rather than from a constant.
 *
 * This used to report RegionSize 0x1000, MEM_COMMIT, PAGE_READWRITE and
 * AllocationBase NULL for every address it was handed, mapped or not. Four
 * kernel entry points are built on it, and one of them chooses a deallocator
 * with it: MmFreeContiguousMemory frees via VirtualFree only when
 * AllocationBase equals the pointer, so a hardcoded NULL sent every
 * contiguous buffer -- all of which come from VirtualAlloc, i.e. mmap -- to
 * _aligned_free, which is free(). The allocator aborts on the foreign
 * pointer. MmQueryAllocationSize answered 0x1000 for everything and
 * NtQueryVirtualMemory called unmapped addresses committed and readable.
 *
 * Everything the shim maps -- VirtualAlloc and MapViewOfFileEx alike -- is in
 * the registry, so it can answer for exactly the memory it owns and say
 * MEM_FREE for the rest. Saying MEM_FREE for an address it did not map is the
 * honest answer: a host heap pointer is not a Win32 reservation, and the
 * callers that branch on this want to know which allocator owns the pointer.
 */
SIZE_T VirtualQuery(LPCVOID address, PMEMORY_BASIC_INFORMATION buffer, SIZE_T length)
{
    if (!buffer || length < sizeof(*buffer)) return 0;
    memset(buffer, 0, sizeof(*buffer));

    void  *base = NULL;
    size_t len  = 0;

    if (!view_lookup(address, &base, &len)) {
        /* Not ours. Report it free rather than inventing a committed page,
         * up to the next mapping the shim knows of (or the end of the address
         * space). Win32 callers walk free memory region by region; a size of
         * 0 never moved them on (guest_vmem's free-run scan spun forever).
         * Mappings made outside the shim are invisible here, so a caller that
         * then reserves at a fixed address can still be refused. */
        uintptr_t next = view_next_above(address);
        uintptr_t a    = (uintptr_t)address;
        buffer->BaseAddress    = (PVOID)address;
        buffer->AllocationBase = NULL;
        /* At address 0 the span to the top is UINTPTR_MAX + 1, which wraps
         * to 0; report UINTPTR_MAX so the walk still moves on. */
        buffer->RegionSize     = next ? next - a
                               : a    ? UINTPTR_MAX - a + 1
                                      : UINTPTR_MAX;
        buffer->State          = MEM_FREE;
        buffer->Protect        = PAGE_NOACCESS;
        buffer->Type           = 0;
        return sizeof(*buffer);
    }

    buffer->BaseAddress      = (PVOID)address;
    buffer->AllocationBase   = base;
    buffer->AllocationProtect = PAGE_READWRITE;
    /* From the queried address to the end of the region, which is what Win32
     * reports and what callers sizing a copy out of it depend on. */
    buffer->RegionSize       = len - (size_t)((uintptr_t)address - (uintptr_t)base);
    buffer->State            = MEM_COMMIT;
    buffer->Protect          = PAGE_READWRITE;
    buffer->Type             = MEM_PRIVATE;
    return sizeof(*buffer);
}

BOOL GlobalMemoryStatusEx(LPMEMORYSTATUSEX b)
{
    if (!b) return FALSE;
#if defined(__APPLE__)
    /* Darwin has no sysinfo(2): physical memory comes from sysctl hw.memsize,
     * swap from vm.swapusage, the free page count from the Mach VM statistics. */
    uint64_t memsize = 0;
    size_t   len     = sizeof(memsize);
    int oid_memsize[] = { CTL_HW, HW_MEMSIZE };
    if (sysctl(oid_memsize, 2, &memsize, &len, NULL, 0) != 0) return FALSE;

    vm_size_t page = 0;
    if (host_page_size(mach_host_self(), &page) != KERN_SUCCESS) page = 4096;

    vm_statistics64_data_t vm;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    ULONGLONG avail = 0;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          (host_info64_t)&vm, &count) == KERN_SUCCESS)
        avail = ((ULONGLONG)vm.free_count + vm.inactive_count) * (ULONGLONG)page;

    struct xsw_usage swap;
    len = sizeof(swap);
    int oid_swapusage[] = { CTL_VM, VM_SWAPUSAGE };
    if (sysctl(oid_swapusage, 2, &swap, &len, NULL, 0) != 0)
        memset(&swap, 0, sizeof(swap));

    b->ullTotalPhys     = (ULONGLONG)memsize;
    b->ullAvailPhys     = avail;
    b->ullTotalPageFile = b->ullTotalPhys + (ULONGLONG)swap.xsu_total;
    b->ullAvailPageFile = b->ullAvailPhys + (ULONGLONG)swap.xsu_avail;
#else
    struct sysinfo si;
    if (sysinfo(&si) != 0) return FALSE;

    ULONGLONG unit = si.mem_unit ? si.mem_unit : 1;
    b->ullTotalPhys     = (ULONGLONG)si.totalram  * unit;
    b->ullAvailPhys     = (ULONGLONG)si.freeram   * unit;
    b->ullTotalPageFile = b->ullTotalPhys + (ULONGLONG)si.totalswap * unit;
    b->ullAvailPageFile = b->ullAvailPhys + (ULONGLONG)si.freeswap  * unit;
#endif
    b->ullTotalVirtual  = b->ullTotalPhys;
    b->ullAvailVirtual  = b->ullAvailPhys;
    b->ullAvailExtendedVirtual = 0;
    b->dwMemoryLoad = b->ullTotalPhys
        ? (DWORD)(100 - (b->ullAvailPhys * 100 / b->ullTotalPhys)) : 0;
    return TRUE;
}

/* ===================================================================== */
/* Aligned allocation                                                     */
/* ===================================================================== */

void *_aligned_malloc(SIZE_T size, SIZE_T alignment)
{
    if (alignment < sizeof(void *)) alignment = sizeof(void *);
    /* round alignment up to a power of two */
    SIZE_T a = sizeof(void *);
    while (a < alignment) a <<= 1;
    void *p = NULL;
    if (posix_memalign(&p, a, size ? size : 1) != 0) return NULL;
    return p;
}

void _aligned_free(void *ptr) { free(ptr); }

/* ===================================================================== */
/* Case-insensitive string compare                                        */
/* ===================================================================== */

int _stricmp(const char *a, const char *b)            { return strcasecmp(a, b); }
int _strnicmp(const char *a, const char *b, SIZE_T n) { return strncasecmp(a, b, n); }

/* ===================================================================== */
/* Wide-string helpers (16-bit Xbox WCHAR)                                */
/* ===================================================================== */

SIZE_T xbox_wcslen(const WCHAR *s)
{
    SIZE_T n = 0;
    if (s) while (s[n]) n++;
    return n;
}

int xbox_wcsncmp(const WCHAR *a, const WCHAR *b, SIZE_T n)
{
    for (SIZE_T i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
        if (a[i] == 0)    return 0;
    }
    return 0;
}

WCHAR *xbox_wcscat(WCHAR *dst, const WCHAR *src)
{
    SIZE_T d = xbox_wcslen(dst), i = 0;
    while (src[i]) { dst[d + i] = src[i]; i++; }
    dst[d + i] = 0;
    return dst;
}

WCHAR *xbox_wcscpy(WCHAR *dst, const WCHAR *src)
{
    SIZE_T i = 0;
    while (src[i]) { dst[i] = src[i]; i++; }
    dst[i] = 0;
    return dst;
}

/* ===================================================================== */
/* Time conversion                                                        */
/* ===================================================================== */

BOOL SystemTimeToFileTime(const SYSTEMTIME *st, LPFILETIME ft)
{
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = st->wYear - 1900;
    tm.tm_mon  = st->wMonth - 1;
    tm.tm_mday = st->wDay;
    tm.tm_hour = st->wHour;
    tm.tm_min  = st->wMinute;
    tm.tm_sec  = st->wSecond;
    time_t t = timegm(&tm);
    ULONGLONG ticks = FILETIME_EPOCH_DIFF
                    + (ULONGLONG)t * 10000000ULL
                    + (ULONGLONG)st->wMilliseconds * 10000ULL;
    ft->dwLowDateTime  = (DWORD)(ticks & 0xFFFFFFFFULL);
    ft->dwHighDateTime = (DWORD)(ticks >> 32);
    return TRUE;
}

BOOL FileTimeToSystemTime(const FILETIME *ft, LPSYSTEMTIME st)
{
    ULONGLONG ticks = ((ULONGLONG)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
    if (ticks < FILETIME_EPOCH_DIFF) { memset(st, 0, sizeof(*st)); return FALSE; }
    ULONGLONG since = ticks - FILETIME_EPOCH_DIFF;
    time_t t = (time_t)(since / 10000000ULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    fill_systemtime(st, &tm, (long)((since % 10000000ULL) * 100ULL));
    return TRUE;
}

/* ===================================================================== */
/* Exception handling (compile-shim -- SEH not yet emulated on Linux)     */
/* ===================================================================== */

VOID RtlUnwind(PVOID TargetFrame, PVOID TargetIp,
               PEXCEPTION_RECORD ExceptionRecord, PVOID ReturnValue)
{
    (void)TargetFrame; (void)TargetIp; (void)ExceptionRecord; (void)ReturnValue;
    /* TODO: Windows SEH unwinding is not yet emulated on Linux. */
}

VOID RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args)
{
    (void)flags; (void)nargs; (void)args;
    fprintf(stderr, "[win32_compat] RaiseException(0x%08X): SEH not emulated\n", code);
    /* TODO: on Windows this does not return; SEH dispatch unimplemented. */
}

PVOID AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{ (void)First; (void)Handler; return NULL; }   /* TODO: wire to sigaction */
ULONG RemoveVectoredExceptionHandler(PVOID h) { (void)h; return 1; }

#endif /* !_WIN32 */
