/*
 * kernel_rtl.c - Xbox Runtime Library Functions
 *
 * Implements Rtl* functions: critical sections, string init/conversion,
 * NTSTATUS→Win32 error mapping, time conversion, sprintf variants.
 *
 * Most of these map 1:1 to Win32 CRT functions.
 */

#include "kernel.h"
#include "recomp_env.h"
/* RECOMP_TLS, and the guest stack pointer the contention report walks. */
#include "xbox_memory_layout.h"
#include "kernel_guest_unwind.h"
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>

/* ============================================================================
 * String Initialization
 * ============================================================================ */

VOID __stdcall xbox_RtlInitAnsiString(PXBOX_ANSI_STRING DestinationString, const char* SourceString)
{
    if (SourceString) {
        USHORT len = (USHORT)strlen(SourceString);
        DestinationString->Length = len;
        DestinationString->MaximumLength = len + 1;
        DestinationString->Buffer = (PCHAR)SourceString;
    } else {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
    }
}

VOID __stdcall xbox_RtlInitUnicodeString(PXBOX_UNICODE_STRING DestinationString, const WCHAR* SourceString)
{
    if (SourceString) {
        USHORT len = (USHORT)(xbox_wcslen(SourceString) * sizeof(WCHAR));
        DestinationString->Length = len;
        DestinationString->MaximumLength = len + sizeof(WCHAR);
        DestinationString->Buffer = (PWCHAR)SourceString;
    } else {
        DestinationString->Length = 0;
        DestinationString->MaximumLength = 0;
        DestinationString->Buffer = NULL;
    }
}

/* ============================================================================
 * String Conversion (ANSI ↔ Unicode)
 * ============================================================================ */

NTSTATUS __stdcall xbox_RtlAnsiStringToUnicodeString(
    PXBOX_UNICODE_STRING DestinationString,
    PXBOX_ANSI_STRING SourceString,
    BOOLEAN AllocateDestinationString)
{
    ULONG unicode_len;

    if (!DestinationString || !SourceString)
        return STATUS_INVALID_PARAMETER;

    unicode_len = (SourceString->Length + 1) * sizeof(WCHAR);

    if (AllocateDestinationString) {
        DestinationString->Buffer = (PWCHAR)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, unicode_len);
        if (!DestinationString->Buffer)
            return STATUS_NO_MEMORY;
        DestinationString->MaximumLength = (USHORT)unicode_len;
    } else if (DestinationString->MaximumLength < unicode_len) {
        return STATUS_BUFFER_OVERFLOW;
    }

    int result = MultiByteToWideChar(CP_ACP, 0,
        SourceString->Buffer, SourceString->Length,
        DestinationString->Buffer, DestinationString->MaximumLength / sizeof(WCHAR));

    if (result > 0) {
        DestinationString->Length = (USHORT)(result * sizeof(WCHAR));
        DestinationString->Buffer[result] = L'\0';
        return STATUS_SUCCESS;
    }

    return STATUS_UNSUCCESSFUL;
}

NTSTATUS __stdcall xbox_RtlUnicodeStringToAnsiString(
    PXBOX_ANSI_STRING DestinationString,
    PXBOX_UNICODE_STRING SourceString,
    BOOLEAN AllocateDestinationString)
{
    ULONG ansi_len;

    if (!DestinationString || !SourceString)
        return STATUS_INVALID_PARAMETER;

    ansi_len = SourceString->Length / sizeof(WCHAR) + 1;

    if (AllocateDestinationString) {
        DestinationString->Buffer = (PCHAR)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ansi_len);
        if (!DestinationString->Buffer)
            return STATUS_NO_MEMORY;
        DestinationString->MaximumLength = (USHORT)ansi_len;
    } else if (DestinationString->MaximumLength < ansi_len) {
        return STATUS_BUFFER_OVERFLOW;
    }

    int result = WideCharToMultiByte(CP_ACP, 0,
        SourceString->Buffer, SourceString->Length / sizeof(WCHAR),
        DestinationString->Buffer, DestinationString->MaximumLength,
        NULL, NULL);

    if (result >= 0) {
        DestinationString->Length = (USHORT)result;
        if ((USHORT)result < DestinationString->MaximumLength)
            DestinationString->Buffer[result] = '\0';
        return STATUS_SUCCESS;
    }

    return STATUS_UNSUCCESSFUL;
}

/* ============================================================================
 * String Comparison
 * ============================================================================ */

BOOLEAN __stdcall xbox_RtlEqualString(
    PXBOX_ANSI_STRING String1,
    PXBOX_ANSI_STRING String2,
    BOOLEAN CaseInSensitive)
{
    if (String1->Length != String2->Length)
        return FALSE;

    if (CaseInSensitive)
        return _strnicmp(String1->Buffer, String2->Buffer, String1->Length) == 0;
    else
        return strncmp(String1->Buffer, String2->Buffer, String1->Length) == 0;
}

/*
 * RtlCompareMemoryUlong - Scans memory for a ULONG pattern.
 * Returns the number of bytes that matched.
 */
ULONG __stdcall xbox_RtlCompareMemoryUlong(PVOID Source, ULONG Length, ULONG Pattern)
{
    PULONG src = (PULONG)Source;
    ULONG count = Length / sizeof(ULONG);

    for (ULONG i = 0; i < count; i++) {
        if (src[i] != Pattern)
            return i * sizeof(ULONG);
    }
    return count * sizeof(ULONG);
}

/* ============================================================================
 * Critical Sections (direct 1:1 mapping)
 * ============================================================================ */

/*
 * Critical sections, shadowed onto real host locks.
 *
 * These used to be no-ops, on the stated grounds that every Xbox thread ran
 * synchronously so there was no contention. That stopped being true when
 * PsCreateSystemThreadEx began spawning real threads: a title's worker and its
 * main thread now run at the same time on different host threads, and the
 * locks the title takes to keep them apart did nothing.
 *
 * The failure that produced is worth describing, because it looks like
 * anything but a lock. Half-Life 2's level load faulted intermittently -- four
 * runs, three different functions, one clean -- and any attempt to observe it
 * made it disappear, including two plain stores to globals. Registers held
 * fragments of strings where pointers belonged, which is what a half-updated
 * structure looks like from the other thread.
 *
 * The Xbox RTL_CRITICAL_SECTION is 20 bytes of 32-bit layout and a Win32
 * CRITICAL_SECTION is 40 bytes of 64-bit layout, so the guest's own structure
 * cannot back a host lock. Shadow it instead: the guest pointer is the key,
 * the host lock lives here, and the guest's bytes are left alone. Win32
 * critical sections are recursive, which matches RTL semantics.
 *
 * Lazily created on first use rather than in RtlInitializeCriticalSection,
 * because a title can perfectly well use a statically zeroed one it never
 * announced.
 */
#define XBOX_CS_TABLE_SIZE 4096

typedef struct {
    uintptr_t        key;        /* guest critical section; 0 means free */
    CRITICAL_SECTION cs;
    /* Who holds it, and the guest call site that took it.
     *
     * A deadlock report can already say which lock and which thread. What it
     * cannot say is where the holder took it, and that is the only part that
     * points at code. Written after the lock is held and cleared as the last
     * recursion is released, so a waiter reads a consistent pair or a stale
     * one -- never a torn address. Nothing depends on them being current;
     * they exist to be printed. */
    volatile uint32_t      owner_site;
    volatile unsigned long owner_tid;
    volatile long          depth;
} XBOX_CS_SLOT;

static XBOX_CS_SLOT g_cs_table[XBOX_CS_TABLE_SIZE];

/* The slot a shadow lock lives in, or NULL if it is not one of ours --
 * RECOMP_CS_MODE=single hands out a lock that belongs to no slot. */
static XBOX_CS_SLOT* xbox_cs_slot_of(CRITICAL_SECTION* cs)
{
    char* p = (char*)cs;
    if (p < (char*)&g_cs_table[0]
            || p >= (char*)&g_cs_table[XBOX_CS_TABLE_SIZE])
        return NULL;
    return (XBOX_CS_SLOT*)(p - offsetof(XBOX_CS_SLOT, cs));
}
static SRWLOCK      g_cs_table_lock = SRWLOCK_INIT;
static int          g_cs_table_full;

/* RECOMP_CS_MODE=single puts every guest critical section behind one recursive
 * lock.
 *
 * Deadlock-free by construction -- there is only one lock, so there is no order
 * to invert -- and deliberately NOT the default. A title that deadlocks under
 * real locks is telling you its threads are reaching a place the console's
 * would not, and collapsing the hierarchy hides that rather than answering it.
 * What it is good for is deciding whether a lock cycle is the last thing in the
 * way: if the title still does not get further with this on, the cycle was not
 * what was stopping it.
 *
 * Safe only because guest code here never holds a lock while waiting on another
 * guest thread to make progress -- the runtime's own I/O completes
 * synchronously. That would not hold in general.
 */
static CRITICAL_SECTION g_cs_single;
static INIT_ONCE g_cs_single_once = INIT_ONCE_STATIC_INIT;
static int g_cs_single_mode = -1;   /* 0 shadow, 1 single, 2 guest-struct */

/* ---- the guest-struct mode ---------------------------------------------
 *
 * The shadow mode maps every guest lock onto a host CRITICAL_SECTION --
 * correct, and it costs a host Enter and Leave per call, which a title
 * whose loader locks per block parsed pays a million times over (three
 * quarters of the process inside ntdll).
 *
 * This mode runs the lock on the guest's own bytes. The Xbox layout,
 * MEASURED from the structures the titles actually hand over (dumped at
 * first use -- see RECOMP_CS_DUMP): a 28-byte structure with the type/
 * size header and a self-linked LIST_ENTRY first, then the lock state:
 *
 *   +0x00  USHORT Type (=1), USHORT Size       0x00040001 as measured
 *   +0x04  reserved (zero)
 *   +0x08  LIST_ENTRY Flink/Blink (self-linked when initialised)
 *   +0x10  LONG LockCount    (-1 = free)
 *   +0x14  LONG RecursionCount
 *   +0x18  HANDLE OwningThread
 *
 * Not the NT layout: the state sits at +0x10, not +0x04. Structures that
 * do not read as critical sections at all (the XDK hands some over as
 * plain tokens) fall back to the shadow; which is which is the header
 * word at +0x00 -- the initialiser's own marker, written also by the
 * statically-zeroed claim -- so the classification lives in the lock and
 * cannot disagree with itself between threads. Waits sleep on a host
 * semaphore, one per lock for the lock's life. The owner field holds the
 * taking thread's TIB address: a guest pointer every thread that runs
 * guest code has. Off by default (RECOMP_CS_MODE=guest). */
extern ptrdiff_t g_xbox_mem_offset;   /* fully declared below */

static uint32_t xbox_cs_guest_tid(void)
{
    return g_fs_base ? g_fs_base : (uint32_t)GetCurrentThreadId();
}

/* A guest-bytes lock carries the header the XDK's own initialiser writes:
 * Type 1, Size 4. That word is the classification -- it lives in the lock
 * itself, so it cannot be evicted out from under a thread that holds the
 * lock, which is what a memoised classification suffered from: an evicted
 * entry sent the next Enter to the shadow path while another thread held
 * the guest bytes, and the two paths then guarded the same lock
 * independently. RtlInitializeCriticalSection writes the marker, the
 * statically-zeroed claim below writes it, and nothing else does -- a
 * token the XDK hands over that is not a critical section never carries
 * it and always takes the shadow. */
#define CS_GUEST_MARKER 0x00040001u

static int cs_guest_is_cs(const uint8_t* g)
{
    return *(volatile const uint32_t*)(g + 0x00) == CS_GUEST_MARKER;
}

#define CS_SEM_TABLE 4096u
static struct { uint32_t key; HANDLE sem; } g_cs_sem_memo[CS_SEM_TABLE];
static CRITICAL_SECTION g_cs_sem_lock;
static INIT_ONCE g_cs_sem_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK xbox_cs_sem_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_cs_sem_lock);
    return TRUE;
}

/* One semaphore per lock, for the lock's life. Every path runs under one
 * host lock, and the table is probed and insert-only: a slot is never
 * re-keyed, so two racing first callers cannot each create a semaphore
 * and then have a waiter sleep on one while the releaser signals the
 * other, and a handle once handed out is the handle every future caller
 * gets. Lookup-only (create == 0) never inserts; a lock the fast path
 * runs on always has its entry, because the waiter that needed it passed
 * here first. */
static HANDLE xbox_cs_sem(uint32_t cs_va, int create)
{
    uint32_t home = (cs_va >> 4) & (CS_SEM_TABLE - 1u);
    HANDLE h = NULL;
    size_t i;

    InitOnceExecuteOnce(&g_cs_sem_once, xbox_cs_sem_init, NULL, NULL);
    EnterCriticalSection(&g_cs_sem_lock);
    for (i = 0; i < CS_SEM_TABLE; i++) {
        uint32_t slot = (home + (uint32_t)i) & (CS_SEM_TABLE - 1u);
        if (g_cs_sem_memo[slot].key == cs_va) {
            h = g_cs_sem_memo[slot].sem;
            break;
        }
        if (g_cs_sem_memo[slot].key == 0) {
            if (create) {
                h = CreateSemaphoreW(NULL, 0, 0x7FFFFFFF, NULL);
                if (h) {
                    g_cs_sem_memo[slot].sem = h;
                    g_cs_sem_memo[slot].key = cs_va;   /* published last */
                }
            }
            break;
        }
    }
    LeaveCriticalSection(&g_cs_sem_lock);
    return h;
}

static BOOL CALLBACK xbox_cs_single_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_cs_single);
    return TRUE;
}

static CRITICAL_SECTION* xbox_cs_shadow(PRTL_CRITICAL_SECTION guest)
{
    if (g_cs_single_mode < 0) {
        const char* mode = recomp_env(RENV_CS_MODE);
        g_cs_single_mode = !mode ? 0
                       : !strcmp(mode, "single") ? 1
                       : !strcmp(mode, "guest") ? 2 : 0;
        if (g_cs_single_mode == 1)
            fprintf(stderr, "  [CS] cs_mode=single: every guest lock "
                            "shares one recursive lock\n");
    }
    if (g_cs_single_mode == 1) {
        if (!guest)
            return NULL;
        InitOnceExecuteOnce(&g_cs_single_once, xbox_cs_single_init, NULL, NULL);
        return &g_cs_single;
    }
    /* Mode 2 (guest bytes) falls through to the ordinary shadow: the fast
     * path owns the guest bytes of the locks it classified, and everything
     * else -- tokens the XDK hands over that are not critical sections --
     * needs exactly the per-address shadow mode 0 provides. The one
     * shared lock is wrong here: it serialises unrelated fallback objects
     * against each other, which mode 0 never did. */
    uintptr_t key = (uintptr_t)guest;
    CRITICAL_SECTION* found = NULL;
    size_t home, i;

    if (!key)
        return NULL;
    home = (size_t)((key >> 4) % XBOX_CS_TABLE_SIZE);

    /* Shared pass first: after start-up almost every call finds an existing
     * entry, and taking the table exclusively for each of those would put a
     * global serialisation point in front of the title's own locks. */
    AcquireSRWLockShared(&g_cs_table_lock);
    for (i = 0; i < XBOX_CS_TABLE_SIZE; i++) {
        XBOX_CS_SLOT* slot = &g_cs_table[(home + i) % XBOX_CS_TABLE_SIZE];
        if (slot->key == key) { found = &slot->cs; break; }
        if (slot->key == 0) break;
    }
    ReleaseSRWLockShared(&g_cs_table_lock);
    if (found)
        return found;

    AcquireSRWLockExclusive(&g_cs_table_lock);
    for (i = 0; i < XBOX_CS_TABLE_SIZE; i++) {
        XBOX_CS_SLOT* slot = &g_cs_table[(home + i) % XBOX_CS_TABLE_SIZE];
        if (slot->key == key) { found = &slot->cs; break; }
        if (slot->key == 0) {
            InitializeCriticalSection(&slot->cs);
            slot->key = key;             /* published last: a shared reader
                                          * that sees the key sees a live
                                          * lock behind it */
            found = &slot->cs;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_cs_table_lock);

    if (!found && !g_cs_table_full) {
        g_cs_table_full = 1;
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_RTL,
                 "critical-section table full at %d entries; further locks "
                 "are unprotected", XBOX_CS_TABLE_SIZE);
    }
    return found;
}

/* Contention is worth saying out loud.
 *
 * Now that these locks are real, a title that leaks one -- or a thread of ours
 * that holds one somewhere the console's would not -- deadlocks instead of
 * sailing through. That looks like a hang with no output at all, so the first
 * time a lock is actually contended, say which one and who is waiting.
 * TryEnter first, so the common uncontended path costs nothing extra.
 */
/* The guest VA is what cross-references against a disassembly; the native
 * pointer does not. */
extern ptrdiff_t g_xbox_mem_offset;

extern RECOMP_TLS uint32_t g_esp;
extern uint32_t g_xbox_code_lo, g_xbox_code_hi;

/* A guest backtrace, printed where the guest is standing.
 *
 * This runs on the guest thread -- g_esp is thread-local and therefore real
 * here, which it is not in the watchdog or any sampling thread. Lifted calls
 * push their guest return address before jumping, so scanning the stack for
 * words that land in the code range recovers the chain. Approximate by
 * construction: a stale value from an earlier call can look like a frame. It
 * is still the difference between knowing two threads are deadlocked and
 * knowing which two paths did it. */
static void xbox_guest_backtrace(int depth)
{
    uint32_t sp = g_esp;
    int shown = 0;
    int i;

    if (!sp || !g_xbox_code_hi)
        return;
    for (i = 0; i < 256 && shown < depth; i++) {
        uint32_t word = *(const uint32_t *)((uintptr_t)(sp + i * 4)
                                            + g_xbox_mem_offset);
        if (word >= g_xbox_code_lo && word < g_xbox_code_hi) {
            fprintf(stderr, "  [CS]     guest 0x%08X\n", word);
            shown++;
        }
    }
}

static LONG g_cs_contention_reports;
static LONG g_cs_enters, g_cs_leaves;

/* Which CRT lock is this?
 *
 * MSVC keeps its internal locks in a table of {CRITICAL_SECTION*, refcount}
 * pairs, so a contended address can be named by its index rather than left as
 * a bare pointer. The index is what the CRT's own headers document: 1 is the
 * stdio scan lock, 4 the heap, and 16 upwards are the per-stream locks. The
 * table's address is per-title, so it is supplied rather than assumed.
 */
static uint32_t g_crt_lock_table, g_crt_lock_count;

void xbox_SetCrtLockTable(uint32_t table_va, uint32_t count)
{
    g_crt_lock_table = table_va;
    g_crt_lock_count = count;
}

static int xbox_crt_lock_index(uint32_t guest_va)
{
    uint32_t i;

    if (!g_crt_lock_table)
        return -1;
    for (i = 0; i < g_crt_lock_count; i++) {
        uint32_t slot = *(const uint32_t *)((uintptr_t)(g_crt_lock_table + i * 8)
                                            + g_xbox_mem_offset);
        if (slot == guest_va)
            return (int)i;
    }
    return -1;
}

/* Every acquisition and release of a lock the CRT names, in order.
 *
 * A deadlock report says which two locks are crossed but not how they got that
 * way, and the two candidate explanations need opposite fixes: the title really
 * does take them in two orders (its problem, and it shipped, so unlikely), or
 * this runtime dropped a release somewhere and a lock that should be free is
 * still held (our problem). The order in this log tells them apart.
 *
 * Gated on RECOMP_CS_TRACE_CRT because it is one table scan per lock operation
 * and the CRT locks are hot. */
static void crt_lock_trace(const char *what, PRTL_CRITICAL_SECTION guest)
{
    static int enabled = -1;
    int idx;

    static int all;
    uint32_t va;

    if (enabled < 0) {
        const char *v = recomp_env(RENV_CS_TRACE_CRT);
        enabled = v != NULL;
        all = v && !strcmp(v, "all");
    }
    if (!enabled)
        return;
    va = (uint32_t)((uintptr_t)guest - (uintptr_t)g_xbox_mem_offset);
    idx = xbox_crt_lock_index(va);
    /* "all" logs by address as well as index. Whether a lock's release is
     * missing or merely unrecognised by the index lookup are different bugs,
     * and only the raw address separates them. */
    if (all) {
        fprintf(stderr, "  [CSTRACE] t%-6lu %-4s 0x%08X idx %d\n",
                GetCurrentThreadId(), what, va, idx);
        fflush(stderr);
        return;
    }
    if (idx < 0)
        return;
    fprintf(stderr, "  [CSTRACE] t%-6lu %-4s lock %d\n",
            GetCurrentThreadId(), what, idx);
    fflush(stderr);
}

extern RECOMP_TLS uint32_t g_xbox_kernel_caller;

/* RECOMP_CS_MODE=single's lock has no slot to say who holds it; the guest
 * unwind still has to let go of this thread's recursions on it. */
static RECOMP_TLS long t_cs_single_depth;
/* RECOMP_CS_WATCH=<guest address>: every initialise, take, wait and release
 * of that one lock, in either mode, with the lock's count, recursion and
 * owner as the guest bytes hold them, the kernel call's site and the guest
 * stack. A lock found free under a sleeping waiter was reset or released
 * by someone; this log says who. */
static void cs_watch(const char *what, PRTL_CRITICAL_SECTION guest)
{
    static int watch = -1;
    static uint32_t watch_va;
    const uint8_t *g = (const uint8_t*)guest;
    uint32_t va;

    if (watch < 0) {
        const char *w = recomp_env(RENV_CS_WATCH);
        watch_va = w ? (uint32_t)strtoul(w, NULL, 0) : 0;
        watch = w != NULL;
    }
    if (!watch)
        return;
    va = (uint32_t)((uintptr_t)guest - (uintptr_t)g_xbox_mem_offset);
    if (va != watch_va)
        return;
    fprintf(stderr, "  [CSWATCH] t%-6lu %-5s 0x%08X count %ld rec %lu owner"
                    " 0x%08X site 0x%08X\n",
            GetCurrentThreadId(), what, va,
            (long)*(const volatile int32_t*)(g + 0x10),
            (unsigned long)*(const volatile uint32_t*)(g + 0x14),
            *(const volatile uint32_t*)(g + 0x18), g_xbox_kernel_caller);
    xbox_guest_backtrace(8);
    fflush(stderr);
}

static void xbox_cs_note_owner(CRITICAL_SECTION* cs)
{
    XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
    if (!slot) {
        if (cs == &g_cs_single)
            t_cs_single_depth++;
        return;
    }
    slot->owner_site = g_xbox_kernel_caller;
    slot->owner_tid  = GetCurrentThreadId();
    slot->depth++;
}

static void xbox_cs_clear_owner(CRITICAL_SECTION* cs)
{
    XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
    if (!slot) {
        if (cs == &g_cs_single && t_cs_single_depth > 0)
            t_cs_single_depth--;
        return;
    }
    if (--slot->depth <= 0) {
        slot->depth = 0;
        slot->owner_tid = 0;
    }
}

/* The deterministic ring: the holder is another guest thread, which needs
 * the turn to get out, so the waiter hands it on and retries each time the
 * turn comes back. */
static int cs_det_try(void *ctx)
{
    return TryEnterCriticalSection((CRITICAL_SECTION *)ctx) != 0;
}

VOID __stdcall xbox_RtlEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    if (g_cs_single_mode == 2) {           /* guest-struct mode */
        uint8_t* g = (uint8_t*)CriticalSection;
        uint32_t gva = (uint32_t)((uintptr_t)g - (uintptr_t)g_xbox_mem_offset);
        volatile LONG* lock = (volatile LONG*)(g + 0x10);
        uint32_t* rec  = (uint32_t*)(g + 0x14);
        volatile uint32_t* owner = (volatile uint32_t*)(g + 0x18);
        uint32_t me = xbox_cs_guest_tid();
        LONG v;
        cs_watch("take", CriticalSection);
        v = InterlockedCompareExchange(lock, 0, -1);
        if (cs_guest_is_cs(g)) {
            if (v == -1) {                 /* was free: ours */
                *owner = me;
                *rec = 1;
                return;
            }
            if (*owner == me) {            /* ours: recurse */
                InterlockedIncrement(lock);
                (*rec)++;
                return;
            }
            {
                LONG v2 = InterlockedIncrement(lock);
                if (v2 == 0 || *owner == me) {
                    if (*owner != me) { *owner = me; *rec = 1; }
                    else (*rec)++;
                    return;
                }
                HANDLE sem = xbox_cs_sem(gva, 1);
                if (sem) {
                    cs_watch("wait", CriticalSection);
                    WaitForSingleObject(sem, INFINITE);
                    *owner = me;
                    *rec = 1;
                    cs_watch("woke", CriticalSection);
                } else {
                    /* No semaphore room (table full): the bytes are still
                     * ours to wait on -- spin at yield priority rather than
                     * split the lock with the shadow path. */
                    while (InterlockedCompareExchange(lock, 0, -1) != -1)
                        SwitchToThread();
                    *owner = me;
                    *rec = 1;
                }
            }
            return;
        }
        if (v == 0 && *owner == 0 && *rec == 0
                  && *(volatile uint32_t*)(g + 0x08) == 0) {
            /* Statically zeroed, never announced: claim by ownership. The
             * list entry being nulled too keeps the claim conservative --
             * an initialised one is self-linked, not zero. The claim
             * writes the marker, which is what makes it a guest-bytes
             * lock from here on; the lock word goes to 0 (held, no
             * waiters) first, so a racing Enter that reads the marker
             * counts itself in and waits. -1 would mark it free while
             * owned, and the claimant's Leave would take it to -2. */
            if (InterlockedCompareExchange((volatile LONG*)owner,
                                           (LONG)me, 0) == 0) {
                *(volatile LONG*)lock = 0;          /* held by us, no waiters */
                *(volatile uint32_t*)(g + 0x00) = CS_GUEST_MARKER;
                *rec = 1;
                return;
            }
        }
        /* Not a guest-bytes lock and not claimable: the shadow owns it. */
    }
    {
    CRITICAL_SECTION* cs = xbox_cs_shadow(CriticalSection);
    if (!cs)
        return;
    InterlockedIncrement(&g_cs_enters);
    crt_lock_trace("take", CriticalSection);
    cs_watch("take", CriticalSection);
    if (TryEnterCriticalSection(cs)) {
        xbox_cs_note_owner(cs);
        return;
    }
    if (InterlockedIncrement(&g_cs_contention_reports) <= 16) {
        fprintf(stderr, "  [CS] thread %lu waiting on guest lock 0x%08X"
                        " (held by thread %lu)\n",
                GetCurrentThreadId(),
                (uint32_t)((uintptr_t)CriticalSection
                           - (uintptr_t)g_xbox_mem_offset),
                (unsigned long)(uintptr_t)cs->OwningThread);
        {
            int idx = xbox_crt_lock_index(
                (uint32_t)((uintptr_t)CriticalSection
                           - (uintptr_t)g_xbox_mem_offset));
            if (idx >= 0)
                fprintf(stderr, "  [CS]   that is CRT lock %d\n", idx);
        }
        {
            /* Where the holder took it. The waiter's own backtrace below
             * says who is blocked; this is the half that says who to look
             * at. */
            XBOX_CS_SLOT* slot = xbox_cs_slot_of(cs);
            if (slot && slot->owner_tid)
                fprintf(stderr, "  [CS]   holder thread %lu took it at guest"
                                " 0x%08X (depth %ld)\n",
                        slot->owner_tid, slot->owner_site, slot->depth);
        }
        fprintf(stderr, "  [CS] enters=%ld leaves=%ld (outstanding %ld)\n",
                g_cs_enters, g_cs_leaves, g_cs_enters - g_cs_leaves);
        xbox_guest_backtrace(10);
        fflush(stderr);
    }
    /* Contended: the holder is a guest thread that needs the CPU to leave
     * it (RECOMP_GUEST_LOCK), so tell the waiters the CPU is free now. */
    if (xbox_GuestDetThread())
        xbox_GuestDetBlock(cs_det_try, cs, 0,
                           (uint32_t)((uintptr_t)CriticalSection
                                      - (uintptr_t)g_xbox_mem_offset));
    else {
        xbox_GuestCpuBlocked();
        EnterCriticalSection(cs);
    }
    xbox_cs_note_owner(cs);
    /* A reset that came while this thread waited: the lock is noted as its
     * own, so the unwind lets go of it with the rest. */
    xbox_GuestUnwindPoint(XBOX_UNWIND_CS,
                          (uint32_t)((uintptr_t)CriticalSection
                                     - (uintptr_t)g_xbox_mem_offset));
    if (g_cs_contention_reports <= 16) {
        fprintf(stderr, "  [CS] thread %lu acquired 0x%08X\n",
                GetCurrentThreadId(),
                (uint32_t)((uintptr_t)CriticalSection
                           - (uintptr_t)g_xbox_mem_offset));
        fflush(stderr);
    }
    }
}

/* Takes the same lock Enter and Leave use, in either mode: a lock taken
 * here is released by Leave, so a table of its own left Leave releasing a
 * host lock the thread never took. */
BOOLEAN __stdcall xbox_RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    CRITICAL_SECTION* cs;

    cs_watch("try", CriticalSection);
    if (g_cs_single_mode < 0)
        (void)xbox_cs_shadow(CriticalSection);      /* reads the mode */
    if (g_cs_single_mode == 2) {
        uint8_t* g = (uint8_t*)CriticalSection;
        volatile LONG* lock = (volatile LONG*)(g + 0x10);
        uint32_t* rec  = (uint32_t*)(g + 0x14);
        volatile uint32_t* owner = (volatile uint32_t*)(g + 0x18);
        uint32_t me = xbox_cs_guest_tid();
        if (cs_guest_is_cs(g)) {
            if (InterlockedCompareExchange(lock, 0, -1) == -1) {
                *owner = me;
                *rec = 1;
                return TRUE;
            }
            if (*owner == me) {
                InterlockedIncrement(lock);
                (*rec)++;
                return TRUE;
            }
            return FALSE;
        }
        if (*lock == 0 && *owner == 0 && *rec == 0
                       && *(volatile uint32_t*)(g + 0x08) == 0
                       && InterlockedCompareExchange((volatile LONG*)owner,
                                                     (LONG)me, 0) == 0) {
            /* Statically zeroed: claimed as Enter claims it. */
            *(volatile LONG*)lock = 0;
            *(volatile uint32_t*)(g + 0x00) = CS_GUEST_MARKER;
            *rec = 1;
            return TRUE;
        }
    }
    /* A title pairs TryEnter with a plain Leave and other threads take the
     * section with a plain Enter, so this is Enter's shadow (in Quantum
     * Redshift the music manager's section). No shadow (a full
     * table): unprotected, as Enter treats it, never a TryEnter that fails
     * for good. */
    cs = xbox_cs_shadow(CriticalSection);
    if (!cs)
        return TRUE;
    if (!TryEnterCriticalSection(cs))
        return FALSE;
    InterlockedIncrement(&g_cs_enters);
    crt_lock_trace("take", CriticalSection);
    xbox_cs_note_owner(cs);
    return TRUE;
}

VOID __stdcall xbox_RtlLeaveCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    if (g_cs_single_mode == 2 && cs_guest_is_cs((const uint8_t*)CriticalSection)) {
        uint8_t* g = (uint8_t*)CriticalSection;
        uint32_t gva = (uint32_t)((uintptr_t)g - (uintptr_t)g_xbox_mem_offset);
        volatile LONG* lock = (volatile LONG*)(g + 0x10);
        uint32_t* rec  = (uint32_t*)(g + 0x14);
        volatile uint32_t* owner = (volatile uint32_t*)(g + 0x18);
        cs_watch("drop", CriticalSection);
        if (*owner != xbox_cs_guest_tid())
            return;                        /* not ours: ignore, as the shadow does */
        if (--(*rec) == 0) {
            *owner = 0;
            if (InterlockedDecrement(lock) >= 0) {  /* waiters pending */
                /* Created here if need be: a waiter counts itself in before
                 * it makes the semaphore, and a release in between was lost. */
                HANDLE sem = xbox_cs_sem(gva, 1);
                if (sem)
                    ReleaseSemaphore(sem, 1, NULL);
            }
        } else {
            InterlockedDecrement(lock);
        }
        return;
    }
    {
    CRITICAL_SECTION* cs = xbox_cs_shadow(CriticalSection);
    if (cs) {
        InterlockedIncrement(&g_cs_leaves);
        crt_lock_trace("drop", CriticalSection);
        cs_watch("drop", CriticalSection);
        xbox_cs_clear_owner(cs);
        LeaveCriticalSection(cs);
    }
    }
}

/* The guest unwind (kernel_guest_unwind.h): a thread leaving guest code for
 * a reset lets go of every guest lock it holds, each recursion, so the
 * threads that outlive the jump (the boot loop, a host thread) are not left
 * waiting on an owner that is gone. Only the owner writes its slots' owner
 * and depth, so reading them here without the table lock is safe. */
int xbox_RtlCsReleaseOwned(void)
{
    unsigned long me = GetCurrentThreadId();
    int released = 0;
    size_t i;

    for (i = 0; i < XBOX_CS_TABLE_SIZE; i++) {
        XBOX_CS_SLOT* slot = &g_cs_table[i];
        if (!slot->key || slot->owner_tid != me)
            continue;
        while (slot->owner_tid == me && slot->depth > 0) {
            xbox_cs_clear_owner(&slot->cs);
            LeaveCriticalSection(&slot->cs);
            released++;
        }
    }
    while (t_cs_single_depth > 0) {
        t_cs_single_depth--;
        LeaveCriticalSection(&g_cs_single);
        released++;
    }
    return released;
}

/* The records outlive their thread when it ends holding a lock, and the
 * host reuses thread ids: a later thread with this id would read them as
 * its own and leave a lock it never took. Each thread clears its own at its
 * part (the lock itself stays held, as a dead owner's does). */
void xbox_RtlCsForgetOwned(void)
{
    unsigned long me = GetCurrentThreadId();
    size_t i;

    for (i = 0; i < XBOX_CS_TABLE_SIZE; i++) {
        XBOX_CS_SLOT* slot = &g_cs_table[i];
        if (slot->key && slot->owner_tid == me) {
            slot->depth = 0;
            slot->owner_tid = 0;
        }
    }
    t_cs_single_depth = 0;
}

VOID __stdcall xbox_RtlInitializeCriticalSection(PRTL_CRITICAL_SECTION CriticalSection)
{
    cs_watch("init", CriticalSection);
    if (g_cs_single_mode == 2) {
        uint8_t* g = (uint8_t*)CriticalSection;
        *(uint32_t*)(g + 0x00) = 0x00040001u;   /* Type 1, Size 4 (as measured) */
        *(uint32_t*)(g + 0x04) = 0;
        *(uint32_t*)(g + 0x08) = (uint32_t)((uintptr_t)g + 0x08 - (uintptr_t)g_xbox_mem_offset);  /* Flink: self */
        *(uint32_t*)(g + 0x0C) = (uint32_t)((uintptr_t)g + 0x08 - (uintptr_t)g_xbox_mem_offset);  /* Blink: self */
        *(uint32_t*)(g + 0x10) = (uint32_t)-1;  /* LockCount: free */
        *(uint32_t*)(g + 0x14) = 0;              /* RecursionCount */
        *(uint32_t*)(g + 0x18) = 0;              /* OwningThread */
        return;
    }
    /* Creating the shadow here is not required -- Enter does it -- but doing
     * it now keeps the first Enter off the exclusive path. */
    (void)xbox_cs_shadow(CriticalSection);
}

/* ============================================================================
 * NTSTATUS → Win32 Error Code Mapping
 * ============================================================================ */

ULONG __stdcall xbox_RtlNtStatusToDosError(NTSTATUS Status)
{
    switch (Status) {
        case STATUS_SUCCESS:                    return ERROR_SUCCESS;
        case STATUS_INVALID_PARAMETER:          return ERROR_INVALID_PARAMETER;
        case STATUS_NO_MEMORY:                  return ERROR_NOT_ENOUGH_MEMORY;
        case STATUS_INSUFFICIENT_RESOURCES:     return ERROR_NO_SYSTEM_RESOURCES;
        case STATUS_ACCESS_DENIED:              return ERROR_ACCESS_DENIED;
        case STATUS_OBJECT_NAME_NOT_FOUND:      return ERROR_FILE_NOT_FOUND;
        case STATUS_OBJECT_PATH_NOT_FOUND:      return ERROR_PATH_NOT_FOUND;
        case STATUS_OBJECT_NAME_COLLISION:      return ERROR_ALREADY_EXISTS;
        case STATUS_NO_SUCH_FILE:               return ERROR_FILE_NOT_FOUND;
        case STATUS_END_OF_FILE:                return ERROR_HANDLE_EOF;
        case STATUS_INVALID_HANDLE:             return ERROR_INVALID_HANDLE;
        case STATUS_NOT_IMPLEMENTED:            return ERROR_CALL_NOT_IMPLEMENTED;
        case STATUS_UNSUCCESSFUL:               return ERROR_GEN_FAILURE;
        case STATUS_PENDING:                    return ERROR_IO_PENDING;
        case STATUS_BUFFER_OVERFLOW:            return ERROR_MORE_DATA;
        case STATUS_NO_MORE_FILES:              return ERROR_NO_MORE_FILES;
        case STATUS_NOT_SUPPORTED:              return ERROR_NOT_SUPPORTED;
        case STATUS_CANCELLED:                  return ERROR_CANCELLED;
        case STATUS_ALREADY_COMMITTED:          return ERROR_COMMITMENT_LIMIT;
        case STATUS_CONFLICTING_ADDRESSES:      return ERROR_INVALID_ADDRESS;
        default:
            /* Fall back to RtlNtStatusToDosError from ntdll if available */
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_RTL,
                "RtlNtStatusToDosError: unmapped status 0x%08X", Status);
            return ERROR_MR_MID_NOT_FOUND;
    }
}

/* ============================================================================
 * Time Conversion
 * ============================================================================ */

BOOLEAN __stdcall xbox_RtlTimeFieldsToTime(PXBOX_TIME_FIELDS TimeFields, PLARGE_INTEGER Time)
{
    SYSTEMTIME st;
    FILETIME ft;

    st.wYear         = (WORD)TimeFields->Year;
    st.wMonth        = (WORD)TimeFields->Month;
    st.wDayOfWeek    = (WORD)TimeFields->Weekday;
    st.wDay          = (WORD)TimeFields->Day;
    st.wHour         = (WORD)TimeFields->Hour;
    st.wMinute       = (WORD)TimeFields->Minute;
    st.wSecond       = (WORD)TimeFields->Second;
    st.wMilliseconds = (WORD)TimeFields->Milliseconds;

    if (!SystemTimeToFileTime(&st, &ft))
        return FALSE;

    Time->LowPart  = ft.dwLowDateTime;
    Time->HighPart = ft.dwHighDateTime;
    return TRUE;
}

VOID __stdcall xbox_RtlTimeToTimeFields(PLARGE_INTEGER Time, PXBOX_TIME_FIELDS TimeFields)
{
    FILETIME ft;
    SYSTEMTIME st;

    ft.dwLowDateTime  = Time->LowPart;
    ft.dwHighDateTime = Time->HighPart;

    if (FileTimeToSystemTime(&ft, &st)) {
        TimeFields->Year         = (SHORT)st.wYear;
        TimeFields->Month        = (SHORT)st.wMonth;
        TimeFields->Day          = (SHORT)st.wDay;
        TimeFields->Hour         = (SHORT)st.wHour;
        TimeFields->Minute       = (SHORT)st.wMinute;
        TimeFields->Second       = (SHORT)st.wSecond;
        TimeFields->Milliseconds = (SHORT)st.wMilliseconds;
        TimeFields->Weekday      = (SHORT)st.wDayOfWeek;
    } else {
        memset(TimeFields, 0, sizeof(XBOX_TIME_FIELDS));
    }
}

/* ============================================================================
 * Exception Handling
 * ============================================================================ */

VOID __stdcall xbox_RtlUnwind(PVOID TargetFrame, PVOID TargetIp, PVOID ExceptionRecord, PVOID ReturnValue)
{
    /* Delegate to Win32 RtlUnwind */
    RtlUnwind(TargetFrame, TargetIp, (PEXCEPTION_RECORD)ExceptionRecord, ReturnValue);
}

VOID __stdcall xbox_RtlRaiseException(PVOID ExceptionRecord)
{
    RaiseException(
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionCode,
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionFlags,
        ((PEXCEPTION_RECORD)ExceptionRecord)->NumberParameters,
        ((PEXCEPTION_RECORD)ExceptionRecord)->ExceptionInformation);
}

VOID __stdcall xbox_RtlRip(PCHAR ApiName, PCHAR Expression, PCHAR Message)
{
    xbox_log(XBOX_LOG_ERROR, XBOX_LOG_RTL, "RtlRip: %s - %s: %s",
        ApiName ? ApiName : "?",
        Expression ? Expression : "?",
        Message ? Message : "?");

#ifdef _DEBUG
    DebugBreak();
#endif
}

/* ============================================================================
 * String Formatting (Rtl sprintf variants → CRT)
 * ============================================================================ */

int __cdecl xbox_RtlSnprintf(char* buffer, size_t count, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsnprintf(buffer, count, format, args);
    va_end(args);
    return result;
}

int __cdecl xbox_RtlSprintf(char* buffer, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsprintf(buffer, format, args);
    va_end(args);
    return result;
}

int __cdecl xbox_RtlVsnprintf(char* buffer, size_t count, const char* format, va_list argptr)
{
    return vsnprintf(buffer, count, format, argptr);
}

int __cdecl xbox_RtlVsprintf(char* buffer, const char* format, va_list argptr)
{
    return vsprintf(buffer, format, argptr);
}
