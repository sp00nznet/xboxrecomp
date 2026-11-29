/*
 * kernel_thread.c - Xbox Threading Subsystem
 *
 * Implements Xbox thread creation, termination, delays, and priority
 * management using Win32 threading APIs.
 *
 * Xbox threading model:
 *   - PsCreateSystemThreadEx creates kernel-mode threads (→ CreateThread)
 *   - Thread start routines are __stdcall with a single PVOID context
 *   - Time intervals use NT 100-nanosecond units (negative = relative)
 *   - Thread priorities use NT KPRIORITY increments
 */

#include "kernel.h"
#include "guest_time.h"
#include "xbox_memory_layout.h"   /* XBOX_WORKER_STACK_* + worker-stack decls */
#include "recomp_env.h"           /* RECOMP_GUEST_CPUS, guest_priority */
#include "platform/host_time.h"   /* xbox_HostUnderWine */
#include "kernel_guest_unwind.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Thread Start Wrapper
 *
 * Xbox start routines are __stdcall void(*)(PVOID), but Win32 CreateThread
 * expects DWORD WINAPI (*)(LPVOID). We wrap the Xbox routine to bridge
 * the calling convention and return type.
 * ============================================================================ */

typedef struct _XBOX_THREAD_START_INFO {
    PXBOX_SYSTEM_ROUTINE StartRoutine;
    PVOID                StartContext;
} XBOX_THREAD_START_INFO;

static DWORD WINAPI xbox_thread_wrapper(LPVOID lpParameter)
{
    XBOX_THREAD_START_INFO info = *(XBOX_THREAD_START_INFO*)lpParameter;

    xbox_log_thread_role("xbox-thread", 0);

    /* Free the start info before calling the routine - the routine may
     * never return (calling PsTerminateSystemThread instead) */
    HeapFree(GetProcessHeap(), 0, lpParameter);

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_THREAD, "Thread %u starting at %p",
        GetCurrentThreadId(), info.StartRoutine);

    /* No call-in here: this creator is the native thunk table's, which no
     * current title reaches, so a reset refuses to run past such a thread. */
    xbox_GuestUnwindForeign(1);
    info.StartRoutine(info.StartContext);
    xbox_GuestUnwindForeign(-1);

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_THREAD, "Thread %u returned normally",
        GetCurrentThreadId());

    return 0;
}

/* ============================================================================
 * PsCreateSystemThreadEx
 *
 * Xbox signature:
 *   PsCreateSystemThreadEx(
 *     OUT PHANDLE ThreadHandle,
 *     IN ULONG ThreadExtraSize,      // extra bytes in thread object (ignored)
 *     IN ULONG KernelStackSize,      // stack size (0 = default)
 *     IN ULONG TlsDataSize,          // TLS data size (Xbox-specific, ignored)
 *     OUT PULONG ThreadId,           // optional thread ID
 *     IN PVOID StartContext1,        // context passed to StartRoutine
 *     IN PVOID StartContext2,        // alternate context (unused by game code)
 *     IN BOOLEAN CreateSuspended,
 *     IN BOOLEAN DebugStack,         // debug stack (ignored)
 *     IN PXBOX_SYSTEM_ROUTINE StartRoutine
 *   )
 *
 * Maps to: CreateThread with a wrapper for calling convention adaptation.
 * ============================================================================ */

NTSTATUS __stdcall xbox_PsCreateSystemThreadEx(
    PHANDLE ThreadHandle,
    ULONG ThreadExtraSize,
    ULONG KernelStackSize,
    ULONG TlsDataSize,
    PULONG ThreadId,
    PVOID StartContext1,
    PVOID StartContext2,
    BOOLEAN CreateSuspended,
    BOOLEAN DebugStack,
    PXBOX_SYSTEM_ROUTINE StartRoutine)
{
    XBOX_THREAD_START_INFO* info;
    HANDLE hThread;
    DWORD dwThreadId;
    DWORD dwCreationFlags;

    (void)ThreadExtraSize;
    (void)TlsDataSize;
    (void)StartContext2;
    (void)DebugStack;

    if (!ThreadHandle || !StartRoutine)
        return STATUS_INVALID_PARAMETER;

    /* Allocate start info - freed by the wrapper thread */
    info = (XBOX_THREAD_START_INFO*)HeapAlloc(GetProcessHeap(), 0, sizeof(XBOX_THREAD_START_INFO));
    if (!info)
        return STATUS_NO_MEMORY;

    info->StartRoutine = StartRoutine;
    info->StartContext = StartContext1;

    dwCreationFlags = CreateSuspended ? CREATE_SUSPENDED : 0;

    /* Use default stack size if 0 (Xbox default is 64KB) */
    if (KernelStackSize == 0)
        KernelStackSize = 65536;

    /* Not pinned to the guest core (xbox_GuestThreadPin): this thunk-table
     * path is for native-call titles, and the bridge titles that showed the
     * need go through bridge_PsCreateSystemThreadEx. */
    hThread = CreateThread(NULL, KernelStackSize, xbox_thread_wrapper, info,
                           dwCreationFlags, &dwThreadId);
    if (!hThread) {
        HeapFree(GetProcessHeap(), 0, info);
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_THREAD,
            "PsCreateSystemThreadEx: CreateThread failed (error %u)", GetLastError());
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *ThreadHandle = hThread;
    if (ThreadId)
        *ThreadId = dwThreadId;

    xbox_log(XBOX_LOG_INFO, XBOX_LOG_THREAD,
        "PsCreateSystemThreadEx: created thread %u (handle=%p, routine=%p, suspended=%d)",
        dwThreadId, hThread, StartRoutine, CreateSuspended);

    return STATUS_SUCCESS;
}

/* ============================================================================
 * PsTerminateSystemThread
 *
 * Terminates the calling thread. On Xbox this is the standard way for
 * system threads to exit. Maps directly to ExitThread.
 * ============================================================================ */

NTSTATUS __stdcall xbox_PsTerminateSystemThread(NTSTATUS ExitStatus)
{
    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_THREAD,
        "PsTerminateSystemThread: thread %u exiting with status 0x%08X",
        GetCurrentThreadId(), ExitStatus);

    ExitThread((DWORD)ExitStatus);

    /* ExitThread never returns, but the compiler needs this */
    return STATUS_SUCCESS;
}

/* ============================================================================
 * KeDelayExecutionThread
 *
 * Delays the current thread. The interval uses NT 100-nanosecond units:
 *   - Negative values = relative delay (most common)
 *   - Positive values = absolute time (rare)
 *   - Zero = yield
 *
 * Maps to: SleepEx (for alertable waits) or Sleep
 * ============================================================================ */

/* An alertable delay in the deterministic ring: a queued APC ends it. */
static int delay_det_alerted(void *ctx)
{
    (void)ctx;
    return SleepEx(0, TRUE) == WAIT_IO_COMPLETION;
}

NTSTATUS __stdcall xbox_KeDelayExecutionThread(
    KPROCESSOR_MODE WaitMode,
    BOOLEAN Alertable,
    PLARGE_INTEGER Interval)
{
    DWORD ms;

    (void)WaitMode;

    if (!Interval)
        return STATUS_INVALID_PARAMETER;

    if (Interval->QuadPart == 0) {
        /* Zero interval = yield the thread's time slice; in the
         * deterministic ring, to the next guest thread in it. */
        if (xbox_GuestDetThread()) {
            xbox_GuestDetYield(DET_SITE_DELAY);
            return STATUS_SUCCESS;
        }
        SwitchToThread();
        return STATUS_SUCCESS;
    }

    if (xbox_GuestTimeVirtual()) {
        /* Virtual time (guest_time.h): sleep in 1 ms host slices until the
         * guest clock passes the due time, so the delay ends on the same
         * vblank on every run. */
        uint64_t due = xbox_GuestTimeDue(Interval->QuadPart);

        if (xbox_GuestTimeReached(due))
            return STATUS_SUCCESS;
        if (xbox_GuestDetThread())
            return xbox_GuestDetBlock(Alertable ? delay_det_alerted : NULL,
                                      NULL, due | 1, DET_SITE_DELAY)
                   ? STATUS_ALERTED : STATUS_SUCCESS;
        xbox_GuestCpuBlocked();
        while (!xbox_GuestTimeReached(due)) {
            xbox_GuestUnwindPoint(XBOX_UNWIND_DELAY, 1);
            if (Alertable) {
                if (SleepEx(1, TRUE) == WAIT_IO_COMPLETION)
                    return STATUS_ALERTED;
            } else {
                Sleep(1);
            }
        }
        return STATUS_SUCCESS;
    }

    if (Interval->QuadPart < 0) {
        /* Negative = relative time in 100ns units. Convert to milliseconds. */
        LONGLONG relative_100ns = -Interval->QuadPart;
        ms = (DWORD)(relative_100ns / 10000);
        /* Ensure at least 1ms for very short intervals */
        if (ms == 0 && relative_100ns > 0)
            ms = 1;
    } else {
        /* Positive = absolute time. Calculate relative delay from now. */
        LARGE_INTEGER now;
        now.QuadPart = (LONGLONG)xbox_GuestSystemTimeCoarse();
        LONGLONG diff = Interval->QuadPart - now.QuadPart;
        if (diff <= 0)
            return STATUS_SUCCESS; /* Already past */
        ms = (DWORD)(diff / 10000);
    }

    /* guest_sched: the call let go of the guest CPU as a short one; a
     * real sleep blocks, so any level may run meanwhile. */
    if (ms)
        xbox_GuestCpuBlocked();
    if (Alertable) {
        DWORD result = xbox_GuestUnwindSleep(ms, TRUE);
        if (result == WAIT_IO_COMPLETION)
            return STATUS_ALERTED;
    } else {
        xbox_GuestUnwindSleep(ms, FALSE);
    }

    return STATUS_SUCCESS;
}

/* ============================================================================
 * Thread Priority
 *
 * Xbox uses NT KPRIORITY base priority increments relative to the process.
 * We map these to Win32 thread priority levels.
 * ============================================================================ */

/*
 * Map Xbox priority increment to Win32 priority level.
 * Xbox base priorities typically range from -2 to +2 for game threads. An
 * increment of +-16 ((HIGH_PRIORITY + 1) / 2) is the kernel's saturation:
 * XAPI's SetThreadPriority passes it for THREAD_PRIORITY_TIME_CRITICAL and
 * _IDLE, and KeQueryBasePriorityThread reports it back. Anything short of
 * it only raises or lowers the base, so it stops at HIGHEST or LOWEST.
 */
static int xbox_priority_to_win32(LONG increment)
{
    if (increment <= -16)       return THREAD_PRIORITY_IDLE;
    else if (increment <= -2)   return THREAD_PRIORITY_LOWEST;
    else if (increment == -1)   return THREAD_PRIORITY_BELOW_NORMAL;
    else if (increment == 0)    return THREAD_PRIORITY_NORMAL;
    else if (increment == 1)    return THREAD_PRIORITY_ABOVE_NORMAL;
    else if (increment < 16)    return THREAD_PRIORITY_HIGHEST;
    else                        return THREAD_PRIORITY_TIME_CRITICAL;
}

static LONG win32_priority_to_xbox(int priority)
{
    switch (priority) {
        case THREAD_PRIORITY_IDLE:          return -16;
        case THREAD_PRIORITY_LOWEST:        return -2;
        case THREAD_PRIORITY_BELOW_NORMAL:  return -1;
        case THREAD_PRIORITY_NORMAL:        return 0;
        case THREAD_PRIORITY_ABOVE_NORMAL:  return 1;
        case THREAD_PRIORITY_HIGHEST:       return 2;
        case THREAD_PRIORITY_TIME_CRITICAL: return 16;
        default:                            return 0;
    }
}

/* Set when SetThreadAffinityMask refuses the pin: the guest threads then run
 * on every core whatever RECOMP_GUEST_CPUS says (xbox_GuestPriorityOn). */
static volatile LONG s_guest_pin_failed;

/*
 * Whether the title's thread priorities reach its host threads and
 * read back. Titles use priority as a lock: on the console's one
 * CPU a time-critical thread runs alone. CRI's ADX in JSRF (and in BLiNX 2)
 * locks by raising itself to time critical and saving its old priority in
 * one global slot; its waits drop every lock with "while
 * (GetThreadPriority(self) == TIME_CRITICAL) unlock()". That holds only where
 * a time-critical thread really excludes the others: native Windows, guest
 * threads pinned to one core, and no guest CPU lock, whose handover
 * (RECOMP_GUEST_LOCK) is FIFO and blind to priority. Wine does not make a
 * time-critical thread exclusive (at most a nice value, which the Linux
 * scheduler still shares out; on the Deck every thread stayed at nice 0) and
 * the POSIX shim only records the value, so two threads took the ADX lock
 * at once there, one restored the other's saved priority, and a thread left
 * time critical with the count at zero spun in that loop for good (the DJ
 * scene's music stuck). Where priorities do not exclude, the bridges leave
 * them alone and report 0, as every title ran before the bridges resolved them. mode is
 * guest_priority: 0 never, 1 where honoured (default), 2 always (the A/B
 * that reproduces the stuck DJ music).
 */
int xbox_GuestPriorityPolicy(long mode, int host_strict, int one_core,
                             int guest_lock)
{
    if (mode == 0)
        return 0;
    if (mode >= 2)
        return 1;
    return host_strict && one_core && !guest_lock;
}

/* Read by every guest thread; atomic so the lazy fill is not a data race
 * (each racer computes the same value). -1: not decided yet. */
static volatile LONG s_guest_priority = -1;

int xbox_GuestPriorityOn(void)
{
    LONG v = InterlockedCompareExchange(&s_guest_priority, -1, -1);

    if (v < 0) {
#ifdef _WIN32
        int strict = !xbox_HostUnderWine();
#else
        int strict = 0;
#endif
        int one_core = xbox_GuestCpuMask() != 0
            && !InterlockedCompareExchange(&s_guest_pin_failed, 0, 0);

        v = xbox_GuestPriorityPolicy(recomp_env_int(RENV_GUEST_PRIORITY, 1),
                                     strict, one_core, xbox_GuestCpuOn());
        InterlockedExchange(&s_guest_priority, v);
    }
    return (int)v;
}

void xbox_GuestPriorityReloadConfig(void)
{
    InterlockedExchange(&s_guest_priority, -1);
}

int xbox_GuestSuspendPoint(void)
{
#ifdef _WIN32
    return 0;
#else
    /* Under the guest CPU lock the thread holds the one guest CPU here, and
     * parking with it would stop every guest thread. */
    if (xbox_GuestCpuOn())
        return 0;
    return w32_suspend_point();
#endif
}

/* Thread is the *resolved host handle* for the guest thread object, not the
 * object itself: the Xbox API takes a PKTHREAD, and the bridge turns it into a
 * handle (thobj_handle_from_object) before calling here, because a KTHREAD
 * address is not something the host can act on. NULL when it did not resolve,
 * which the shim answers with a normal priority rather than a fault. */
LONG __stdcall xbox_KeSetBasePriorityThread(PVOID Thread, LONG Increment)
{
    HANDLE hThread = (HANDLE)Thread;
    LONG previous;

    /* Get previous priority before setting new one */
    int prev_win32 = GetThreadPriority(hThread);
    previous = win32_priority_to_xbox(prev_win32);

    int new_win32 = xbox_priority_to_win32(Increment);
    SetThreadPriority(hThread, new_win32);

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_THREAD,
        "KeSetBasePriorityThread: thread=%p, increment=%d (win32=%d), prev=%d",
        Thread, Increment, new_win32, previous);

    return previous;
}

/* Thread as in xbox_KeSetBasePriorityThread: already a host handle. */
LONG __stdcall xbox_KeQueryBasePriorityThread(PVOID Thread)
{
    HANDLE hThread = (HANDLE)Thread;
    int win32_priority = GetThreadPriority(hThread);
    return win32_priority_to_xbox(win32_priority);
}

/* ============================================================================
 * KeAlertThread
 *
 * Sends an alert to a thread, which can wake it from an alertable wait.
 * On Xbox, this sets the alerted flag on the thread object.
 * We approximate this with QueueUserAPC using a no-op APC routine.
 * ============================================================================ */

static VOID CALLBACK xbox_alert_apc(ULONG_PTR dwParam)
{
    (void)dwParam;
    /* No-op - the purpose is just to wake the thread from alertable wait */
}

NTSTATUS __stdcall xbox_KeAlertThread(PVOID Thread, KPROCESSOR_MODE AlertMode)
{
    HANDLE hThread = (HANDLE)Thread;

    (void)AlertMode;

    if (!QueueUserAPC(xbox_alert_apc, hThread, 0)) {
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_THREAD,
            "KeAlertThread: QueueUserAPC failed (error %u)", GetLastError());
        return STATUS_UNSUCCESSFUL;
    }

    return STATUS_SUCCESS;
}

/* ============================================================================
 * NtYieldExecution
 *
 * Yields the current thread's remaining time slice.
 * Maps directly to SwitchToThread.
 * ============================================================================ */

NTSTATUS __stdcall xbox_NtYieldExecution(void)
{
    SwitchToThread();
    return STATUS_SUCCESS;
}

/* ============================================================================
 * NtDuplicateObject
 *
 * Duplicates a kernel handle. On Xbox this is simpler than Win32 since
 * there's only one process. Maps to DuplicateHandle within the same process.
 * ============================================================================ */

NTSTATUS __stdcall xbox_NtDuplicateObject(
    HANDLE SourceHandle,
    PHANDLE TargetHandle,
    ULONG Options)
{
    HANDLE hProcess = GetCurrentProcess();
    DWORD dwOptions = 0;

    if (!TargetHandle)
        return STATUS_INVALID_PARAMETER;

    /* Xbox DUPLICATE_CLOSE_SOURCE = 0x1, same as Win32 */
    if (Options & 0x1)
        dwOptions |= DUPLICATE_CLOSE_SOURCE;
    /* Xbox DUPLICATE_SAME_ACCESS = 0x2, same as Win32 */
    if (Options & 0x2)
        dwOptions |= DUPLICATE_SAME_ACCESS;

    if (!DuplicateHandle(hProcess, SourceHandle, hProcess, TargetHandle,
                         0, FALSE, dwOptions)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_THREAD,
            "NtDuplicateObject: DuplicateHandle failed (error %u)", GetLastError());
        return STATUS_UNSUCCESSFUL;
    }

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_THREAD,
        "NtDuplicateObject: source=%p → target=%p (options=0x%X)",
        SourceHandle, *TargetHandle, Options);

    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtSuspendThread(
    HANDLE ThreadHandle,
    PULONG PreviousSuspendCount)
{
    DWORD prev;

    /*
     * SuspendThread returns the previous suspend count, or (DWORD)-1 on
     * failure. The Xbox call reports that count through an out-parameter, so
     * the two are not interchangeable: -1 must become an error status rather
     * than a suspend count of 0xFFFFFFFF.
     */
    prev = SuspendThread(ThreadHandle);
    if (prev == (DWORD)-1) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_THREAD,
            "NtSuspendThread: SuspendThread failed (error %u)", GetLastError());
        return STATUS_UNSUCCESSFUL;
    }

    if (PreviousSuspendCount)
        *PreviousSuspendCount = (ULONG)prev;

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_THREAD,
        "NtSuspendThread: thread=%p previous_count=%u", ThreadHandle, prev);

    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtResumeThread(
    HANDLE ThreadHandle,
    PULONG PreviousSuspendCount)
{
    DWORD prev;

    /* Mirror of NtSuspendThread: (DWORD)-1 is failure, not a count. */
    prev = ResumeThread(ThreadHandle);
    if (prev == (DWORD)-1) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_THREAD,
            "NtResumeThread: ResumeThread failed (error %u)", GetLastError());
        return STATUS_UNSUCCESSFUL;
    }

    if (PreviousSuspendCount)
        *PreviousSuspendCount = (ULONG)prev;

    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_THREAD,
        "NtResumeThread: thread=%p previous_count=%u", ThreadHandle, prev);

    return STATUS_SUCCESS;
}


/* ================================================================
 * Worker stack slices + game-thread tracking (host-tick-driven titles)
 * ================================================================
 *
 * Ported from the Burnout 3 fork as the runtimes reunite. A host-driven title
 * returns from its entry after spawning an init thread and expects the host's
 * own thread to drive the per-frame tick; to call recompiled code from there it
 * needs a guest stack, which a worker slice provides. Additive: a default-model
 * title never calls any of this, so it is inert for Halo, Crimson Skies, etc.
 * See docs/technical/burnout3-reunification.md and XBOX_WORKER_STACK_* in
 * xbox_memory_layout.h.
 */

/* The game's own thread, kept so a wedged boot can be inspected from the host
 * watchdog. Set when a title's game thread is spawned; NULL under the default
 * inline model, where there is no separate thread to sample. */
static HANDLE g_game_thread = NULL;

void  xbox_set_game_thread(void *h) { g_game_thread = (HANDLE)h; }
void *xbox_thread_debug_handle(void) { return (void *)g_game_thread; }

/* One bit per worker stack slice. Interlocked because a host-driven title can
 * allocate a slice from the host thread while recompiled code allocates one for
 * a spawned worker, so the allocator itself must be thread-safe. */
static volatile LONG g_worker_stack_used[XBOX_WORKER_STACK_COUNT];

int xbox_worker_stack_alloc(void)
{
    int i;
    for (i = 0; i < XBOX_WORKER_STACK_COUNT; i++) {
        /* Slices carve the main stack region, which shrinks for large images
         * (xbox_memory_layout.h): hand out only the ones that fit in it. */
        if ((uint32_t)(i + 1) * XBOX_WORKER_STACK_SIZE > XBOX_STACK_SIZE)
            break;
        if (InterlockedCompareExchange(&g_worker_stack_used[i], 1, 0) == 0)
            return i;
    }
    return -1;  /* all slices in use */
}

void xbox_worker_stack_free(int slot)
{
    if (slot >= 0 && slot < XBOX_WORKER_STACK_COUNT)
        InterlockedExchange(&g_worker_stack_used[slot], 0);
}

/* ============================================================================
 * One host core for the title's threads
 *
 * The console has one CPU, and titles lean on it: two threads of equal
 * priority only interleave at a quantum boundary or a wait, so a short
 * read-modify-write on a shared global never sees the other thread's half.
 * One title's level load spawns a loader thread, and both it and the main
 * thread add lights to one global pool with "slot = count; fill; count =
 * slot + 1". On two host cores the two loops ran at the same time and lost
 * each other's entries, and every terrain piece baked from the mangled pool
 * came out black. Pinning every guest thread
 * to one core gives the console's interleaving back: the host still
 * preempts at its tick, but inside a window of a few instructions that is
 * as rare as it was on the hardware.
 *
 * Pinned: the main guest thread and every PsCreateSystemThreadEx worker,
 * the threads the title schedules. Not pinned: the kernel timer thread,
 * which runs the title's DPCs and timer routines, and the device models'
 * threads (APU, OHCI, nv2a), which deliver ISRs while the one-CPU gate is
 * free. They do run lifted code, but they stand in for interrupts, which
 * on the console ran between any two instructions of the thread they
 * interrupted; the gate already orders them against guest code at
 * DISPATCH_LEVEL, and putting them on the guest core would queue a DPC
 * behind a main thread spinning in its frame wait, the latency the
 * DPC-on-raise work (kernel_hal.c) removed. The GPU and the audio keep
 * their cores for the same reason.
 *
 * Opt-in, like the one-CPU gate it was made beside: RECOMP_GUEST_CPUS=one
 * pins to the lowest core the process may use, =<n> picks the core (cpu 0
 * takes most of the IRQ work on Linux). Unset or =all, the title's threads
 * go wherever the host scheduler puts them.
 */
DWORD_PTR xbox_GuestCpuMask(void)
{
    const char *mode = recomp_env(RENV_GUEST_CPUS);
    DWORD_PTR proc = 0, sys = 0;

    if (!mode || !*mode || !strcmp(mode, "all"))
        return 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) || !proc)
        return 0;
    /* =<n>: that core, when the process may use it; =one: the lowest. */
    if (*mode >= '0' && *mode <= '9') {
        long n = strtol(mode, NULL, 10);
        if (n >= 0 && n < (long)(8 * sizeof proc) && (proc & ((DWORD_PTR)1 << n)))
            return (DWORD_PTR)1 << n;
        fprintf(stderr, "  [KERNEL] RECOMP_GUEST_CPUS=%s: not a core the process may"
                        " use (mask %#lx); taking the lowest\n", mode,
                (unsigned long)proc);
    }
    /* The lowest core the process may use: fixed, so every thread lands
     * on the same one whatever core it was created from. */
    return proc & (DWORD_PTR)(-(intptr_t)proc);
}

void xbox_GuestThreadPin(const char *role)
{
    static int announced, failed;
    DWORD_PTR mask = xbox_GuestCpuMask();
    int core = 0;

    if (!mask)
        return;
    while (!((mask >> core) & 1))
        core++;
    if (!SetThreadAffinityMask(GetCurrentThread(), mask)) {
        /* Not one core after all: priorities would not exclude. */
        if (!InterlockedExchange(&s_guest_pin_failed, 1))
            xbox_GuestPriorityReloadConfig();
        if (!failed) {
            failed = 1;
            fprintf(stderr, "  [KERNEL] guest threads: this host sets no thread"
                            " affinity; the title's threads stay on every core\n");
            fflush(stderr);
        }
        return;
    }
    if (!announced) {
        announced = 1;
        fprintf(stderr, "  [KERNEL] guest threads on one host core (cpu %d),"
                        " as on the console (RECOMP_GUEST_CPUS=%s)\n",
                core, recomp_env(RENV_GUEST_CPUS));
        fflush(stderr);
    }
    xbox_log(XBOX_LOG_DEBUG, XBOX_LOG_THREAD, "guest thread %s on cpu %d",
             role ? role : "?", core);
}
