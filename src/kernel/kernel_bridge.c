/**
 * kernel_bridge.c - Bridge between translated game code and kernel functions
 *
 * Problem:
 *   Translated game code calls kernel functions via indirect calls through
 *   the kernel thunk table at VA 0x0036B7C0. In the XBE file, these entries
 *   contain unresolved ordinals (0x80000000 | ordinal). On real Xbox hardware,
 *   the kernel loader replaces these with actual function pointers before the
 *   game runs.
 *
 * Solution:
 *   1. After xbox_MemoryLayoutInit copies .rdata, call xbox_kernel_bridge_init()
 *   2. Replace each ordinal entry in Xbox memory with a synthetic VA
 *   3. When RECOMP_ICALL encounters a synthetic VA, route it to a per-ordinal
 *      bridge function that reads args from the simulated Xbox stack, translates
 *      pointer arguments from Xbox VA→native, and calls the kernel function.
 *
 * Synthetic VA scheme:
 *   Each thunk slot i gets VA 0xFE000000 + i*4
 *   The lookup function checks this range and dispatches appropriately.
 *
 * Why per-ordinal bridges instead of a generic trampoline:
 *   Kernel functions receive Xbox pointers (32-bit VAs) that must be translated
 *   to native pointers by adding g_xbox_mem_offset. Different functions have
 *   different parameter layouts (pointer vs value), so each needs its own bridge.
 */

#if defined(__ANDROID__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* sched_setaffinity, CPU_SET: thread placement retries */
#endif
#include "kernel.h"
#include "kernel_missing.h"
#include "kernel_pacing.h"
#include "kernel_reset_probe.h"
#include "kernel_guest_unwind.h"
#include "guest_time.h"
#include "guest_state_hash.h"
#include "kernel_ramfs.h"
#include "recomp_env.h"
#include "platform/host_time.h"
#include "platform/host_prof.h"
#include "platform/mem_stats.h"
#include "platform/thread_place.h"
#include "recomp_exit_hook.h"
#include "guest_vmem.h"
#include "xbe_sections.h"
#include "kernel_missing.h"
#include "xbox_memory_layout.h"
#include "platform/host_time.h"
#include "recomp_icall_feedback.h"
#include "kernel_user_apc.h"
#include "usb_gamepad.h"   /* usb_gamepad_file_open: pad anchors */
#if defined(__ANDROID__)
#include "host_lifecycle.h" /* the timer waits while the app is away */
#include <errno.h>
#include <sched.h>
#include <unistd.h>         /* gettid */
#endif
#include <stdio.h>
#ifndef _WIN32
#include <pthread.h>
#endif
/* stdlib.h is load-bearing, not tidiness. Without it C89 implicit declaration
 * makes malloc return `int`, so bridge_spawn_thread truncated its heap pointer
 * to 32 bits and sign-extended it into a `struct bridge_thread_start *`. Every
 * subsequent s->field wrote to an address that had nothing to do with the
 * allocation. MSVC says so (C4013 + C4047 "differs in levels of indirection")
 * but only as warnings, and this file is compiled with /W4 /WX-. */
#include <stdlib.h>
#include <float.h>
/* Section B string helpers: wcslen helper, case folding.
 * ctype.h/wctype.h are not pulled in by the platform headers on either host. */
#include <string.h>
#include <ctype.h>
#include <wctype.h>

/* Access to recompiled code registers. Per-thread: RECOMP_TLS comes from
 * xbox_memory_layout.h and must match the definitions there -- a plain extern
 * here binds to the TLS template rather than the calling thread's copy, which
 * reads as every register being zero. */
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern uint32_t g_xbox_code_lo, g_xbox_code_hi;
extern RECOMP_TLS uint32_t g_seh_ebp;
extern ptrdiff_t g_xbox_mem_offset;

/* Dispatch table lookup (for function pointer args) */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
/* Timer DPCs run on a host thread, which needs a guest stack under it. */
int  xbox_worker_stack_alloc(void);

recomp_func_t recomp_lookup_manual(uint32_t xbox_va);

/* Memory access - same as recomp_types.h MEM32 but without the #define guard */
#define BRIDGE_MEM32(addr) (*(volatile uint32_t *)((uintptr_t)(addr) + g_xbox_mem_offset))

/* Translate Xbox VA to native pointer (NULL-safe: 0 → NULL) */
#define XBOX_TO_NATIVE(va) ((va) ? (void*)((uintptr_t)(va) + g_xbox_mem_offset) : NULL)

/* ── Guest buffers the host is about to touch ───────────
 *
 * A bridge turns a guest VA into a host pointer by adding an offset, so a VA
 * the guest got wrong does not fail the call -- it faults inside the kernel
 * implementation, on a host stack with no recompiled frame in it and a fault
 * address that means nothing on its own.
 *
 * The dangerous shape is an address AND a length that both come from the
 * guest. NtReadFile is the clearest case: the host WRITES `length` bytes
 * through the pointer, so a buffer near the top of the mapping, or a length
 * that does not match the buffer it names, walks the host past the end of
 * guest memory writing file contents into whatever follows. Nothing above this
 * layer can catch it, because xbox_NtReadFile receives a host pointer and a
 * count and cannot know where the mapping ends.
 */
static int bridge_va_mapped(uint32_t va, uint32_t bytes)
{
    uint64_t end = (uint64_t)va + bytes;
    uint64_t mapped = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    if (va < 0x1000)            /* page zero is deliberately unmapped */
        return 0;
    if (end <= mapped)
        return 1;
    return va >= XBOX_CONTIG_BASE
        && end <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
}

/* STATUS_ACCESS_VIOLATION is what NT answers for a user buffer it cannot
 * touch, and it is far more useful to a title than a host crash: the call
 * fails, the guest gets a status it has a branch for, and the log names the
 * export, the buffer and the length. Warned once per export so a title that
 * does this in a loop does not bury the rest of the log. */
static int bridge_buf_ok(uint32_t va, uint32_t bytes, const char *export_name)
{
    static const char *seen[16];
    static int distinct;
    int i;

    if (!bytes)                                   /* nothing is accessed */
        return 1;
    if (va && bridge_va_mapped(va, bytes))
        return 1;

    for (i = 0; i < distinct; ++i)
        if (seen[i] == export_name)
            return 0;
    if (distinct < (int)(sizeof(seen) / sizeof(seen[0])))
        seen[distinct++] = export_name;

    fprintf(stderr,
            "  [KERNEL] %s: buffer 0x%08X length %u is not mapped guest "
            "memory; returning STATUS_ACCESS_VIOLATION\n",
            export_name, va, (unsigned)bytes);
    fflush(stderr);
    return 0;
}

/* ── Synthetic VA range (for function exports) ─────────── */

#define KERNEL_VA_BASE  0xFE000000u
#define KERNEL_VA_END   (KERNEL_VA_BASE + XBOX_KERNEL_THUNK_TABLE_SIZE * 4)

/* ── Kernel data exports ──────────────────────────────────
 *
 * Some kernel ordinals are DATA exports (structs/variables), not functions.
 * The game reads their thunk entries and dereferences the result to access
 * the data. These cannot use synthetic VAs — they must point to real,
 * dereferenceable addresses in the Xbox VA space.
 *
 * We allocate a "kernel data area" at XBOX_KERNEL_DATA_BASE and populate
 * it with the expected structures.
 */

#define BRIDGE_MEM16(addr) (*(volatile uint16_t *)((uintptr_t)(addr) + g_xbox_mem_offset))
#define BRIDGE_MEM8(addr)  (*(volatile uint8_t  *)((uintptr_t)(addr) + g_xbox_mem_offset))

/**
 * Get the Xbox VA of data for a kernel DATA export ordinal.
 * Returns 0 if the ordinal is not a data export (i.e., it's a function).
 */
static uint32_t kernel_data_va_for_ordinal(ULONG ordinal)
{
    /* Ordinals here are checked BEFORE function routing (see the thunk build
     * loop), so an ordinal listed by mistake turns a real kernel function into
     * a data address -- the title then calls it and jumps into kernel data.
     *
     * This table had a whole block shifted. 17 (ExFreePool), 65
     * (IoCreateDevice), 327 (XeLoadSection) and 328 (XeUnloadSection) are all
     * functions and were all being handed data addresses; Crimson Skies imports
     * every one of them. In the other direction, the genuine exports at 16, 353,
     * 354, 355, 356 and 357 got no thunk at all, so a title reading
     * XboxLANKey or KeTimeIncrement read whatever the function fallback left.
     *
     * test_bridge_ordinals.py now checks every entry below against the export
     * table, which is why the block cannot drift again unnoticed. */
    switch (ordinal) {
    case  16: return XBOX_KERNEL_DATA_BASE + KDATA_EVENT_OBJ_TYPE;
    case  22: return XBOX_KERNEL_DATA_BASE + KDATA_MUTANT_OBJ_TYPE;
    case  30: return XBOX_KERNEL_DATA_BASE + KDATA_SEMAPHORE_OBJ_TYPE;
    case  31: return XBOX_KERNEL_DATA_BASE + KDATA_TIMER_OBJ_TYPE;
    case  40: return XBOX_KERNEL_DATA_BASE + KDATA_DISK_CACHE_PARTS;
    case  41: return XBOX_KERNEL_DATA_BASE + KDATA_DISK_MODEL_STR;
    case  42: return XBOX_KERNEL_DATA_BASE + KDATA_DISK_SERIAL_STR;
    case  64: return XBOX_KERNEL_DATA_BASE + KDATA_IO_COMPLETION_TYPE;
    case  70: return XBOX_KERNEL_DATA_BASE + KDATA_IO_DEVICE_TYPE;
    case  71: return XBOX_KERNEL_DATA_BASE + KDATA_FILE_OBJ_TYPE;
    case 156: return XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT;
    case 157: return XBOX_KERNEL_DATA_BASE + KDATA_TIME_INCREMENT;
    case 164: return XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE;
    case 259: return XBOX_KERNEL_DATA_BASE + KDATA_THREAD_OBJ_TYPE;
    case 322: return XBOX_KERNEL_DATA_BASE + KDATA_HARDWARE_INFO;
    case 323: return XBOX_KERNEL_DATA_BASE + KDATA_HD_KEY;
    case 324: return XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION;
    case 325: return XBOX_KERNEL_DATA_BASE + KDATA_SIGNATURE_KEY;
    case 326: return XBOX_KERNEL_DATA_BASE + KDATA_XE_IMAGE_FILENAME;
    case 353: return XBOX_KERNEL_DATA_BASE + KDATA_LAN_KEY;
    case 354: return XBOX_KERNEL_DATA_BASE + KDATA_ALT_SIGNATURE_KEYS;
    case 355: return XBOX_KERNEL_DATA_BASE + KDATA_XE_PUBLIC_KEY;
    case 356: return XBOX_KERNEL_DATA_BASE + KDATA_BOOT_SMC_VIDEO;
    case 357: return XBOX_KERNEL_DATA_BASE + KDATA_IDEX_CHANNEL;
    default:  return 0;  /* Not a data export */
    }
}

/**
 * Initialize kernel data export values at the kernel data area.
 * Called during bridge init, after Xbox memory is mapped.
 */
static void kernel_data_init(void)
{
    /* XboxHardwareInfo (ordinal 322) - XBOX_HARDWARE_INFO
     *   +0: ULONG Flags (0 = retail, 0x20 = devkit)
     *   +4: UCHAR GpuRevision
     *   +5: UCHAR McpRevision
     */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_HARDWARE_INFO + 0) = 0;   /* Retail */
    BRIDGE_MEM8(XBOX_KERNEL_DATA_BASE + KDATA_HARDWARE_INFO + 4) = 0xA1; /* NV2A A1 */
    BRIDGE_MEM8(XBOX_KERNEL_DATA_BASE + KDATA_HARDWARE_INFO + 5) = 0xB1; /* MCPX B1 */

    /* XboxKrnlVersion (ordinal 324) - XBOX_KRNL_VERSION
     *   +0: USHORT Major (1)
     *   +2: USHORT Minor (0)
     *   +4: USHORT Build (5849 = XDK version)
     *   +6: USHORT Qfe (0)
     */
    BRIDGE_MEM16(XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION + 0) = 1;
    BRIDGE_MEM16(XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION + 2) = 0;
    BRIDGE_MEM16(XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION + 4) = 5849;
    BRIDGE_MEM16(XBOX_KERNEL_DATA_BASE + KDATA_KRNL_VERSION + 6) = 0;

    /* KeTickCount (ordinal 156) - initialized to current tick count.
     * A background thread in main.c updates this every ~1ms. */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT) = xbox_GuestTickCount();

    /* RECOMP_DEBUG=state_hash: guest RAM is mapped by now. */
    xbox_GuestStateHashInit();

    /* LaunchDataPage (ordinal 164).
     *
     * This is how a title receives a command line. XGetLaunchInfo reads the
     * page, takes LaunchDataType from its first dword, and copies 3072 bytes
     * from +0x400; a type of 3 means those bytes *are* the command line.
     * Half-Life 2 does exactly that in sub_00596710, and falls back to the
     * empty string at 0x00772EA7 when the call fails -- which is what a NULL
     * page produces, so the engine started with no arguments and no map.
     *
     * On hardware the launcher fills this in before rebooting into the title.
     * RECOMP_CMDLINE does the same thing here, so a title can be told to load
     * a level the way the console would tell it: "+map intro".
     */
    {
        const char *cmdline = recomp_env(RENV_CMDLINE);

        if (cmdline && *cmdline) {
            uint32_t page = xbox_HeapAlloc(0x1000 + 0x0C00, 4096);
            if (page) {
                size_t n = strlen(cmdline);
                size_t i;

                if (n > 0x0BFF)
                    n = 0x0BFF;
                BRIDGE_MEM32(page + 0) = 3;          /* LaunchDataType */
                BRIDGE_MEM32(page + 4) = 0x45410091; /* title id */
                for (i = 0; i < n; i++)
                    BRIDGE_MEM8(page + 0x400 + (uint32_t)i) =
                        (uint8_t)cmdline[i];
                BRIDGE_MEM8(page + 0x400 + (uint32_t)n) = 0;

                BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE) =
                    page;
                fprintf(stderr, "  Launch data: type 3 at 0x%08X, "
                                "command line %s\n", page, cmdline);
            } else {
                BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE) = 0;
            }
        } else {
            BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE) = 0;
        }
    }

    /* Object-type exports. Each gets a DISTINCT non-zero value rather than 0.
     *
     * They were all zero, which is wrong twice over: a title that null-checks
     * one sees "no such type", and a title that distinguishes two of them --
     * ObReferenceObjectByHandle takes an expected type and compares it -- sees
     * every type as equal, so a mutant handle passes a check meant for events.
     * The values are opaque to the game; only identity and non-nullness matter,
     * so they are the export ordinal offset into the kernel data area, which
     * also makes a stray one recognisable in a crash dump.
     */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_THREAD_OBJ_TYPE)    = XBOX_KERNEL_DATA_BASE + KDATA_THREAD_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_EVENT_OBJ_TYPE)     = XBOX_KERNEL_DATA_BASE + KDATA_EVENT_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_MUTANT_OBJ_TYPE)    = XBOX_KERNEL_DATA_BASE + KDATA_MUTANT_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_SEMAPHORE_OBJ_TYPE) = XBOX_KERNEL_DATA_BASE + KDATA_SEMAPHORE_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_TIMER_OBJ_TYPE)     = XBOX_KERNEL_DATA_BASE + KDATA_TIMER_OBJ_TYPE;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_FILE_OBJ_TYPE)      = XBOX_KERNEL_DATA_BASE + KDATA_FILE_OBJ_TYPE;

    /* KeTimeIncrement (ordinal 157) - 100ns units per clock tick. 0x2710 is
     * 1 ms, which is what KeTickCount above is updated at. A title dividing by
     * this to convert ticks to time gets a division by zero if it is left 0. */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_TIME_INCREMENT) = 0x2710;

    /* HalBootSMCVideoMode (ordinal 356) - SMC video mode word from boot. 0 is
     * "no video mode reported", which titles treat as auto-detect. */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_BOOT_SMC_VIDEO) = 0;

    /* IdexChannelObject is a structure, not an opaque pointer. Guest file-close
     * code walks DeviceQueue.DeviceListHead at +0x28. Host-backed synchronous
     * I/O does not enqueue guest IRPs, so this must be an empty circular list.
     * Reserve separate storage: the old 16-byte slot overlapped the key exports. */
    {
        uint32_t channel=XBOX_KERNEL_DATA_BASE + KDATA_IDEX_CHANNEL;
        memset(XBOX_TO_NATIVE(channel),0,0x200);
        BRIDGE_MEM32(channel+0x28)=channel+0x28;
        BRIDGE_MEM32(channel+0x2C)=channel+0x28;
    }

    /* HalDiskCachePartitionCount (ordinal 40) - number of cache partitions.
     * Retail consoles report 3 (X, Y, Z). Titles size a partition array from
     * this, so 0 gives a zero-length array and 1 hides two drives. */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_DISK_CACHE_PARTS) = 3;

    /* IoCompletionObjectType (ordinal 64) - type object */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_IO_COMPLETION_TYPE) = 0;

    /* IoDeviceObjectType (ordinal 71) - type object (stub: 0) */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_IO_DEVICE_TYPE) = 0;

    /* XboxHDKey (ordinal 323) - 16 bytes of zeros (no key) */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_HD_KEY) + g_xbox_mem_offset), 0, 16);

    /* XboxSignatureKey (ordinal 325) - 16 bytes of zeros */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_SIGNATURE_KEY) + g_xbox_mem_offset), 0, 16);

    /* XboxLANKey (ordinals 326, 355) - 16 bytes of zeros */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_LAN_KEY) + g_xbox_mem_offset), 0, 16);

    /* XboxAlternateSignatureKeys (ordinals 327, 356) - 256 bytes of zeros */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_ALT_SIGNATURE_KEYS) + g_xbox_mem_offset), 0, 256);

    /* XePublicKeyData (ordinal 357) - 284 bytes of zeros */
    memset((void*)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_XE_PUBLIC_KEY) + g_xbox_mem_offset), 0, 284);

    /* HAL disk identity strings (ordinals 41/42). The exported symbol is an
     * XBOX_ANSI_STRING whose Buffer must be an Xbox VA the title can deref --
     * HalRandGather reads the bytes for entropy. Build the struct and its text
     * inside the kernel data area so both are addressable. */
    {
        struct { uint32_t str_off, buf_off; const char *text; } d[] = {
            { KDATA_DISK_MODEL_STR,  KDATA_DISK_MODEL_BUF,  "XBOXRECOMP VIRTUAL HDD" },
            { KDATA_DISK_SERIAL_STR, KDATA_DISK_SERIAL_BUF, "XR0000000000" },
            /* XeImageFileName (ordinal 326). Declared but never filled in, so
             * its Buffer held whatever was in the page -- Half-Life 2's CRT
             * reads it while working out the running image's path, took the
             * uninitialised bytes as a char*, and dereferenced 0x68737572
             * (the ASCII "rush"). A disc-booted title's value looks like this. */
            { KDATA_XE_IMAGE_FILENAME, KDATA_XE_IMAGE_BUF,
              "\\Device\\CdRom0\\default.xbe" },
        };
        for (int k = 0; k < (int)(sizeof(d) / sizeof(d[0])); k++) {
            uint32_t str_va = XBOX_KERNEL_DATA_BASE + d[k].str_off;
            uint32_t buf_va = XBOX_KERNEL_DATA_BASE + d[k].buf_off;
            size_t len = strlen(d[k].text);
            memcpy(XBOX_TO_NATIVE(buf_va), d[k].text, len + 1);
            BRIDGE_MEM16(str_va + 0) = (uint16_t)len;        /* Length */
            BRIDGE_MEM16(str_va + 2) = (uint16_t)(len + 1);  /* MaximumLength */
            BRIDGE_MEM32(str_va + 4) = buf_va;               /* Buffer (Xbox VA) */
        }
    }

    fprintf(stderr, "  Kernel data exports: initialized at Xbox VA 0x%08X\n",
            XBOX_KERNEL_DATA_BASE);
}

/* ── Per-slot ordinal and bridge function ────────────────── */

/* Ordinal for each slot (read from Xbox memory during init) */
static ULONG g_slot_ordinals[XBOX_KERNEL_THUNK_TABLE_SIZE];

/* Log counter - limit output to avoid flooding */
/* Calls per ordinal, for the ranking in the periodic summary. 378 counters
 * is smaller than one of the strings this file prints. */
static unsigned long long g_ordinal_calls[XBOX_KERNEL_THUNK_TABLE_SIZE];
/* 64-bit: a title that polls the clock through the kernel passes 2^31 calls
 * within minutes (X-Men Legends does). As a 32-bit int it wrapped negative,
 * "count <= log budget" turned true, and every kernel call then wrote two log
 * lines through the shared stderr lock -- the frame rate fell to ~1 FPS. */
static long long g_kernel_call_count = 0;

/* How many kernel calls get logged before the log goes quiet.
 *
 * The cap keeps a title that makes thousands of calls from burying the
 * console, but a bring-up that gets past early init then has no visibility at
 * exactly the point it stops being obvious. Override with
 * RECOMP_KERNEL_LOG_BUDGET, the same way RECOMP_TRACE_BUDGET works for the
 * function tracer. 0 silences the log entirely.
 */
static long kernel_log_budget(void)
{
    static long budget = -1;

    if (budget < 0) {
        const char *env = recomp_env(RENV_KERNEL_LOG_BUDGET);
        budget = env ? strtol(env, NULL, 0) : 200;
        if (budget < 0)
            budget = 0;
    }
    return budget;
}

#define KERNEL_LOG_ON()      (g_kernel_call_count <= kernel_log_budget())
/* Some sites logged at a tighter cap than the rest; keep them proportional. */
#define KERNEL_LOG_ON_HALF() (g_kernel_call_count <= kernel_log_budget() / 2)

/* Read Xbox stack arg as uint32_t.
 * After kernel_thunk_dispatch pops the dummy return address (g_esp += 4),
 * arg0 is at g_esp+0, arg1 at g_esp+4, etc. */
#define STACK_ARG(n) ((uint32_t)BRIDGE_MEM32(g_esp + (n) * 4))

/* Guest return address of the call currently in a bridge. */
RECOMP_TLS uint32_t g_xbox_kernel_caller;

/* ── Per-ordinal bridge functions ─────────────────────────
 *
 * Each bridge reads args from the Xbox stack, translates pointer
 * args from Xbox VA→native, calls the kernel function, and stores
 * the result in g_eax.
 *
 * Xbox cdecl: args pushed right-to-left, caller cleans stack.
 * Xbox stdcall: args pushed right-to-left, callee cleans stack.
 * In our case the caller (translated code) does "PUSH32" for each arg
 * before calling, and the kernel function's ret-N is handled by the
 * translated code's own stack adjustment.
 */

/* ── PsCreateSystemThreadEx (ordinal 255) ────────────────
 * NTSTATUS PsCreateSystemThreadEx(
 *   PHANDLE ThreadHandle,      // arg0: Xbox VA → pointer
 *   ULONG ThreadExtraSize,     // arg1: value
 *   ULONG KernelStackSize,     // arg2: value
 *   ULONG TlsDataSize,         // arg3: value
 *   PULONG ThreadId,           // arg4: Xbox VA → pointer (can be NULL)
 *   PVOID StartContext1,       // arg5: Xbox VA → opaque
 *   PVOID StartContext2,       // arg6: Xbox VA → opaque
 *   BOOLEAN CreateSuspended,   // arg7: value
 *   BOOLEAN DebugStack,        // arg8: value
 *   PXBOX_SYSTEM_ROUTINE StartRoutine  // arg9: Xbox function pointer
 * )
 *
 * For static recompilation, we don't create a real thread.
 * Instead we call the StartRoutine synchronously via RECOMP_ICALL.
 * This is correct because on Xbox, the entry point creates a system
 * thread and returns, and the thread runs the actual game.
 */
static int g_thread_call_count = 0;

/* Thread entry shim. Sets up the new thread's own simulated stack, pushes the
 * two Xbox start-context arguments plus the dummy return address the callee's
 * `ret` consumes, and runs. */
/* Set on threads this bridge spawned; see PsTerminateSystemThread. */
static RECOMP_TLS int g_is_spawned_thread = 0;

/* This thread's simulated stack, so both exits can give it back. Thread-local
 * for the obvious reason, and needed at all because the common exit is
 * ExitThread from PsTerminateSystemThread -- bridge_thread_main's own return
 * path is the rare one. */
static RECOMP_TLS uint32_t g_thread_stack_top = 0;

/* Deferred file I/O APCs; see bridge_complete_file_io. The queue is the
 * issuing thread's (kernel_user_apc.c), since an APC belongs to the thread
 * that issued the request and runs only when that thread waits alertably.
 * RECOMP_FILE_APC_DEFER, when set, overrides what the host asked for here. */
static int g_defer_io_apc = 0;

void xbox_SetDeferredIoApc(int on) { g_defer_io_apc = on; }

static int bridge_file_apc_defer(void)
{
    const char *e = recomp_env(RENV_FILE_APC_DEFER);

    return e ? recomp_env_on(RENV_FILE_APC_DEFER) : g_defer_io_apc;
}

struct bridge_thread_start {
    recomp_func_t fn;
    uint32_t ctx1, ctx2, stack_top, routine, obj_va, tls_size;
    uint32_t tib;   /* 0: the new thread takes its own at its start */
    int unwind_counted;     /* xbox_GuestUnwindSpawnBegin's, for the join */
};

/* Lay out a thread's TLS the way the Xbox kernel does.
 *
 * PsCreateSystemThreadEx takes a TlsDataSize, and the kernel carves that many
 * bytes off the top of the new thread's stack: KTHREAD.TlsData (+0x28) points
 * at them and NtTib.StackBase, fs:[4], is the address just past them. XAPI's
 * entry point stores -(TlsDataSize/4) as the image's TLS index, so
 * [fs:[4] + index*4] and [[fs:[0x28]]+0x28] are the same dword -- the thread
 * startup writes it through the second, the CRT reads it through the first.
 *
 * The loader cannot know that size: it is computed at run time from the TLS
 * directory in .rdata, and a title's header copy of that directory can be all
 * zeros. The loader then built a 4-byte block, fs:[4] sat 4 bytes past it,
 * and the CRT read its per-thread pointer from 0x90 bytes below the block --
 * zeros on most threads (so the CRT's exit path cleared guest address 0xC)
 * and, on one loader thread, the tail of a texture someone else had allocated
 * next to that thread's TIB, which faulted inside the CRT.
 *
 * `kthread` is the object fs:[0x28] names for this thread; `top` is where the
 * block ends. Returns the new fs:[4], 0 when there was nothing to do. */
static uint32_t bridge_layout_tls(uint32_t kthread, uint32_t top,
                                  uint32_t tls_size)
{
    uint32_t data;

    if (!kthread || !top || !tls_size || (tls_size & 3) || tls_size > 0x10000)
        return 0;
    data = (top - tls_size) & ~0xFu;
    memset(XBOX_TO_NATIVE(data), 0, top - data);
    BRIDGE_MEM32(kthread + 0x28) = data;              /* KTHREAD.TlsData */
    BRIDGE_MEM32(g_fs_base + 0x04) = data + tls_size; /* NtTib.StackBase */
    return data + tls_size;
}

/* Name the calling thread for the OS, because under Wine GetCurrentThreadId is
 * the Windows tid and top -H shows the Linux one; the name is what joins them.
 * 15 characters is the Linux comm limit. */
static void thread_set_os_name(const char *name)
{
#ifdef _WIN32
    typedef HRESULT (WINAPI *set_desc_fn)(HANDLE, PCWSTR);
    static set_desc_fn set_desc;
    static int resolved;
    WCHAR w[16];
    int i;

    if (!resolved) {
        HMODULE m = GetModuleHandleA("kernelbase.dll");
        if (!m) m = GetModuleHandleA("kernel32.dll");
        if (m) set_desc = (set_desc_fn)(void *)GetProcAddress(m, "SetThreadDescription");
        resolved = 1;
    }
    if (!set_desc)
        return;
    for (i = 0; name[i] && i < 15; i++)
        w[i] = (WCHAR)name[i];
    w[i] = 0;
    set_desc(GetCurrentThread(), w);
#elif defined(__APPLE__)
    pthread_setname_np(name);
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

/* RECOMP_DEBUG=host_cpus=<hex mask>: the whole process on those logical
 * CPUs, so a run on a big PC has the core count of a smaller target (the
 * Steam Deck: 4 cores, 8 threads, 0xFF where Windows numbers SMT siblings
 * side by side). SetProcessAffinityMask re-masks every thread the process
 * already has and the ones it starts later; it runs at process-main, before
 * any guest pin, so RECOMP_GUEST_CPUS then picks within it. Windows only: elsewhere the
 * host's own tools (taskset) do this from outside. */
static void host_cpus_from_env(void)
{
    const char *v = recomp_env(RENV_HOST_CPUS);
    if (!v || !*v)
        return;
#ifdef _WIN32
    {
        unsigned long long m = strtoull(v, NULL, 16);
        DWORD_PTR proc = 0, sys = 0;
        GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
        if (!m)
            fprintf(stderr, "  [KERNEL] host_cpus=%s: an empty mask; unchanged\n", v);
        else if ((m & sys) == m
                && SetProcessAffinityMask(GetCurrentProcess(), (DWORD_PTR)m))
            fprintf(stderr, "  [KERNEL] host_cpus: process on cpu mask %#llx"
                            " (system %#llx)\n", m, (unsigned long long)sys);
        else
            fprintf(stderr, "  [KERNEL] host_cpus=%s: not a subset of the system's"
                            " cpus (%#llx); unchanged\n", v, (unsigned long long)sys);
    }
#else
    fprintf(stderr, "  [KERNEL] host_cpus=%s: Windows only; use taskset on this host\n", v);
#endif
    fflush(stderr);
}

/* Host thread placement by role on hosts whose cores differ (phones: two
 * or so big cores beside small ones, by sysfs cpu_capacity). Left to
 * itself the scheduler gave BLiNX 1's guest workers (one of them a busy
 * `while (!flag) count++` loop, at the title's own +2 priority) and the
 * window loop the big cores, and the walker ran on the small ones; with the
 * guest workers on the small cores the Mali phone's demo went from 28.9 to
 * 30.0 flips/s, the game's cap (gles-backend P4 continued). Forcing the
 * walker or guest-main onto the big cores did worse (27.3, 27.0): the
 * scheduler places them well once the workers are out of the way.
 *
 * Under the guest CPU lock the guest threads run one at a time, and every
 * hand-off between them is a host wake: on the little cores Auto
 * Modellista's CRI ADX workers spent 70-80% of their time in the kernel and
 * the intro ran at 16-25 flips/s. So with the lock on, the guest
 * threads go to the first big core, and the APU frame thread, about 75% of
 * a big core there, to the second (THREAD_PLACE_LOCKED). On a SoC with one
 * prime core the APU frame thread stays unplaced (thread_place.h).
 *
 * RECOMP_DEBUG=thread_place=<role>:big|bigN|little[+<role>:...] sets it
 * (roles as logged here: guest-main, guest-worker, apu-frame, nv2a-ack,
 * sdl-main, ...; bigN: the n-th big core, in cpu order, and the role
 * unplaced when there are fewer); =none places nothing. Default on
 * Android: THREAD_PLACE_LOCKED with RECOMP_GUEST_LOCK=1,
 * guest-worker:little without; nothing elsewhere. */
#define THREAD_PLACE_LOCKED "guest-main:big0+guest-worker:big0+apu-frame:big1"

#if defined(__ANDROID__)
/* A placement refused because the app runs in the background cpuset (it
 * started behind the lock screen) is tried again at each resume until it
 * holds (thread_place.h, struct thread_place_retry). The table is filled
 * by the threads as they start and emptied after a resume. Android moves
 * the process from the background cpuset to top-app on its own schedule,
 * not before onResume, so the first try at resume can still be refused:
 * a short-lived thread then tries every PLACE_RETRY_MS for PLACE_RETRY_TRIES
 * tries while rows remain and the app stays in the foreground. */
#define PLACE_RETRY_MS     200
#define PLACE_RETRY_TRIES  15
static pthread_mutex_t s_place_mu = PTHREAD_MUTEX_INITIALIZER;
static struct thread_place_retry s_place_retry;

/* The thread's OS name (what thread_set_os_name gave it, or the process
 * comm on the initial thread); 0 when the thread is gone. */
static int task_comm(long tid, char *out, size_t n)
{
    char path[48];
    FILE *f;
    size_t len;

    snprintf(path, sizeof path, "/proc/self/task/%ld/comm", tid);
    f = fopen(path, "r");
    if (!f)
        return 0;
    if (!fgets(out, (int)n, f))
        out[0] = 0;
    fclose(f);
    len = strlen(out);
    if (len && out[len - 1] == '\n')
        out[len - 1] = 0;
    return 1;
}

static int place_apply(long tid, uintptr_t set, const char *name, void *user)
{
    char comm[16];
    cpu_set_t cs;
    int i;

    (void)user;
    if (!task_comm(tid, comm, sizeof comm) || strcmp(comm, name))
        return THREAD_PLACE_GONE;
    CPU_ZERO(&cs);
    for (i = 0; i < (int)(8 * sizeof set) && i < CPU_SETSIZE; i++)
        if (set & ((uintptr_t)1 << i))
            CPU_SET(i, &cs);
    if (sched_setaffinity((pid_t)tid, sizeof cs, &cs) == 0) {
        fprintf(stderr, "[THREAD] thread_place %s: cpus 0x%lX at resume\n", name,
                (unsigned long)set);
        return THREAD_PLACE_DONE;
    }
    return errno == ESRCH ? THREAD_PLACE_GONE : THREAD_PLACE_KEEP;
}

static int s_place_retrying;    /* 1 while place_retry_thread runs (atomic) */

/* Tries the table once; 1 when rows remain. */
static int place_retry_once(void)
{
    int left;

    pthread_mutex_lock(&s_place_mu);
    thread_place_retry_all(&s_place_retry, place_apply, NULL);
    left = s_place_retry.n;
    pthread_mutex_unlock(&s_place_mu);
    fflush(stderr);
    return left;
}

static void *place_retry_thread(void *arg)
{
    int i, left = 1;

    (void)arg;
    for (i = 0; i < PLACE_RETRY_TRIES && left && !xbox_HostSuspended(); i++) {
        usleep(PLACE_RETRY_MS * 1000);
        left = place_retry_once();
    }
    if (left)
        fprintf(stderr, "[THREAD] thread_place: %d still refused %d ms after resume; "
                        "again at the next resume\n", left, PLACE_RETRY_MS * PLACE_RETRY_TRIES);
    __atomic_store_n(&s_place_retrying, 0, __ATOMIC_RELEASE);
    return NULL;
}

static void place_resume_hook(int suspend, uint64_t deadline_ns)
{
    pthread_t th;
    pthread_attr_t at;

    (void)deadline_ns;
    if (suspend || !place_retry_once())
        return;
    if (__atomic_exchange_n(&s_place_retrying, 1, __ATOMIC_ACQ_REL))
        return;     /* a retry thread from an earlier resume is still trying */
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, place_retry_thread, NULL) != 0)
        __atomic_store_n(&s_place_retrying, 0, __ATOMIC_RELEASE);
    pthread_attr_destroy(&at);
}

/* For a full table: drops the rows of threads that ended. */
static int place_prune(long tid, uintptr_t set, const char *name, void *user)
{
    char comm[16];

    (void)set;
    (void)user;
    return task_comm(tid, comm, sizeof comm) && !strcmp(comm, name) ? THREAD_PLACE_KEEP
                                                                    : THREAD_PLACE_GONE;
}

/* 1 when the calling thread's placement will be tried again at resume. */
static int place_defer(uintptr_t set)
{
    long tid = (long)gettid();
    char comm[16];
    int ok;

    /* The hook first, so a row in the table always has one to retry it. */
    if (!task_comm(tid, comm, sizeof comm) || !xbox_HostLifecycleHook(place_resume_hook))
        return 0;
    pthread_mutex_lock(&s_place_mu);
    ok = thread_place_defer(&s_place_retry, tid, set, comm);
    if (!ok) {
        thread_place_retry_all(&s_place_retry, place_prune, NULL);
        ok = thread_place_defer(&s_place_retry, tid, set, comm);
    }
    pthread_mutex_unlock(&s_place_mu);
    return ok;
}
#endif

static void thread_place(const char *role, uint32_t routine)
{
#if defined(__linux__)
    const char *e = recomp_env(RENV_THREAD_PLACE);
    uintptr_t set;
    int big, got;

#if defined(__ANDROID__)
    if (!e) {
        /* Read at each placement, not cached: a game may set the lock in
         * its main, after the host's first threads are placed. */
        const char *lock = recomp_env(RENV_GUEST_LOCK);
        e = lock && *lock == '1' ? THREAD_PLACE_LOCKED : "guest-worker:little";
    }
#endif
    if (!e)
        return;
    /* The host's main logs guest-main before the title's entry point
     * (routine 0) and then starts host threads: placed then, a thread it
     * starts with pthread_create would inherit the place. */
    if (!routine && !strcmp(role, "guest-main"))
        return;
    got = thread_place_pick(e, role, (uintptr_t)xbox_host_cpus_by_capacity(1),
                            (uintptr_t)xbox_host_cpus_by_capacity(0), &set, &big);
    if (got == THREAD_PLACE_NONE)
        return;
    if (got == THREAD_PLACE_NO_CORES)
        fprintf(stderr, "[THREAD] thread_place %s: no %s cores here\n", role,
                big ? "big" : "little");
    else if (got == THREAD_PLACE_NO_NTH)
        fprintf(stderr, "[THREAD] thread_place %s: fewer big cores here; unplaced\n", role);
    else if (!SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)set))
#if defined(__ANDROID__)
        fprintf(stderr, "[THREAD] thread_place %s: refused%s\n", role,
                place_defer(set) ? "; tried again at resume" : "");
#else
        fprintf(stderr, "[THREAD] thread_place %s: refused\n", role);
#endif
    else
        fprintf(stderr, "[THREAD] thread_place %s: cpus 0x%lX (%s)\n", role,
                (unsigned long)set, big ? "big" : "little");
#else
    (void)role;
    (void)routine;
#endif
}

void xbox_log_thread_role(const char *role, uint32_t routine)
{
    static DWORD main_tid;   /* the thread that logged process-main */
    char os[16];

    /* Workers are told apart by the low 16 bits of their routine. */
    if (routine && !strcmp(role, "guest-worker"))
        snprintf(os, sizeof os, "guest-w-%04X", (unsigned)(routine & 0xFFFF));
    else
        snprintf(os, sizeof os, "%.15s", role);
    if (!strcmp(role, "process-main")) {
        main_tid = GetCurrentThreadId();
        host_cpus_from_env();
        /* RECOMP_TRACE=prof: the earliest point every host passes once. */
        host_prof_start_from_env();
        /* The [MEM] exit line, from here so a bench's SIGINT finds it. */
        mem_stats_start_from_env();
    }
    /* Not the initial thread: on Linux (Wine included) its name is the
     * process comm, so renaming it to guest-main breaks pgrep and ps. On
     * Windows the APU frame thread keeps the name its creator gave it,
     * mcpx.apu_thread, which is how the audio spec finds it under Wine;
     * elsewhere it has none of its own (it inherits its creator's). */
    if (GetCurrentThreadId() != main_tid
#ifdef _WIN32
        && strcmp(role, "apu-frame")
#endif
    )
        thread_set_os_name(os);
    thread_place(role, routine);
    if (routine)
        fprintf(stderr, "[THREAD] tid=%lu role=%s routine=0x%08X\n",
                (unsigned long)GetCurrentThreadId(), role, routine);
    else
        fprintf(stderr, "[THREAD] tid=%lu role=%s\n",
                (unsigned long)GetCurrentThreadId(), role);
    fflush(stderr);
    /* The guest threads, the ones that run the title's code: they drain
     * queued DPCs at their raises and releases (kernel_hal.c) and share one
     * host core (kernel_thread.c). The timer, ack and device-model threads
     * do neither. The pin waits for the title's entry point (routine != 0):
     * the host's main logs guest-main earlier, with no routine, and goes on
     * to start host threads that must keep the process mask. */
    if (!strcmp(role, "guest-main") || !strcmp(role, "guest-worker")) {
        xbox_DpcMarkGuestThread();
        if (routine)
            xbox_GuestThreadPin(role);
    }
}

/* Milliseconds since the first call (GetTickCount, monotonic). */
unsigned long xbox_log_ms(void)
{
    static DWORD t0;
    DWORD now = GetTickCount();

    if (!t0)
        t0 = now ? now : 1;
    return (unsigned long)(now - t0);
}

static void bridge_write_handle(uint32_t handle_va, HANDLE h);

/* ── Guest thread objects ─────────────────────────────────
 *
 * A thread handle has to lead to something in guest memory. XAPI's
 * GetExitCodeThread is
 *
 *     ObReferenceObjectByHandle(h, &PsThreadObjectType, &thread);
 *     code = thread->Header.SignalState ? thread->ExitStatus : STILL_ACTIVE;
 *     ObfDereferenceObject(thread);
 *
 * reading SignalState at +4 and ExitStatus at +0x120. ObReferenceObjectByHandle
 * used to hand back NULL, so the title read guest page 0, saw STILL_ACTIVE
 * forever, and a title that waits for its loader thread this way spun on it
 * after the loader had exited.
 *
 * Every spawned thread now gets a zeroed 0x200-byte object (Type 6 =
 * ThreadObject), carved from contiguous pages because that allocator is
 * locked and kernel objects live up there on hardware anyway. The object is
 * reference counted host-side: one reference for the running thread, one per
 * handle token, one per ObReferenceObjectByHandle. When the thread ends, by
 * PsTerminateSystemThread or by returning, ExitStatus is written and then
 * SignalState is set to 1. KeWaitForSingleObject on the object waits on the
 * host thread through the KE shadow table. A slot goes back to the pool once
 * its last reference is dropped.
 */
#define THOBJ_SIZE        0x200u
#define THOBJ_SIGNAL      0x004u
#define THOBJ_EXIT_STATUS 0x120u
#define THOBJ_MAX         256
#define THOBJ_PER_PAGE    (0x1000u / THOBJ_SIZE)

static uint32_t s_thobj_va[THOBJ_MAX];     /* 0 = slot never carved */
static LONG     s_thobj_refs[THOBJ_MAX];   /* 0 = free */
static uint32_t s_thobj_count;             /* slots carved so far */
static HANDLE   s_thobj_end_ev[THOBJ_MAX]; /* deterministic mode: set at the end */
static HANDLE   s_thobj_start_ev[THOBJ_MAX]; /* created suspended: set at its start */
static LONG     s_thobj_hold[THOBJ_MAX];   /* its suspend count until then */
static uint8_t  s_thobj_gated[THOBJ_MAX];  /* its thread waits at the gate */
static uint32_t s_token_thobj[16384];      /* token index -> object VA */
static volatile LONG s_thobj_lock;
static RECOMP_TLS uint32_t g_thread_obj_va;

static void ke_shadow_insert(uint32_t guest_va, HANDLE host);
static void ke_shadow_remove(uint32_t guest_va);

static void thobj_lock(void)
{
    while (InterlockedCompareExchange(&s_thobj_lock, 1, 0) != 0)
        SwitchToThread();
}

static void thobj_unlock(void) { InterlockedExchange(&s_thobj_lock, 0); }

/* Slot of a thread object VA, or -1. Lock held. */
static int thobj_slot(uint32_t va)
{
    uint32_t i;

    if (!va)
        return -1;
    for (i = 0; i < s_thobj_count; i++)
        if (s_thobj_va[i] == va)
            return (int)i;
    return -1;
}

/* A fresh object holding one reference (the thread's). */
static uint32_t thobj_alloc(void)
{
    uint32_t i, va = 0;

    thobj_lock();
    for (i = 0; i < s_thobj_count; i++)
        if (s_thobj_refs[i] == 0)
            break;
    if (i == s_thobj_count && s_thobj_count < THOBJ_MAX) {
        uint32_t page = xbox_ContiguousAllocEx(0x1000, 0x1000, 0, 0xFFFFFFFFu);
        uint32_t k;

        if (page) {
            for (k = 0; k < THOBJ_PER_PAGE && s_thobj_count < THOBJ_MAX; k++)
                s_thobj_va[s_thobj_count++] = page + k * THOBJ_SIZE;
        }
    }
    if (i < s_thobj_count) {
        va = s_thobj_va[i];
        s_thobj_refs[i] = 1;
        s_thobj_hold[i] = 0;
        s_thobj_gated[i] = 0;
        if (xbox_GuestDetOn()) {
            if (!s_thobj_end_ev[i])
                s_thobj_end_ev[i] = CreateEventA(NULL, TRUE, FALSE, NULL);
            else
                ResetEvent(s_thobj_end_ev[i]);
        }
    }
    thobj_unlock();

    if (!va) {
        fprintf(stderr, "  [KERNEL] no guest thread object (pool of %d full)\n",
                THOBJ_MAX);
        fflush(stderr);
        return 0;
    }
    memset(XBOX_TO_NATIVE(va), 0, THOBJ_SIZE);
    BRIDGE_MEM8(va + 0) = 6;                      /* Type: ThreadObject */
    BRIDGE_MEM8(va + 2) = (uint8_t)(THOBJ_SIZE / 4);
    BRIDGE_MEM32(va + 8)  = va + 8;               /* WaitListHead, empty */
    BRIDGE_MEM32(va + 12) = va + 8;
    BRIDGE_MEM32(va + THOBJ_EXIT_STATUS) = 0x103; /* STILL_ACTIVE */
    xbox_GuestSchedThreadNew(va);   /* a reused object starts at base 0 */
    return va;
}

static void thobj_ref(uint32_t va)
{
    int s;

    thobj_lock();
    s = thobj_slot(va);
    if (s >= 0 && s_thobj_refs[s] > 0)
        s_thobj_refs[s]++;
    thobj_unlock();
}

static void thobj_unref(uint32_t va)
{
    int s, freed = 0;

    thobj_lock();
    s = thobj_slot(va);
    if (s >= 0 && s_thobj_refs[s] > 0 && --s_thobj_refs[s] == 0)
        freed = 1;
    thobj_unlock();
    if (freed) {
        ke_shadow_remove(va);   /* closes the shadow's host thread handle */
        xbox_GuestSchedThreadGone(va);
    }
}

/* The thread has ended: publish ExitStatus, then SignalState, then drop the
 * thread's own reference. */
static void thobj_exit(uint32_t va, uint32_t status)
{
    if (!va)
        return;
    BRIDGE_MEM32(va + THOBJ_EXIT_STATUS) = status;
    InterlockedExchange((volatile LONG *)XBOX_TO_NATIVE(va + THOBJ_SIGNAL), 1);
    if (xbox_GuestDetOn()) {
        int s;

        thobj_lock();
        s = thobj_slot(va);
        thobj_unlock();
        if (s >= 0 && s_thobj_end_ev[s])
            SetEvent(s_thobj_end_ev[s]);
    }
    thobj_unref(va);
}

/* What a wait on a thread waits on in the deterministic mode: an event set
 * with SignalState, under the token, instead of the host thread handle,
 * which is signalled only once the host thread has left the ring and so at
 * a host-timed pass (the wait-side twin of D15's GetExitCodeThread poll).
 * NULL when the mode is off or va is not a thread object. */
static HANDLE thobj_det_wait_handle(uint32_t va)
{
    HANDLE h = NULL;
    int s;

    if (!va || !xbox_GuestDetOn())
        return NULL;
    thobj_lock();
    s = thobj_slot(va);
    if (s >= 0 && s_thobj_refs[s] > 0)
        h = s_thobj_end_ev[s];
    thobj_unlock();
    return h;
}

/* CreateSuspended without guest_sched or the deterministic ring, which
 * count it themselves: the host thread starts at once but waits at this
 * gate, before it joins the guest CPU, until a resume brings the count to 0.
 * Ignoring the flag let the thread run ahead of its creator. Quantum
 * Redshift's Bink thread setup (sub_00175460) creates sub_001753F0
 * suspended and only then stores the event and mutex it waits on; started
 * early, the thread waited on the heap's leftover words as handles and
 * faulted in pthread_mutex_lock. The guest lock alone does not
 * close it: the creator lets the guest CPU go at its CreateMutex call. */
static void thobj_gate_arm(uint32_t va)
{
    int s;

    thobj_lock();
    s = thobj_slot(va);
    if (s >= 0 && s_thobj_refs[s] > 0) {
        if (!s_thobj_start_ev[s])
            s_thobj_start_ev[s] = CreateEventA(NULL, TRUE, FALSE, NULL);
        else
            ResetEvent(s_thobj_start_ev[s]);
        if (s_thobj_start_ev[s]) {
            s_thobj_hold[s] = 1;
            s_thobj_gated[s] = 1;
        } else {
            fprintf(stderr, "  [KERNEL] thread 0x%08X created suspended has"
                            " no start gate (no event); it runs at once\n", va);
        }
    }
    thobj_unlock();
}

/* A suspend (delta 1) or resume (-1) of a thread still at its gate: 1 with
 * *prev the count before, or 0 when the gate does not hold it (never armed,
 * or already open), for the caller's own path. */
static int thobj_gate_count(uint32_t va, int delta, ULONG *prev)
{
    HANDLE open = NULL;
    int s, handled = 0;

    thobj_lock();
    s = thobj_slot(va);
    if (s >= 0 && s_thobj_refs[s] > 0 && s_thobj_hold[s] > 0) {
        if (prev)
            *prev = (ULONG)s_thobj_hold[s];
        s_thobj_hold[s] += delta > 0 ? 1 : -1;
        if (s_thobj_hold[s] == 0)
            open = s_thobj_start_ev[s];
        handled = 1;
    }
    thobj_unlock();
    if (open)
        SetEvent(open);
    return handled;
}

/* On the new thread, before it joins: wait while the gate holds it. The
 * wait ends on a reset as well, which unwinds the thread from here. */
static void thobj_gate_wait(uint32_t va)
{
    HANDLE ev = NULL;
    int s;

    thobj_lock();
    s = thobj_slot(va);
    if (s >= 0 && s_thobj_gated[s]) {
        s_thobj_gated[s] = 0;
        ev = s_thobj_start_ev[s];
    }
    thobj_unlock();
    if (ev)
        xbox_GuestUnwindWait(1, &ev, FALSE, INFINITE, FALSE);
}

static uint32_t thobj_from_token(uint32_t token);

/* The thread object a suspend or resume names: a handle token, or the
 * object itself for the Ke forms. 0 for anything else. */
static uint32_t thobj_target(uint32_t arg)
{
    uint32_t obj = thobj_from_token(arg);

    if (!obj) {
        thobj_lock();
        if (thobj_slot(arg) >= 0)
            obj = arg;
        thobj_unlock();
    }
    return obj;
}

/* A worker's end: its stack back to the pool, then its object signalled. */
static void bridge_thread_end(uint32_t status)
{
    xbox_FreeThreadStack(g_thread_stack_top);
    g_thread_stack_top = 0;
    thobj_exit(g_thread_obj_va, status);
    g_thread_obj_va = 0;
}

/* Handle tokens that lead to a thread object. */
static void thobj_attach_token(uint32_t token, uint32_t va)
{
    uint32_t i = token & 0x00FFFFFFu;

    if ((token & 0xFF000000u) != 0x48000000u || !i || i >= 16384 || !va)
        return;
    thobj_ref(va);
    thobj_lock();
    i = InterlockedExchange((volatile LONG *)&s_token_thobj[i], (LONG)va);
    thobj_unlock();
    if (i)
        thobj_unref(i);   /* a stale mapping the slot never cleared */
}

static uint32_t thobj_from_token(uint32_t token)
{
    uint32_t i = token & 0x00FFFFFFu;

    if ((token & 0xFF000000u) != 0x48000000u || !i || i >= 16384)
        return 0;
    return s_token_thobj[i];
}

static HANDLE bridge_resolve_handle(uint32_t token);

/* A wait target given as a handle token: the thread's end event in the
 * deterministic mode, else the token's host handle. */
static HANDLE bridge_resolve_wait(uint32_t token)
{
    HANDLE h = thobj_det_wait_handle(thobj_from_token(token));

    return h ? h : bridge_resolve_handle(token);
}

static void thobj_detach_token(uint32_t token)
{
    uint32_t i = token & 0x00FFFFFFu, va;

    if ((token & 0xFF000000u) != 0x48000000u || !i || i >= 16384)
        return;
    va = (uint32_t)InterlockedExchange((volatile LONG *)&s_token_thobj[i], 0);
    if (va)
        thobj_unref(va);
}

/* The calling thread's object; the main thread gets one on first use and
 * keeps it (it never ends while the title runs). */
static uint32_t thobj_current(void)
{
    if (!g_thread_obj_va) {
        HANDLE self = NULL;

        g_thread_obj_va = thobj_alloc();
        /* A worker's object gets a KE shadow at spawn; this thread's gets
         * one here, so a priority set or a wait on it from another thread
         * reaches this host thread. The POSIX shim duplicates a thread it
         * did not create to the current-thread pseudo-handle, which would
         * name whoever uses it, so that one is not kept. */
        if (g_thread_obj_va
                && DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                                   GetCurrentProcess(), &self, 0, FALSE,
                                   DUPLICATE_SAME_ACCESS)) {
            if (self && self != (HANDLE)(LONG_PTR)-2)
                ke_shadow_insert(g_thread_obj_va, self);
        }
        xbox_GuestSchedBind(g_thread_obj_va);
    }
    return g_thread_obj_va;
}

static void bridge_run_thread_inline(recomp_func_t fn, uint32_t ctx1,
                                     uint32_t ctx2)
{
    /* The worker's code is guest code on a guest thread: it holds the guest
     * CPU, which the creating call let go of (kernel_thunk_dispatch). On
     * the spawned path bridge_thread_main joins instead. */
    int took = xbox_GuestCpuEnterCallback();

    g_esp -= 4; BRIDGE_MEM32(g_esp) = ctx2;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = ctx1;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    g_seh_ebp = g_esp;
    fn();
    g_esp += 12;
    xbox_GuestCpuLeaveCallback(took);
}

/* A worker with no stack stops the run. Running it inline instead deadlocks
 * as soon as the worker idles waiting for requests, and the hang shows up far
 * from its cause. */
static void bridge_no_thread_stack(const char *who, uint32_t start_routine)
{
    int live, cap;

    xbox_ThreadStackCounts(&live, &cap);
    fprintf(stderr, "  [KERNEL] %s: no stack for worker 0x%08X: %s (%d live, "
            "cap %d); stopping\n", who, start_routine,
            live >= cap ? "cap reached" : "heap exhausted", live, cap);
    fflush(stderr);
    ExitProcess(1);
}

void guest_cpu_join(void);
void guest_cpu_part(void);

struct bridge_thread_body {
    recomp_func_t fn;
    uint32_t ctx1, ctx2;
};

static void bridge_thread_body(void *p)
{
    struct bridge_thread_body *b = (struct bridge_thread_body *)p;

    thobj_gate_wait(g_thread_obj_va);
    guest_cpu_join();
    bridge_run_thread_inline(b->fn, b->ctx1, b->ctx2);
}

static DWORD WINAPI bridge_thread_main(LPVOID param)
{
    struct bridge_thread_start *s = (struct bridge_thread_start *)param;
    struct bridge_thread_body body;
    int det, unwound, counted = s->unwind_counted;

    body.fn = s->fn;
    body.ctx1 = s->ctx1;
    body.ctx2 = s->ctx2;

    xbox_log_thread_role("guest-worker", s->routine);

    /* Own register set (RECOMP_TLS), own simulated stack -- and own TIB.
     *
     * The TIB carries the SEH chain head and, through fs:[4], the CRT's
     * per-thread data. Sharing one made "which thread am I" a single answer
     * for every thread, which is how two of them ended up inside _lock() each
     * holding the lock the other wanted. */
    g_is_spawned_thread = 1;
    g_esp = s->stack_top;
    g_thread_stack_top = s->stack_top;
    g_thread_obj_va = s->obj_va;
    {
        uint32_t tib = s->tib ? s->tib : xbox_AllocThreadTib();
        if (tib)
            g_fs_base = tib;
        else
            fprintf(stderr, "  [KERNEL] worker thread has no TIB of its own;"
                            " it shares the main thread's\n");
        /* The thread object stands in for the KTHREAD, so fs:[0x28] names it
         * and its TlsData is this thread's own, at the top of its stack. */
        if (tib && s->obj_va && s->tls_size) {
            uint32_t top = (s->stack_top + 16) & ~0xFu;
            BRIDGE_MEM32(tib + 0x28) = s->obj_va;
            if (bridge_layout_tls(s->obj_va, top, s->tls_size))
                g_esp = ((top - s->tls_size) & ~0xFu) - 16;
        } else if (tib && s->obj_va) {
            /* No TLS of its own, but its own id: fs:[0x28] still names this
             * thread's object, which keeps the TlsData word the copied TIB
             * pointed at. */
            uint32_t prev = BRIDGE_MEM32(tib + 0x28);
            if (prev)
                BRIDGE_MEM32(s->obj_va + 0x28) = BRIDGE_MEM32(prev + 0x28);
            BRIDGE_MEM32(tib + 0x28) = s->obj_va;
        }
    }
    free(s);

    /* Before the join: the guest CPU takes this thread at its priority,
     * and not at all while a suspend (CreateSuspended) holds it. */
    xbox_GuestSchedBind(g_thread_obj_va);
    xbox_GuestUnwindJoin(counted);
    /* A reset unwinds the thread back here (kernel_guest_unwind.c): it then
     * ends as a returning routine does, minus the line. */
    unwound = xbox_GuestUnwindCallIn(bridge_thread_body, &body);
    /* In the deterministic mode the end is published while the thread still
     * holds the guest CPU, so the others see it at the same pass every run
     * (bridge_thread_end). */
    det = xbox_GuestDetOn();
    if (!det)
        guest_cpu_part();

    if (!unwound) {
        fprintf(stderr, "  [KERNEL] worker thread returned (eax=0x%08X)\n", g_eax);
        fflush(stderr);
    }
    /* The routine returned instead of calling PsTerminateSystemThread; the
     * stack is still ours to give back. The kernel's thread startup ends a
     * returning routine with PsTerminateSystemThread(STATUS_SUCCESS). */
    bridge_thread_end(0);
    if (det)
        guest_cpu_part();
    xbox_GuestUnwindPart();
    return 0;
}

static HANDLE bridge_spawn_thread(recomp_func_t fn, uint32_t ctx1,
                                  uint32_t ctx2, uint32_t stack_top,
                                  uint32_t routine, uint32_t obj_va,
                                  uint32_t tls_size)
{
    struct bridge_thread_start *s = malloc(sizeof(*s));
    HANDLE th;

    if (!s) return NULL;
    s->fn = fn; s->ctx1 = ctx1; s->ctx2 = ctx2; s->stack_top = stack_top;
    s->routine = routine;
    s->obj_va = obj_va;
    s->tls_size = tls_size;
    /* In the deterministic ring the creator carves the TIB, in creation
     * order: taken from the heap at the host thread's start, two workers
     * created in one window got each other's address from one run to the
     * next, and every pointer to their TIBs and stacks with them. */
    s->tib = xbox_GuestDetOn() ? xbox_AllocThreadTib() : 0;
    /* Counted until it joins, so a reset never finds "every thread stopped"
     * with this one on its way in. */
    s->unwind_counted = xbox_GuestUnwindSpawnBegin();

    th = CreateThread(NULL, 0, bridge_thread_main, s, 0, NULL);
    if (!th) {
        xbox_GuestUnwindSpawnCancel(s->unwind_counted);
        if (s->tib)
            xbox_HeapFree(s->tib);
        free(s);
    }
    /* Record the game thread so a host-tick-driven title's watchdog can sample
     * it via xbox_thread_debug_handle. Harmless for default-model titles: they
     * spawn workers too, but never read it back. See kernel_thread.c. */
    else xbox_set_game_thread(th);
    return th;
}

/* ETHREAD.UniqueThread. XAPI's GetCurrentThreadId is
 * `mov eax, fs:[0x28]; mov eax, [eax+0x12C]`, and PsCreateSystemThreadEx's
 * ThreadId out parameter must hand the creator the same value. Neither was
 * written, so every thread's id was 0: a title that keeps a table of its
 * threads by id (Test Drive: Eve of Destruction's task system) found every
 * thread in the main thread's slot, and its worker waited for work
 * addressed to it for ever. Ids are unique, non-zero and never reused,
 * like the kernel's. */
#define ETHREAD_UNIQUE_THREAD 0x12Cu
static volatile LONG s_next_thread_id;

static uint32_t bridge_assign_thread_id(uint32_t kthread, uint32_t thread_id_va)
{
    uint32_t id = (uint32_t)InterlockedIncrement(&s_next_thread_id) * 4u;

    if (kthread)
        BRIDGE_MEM32(kthread + ETHREAD_UNIQUE_THREAD) = id;
    if (thread_id_va)
        BRIDGE_MEM32(thread_id_va) = id;
    return id;
}

/* A worker with its guest thread object: the object is made first and holds
 * an extra reference until the handle token owns one, so a worker that ends
 * at once cannot free it underneath us. The KE shadow gets its own duplicate
 * of the host thread handle, which is what KeWaitForSingleObject waits on. */
static HANDLE bridge_spawn_guest_thread(recomp_func_t fn, uint32_t ctx1,
                                        uint32_t ctx2, uint32_t stack_top,
                                        uint32_t routine, uint32_t handle_va,
                                        uint32_t tls_size, int suspended,
                                        uint32_t thread_id_va)
{
    uint32_t obj = thobj_alloc();
    HANDLE th, shadow = NULL;

    /* Its place in the deterministic ring is taken here, by the creator,
     * not at the host thread's start. */
    xbox_GuestDetThreadNew(obj);

    /* CreateSuspended: the host thread starts at once, as it always has;
     * with guest_sched the guest CPU holds it at its join until the title
     * resumes it (JSRF's ADX spinner sub_0013B180 must not run before its
     * lock resumes it). Off, the thread waits at its start gate instead. */
    if (suspended && obj && !xbox_GuestSchedSuspend(obj, 1, NULL))
        thobj_gate_arm(obj);

    /* Before the thread can run: its first GetCurrentThreadId may come before
     * the creator has seen the id at all. */
    /* With the object pool full there is no object to hold it, but the
     * creator still files the thread by the id it is handed. */
    bridge_assign_thread_id(obj, thread_id_va);

    thobj_ref(obj);
    th = bridge_spawn_thread(fn, ctx1, ctx2, stack_top, routine, obj, tls_size);
    if (!th) {
        thobj_unref(obj);   /* the thread's own: it never ran */
        /* Its ring slot too: a NEW slot counts as runnable, and the token
         * handed to a thread that never joins would wait for good. */
        xbox_GuestDetThreadDrop(obj);
    } else {
        if (obj && DuplicateHandle(GetCurrentProcess(), th, GetCurrentProcess(),
                                   &shadow, 0, FALSE, DUPLICATE_SAME_ACCESS))
            ke_shadow_insert(obj, shadow);
        if (handle_va) {
            bridge_write_handle(handle_va, th);
            thobj_attach_token(BRIDGE_MEM32(handle_va), obj);
        }
    }
    thobj_unref(obj);
    return th;
}

/* Two ways a title expects its first PsCreateSystemThreadEx to behave.
 *
 * INLINE (default): the first call IS the game starting -- run the routine
 * inline, inheriting register state, and it drives its own main loop forever.
 * This is what Halo and Crimson Skies need and the historical behavior.
 *
 * SPAWN: the title's entry spawns an init thread and RETURNS, expecting the host
 * to drive the per-frame tick afterwards (Burnout 3 is tick-driven). Here the
 * first call must spawn a real thread and return, so control comes back to the
 * host. Opt in with xbox_SetThreadMode before the game starts. See
 * docs/technical/burnout3-reunification.md. */
/* XBOX_THREAD_MODE_* and xbox_SetThreadMode are declared in xbox_memory_layout.h. */
static int g_thread_mode = XBOX_THREAD_MODE_INLINE;
void xbox_SetThreadMode(int mode) { g_thread_mode = mode; }

static void bridge_PsCreateSystemThreadEx(void)
{
    uint32_t xbox_handle_ptr = STACK_ARG(0);
    uint32_t tls_size        = STACK_ARG(3);
    uint32_t thread_id_ptr   = STACK_ARG(4);
    uint32_t start_context1  = STACK_ARG(5);
    uint32_t start_context2  = STACK_ARG(6);
    uint32_t start_routine   = STACK_ARG(9);
    /* In SPAWN mode there is no privileged "first call": every thread is real,
     * so the entry can return. In INLINE mode the first call runs the game. */
    int is_first_call = (g_thread_mode == XBOX_THREAD_MODE_INLINE)
                        && (g_thread_call_count == 0);
    /* SPAWN: the entry thread that makes this first call carries on as the
     * host-driven tick (fs:[0x28] = the main TIB's object), so it needs an
     * id of its own as well; INLINE gives it one below. */
    if (g_thread_mode != XBOX_THREAD_MODE_INLINE && g_thread_call_count == 0)
        bridge_assign_thread_id(BRIDGE_MEM32(g_fs_base + 0x28), 0);
    g_thread_call_count++;

    fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx #%d: routine=0x%08X ctx1=0x%08X ctx2=0x%08X\n",
            g_thread_call_count, start_routine, start_context1, start_context2);
    fflush(stderr);

    /* Write a fake handle to the output pointer */
    if (xbox_handle_ptr) {
        BRIDGE_MEM32(xbox_handle_ptr) = 0xBEEF0001;  /* fake handle */
    }

    /* Call the start routine synchronously through the recomp dispatch.
     * Xbox thread start routines receive two parameters:
     *   void ThreadRoutine(PVOID StartContext1, PVOID StartContext2)
     * We push both onto the simulated stack (right-to-left).
     *
     * First call: the game's main thread entry point. Must run synchronously
     * and inherit the current register state (this IS the game starting).
     *
     * Subsequent calls: worker threads. Must save/restore ALL global registers
     * because on real Xbox each thread has its own register set. Without this,
     * the worker clobbers the caller's g_esi, g_ebx, etc. */
    if (start_routine) {
        recomp_func_t fn = recomp_lookup(start_routine);
        if (!fn) fn = recomp_lookup_manual(start_routine);
        if (fn) {
            if (is_first_call) {
                /* Main game thread: run directly, inheriting register state */
                xbox_log_thread_role("guest-main", start_routine);
                bridge_assign_thread_id(BRIDGE_MEM32(g_fs_base + 0x28),
                                        thread_id_ptr);
                /* Its TLS too: the stack is already in use, so the block
                 * comes from the heap, and the main TIB's fs:[0x28] object
                 * gets the TlsData pointer (see bridge_layout_tls). */
                if (tls_size) {
                    uint32_t blk = xbox_HeapAlloc((tls_size + 0xFu) & ~0xFu, 16);
                    uint32_t fs4 = blk ? bridge_layout_tls(
                        BRIDGE_MEM32(g_fs_base + 0x28),
                        blk + ((tls_size + 0xFu) & ~0xFu), tls_size) : 0;
                    fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx: %u-byte"
                            " TLS at 0x%08X, fs:[4] = 0x%08X\n", tls_size,
                            fs4 ? fs4 - tls_size : 0, fs4);
                    fflush(stderr);
                }
                xbox_DpcMarkGuestThread();
                xbox_GuestThreadPin("guest-main");
                g_esp -= 4; BRIDGE_MEM32(g_esp) = start_context2;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = start_context1;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
                /* The title's main thread runs inside this kernel call, which
                 * let the guest CPU go (RECOMP_GUEST_LOCK): take it back for
                 * the thread's whole life, as for any guest code a bridge
                 * runs, or the main thread runs unlocked against every
                 * worker, the race the lock is for. */
                {
                    int took = xbox_GuestCpuEnterCallback();
                    fn();
                    xbox_GuestCpuLeaveCallback(took);
                }
                g_esp += 12;
                fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx: main thread returned (g_eax=0x%08X)\n", g_eax);
                fflush(stderr);
            } else {
                /* Worker thread: a real one.
                 *
                 * This used to run the routine synchronously and restore the
                 * caller's registers afterwards, which is fine only for a
                 * worker that finishes. Halo's cache/file worker does not -- it
                 * blocks on an event waiting for requests, so CreateThread
                 * never returned and startup deadlocked before the main loop.
                 *
                 * Now that the register set is thread-local (RECOMP_TLS), a
                 * spawned thread gets its own, and the caller's is untouched by
                 * construction rather than by save/restore. */
                /* RECOMP_WORKERS=inline runs a title's worker routines on
                 * the calling thread instead of spawning one.
                 *
                 * Not a mode to ship a title in -- a worker that blocks
                 * waiting for requests never returns, and the caller never
                 * gets control back. It is a bisecting tool: when something
                 * only goes wrong with two guest threads running, this says so
                 * in one run, and the answer separates a concurrency bug from
                 * everything else it might have been. */
                const char *inline_workers = recomp_env(RENV_WORKERS);
                uint32_t stack_top;

                if (inline_workers && !strcmp(inline_workers, "inline")) {
                    fprintf(stderr, "  [KERNEL] workers=inline: running "
                            "worker 0x%08X on this thread\n", start_routine);
                    fflush(stderr);
                    /* An inline worker runs on the caller's thread object, so
                     * its own GetCurrentThreadId reads the caller's id; the
                     * creator still gets an id of its own for its tables. */
                    bridge_assign_thread_id(0, thread_id_ptr);
                    bridge_run_thread_inline(fn, start_context1, start_context2);
                    g_eax = 0;   /* not the worker's eax: the call succeeded */
                    return;
                }

                stack_top = xbox_AllocThreadStack();

                if (!stack_top) {
                    bridge_no_thread_stack("PsCreateSystemThreadEx", start_routine);
                } else {
                    bridge_spawn_guest_thread(fn, start_context1, start_context2,
                                              stack_top, start_routine,
                                              xbox_handle_ptr, tls_size,
                                              (STACK_ARG(7) & 0xFF) != 0,
                                              thread_id_ptr);
                    fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx: spawned "
                            "worker 0x%08X (ctx=0x%08X, stack top 0x%08X)\n",
                            start_routine, start_context1, stack_top);
                    fflush(stderr);
                }
            }
        } else {
            fprintf(stderr, "  [KERNEL] PsCreateSystemThreadEx: start routine 0x%08X not found in dispatch!\n",
                    start_routine);
        }
    }

    g_eax = 0; /* STATUS_SUCCESS */
}

/* ── NtClose (ordinal 187) ───────────────────────────────
 * NTSTATUS NtClose(HANDLE Handle)
 * Handle is a value (not a pointer), so safe for generic call.
 */

/* Asynchronous-handle bookkeeping, defined with the file bridges below. */
static void bridge_note_async_handle(uint32_t token);
static void bridge_forget_async_handle(uint32_t token);
static int  bridge_handle_is_async(uint32_t token);

/* Handle-table helpers; defined further below. Xbox memory slots are 32-bit
 * but native HANDLEs are 64-bit pointers, so handles are kept in a table and
 * referenced by tagged 32-bit tokens. */
static void   bridge_write_handle(uint32_t handle_va, HANDLE h);
static HANDLE bridge_take_handle(uint32_t token);

static void bridge_NtClose(void)
{
    uint32_t raw_handle = STACK_ARG(0);

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] NtClose: handle=0x%08X\n", raw_handle);
        fflush(stderr);
    }

    bridge_forget_async_handle(raw_handle);
    thobj_detach_token(raw_handle);

    /* Close real handles but skip fake/synthetic ones */
    if (raw_handle && raw_handle != 0xDEAD0001u && raw_handle != 0xBEEF0010u) {
        HANDLE h = bridge_take_handle(raw_handle);
        if (h && h != INVALID_HANDLE_VALUE)
            xbox_NtClose(h);   /* settles a pending overwrite; drops a dir context */
    }
    g_eax = 0; /* STATUS_SUCCESS */
}

/* A new contiguous block gets the protection asked for. A title may make its
 * own blocks read-only (MmSetAddressProtect), free them, and get the same
 * pages back: MechAssault crashed zeroing a fresh buffer whose pages it had
 * marked PAGE_READONLY before freeing them. The allocator makes the pages
 * writable before it zeroes them; this applies the requested protection. */
static void contig_protect(uint32_t xbox_va, uint32_t size, uint32_t prot)
{
    if (xbox_va && size)
        xbox_MmSetAddressProtect(XBOX_TO_NATIVE(xbox_va), size, prot);
}

/* ── MmAllocateContiguousMemory (ordinal 165) ─────────────
 * PVOID MmAllocateContiguousMemory(ULONG NumberOfBytes)
 */
static void bridge_MmAllocateContiguousMemory(void)
{
    uint32_t size = STACK_ARG(0);

    /* From the contiguous window, not the general heap: the caller is
     * entitled to assume (VA & 0x0FFFFFFF) | 0x80000000 == VA, because that
     * is how a driver converts between the address it holds and the one it
     * hands the hardware. See xbox_ContiguousAlloc. */
    uint32_t xbox_va = xbox_ContiguousAlloc(size, 4096);

    contig_protect(xbox_va, size, 0x04);   /* PAGE_READWRITE */

    if (KERNEL_LOG_ON_HALF()) {
        fprintf(stderr, "  [KERNEL] MmAllocateContiguousMemory: size=%u → Xbox VA 0x%08X\n",
                size, xbox_va);
        fflush(stderr);
    }

    g_eax = xbox_va;
}

/* ── MmAllocateSystemMemory (ordinal 167) ─────────────────
 * PVOID MmAllocateSystemMemory(ULONG NumberOfBytes, ULONG Protect)
 *
 * The kernel's own page allocator: whole pages, not the title's heap, and not
 * required to be physically contiguous. Titles use it for large buffers they
 * intend to keep -- Half-Life 2 takes one while loading a level, right after
 * it opens the .bsp.
 *
 * Unbridged this returned 0, and a NULL from an allocator is not a failure the
 * caller checks for here; it carried the pointer into graphics setup and hung
 * touching the NV2A aperture with it. Page-aligned out of the ordinary heap is
 * the right answer: the distinction the console draws between system memory
 * and the title heap is about which pool the pages come from, and there is one
 * pool here.
 *
 * Zeroed, because the console hands out zeroed pages and callers assume it.
 */
static void bridge_MmAllocateSystemMemory(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t prot = STACK_ARG(1);
    uint32_t xbox_va;

    (void)prot;
    if (!size) {
        g_eax = 0;
        return;
    }
    xbox_va = xbox_HeapAlloc(size, 4096);
    if (xbox_va)
        memset((void *)((uintptr_t)xbox_va + g_xbox_mem_offset), 0, size);
    else
        fprintf(stderr, "  [KERNEL] MmAllocateSystemMemory: %u bytes REFUSED\n",
                size);
    g_eax = xbox_va;
}

/* ── MmAllocateContiguousMemoryEx (ordinal 166) ───────────
 * PVOID MmAllocateContiguousMemoryEx(SIZE_T size, ULONG_PTR low, ULONG_PTR high,
 *                                     ULONG alignment, ULONG protect)
 */
/* Contiguous memory is addressed through the physical-memory mirror: physical
 * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
 * physical addresses check the returned pointer against that, so the address
 * has to be honoured rather than satisfied from the general heap. */
#define XBOX_PHYSICAL_MIRROR_BASE 0x80000000u

static void bridge_MmAllocateContiguousMemoryEx(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t low = STACK_ARG(1);
    uint32_t high = STACK_ARG(2);
    uint32_t align = STACK_ARG(3);
    uint32_t prot = STACK_ARG(4);
    uint32_t xbox_va;

    /*
     * A caller that constrains the range to exactly one allocation's worth is
     * demanding a specific physical address, not expressing a preference.
     * Halo does this for its two big pools and asserts on the result
     * (physical_memory_map.c:46) - XPhysicalAlloc passes lowest = the address
     * it wants and highest = lowest + size - 1, then requires
     * 0x80000000 | lowest back. Satisfying that from the heap fails the assert
     * and leaves its whole memory map wrong.
     */
    if (low && high >= low && (high - low + 1) <= size + 0x1000) {
        xbox_va = XBOX_PHYSICAL_MIRROR_BASE + low;
        contig_protect(xbox_va, size, 0x04);   /* writable for the zeroing */

        /* The console hands out zeroed pages here, and titles rely on it:
         * pool headers and free-list roots are assumed clear, so whatever the
         * backing view happened to contain shows up later as structures that
         * are "allocated" but full of garbage. */
        memset((void *)((uintptr_t)xbox_va + g_xbox_mem_offset), 0, size);
        contig_protect(xbox_va, size, prot);
        /* Keep the arena from handing the same pages to someone else. */
        xbox_ContiguousClaim(xbox_va, size);

        if (KERNEL_LOG_ON_HALF()) {
            fprintf(stderr, "  [KERNEL] MmAllocateContiguousMemoryEx: size=%u "
                    "pinned phys 0x%08X -> Xbox VA 0x%08X (zeroed)\n",
                    size, low, xbox_va);
            fflush(stderr);
        }
        g_eax = xbox_va;
        return;
    }

    if (align < 4096) align = 4096;
    /* Lowest/highest are physical and inclusive; the window maps physical P
     * at XBOX_CONTIG_BASE + P, so the arena can honour them directly. */
    if (high < low) {
        g_eax = 0;
        return;
    }
    xbox_va = xbox_ContiguousAllocEx(size, align, low, high);
    contig_protect(xbox_va, size, prot);

    /* A refusal is the title's problem only if it says who asked: the guest
     * return address and the stack above it (the XDK wrapper's callers). */
    if (!xbox_va) {
        static int n;
        if (n++ < 8) {
            int k;
            fprintf(stderr, "  [CONTIG] refused: caller 0x%08X size=%u low=0x%08X "
                    "high=0x%08X align=%u prot=0x%X stack:", g_xbox_kernel_caller,
                    size, low, high, align, prot);
            for (k = 5; k < 40; k++)
                fprintf(stderr, " %08X", STACK_ARG(k));
            fprintf(stderr, "\n");
        }
    }
    if (KERNEL_LOG_ON_HALF()) {
        fprintf(stderr, "  [KERNEL] MmAllocateContiguousMemoryEx: size=%u align=%u → Xbox VA 0x%08X\n",
                size, align, xbox_va);
        fflush(stderr);
    }

    g_eax = xbox_va;
}

/* ── MmFreeContiguousMemory (ordinal 171) ─────────────────
 * VOID MmFreeContiguousMemory(PVOID BaseAddress)
 */
static void bridge_MmFreeContiguousMemory(void)
{
    uint32_t addr = STACK_ARG(0);

    /* Back to the arena it came from. This used to call xbox_HeapFree, which
     * never matches a window address, so nothing contiguous was ever
     * reclaimed. The heap is still tried for an address the arena does not
     * own, which is harmless: it ignores what it never handed out. */
    if (!xbox_ContiguousFree(addr))
        xbox_HeapFree(addr);
    g_eax = 0;
}

/* ── NtAllocateVirtualMemory (ordinal 184) ────────────────
 * NTSTATUS NtAllocateVirtualMemory(PVOID *BaseAddress, ULONG ZeroBits,
 *     PULONG AllocationSize, ULONG AllocationType, ULONG Protect)
 */
/* RECOMP_NT_VA_ALIGN: the alignment of a kernel-chosen NtAllocateVirtualMemory
 * address, a power of two from 4096 to 65536 (the default, the console's).
 * JSRF needs 4096: it makes about 190 page-sized requests while loading a
 * stage, each one cost a 64 KB stride of the heap, and the gaps left no free
 * run for Dogenzaka's 3 MB CarObj01.dat buffer (17.9 MB free, the largest run
 * 3008 KB), so the game stopped on "Now Loading". Read once. */
static uint32_t nt_va_align(void)
{
    static uint32_t align;
    if (!align) {
        const char *v = recomp_env(RENV_NT_VA_ALIGN);
        unsigned long a = v && *v ? strtoul(v, NULL, 0) : 0;
        if (a >= 4096 && a <= 0x10000 && !(a & (a - 1))) {
            align = (uint32_t)a;
        } else {
            if (v && *v)
                fprintf(stderr, "  [KERNEL] RECOMP_NT_VA_ALIGN=%s ignored: a power"
                                " of two from 4096 to 65536\n", v);
            align = 0x10000u;
        }
    }
    return align;
}

static void bridge_NtAllocateVirtualMemory(void)
{
    uint32_t base_ptr = STACK_ARG(0);  /* PVOID* in Xbox VA */
    uint32_t zero_bits = STACK_ARG(1);
    uint32_t size_ptr = STACK_ARG(2);  /* PULONG in Xbox VA */
    uint32_t alloc_type = STACK_ARG(3);
    uint32_t protect = STACK_ARG(4);

    /* Read the requested size from Xbox memory */
    uint32_t size = size_ptr ? BRIDGE_MEM32(size_ptr) : 0;
    /* Read the base address hint (0 = let kernel choose) */
    uint32_t base_hint = base_ptr ? BRIDGE_MEM32(base_ptr) : 0;

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] NtAllocateVirtualMemory: base=0x%08X size=%u type=0x%X prot=0x%X\n",
                base_hint, size, alloc_type, protect);
        fflush(stderr);
    }

    /* RECOMP_EXT_VMA: a request for a specific address above the RAM mirrors
     * gets exactly that address, or a failure the caller can act on. The heap
     * path below never honours a base; it substitutes whatever its cursor is
     * at, which breaks any title that checks what it got against what it asked
     * for. Everything else (base = 0, or an address in mapped RAM) carries on
     * below. */
    if (base_ptr && size_ptr) {
        uint32_t vm_base = base_hint;
        uint32_t vm_size = size;
        uint32_t vm_status;

        if (guest_vmem_allocate(&vm_base, &vm_size, alloc_type, protect, &vm_status)) {
            if (KERNEL_LOG_ON()) {
                fprintf(stderr, "  [KERNEL] NtAllocateVirtualMemory (extended VMA): "
                                "base=0x%08X size=%u status=0x%08X\n",
                        vm_base, vm_size, vm_status);
                fflush(stderr);
            }
            if (vm_status == 0) {
                BRIDGE_MEM32(base_ptr) = vm_base;
                BRIDGE_MEM32(size_ptr) = vm_size;
            }
            g_eax = vm_status;
            return;
        }
    }

    if (size == 0) {
        g_eax = 0xC0000045u; /* STATUS_INVALID_PAGE_PROTECTION */
        return;
    }

    /*
     * Xbox NtAllocateVirtualMemory supports two modes:
     * - MEM_RESERVE (0x2000): Reserve virtual address space
     * - MEM_COMMIT  (0x1000): Commit pages within a reserved region
     * - MEM_RESERVE|MEM_COMMIT (0x3000): Both in one call
     *
     * Our Xbox heap (bump allocator) always commits memory immediately,
     * so MEM_COMMIT on an already-reserved region is a no-op.
     * Only allocate new memory when MEM_RESERVE is requested.
     */
    /* An address above physical RAM is not free memory -- it aliases.
     *
     * The runtime maps 64 MB and then mirrors it at 64 MB intervals,
     * because real Xbox RAM wraps on a 26-bit address bus. So a guest that
     * sub-allocates past the top of RAM does not get fresh pages, it gets
     * low memory that something else already owns, and the two quietly
     * share storage. Half-Life 2 put a CUtlRBTree element array at
     * 0x0CB80000, which aliases 0x00B80000; other regions it took land
     * inside the live heap (0x05B80000 -> 0x01B80000).
     *
     * Real hardware wraps *physical* addresses while translating virtual
     * ones, so this never happens there. Modelling every guest address as
     * physical is the gap, and that is a bigger change than a bridge fix.
     * Until then, say so: silent aliasing surfaces as corrupted data
     * structures far from here, which is the worst way to find it.
     */
    if (base_hint >= (g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram)) {
        static unsigned warned;
        if (warned++ < 8)
            fprintf(stderr,
                    "  [KERNEL] WARNING: allocation at 0x%08X is above "
                    "%u MB mapped; it aliases 0x%08X\n",
                    base_hint,
                    (unsigned)((g_xbox_map_size ? g_xbox_map_size
                                                : g_xbox_total_ram)
                               / (1024 * 1024)),
                    (uint32_t)(base_hint % (g_xbox_map_size
                                            ? g_xbox_map_size
                                            : g_xbox_total_ram)));
        fflush(stderr);
    }

    if (base_hint != 0 && (alloc_type & 0x2000) == 0) {
        /* MEM_COMMIT only, on an already-reserved region.
         * The memory is already committed by our bump allocator.
         * Don't change the base address - just return success. */
        if (KERNEL_LOG_ON()) {
            fprintf(stderr, "  [KERNEL] → MEM_COMMIT on existing region 0x%08X, no-op\n", base_hint);
            fflush(stderr);
        }
        g_eax = 0; /* STATUS_SUCCESS */
        return;
    }

    /* NT rounds the region to whole pages and says so through RegionSize. */
    if (size <= 0xFFFFF000u)
        size = (size + 0xFFFu) & ~0xFFFu;

    /* Allocate from Xbox heap (MEM_RESERVE or MEM_RESERVE|MEM_COMMIT).
     *
     * A pure MEM_RESERVE costs no RAM on real hardware -- it takes address
     * space out of a 4 GB range, not pages out of the 64 MB of memory -- so
     * titles reserve far more than the console physically has and commit a
     * fraction of it. Our heap is a bump allocator that commits everything it
     * hands out, so a large reserve asks for RAM that does not exist.
     *
     * Half-Life 2's XBE header sets PeHeapReserve to 128 MB, and its CRT
     * reserves exactly that during RtlCreateHeap. Failing it returned
     * STATUS_NO_MEMORY, RtlCreateHeap returned 0, and CRT init aborted before
     * main -- on a console with 64 MB, asking for 128 MB is normal, not an
     * error.
     *
     * So a reserve that does not fit is clamped to what the heap can actually
     * back, and the caller is told the real size through the IN/OUT RegionSize
     * parameter, which is where the API already reports the rounded figure.
     *
     * ponytail: the honest fix is a reserve that costs nothing and a commit
     * that backs pages on demand, which needs the allocator to separate the
     * two. This clamp is enough for a title that reserves generously and
     * commits little, and it fails loudly and later rather than silently and
     * at startup if one does not. */
    /* A kernel-chosen address is 64 KB-aligned, as on the console. Unreal
     * Engine 2's FMallocXbox indexes its pools by address bits 16-23; a pool
     * on a 4 KB boundary straddles two slots and frees hit the wrong pool.
     * The console aligns only the address space and backs each page on its
     * own; here the address is the heap, so a small request also costs the
     * gap in front of it. RECOMP_NT_VA_ALIGN lets a title that makes many
     * small requests ask for page alignment (see nt_va_align). */
    uint32_t va_align = base_hint ? 4096u : nt_va_align();
    uint32_t xbox_va = xbox_HeapAlloc(size, va_align);
    if (!xbox_va && (alloc_type & 0x2000) && !(alloc_type & 0x1000)) {
        /* A pure reservation too big for the heap. Take it from the mapped
         * space above RAM, where it costs no heap and the pages are distinct.
         *
         * Clamping instead -- handing back a fraction of what was asked for --
         * is what broke Half-Life 2. It reserves 128 MB and then 200 MB, got
         * 32 MB and 12.5 MB, and then sub-allocated across the range it
         * believed it owned. That walks past the top of RAM, where the mirrors
         * alias low memory, so its containers quietly shared storage with the
         * live heap. Granting the full range is both more honest and less
         * damaging. Returns 0 unless the title asked for a mapping larger than
         * RAM, so nothing changes for titles that did not. */
        xbox_va = xbox_ReserveAlloc(size, va_align);
        if (xbox_va) {
            fprintf(stderr, "  [KERNEL] NtAllocateVirtualMemory: reserve of %u"
                            " granted at 0x%08X above RAM\n", size, xbox_va);
            fflush(stderr);
        }
    }
    if (!xbox_va && (alloc_type & 0x2000) && !(alloc_type & 0x1000)) {
        uint32_t want = size;
        while (want > 0x10000 && !xbox_va) {
            want = (want / 2 + 0xFFFu) & ~0xFFFu;
            xbox_va = xbox_HeapAlloc(want, va_align);
        }
        if (xbox_va) {
            fprintf(stderr, "  [KERNEL] NtAllocateVirtualMemory: reserve of %u "
                            "clamped to %u (heap cannot back the full range)\n",
                    size, want);
            fflush(stderr);
            size = want;
        }
    }
    if (!xbox_va) {
        g_eax = 0xC0000017u; /* STATUS_NO_MEMORY */
        return;
    }

    /* Write back the allocated address and actual size */
    if (base_ptr) BRIDGE_MEM32(base_ptr) = xbox_va;
    if (size_ptr) BRIDGE_MEM32(size_ptr) = size;

    g_eax = 0; /* STATUS_SUCCESS */
}

/* ── NtFreeVirtualMemory (ordinal 199) ────────────────────
 * NTSTATUS NtFreeVirtualMemory(PVOID *BaseAddress, PULONG FreeSize,
 *     ULONG FreeType)
 */
/* -- NtQueryVirtualMemory (ordinal 217, 2 args = 8 bytes) --------------
 *
 * Xbox takes two arguments, not NT's four:
 *
 *     NTSTATUS NtQueryVirtualMemory(PVOID BaseAddress,
 *                                   PMEMORY_BASIC_INFORMATION Info);
 *
 * This has to be a guest-side answer. The existing xbox_NtQueryVirtualMemory
 * in kernel_memory.c calls the host VirtualQuery and memcpy's a host
 * MEMORY_BASIC_INFORMATION into guest memory, whose pointer fields are 64-bit
 * on an x64 build -- so every field after BaseAddress lands in the wrong place.
 *
 * It also has to exist at all. Without a bridge entry the thunk is left
 * unbridged, and a title's CRT heap creation calls this to probe its heap
 * region: RtlCreateHeap does
 *
 *     call NtQueryVirtualMemory ; test eax,eax ; jl fail
 *     cmp  mbi.BaseAddress, requested ; jne fail
 *     cmp  mbi.State, MEM_FREE        ; je  fail
 *
 * and returns 0 on any of those. On Half-Life 2 that null heap propagated
 * silently through the rest of CRT init.
 *
 * Guest MEMORY_BASIC_INFORMATION, 32-bit, 28 bytes:
 *     +0x00 BaseAddress   +0x04 AllocationBase  +0x08 AllocationProtect
 *     +0x0C RegionSize    +0x10 State           +0x14 Protect
 *     +0x18 Type
 *
 * The guest is one flat committed mapping, so that is what we report: any
 * address inside it is MEM_COMMIT / PAGE_READWRITE / MEM_PRIVATE, and anything
 * outside is MEM_FREE rather than an error, which is the honest answer and the
 * one that lets a caller distinguish the two.
 */
static void bridge_NtQueryVirtualMemory(void)
{
    uint32_t base_va = STACK_ARG(0);
    uint32_t info_va = STACK_ARG(1);
    uint32_t page_base = base_va & ~0xFFFu;

    if (!info_va) {
        g_eax = 0xC000000Du;               /* STATUS_INVALID_PARAMETER */
        return;
    }

    /* Anything the extended-VMA tracker owns is answered from its own records.
     * The generic answer below calls everything above RAM free, so a caller
     * walking its address space for a free range would be handed one that is
     * live. */
    {
        uint32_t vm_info[7];

        if (guest_vmem_query(base_va, vm_info)) {
            BRIDGE_MEM32(info_va + 0x00) = vm_info[0]; /* BaseAddress */
            BRIDGE_MEM32(info_va + 0x04) = vm_info[1]; /* AllocationBase */
            BRIDGE_MEM32(info_va + 0x08) = vm_info[2]; /* AllocationProtect */
            BRIDGE_MEM32(info_va + 0x0C) = vm_info[3]; /* RegionSize */
            BRIDGE_MEM32(info_va + 0x10) = vm_info[4]; /* State */
            BRIDGE_MEM32(info_va + 0x14) = vm_info[5]; /* Protect */
            BRIDGE_MEM32(info_va + 0x18) = vm_info[6]; /* Type */
            g_eax = 0;
            return;
        }
    }

    BRIDGE_MEM32(info_va + 0x00) = page_base;          /* BaseAddress */
    BRIDGE_MEM32(info_va + 0x04) = page_base;          /* AllocationBase */
    BRIDGE_MEM32(info_va + 0x08) = 0x04;               /* PAGE_READWRITE */
    BRIDGE_MEM32(info_va + 0x14) = 0x04;               /* Protect */
    BRIDGE_MEM32(info_va + 0x18) = 0x20000;            /* MEM_PRIVATE */

    if (page_base >= g_xbox_code_lo && page_base < XBOX_TOTAL_RAM) {
        BRIDGE_MEM32(info_va + 0x0C) = XBOX_TOTAL_RAM - page_base; /* RegionSize */
        BRIDGE_MEM32(info_va + 0x10) = 0x1000;         /* MEM_COMMIT */
    } else {
        /* Free to the next boundary, not one page. A caller enumerating free
         * memory then steps across the range instead of crawling it 4 KB at a
         * time; past the user range that is 0x80000 queries per lap, and on the
         * title this came from the walk wrapped at 0xFFFFFFFF and never ended.
         * Only with RECOMP_EXT_VMA, since it changes what every query above
         * the image answers. */
        uint32_t region = 0x1000;

        if (guest_vmem_active()) {
            /* Only where nothing else owns the answer: below the image, and
             * above the tracker's range. */
            uint32_t end = 0;

            if (page_base < g_xbox_code_lo)
                end = g_xbox_code_lo;
            else if (page_base >= GUEST_VMEM_TOP)
                end = 0xFFFFFFFFu;
            if (end > page_base)
                region = end - page_base;
        }
        BRIDGE_MEM32(info_va + 0x0C) = region;
        BRIDGE_MEM32(info_va + 0x10) = 0x10000;        /* MEM_FREE */
        BRIDGE_MEM32(info_va + 0x08) = 0;
        BRIDGE_MEM32(info_va + 0x18) = 0;
    }

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] NtQueryVirtualMemory: base=0x%08X -> "
                        "state=0x%X size=%u\n", base_va,
                        BRIDGE_MEM32(info_va + 0x10),
                        BRIDGE_MEM32(info_va + 0x0C));
        fflush(stderr);
    }
    g_eax = 0;                                          /* STATUS_SUCCESS */
}

/* NtFreeVirtualMemory without RECOMP_HEAP_RECLAIM, answered in guest terms.
 *
 * Both pointer arguments are guest addresses of guest values: *BaseAddress is
 * a 32-bit guest VA and *FreeSize a 32-bit byte count. Handing
 * XBOX_TO_NATIVE(base_ptr) to xbox_NtFreeVirtualMemory as a host PVOID * read
 * 8 bytes there -- the guest VA plus the next stack word -- and called the
 * host VirtualFree on the result. That failed every time (one title logged
 * tens of thousands of "NtFreeVirtualMemory failed ... err=487" in minutes),
 * and even a correct read would have released a slice of the guest RAM view
 * out from under the title.
 *
 * Guest memory is one committed mapping, and the regions a title frees here
 * came from bridge_NtAllocateVirtualMemory, i.e. from xbox_HeapAlloc (or
 * xbox_ReserveAlloc above RAM). So:
 *
 *   MEM_DECOMMIT  the pages stay mapped; they are zeroed, which is what the
 *                 title sees on hardware when it commits them again (a
 *                 recommit is a no-op in the allocate bridge).
 *   MEM_RELEASE   the heap block goes back to xbox_HeapFree (reused only
 *                 under RECOMP_HEAP_RECLAIM). A reservation above RAM comes
 *                 from a bump allocator and is not reused.
 *
 * NT rounds the range out to whole pages and writes the rounded base and
 * size back, and so does this. */
#define BRIDGE_MEM_DECOMMIT 0x4000u
#define BRIDGE_MEM_RELEASE  0x8000u
#define BRIDGE_FREE_VM_NOT_AT_BASE 0xC000009Fu

/* True when va lies inside a heap block but not at its start; left is
 * xbox_HeapBlockSize(va). The byte before an interior address is in the same
 * block, one byte further from its end. NT refuses a release there. */
static int bridge_heap_interior(uint32_t va, uint32_t left)
{
    return left && va && xbox_HeapBlockSize(va - 1) == left + 1;
}

static void bridge_free_guest_pages(uint32_t base_ptr, uint32_t size_ptr,
                                    uint32_t free_type)
{
    static unsigned long decommits, releases, refused;
    static uint64_t decommit_bytes;
    uint32_t base, size, page_base, end, left;
    uint32_t mapped = (uint32_t)(g_xbox_map_size ? g_xbox_map_size
                                                 : g_xbox_total_ram);

    if (!base_ptr || !size_ptr || !bridge_va_mapped(base_ptr, 4)
            || !bridge_va_mapped(size_ptr, 4)) {
        g_eax = 0xC0000005u;                    /* STATUS_ACCESS_VIOLATION */
        return;
    }
    base = BRIDGE_MEM32(base_ptr);
    size = BRIDGE_MEM32(size_ptr);

    if ((free_type != BRIDGE_MEM_DECOMMIT && free_type != BRIDGE_MEM_RELEASE)
            || (free_type == BRIDGE_MEM_RELEASE && size != 0)) {
        g_eax = 0xC00000F0u;           /* STATUS_INVALID_PARAMETER_2..3 */
        if (refused++ < 8) {
            fprintf(stderr, "  [KERNEL] NtFreeVirtualMemory: base=0x%08X "
                    "size=%u type=0x%X refused (bad type/size)\n",
                    base, size, free_type);
            fflush(stderr);
        }
        return;
    }

    /* Only the dynamic heap and the reservations above RAM are ever handed
     * out by the allocate bridge. Anything lower is the image or the stacks,
     * and zeroing it on a stray request would be far worse than refusing. */
    page_base = base & ~0xFFFu;
    if (page_base < XBOX_HEAP_BASE || page_base >= mapped) {
        g_eax = 0xC00000A0u;                /* STATUS_MEMORY_NOT_ALLOCATED */
        if (refused++ < 8) {
            fprintf(stderr, "  [KERNEL] NtFreeVirtualMemory: base=0x%08X "
                    "type=0x%X outside guest memory\n", base, free_type);
            fflush(stderr);
        }
        return;
    }

    left = xbox_HeapBlockSize(page_base);
    if (free_type == BRIDGE_MEM_RELEASE) {
        if (base != page_base || bridge_heap_interior(page_base, left)) {
            g_eax = BRIDGE_FREE_VM_NOT_AT_BASE;
            if (refused++ < 8) {
                fprintf(stderr, "  [KERNEL] NtFreeVirtualMemory: base=0x%08X "
                        "release inside a block refused\n", base);
                fflush(stderr);
            }
            return;
        }
        size = left;
        xbox_HeapFree(page_base);          /* ignores what it never handed out */
        releases++;
    } else {
        /* FreeSize 0 means "the whole region from here". */
        if (!size)
            size = left;
        end = (uint32_t)(((uint64_t)base + size + 0xFFFu) & ~(uint64_t)0xFFFu);
        if (end > mapped || end < page_base)
            end = mapped;
        /* Never past the block: its neighbour belongs to someone else. */
        if (left && end - page_base > left)
            end = page_base + left;
        size = end - page_base;
        if (size) {
            /* Decommitted pages come back read/write; the block stays, so
             * the heap's own unprotect on free does not cover this. */
            xbox_GuestUnprotect(page_base, size);
            memset(XBOX_TO_NATIVE(page_base), 0, size);
        }
        decommits++;
        decommit_bytes += size;
    }

    BRIDGE_MEM32(base_ptr) = page_base;
    BRIDGE_MEM32(size_ptr) = size;
    g_eax = 0;                                          /* STATUS_SUCCESS */

    /* Hot on a title with a growable heap (hundreds of decommits a second):
     * a running summary, not a line per call. */
    if (KERNEL_LOG_ON() || decommits + releases <= 4
            || ((decommits + releases) & 0x3FFFu) == 0) {
        fprintf(stderr, "  [KERNEL] NtFreeVirtualMemory: base=0x%08X size=%u "
                "type=0x%X (decommits=%lu/%llu KB releases=%lu)\n",
                page_base, size, free_type, decommits,
                (unsigned long long)(decommit_bytes / 1024), releases);
        fflush(stderr);
    }
}

static void bridge_NtFreeVirtualMemory(void)
{
    uint32_t base_ptr = STACK_ARG(0);
    uint32_t size_ptr = STACK_ARG(1);
    uint32_t free_type = STACK_ARG(2);

    if (base_ptr && size_ptr) {
        uint32_t vm_base = BRIDGE_MEM32(base_ptr);
        uint32_t vm_size = BRIDGE_MEM32(size_ptr);
        uint32_t vm_status;

        if (guest_vmem_free(&vm_base, &vm_size, free_type, &vm_status)) {
            if (vm_status == 0) {
                BRIDGE_MEM32(base_ptr) = vm_base;
                BRIDGE_MEM32(size_ptr) = vm_size;
            }
            g_eax = vm_status;
            return;
        }
    }

    /* Memory NtAllocateVirtualMemory took from the guest heap. Under
     * RECOMP_HEAP_RECLAIM a release returns the block to the heap and a
     * decommit zeroes the pages it names, since heap memory stays committed. */
    if (xbox_HeapReclaimEnabled() && base_ptr && size_ptr) {
        uint32_t vm_base = BRIDGE_MEM32(base_ptr);
        uint32_t left = xbox_HeapBlockSize(vm_base);

        if (left) {
            if (free_type & 0x8000) {              /* MEM_RELEASE */
                if (bridge_heap_interior(vm_base, left)) {
                    g_eax = BRIDGE_FREE_VM_NOT_AT_BASE;
                    return;
                }
                xbox_HeapFree(vm_base);
                /* NT writes back what it released: the base and the size. */
                BRIDGE_MEM32(size_ptr) = left;
            } else {
                /* MEM_DECOMMIT keeps the block, but on the console the pages
                 * are gone and a later MEM_COMMIT (a no-op here) brings them
                 * back zeroed. Zero them now so it does. */
                uint32_t vm_size = BRIDGE_MEM32(size_ptr);
                uint32_t n = (vm_size && vm_size < left) ? vm_size : left;
                uint32_t page_base = vm_base & ~0xFFFu;
                uint64_t end = ((uint64_t)vm_base + n + 0xFFFu) & ~(uint64_t)0xFFFu;
                /* NT decommits whole pages and writes back the rounded range;
                 * both stay inside the block (a block need not start on a
                 * page, and then its first page is shared). */
                if (end > (uint64_t)vm_base + left)
                    end = (uint64_t)vm_base + left;
                if (xbox_HeapBlockSize(page_base) != left + (vm_base - page_base))
                    page_base = vm_base;
                xbox_GuestUnprotect(page_base, (uint32_t)(end - page_base));
                memset(XBOX_TO_NATIVE(page_base), 0, (size_t)(end - page_base));
                BRIDGE_MEM32(base_ptr) = page_base;
                BRIDGE_MEM32(size_ptr) = (uint32_t)(end - page_base);
            }
            g_eax = 0;
            return;
        }
    }

    bridge_free_guest_pages(base_ptr, size_ptr, free_type);
}

/* ── ExAllocatePool / ExAllocatePoolWithTag (ordinals 15, 16) ─
 * Must allocate from Xbox heap so the returned pointer is an Xbox VA
 * that can be accessed via MEM32(). Native HeapAlloc returns 64-bit
 * pointers that get truncated and produce garbage Xbox VAs.
 */
/* ExQueryNonVolatileSetting(ValueIndex, Type, Value, ValueLength, ResultLength)
 *
 * Titles read region, language and AV settings from EEPROM through this very
 * early in boot. Ordinal 24 was previously routed to bridge_ExQueryPoolBlockSize,
 * so the call returned a pool size where the game expected a settings blob. */
/* ── FscGetCacheSize (35) / FscSetCacheSize (37) ───────────
 *
 * The Xbox filesystem cache, sized in 4 KB pages. A title that streams from a
 * pack file resizes it around the work: Half-Life 2's pack scanner
 * (sub_0041E650) reads the current size, sets 1 MB for the scan, and puts the
 * old value back when it is done.
 *
 * There is no cache here -- reads go to the host filesystem, which has its
 * own -- so the size is only ever a number the title stores and restores.
 * Keeping it is still worth doing: unbridged, the getter returned 0, and a
 * title that saves that and restores it later is restoring a cache size of
 * zero pages. 64 KB is the console's own default.
 */
#define XBOX_FSCACHE_DEFAULT_PAGES 16u      /* 64 KB in 4 KB pages */

static uint32_t g_fscache_pages = XBOX_FSCACHE_DEFAULT_PAGES;

static void bridge_FscGetCacheSize(void)
{
    g_eax = g_fscache_pages;
}

static void bridge_FscSetCacheSize(void)
{
    uint32_t pages = STACK_ARG(0);

    /* The kernel rejects a request it cannot satisfy and leaves the current
     * size alone; the caller checks for a negative status. Nothing here can
     * fail, so accept it and remember what was asked for. */
    g_fscache_pages = pages;
    g_eax = STATUS_SUCCESS;
}

/* ── RtlCompareMemory (268) / RtlCompareMemoryUlong (269) ──
 *
 * Both answer "how far do these match", counted in bytes from the start, and
 * both are used to decide whether a buffer needs work rather than to do it.
 * Unbridged they returned 0, which reads as "differs at the first byte" -- the
 * safe-looking answer that is wrong whenever the caller is checking for a
 * region it can skip.
 *
 * RtlCompareMemoryUlong compares against a repeating ULONG and only ever
 * examines whole ULONGs, so a length that is not a multiple of four leaves the
 * remainder uncompared; the count it returns is still in bytes.
 */
static void bridge_RtlCompareMemory(void)
{
    uint32_t a_va   = STACK_ARG(0);
    uint32_t b_va   = STACK_ARG(1);
    uint32_t length = STACK_ARG(2);
    const uint8_t *a, *b;
    uint32_t i;

    if (!a_va || !b_va || !length) {
        g_eax = 0;
        return;
    }
    a = (const uint8_t *)XBOX_TO_NATIVE(a_va);
    b = (const uint8_t *)XBOX_TO_NATIVE(b_va);
    for (i = 0; i < length; i++) {
        if (a[i] != b[i])
            break;
    }
    g_eax = i;
}

static void bridge_RtlCompareMemoryUlong(void)
{
    uint32_t base_va = STACK_ARG(0);
    uint32_t length  = STACK_ARG(1);
    uint32_t pattern = STACK_ARG(2);
    uint32_t i;

    if (!base_va) {
        g_eax = 0;
        return;
    }
    length &= ~3u;                      /* whole ULONGs only */
    for (i = 0; i < length; i += 4) {
        if (BRIDGE_MEM32(base_va + i) != pattern)
            break;
    }
    g_eax = i;
}

static void bridge_ExQueryNonVolatileSetting(void)
{
    uint32_t value_index  = STACK_ARG(0);
    uint32_t type_va      = STACK_ARG(1);
    uint32_t value_va     = STACK_ARG(2);
    uint32_t value_length = STACK_ARG(3);
    uint32_t result_va    = STACK_ARG(4);

    NTSTATUS st = xbox_ExQueryNonVolatileSetting(
        value_index,
        type_va   ? (PULONG)&BRIDGE_MEM32(type_va)   : NULL,
        value_va  ? (PVOID)((uintptr_t)value_va + g_xbox_mem_offset) : NULL,
        value_length,
        result_va ? (PULONG)&BRIDGE_MEM32(result_va) : NULL);

    g_eax = (uint32_t)st;
}

/* HalReturnToFirmware(Routine) - the title asking to reboot or quit.
 *
 * It never returns on hardware. Returning here would let the game run on past
 * a decision to quit, which reads as a hang rather than an exit. */
static void bridge_HalReturnToFirmware(void)
{
    uint32_t routine = STACK_ARG(0);

    /* Routine 2 is a quick reboot, which on Xbox is how a title hands off to
     * another image: XLaunchNewImage fills the launch data page and reboots.
     * So "the title is exiting" and "the title is launching something" look
     * identical here, and the launch page is what tells them apart. */
    {
        uint32_t page = BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_LAUNCH_DATA_PAGE);

        if (page) {
            char path[64];
            uint32_t i;

            for (i = 0; i < sizeof(path) - 1; i++) {
                uint8_t c = BRIDGE_MEM8(page + 8 + i);
                if (!c) break;
                path[i] = (char)c;
            }
            path[i] = 0;
            fprintf(stderr, "  [KERNEL] launch data page 0x%08X:"
                            " type=%u titleid=0x%08X path='%s'\n",
                    page, BRIDGE_MEM32(page), BRIDGE_MEM32(page + 4), path);
            /* XapiBootToDash packs its reason and two parameters into the
             * front of the launch data, so this says why the title asked to
             * leave rather than merely that it did. */
            fprintf(stderr, "  [KERNEL]   launch data:");
            for (i = 0; i < 8; i++)
                fprintf(stderr, " %08X", BRIDGE_MEM32(page + 1024 + i * 4));
            fprintf(stderr, "\n");
        } else {
            fprintf(stderr, "  [KERNEL] no launch data page set\n");
        }
    }

    /* Who asked to quit.
     *
     * A title exiting looks identical whether it finished cleanly, hit an
     * error path, or was told to reboot -- and the routine number does not say
     * which. The guest call chain does. Same GS format tools/stackwalk.py
     * reads. */
    {
        const uint8_t *mem = (const uint8_t *)g_xbox_mem_offset;
        uint32_t i;

        fprintf(stderr, "  [KERNEL] exit requested, guest esp=0x%08X:\n", g_esp);
        for (i = 0; i < 200; i++) {
            uint32_t a = g_esp + i * 4;
            if (a < 0x00010000u || a >= 0x04000000u) break;
            fprintf(stderr, "    GS %08X %08X\n", a,
                    *(const uint32_t *)(mem + a));
        }
        fflush(stderr);
    }

    xbox_PeekSample("exit peek");
    fprintf(stderr, "  [KERNEL] HalReturnToFirmware: routine=%u - title is exiting\n",
            routine);
    fflush(stderr);

    /* Write the indirect-branch targets before the process goes away. This
     * path ends in ExitProcess, which does not run atexit handlers, so the
     * host's registered dump never fires -- and a title that gives up during
     * boot is exactly the one whose targets are worth having. No-op unless
     * RECOMP_ICALL_FEEDBACK is on. */
    RECOMP_ICALL_FEEDBACK_DUMP();

    /* The missing-file summary, for the same reason. On POSIX ExitProcess is
     * exit() and atexit runs after all; the summary prints once either way. */
    xbox_missing_summary("firmware");
    xbox_kernel_summary_report("firmware");

    /* Let a host-played FMV finish before the process goes away.
     *
     * The title is not the one presenting it, so it has no reason to wait --
     * it opens the file, carries on, and quits, which would kill the video
     * thread part-way through a five-second clip. Waiting here is what makes
     * the clip actually watchable, and it costs nothing when no video is
     * playing. Bounded, so a stuck player cannot stop the process exiting. */
    {
        extern int xbox_VideoIsPlaying(void);
        int waited = 0;

        while (xbox_VideoIsPlaying() && waited < 60000) {
            Sleep(50);
            waited += 50;
        }
        if (waited)
            fprintf(stderr, "  [KERNEL] waited %dms for the video to finish\n",
                    waited);
    }

    xbox_HalReturnToFirmware(routine);
}

static void bridge_ExAllocatePool(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t xbox_va = xbox_HeapAlloc(size, 16);

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] ExAllocatePool: size=%u → Xbox VA 0x%08X\n",
                size, xbox_va);
        fflush(stderr);
    }

    g_eax = xbox_va;
}

static void bridge_ExAllocatePoolWithTag(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t tag = STACK_ARG(1);
    uint32_t xbox_va = xbox_HeapAlloc(size, 16);

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] ExAllocatePoolWithTag: size=%u tag='%c%c%c%c' → Xbox VA 0x%08X\n",
                size,
                (char)(tag & 0xFF), (char)((tag >> 8) & 0xFF),
                (char)((tag >> 16) & 0xFF), (char)((tag >> 24) & 0xFF),
                xbox_va);
        fflush(stderr);
    }

    g_eax = xbox_va;
}

/* ── KfRaiseIrql / KfLowerIrql (ordinals 160, 161) ────── */
static void bridge_KfRaiseIrql(void)
{
    uint32_t new_irql = g_ecx; /* fastcall: KIRQL is passed in CL */
    g_eax = (uint32_t)xbox_KfRaiseIrql((UCHAR)new_irql);
}

static void bridge_KfLowerIrql(void)
{
    uint32_t new_irql = g_ecx; /* fastcall: KIRQL is passed in CL */
    xbox_KfLowerIrql((UCHAR)new_irql);
    g_eax = 0;
}

/* ── KeRaiseIrqlToDpcLevel (ordinal 129) ─────────────────── */
static void bridge_KeRaiseIrqlToDpcLevel(void)
{
    g_eax = (uint32_t)xbox_KeRaiseIrqlToDpcLevel();
}

/* ── RtlInitializeCriticalSection / Enter / Leave (ordinals 291, 277, 294) ─ */
static void bridge_RtlInitializeCriticalSection(void)
{
    uint32_t cs_va = STACK_ARG(0);
    xbox_RtlInitializeCriticalSection(XBOX_TO_NATIVE(cs_va));
    g_eax = 0;
}

static void bridge_RtlEnterCriticalSection(void)
{
    uint32_t cs_va = STACK_ARG(0);
    xbox_RtlEnterCriticalSection(XBOX_TO_NATIVE(cs_va));
    g_eax = 0;
}

static void bridge_RtlLeaveCriticalSection(void)
{
    uint32_t cs_va = STACK_ARG(0);
    xbox_RtlLeaveCriticalSection(XBOX_TO_NATIVE(cs_va));
    g_eax = 0;
}

/* ── KeQueryPerformanceCounter / Frequency (ordinals 126, 127) ─ */
static void bridge_KeQueryPerformanceCounter(void)
{
    LARGE_INTEGER li = xbox_KeQueryPerformanceCounter();
    g_eax = (uint32_t)li.LowPart;
    g_edx = (uint32_t)li.HighPart;
}

static void bridge_KeQueryPerformanceFrequency(void)
{
    LARGE_INTEGER li = xbox_KeQueryPerformanceFrequency();
    g_eax = (uint32_t)li.LowPart;
    g_edx = (uint32_t)li.HighPart;
}

/* ── KeQuerySystemTime (ordinal 128) ─────────────────────── */
static void bridge_KeQuerySystemTime(void)
{
    uint32_t time_ptr = STACK_ARG(0);
    xbox_KeQuerySystemTime(XBOX_TO_NATIVE(time_ptr));
    g_eax = 0;
}

/* ── MmQueryStatistics (ordinal 181) ─────────────────────── */
static void bridge_MmQueryStatistics(void)
{
    uint32_t stats_ptr = STACK_ARG(0);
    g_eax = (uint32_t)xbox_MmQueryStatistics(XBOX_TO_NATIVE(stats_ptr));
}

/* ── NtCreateEvent (ordinal 189) ─────────────────────────── */
static void bridge_NtCreateEvent(void)
{
    uint32_t handle_ptr = STACK_ARG(0);
    uint32_t obj_attr_ptr = STACK_ARG(1);
    uint32_t event_type = STACK_ARG(2);
    uint32_t initial_state = STACK_ARG(3);

    /* Use local HANDLE to avoid 8-byte write to 4-byte Xbox memory slot.
     * On x64, HANDLE is 8 bytes but Xbox expects 4-byte handles. */
    HANDLE local_handle = NULL;
    NTSTATUS status = xbox_NtCreateEvent(
        &local_handle,
        XBOX_TO_NATIVE(obj_attr_ptr),
        event_type, initial_state);

    if (handle_ptr) {
        bridge_write_handle(handle_ptr, local_handle);
    }

    fprintf(stderr, "  [BRIDGE] NtCreateEvent: handle_ptr=0x%08X type=%u init=%u → status=0x%08X handle=0x%08X\n",
            handle_ptr, event_type, initial_state, (uint32_t)status,
            (uint32_t)(uintptr_t)local_handle);

    g_eax = (uint32_t)status;
}

static HANDLE ke_shadow_lookup(uint32_t guest_va);
static void ke_shadow_insert(uint32_t guest_va, HANDLE host);
static HANDLE bridge_resolve_handle(uint32_t token);
static HANDLE ke_guest_event(uint32_t guest_va, int *type);

/* Bring a header-owned host event in line with guest SignalState before a
 * wait. Explicitly initialized shadows keep their existing host-state policy. */
static HANDLE ke_guest_event_prepare(uint32_t guest_va, int *type)
{
    HANDLE h = ke_guest_event(guest_va, type);
    if (h) {
        if (BRIDGE_MEM32(guest_va + 4) == 0) {
            ResetEvent(h);
            if (BRIDGE_MEM32(guest_va + 4) != 0) /* set meanwhile */
                SetEvent(h);
        } else {
            SetEvent(h);
        }
    }
    return h;
}

/* ── KeSetEvent (ordinal 145) ────────────────────────────── */
static void bridge_KeSetEvent(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    uint32_t wait = STACK_ARG(2);
    HANDLE h;

    (void)increment;
    (void)wait;

    {   /* An event the title built itself (see ke_guest_event). */
        int type;
        HANDLE ge = ke_guest_event(guest_va, &type);
        if (ge) {
            g_eax = BRIDGE_MEM32(guest_va + 4) != 0;   /* previous state */
            BRIDGE_MEM32(guest_va + 4) = 1;
            SetEvent(ge);
            return;
        }
    }
    h = ke_shadow_lookup(guest_va);
    if (!h)
        h = bridge_resolve_handle(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h)
        g_eax = (uint32_t)SetEvent(h);
    else
        g_eax = 0;
}

/* A user-mode alertable wait on a thread with deferred file I/O APCs (see
 * bridge_complete_file_io) runs them and returns STATUS_USER_APC without
 * blocking, as the kernel does; XAPI's SleepEx and WaitFor...Ex turn that into
 * WAIT_IO_COMPLETION. Only the waiting thread's own requests fill the queue
 * (empty while deferral is off), so no APC can arrive during a wait
 * that started empty.
 *
 * The object waits test their objects first, as KeWaitFor... does: with APCs
 * pending they wait with a zero timeout (bridge_user_apc_timeout) and deliver
 * only when that times out (bridge_user_apc_finish). A signalled object must
 * win: a title that waits alertably for its read event would otherwise take
 * STATUS_USER_APC and loop on every wait while the event sat signalled. */
static void deliver_one_apc(uint32_t apc_routine, uint32_t apc_context,
                            uint32_t iostatus);

static int bridge_user_apc_pending(uint32_t wait_mode, uint32_t alertable)
{
    return alertable && wait_mode == 1 /* UserMode */ && kuapc_pending();
}

/* The timeout an object wait uses: zero while APCs are pending. */
static PLARGE_INTEGER bridge_user_apc_timeout(int pending, uint32_t timeout_va,
                                              LARGE_INTEGER *zero)
{
    if (!pending)
        return (PLARGE_INTEGER)XBOX_TO_NATIVE(timeout_va);
    zero->QuadPart = 0;
    return zero;
}

static void bridge_user_apc_finish(int pending)
{
    if (!pending || g_eax != 0x00000102u)    /* STATUS_TIMEOUT */
        return;
    kuapc_drain(deliver_one_apc);
    g_eax = 0x000000C0u;                     /* STATUS_USER_APC */
}

/* KeDelayExecutionThread has no object to test, so it delivers at once.
 * Returns 1 when it did, with g_eax set. */
static int bridge_user_apc_wait(uint32_t wait_mode, uint32_t alertable)
{
    if (!bridge_user_apc_pending(wait_mode, alertable))
        return 0;
    kuapc_drain(deliver_one_apc);
    g_eax = 0x000000C0u;                     /* STATUS_USER_APC */
    return 1;
}

/* ── KeWaitForSingleObject (ordinal 159) ─────────────────── */
static void bridge_KeWaitForSingleObject(void)
{
    uint32_t object = STACK_ARG(0);
    uint32_t wait_reason = STACK_ARG(1);
    uint32_t wait_mode = STACK_ARG(2);
    uint32_t alertable = STACK_ARG(3);
    uint32_t timeout_ptr = STACK_ARG(4);
    HANDLE h;
    int apc = bridge_user_apc_pending(wait_mode, alertable);
    LARGE_INTEGER zero;
    PLARGE_INTEGER timeout = bridge_user_apc_timeout(apc, timeout_ptr, &zero);

    {   /* An event the title built itself (see ke_guest_event). Its
         * SignalState in guest memory is the truth -- XDK code resets it by
         * writing 0 there -- so bring the host event in line first. */
        int type;
        HANDLE ge = ke_guest_event_prepare(object, &type);
        if (ge) {
            g_eax = (uint32_t)xbox_KeWaitForSingleObject(
                ge, wait_reason, wait_mode, (BOOLEAN)alertable, timeout);
            if (g_eax == 0 && type == 1)               /* synchronization: consumed */
                BRIDGE_MEM32(object + 4) = 0;
            bridge_user_apc_finish(apc);
            return;
        }
    }

    h = thobj_det_wait_handle(object);
    if (!h)
        h = ke_shadow_lookup(object);
    if (!h)
        h = bridge_resolve_handle(object);
    if (!h)
        h = XBOX_TO_NATIVE(object);

    g_eax = (uint32_t)xbox_KeWaitForSingleObject(
        h, wait_reason, wait_mode, (BOOLEAN)alertable, timeout);
    bridge_user_apc_finish(apc);
}

/* ── NtWaitForSingleObject (ordinal 233) ─────────────────── */
/*
 * The synchronous sibling of ...Ex. Halo's synchronous ReadFile issues the read
 * and then waits on its completion event through this; unbridged it fell to the
 * "return 0" default (STATUS_SUCCESS = "already signalled"), so the read handshake
 * completed before the data arrived and the UI-map precache never made progress.
 */
static void bridge_NtWaitForSingleObject(void)
{
    HANDLE   handle      = bridge_resolve_wait(STACK_ARG(0));
    uint32_t alertable   = STACK_ARG(1);
    uint32_t timeout_ptr = STACK_ARG(2);

    /* No wait mode: the XAPI calls it from user mode. */
    int apc = bridge_user_apc_pending(1 /* UserMode */, alertable);
    LARGE_INTEGER zero;

    g_eax = (uint32_t)xbox_NtWaitForSingleObject(
        handle, (BOOLEAN)alertable, bridge_user_apc_timeout(apc, timeout_ptr, &zero));
    bridge_user_apc_finish(apc);
}

/* ── NtClearEvent (ordinal 186) ──────────────────────────── */
/* Resets an event to non-signalled. Halo clears the read-completion event
 * before each async map read; a no-op here left the event stuck signalled. */
static void bridge_NtClearEvent(void)
{
    HANDLE handle = bridge_resolve_handle(STACK_ARG(0));
    g_eax = (uint32_t)xbox_NtClearEvent(handle);
}

/* ── NtSetEvent (ordinal 225) ────────────────────────────── */
/* Signals an event and optionally returns its previous state. Unbridged it
 * no-op'd, so a producer's "work ready" signal never landed -- Halo's map-copy
 * worker thread then slept forever in WaitForSingleObject on the decompress
 * context's go-event and only the first 14 KB of the map ever loaded. */
static void bridge_NtSetEvent(void)
{
    HANDLE   handle = bridge_resolve_handle(STACK_ARG(0));
    uint32_t prev   = STACK_ARG(1);
    g_eax = (uint32_t)xbox_NtSetEvent(handle, XBOX_TO_NATIVE(prev));
}

/* ── NtPulseEvent (ordinal 205) ──────────────────────────── */
/* Signal-then-reset: releases threads currently waiting, then leaves the event
 * non-signalled. Same unbridged-no-op hazard as NtSetEvent in the map-load
 * handoff chain. PulseEvent carries the (deprecated, lossy) Xbox semantics
 * faithfully -- a waiter not yet blocked misses it, exactly as on hardware. */
static void bridge_NtPulseEvent(void)
{
    HANDLE handle = bridge_resolve_handle(STACK_ARG(0));
    if (handle) PulseEvent(handle);
    g_eax = 0;
}

/* ── NtWaitForSingleObjectEx (ordinal 234) ───────────────── */
/*
 * Unbridged, this fell through to the "no bridge, returning 0" default -- and 0
 * is STATUS_SUCCESS, so every wait returned instantly as though the object were
 * already signalled. Halo's main loop then spun: 91 million calls in 100
 * seconds, no blocking, no progress. A wait that always succeeds is worse than
 * one that always fails, because it looks like the game is running.
 */
static HANDLE bridge_resolve_handle(uint32_t token);

static void bridge_NtWaitForSingleObjectEx(void)
{
    HANDLE   handle      = bridge_resolve_wait(STACK_ARG(0));
    uint32_t wait_mode   = STACK_ARG(1);
    uint32_t alertable   = STACK_ARG(2);
    uint32_t timeout_ptr = STACK_ARG(3);
    int apc = bridge_user_apc_pending(wait_mode, alertable);
    LARGE_INTEGER zero;
    PLARGE_INTEGER timeout = bridge_user_apc_timeout(apc, timeout_ptr, &zero);

    static int logged = 0;
    if (logged++ < 20) {
        fprintf(stderr, "  [KERNEL] NtWaitForSingleObjectEx: token=0x%08X "
                "handle=%p timeout=%s\n",
                STACK_ARG(0), handle, timeout_ptr ? "finite" : "INFINITE");
        fflush(stderr);
    }

    g_eax = (uint32_t)xbox_NtWaitForSingleObjectEx(
        handle, (KPROCESSOR_MODE)wait_mode, (BOOLEAN)alertable, timeout);
    bridge_user_apc_finish(apc);
}

/* ── MmQueryAddressProtect (ordinal 179) ─────────────────── */
/* NtWaitForMultipleObjectsEx (ordinal 235, 6 args = 24 bytes)
 *
 * NTSTATUS NtWaitForMultipleObjectsEx(ULONG Count, HANDLE *Handles,
 *                                     WAIT_TYPE WaitType,
 *                                     KPROCESSOR_MODE WaitMode,
 *                                     BOOLEAN Alertable,
 *                                     PLARGE_INTEGER Timeout);
 *
 * Six, not five: WaitMode sits between WaitType and Alertable. Half-Life 2's
 * own call site settles it -- sub_0059BE0F pushes six dwords before the
 * thunk (esi, eax, ebx, 1, [ebp+0x18], edi) and the callee is expected to pop
 * them all.
 *
 * Getting it wrong cost 4 bytes of guest stack per call and shifted every
 * argument after WaitType, so the wait read Alertable as its timeout pointer
 * and reported INFINITE for every wait. The leak was invisible to the esp
 * invariant because sub_0059BE0F restores esp with `leave`: its own frame
 * came back correct while `pop edi; pop esi; pop ebx` took their values one
 * slot out, so the caller's `this` -- kept in ebx by sub_005ACDC0 -- came
 * back holding what esi had, and the next [ebx+0x94] read a string as a
 * pointer.
 *
 * xbox_NtWaitForMultipleObjectsEx has been in kernel_sync.c all along; only
 * the bridge wrapper was missing, so the thunk fell through to the fallback
 * and returned 0 -- STATUS_SUCCESS, meaning 'object 0 is signalled'. A wait
 * that always reports signalled turns a blocking wait into a busy loop, which
 * is exactly what Half-Life 2 does after spawning its first worker: the main
 * thread spins in a CUtlLinkedList walk making no indirect calls at all.
 *
 * Handles is a guest array of tokens, so each has to be resolved
 * individually -- the array cannot just be pointed at. Bounded because a
 * bogus Count would otherwise read arbitrary guest memory onto the stack;
 * MAXIMUM_WAIT_OBJECTS is the real kernel's own limit.
 */
static void bridge_NtWaitForMultipleObjectsEx(void)
{
    uint32_t count       = STACK_ARG(0);
    uint32_t handles_va  = STACK_ARG(1);
    uint32_t wait_type   = STACK_ARG(2);
    uint32_t wait_mode   = STACK_ARG(3);   /* KernelMode / UserMode */
    uint32_t alertable   = STACK_ARG(4);
    uint32_t timeout_ptr = STACK_ARG(5);

    HANDLE   handles[MAXIMUM_WAIT_OBJECTS];
    uint32_t i;
    int apc;
    LARGE_INTEGER zero;
    PLARGE_INTEGER timeout;

    /* A bad call fails as such even with APCs pending, as the kernel's
     * argument checks come before the wait. */
    if (count == 0 || count > MAXIMUM_WAIT_OBJECTS || !handles_va) {
        g_eax = 0xC000000Du;             /* STATUS_INVALID_PARAMETER */
        return;
    }
    apc = bridge_user_apc_pending(wait_mode, alertable);
    timeout = bridge_user_apc_timeout(apc, timeout_ptr, &zero);
    for (i = 0; i < count; i++)
        handles[i] = bridge_resolve_wait(BRIDGE_MEM32(handles_va + i * 4));

    {
        static int logged;
        if (logged++ < 20) {
            fprintf(stderr, "  [KERNEL] NtWaitForMultipleObjectsEx: count=%u type=%u timeout=%s\n",
                    count, wait_type, timeout_ptr ? "finite" : "INFINITE");
            for (i = 0; i < count; i++)
                fprintf(stderr, "      [%u] token=0x%08X host=%p\n", i,
                        BRIDGE_MEM32(handles_va + i * 4), handles[i]);
            fflush(stderr);
        }
    }

    g_eax = (uint32_t)xbox_NtWaitForMultipleObjectsEx(
        count, handles, wait_type, (BOOLEAN)alertable, timeout);
    bridge_user_apc_finish(apc);
}

/*
 * Takes an Xbox VA, so the native pointer has to be formed before the query --
 * an unbridged 0 return reads as PAGE_NOACCESS. Halo walks all 22 MB of its
 * physical memory map asserting every page is PAGE_READWRITE
 * (physical_memory_map.c:77), so a zero here stops startup on the first page.
 */
static void bridge_MmQueryAddressProtect(void)
{
    uint32_t address = STACK_ARG(0);

    g_eax = address ? (uint32_t)xbox_MmQueryAddressProtect(XBOX_TO_NATIVE(address))
                    : 0;
}

/* ── NtUserIoApcDispatcher (ordinal 232) ─────────────────── */
/*
 * The kernel side of XAPI's ReadFileEx/WriteFileEx. XAPI passes *this* as the
 * ApcRoutine to NtReadFile and puts the title's completion routine in
 * ApcContext, so the dispatcher's only job is to call it with Win32 argument
 * shape:
 *
 *   VOID CALLBACK Completion(DWORD dwErrorCode,
 *                            DWORD dwNumberOfBytesTransfered,
 *                            LPOVERLAPPED lpOverlapped)   // __stdcall, ret 12
 *
 * lpOverlapped is the IO_STATUS_BLOCK pointer: an NT OVERLAPPED begins with
 * Internal/InternalHigh, which is exactly a IO_STATUS_BLOCK, so the title's
 * OVERLAPPED and the block it handed to NtReadFile are the same address.
 * Halo's cache_files_windows completion relies on that -- it reads its own
 * field at lpOverlapped+0x10 and sets the flag the setup loop polls.
 */
/* Guest code a kernel call runs on the caller's own thread (an APC, an
 * inline DPC, a synchronize routine) writes the register globals the guest
 * function that made the call is still using. A callee that keeps the ABI
 * leaves ebx/esi/edi alone and pops its own arguments, but nothing checks
 * that, and the failure is intermittent: Darkwatch's loader resumed with an
 * APC's RDTSC value in esi and faulted (@ranzo312-cyber, #127). So each
 * such site puts them back, eax too unless the routine's result is the
 * call's own. */
typedef struct { uint32_t eax, ecx, edx, ebx, esi, edi, esp; } CallbackRegs;

static void callback_regs_save(CallbackRegs *r)
{
    r->eax = g_eax; r->ecx = g_ecx; r->edx = g_edx;
    r->ebx = g_ebx; r->esi = g_esi; r->edi = g_edi; r->esp = g_esp;
}

static void callback_regs_restore(const CallbackRegs *r, int keep_eax)
{
    if (!keep_eax)
        g_eax = r->eax;
    g_ecx = r->ecx; g_edx = r->edx;
    g_ebx = r->ebx; g_esi = r->esi; g_edi = r->edi; g_esp = r->esp;
}

static void bridge_NtUserIoApcDispatcher(void)
{
    uint32_t apc_context = STACK_ARG(0);
    uint32_t iostatus    = STACK_ARG(1);
    uint32_t status      = iostatus ? BRIDGE_MEM32(iostatus) : 0;
    uint32_t information = iostatus ? BRIDGE_MEM32(iostatus + 4) : 0;
    recomp_func_t fn;

    fn = recomp_lookup(apc_context);
    if (!fn) fn = recomp_lookup_manual(apc_context);
    if (!fn) {
        fprintf(stderr, "  [KERNEL] NtUserIoApcDispatcher: completion routine "
                "0x%08X not in dispatch\n", apc_context);
        fflush(stderr);
        g_eax = 0;
        return;
    }

    /* __stdcall, right-to-left. The callee's `ret 12` consumes the dummy
     * return address and all three arguments, so g_esp needs no fixup here. */
    CallbackRegs saved;
    callback_regs_save(&saved);
    g_esp -= 4; BRIDGE_MEM32(g_esp) = iostatus;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = information;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = (status == 0) ? 0 : status;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    {
        /* An APC runs in its thread's context: guest code on a guest thread,
         * so it holds the guest CPU this call let go of. */
        int took = xbox_GuestCpuEnterCallback();
        fn();
        xbox_GuestCpuLeaveCallback(took);
    }
    callback_regs_restore(&saved, 0);

    g_eax = 0;
}

/* ── KeDelayExecutionThread (ordinal 99) ─────────────────── */
/* Unbridged this returned instantly, turning every "sleep and retry" in the
 * title into a hot spin. Halo's cache-partition setup retries this way. */
static void bridge_KeDelayExecutionThread(void)
{
    uint32_t wait_mode    = STACK_ARG(0);
    uint32_t alertable    = STACK_ARG(1);
    uint32_t interval_ptr = STACK_ARG(2);

    if (bridge_user_apc_wait(wait_mode, alertable))
        return;

    g_eax = (uint32_t)xbox_KeDelayExecutionThread(
        (KPROCESSOR_MODE)wait_mode, (BOOLEAN)alertable,
        XBOX_TO_NATIVE(interval_ptr));
}

/* ── KeBugCheck (ordinal 95) / KeBugCheckEx (96) ─────────── */
/*
 * The title asking the kernel to die. Unbridged this returned 0 and execution
 * carried on into whatever the bug check was there to prevent, so the real
 * failure surfaced later somewhere unrelated. Report the code and stop
 * pretending the call succeeded.
 */
static void bridge_KeBugCheck(void)
{
    fprintf(stderr, "  [KERNEL] *** KeBugCheck: code=0x%08X ***\n",
            STACK_ARG(0));
    fflush(stderr);
    g_eax = 0;
}

static void bridge_KeBugCheckEx(void)
{
    fprintf(stderr, "  [KERNEL] *** KeBugCheckEx: code=0x%08X "
            "(0x%08X, 0x%08X, 0x%08X, 0x%08X) ***\n",
            STACK_ARG(0), STACK_ARG(1), STACK_ARG(2),
            STACK_ARG(3), STACK_ARG(4));
    fflush(stderr);
    g_eax = 0;
}

/* ── NtYieldExecution (ordinal 238) ──────────────────────── */
static void bridge_NtYieldExecution(void)
{
    g_eax = (uint32_t)xbox_NtYieldExecution();
}

/* ── MmGetPhysicalAddress (ordinal 173) ──────────────────── */
static void bridge_MmGetPhysicalAddress(void)
{
    uint32_t addr = STACK_ARG(0);
    /* Calls the same xbox_* the thunk table exposes, so there is one
     * implementation rather than two that have to be kept in agreement.
     * Note this bridge itself is not covered by any test: bridge functions
     * are static and driven by guest CPU state, and nothing in tests/ can
     * reach them. */
    g_eax = (uint32_t)xbox_MmGetPhysicalAddress((PVOID)(uintptr_t)addr);
}

/* ── MmSetAddressProtect (ordinal 182) ───────────────────── */
static void bridge_MmSetAddressProtect(void)
{
    uint32_t addr = STACK_ARG(0);
    uint32_t size = STACK_ARG(1);
    uint32_t prot = STACK_ARG(2);

    /* At the guest's page grain (xbox_GuestProtect) rather than through
     * xbox_MmSetAddressProtect, which protects whole host pages. */
    if (addr)
        xbox_GuestProtect(addr, size, prot, NULL);
    g_eax = 0;
}

/* ── AvSetDisplayMode (ordinal 3) ────────────────────────── */
static void bridge_AvSetDisplayMode(void)
{
    uint32_t addr = STACK_ARG(0);
    uint32_t step = STACK_ARG(1);
    uint32_t mode = STACK_ARG(2);
    uint32_t format = STACK_ARG(3);
    uint32_t pitch = STACK_ARG(4);
    uint32_t fb = STACK_ARG(5);

    /* The framebuffer the display is meant to scan out, and the format it is
     * in. This is the only place the address is stated: the title never writes
     * PCRTC_START itself, so without this there is nothing that says where the
     * guest believes its picture is. */
    fprintf(stderr, "  [AV] SetDisplayMode mode=0x%08X format=0x%08X"
                    " pitch=%u fb=0x%08X\n", mode, format, pitch, fb);
    fflush(stderr);

    {
        /* Point the framebuffer window at whatever the title just set, and
         * start it on the first display mode -- before that there is nothing
         * to show and no pitch to interpret it with. */
        extern void xbox_FramebufferWindowSet(uint32_t, uint32_t);
        extern void xbox_FramebufferWindowStart(void);
        uint32_t fb_va = fb;

        /* AvSetDisplayMode reports the scanout address the way the CRTC wants
         * it -- a physical address. The window has to read it the way the CPU
         * sees it. Where the title allocated says which: a framebuffer from
         * MmAllocateContiguousMemory lives in the window at XBOX_CONTIG_BASE,
         * so physical P is visible at XBOX_CONTIG_BASE + P. Reading P
         * directly lands in the loaded image instead, which is why the window
         * showed black while the executor was clearing and rasterising
         * correctly a few megabytes away. */
        if (fb_va && fb_va < XBOX_CONTIG_SIZE)
            fb_va = XBOX_CONTIG_BASE + fb_va;

        /* Record the resolved address, not the physical one the title passed.
         * Every reader of this wants to read guest memory with it, and the
         * physical form lands in the loaded image -- so the checksum probe
         * reported an unchanging zero while the title was drawing correctly a
         * few megabytes away, and so did every dump that asked for "the"
         * framebuffer. Resolving once here is the fix; resolving in each
         * caller is how there came to be two of them disagreeing. */
        xbox_SetDisplayMode(fb_va, pitch, mode, format);
        /* After the record: the window takes its size from it. */
        xbox_FramebufferWindowSet(fb_va, pitch);
        xbox_FramebufferWindowStart();
        /* After the address, pitch and size, so a walker that sees the new
         * generation also sees the new mode (present_pick, N8). */
        xbox_DisplayModeBump();
    }
    xbox_AvSetDisplayMode(XBOX_TO_NATIVE(addr), step, mode, format, pitch, fb);
    g_eax = 0;
}

/* ── PsTerminateSystemThread (ordinal 258) ───────────────
 * VOID PsTerminateSystemThread(NTSTATUS ExitStatus)
 *
 * On real Xbox, this terminates the calling thread (never returns).
 * In our recompiled version, threads run synchronously, so we just
 * return. The caller (sub_001D1818) handles this gracefully.
 */
static void bridge_PsTerminateSystemThread(void)
{
    uint32_t exit_status = STACK_ARG(0);

    fprintf(stderr, "  [KERNEL] PsTerminateSystemThread: status=0x%08X%s\n",
            exit_status, g_is_spawned_thread ? " (worker)" : " (main)");
    fflush(stderr);

    g_eax = exit_status;

    /*
     * This does not return on hardware. Returning was survivable while every
     * thread ran on the host's main thread, but a spawned worker that returns
     * here falls off the end of its start routine and into whatever bytes
     * follow -- Halo's input worker landed on an int 3, and the resulting
     * breakpoint took down the whole process while the main thread was still
     * inside input_initialize.
     *
     * The main thread still returns: it is the host's thread and unwinding
     * back to main() is how the process shuts down cleanly.
     */
    if (g_is_spawned_thread) {
        /* The normal exit for a worker, and therefore the one that has to
         * return the stack -- ExitThread never comes back to bridge_thread_main
         * to do it. */
        bridge_thread_end(exit_status);
        /* The deterministic mode kept the guest CPU through this call
         * (xbox_GuestCpuRelease) so the end above lands at a fixed pass;
         * outside it the call handed the CPU over, and the part ends the
         * thread's records (the stop probe's, the per-thread table's). */
        guest_cpu_part();
        /* Last: a reset waiting for this thread may wipe its stack now. */
        xbox_GuestUnwindPart();
        ExitThread(exit_status);
    }
    if (xbox_GuestDetOn())
        guest_cpu_part();
}

/* ── HalReadSMCTrayState (ordinal 47) ─────────────────────
 * VOID HalReadSMCTrayState(PDWORD TrayState, PDWORD TrayStateChangeCount)
 *
 * Returns DVD tray state. 0x10 = no disc, 0x14 = tray closed with disc.
 */
static void bridge_HalReadSMCTrayState(void)
{
    uint32_t state_ptr = STACK_ARG(0);
    uint32_t count_ptr = STACK_ARG(1);

    if (state_ptr) BRIDGE_MEM32(state_ptr) = 0x10;  /* No disc */
    if (count_ptr) BRIDGE_MEM32(count_ptr) = 0;
    g_eax = 0;
}

/* -- KeInsertQueueDpc (ordinal 119) ------------------------
 * BOOLEAN KeInsertQueueDpc(PKDPC Dpc, PVOID SystemArgument1,
 *                          PVOID SystemArgument2)
 *
 * Unbridged this returned 0, which reads to a driver as "already queued" and
 * means the deferred routine never runs. That is not a small loss: an
 * interrupt service routine is expected to do almost nothing except mask the
 * source and queue a DPC, so with this missing every driver that follows the
 * normal pattern acknowledges its interrupt and then does none of the work.
 * Half-Life 2's USB stack does exactly that -- its ISR masks the master
 * interrupt enable and queues here, and the enumeration it should have started
 * lives entirely in the deferred routine.
 *
 * ponytail: runs the routine inline rather than queueing it. A real DPC runs
 * at DISPATCH_LEVEL shortly after the ISR returns, and this runs it before the
 * ISR returns, on whichever thread queued it. That ordering difference has not
 * mattered for anything here yet; when it does, the upgrade is a real queue
 * drained by the thread that lowered IRQL, not a second call site.
 */
/* Run a DPC's deferred routine on the calling thread.
 *
 * VOID DeferredRoutine(PKDPC, PVOID Context, PVOID Arg1, PVOID Arg2),
 * __stdcall: its `ret 16` consumes the dummy return address and all four
 * arguments, so g_esp needs no fixup afterwards. The caller must already have
 * a guest stack -- true on a guest thread, and true on a host thread that has
 * taken a worker slice.
 *
 * Returns 1 if the routine was found and called.
 */
static int kernel_run_dpc(uint32_t dpc_va, uint32_t arg1, uint32_t arg2,
                          int prof_kind)
{
    uint32_t routine, context;
    recomp_func_t fn;
    int host;

    if (!dpc_va)
        return 0;
    routine = BRIDGE_MEM32(dpc_va + 12);
    context = BRIDGE_MEM32(dpc_va + 16);
    if (!routine)
        return 0;

    fn = recomp_lookup(routine);
    if (!fn) fn = recomp_lookup_manual(routine);
    if (!fn) {
        fprintf(stderr, "  [KERNEL] DPC routine 0x%08X not in dispatch\n",
                routine);
        fflush(stderr);
        return 0;
    }
    /* A host thread's call-in while the guest is being thrown away
     * (kernel_guest_unwind.c): counted as run, so nothing retries it. */
    host = xbox_GuestUnwindHostBegin();
    if (!host)
        return 1;

    BRIDGE_MEM32(dpc_va + 20) = arg1;
    BRIDGE_MEM32(dpc_va + 24) = arg2;

    {
        CallbackRegs saved;
        callback_regs_save(&saved);
        g_esp -= 4; BRIDGE_MEM32(g_esp) = arg2;
        g_esp -= 4; BRIDGE_MEM32(g_esp) = arg1;
        g_esp -= 4; BRIDGE_MEM32(g_esp) = context;
        g_esp -= 4; BRIDGE_MEM32(g_esp) = dpc_va;
        g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
        if (xbox_ProfOn()) {
            /* Begin before the raise: the gate wait inside it is the routine's. */
            void *prev = xbox_ProfBegin(prof_kind, routine);
            int _irql = xbox_IrqlEnterInterrupt(2);
            long long t0 = xbox_ProfNowUs();
            fn();
            xbox_ProfEnd(prev, xbox_ProfNowUs() - t0);
            xbox_IrqlLeaveInterrupt(_irql);
        } else {
            int _irql = xbox_IrqlEnterInterrupt(2);
            fn();
            xbox_IrqlLeaveInterrupt(_irql);
        }
        callback_regs_restore(&saved, 0);
    }
    xbox_GuestUnwindHostEnd(host);
    return 1;
}

/* -- KeSynchronizeExecution (ordinal 153) ------------------
 * BOOLEAN KeSynchronizeExecution(PKINTERRUPT Interrupt,
 *                                PKSYNCHRONIZE_ROUTINE SynchronizeRoutine,
 *                                PVOID SynchronizeContext)
 *
 * Runs a routine while holding the interrupt's spinlock at the ISR's IRQL,
 * which is how a driver touches its hardware from anywhere that is not the
 * ISR without racing the ISR. Unbridged it returned 0 and the routine never
 * ran -- the same failure as an unqueued DPC, and just as quiet: the driver
 * asks for exclusive access, is told it did not get it, and skips the work.
 *
 * The lock is the one-CPU gate the device models deliver ISRs under (one
 * for all interrupts, not the interrupt object's own).
 */
static void bridge_KeSynchronizeExecution(void)
{
    uint32_t routine = STACK_ARG(1);
    uint32_t context = STACK_ARG(2);
    recomp_func_t fn;

    fn = routine ? recomp_lookup(routine) : NULL;
    if (!fn && routine) fn = recomp_lookup_manual(routine);
    if (!fn) {
        fprintf(stderr, "  [KERNEL] KeSynchronizeExecution: routine 0x%08X "
                        "not in dispatch\n", routine);
        fflush(stderr);
        g_eax = 0;
        return;
    }

    /* BOOLEAN SynchronizeRoutine(PVOID Context), __stdcall. Its `ret 4` takes
     * the dummy return address and the argument, so g_esp needs no fixup. */
    CallbackRegs saved;
    callback_regs_save(&saved);
    g_esp -= 4; BRIDGE_MEM32(g_esp) = context;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    /* The ISR's exclusion: the APU and OHCI models and the vblank deliver
     * their ISRs holding the one-CPU gate when it is free and post them to
     * its holder when it is not (xbox_IrqPost), so holding it here keeps the
     * routine and those ISRs apart, as the interrupt's spinlock at DIRQL
     * does. The leave is a safe point: what was posted meanwhile runs there,
     * with the routine's result in g_eax saved around it. */
    /* The routine is the title's code on its own thread, so it holds the
     * guest CPU too (kernel_guest_cpu.c), taken after the gate: the order
     * everywhere is gate, then CPU, never the reverse. */
    if (xbox_ProfOn()) {
        void *prev = xbox_ProfBegin(XBOX_PROF_SYNC, routine);
        long long t0;
        int took;
        xbox_DispatchGateEnter();
        took = xbox_GuestCpuEnterCallback();
        t0 = xbox_ProfNowUs();
        fn();
        xbox_ProfEnd(prev, xbox_ProfNowUs() - t0);
        xbox_GuestCpuLeaveCallback(took);
        xbox_DispatchGateLeave();
    } else {
        int took;
        xbox_DispatchGateEnter();
        took = xbox_GuestCpuEnterCallback();
        fn();
        xbox_GuestCpuLeaveCallback(took);
        xbox_DispatchGateLeave();
    }
    /* g_eax is whatever the routine returned, which is this call's result. */
    callback_regs_restore(&saved, 1);
}

/* -- KeRemoveQueueDpc (ordinal 137) ------------------------
 * BOOLEAN KeRemoveQueueDpc(PKDPC Dpc)
 *
 * Cancels a queued DPC, returning whether it was still in the queue. DPCs run
 * inline here (see KeInsertQueueDpc), so by the time anyone can call this the
 * routine has already run and there is nothing to cancel. FALSE is both the
 * honest answer and the one that keeps a caller's bookkeeping right.
 */
static void bridge_KeRemoveQueueDpc(void);   /* defined with the queue */

/* The pending DPC queue.
 *
 * These used to run inline, on whichever thread queued them, before the caller
 * returned. That is not what a DPC is: an interrupt service routine masks its
 * source and queues, and the deferred routine runs afterwards at DISPATCH_LEVEL
 * -- after the ISR has returned. Running it inline inverts that, so a routine
 * that re-enables interrupts does it while the ISR that masked them is still on
 * the stack, and a driver's state machine re-enters itself from inside its own
 * interrupt.
 *
 * Queued properly now, and drained by the timer thread, which is the one thread
 * here that already has a guest stack and a TIB and runs nothing else urgent.
 *
 * ponytail: one queue, no IRQL, no per-processor list, and a DPC queued from a
 * DPC runs on the next drain rather than immediately. Nothing here depends on
 * DPC ordering beyond "after the ISR".
 */
#define XBOX_MAX_PENDING_DPC 64
typedef struct { uint32_t dpc, arg1, arg2; } PendingDpc;
static PendingDpc g_dpc_queue[XBOX_MAX_PENDING_DPC];
static volatile LONG g_dpc_head, g_dpc_tail;

/* The queue is fed from several host threads at once -- the USB and APU
 * controller threads raise interrupts whose ISRs queue DPCs, and the title
 * queues its own -- and was an unlocked ring: two inserts could take the same
 * slot and one DPC was lost. A lost USB DPC is a done queue the driver never
 * acknowledges; the controller then completes nothing more and the pad goes
 * dead mid-game, which is what it did.
 *
 * And a DPC already queued is not queued twice: the kernel keeps an Inserted
 * flag in the KDPC (+2) and KeInsertQueueDpc returns FALSE while it is set.
 * Running a driver's DPC twice for one interrupt makes it walk a done list it
 * has already consumed. */
static CRITICAL_SECTION g_dpc_lock;
static INIT_ONCE g_dpc_lock_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK dpc_lock_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_dpc_lock);
    return TRUE;
}

static void dpc_lock(void)
{
    InitOnceExecuteOnce(&g_dpc_lock_once, dpc_lock_init, NULL, NULL);
    EnterCriticalSection(&g_dpc_lock);
}

int xbox_DpcQueue(uint32_t dpc, uint32_t arg1, uint32_t arg2)
{
    LONG tail, next;

    if (!dpc)
        return 0;

    dpc_lock();
    if (BRIDGE_MEM8(dpc + 2)) {                 /* already queued */
        LeaveCriticalSection(&g_dpc_lock);
        return 0;
    }
    tail = g_dpc_tail;
    next = (tail + 1) % XBOX_MAX_PENDING_DPC;
    if (next == g_dpc_head) {
        LeaveCriticalSection(&g_dpc_lock);
        fprintf(stderr, "  [KERNEL] DPC queue full, dropping 0x%08X\n", dpc);
        fflush(stderr);
        return 0;
    }
    g_dpc_queue[tail].dpc  = dpc;
    g_dpc_queue[tail].arg1 = arg1;
    g_dpc_queue[tail].arg2 = arg2;
    BRIDGE_MEM8(dpc + 2) = 1;
    g_dpc_tail = next;
    LeaveCriticalSection(&g_dpc_lock);
    /* With the gate (and DPCs on raise), the timer thread is woken so a DPC
     * that no guest thread picks up at a raise does not wait out its sleep
     * to the next vblank edge, up to 16.7 ms on the paced loop. Without the
     * gate the wake is opt-in (RECOMP_DPC_WAKE=1): kernel_drain_dpcs takes
     * no lock then, so an immediate wake runs the DPC on this thread beside
     * a title thread still at DISPATCH, the interleave the console's one
     * CPU never has (Breakdown's pad died on exactly that race, with the
     * wake and without the gate). The gate is the guarantee, and
     * the games that time a control transfer out set it. The switch stays
     * for the A/B on the paced titles without the gate: XAPI's 50 ms
     * control-transfer timeout counts the edges each done queue waits for
     * before the driver acknowledges it. */
    if (xbox_DpcOnRaise() || xbox_DpcWakeOn())
        xbox_HostTimerWake();
    return 1;
}

int xbox_DpcPending(void)
{
    return g_dpc_head != g_dpc_tail;
}

static void bridge_KeInsertQueueDpc(void)
{
    g_eax = (uint32_t)xbox_DpcQueue(STACK_ARG(0), STACK_ARG(1), STACK_ARG(2));
}

/* Cancel a queued DPC: take it out of the queue if it is still there. */
static void bridge_KeRemoveQueueDpc(void)
{
    uint32_t dpc = STACK_ARG(0);
    LONG i;

    g_eax = 0;
    if (!dpc)
        return;
    dpc_lock();
    if (BRIDGE_MEM8(dpc + 2)) {
        for (i = g_dpc_head; i != g_dpc_tail; i = (i + 1) % XBOX_MAX_PENDING_DPC)
            if (g_dpc_queue[i].dpc == dpc)
                g_dpc_queue[i].dpc = 0;         /* drained as a no-op */
        BRIDGE_MEM8(dpc + 2) = 0;
        g_eax = 1;
    }
    LeaveCriticalSection(&g_dpc_lock);
}

/* Call a connected interrupt service routine.
 *
 * BOOLEAN ServiceRoutine(PKINTERRUPT, PVOID ServiceContext), __stdcall: its
 * `ret 8` takes the dummy return address and both arguments, so g_esp needs no
 * fixup. The caller must already have a guest stack and a TIB, which the timer
 * thread has.
 *
 * Returns what the routine returned -- an ISR that does not recognise the
 * interrupt returns FALSE, and that is worth seeing rather than assuming.
 */
uint32_t xbox_GetConnectedInterrupt(uint32_t vector);   /* defined below */

static int kernel_call_isr(uint32_t vector)
{
    uint32_t kint = xbox_GetConnectedInterrupt(vector);
    uint32_t routine, context;
    recomp_func_t fn;
    int host;

    if (!kint)
        return -1;
    routine = BRIDGE_MEM32(kint + 0);
    context = BRIDGE_MEM32(kint + 4);
    if (!routine)
        return -1;
    fn = recomp_lookup(routine);
    if (!fn) fn = recomp_lookup_manual(routine);
    if (!fn)
        return -1;
    host = xbox_GuestUnwindHostBegin();
    if (!host)
        return 0;                       /* not claimed: a reset is pending */

    g_esp -= 4; BRIDGE_MEM32(g_esp) = context;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = kint;
    g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
    {
        int _irql = xbox_IrqlEnterInterrupt(16);
        if (xbox_ProfOn()) {
            void *prev = xbox_ProfBegin(XBOX_PROF_ISR_VBLANK, routine);
            long long t0 = xbox_ProfNowUs();
            fn();
            xbox_ProfEnd(prev, xbox_ProfNowUs() - t0);
        } else {
            fn();
        }
        xbox_IrqlLeaveInterrupt(_irql);
    }
    xbox_GuestUnwindHostEnd(host);
    return (int)(g_eax & 1u);
}

/* The GPU's vertical blank, delivered rather than merely enabled.
 *
 * The D3D8 library linked into a title installs an ISR for this and then waits
 * on it. Nothing ever raised it, so a title whose frame loop waits for vblank
 * rather than polling stops after its first clear -- which is exactly where
 * Half-Life 2's loader stops, with its videos open, its 23 MB of UI textures
 * loaded, and no second frame.
 *
 * The ISR reads the NV2A's own interrupt status to decide whether the
 * interrupt is its business, so the registers have to say vblank before the
 * routine is called: PCRTC_INTR_0 bit 0 for the vblank itself, and PMC_INTR_0
 * bit 24 to say the PCRTC block is the source. Without those the handler looks,
 * finds nothing, and correctly declines.
 *
 * ponytail: a fixed 60 Hz off the timer tick rather than anything tied to the
 * display mode, and no field or interlace handling. A title that measures
 * refresh rate from this will read 60; a title that needs the real one wants
 * the mode AvSetDisplayMode was given, which is recorded a few files away.
 */
#define XBOX_NV2A_REG_BASE     0xFD000000u
#define NV2A_PMC_INTR_0        0x00000100u
#define NV2A_PMC_INTR_PCRTC    (1u << 24)
#define NV2A_PMC_INTR_EN_0     0x00000140u
#define NV2A_PCRTC_INTR_0      0x00600100u
#define NV2A_PCRTC_INTR_VBLANK (1u << 0)
#define NV2A_PCRTC_INTR_EN_0   0x00600140u
#define NV2A_VECTOR            3u

/* Milliseconds on the performance counter, for the vblank schedule, the
 * kernel timers and the vblank ack wait. GetTickCount64 is not good enough
 * for those under Wine: it reads a tick the wineserver advances in steps of
 * up to ~16 ms, so a schedule run on it fires vblanks 4-33 ms apart while
 * still averaging 60 Hz, and a title that does its streaming work once per
 * vblank misses its deadlines on the long gaps. */
static long long kernel_clock_ms(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;

    if (!freq.QuadPart && !QueryPerformanceFrequency(&freq))
        return (long long)GetTickCount64();
    QueryPerformanceCounter(&now);
    return (long long)(now.QuadPart / freq.QuadPart) * 1000
           + (long long)(now.QuadPart % freq.QuadPart) * 1000 / freq.QuadPart;
}

/* The vblank acknowledgement, done when the guest gives it.
 *
 * PMC_INTR_0 and PCRTC_INTR_0 are write-1-to-clear. An XDK vblank DPC reads
 * PMC_INTR_0 to see what is pending, acks with PCRTC_INTR_0 = 1, and then
 * spins until PMC_INTR_0 shows PCRTC clear. Against plain RAM
 * only the nv2a-ack thread cleared that bit, once per pass. At Sleep(0) that
 * was immediate. At Sleep(1), with the push-buffer executor making each pass
 * take milliseconds, every vblank held the timer thread for the rest of a
 * pass: 35-43% of a core under Proton, 6.5% on macOS.
 *
 * So after the ISR, PCRTC_INTR_0's vblank bit is taken down (the ISR
 * has read it) and PMC's is left up for the DPC. This thread then waits for
 * the DPC's ack write, the bit coming back, and clears both. It blocks on an
 * event between vblanks.
 *
 * It used to give up after 2 ms. The DPC is queued, though, and the timer
 * thread runs it only once the one-CPU gate is free, so whenever a title
 * thread sat at DISPATCH across the vblank the DPC came late, acked into a
 * window nobody watched any more, and spun at DISPATCH until the nv2a-ack
 * pass came round. With a heavy push buffer a pass is hundreds of
 * milliseconds: the D3D vblank DPC then held the timer thread for a quarter
 * of the time, vblanks slowed to 45 Hz and audio streaming starved. So after
 * the first 2 ms of yielding the watch goes on at 1 ms waits, and past a
 * second at 16 ms ones, for as long as PMC_INTR_0's PCRTC bit is up: until
 * the ack comes, the next vblank re-arms it, or the bit goes down some other
 * way (the nv2a-ack backstop, xbox_VblankAckHeld).
 *
 * While the timer thread is between setting the two bits and the ISR's
 * return (tick_busy), PCRTC_INTR_0's bit is the new vblank, not an ack:
 * taking it then would ack the vblank before the ISR saw it. The bits are
 * changed with interlocked operations, since the guest and the nv2a-ack
 * thread write the same words. */
enum { VBL_ACK_FAST_MS = 2, VBL_ACK_LATE_MS = 1000, VBL_ACK_SLOW_STEP_MS = 16 };

int xbox_VblankAckWait(volatile uint32_t *pcrtc_intr, volatile uint32_t *pmc_intr,
                       volatile LONG *tick_busy, HANDLE rearm, long *late_ms)
{
    long long start = kernel_clock_ms(), now = start;

    *late_ms = 0;
    for (;;) {
        DWORD step;

        if (!*tick_busy && (*pcrtc_intr & NV2A_PCRTC_INTR_VBLANK)) {
            InterlockedAnd((volatile LONG *)pcrtc_intr,
                           (LONG)~NV2A_PCRTC_INTR_VBLANK);
            InterlockedAnd((volatile LONG *)pmc_intr,
                           (LONG)~NV2A_PMC_INTR_PCRTC);
            if (now - start <= VBL_ACK_FAST_MS)
                return XBOX_VBL_ACK_ON_TIME;
            *late_ms = (long)(now - start);
            return XBOX_VBL_ACK_LATE;
        }
        if (!*tick_busy && !(*pmc_intr & NV2A_PMC_INTR_PCRTC))
            return XBOX_VBL_ACK_NONE;   /* nobody is waiting on it */
        if (now - start <= VBL_ACK_FAST_MS) {
            SwitchToThread();
            now = kernel_clock_ms();
            continue;
        }
        step = now - start <= VBL_ACK_LATE_MS ? 1 : VBL_ACK_SLOW_STEP_MS;
        if (WaitForSingleObject(rearm, step) == WAIT_OBJECT_0) {
            /* The next vblank: it is that one's ack now. */
            return XBOX_VBL_ACK_REARMED;
        }
        now = kernel_clock_ms();
    }
}

static HANDLE g_vbl_ack_event;
/* Vblanks whose ack never came: the bit was left for the next one. Acks
 * that came after the 2 ms yield, and the latest of them. Reported, and
 * reset, on the 600-vblank line. */
static volatile LONG g_vbl_ack_giveups;
static volatile LONG g_vbl_ack_late, g_vbl_ack_late_max;
/* Vblanks the ISR declined: with the XDK ISR, ones that came while its DPC
 * had the interrupt masked. */
static volatile LONG g_vbl_declined;
/* Set by the timer thread from just before it raises the vblank bits until
 * the ISR has returned and the watch is re-armed. */
static volatile LONG g_vbl_tick_busy;
/* When the vblank-ack thread last saw the PCRTC bit acked or down: the low
 * 32 bits of GetTickCount(), compared by unsigned difference. Not
 * kernel_clock_ms(): xbox_VblankAckHeld reads it on every push-buffer ack
 * pass, and a performance-counter read there was 4-6% of the executor
 * thread. The tick's 16 ms steps are nothing against VBL_ACK_LATE_MS. */
static volatile LONG g_vbl_ack_seen_ms;

static DWORD WINAPI kernel_vblank_ack_thread(LPVOID unused)
{
    int r = XBOX_VBL_ACK_ON_TIME;

    (void)unused;
    xbox_log_thread_role("vblank-ack", 0);
    for (;;) {
        long late_ms;

        if (r != XBOX_VBL_ACK_REARMED)
            WaitForSingleObject(g_vbl_ack_event, INFINITE);
        r = xbox_VblankAckWait(
            &BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_0),
            &BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PMC_INTR_0),
            &g_vbl_tick_busy, g_vbl_ack_event, &late_ms);
        if (r != XBOX_VBL_ACK_REARMED)
            InterlockedExchange(&g_vbl_ack_seen_ms, (LONG)GetTickCount());
        if (r == XBOX_VBL_ACK_LATE) {
            InterlockedIncrement(&g_vbl_ack_late);
            if (late_ms > g_vbl_ack_late_max)
                InterlockedExchange(&g_vbl_ack_late_max, late_ms);
        } else if (r != XBOX_VBL_ACK_ON_TIME) {
            InterlockedIncrement(&g_vbl_ack_giveups);
        }
    }
    return 0;
}

static volatile LONG g_vbl_ack_owned;

/* The nv2a-ack thread's backstop. While the vblank-ack thread runs it owns
 * the two vblank bits, and nv2a-ack leaves them, unless no ack has come for
 * VBL_ACK_LATE_MS with no vblank being raised: then the guest is not acking
 * the XDK way (or its ack was lost), and nv2a-ack clears them each pass as it
 * did before the watch, so a DPC spinning on PMC_INTR_0 is let go. */
int xbox_VblankAckHeld(void)
{
    if (!g_vbl_ack_owned)
        return 0;
    if (g_vbl_tick_busy)
        return 1;
    return (uint32_t)GetTickCount() - (uint32_t)g_vbl_ack_seen_ms
           <= VBL_ACK_LATE_MS;
}

void xbox_VblankArmBits(volatile uint32_t *pcrtc_intr, volatile LONG *tick_busy,
                        int raised)
{
    if (raised)
        InterlockedAnd((volatile LONG *)pcrtc_intr, (LONG)~NV2A_PCRTC_INTR_VBLANK);
    InterlockedExchange(tick_busy, 0);
}

/* Under an INIT_ONCE: on the ungated path a holder-run vblank and the timer
 * thread's can arm the first one together, and each would make an event and
 * a thread. FALSE leaves it to the next vblank to try again. */
static INIT_ONCE g_vbl_ack_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK kernel_vblank_ack_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    HANDLE t;

    (void)o; (void)p; (void)c;
    g_vbl_ack_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_vbl_ack_event)
        return FALSE;
    InterlockedExchange(&g_vbl_ack_seen_ms, (LONG)GetTickCount());
    t = CreateThread(NULL, 0, kernel_vblank_ack_thread, NULL, 0, NULL);
    if (!t) {
        CloseHandle(g_vbl_ack_event);
        g_vbl_ack_event = NULL;
        return FALSE;
    }
    CloseHandle(t);
    InterlockedExchange(&g_vbl_ack_owned, 1);
    return TRUE;
}

/* Arm the ack watch for the next ack. raised: this tick set PCRTC_INTR_0's
 * bit (the ISR ran, or declined), and the bit is taken down with tick_busy.
 * A masked tick set no PCRTC bit, so one that is up is the DPC's ack and is
 * left for the watch: an XDK DPC writes its ack once and then spins on
 * PMC_INTR_0, and wiping that write left it spinning, every guest raise
 * blocked behind it, until the nv2a-ack backstop a second later. */
static void kernel_vblank_arm(int raised)
{
    if (!InitOnceExecuteOnce(&g_vbl_ack_once, kernel_vblank_ack_init, NULL, NULL)) {
        InterlockedExchange(&g_vbl_tick_busy, 0);
        return;
    }
    xbox_VblankArmBits(&BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_0),
                       &g_vbl_tick_busy, raised);
    SetEvent(g_vbl_ack_event);
}


/* RECOMP_VBLANK: unset, empty or 0, no vblanks: 0 is off as it is for
 * RECOMP_FLIP_PACING and RECOMP_DISPATCH_GATE, so an A/B run's
 * RECOMP_VBLANK=0 does not quietly get the 60 Hz schedule a title's other
 * switches ask for. Any other value, the tick v0.14.0 had: a vblank
 * at most every 16 ms on GetTickCount64, checked on the timer thread's
 * 10 ms Sleep (about 50 Hz), raised with no regard for the enable registers
 * and acked by the nv2a-ack thread's passes. RECOMP_VBLANK=paced, or the
 * one-CPU gate on top of any RECOMP_VBLANK, selects the 60 Hz schedule
 * below instead: the absolute schedule on the performance counter, the
 * vblank-ack thread, and PCRTC_INTR_EN_0 and PMC_INTR_EN_0 honoured (the
 * 1 ms timer period both modes run on is xbox_kernel_init's, through
 * xbox_HostTimerResolutionInit). The gate needs it (its DPCs come late,
 * and the tick's acks were lost behind them), and so does the flip hold
 * (RECOMP_FLIP_PACING), which holds flips to this count and would pace at
 * the tick's 50 Hz; a title that sets none of them gets the tick as
 * before. */
int xbox_VblankMode(const char *env, int paced_wanted)
{
    if (!env || !*env || !strcmp(env, "0"))
        return XBOX_VBLANK_OFF;
    if (paced_wanted || !strcmp(env, "paced"))
        return XBOX_VBLANK_PACED;
    return XBOX_VBLANK_TICK;
}

extern int nv2a_pb_exec_flip_pacing(void);

static int kernel_vblank_mode(void)
{
    static volatile LONG mode = -1;

    if (mode < 0)
        InterlockedExchange(&mode, xbox_VblankMode(recomp_env(RENV_VBLANK),
                                                   xbox_DispatchGateOn()
                                                   || nv2a_pb_exec_flip_pacing()));
    return (int)mode;
}

/* The one vblank count, also the field pin's (xbox_PortIn, port 0x80C0).
 * The tick increments it directly, the 60 Hz schedule through
 * kernel_vblank_count; only one of the two ever runs. */
static volatile LONG g_vblank_total;

uint32_t xbox_VblankCount(void)
{
    return (uint32_t)g_vblank_total;
}

/* Written by the timer thread, read by the nv2a-ack thread. The stamp means
 * something only next to the count: a walk that sees a vblank's count must
 * see that vblank's stamp. The timer thread stores it before the count's
 * InterlockedIncrement (a full barrier, so a release), and the reader
 * fences (acquire) between its count read and its stamp read
 * (nv2a_pb_exec_walk_begin). The stamped-vblank count and the latest raise
 * since the last pacing line are for the trace only. */
static uint64_t g_vblank_behind_ns;
static uint32_t g_vblank_behind_n;
static uint64_t g_vblank_late_max_ns;

uint64_t xbox_VblankBehindNs(void)
{
    return __atomic_load_n(&g_vblank_behind_ns, __ATOMIC_RELAXED);
}

void xbox_VblankBehindTake(uint32_t *behind, uint64_t *late_max_ns)
{
    *behind = __atomic_exchange_n(&g_vblank_behind_n, 0, __ATOMIC_RELAXED);
    *late_max_ns = __atomic_exchange_n(&g_vblank_late_max_ns, 0,
                                       __ATOMIC_RELAXED);
}

static void kernel_vblank_behind(uint64_t late_ns)
{
    /* One writer; a reset that races this only loses one window's max. */
    if (late_ns > __atomic_load_n(&g_vblank_late_max_ns, __ATOMIC_RELAXED))
        __atomic_store_n(&g_vblank_late_max_ns, late_ns, __ATOMIC_RELAXED);
    if (late_ns > XBOX_VBLANK_BEHIND_NS) {
        __atomic_store_n(&g_vblank_behind_ns, xbox_HostNowNs(),
                         __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_vblank_behind_n, 1, __ATOMIC_RELAXED);
    }
}

/* RECOMP_DEBUG=vblank_clock=ms: the timer loop as it was before the
 * nanosecond schedule (millisecond grid, Sleep(ms), 10 ms re-poll after a
 * gate-busy drain), kept for A/B runs and bisecting. */
static int kernel_vblank_clock_ms(void)
{
    static int v = -1;

    if (v < 0) {
        const char *c = recomp_env(RENV_VBLANK_CLOCK);
        v = c && strcmp(c, "ms") == 0;
        if (v) {
            fprintf(stderr, "  [NV2A] vblank clock: millisecond schedule"
                            " (vblank_clock=ms)\n");
            fflush(stderr);
        }
    }
    return v;
}

/* The 60 Hz schedule below (either clock); the tick has its own function,
 * kernel_vblank_tick_legacy. The virtual clock (guest_time.h) runs the timer
 * thread's paced loop, so a title on the tick gets its vblanks from the
 * schedule there: the tick is a 60 Hz approximation, and the virtual clock
 * must step once per vblank the title sees. */
static int kernel_vblank_enabled(void)
{
    int m = kernel_vblank_mode();

    return m == XBOX_VBLANK_PACED
           || (m == XBOX_VBLANK_TICK && xbox_GuestTimeVirtual());
}

static void kernel_guest_time_publish(void);

/* Virtual time: one period per emulated vblank, before the interrupt is
 * raised, so the vblank's DPC and every thread it wakes read the new time.
 * KeTickCount is written here and not only by the 1 ms ack loop, which
 * would publish it up to a millisecond later, at a host-timed point. */
static void kernel_guest_time_step(void)
{
    if (!xbox_GuestTimeVirtual())
        return;
    xbox_GuestTimeVblank();
    kernel_guest_time_publish();
}

/* Count one vblank, and once per 600 print the line bench and golden read:
 * should read ~10000 ms. Also the shortest and longest gap between two, by
 * the performance counter rather than the clock the schedule runs on. */
static void kernel_vblank_count(long long now)
{
    static unsigned long long total;
    static long long last_ms;
    static LARGE_INTEGER qf, qlast;
    static double gap_min = 1e9, gap_max;
    LARGE_INTEGER q;

    kernel_guest_time_step();
    InterlockedIncrement(&g_vblank_total);
    xbox_Nv2aKickNudge();   /* a flip held for this count may go */
    if (!qf.QuadPart)
        QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&q);
    if (qlast.QuadPart && qf.QuadPart) {
        double g = (double)(q.QuadPart - qlast.QuadPart) * 1000.0
                   / (double)qf.QuadPart;
        if (g < gap_min) gap_min = g;
        if (g > gap_max) gap_max = g;
    }
    qlast = q;
    if (++total % 600 == 0) {
        fprintf(stderr, "  [NV2A] vblank %llu: last 600 in %lld ms,"
                " gap %.1f-%.1f ms, ack give-ups %ld, late acks %ld"
                " (max %ld ms), declined %ld\n",
                total, last_ms ? now - last_ms : 0, gap_min, gap_max,
                (long)InterlockedExchange(&g_vbl_ack_giveups, 0),
                (long)InterlockedExchange(&g_vbl_ack_late, 0),
                (long)InterlockedExchange(&g_vbl_ack_late_max, 0),
                (long)InterlockedExchange(&g_vbl_declined, 0));
        fflush(stderr);
        xbox_IrqReport();
        if (xbox_ProfOn())
            xbox_ProfReport();
        gap_min = 1e9;
        gap_max = 0;
        last_ms = now;
    } else if (total == 1) {
        last_ms = now;
    }
}

/* The vblank ISR and what follows it, on whichever thread runs it: the
 * timer thread with the gate, or the gate holder at a safe point. */
static void kernel_vblank_deliver(void)
{
    static unsigned n;
    int claimed = kernel_call_isr(NV2A_VECTOR);

    /* Armed for a declined vblank too. The XDK ISR masks PMC_INTR_EN_0
     * and queues its DPC, which unmasks when it is done; until then
     * every vblank finds the mask down and is declined, but its status
     * bit stays latched in PMC_INTR_0, as on hardware. The DPC, run late
     * behind the one-CPU gate, then sees it, acks it and spins on it --
     * and with the watch armed only on a claim, nothing cleared it
     * until the nv2a-ack pass, hundreds of milliseconds under a heavy
     * push buffer. */
    if (claimed >= 0)
        kernel_vblank_arm(1);
    else
        InterlockedExchange(&g_vbl_tick_busy, 0);
    if (claimed == 0)
        InterlockedIncrement(&g_vbl_declined);
    if (n++ < 3) {
        fprintf(stderr, "  [NV2A] vblank -> ISR %s\n",
                claimed < 0 ? "not callable" :
                claimed ? "claimed it" : "declined it");
        fflush(stderr);
    }
}

/* The holder's run of a posted vblank: kernel_hal.c has put it on a worker
 * stack at the device IRQL. */
static void kernel_vblank_on_holder(void)
{
    kernel_vblank_deliver();
}

/* The NV2A asserts its interrupt line only while PMC_INTR_EN_0 is on. The
 * XDK ISR clears it before it queues its DPC and the DPC sets it again
 * last, so a vblank inside that window latches PMC_INTR_0's bit and calls
 * no ISR. It used to be posted regardless. A vblank posted to a gate holder
 * keeps tick_busy up until the holder's next safe point, and while it is up
 * the DPC's ack is not taken. When the holder is itself running the D3D
 * DPC (drained at a guest raise or lower, kernel_hal.c dpc_run_here) that
 * DPC spins on PMC_INTR_0 with no safe point in the loop: the ISR never
 * runs, tick_busy never drops, and the ack never comes. A title hung so
 * within minutes of boot. */
int xbox_VblankRaiseBits(volatile uint32_t *pcrtc_intr, volatile uint32_t *pmc_intr,
                         volatile uint32_t *pmc_intr_en, volatile LONG *tick_busy)
{
    /* Interlocked read: the enable is the holder's ISR and DPC writing. */
    if (!InterlockedCompareExchange((volatile LONG *)pmc_intr_en, 0, 0)) {
        InterlockedOr((volatile LONG *)pmc_intr, (LONG)NV2A_PMC_INTR_PCRTC);
        return 0;
    }
    InterlockedExchange(tick_busy, 1);
    InterlockedOr((volatile LONG *)pcrtc_intr, (LONG)NV2A_PCRTC_INTR_VBLANK);
    InterlockedOr((volatile LONG *)pmc_intr, (LONG)NV2A_PMC_INTR_PCRTC);
    return 1;
}

/* Raise one vblank: the PCRTC and PMC bits, then the ISR, then the ack
 * watch. */
static void kernel_vblank_raise(void)
{
    if (!xbox_GetConnectedInterrupt(NV2A_VECTOR))
        return;
    xbox_IrqSetHandler(XBOX_IRQ_VBLANK, kernel_vblank_on_holder);

    /* PCRTC_INTR_EN_0: D3D enables the vblank interrupt once it has
     * connected its ISR. Until then the hardware raises nothing. */
    if (!(BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_EN_0)
          & NV2A_PCRTC_INTR_VBLANK)) {
        static int said;
        if (!said++)
            fprintf(stderr, "  [NV2A] vblank held: PCRTC_INTR_EN_0 off\n");
        return;
    }

    if (!xbox_VblankRaiseBits(
            &BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_0),
            &BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PMC_INTR_0),
            &BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PMC_INTR_EN_0),
            &g_vbl_tick_busy)) {
        /* Masked: what a declined delivery leaves, without the ISR, which
         * would decline it, and without touching PCRTC_INTR_0, which this
         * tick did not set. */
        kernel_vblank_arm(0);
        InterlockedIncrement(&g_vbl_declined);
        return;
    }

    /* Under the one-CPU gate when it is free; never waits for it (this is
     * the frame clock). Held, the ISR is posted to the holder and runs at
     * its next safe point: tick_busy stays up until then, since until the
     * ISR has run PCRTC_INTR_0's bit is this vblank, not an ack. A later
     * tick while it is pending only advances the counter, as a latched
     * line coalesces. */
    switch (xbox_IrqSafePointsOn() ? xbox_IrqPost(XBOX_IRQ_VBLANK)
                                   : XBOX_IRQ_UNGATED) {
    case XBOX_IRQ_GATED:
        kernel_vblank_deliver();
        xbox_DispatchGateLeave();
        break;
    case XBOX_IRQ_UNGATED: {
        /* irq_safe_points=0 (today's model: beside a holder, if any), or
         * irq_safe_force past irq_safe_ms. */
        int gated = xbox_DispatchGateTryEnter();
        if (!gated)
            xbox_IrqNoteUngated(XBOX_IRQ_VBLANK);
        kernel_vblank_deliver();
        if (gated)
            xbox_DispatchGateLeave();
        break;
    }
    default:
        break;                          /* the holder runs it */
    }
}

/* PGRAPH's notify interrupt (RECOMP_DEBUG=run_ahead; nv2a_gr_notify.h).
 *
 * The walker latches the trap and the status bits and stalls; the ISR
 * needs a guest stack and a TIB, which the timer thread has, so the walker
 * wakes it and its pass delivers on vector 3, the line the vblank shares.
 * The XDK ISR claims any interrupt while PMC_INTR_EN_0 is on and its DPC
 * services every PMC_INTR_0 source it finds, the vblank's DPC included.
 * Delivered again each pass (1 ms) while the notify stays pending and the
 * enable is back on: a DPC that ran before the bits went up, or an ISR
 * that declined, leaves it to the next. */
int xbox_Nv2aGrPending(void);          /* xbox_memory_layout.c */
int xbox_Nv2aGrServicedPoll(void);
int xbox_Nv2aGrDeliverable(void);
static volatile LONG g_gr_delivered, g_gr_claimed;

void xbox_Nv2aGrRequest(void)
{
    xbox_HostTimerWake();
}

static void kernel_gr_deliver(void)
{
    InterlockedIncrement(&g_gr_delivered);
    if (kernel_call_isr(NV2A_VECTOR) > 0)
        InterlockedIncrement(&g_gr_claimed);
}

static void kernel_gr_on_holder(void)
{
    kernel_gr_deliver();
}

/* 1 while a notify is pending, so the pass comes back within 1 ms. */
static int kernel_gr_tick(void)
{
    if (!xbox_Nv2aGrPending() || xbox_Nv2aGrServicedPoll())
        return 0;
    if (!xbox_GetConnectedInterrupt(NV2A_VECTOR))
        return 1;
    /* Masked, or being taken down: the ISR and DPC in flight see the
     * latched bit. */
    if (!xbox_Nv2aGrDeliverable())
        return 1;
    xbox_IrqSetHandler(XBOX_IRQ_NV2A_GR, kernel_gr_on_holder);
    switch (xbox_IrqSafePointsOn() ? xbox_IrqPost(XBOX_IRQ_NV2A_GR)
                                   : XBOX_IRQ_UNGATED) {
    case XBOX_IRQ_GATED:
        kernel_gr_deliver();
        xbox_DispatchGateLeave();
        break;
    case XBOX_IRQ_UNGATED: {
        int gated = xbox_DispatchGateTryEnter();
        if (!gated)
            xbox_IrqNoteUngated(XBOX_IRQ_NV2A_GR);
        kernel_gr_deliver();
        if (gated)
            xbox_DispatchGateLeave();
        break;
    }
    default:
        break;                          /* the holder runs it */
    }
    return 1;
}

/* The [PACING] run-ahead line's delivery half. */
void xbox_Nv2aGrDeliveryStats(long *delivered, long *claimed)
{
    *delivered = InterlockedExchange(&g_gr_delivered, 0);
    *claimed = InterlockedExchange(&g_gr_claimed, 0);
}

/* Vblank N is due at t0 + N * 1000 / 60 ms: an absolute schedule, so the
 * rate is 60 Hz however coarse the caller's tick. It used to be "now + 16"
 * checked on a 10 ms tick, which fired every 20 ms -- 50 Hz -- and the movie's
 * frame limiter counts these. A host that falls more than 100 ms behind
 * (a debugger stop, a stalled timer thread) restarts the schedule instead of
 * firing a burst.
 *
 * Returns the milliseconds until the next one is due (10 when disabled), so
 * the timer thread can sleep exactly that long. The vblank_clock=ms loop
 * only; the default loop runs kernel_vblank_tick_ns. */
static long kernel_vblank_tick(void)
{
    static long long t0;
    static unsigned long long count;
    long long now, due;
    long wait;

    if (!kernel_vblank_enabled() && !xbox_GuestTimeVirtual())
        return 10;

    now = kernel_clock_ms();
    if (!t0)
        t0 = now;
    due = t0 + (long long)(count * 1000ull / 60ull);
    if (now < due)
        return (long)(due - now);
    kernel_vblank_behind((uint64_t)(now - due) * 1000000ull);
    if (now - due > 100) {
        t0 = now;
        count = 0;
        if (xbox_ProfOn())
            xbox_ProfCount(XBOX_PROF_SCHED_RESTART, now - due);
        if (xbox_PacingTraceOn())
            fprintf(stderr, "[PACING] vblank schedule restarted %lld ms behind"
                    " (SCHED_RESTART)\n", now - due);
    }
    count++;
    wait = (long)(t0 + (long long)(count * 1000ull / 60ull) - now);
    if (wait < 1)
        wait = 1;
    if (!kernel_vblank_enabled()) {
        kernel_guest_time_step();    /* the clock runs, no interrupt */
        return wait;
    }
    kernel_vblank_count(now);
    xbox_PacingVblank(xbox_HostNowNs());
    kernel_vblank_raise();
    return wait;
}

/* The same schedule on the nanosecond grid (kernel_pacing.c). Whole
 * milliseconds put each vblank up to a millisecond off its edge, and the
 * title counts vblanks from the top of each frame, so that error went
 * straight into the flip interval (3D flips p5 26 / p95 41 ms around 33.3 on
 * Metal). Returns 1 when it raised one; *next_due_ns is the next edge, 0
 * when vblanks are off. */
static int kernel_vblank_tick_ns(uint64_t now_ns, uint64_t *next_due_ns)
{
    static XboxVblankSchedule sched;
    uint64_t late;

    *next_due_ns = 0;
    if (!kernel_vblank_enabled() && !xbox_GuestTimeVirtual())
        return 0;
    if (!xbox_VblankSchedule(&sched, now_ns, next_due_ns, &late))
        return 0;
    if (!kernel_vblank_enabled()) {
        /* RECOMP_VBLANK off: the virtual clock still steps on the grid. */
        kernel_guest_time_step();
        return 0;
    }
    if (late && xbox_ProfOn())
        xbox_ProfCount(XBOX_PROF_SCHED_RESTART, (long long)(late / 1000000u));
    /* One line per restart: a debugger stop, a stalled host, an iOS app
     * back from the background (host_lifecycle.h) shows one, never a
     * burst of vblanks. */
    if (late && xbox_PacingTraceOn())
        fprintf(stderr, "[PACING] vblank schedule restarted %llu ms behind"
                " (SCHED_RESTART)\n", (unsigned long long)(late / 1000000u));
    kernel_vblank_behind(late ? late
                              : now_ns - xbox_VblankScheduleLastDue(&sched));
    kernel_vblank_count(kernel_clock_ms());
    xbox_PacingVblank(now_ns);
    kernel_vblank_raise();
    return 1;
}

/* RECOMP_VBLANK without the 60 Hz schedule: v0.14.0's tick, unchanged. On
 * the timer thread's plain 10 ms loop, so about every 20 ms. */
static void kernel_vblank_tick_legacy(void)
{
    static long long next_ms, last_ms;
    long long now;

    if (kernel_vblank_mode() != XBOX_VBLANK_TICK)
        return;

    now = (long long)GetTickCount64();
    if (now < next_ms)
        return;
    next_ms = now + 16;                       /* ~60 Hz */
    /* The rate it really runs at (the 10 ms Sleep makes it nearer 50 Hz),
     * in the same words as the 60 Hz schedule's line. Only a log line. */
    if (!last_ms)
        last_ms = now;              /* so the first line spans 599 vblanks */
    if (InterlockedIncrement(&g_vblank_total) % 600 == 0) {
        fprintf(stderr, "  [NV2A] vblank %ld (tick): last 600 in %lld ms\n",
                (long)g_vblank_total, now - last_ms);
        fflush(stderr);
        last_ms = now;
    }

    if (!xbox_GetConnectedInterrupt(NV2A_VECTOR))
        return;

    BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PCRTC_INTR_0) |= NV2A_PCRTC_INTR_VBLANK;
    BRIDGE_MEM32(XBOX_NV2A_REG_BASE + NV2A_PMC_INTR_0)   |= NV2A_PMC_INTR_PCRTC;

    {
        static unsigned n;
        int claimed = kernel_call_isr(NV2A_VECTOR);
        if (n++ < 3)
            fprintf(stderr, "  [NV2A] vblank -> ISR %s\n",
                    claimed < 0 ? "not callable" :
                    claimed ? "claimed it" : "declined it");
        fflush(stderr);
    }
}

/* Take the next DPC off the queue, 0 when it is empty. The Inserted byte is
 * cleared before the routine runs, as the kernel does: the routine may queue
 * itself again. */
static int dpc_pop(PendingDpc *d)
{
    dpc_lock();
    if (g_dpc_head == g_dpc_tail) {
        LeaveCriticalSection(&g_dpc_lock);
        return 0;
    }
    if (xbox_ProfOn())
        xbox_ProfCount(XBOX_PROF_DPCQ_DEPTH,
                       (g_dpc_tail - g_dpc_head + XBOX_MAX_PENDING_DPC)
                       % XBOX_MAX_PENDING_DPC);
    *d = g_dpc_queue[g_dpc_head];
    g_dpc_head = (g_dpc_head + 1) % XBOX_MAX_PENDING_DPC;
    if (d->dpc)
        BRIDGE_MEM8(d->dpc + 2) = 0;
    LeaveCriticalSection(&g_dpc_lock);
    return 1;
}

/* Run whatever is queued. Called from the timer thread, which has the guest
 * stack and TIB that a deferred routine needs. Returns 1 when it stopped on
 * a busy gate with DPCs still queued; *ran counts the DPCs it ran. */
static int kernel_drain_dpcs(int *ran)
{
    *ran = 0;
    for (;;) {
        PendingDpc d;
        /* A DPC runs only while the one-CPU gate is free (no thread at
         * DISPATCH_LEVEL, no ISR or KeSynchronizeExecution routine), and
         * never waits for it: this thread is also the vblank and timer
         * source, which a guest parked at DISPATCH must not stop. What is
         * queued stays queued for the next tick, as DPCs wait on hardware
         * until the processor drops below DISPATCH. */
        if (!xbox_DispatchGateTryEnter()) {
            if (xbox_ProfOn())
                xbox_ProfCount(XBOX_PROF_DRAIN_BUSY, 1);
            /* An unlocked look: a DPC queued just after is picked up by the
             * next pass anyway. */
            return g_dpc_head != g_dpc_tail;
        }
        if (!dpc_pop(&d)) {
            xbox_DispatchGateLeave();
            return 0;
        }
        if (d.dpc && kernel_run_dpc(d.dpc, d.arg1, d.arg2, XBOX_PROF_DPC_QUEUE))
            (*ran)++;
        xbox_DispatchGateLeave();
    }
}

/* The timer thread's drain, for tests/irq_progress: the timer thread itself
 * cannot start without a title's TLS image for its TIB. */
int xbox_DpcDrainTimer(int *ran)
{
    return kernel_drain_dpcs(ran);
}

/* The queue, run on a guest thread that owns "the processor at DISPATCH":
 * its raise, before its critical region, and its release point
 * (kernel_hal.c, dpc_run_here). The caller holds the gate and is at or
 * below DISPATCH; kernel_run_dpc raises for the routine where it is not
 * there already. The routine runs on this thread's own guest stack, as the
 * kernel runs a DPC on the interrupted thread's. */
int xbox_DpcDrainHere(void)
{
    int ran = 0;
    PendingDpc d;

    while (dpc_pop(&d))
        if (d.dpc && kernel_run_dpc(d.dpc, d.arg1, d.arg2, XBOX_PROF_DPC_QUEUE))
            ran++;
    return ran;
}

/* ── KeInitializeDpc (ordinal 107) ────────────────────────
 * VOID KeInitializeDpc(PKDPC Dpc, PKDEFERRED_ROUTINE DeferredRoutine,
 *                       PVOID DeferredContext)
 *
 * Initializes a DPC object. The Xbox KDPC structure is 32 bytes.
 * We zero it and set the routine and context pointers.
 */
static void bridge_KeInitializeDpc(void)
{
    uint32_t dpc_va = STACK_ARG(0);
    uint32_t routine = STACK_ARG(1);
    uint32_t context = STACK_ARG(2);

    /* XBOX_TO_NATIVE maps a guest 0 to NULL, so an unchecked object pointer
     * makes this memset write through NULL inside the bridge. The export
     * returns void, so refusing is doing nothing -- which is what the real
     * kernel does with an object it cannot write. */
    if (!bridge_buf_ok(dpc_va, 32, "KeInitializeDpc")) {
        g_eax = 0;
        return;
    }

    /* Zero the structure (32 bytes) */
    memset(XBOX_TO_NATIVE(dpc_va), 0, 32);

    /* Set Type (0x13 = DpcObject) and fields */
    BRIDGE_MEM16(dpc_va + 0) = 0x13;   /* Type */
    BRIDGE_MEM32(dpc_va + 12) = routine; /* DeferredRoutine */
    BRIDGE_MEM32(dpc_va + 16) = context; /* DeferredContext */
    g_eax = 0;
}

/* ── NV2A interrupt plumbing (ordinals 44, 98, 109) ───────
 *
 * The D3D8 library linked into a title installs an ISR for the GPU's vblank /
 * command-completion interrupt. There is no NV2A here and nothing ever raises
 * that interrupt, so these exist to let initialisation complete rather than to
 * deliver anything.
 *
 * KeConnectInterrupt reports success: reporting failure sends Halo's
 * rasterizer down an error path during preinitialize, and the goal is to get
 * past setup, not to pretend the hardware is broken.
 *
 * ponytail: no interrupt is ever delivered. Code that *waits* on the ISR
 * rather than polling will hang here, and the fix for that is to bridge the
 * D3D8 entry point that owns the wait, not to synthesise NV2A interrupts.
 */

/* ULONG HalGetInterruptVector(ULONG BusInterruptLevel, PKIRQL Irql) */
static void bridge_HalGetInterruptVector(void)
{
    uint32_t level   = STACK_ARG(0);
    uint32_t irql_va = STACK_ARG(1);

    if (irql_va) {
        /* IRQL is conventionally the vector for device interrupts. */
        BRIDGE_MEM8(irql_va) = (uint8_t)level;
    }
    g_eax = level;
}

/* VOID KeInitializeInterrupt(PKINTERRUPT, ServiceRoutine, ServiceContext,
 *                            Vector, Irql, InterruptMode, ShareVector) */
static void bridge_KeInitializeInterrupt(void)
{
    uint32_t interrupt_va = STACK_ARG(0);
    uint32_t routine      = STACK_ARG(1);
    uint32_t context      = STACK_ARG(2);
    uint32_t vector       = STACK_ARG(3);

    if (!bridge_buf_ok(interrupt_va, 44, "KeInitializeInterrupt")) {
        g_eax = 0;
        return;
    }

    /* Xbox KINTERRUPT is 44 bytes. */
    memset(XBOX_TO_NATIVE(interrupt_va), 0, 44);
    BRIDGE_MEM32(interrupt_va + 0)  = routine;
    BRIDGE_MEM32(interrupt_va + 4)  = context;
    BRIDGE_MEM32(interrupt_va + 8)  = vector;
    g_eax = 0;
}

/* The interrupt objects a title has connected, by vector.
 *
 * KeInitializeInterrupt already writes the service routine, its context and
 * the vector into the guest KINTERRUPT; connecting is what says the title is
 * ready to be called on it. Recording that is what lets a device model raise
 * an interrupt at all -- without it the routine is written down in guest
 * memory and nothing on this side knows it is there.
 *
 * A small fixed table rather than a list: an Xbox has 26 interrupt vectors and
 * a title connects a handful, so the whole thing is smaller than the comment.
 */
#define XBOX_MAX_VECTORS 32
static uint32_t g_connected_isr[XBOX_MAX_VECTORS];   /* KINTERRUPT guest VA */

/* BOOLEAN KeConnectInterrupt(PKINTERRUPT Interrupt) */
static void bridge_KeConnectInterrupt(void)
{
    uint32_t interrupt_va = STACK_ARG(0);

    if (interrupt_va) {
        uint32_t vector = BRIDGE_MEM32(interrupt_va + 8);
        if (vector < XBOX_MAX_VECTORS) {
            g_connected_isr[vector] = interrupt_va;
            fprintf(stderr, "  [KERNEL] KeConnectInterrupt: vector %u -> "
                            "routine 0x%08X context 0x%08X\n",
                    vector, BRIDGE_MEM32(interrupt_va + 0),
                    BRIDGE_MEM32(interrupt_va + 4));
            fflush(stderr);
        }
    }
    g_eax = 1;  /* connected -- see the note above */
}

/* The KINTERRUPT a title connected on this vector, or 0. Device models use it
 * to find the routine to call; the routine and its context are at +0 and +4. */
uint32_t xbox_GetConnectedInterrupt(uint32_t vector)
{
    return (vector < XBOX_MAX_VECTORS) ? g_connected_isr[vector] : 0;
}

/* ── MmClaimGpuInstanceMemory (ordinal 168) ───────────────
 * PVOID MmClaimGpuInstanceMemory(SIZE_T NumberOfBytes, SIZE_T *Padding)
 *
 * Reserves the GPU instance memory the NV2A keeps its object context in. On
 * hardware it sits at the very top of physical RAM, so the returned address is
 * the end of the contiguous window minus the request. D3D8 stores this and
 * indexes off it, so returning 0 (the unbridged default) had it building
 * pointers from a null base.
 *
 * MAXULONG_PTR means "claim everything left"; the console answers with the
 * default instance size rather than the whole of RAM.
 */
static void bridge_MmClaimGpuInstanceMemory(void)
{
    uint32_t bytes      = STACK_ARG(0);
    uint32_t padding_va = STACK_ARG(1);

    if (bytes == 0xFFFFFFFFu) {
        bytes = XBOX_GPU_INSTANCE_DEFAULT;
    }
    if (padding_va) {
        BRIDGE_MEM32(padding_va) = 0;
    }
    g_eax = XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE - bytes;
}

/* VOID HalRegisterShutdownNotification(PHAL_SHUTDOWN_REGISTRATION, BOOLEAN)
 * Records a callback for console shutdown. Nothing here ever shuts down that
 * way, so registration is accepted and dropped. */
static void bridge_HalRegisterShutdownNotification(void)
{
    g_eax = 0;
}

/* ── Kernel timers (ordinals 113, 149, 150, 97) ───────────
 *
 * Timers are waitable: KeInitializeTimerEx backs every guest KTIMER with a
 * Win32 event in the shadow table (manual reset for notification timers, auto
 * reset for synchronization timers), so a KeWaitForSingleObject on a timer
 * sleeps on a real object. KeSetTimer/KeSetTimerEx arm the polling table below
 * whose thread fires DPCs and signals that event; KeCancelTimer clears both. */

/* ── KeInitializeTimerEx (ordinal 113) ────────────────────
 * VOID KeInitializeTimerEx(PKTIMER Timer, TIMER_TYPE Type)
 */
static void bridge_KeInitializeTimerEx(void)
{
    uint32_t timer_va = STACK_ARG(0);
    uint32_t type     = STACK_ARG(1);
    HANDLE   ev;

    if (!timer_va) {
        g_eax = 0;
        return;
    }

    memset(XBOX_TO_NATIVE(timer_va), 0, 40);

    /* Dispatcher header. 0x08 = notification timer, 0x09 = synchronization. */
    BRIDGE_MEM8(timer_va + 0)  = (uint8_t)(0x08 + (type & 1));
    BRIDGE_MEM8(timer_va + 2)  = 40;      /* Size */
    BRIDGE_MEM8(timer_va + 3)  = 0;       /* Inserted */
    BRIDGE_MEM32(timer_va + 4) = 0;       /* SignalState */
    BRIDGE_MEM32(timer_va + 8) = 0;       /* WaitListHead */
    BRIDGE_MEM32(timer_va + 12) = 0;

    ev = CreateEventW(NULL, (type == 0) ? TRUE : FALSE, FALSE, NULL);
    if (!ev) {
        fprintf(stderr, "  [KERNEL] KeInitializeTimerEx: CreateEventW failed "
                        "(error %u)\n", GetLastError());
        g_eax = 0;
        return;
    }
    ke_shadow_insert(timer_va, ev);
    g_eax = 0;
}

/* -- KeSetTimer / KeSetTimerEx (ordinal 149/150) ----------
 * BOOLEAN KeSetTimer(PKTIMER Timer, LARGE_INTEGER DueTime, PKDPC Dpc)
 * BOOLEAN KeSetTimerEx(PKTIMER Timer, LARGE_INTEGER DueTime, LONG Period,
 *                      PKDPC Dpc)
 *
 * These used to return FALSE and do nothing, on the grounds that timers were
 * not needed for basic execution. They are needed for more than that: a driver
 * that polls its hardware does it from a timer DPC, and one that never fires
 * is a state machine that never advances. Half-Life 2's USB stack sets one up
 * during XInitDevices and enumerates from it.
 *
 * A due time is in 100 ns units, negative for relative and positive for an
 * absolute time since 1601. Only the relative form is honoured here; an
 * absolute due time is treated as immediate, which is wrong in principle and
 * has not come up in practice.
 *
 * ponytail: one thread, a fixed table, and a 10 ms tick, so a due time is late
 * by up to a tick and a periodic timer drifts. Nothing here is scheduling
 * audio off a timer. A title that needs better wants the host's timer queue,
 * not a smaller sleep.
 */
#define XBOX_MAX_TIMERS 32
typedef struct {
    uint32_t timer_va;      /* the guest KTIMER, 0 for a free slot */
    uint32_t dpc_va;
    long long due_ms;       /* host tick when it fires */
    long      period_ms;    /* 0 for one-shot */
} XboxTimer;
static XboxTimer g_timers[XBOX_MAX_TIMERS];
static CRITICAL_SECTION g_timer_lock;
static int g_timer_started;

/* Whether the timer thread runs the paced loop below (kernel_timer_loop_ns):
 * only for what needs it, the 60 Hz vblank (RECOMP_VBLANK=paced) and the
 * one-CPU gate (RECOMP_DISPATCH_GATE), whose DPCs wait on a busy gate.
 * Otherwise it is the plain 10 ms tick on GetTickCount64 it always was, with
 * RECOMP_VBLANK's tick on it, so a title that asks for neither is scheduled
 * as before. */
static int kernel_timer_paced(void)
{
    static int paced = -1;

    if (paced < 0)
        paced = kernel_vblank_mode() == XBOX_VBLANK_PACED
                || xbox_DispatchGateOn()
                || xbox_GuestTimeVirtual();   /* steps on the 60 Hz grid */
    return paced;
}

/* The clock the kernel timers' due times are kept on, the same one the loop
 * that fires them reads. With the virtual clock a timer comes due in the
 * timer thread's pass that steps the clock past it, whatever the host's
 * speed. */
static long long kernel_timer_clock_ms(void)
{
    if (xbox_GuestTimeVirtual())
        return (long long)xbox_GuestTimeMs();
    return kernel_timer_paced() ? kernel_clock_ms()
                                : (long long)GetTickCount64();
}

/* Fire every kernel timer due at now_ms. Returns how many fired;
 * *next_due_ms is the earliest still armed, -1 when none. */
static int kernel_fire_timers(long long now, long long *next_due_ms)
{
    int i, fired = 0;

    *next_due_ms = -1;
    for (i = 0; i < XBOX_MAX_TIMERS; i++) {
        uint32_t dpc, fired_va;

        EnterCriticalSection(&g_timer_lock);
        if (!g_timers[i].timer_va || now < g_timers[i].due_ms) {
            if (g_timers[i].timer_va
                && (*next_due_ms < 0 || g_timers[i].due_ms < *next_due_ms))
                *next_due_ms = g_timers[i].due_ms;
            LeaveCriticalSection(&g_timer_lock);
            continue;
        }
        fired_va = g_timers[i].timer_va;
        dpc = g_timers[i].dpc_va;
        if (g_timers[i].period_ms > 0) {
            g_timers[i].due_ms = now + g_timers[i].period_ms;
            if (*next_due_ms < 0 || g_timers[i].due_ms < *next_due_ms)
                *next_due_ms = g_timers[i].due_ms;
        } else {
            g_timers[i].timer_va = 0;      /* one-shot, done */
        }
        LeaveCriticalSection(&g_timer_lock);
        fired++;

        /* Outside the lock: the routine can set or cancel timers. */
        if (dpc)
            kernel_run_dpc(dpc, 0, 0, XBOX_PROF_DPC_TIMER);

        /* Wake anyone parked on the timer's shadow event; a timer with no
         * DPC is just a kernel sleep. */
        {
            HANDLE ev = ke_shadow_lookup(fired_va);
            if (ev) {
                SetEvent(ev);
                BRIDGE_MEM32(fired_va + 4) = 1;   /* SignalState */
            }
        }
    }
    return fired;
}

/* The loop before the nanosecond schedule (vblank_clock=ms), unchanged. */
static void kernel_timer_loop_ms(void)
{
    long wait = 10;

    for (;;) {
        long long now, next_due;
        int ran;
#if defined(__ANDROID__)
        /* Android does not freeze an app that leaves the screen, as iOS
         * does: the vblanks stop here while it is away (host_lifecycle.h),
         * and the schedule restarts once on return (the 100 ms rule). */
        xbox_HostGate();
#endif

        /* Until the next vblank, at most the 10 ms timer tick. */
        if (xbox_ProfOn()) {
            long long t0 = xbox_ProfNowUs();
            Sleep((DWORD)(wait < 1 ? 1 : wait));
            xbox_ProfCount(XBOX_PROF_SLEEP_OVER, xbox_ProfNowUs() - t0
                           - (long long)(wait < 1 ? 1 : wait) * 1000);
            xbox_ProfCount(XBOX_PROF_N_LOOPS, 1);
        } else {
            Sleep((DWORD)(wait < 1 ? 1 : wait));
        }
        wait = kernel_vblank_tick();  /* the GPU's frame clock */
        if (wait > 10)
            wait = 10;
        if (kernel_gr_tick())
            wait = 1;
        kernel_drain_dpcs(&ran);   /* deferred work, before due timers */
        now = kernel_timer_clock_ms();
        kernel_fire_timers(now, &next_due);
        xbox_SpinWake();
    }
}

/* The timer thread's loop: sleep to the earliest of the next vblank edge,
 * the next kernel timer and a 10 ms cap, on the nanosecond clock, then
 * raise what is due, drain DPCs and fire timers.
 *
 * A drain that finds the one-CPU gate busy leaves its DPCs queued (it never
 * waits for the gate: this thread is the frame clock, and a guest parked at
 * DISPATCH must not stop it). It used to find them again only at the next
 * vblank or the 10 ms tick, and the title's vblank callback, which runs in
 * such a DPC, came up to 10 ms late -- the flip landed late with it. Now the
 * next pass comes within 1 ms while DPCs wait on the gate. */
static void kernel_timer_loop_ns(void)
{
    const uint64_t ms = 1000000u;
    uint64_t wait = 10 * ms;

    xbox_HostTimerThreadInit();
    for (;;) {
        uint64_t now, vbl_next, target;
        long long now_ms, timer_due;
        int raised, ran, busy, fired, gr;
#if defined(__ANDROID__)
        /* Android does not freeze an app that leaves the screen, as iOS
         * does: the vblanks stop here while it is away (host_lifecycle.h),
         * and the schedule restarts once on return (the 100 ms rule). */
        xbox_HostGate();
#endif

        /* Wakeable: KeInsertQueueDpc ends it, so a DPC that no guest thread
         * drains at a raise runs now rather than at the next edge. */
        if (xbox_ProfOn()) {
            long long t0 = xbox_ProfNowUs();
            xbox_HostTimerSleepNs(wait);
            xbox_ProfCount(XBOX_PROF_SLEEP_OVER, xbox_ProfNowUs() - t0
                           - (long long)(wait / 1000u));
            xbox_ProfCount(XBOX_PROF_N_LOOPS, 1);
        } else {
            xbox_HostTimerSleepNs(wait);
        }
        raised = kernel_vblank_tick_ns(xbox_HostNowNs(), &vbl_next);
        gr = kernel_gr_tick();             /* before the drain runs its DPC */
        busy = kernel_drain_dpcs(&ran);   /* deferred work, before due timers */
        now_ms = kernel_timer_clock_ms();
        fired = kernel_fire_timers(now_ms, &timer_due);
        /* A declined or not-callable vblank ran no DPC, but its PCRTC bits
         * changed all the same. */
        if (raised || ran || fired)
            xbox_SpinWake();

        now = xbox_HostNowNs();
        target = now + 10 * ms;
        if (vbl_next) {
            /* Behind the grid (a late pass): catch up one vblank per
             * millisecond, as the millisecond loop did, not in a burst. */
            uint64_t v = vbl_next > now ? vbl_next : now + ms;
            if (v < target)
                target = v;
        }
        if (timer_due >= 0) {
            uint64_t t = now + (timer_due > now_ms
                                ? (uint64_t)(timer_due - now_ms) * ms : 0);
            if (t < target)
                target = t;
        }
        if ((busy || gr) && now + ms < target)
            target = now + ms;
        wait = target > now ? target - now : 0;
    }
}

/* The deterministic mode's loop (xbox_GuestDetOn): no host schedule. A pass
 * runs only when the guest ring grants one, which it does when every guest
 * thread is idle in a virtual wait (kernel_guest_det.c), so each vblank and
 * each virtual millisecond lands at the same point of guest progress on
 * every run. One pass is one vblank: the time step, its interrupt, then
 * the DPCs and timers it made due. */
static int kernel_timer_thread_setup(void);

static void kernel_timer_loop_det(void)
{
    int ready = 0;

    for (;;) {
        long long timer_due;
        int ran;

        xbox_GuestDetDeviceWait(XBOX_DET_DEV_TIMER);
        /* The stack slice and the TIB come from the first grant, when the
         * guest threads are all idle: taken at thread start they raced the
         * main thread's first heap allocations, and the TIB's place in the
         * heap moved every later allocation between runs. */
        if (!ready) {
            if (!kernel_timer_thread_setup()) {
                xbox_GuestDetDeviceRemove(XBOX_DET_DEV_TIMER);
                return;
            }
            ready = 1;
        }
        if (kernel_vblank_enabled()) {
            kernel_vblank_count(kernel_clock_ms());
            kernel_vblank_raise();
        } else {
            kernel_guest_time_step();
        }
        kernel_gr_tick();
        kernel_drain_dpcs(&ran);
        kernel_fire_timers(kernel_timer_clock_ms(), &timer_due);
        kernel_drain_dpcs(&ran);
        xbox_SpinWake();
        xbox_GuestDetDeviceDone(XBOX_DET_DEV_TIMER, 1);
    }
}

/* The thread's guest stack and TIB. 0 when either is missing. */
static int kernel_timer_thread_setup(void)
{
    int slot = xbox_worker_stack_alloc();

    if (slot < 0) {
        fprintf(stderr, "  [KERNEL] timer thread has no worker stack; "
                        "timer DPCs will not run\n");
        fflush(stderr);
        return 0;
    }
    g_esp = XBOX_WORKER_STACK_TOP(slot);
    {
        /* Its own TIB, for the same reason bridge_thread_main gives one to
         * every worker: a DPC routine with an SEH prologue reads fs:[0],
         * and a thread whose g_fs_base is zero faults inside the runtime
         * before the routine runs. */
        uint32_t tib = xbox_AllocThreadTib();
        if (!tib) {
            fprintf(stderr, "  [KERNEL] timer thread has no TIB; "
                            "timer DPCs will not run\n");
            fflush(stderr);
            return 0;
        }
        g_fs_base = tib;
    }
    return 1;
}

static DWORD WINAPI kernel_timer_thread(LPVOID unused)
{
    (void)unused;
    xbox_log_thread_role("kernel-timer", 0);
    if (xbox_GuestDetOn()) {
        kernel_timer_loop_det();
        return 0;
    }
    if (!kernel_timer_thread_setup())
        return 0;
    if (!kernel_timer_paced()) {
        /* Neither the 60 Hz vblank nor the gate: the 10 ms tick, the
         * vblank tick when RECOMP_VBLANK asks for it, DPCs before due
         * timers, the lowered spin-waits woken after each pass. */
        for (;;) {
            long long timer_due;
            int ran;
#if defined(__ANDROID__)
            /* Android does not freeze an app that leaves the screen, as iOS
             * does: the vblanks stop here while it is away (host_lifecycle.h),
             * and the schedule restarts once on return (the 100 ms rule). */
            xbox_HostGate();
#endif
            Sleep(10);
            kernel_vblank_tick_legacy();  /* the GPU's frame clock */
            kernel_drain_dpcs(&ran);
            kernel_fire_timers(kernel_timer_clock_ms(), &timer_due);
            xbox_SpinWake();
        }
    }

    /* Sleep(1) is 15.6 ms on native Windows without a 1 ms timer period,
     * which would make the vblank_clock=ms schedule run at 32 Hz; the
     * nanosecond loop sleeps on a high-resolution waitable timer, and also
     * wants it for the fallback. xbox_kernel_init has asked for it already,
     * for every vblank mode; this repeats the ask (a no-op) so the schedule
     * never depends on the order of the two. */
    xbox_HostTimerResolutionInit();

    if (kernel_vblank_clock_ms())
        kernel_timer_loop_ms();
    else
        kernel_timer_loop_ns();
    return 0;
}

/* The timer thread starts with the first KeSetTimer, or at bridge init when
 * the virtual clock needs it (xbox_GuestTimeSetStepper): it is the thread
 * that steps that clock, so a title that waits before it arms a timer, or
 * never arms one, would otherwise wait on a clock that never moves. Both
 * callers run one at a time: bridge init before any guest thread, and
 * KeSetTimer under the guest CPU. */
static void kernel_timer_start(void)
{
    if (g_timer_started)
        return;
    InitializeCriticalSection(&g_timer_lock);
    g_timer_started = 1;
    if (xbox_GuestDetOn())
        xbox_GuestDetDeviceAdd(XBOX_DET_DEV_TIMER);
    CloseHandle(CreateThread(NULL, 0, kernel_timer_thread, NULL, 0, NULL));
}

/* Shared by KeSetTimer and KeSetTimerEx; period is 0 for the former. */
static void kernel_set_timer(uint32_t timer_va, long long due_100ns,
                             long period_ms, uint32_t dpc_va)
{
    long long delay_ms = (due_100ns < 0) ? (-due_100ns) / 10000 : 0;
    int i, free_slot = -1;
    uint32_t was_set = 0;

    kernel_timer_start();

    EnterCriticalSection(&g_timer_lock);
    for (i = 0; i < XBOX_MAX_TIMERS; i++) {
        if (g_timers[i].timer_va == timer_va) { free_slot = i; was_set = 1; break; }
        if (!g_timers[i].timer_va && free_slot < 0) free_slot = i;
    }
    if (free_slot >= 0) {
        g_timers[free_slot].timer_va  = timer_va;
        g_timers[free_slot].dpc_va    = dpc_va;
        g_timers[free_slot].due_ms    = kernel_timer_clock_ms() + delay_ms;
        g_timers[free_slot].period_ms = period_ms;
    }
    LeaveCriticalSection(&g_timer_lock);

    /* A freshly set timer starts unsignaled, like the real KeSetTimer. */
    {
        HANDLE ev = ke_shadow_lookup(timer_va);
        if (ev)
            ResetEvent(ev);
    }
    g_eax = was_set;
}

static void bridge_KeSetTimer(void)
{
/* LARGE_INTEGER is two stack slots. */
    long long due = (long long)((uint64_t)STACK_ARG(1)
                              | ((uint64_t)STACK_ARG(2) << 32));
    kernel_set_timer(STACK_ARG(0), due, 0, STACK_ARG(3));
}

static void bridge_KeSetTimerEx(void)
{
    long long due = (long long)((uint64_t)STACK_ARG(1)
                              | ((uint64_t)STACK_ARG(2) << 32));
    kernel_set_timer(STACK_ARG(0), due, (long)STACK_ARG(3), STACK_ARG(4));
}

/* Drop a timer so it stops firing. Returns whether it was armed. */
int xbox_kernel_cancel_timer(uint32_t timer_va)
{
    int i, was_set = 0;

    if (!g_timer_started)
        return 0;
    EnterCriticalSection(&g_timer_lock);
    for (i = 0; i < XBOX_MAX_TIMERS; i++)
        if (g_timers[i].timer_va == timer_va) {
            g_timers[i].timer_va = 0;
            was_set = 1;
        }
    LeaveCriticalSection(&g_timer_lock);
    return was_set;
}

/* ── ExQueryPoolBlockSize (ordinal 24) ────────────────────
 * ULONG ExQueryPoolBlockSize(PVOID PoolBlock)
 *
 * Returns the size of a pool memory block.
 * Since we use HeapAlloc, we can query the Windows heap.
 */
static void bridge_ExQueryPoolBlockSize(void)
{
    /* Pool blocks come from xbox_HeapAlloc, so the block table has the real
     * answer. It used to return a literal 0 on the theory that this is only
     * ever used for stats -- which is a guess about the caller, and a title
     * that sizes a copy from it copies nothing. */
    g_eax = xbox_HeapBlockSize(STACK_ARG(0));
}

/* ── RtlNtStatusToDosError (ordinal 301) ─────────────────
 * ULONG RtlNtStatusToDosError(NTSTATUS Status)
 *
 * Converts an NTSTATUS to a Win32 error code.
 */
static void bridge_RtlNtStatusToDosError(void)
{
    uint32_t status = STACK_ARG(0);

    /* Simple mapping of common status codes */
    switch (status) {
    case 0x00000000: g_eax = 0; break;          /* STATUS_SUCCESS → ERROR_SUCCESS */
    case 0xC0000034: g_eax = 2; break;          /* STATUS_OBJECT_NAME_NOT_FOUND → ERROR_FILE_NOT_FOUND */
    case 0xC000003A: g_eax = 3; break;          /* STATUS_OBJECT_PATH_NOT_FOUND → ERROR_PATH_NOT_FOUND */
    case 0xC0000022: g_eax = 5; break;          /* STATUS_ACCESS_DENIED → ERROR_ACCESS_DENIED */
    case 0xC0000008: g_eax = 6; break;          /* STATUS_INVALID_HANDLE → ERROR_INVALID_HANDLE */
    case 0xC0000017: g_eax = 8; break;          /* STATUS_NO_MEMORY → ERROR_NOT_ENOUGH_MEMORY */
    case 0xC000000D: g_eax = 87; break;         /* STATUS_INVALID_PARAMETER → ERROR_INVALID_PARAMETER */
    /* The informational and warning codes, which are not failures and must
     * not fall through to the generic answer.
     *
     * 317 is ERROR_MR_MID_NOT_FOUND -- "there is no message text for this
     * number" -- and as a default for a status nobody has mapped yet it is
     * honest. As an answer to "is this request still in flight?" it is not:
     * a caller comparing against ERROR_IO_PENDING gets "no" and takes the
     * branch for a request that never started.
     *
     * Shin Megami Tensei: Nine does exactly that. Its resource loader issues
     * a read, sees the call fail, asks for the error, and marks the object as
     * loading only when the answer is ERROR_IO_PENDING. With 317 the object
     * stayed idle, the poll that finishes the load returned "not started" on
     * every frame, and the title sat in its first boot state forever with
     * everything else working. */
    case 0x00000103: g_eax = 997; break;        /* STATUS_PENDING → ERROR_IO_PENDING */
    case 0x00000102: g_eax = 1460; break;       /* STATUS_TIMEOUT → ERROR_TIMEOUT */
    case 0x00000104: g_eax = 0; break;          /* STATUS_REPARSE → ERROR_SUCCESS */
    case 0x80000005: g_eax = 234; break;        /* STATUS_BUFFER_OVERFLOW → ERROR_MORE_DATA */
    case 0x80000006: g_eax = 18; break;         /* STATUS_NO_MORE_FILES → ERROR_NO_MORE_FILES */
    case 0xC0000011: g_eax = 38; break;         /* STATUS_END_OF_FILE → ERROR_HANDLE_EOF */
    case 0xC0000023: g_eax = 122; break;        /* STATUS_BUFFER_TOO_SMALL → ERROR_INSUFFICIENT_BUFFER */
    case 0xC0000035: g_eax = 183; break;        /* STATUS_OBJECT_NAME_COLLISION → ERROR_ALREADY_EXISTS */
    case 0xC00000BB: g_eax = 50; break;         /* STATUS_NOT_SUPPORTED → ERROR_NOT_SUPPORTED */
    /* The CRT heap-grow path retries at a new address only on
     * ERROR_INVALID_ADDRESS; any other answer makes it give up. */
    case 0xC0000018: g_eax = 487; break;        /* STATUS_CONFLICTING_ADDRESSES → ERROR_INVALID_ADDRESS */

    default:         g_eax = 317; break;         /* ERROR_MR_MID_NOT_FOUND (generic) */
    }
}

/* ── File I/O bridge helpers ─────────────────────────────── */

/*
 * Xbox structures use 32-bit pointers. On Win64, the C structs
 * (XBOX_OBJECT_ATTRIBUTES, etc.) have 64-bit pointers, so we can't
 * cast Xbox memory to them directly. Instead, parse the 32-bit
 * Xbox layout manually:
 *
 * XBOX_OBJECT_ATTRIBUTES (12 bytes):
 *   offset 0: RootDirectory  (uint32_t)
 *   offset 4: ObjectName     (uint32_t, Xbox VA to ANSI_STRING)
 *   offset 8: Attributes     (uint32_t)
 *
 * XBOX_ANSI_STRING (8 bytes):
 *   offset 0: Length          (uint16_t)
 *   offset 2: MaximumLength   (uint16_t)
 *   offset 4: Buffer          (uint32_t, Xbox VA to char[])
 *
 * XBOX_IO_STATUS_BLOCK (8 bytes):
 *   offset 0: Status          (uint32_t)
 *   offset 4: Information     (uint32_t)
 */

/* Extract the ANSI path string from an Xbox OBJECT_ATTRIBUTES */
static const char* bridge_get_xbox_path(uint32_t obj_attrs_va)
{
    uint32_t ansi_str_va, buf_va;
    if (!obj_attrs_va) return NULL;
    ansi_str_va = BRIDGE_MEM32(obj_attrs_va + 4);
    if (!ansi_str_va) return NULL;
    buf_va = BRIDGE_MEM32(ansi_str_va + 4);
    if (!buf_va) return NULL;
    /* XDK directory searches pass a counted prefix of "directory\\*".
     * The byte after Length need not be NUL or part of the object name. */
    static RECOMP_TLS char path[65536];
    uint16_t length=BRIDGE_MEM16(ansi_str_va);
    if(length>BRIDGE_MEM16(ansi_str_va+2)) return NULL;
    /* Length <= MaximumLength says the string is self-consistent; it does not
     * say the buffer it names is inside the mapping. Without this, a string
     * near the top of guest memory reads up to 64 KB off the end. */
    if (length && !bridge_va_mapped(buf_va, length)) return NULL;
    memcpy(path,XBOX_TO_NATIVE(buf_va),length);
    path[length]='\0';
    return path;
}

/* Write NTSTATUS + Information into Xbox IO_STATUS_BLOCK */
static void bridge_write_iostatus(uint32_t ios_va, NTSTATUS status, uint32_t info)
{
    if (ios_va) {
        BRIDGE_MEM32(ios_va + 0) = (uint32_t)status;
        BRIDGE_MEM32(ios_va + 4) = info;
    }
}

/*
 * Handle table.
 *
 * Xbox memory only has 32-bit handle slots, but native HANDLEs are 64-bit
 * pointers (win32_compat objects, or real Win32 handles on Windows). Map
 * 32-bit tokens <-> native HANDLEs so a handle survives a round-trip through
 * Xbox memory. Tokens carry a tag in the high byte so they never collide
 * with the synthetic handles (0xDEAD0001 / 0xBEEF0010) used elsewhere.
 */
#define BRIDGE_HANDLE_TAG  0x48000000u
#define BRIDGE_HANDLE_MASK 0x00FFFFFFu
#define BRIDGE_HANDLE_MAX  16384
/* thobj_* above spell these out because it comes first. */
typedef char thobj_tag_matches[(BRIDGE_HANDLE_TAG == 0x48000000u &&
                                BRIDGE_HANDLE_MAX == 16384) ? 1 : -1];
static HANDLE s_handle_table[BRIDGE_HANDLE_MAX];

/* Every guest thread allocates and frees tokens. Without a lock, two threads
 * that ask at the same moment can both take the same free slot and get the
 * same token for different HANDLEs. A title hit that: one token named both a
 * new loader thread and a file a worker had open. When the worker closed its
 * file, the thread lost its guest object, and the main thread's
 * GetExitCodeThread poll never saw the thread end. */
static volatile LONG s_handle_lock;

static void handle_lock(void)
{
    while (InterlockedCompareExchange(&s_handle_lock, 1, 0) != 0)
        SwitchToThread();
}

static void handle_unlock(void) { InterlockedExchange(&s_handle_lock, 0); }

/* A token for h. The same HANDLE normally gets the same token. A duplicate
 * must not: on POSIX, DuplicateHandle returns its source pointer with one
 * more reference. If the duplicate shared the source's token, NtClose on
 * either one would clear the slot that both of them use. */
static uint32_t bridge_handle_token_ex(HANDLE h, int fresh)
{
    int i;
    if (!h || h == INVALID_HANDLE_VALUE) return 0;
    handle_lock();
    for (i = 1; !fresh && i < BRIDGE_HANDLE_MAX; i++)
        if (s_handle_table[i] == h) {
            handle_unlock();
            return BRIDGE_HANDLE_TAG | (uint32_t)i;
        }
    for (i = 1; i < BRIDGE_HANDLE_MAX; i++)
        if (s_handle_table[i] == NULL) {
            s_handle_table[i] = h;
            handle_unlock();
            return BRIDGE_HANDLE_TAG | (uint32_t)i;
        }
    handle_unlock();
    fprintf(stderr, "  [BRIDGE] handle table full\n");
    return 0;
}

static uint32_t bridge_handle_token(HANDLE h)
{
    return bridge_handle_token_ex(h, 0);
}

/* Store a native HANDLE into a 32-bit Xbox memory slot (as a token). */
static void bridge_write_handle(uint32_t handle_va, HANDLE h)
{
    if (handle_va)
        BRIDGE_MEM32(handle_va) = bridge_handle_token(h);
}

/* An untagged token as a native HANDLE. The guest's pseudo-handles,
 * NtCurrentProcess() (-1) and NtCurrentThread() (-2), are 32-bit negative
 * values; zero-extending them gives 0x00000000FFFFFFFF / ...FFFE, which no
 * 64-bit host treats as "the current process/thread". Windows fails
 * DuplicateHandle on it (X-Men Legends' CRT duplicates NtCurrentThread() and
 * spun forever on the STATUS_UNSUCCESSFUL that came back), and the POSIX shim
 * dereferences it as an object. Sign-extend the pseudo-handle range so they
 * reach the host as its own pseudo-handles. Every other untagged value is a
 * synthetic/dummy handle and passes through unchanged. Used by both the
 * by-value and the PHANDLE accessors. */
static HANDLE bridge_untagged_handle(uint32_t token)
{
    if (token >= 0xFFFFFFF0u)
        return (HANDLE)(intptr_t)(int32_t)token;
    return (HANDLE)(uintptr_t)token;
}

/* Resolve a 32-bit Xbox handle slot back to a native HANDLE. */
static HANDLE bridge_read_handle(uint32_t va)
{
    uint32_t token = BRIDGE_MEM32(va);
    if ((token & 0xFF000000u) == BRIDGE_HANDLE_TAG) {
        uint32_t i = token & BRIDGE_HANDLE_MASK;
        return (i > 0 && i < BRIDGE_HANDLE_MAX) ? s_handle_table[i] : NULL;
    }
    return bridge_untagged_handle(token);
}

/* Resolve a token to a HANDLE and release its table slot (for NtClose). */
/* Resolve a handle token passed BY VALUE, without consuming it.
 *
 * Three accessors, easily confused, and confusing two of them broke all file
 * I/O: bridge_read_handle(va) reads a token *from memory* and suits a PHANDLE
 * out-parameter; bridge_take_handle(token) resolves and CLEARS the table slot,
 * which is NtClose semantics; this one resolves and leaves the slot alone,
 * which is what every by-value HANDLE argument needs.
 *
 * NtSetInformationFile and friends take the handle by value, but were calling
 * bridge_read_handle on it -- dereferencing the token as if it were an address.
 * Halo created its save file successfully and then failed the very next call,
 * which surfaced as "couldn't open or create saved game file". */
static HANDLE bridge_resolve_handle(uint32_t token)
{
    if ((token & 0xFF000000u) == BRIDGE_HANDLE_TAG) {
        uint32_t i = token & BRIDGE_HANDLE_MASK;
        return (i > 0 && i < BRIDGE_HANDLE_MAX) ? s_handle_table[i] : NULL;
    }
    return bridge_untagged_handle(token);
}

static HANDLE bridge_take_handle(uint32_t token)
{
    if ((token & 0xFF000000u) == BRIDGE_HANDLE_TAG) {
        uint32_t i = token & BRIDGE_HANDLE_MASK;
        if (i > 0 && i < BRIDGE_HANDLE_MAX) {
            HANDLE h;
            handle_lock();
            h = s_handle_table[i];
            s_handle_table[i] = NULL;
            handle_unlock();
            return h;
        }
    }
    return NULL;   /* untagged -> not a table handle, do not close */
}

/* Build a native OBJECT_ATTRIBUTES wrapping the translated Xbox path. */
static void bridge_build_oa(uint32_t obj_attrs_va,
                            XBOX_OBJECT_ATTRIBUTES* oa, XBOX_ANSI_STRING* name)
{
    const char* path = bridge_get_xbox_path(obj_attrs_va);
    name->Buffer        = (PCHAR)path;
    name->Length        = path ? (USHORT)strlen(path) : 0;
    name->MaximumLength = (USHORT)(name->Length + 1);
    uint32_t root = obj_attrs_va ? BRIDGE_MEM32(obj_attrs_va) : 0;
    /* -3 is the XDK DOS-device namespace, not a file handle. */
    oa->RootDirectory = root && root != 0xFFFFFFFDu ? bridge_resolve_handle(root) : NULL;
    oa->ObjectName    = name;
    oa->Attributes    = 0;
}

/*
 * The DVD drive as a device, not as a directory.
 *
 * A title that checks its media opens "\\Device\\CdRom0" itself -- the bare
 * device, with nothing after it -- and then issues IOCTLs on the handle. The
 * path table in kernel_path.c only carries the "\\Device\\CdRom0\\" form with
 * the separator, which is the prefix for reading a *file* off the disc, so the
 * bare open matched no rule, was reported as "Unrecognized Xbox path", and came
 * back STATUS_OBJECT_PATH_NOT_FOUND. DDS9 reads that as "no disc" and exits
 * through HalReturnToFirmware before it draws a frame.
 *
 * There is nothing on the host to open here: the game directory is a
 * directory, and a directory handle would not answer the IOCTLs that follow.
 * So the open returns a synthetic handle, in the same style as the ones
 * NtCreateDirectoryObject and the partition devices already hand out. It is
 * deliberately untagged, which bridge_resolve_handle passes through unchanged,
 * and distinct so bridge_NtDeviceIoControlFile can recognise it by value.
 *
 * Accepts the "\??\" prefix, since titles reach the device both ways.
 */
#define BRIDGE_CDROM_HANDLE 0xDECD0001u

static int bridge_is_cdrom_device(const char *path)
{
    if (!path) return 0;
    if (_strnicmp(path, "\\??\\", 4) == 0) path += 4;
    return _stricmp(path, "\\Device\\CdRom0") == 0;
}

/* Open a file by delegating to the ported xbox_NtCreateFile kernel HLE.
 * bridge_create_file_impl, below, wraps this with the per-attempt log. */
static NTSTATUS bridge_create_file_open(
    uint32_t handle_va, ACCESS_MASK access, uint32_t obj_attrs_va,
    uint32_t iostatus_va, ULONG file_attrs, ULONG share,
    ULONG disposition, ULONG options, XBOX_ANSI_STRING *name_out)
{
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_ANSI_STRING       name;
    XBOX_IO_STATUS_BLOCK   ios;
    HANDLE   h  = NULL;
    NTSTATUS st;

    bridge_build_oa(obj_attrs_va, &oa, &name);
    *name_out = name;
    if (!name.Buffer) {
        bridge_write_iostatus(iostatus_va, STATUS_OBJECT_PATH_NOT_FOUND, 0);
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    if (bridge_is_cdrom_device(name.Buffer)) {
        fprintf(stderr, "  [FILE] %s -> synthetic DVD device handle\n",
                name.Buffer);
        if (handle_va)
            BRIDGE_MEM32(handle_va) = BRIDGE_CDROM_HANDLE;
        bridge_write_iostatus(iostatus_va, 0, 1 /* FILE_OPENED */);
        return 0;
    }

    memset(&ios, 0, sizeof(ios));

    st = xbox_NtCreateFile(&h, access, &oa, &ios, NULL,
                           file_attrs, share, disposition, options);

    if (NT_SUCCESS(st)) {
        bridge_write_handle(handle_va, h);
        bridge_write_iostatus(iostatus_va, ios.Status, (uint32_t)ios.Information);
    } else {
        bridge_write_iostatus(iostatus_va, st, 0);
    }
    return st;
}

void (*xbox_FileOpenHook)(const char *guest_path, uint32_t status);

/* Every guest open -- NtCreateFile, NtOpenFile, IoCreateFile -- comes through
 * here, so this is where each attempt is logged and where the missing-file
 * report (kernel_missing.c) sees it. NtOpenFile and IoCreateFile used to
 * print nothing at all. Their failures print now, since the report needs
 * them; their successes only under RECOMP_TRACE=missing=all, because a
 * title that streams through IoCreateFile (Burnout 3) would otherwise log
 * every open by default. ntcreate: the caller is NtCreateFile, whose
 * success line has always printed. */
static NTSTATUS bridge_create_file_impl(
    uint32_t handle_va, ACCESS_MASK access, uint32_t obj_attrs_va,
    uint32_t iostatus_va, ULONG file_attrs, ULONG share,
    ULONG disposition, ULONG options, int ntcreate)
{
    XBOX_ANSI_STRING name;
    NTSTATUS st = bridge_create_file_open(handle_va, access, obj_attrs_va,
                                          iostatus_va, file_attrs, share,
                                          disposition, options, &name);
    uint32_t status = (uint32_t)st;

    /* Paired with the [PATH] line the translation just printed: that says what
     * was asked for, this says whether it opened. A failed open is not itself
     * a bug -- a title probing the cache partition before the disc expects one
     * -- so the status is what separates a probe from a real miss. */
    {
        extern uint32_t xbox_LastFileError(void);
        uint32_t _e = status ? xbox_LastFileError() : 0u;
        /* The guest's own path, read from its OBJECT_ATTRIBUTES. The POSIX
         * path backend prints no [PATH] line, so without this a failed open
         * on macOS said that something was missing but not what. */
        char gpath[160] = "?";
        if (name.Buffer) {
            uint32_t len = name.Length, k;
            if (len >= sizeof gpath) len = sizeof gpath - 1;
            for (k = 0; k < len; k++)
                gpath[k] = name.Buffer[k];
            gpath[len] = 0;
        }
        if (status) {
            /* Once a path has its "[FILE] missing" line, its later attempts
             * are counted rather than printed: a looping stream re-opens a
             * missing file every loop (97 lines in 100 s on one title). The
             * report decides; with it off, every attempt prints as before. */
            if (!xbox_missing_is_reported(gpath))
                fprintf(stderr, "  [FILE] %s (disp %u) -> 0x%08X FAILED (win32 err=%u%s)\n",
                        gpath, (unsigned)disposition, status, _e,
                        _e == 32u ? " ERROR_SHARING_VIOLATION"
                      : _e ==  2u ? " ERROR_FILE_NOT_FOUND"
                      : _e ==  3u ? " ERROR_PATH_NOT_FOUND" : "");
            if (name.Buffer)
                xbox_missing_note(gpath, status, (uint32_t)access,
                                  (uint32_t)disposition, (uint32_t)options, 0);
        } else if (ntcreate || xbox_missing_verbose())
            fprintf(stderr, "  [FILE] %s (disp %u opts 0x%X from 0x%08X) -> 0x%08X\n",
                    gpath, (unsigned)disposition, (unsigned)options,
                    g_xbox_kernel_caller, status);
        if (xbox_FileOpenHook)              /* e.g. a scripted pad waiting on a movie */
            xbox_FileOpenHook(gpath, status);
        /* The pad script's anchors and the pad record's (pad_script.h). */
        usb_gamepad_file_open(gpath, status);
    }
    fflush(stderr);
    return st;
}

/* ── RtlInitAnsiString (ordinal 289) ──────────────────────
 * VOID RtlInitAnsiString(PANSI_STRING Destination, PCSZ Source)
 *
 * Fills an ANSI_STRING { USHORT Length; USHORT MaximumLength; PCHAR Buffer; }.
 * Unbridged this returned 0 and wrote nothing, so every path a title built
 * this way arrived at NtCreateFile as a null Buffer and failed with
 * STATUS_OBJECT_PATH_NOT_FOUND -- which looks like a missing file rather than
 * a missing bridge. Halo builds its map paths exactly this way.
 */
/* -- RtlEqualString (ordinal 279, 3 args) ----------------
 * BOOLEAN RtlEqualString(PSTRING String1, PSTRING String2, BOOLEAN CaseInSens)
 *
 * The fields are read out by hand rather than casting the guest struct. A
 * guest ANSI_STRING is {USHORT Length, USHORT MaximumLength, 32-bit Buffer},
 * eight bytes; the native one has a 64-bit PCHAR, so a cast would read
 * MaximumLength and Buffer from the wrong offsets and then dereference a guest
 * VA as a host address. RtlInitAnsiString stores a guest VA in that field --
 * see the bridge below -- so it has to be translated, not passed through.
 *
 * Stubbed, this returned 0: "never equal". Wreckless initialises a string and
 * compares it in a critical-section-protected lookup, so every comparison
 * missing turned that lookup into unbounded recursion and the process died of
 * a host stack overflow 200 kernel calls in.
 */
static void bridge_RtlEqualString(void)
{
    uint32_t s1_va  = STACK_ARG(0);
    uint32_t s2_va  = STACK_ARG(1);
    uint32_t nocase = STACK_ARG(2);
    XBOX_ANSI_STRING a, b;

    if (!s1_va || !s2_va) {
        g_eax = 0;
        return;
    }
    a.Length        = BRIDGE_MEM16(s1_va + 0);
    a.MaximumLength = BRIDGE_MEM16(s1_va + 2);
    a.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(s1_va + 4));
    b.Length        = BRIDGE_MEM16(s2_va + 0);
    b.MaximumLength = BRIDGE_MEM16(s2_va + 2);
    b.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(s2_va + 4));

    if (!a.Buffer || !b.Buffer) {
        g_eax = 0;
        return;
    }
    g_eax = xbox_RtlEqualString(&a, &b, (BOOLEAN)nocase) ? 1 : 0;
}

static void bridge_RtlInitAnsiString(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);

    if (!dest_va) {
        g_eax = 0;
        return;
    }
    if (src_va) {
        const char *src = (const char *)XBOX_TO_NATIVE(src_va);
        size_t len = strlen(src);
        if (len > 0xFFFE) {
            len = 0xFFFE;
        }
        BRIDGE_MEM16(dest_va + 0) = (uint16_t)len;
        BRIDGE_MEM16(dest_va + 2) = (uint16_t)(len + 1);
        BRIDGE_MEM32(dest_va + 4) = src_va;
    } else {
        BRIDGE_MEM16(dest_va + 0) = 0;
        BRIDGE_MEM16(dest_va + 2) = 0;
        BRIDGE_MEM32(dest_va + 4) = 0;
    }
    g_eax = 0;
}

/* ── NtCreateFile (ordinal 190, 9 args = 36 bytes) ─────── */

static void bridge_NtCreateFile(void)
{
    uint32_t handle_va   = STACK_ARG(0);  /* PHANDLE */
    uint32_t access      = STACK_ARG(1);  /* ACCESS_MASK */
    uint32_t obj_attrs   = STACK_ARG(2);  /* POBJECT_ATTRIBUTES */
    uint32_t iostatus    = STACK_ARG(3);  /* PIO_STATUS_BLOCK */
    /* arg4: AllocationSize - ignored */
    uint32_t file_attrs  = STACK_ARG(5);  /* FileAttributes */
    uint32_t share       = STACK_ARG(6);  /* ShareAccess */
    uint32_t disposition = STACK_ARG(7);  /* CreateDisposition */
    uint32_t options     = STACK_ARG(8);  /* CreateOptions */

    /* The out-parameter addresses matter as much as the result: this bridge
     * hands them to a real Win32 call, so a bogus one has Windows itself write
     * into Xbox memory. That is how a wild write ends up with a stack inside
     * ntdll and no recompiled frame to blame. */
    g_eax = (uint32_t)bridge_create_file_impl(
        handle_va, access, obj_attrs, iostatus,
        file_attrs, share, disposition, options, 1);

    /* FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT. Neither set
     * means the caller wants asynchronous completion on this handle. */
    if (g_eax == 0 && handle_va && (options & 0x30u) == 0u)
        bridge_note_async_handle(BRIDGE_MEM32(handle_va));

    /* An FMV the host can decode itself.
     *
     * The title's own decoder is emulated like everything else, but it only
     * produces pixels once there is something to execute its GPU work -- so on
     * a bring-up where that does not exist yet, the video the game just asked
     * for can still be shown. The trigger is the title opening the file, so
     * this plays when the game decides to play it, not on a timer, and it
     * plays the file the game chose.
     *
     * Off unless RECOMP_FMV_HOST is set: it is a substitute for the title's
     * own output, and that should be a decision rather than a default. */
    if (g_eax == 0 && recomp_env(RENV_FMV_HOST)) {
        /* Declared here rather than included: the player lives in xbox_video,
         * which links xbox_d3d8, and having the kernel include its header
         * would make the dependency circular for no gain. Both land in the
         * same executable. */
        extern int xbox_VideoPlayFile(const char *host_path);
        extern int xbox_VideoIsPlaying(void);

        char host[MAX_PATH * 2];
        size_t n = 0;

        const wchar_t *w = xbox_LastHostPath();

        while (n < sizeof(host) - 1 && w[n]) {
            host[n] = (char)w[n];
            n++;
        }
        host[n] = 0;
        if (n > 4 && _stricmp(host + n - 4, ".wmv") == 0
                && !xbox_VideoIsPlaying())
            xbox_VideoPlayFile(host);
    }
}

/* ── NtOpenFile (ordinal 202, 6 args = 24 bytes) ──────── */
static void bridge_NtOpenFile(void)
{
    uint32_t handle_va = STACK_ARG(0);  /* PHANDLE */
    uint32_t access    = STACK_ARG(1);  /* ACCESS_MASK */
    uint32_t obj_attrs = STACK_ARG(2);  /* POBJECT_ATTRIBUTES */
    uint32_t iostatus  = STACK_ARG(3);  /* PIO_STATUS_BLOCK */
    uint32_t share     = STACK_ARG(4);  /* ShareAccess */
    uint32_t options   = STACK_ARG(5);  /* OpenOptions */

    /* NtOpenFile = NtCreateFile with FILE_OPEN disposition */
    g_eax = (uint32_t)bridge_create_file_impl(
        handle_va, access, obj_attrs, iostatus,
        0, share, 1 /* FILE_OPEN */, options, 0);
}

/*
 * Completion for a file request that carried an Event or an APC routine.
 *
 * Both bridges below do the I/O synchronously, and used to drop args 1-3
 * (Event, ApcRoutine, ApcContext) on the floor. A title that issues an async
 * request and waits alertably for the completion then waits forever: Halo's
 * cache-partition setup does exactly that, gives up after its 5-second SleepEx,
 * and asserts "setup for new cache file failed (#0)".
 *
 * By default the APC runs inline here rather than at the next alertable
 * wait. The data really is ready by then, so the observable result matches;
 * a title that depends on the APC *not* having run yet would notice.
 * xbox_SetDeferredIoApc(1), or RECOMP_FILE_APC_DEFER=1, defers it as the
 * kernel does: the APC is queued on the issuing thread (kernel_user_apc.c)
 * and runs at that thread's next alertable user-mode wait
 * (bridge_user_apc_pending). Titles that need it: a file server that marks a
 * read busy, issues ReadFileEx and accounts the bytes only when its own
 * alertable SleepEx sees the completion clear the flag (run inline, the flag
 * was clear before it looked and the stream stopped after its first block),
 * and a streamer that marks a slot busy after ReadFileEx and waits on the
 * file handle for the completion to clear it. Deferral made no difference to
 * Halo's map streamer (it still issues one 14 KB batch and stops), so it
 * stays opt-in until the other titles have been checked.
 */
recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

static void deliver_one_apc(uint32_t apc_routine, uint32_t apc_context,
                            uint32_t iostatus)
{
    /* The APC can be game code or a kernel export. Halo's XAPI passes the
     * latter -- 0xFE0000FC, one of our own synthetic thunk VAs -- so the recomp
     * dispatch correctly fails to find it and the kernel fallback is the one
     * that matters. Checking only recomp_lookup left it undelivered. */
    recomp_func_t fn = recomp_lookup(apc_routine);
    if (!fn) fn = recomp_lookup_manual(apc_routine);
    if (!fn) fn = recomp_lookup_kernel(apc_routine);
    if (fn) {
        /* VOID NTAPI ApcRoutine(PVOID ApcContext, PIO_STATUS_BLOCK, ULONG)
         *
         * Restore esp from before the frame rather than adding a fixed amount
         * back. The routine is stdcall and pops its own 16 bytes (a kernel
         * thunk does the same), so the old `g_esp += 12` left the caller 12
         * bytes high. Callers ending in `leave` never noticed; FBoS's wait
         * wrapper sub_000907CB does `pop esi` first and came back with a
         * stack address in its caller's esi. */
        CallbackRegs saved;
        callback_regs_save(&saved);
        g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
        g_esp -= 4; BRIDGE_MEM32(g_esp) = iostatus;
        g_esp -= 4; BRIDGE_MEM32(g_esp) = apc_context;
        g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;   /* dummy return address */
        {
            /* An APC runs in its thread's context: it holds the guest CPU. */
            int took = xbox_GuestCpuEnterCallback();
            fn();
            xbox_GuestCpuLeaveCallback(took);
        }
        callback_regs_restore(&saved, 0);
    } else {
        uint32_t ord = 0;
        if (apc_routine >= KERNEL_VA_BASE && apc_routine < KERNEL_VA_END) {
            ord = g_slot_ordinals[(apc_routine - KERNEL_VA_BASE) / 4];
        }
        fprintf(stderr, "  [KERNEL] file I/O APC 0x%08X unresolved"
                " (kernel ordinal %u)\n", apc_routine, ord);
        fflush(stderr);
    }
}

/* The event is set at once either way: it is the request's completion, not
 * an APC. */
static void bridge_complete_file_io(uint32_t event_token, uint32_t apc_routine,
                                    uint32_t apc_context, uint32_t iostatus)
{
    if (event_token) {
        HANDLE ev = bridge_resolve_handle(event_token);
        if (ev) SetEvent(ev);
    }
    if (apc_routine) {
        /* A full queue falls back to inline rather than losing the APC.
         * The queue is the host thread's, which is the issuing guest thread
         * except where a worker runs on its creator (RECOMP_WORKERS=inline, or
         * no worker stack left; see bridge_run_thread_inline): there the
         * worker's APCs land on the creator's queue and run at the creator's
         * next alertable wait, or the worker's own if it makes one first. */
        if (!bridge_file_apc_defer()
            || !kuapc_queue(apc_routine, apc_context, iostatus))
            deliver_one_apc(apc_routine, apc_context, iostatus);
    }
}

/* -- XeLoadSection / XeUnloadSection (ordinals 327/328, 1 arg = 4 bytes) --
 *
 * NTSTATUS XeLoadSection(PXBE_SECTION_HEADER Section);
 *
 * On hardware a section marked non-preload is paged in from disc on demand,
 * and a title that keeps its video decoder in one -- Wreckless keeps WMVDEC
 * there -- calls this before touching it. By default every section is
 * already resident here, so the work is the bookkeeping: hand back success
 * and keep the reference count the title can read. With section paging on
 * (xbe_sections.h) a 0 -> 1 load copies the section in from the image and a
 * 1 -> 0 unload gives its RAM back, as the console does.
 *
 * Done against guest memory rather than the PXBE_SECTION_HEADER struct: the
 * on-disc header is nine 32-bit fields and a digest, and the native struct
 * declares some of them as pointers, so on x64 its layout is not the 56 bytes
 * actually there.
 */
static void bridge_XeSection(int load)
{
    uint32_t section = STACK_ARG(0);
    uint32_t count = 0, st;
    uint8_t *mem = (uint8_t *)(uintptr_t)g_xbox_mem_offset;
    size_t mapped = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    st = load ? xbe_section_load(mem, mapped, section, &count)
              : xbe_section_unload(mem, mapped, section, &count);
    /* The edges are what matter when a title runs out of memory: which
     * sections it holds at that point. Logged with paging on; every call
     * with the kernel log. */
    if (KERNEL_LOG_ON()
        || (xbe_sections_paging() && st == 0 && count == (load ? 1u : 0u)))
        fprintf(stderr, "  [XBE] Xe%sSection(0x%08X) refcount=%u, %u resident (%llu KB)\n",
                load ? "Load" : "Unload", section, count, xbe_sections_resident(),
                (unsigned long long)(xbe_sections_resident_bytes() >> 10));
    g_eax = st;
}

static void bridge_XeLoadSection(void)   { bridge_XeSection(1); }
static void bridge_XeUnloadSection(void) { bridge_XeSection(0); }

/* -- RtlUnwind (ordinal 312, 4 args = 16 bytes) -------------------------
 *
 * VOID RtlUnwind(PVOID TargetFrame, PVOID TargetIp,
 *                PEXCEPTION_RECORD ExceptionRecord, PVOID ReturnValue);
 *
 * Discards the SEH registration frames between the current one and
 * TargetFrame, letting each handler run its __finally blocks on the way past,
 * and leaves fs:[0] pointing at TargetFrame. fs:[0] is guest address 0 here,
 * because the runtime models the TIB at the bottom of guest memory.
 *
 * Left unbridged this returned 0 without touching anything, which is not a
 * harmless stub: MSVC's _global_unwind2 calls it and then carries on as if the
 * frames were gone, so the chain kept pointing into stack that had already
 * been reused and the next dispatch walked records built out of live locals.
 *
 * The walk is bounded and checked rather than trusting the chain, since it
 * lives in guest stack memory that a title can corrupt: records must climb
 * toward the stack top, stay inside the stack, and stay 4-byte aligned. A
 * chain that breaks any of those is truncated instead of followed.
 */
#define XBOX_SEH_END_OF_CHAIN 0xFFFFFFFFu
#define XBOX_EXCEPTION_UNWINDING  0x02u
#define XBOX_EXCEPTION_EXIT_UNWIND 0x04u
#define XBOX_SEH_MAX_FRAMES 64

static void bridge_RtlUnwind(void)
{
    uint32_t target_frame = STACK_ARG(0);
    uint32_t exc_record   = STACK_ARG(2);
    uint32_t reg          = BRIDGE_MEM32(XBOX_FS_BASE);
    uint32_t prev_reg     = 0;
    uint32_t scratch      = 0;
    int      guard;

    /* An unwind with no record of its own still has to tell the handlers it
     * is an unwind, so synthesise one below the stack pointer. */
    if (!exc_record) {
        g_esp -= 0x50;
        scratch = g_esp;
        memset((uint8_t *)XBOX_TO_NATIVE(scratch), 0, 0x50);
        BRIDGE_MEM32(scratch) = 0xC0000027u;   /* STATUS_UNWIND */
        exc_record = scratch;
    }
    BRIDGE_MEM32(exc_record + 4) |= XBOX_EXCEPTION_UNWINDING
        | (target_frame ? 0u : XBOX_EXCEPTION_EXIT_UNWIND);

    for (guard = 0; guard < XBOX_SEH_MAX_FRAMES; guard++) {
        uint32_t next, handler;

        if (reg == XBOX_SEH_END_OF_CHAIN || reg == 0 || reg == target_frame)
            break;
        if ((reg & 3u) || reg < XBOX_STACK_BASE || reg >= XBOX_STACK_TOP)
            break;                       /* not a stack frame: chain is broken */
        if (prev_reg && reg <= prev_reg)
            break;                       /* not climbing: cycle or corruption */

        next    = BRIDGE_MEM32(reg);
        handler = BRIDGE_MEM32(reg + 4);

        /* Pop before dispatching. The handler may raise, and it must not see
         * its own frame still on the chain. */
        BRIDGE_MEM32(XBOX_FS_BASE) = next;

        if (handler) {
            recomp_func_t fn = recomp_lookup(handler);
            if (!fn) fn = recomp_lookup_manual(handler);
            if (!fn) fn = recomp_lookup_kernel(handler);
            if (fn) {
                /* EXCEPTION_DISPOSITION handler(record, frame, context,
                 * dispatcher) -- cdecl, so the caller pops. */
                g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = reg;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = exc_record;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;  /* return address */
                {
                    /* The handler is the title's code on its own thread:
                     * it holds the guest CPU the unwind call let go of. */
                    int took = xbox_GuestCpuEnterCallback();
                    fn();
                    xbox_GuestCpuLeaveCallback(took);
                }
                /* 16, not 20: the handler's own `ret` has already taken the
                 * return address off, leaving just the four arguments for the
                 * caller to drop. Cleaning 20 leaves esp four bytes high, and
                 * every argument the unwound-into frame reads after that comes
                 * from one slot over. */
                g_esp += 16;
            }
        }

        prev_reg = reg;
        reg      = next;
    }

    /* Land on the target even if the walk stopped early: leaving fs:[0] on a
     * discarded frame is worse than losing a __finally. */
    if (target_frame && target_frame != XBOX_SEH_END_OF_CHAIN)
        BRIDGE_MEM32(XBOX_FS_BASE) = target_frame;

    if (scratch)
        g_esp += 0x50;
}


/* Which open file handles were asked for asynchronously.
 *
 * NtCreateFile takes FILE_SYNCHRONOUS_IO_ALERT (0x10) and
 * FILE_SYNCHRONOUS_IO_NONALERT (0x20) in CreateOptions. With neither, the
 * handle is asynchronous: NtReadFile on it returns STATUS_PENDING even with
 * no event, and the caller waits on the handle. Completing every read
 * synchronously answers a different question than the one that was asked.
 *
 * A flat array because a title has a handful of files open at once and a
 * linear scan of sixty-four entries costs less than a hash would.
 */
#define BRIDGE_ASYNC_MAX 64
static uint32_t g_async_handles[BRIDGE_ASYNC_MAX];

static void bridge_note_async_handle(uint32_t token)
{
    int i;
    if (!token)
        return;
    for (i = 0; i < BRIDGE_ASYNC_MAX; i++)
        if (g_async_handles[i] == token)
            return;
    for (i = 0; i < BRIDGE_ASYNC_MAX; i++)
        if (!g_async_handles[i]) { g_async_handles[i] = token; return; }
}

static void bridge_forget_async_handle(uint32_t token)
{
    int i;
    for (i = 0; i < BRIDGE_ASYNC_MAX; i++)
        if (g_async_handles[i] == token) { g_async_handles[i] = 0; return; }
}

static int bridge_handle_is_async(uint32_t token)
{
    int i;
    if (!token)
        return 0;
    for (i = 0; i < BRIDGE_ASYNC_MAX; i++)
        if (g_async_handles[i] == token)
            return 1;
    return 0;
}

/* Off unless RECOMP_ASYNC_IO is set, so the two behaviours stay comparable
 * rather than one being swapped in blind. */
static int bridge_async_io_enabled(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_ASYNC_IO) ? 1 : 0;
    return on;
}

/* The [READ]/[WRITE] records behind RECOMP_TRACE=file. They are bring-up
 * evidence, one line per call on the guest thread, and a load or a save
 * prints them by the thousand; nothing reads them in a default run. */
static int bridge_file_trace(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_FILE_TRACE) ? 1 : 0;
    return on;
}

/* ── NtReadFile (ordinal 219, 8 args = 32 bytes) ──────── */
static void bridge_NtReadFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t iostatus  = STACK_ARG(4);
    uint32_t buffer_va = STACK_ARG(5);
    uint32_t length    = STACK_ARG(6);
    uint32_t offset_va = STACK_ARG(7);
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER  off = {0};
    PLARGE_INTEGER poff = NULL;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(buffer_va, length, "NtReadFile")) {
        bridge_write_iostatus(iostatus, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    if (offset_va) {
        off.LowPart  = BRIDGE_MEM32(offset_va);
        off.HighPart = (LONG)BRIDGE_MEM32(offset_va + 4);
        poff = &off;
    }
    /* The kernel keeps a file's current byte offset only for a synchronous
     * file object; a read on an asynchronous one leaves it where it was. The
     * host read below moves it to the end of the read, so a title that keeps
     * its own cursor and moves the pointer itself once the read completes
     * would advance twice and skip every other chunk. */
    {
        int keep_pos = poff && bridge_async_io_enabled() &&
                       bridge_handle_is_async(STACK_ARG(0));
        XBOX_FILE_POSITION_INFORMATION pos;
        XBOX_IO_STATUS_BLOCK pios;
        if (keep_pos && xbox_NtQueryInformationFile(handle, &pios, &pos,
                sizeof pos, XboxFilePositionInformation) != STATUS_SUCCESS)
            keep_pos = 0;
        g_eax = (uint32_t)xbox_NtReadFile(handle, NULL, NULL, NULL, &ios,
                    XBOX_TO_NATIVE(buffer_va), length, poff);
        if (keep_pos)
            xbox_NtSetInformationFile(handle, &pios, &pos, sizeof pos,
                                      XboxFilePositionInformation);
    }

    /* What a read actually delivered. A decoder that rejects its input cannot
     * say whether the bytes were wrong or the read was, and the two look
     * identical from inside the title -- the first bytes settle it. */
    if (bridge_file_trace()) {
        const uint8_t *p = (const uint8_t *)XBOX_TO_NATIVE(buffer_va);
        uint32_t got = (uint32_t)ios.Information;
        /* The offset matters as much as the length. A title streaming a pack
         * file reads sector-aligned chunks, so the first bytes belong to
         * whatever precedes the file it actually wants, and a read that stops
         * early looks identical to one that never started -- until you can
         * see where each one landed. */
        if (poff)
            fprintf(stderr, "  [READ] from=0x%08X buf=0x%08X ev=%08X apc=%08X @%lld want=%u got=%u st=0x%08X  %02X %02X %02X %02X\n",
                    g_xbox_kernel_caller, buffer_va, STACK_ARG(1), STACK_ARG(2),
                    (long long)off.QuadPart, length, got,
                    (uint32_t)ios.Status,
                    got > 0 ? p[0] : 0, got > 1 ? p[1] : 0,
                    got > 2 ? p[2] : 0, got > 3 ? p[3] : 0);
        else
            fprintf(stderr, "  [READ] from=0x%08X buf=0x%08X @seq want=%u got=%u st=0x%08X  %02X %02X %02X %02X\n",
                    g_xbox_kernel_caller, buffer_va,
                    length, got, (uint32_t)ios.Status,
                    got > 0 ? p[0] : 0, got > 1 ? p[1] : 0,
                    got > 2 ? p[2] : 0, got > 3 ? p[3] : 0);
        fflush(stderr);
    }
    bridge_write_iostatus(iostatus, ios.Status, (uint32_t)ios.Information);
    bridge_complete_file_io(STACK_ARG(1), STACK_ARG(2), STACK_ARG(3),
                            iostatus);

    /* An asynchronous request returns STATUS_PENDING, even when the data was
     * already there.
     *
     * A caller that asked to be told later is told later on Windows: the read
     * returns 0x00000103 and the status block carries the result once the
     * handle signals. Returning STATUS_SUCCESS instead is not a harmless
     * shortcut, it is a different contract, and code written against the real
     * one takes the branch that says nothing is in flight.
     *
     * The read itself stays synchronous here: the status block is already
     * written and the event already signalled, so a caller that waits is
     * satisfied immediately. Only the answer changes.
     *
     * An event or APC alone does not make a read asynchronous: on a
     * synchronous handle the kernel waits and returns the final status. */
    if (bridge_async_io_enabled() && bridge_handle_is_async(STACK_ARG(0)))
        g_eax = STATUS_PENDING;
}

/* ── NtWriteFile (ordinal 236, 8 args = 32 bytes) ─────── */
static void bridge_NtWriteFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t iostatus  = STACK_ARG(4);
    uint32_t buffer_va = STACK_ARG(5);
    uint32_t length    = STACK_ARG(6);
    uint32_t offset_va = STACK_ARG(7);
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER  off = {0};
    PLARGE_INTEGER poff = NULL;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(buffer_va, length, "NtWriteFile")) {
        bridge_write_iostatus(iostatus, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    if (offset_va) {
        off.LowPart  = BRIDGE_MEM32(offset_va);
        off.HighPart = (LONG)BRIDGE_MEM32(offset_va + 4);
        poff = &off;
    }
    g_eax = (uint32_t)xbox_NtWriteFile(handle, NULL, NULL, NULL, &ios,
                XBOX_TO_NATIVE(buffer_va), length, poff);
    /* The same record as [READ]: where the bytes came from and the first of
     * them. A cache copy that comes out all zeros is either a write from the
     * wrong buffer or a right buffer that was cleared, and this tells which. */
    if (length >= 4096 && bridge_file_trace()) {
        const uint8_t *p = (const uint8_t *)XBOX_TO_NATIVE(buffer_va);
        fprintf(stderr, "  [WRITE] from=0x%08X buf=0x%08X @%lld len=%u st=0x%08X  "
                "%02X %02X %02X %02X\n", g_xbox_kernel_caller, buffer_va,
                poff ? (long long)off.QuadPart : -1LL, length, g_eax,
                p[0], p[1], p[2], p[3]);
        fflush(stderr);
    }
    bridge_write_iostatus(iostatus, ios.Status, (uint32_t)ios.Information);
    bridge_complete_file_io(STACK_ARG(1), STACK_ARG(2), STACK_ARG(3),
                            iostatus);
}

/* ── NtQueryInformationFile (ordinal 211, 5 args = 20 bytes) */
static void bridge_NtQueryInformationFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va    = STACK_ARG(1);
    uint32_t info_va   = STACK_ARG(2);
    uint32_t length    = STACK_ARG(3);
    uint32_t infoclass = STACK_ARG(4);
    XBOX_IO_STATUS_BLOCK ios;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(info_va, length, "NtQueryInformationFile")) {
        bridge_write_iostatus(ios_va, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    g_eax = (uint32_t)xbox_NtQueryInformationFile(handle, &ios,
                XBOX_TO_NATIVE(info_va), length,
                (XBOX_FILE_INFORMATION_CLASS)infoclass);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtSetInformationFile (ordinal 226, 5 args = 20 bytes) ─ */
static void bridge_NtSetInformationFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va    = STACK_ARG(1);
    uint32_t info_va   = STACK_ARG(2);
    uint32_t length    = STACK_ARG(3);
    uint32_t infoclass = STACK_ARG(4);
    XBOX_IO_STATUS_BLOCK ios;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(info_va, length, "NtSetInformationFile")) {
        bridge_write_iostatus(ios_va, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }

    /* FileRenameInformation (10) carries a pointer, so it is unpacked here,
     * where guest addresses mean something. Guest layout, 16 bytes:
     *     +0  BOOLEAN       ReplaceIfExists
     *     +4  HANDLE        RootDirectory
     *     +8  OBJECT_STRING FileName { u16 Length, u16 Max, char *Buffer }
     * A title that writes a z:\ cache file as .tmp and renames it to its
     * final name never found the final file (0xC0000034) without this. */
    if (infoclass == 10u) {
        XBOX_OBJECT_ATTRIBUTES oa;
        XBOX_ANSI_STRING name;
        static RECOMP_TLS char path[1024];
        uint32_t root, buf;
        uint16_t len;

        if (length < 16u) {
            g_eax = 0xC0000004u;             /* STATUS_INFO_LENGTH_MISMATCH */
            bridge_write_iostatus(ios_va, (NTSTATUS)g_eax, 0);
            return;
        }
        root = BRIDGE_MEM32(info_va + 4);
        len  = BRIDGE_MEM16(info_va + 8);
        buf  = BRIDGE_MEM32(info_va + 12);
        if (!len || len >= sizeof path || !bridge_va_mapped(buf, len)) {
            g_eax = (uint32_t)STATUS_OBJECT_NAME_INVALID;
            bridge_write_iostatus(ios_va, (NTSTATUS)g_eax, 0);
            return;
        }
        memcpy(path, XBOX_TO_NATIVE(buf), len);
        path[len] = '\0';
        name.Buffer = path;
        name.Length = len;
        name.MaximumLength = (USHORT)(len + 1);
        /* -3 is the XDK DOS-device namespace, as in bridge_build_oa. */
        oa.RootDirectory = root && root != 0xFFFFFFFDu
                         ? bridge_resolve_handle(root) : NULL;
        oa.ObjectName = &name;
        oa.Attributes = 0;
        g_eax = (uint32_t)xbox_RenameFileByHandle(handle, &oa,
                    (BOOLEAN)(BRIDGE_MEM8(info_va) != 0));
        if (g_eax)
            fprintf(stderr, "  [FILE] rename to %s -> 0x%08X FAILED\n",
                    path, g_eax);
        bridge_write_iostatus(ios_va, (NTSTATUS)g_eax, 0);
        return;
    }

    g_eax = (uint32_t)xbox_NtSetInformationFile(handle, &ios,
                XBOX_TO_NATIVE(info_va), length,
                (XBOX_FILE_INFORMATION_CLASS)infoclass);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtQueryVolumeInformationFile (ordinal 218, 5 args = 20 bytes) */
static void bridge_NtQueryVolumeInformationFile(void)
{
    HANDLE   handle    = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va    = STACK_ARG(1);
    uint32_t info_va   = STACK_ARG(2);
    uint32_t length    = STACK_ARG(3);
    uint32_t infoclass = STACK_ARG(4);
    XBOX_IO_STATUS_BLOCK ios;

    memset(&ios, 0, sizeof(ios));
    if (!bridge_buf_ok(info_va, length, "NtQueryVolumeInformationFile")) {
        bridge_write_iostatus(ios_va, (NTSTATUS)0xC0000005, 0);
        g_eax = 0xC0000005u;                 /* STATUS_ACCESS_VIOLATION */
        return;
    }
    g_eax = (uint32_t)xbox_NtQueryVolumeInformationFile(handle, &ios,
                XBOX_TO_NATIVE(info_va), length,
                (XBOX_FS_INFORMATION_CLASS)infoclass);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtQueryFullAttributesFile (ordinal 210, 2 args = 8 bytes) */
static void bridge_NtQueryFullAttributesFile(void)
{
    uint32_t obj_attrs = STACK_ARG(0);
    uint32_t info_va   = STACK_ARG(1);
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_ANSI_STRING       name;

    bridge_build_oa(obj_attrs, &oa, &name);
    if (!name.Buffer) { g_eax = STATUS_OBJECT_PATH_NOT_FOUND; return; }
    g_eax = (uint32_t)xbox_NtQueryFullAttributesFile(&oa,
                (PXBOX_FILE_NETWORK_OPEN_INFORMATION)XBOX_TO_NATIVE(info_va));
    /* Asking whether a file exists is not expecting it: a probe, listed only
     * under RECOMP_TRACE=missing=all. */
    if (g_eax)
        xbox_missing_note(name.Buffer, g_eax, 0, XBOX_FILE_OPEN, 0, 1);
}

/* ── NtFlushBuffersFile (ordinal 198, 2 args = 8 bytes) ─── */
static void bridge_NtFlushBuffersFile(void)
{
    HANDLE   handle = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va = STACK_ARG(1);
    XBOX_IO_STATUS_BLOCK ios;

    memset(&ios, 0, sizeof(ios));
    g_eax = (uint32_t)xbox_NtFlushBuffersFile(handle, &ios);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtDeleteFile (ordinal 195, 1 arg = 4 bytes) ─────── */
static void bridge_NtDeleteFile(void)
{
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_ANSI_STRING       name;

    bridge_build_oa(STACK_ARG(0), &oa, &name);
    if (!name.Buffer) { g_eax = STATUS_OBJECT_PATH_NOT_FOUND; return; }
    g_eax = (uint32_t)xbox_NtDeleteFile(&oa);
}

/* ── NtQueryDirectoryFile (ordinal 207, 10 args = 40 bytes) ─ */
static void bridge_NtQueryDirectoryFile(void)
{
    HANDLE   handle      = bridge_resolve_handle(STACK_ARG(0));
    uint32_t ios_va      = STACK_ARG(4);
    uint32_t info_va     = STACK_ARG(5);
    uint32_t length      = STACK_ARG(6);
    uint32_t info_class  = STACK_ARG(7);
    uint32_t filename_va = STACK_ARG(8);  /* PXBOX_ANSI_STRING */
    uint32_t restart     = STACK_ARG(9);  /* BOOLEAN */
    XBOX_IO_STATUS_BLOCK ios;
    XBOX_ANSI_STRING     fn;
    PXBOX_ANSI_STRING    pfn = NULL;

    memset(&ios, 0, sizeof(ios));
    if (filename_va) {
        /* Xbox ANSI_STRING: 0=Length(u16), 2=MaximumLength(u16), 4=Buffer(u32) */
        uint32_t fn_buf  = BRIDGE_MEM32(filename_va + 4);
        fn.Length        = BRIDGE_MEM16(filename_va);
        fn.MaximumLength = BRIDGE_MEM16(filename_va + 2);
        fn.Buffer        = fn_buf ? (PCHAR)XBOX_TO_NATIVE(fn_buf) : NULL;
        if (fn.Buffer) pfn = &fn;
    }
    g_eax = (uint32_t)xbox_NtQueryDirectoryFile(handle, NULL, NULL, NULL, &ios,
                XBOX_TO_NATIVE(info_va), length, (XBOX_FILE_INFORMATION_CLASS)info_class,
                pfn, (BOOLEAN)restart);
    bridge_write_iostatus(ios_va, ios.Status, (uint32_t)ios.Information);
}

/* ── NtOpenSymbolicLinkObject (ordinal 203, 2 args = 8 bytes) */
static void bridge_NtOpenSymbolicLinkObject(void)
{
    uint32_t handle_va = STACK_ARG(0);
    /* arg1: POBJECT_ATTRIBUTES - ignored, we return a synthetic handle.
     * Written raw (untagged) so NtClose recognises it and skips it. */
    if (handle_va) BRIDGE_MEM32(handle_va) = 0xDEAD0001u;
    g_eax = STATUS_SUCCESS;
}

/* ── NtQuerySymbolicLinkObject (ordinal 215, 3 args = 12 bytes) */
static void bridge_NtQuerySymbolicLinkObject(void)
{
    /* uint32_t handle = STACK_ARG(0); */
    uint32_t target_va = STACK_ARG(1);
    uint32_t retlen_va = STACK_ARG(2);
    const char* target = "\\Device\\CdRom0";
    USHORT len = (USHORT)strlen(target);

    if (retlen_va) BRIDGE_MEM32(retlen_va) = (uint32_t)len;

    /* Say so when the buffer could not be filled.
     *
     * Reporting STATUS_SUCCESS with an untouched output buffer is the same
     * defect that left ordinal 215 unrouted: the caller believes it has a
     * device path and parses whatever was already in that memory. Half-Life 2
     * does exactly that -- it walked uninitialised bytes and dereferenced
     * 0x68737572, the ASCII "rush", as a pointer. That only looked survivable
     * because the RAM mirrors happened to back the address; with a mapping
     * that does not alias, it faults immediately.
     *
     * STATUS_BUFFER_TOO_SMALL is the honest answer, and it is one the caller
     * already has to handle -- it is what a real kernel returns when the
     * ANSI_STRING it was handed has no room. */
    if (!target_va) {
        g_eax = 0xC0000023u;             /* STATUS_BUFFER_TOO_SMALL */
        return;
    }
    {
        uint16_t max_len = BRIDGE_MEM16(target_va + 2);
        uint32_t buf_va  = BRIDGE_MEM32(target_va + 4);

        if (!buf_va || len >= max_len) {
            static unsigned warned;
            if (warned++ < 4) {
                fprintf(stderr,
                        "  [KERNEL] NtQuerySymbolicLinkObject: buffer 0x%08X "
                        "max=%u cannot hold %u bytes; returning "
                        "STATUS_BUFFER_TOO_SMALL\n",
                        buf_va, (unsigned)max_len, (unsigned)len + 1);
                fflush(stderr);
            }
            g_eax = 0xC0000023u;         /* STATUS_BUFFER_TOO_SMALL */
            return;
        }
        memcpy(XBOX_TO_NATIVE(buf_va), target, len + 1);
        BRIDGE_MEM16(target_va) = len;
    }
    g_eax = STATUS_SUCCESS;
}

/* ── IoCreateFile (ordinal 67, 10 args = 40 bytes) ────── */
static void bridge_IoCreateFile(void)
{
    /* Same as NtCreateFile with an extra Options arg at the end */
    uint32_t handle_va   = STACK_ARG(0);
    uint32_t access      = STACK_ARG(1);
    uint32_t obj_attrs   = STACK_ARG(2);
    uint32_t iostatus    = STACK_ARG(3);
    uint32_t file_attrs  = STACK_ARG(5);
    uint32_t share       = STACK_ARG(6);
    uint32_t disposition = STACK_ARG(7);
    uint32_t options     = STACK_ARG(8);

    g_eax = (uint32_t)bridge_create_file_impl(
        handle_va, access, obj_attrs, iostatus,
        file_attrs, share, disposition, options, 0);
}

/* -- NtDeviceIoControlFile (ordinal 196, 10 args = 40 bytes) ----
 *
 * NTSTATUS NtDeviceIoControlFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID,
 *                                PIO_STATUS_BLOCK, ULONG IoControlCode,
 *                                PVOID In, ULONG InLen,
 *                                PVOID Out, ULONG OutLen);
 */
#define IOCTL_DISK_GET_DRIVE_GEOMETRY 0x00070000u
#define IOCTL_DISK_GET_PARTITION_INFO 0x00074004u

/* The retail hard disk, in the units DISK_GEOMETRY reports. Deliberately the
 * same geometry kernel_path.c writes into the partition table it synthesises,
 * so a title that reads both sees one disk rather than two. */
#define XBOX_DISK_BYTES_PER_SECTOR   512u
#define XBOX_DISK_SECTORS_PER_TRACK  63u
#define XBOX_DISK_TRACKS_PER_CYL     255u
#define XBOX_DISK_CYLINDERS          1216u    /* ~10 GB, a retail 8 GB drive */

static void bridge_NtDeviceIoControlFile(void)
{
    uint32_t handle  = STACK_ARG(0);
    uint32_t ios_va  = STACK_ARG(4);
    uint32_t ioctl   = STACK_ARG(5);
    uint32_t out_va  = STACK_ARG(8);
    uint32_t out_len = STACK_ARG(9);

    /* IOCTLs aimed at the DVD device (see bridge_is_cdrom_device).
     *
     * These are the media check: the title asks the drive to confirm a disc is
     * present and that it is the one it expects. There is no drive here and no
     * disc to describe, so the honest answer is the one that lets the title
     * proceed -- the alternative is STATUS_NOT_SUPPORTED, which it reads as a
     * failed check and answers with HalReturnToFirmware.
     *
     * Reported rather than silent: which codes a title sends is the useful
     * fact when the check still fails, and guessing at them from documentation
     * is how this layer accumulates handlers for IOCTLs nothing ever sends. The
     * output buffer is zeroed, so a title that reads a result field back sees a
     * defined value instead of whatever was on its heap. */
    if (handle == BRIDGE_CDROM_HANDLE) {
        uint32_t in_va  = STACK_ARG(6);
        uint32_t in_len = STACK_ARG(7);

        /* The media check arrives as a SCSI pass-through, so the answer the
         * title reads is not the IOCTL's output buffer -- that is NULL here,
         * with length zero -- but the DataBuffer the request points at.
         * Returning STATUS_SUCCESS alone leaves that buffer as the title
         * zeroed it, which it reads as a failed check; DDS9 retries five
         * times and then exits through HalReturnToFirmware.
         *
         * SCSI_PASS_THROUGH_DIRECT, 32-bit layout, 44 bytes:
         *   0 Length(USHORT)  2 ScsiStatus  3 PathId  4 TargetId  5 Lun
         *   6 CdbLength  7 SenseInfoLength  8 DataIn
         *   12 DataTransferLength  16 TimeOutValue  20 DataBuffer
         *   24 SenseInfoOffset  28 Cdb[16] */
        if (in_va && in_len >= 44 && BRIDGE_MEM8(in_va + 28) == 0x5A) {
            uint32_t data_va  = BRIDGE_MEM32(in_va + 20);
            uint32_t data_len = BRIDGE_MEM32(in_va + 12);
            uint32_t page     = BRIDGE_MEM8(in_va + 30) & 0x3F;

            fprintf(stderr, "  [FILE] DVD MODE SENSE(10) page 0x%02X, "
                            "%u bytes -> authentication page\n", page, data_len);

            if (data_va && data_len) {
                uint32_t i;
                for (i = 0; i < data_len; i++)
                    BRIDGE_MEM8(data_va + i) = 0;

                /* An 8-byte MODE SENSE(10) parameter header, then the page.
                 * The three bytes that matter are named by the title's own
                 * validation at guest 0x0021EA56-0x0021EA6D, which is the only
                 * specification of this page there is: byte 11 must be exactly
                 * 1, and bytes 10 and 12 must both be non-zero. Anything else
                 * is read as "not the expected disc". */
                if (data_len >= 2) {
                    BRIDGE_MEM8(data_va + 0) = 0;
                    BRIDGE_MEM8(data_va + 1) = 26;   /* mode data length */
                }
                if (data_len >= 10) {
                    BRIDGE_MEM8(data_va + 8) = 0x3E; /* page code */
                    BRIDGE_MEM8(data_va + 9) = 18;   /* page length */
                }
                if (data_len >= 13) {
                    BRIDGE_MEM8(data_va + 10) = 1;   /* non-zero */
                    BRIDGE_MEM8(data_va + 11) = 1;   /* exactly 1 */
                    BRIDGE_MEM8(data_va + 12) = 1;   /* non-zero */
                }
            }

            BRIDGE_MEM8(in_va + 2) = 0;              /* ScsiStatus = GOOD */
            bridge_write_iostatus(ios_va, 0, in_len);
            g_eax = 0;
            return;
        }

        /* Any other command sent as IOCTL_SCSI_PASS_THROUGH_DIRECT (READ DVD
         * STRUCTURE, INQUIRY, ...) is answered the same way: the drive reports
         * GOOD and the DataBuffer holds defined bytes, not what the title's
         * heap happened to contain. There is no disc to describe, so the
         * contents are zero. */
        if (ioctl == 0x4D014u && in_va && in_len >= 44) {
            uint32_t data_va  = BRIDGE_MEM32(in_va + 20);
            uint32_t data_len = BRIDGE_MEM32(in_va + 12);
            uint32_t i;

            fprintf(stderr, "  [FILE] DVD SCSI command 0x%02X, %u bytes "
                            "-> zeroed\n", BRIDGE_MEM8(in_va + 28), data_len);
            if (data_va)
                for (i = 0; i < data_len; i++)
                    BRIDGE_MEM8(data_va + i) = 0;
            BRIDGE_MEM8(in_va + 2) = 0;              /* ScsiStatus = GOOD */
            bridge_write_iostatus(ios_va, 0, in_len);
            g_eax = 0;
            return;
        }

        fprintf(stderr, "  [FILE] DVD device IOCTL 0x%X (in=%u out=%u) "
                        "-> STATUS_SUCCESS\n", ioctl, in_len, out_len);
        if (out_va && out_len) {
            uint32_t i;
            for (i = 0; i < out_len; i++)
                BRIDGE_MEM8(out_va + i) = 0;
        }
        bridge_write_iostatus(ios_va, 0, out_len);
        g_eax = 0;
        return;
    }

    if (ioctl == IOCTL_DISK_GET_DRIVE_GEOMETRY) {
        /* DISK_GEOMETRY: Cylinders (LARGE_INTEGER), MediaType,
         * TracksPerCylinder, SectorsPerTrack, BytesPerSector -- 24 bytes. */
        if (!out_va || out_len < 24) {
            bridge_write_iostatus(ios_va, 0xC0000023u, 0); /* BUFFER_TOO_SMALL */
            g_eax = 0xC0000023u;
            return;
        }
        BRIDGE_MEM32(out_va +  0) = XBOX_DISK_CYLINDERS;
        BRIDGE_MEM32(out_va +  4) = 0;
        BRIDGE_MEM32(out_va +  8) = 0x0B;      /* FixedMedia */
        BRIDGE_MEM32(out_va + 12) = XBOX_DISK_TRACKS_PER_CYL;
        BRIDGE_MEM32(out_va + 16) = XBOX_DISK_SECTORS_PER_TRACK;
        BRIDGE_MEM32(out_va + 20) = XBOX_DISK_BYTES_PER_SECTOR;
        bridge_write_iostatus(ios_va, 0, 24);
        g_eax = 0;
        return;
    }

    if (ioctl == IOCTL_DISK_GET_PARTITION_INFO) {
        /* PARTITION_INFORMATION: StartingOffset and PartitionLength as
         * LARGE_INTEGERs, then HiddenSectors, PartitionNumber, and three
         * bytes of type/flags -- 32 bytes. The length is the image's own
         * size, which kernel_path.c set from the partition table. */
        HANDLE h = bridge_resolve_handle(STACK_ARG(0));
        LARGE_INTEGER size;

        if (!out_va || out_len < 32) {
            bridge_write_iostatus(ios_va, 0xC0000023u, 0);
            g_eax = 0xC0000023u;
            return;
        }
        size.QuadPart = 0;
        if (h && h != INVALID_HANDLE_VALUE)
            GetFileSizeEx(h, &size);
        BRIDGE_MEM32(out_va +  0) = 0;                       /* StartingOffset */
        BRIDGE_MEM32(out_va +  4) = 0;
        BRIDGE_MEM32(out_va +  8) = (uint32_t)size.LowPart;  /* PartitionLength */
        BRIDGE_MEM32(out_va + 12) = (uint32_t)size.HighPart;
        BRIDGE_MEM32(out_va + 16) = 0;                       /* HiddenSectors  */
        BRIDGE_MEM32(out_va + 20) = 1;                       /* PartitionNumber*/
        BRIDGE_MEM32(out_va + 24) = 0x00010106u;             /* type/boot/recog */
        BRIDGE_MEM32(out_va + 28) = 0;
        bridge_write_iostatus(ios_va, 0, 32);
        g_eax = 0;
        return;
    }

    fprintf(stderr, "  [FILE] NtDeviceIoControlFile(0x%X) - unhandled\n", ioctl);
    bridge_write_iostatus(ios_va, 0xC00000BBu, 0);
    g_eax = 0xC00000BBu; /* STATUS_NOT_SUPPORTED */
}

/* ── NtFsControlFile (ordinal 200, 10 args = 40 bytes) ──── */
static void bridge_NtFsControlFile(void)
{
    uint32_t fsctl = STACK_ARG(5);
    uint32_t ios_va = STACK_ARG(4);
    fprintf(stderr, "  [FILE] NtFsControlFile(0x%X) - stub\n", fsctl);
    bridge_write_iostatus(ios_va, 0xC00000BBu, 0);
    g_eax = 0xC00000BBu;
}

/* ── NtCreateDirectoryObject (ordinal 188) ──────────────── */
static void bridge_NtCreateDirectoryObject(void)
{
    /* Return STATUS_SUCCESS with a fake handle */
    uint32_t handle_ptr = STACK_ARG(0);
    if (handle_ptr) BRIDGE_MEM32(handle_ptr) = 0xBEEF0010;
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* IoCreateSymbolicLink (ordinal 67, 2 args)
 *
 * Was a bare "return STATUS_SUCCESS": the title was told its link existed and
 * nothing recorded it. Titles mount their own drive letters this way --
 * Wreckless links \??\Z: to \Device\Harddisk0\Partition1\ and then loads
 * every asset through z:\ -- so dropping the link left xbox_translate_path
 * applying the generic "Z: is the cache partition" rule, and every asset open
 * failed with ERROR_FILE_NOT_FOUND a whole boot later.
 *
 * Both arguments are guest ANSI_STRINGs whose Buffer field holds a guest VA,
 * so passing the structs straight through would have xbox_copy_ansi read a
 * 32-bit guest address as a 64-bit host pointer. Rebuild them by hand, the way
 * bridge_RtlEqualString does.
 */
static void bridge_IoCreateSymbolicLink(void)
{
    uint32_t link_va   = STACK_ARG(0);
    uint32_t target_va = STACK_ARG(1);
    XBOX_ANSI_STRING link, target;

    if (!link_va) {
        g_eax = 0xC000000Du;  /* STATUS_INVALID_PARAMETER */
        return;
    }
    link.Length        = BRIDGE_MEM16(link_va + 0);
    link.MaximumLength = BRIDGE_MEM16(link_va + 2);
    link.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(link_va + 4));

    if (target_va) {
        target.Length        = BRIDGE_MEM16(target_va + 0);
        target.MaximumLength = BRIDGE_MEM16(target_va + 2);
        target.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(target_va + 4));
    } else {
        target.Length = target.MaximumLength = 0;
        target.Buffer = NULL;
    }

    g_eax = (uint32_t)xbox_IoCreateSymbolicLink(&link,
                                                target_va ? &target : NULL);
}

/* ── ObReferenceObjectByHandle (ordinal 246) ─────────────── */
static void bridge_ObReferenceObjectByHandle(void)
{
    /* Xbox: NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, PVOID ObjectType, PVOID* Object)
     * 3 args (not 6 like Windows NT) */
    uint32_t handle = STACK_ARG(0);
    uint32_t obj_type = STACK_ARG(1);
    uint32_t object_ptr = STACK_ARG(2);
    /* Threads have a guest object (see thobj_alloc); -2 is NtCurrentThread. */
    uint32_t thread = handle == 0xFFFFFFFEu ? thobj_current()
                                            : thobj_from_token(handle);

    (void)obj_type;
    if (thread) {
        thobj_ref(thread);
        if (object_ptr) BRIDGE_MEM32(object_ptr) = thread;
        g_eax = 0;
        return;
    }
    /* Other objects still have no guest body. */
    if (object_ptr) BRIDGE_MEM32(object_ptr) = 0;
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* ── RtlRaiseException (ordinal 302) ─────────────────────
 * VOID RtlRaiseException(PEXCEPTION_RECORD ExceptionRecord)
 *
 * Called by CRT / SEH code to raise structured exceptions.
 * On Xbox this triggers the kernel exception dispatcher.
 * For recompilation, we log and continue (no real SEH dispatch yet).
 */
static void bridge_RtlRaiseException(void)
{
    uint32_t record_ptr = STACK_ARG(0);
    uint32_t code = record_ptr ? BRIDGE_MEM32(record_ptr) : 0;

    static int raise_count = 0;
    raise_count++;
    if (raise_count <= 10) {
        fprintf(stderr, "  [KERNEL] RtlRaiseException: record=0x%08X code=0x%08X (#%d)\n",
                record_ptr, code, raise_count);
        fflush(stderr);
    }

    /* Handle float exceptions by clearing the FPU status.
     *
     * On the real Xbox, RtlRaiseException dispatches through the SEH chain.
     * For float exceptions (0xC0000090-0xC0000096), the CRT exception handler
     * clears the x87/SSE status word and continues execution. Without clearing,
     * the caller re-checks the FPU status, sees the exception still pending,
     * and re-raises in an infinite loop.
     *
     * _clearfp() clears both x87 and SSE exception flags on Windows x64.
     */
    if (code >= 0xC0000090u && code <= 0xC0000096u) {
        _clearfp();
    }

    g_eax = 0;
}

/* ── MmMapIoSpace (ordinal 177) ──────────────────────────
 * PVOID MmMapIoSpace(ULONG_PTR PhysicalAddress, ULONG NumberOfBytes, ULONG Protect)
 *
 * Maps physical I/O memory (GPU registers, etc.) into virtual address space.
 * Allocate from Xbox heap so the returned pointer is a valid Xbox VA.
 */
static void bridge_MmMapIoSpace(void)
{
    uint32_t phys_addr = STACK_ARG(0);
    uint32_t num_bytes = STACK_ARG(1);
    uint32_t protect = STACK_ARG(2);
    uint32_t xbox_va = xbox_HeapAlloc(num_bytes, 4096);

    fprintf(stderr, "  [KERNEL] MmMapIoSpace: phys=0x%08X size=%u → Xbox VA 0x%08X\n",
            phys_addr, num_bytes, xbox_va);
    fflush(stderr);

    g_eax = xbox_va;
}

/* ── MmPersistContiguousMemory (ordinal 178) ─────────────
 * VOID MmPersistContiguousMemory(PVOID BaseAddress, ULONG NumberOfBytes, BOOLEAN Persist)
 *
 * Marks contiguous memory as persistent across reboots (for save data).
 * No-op for recompilation.
 */
static void bridge_MmPersistContiguousMemory(void)
{
    /* No-op stub */
    g_eax = 0;
}

/* ── Generic fallback for simple value-only functions ────── */
static void bridge_generic_stub(void)
{
    /* Success-returning stub for functions whose callers only check for 0.
     * Deliberately silent: the caller (kernel_thunk_dispatch) warns for
     * ordinals with no bridge at all, which is the case worth hearing about. */
    g_eax = 0;
}


/* ══════════════════════════════════════════════════════════════════════════
 * Wrappers for the ordinals Halo 2276's thunk table binds but the bridge did
 * not route. Every one of these already had a working xbox_* implementation in
 * src/kernel/*.c; only the wrapper that moves arguments off the simulated stack
 * was missing, so each call was silently a no-op returning 0.
 *
 * Guest pointers go through XBOX_TO_NATIVE, which maps NULL to NULL. Scalars
 * pass straight through. Handles are tokens, not host HANDLEs, so they go
 * through bridge_resolve_handle / bridge_write_handle.
 * ══════════════════════════════════════════════════════════════════════════ */

/* ── AvGetSavedDataAddress (ordinal 1, void) */
static void bridge_AvGetSavedDataAddress(void)
{
    g_eax = (uint32_t)xbox_AvGetSavedDataAddress();
}

/* ── AvSendTVEncoderOption (ordinal 2, 4 args) */
static void bridge_AvSendTVEncoderOption(void)
{
    xbox_AvSendTVEncoderOption(XBOX_TO_NATIVE(STACK_ARG(0)),
                               STACK_ARG(1), STACK_ARG(2),
                               (PULONG)XBOX_TO_NATIVE(STACK_ARG(3)));
    g_eax = 0;
}

/* ── ExFreePool (ordinal 17, 1 arg)
 * Was resolving to a DATA address before the kernel_data_va_for_ordinal fix,
 * so the title was calling into kernel data. Even after that it was an
 * unbridged no-op, which leaks every pool block the title ever frees.
 *
 * Deliberately does NOT call xbox_ExFreePool: that one HeapFrees its argument
 * on the host heap, but every pool block reaches the title as a guest VA from
 * xbox_HeapAlloc, so only the guest heap can release it. xbox_HeapFree answers
 * through the block table and takes the raw 32-bit guest VA. */
static void bridge_ExFreePool(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* ── IoCreateDevice (ordinal 65, 6 args) ────────────────
 *
 * NTSTATUS IoCreateDevice(PDRIVER_OBJECT DriverObject,
 *                         ULONG DeviceExtensionSize,
 *                         PANSI_STRING DeviceName,
 *                         DEVICE_TYPE DeviceType,
 *                         BOOLEAN Exclusive,
 *                         PDEVICE_OBJECT *DeviceObject);
 *
 * Deliberately does NOT call xbox_IoCreateDevice. That one allocates from the
 * host heap and writes a 64-bit native pointer through this 4-byte guest
 * out-parameter -- the memory-model mismatch the NOT ROUTED note below
 * describes. The object has to live in guest memory because the caller
 * immediately walks it, so allocate it there.
 *
 * Leaving the ordinal unbridged was not the safe option it looked like: the
 * unresolved thunk returns 0, which is STATUS_SUCCESS, so the title proceeds
 * with a NULL device. Wreckless reads DeviceExtension from it and `rep stosd`s
 * DeviceExtensionSize bytes through the NULL, erasing the fake TIB at guest
 * VA 0. The crash surfaced in SetLastError, thousands of calls later.
 *
 * Layout is the Xbox DEVICE_OBJECT: Flags at 0x14, DeviceExtension at 0x18,
 * DeviceType at 0x1C, StackSize at 0x1D, header 0x38 bytes. Only the fields a
 * title actually reads are filled; the rest is zero, which is what a freshly
 * created device object holds anyway.
 */
#define XBOX_DEVICE_OBJECT_SIZE 0x38u

static void bridge_IoCreateDevice(void)
{
    uint32_t extension_size = STACK_ARG(1);
    uint32_t device_type    = STACK_ARG(3);
    uint32_t out_va         = STACK_ARG(5);
    uint32_t object_va;

    if (!out_va) {
        g_eax = 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
        return;
    }

    object_va = xbox_HeapAlloc(XBOX_DEVICE_OBJECT_SIZE + extension_size, 16);
    if (!object_va) {
        g_eax = 0xC000009Au;   /* STATUS_INSUFFICIENT_RESOURCES */
        return;
    }

    memset(XBOX_TO_NATIVE(object_va), 0,
           XBOX_DEVICE_OBJECT_SIZE + extension_size);
    BRIDGE_MEM16(object_va + 0x02) = (uint16_t)XBOX_DEVICE_OBJECT_SIZE;
    BRIDGE_MEM32(object_va + 0x04) = 1;                 /* ReferenceCount   */
    BRIDGE_MEM32(object_va + 0x08) = STACK_ARG(0);      /* DriverObject     */
    BRIDGE_MEM32(object_va + 0x18) =                    /* DeviceExtension  */
        extension_size ? object_va + XBOX_DEVICE_OBJECT_SIZE : 0;
    BRIDGE_MEM8(object_va + 0x1C)  = (uint8_t)device_type;
    BRIDGE_MEM8(object_va + 0x1D)  = 1;                 /* StackSize        */

    BRIDGE_MEM32(out_va) = object_va;
    g_eax = 0;                                          /* STATUS_SUCCESS   */
}

/* ── KeCancelTimer (ordinal 97, 1 arg)
 * BOOLEAN KeCancelTimer(PKTIMER Timer) -- returns whether it was set. */
static void bridge_KeCancelTimer(void)
{
/* Both halves: the shadow object this runtime keeps, and the firing
     * table above, or a cancelled timer keeps calling its DPC. */
    uint32_t timer_va = STACK_ARG(0);
    int armed = xbox_kernel_cancel_timer(timer_va);
    g_eax = (uint32_t)xbox_KeCancelTimer(XBOX_TO_NATIVE(timer_va)) || armed;
}

/* ── KeDisconnectInterrupt (ordinal 100, 1 arg) */
static void bridge_KeDisconnectInterrupt(void)
{
    g_eax = (uint32_t)xbox_KeDisconnectInterrupt(
        (PXBOX_KINTERRUPT)XBOX_TO_NATIVE(STACK_ARG(0)));
}

/* ── KeSetBasePriorityThread (ordinal 143, 2 args) */
/* KeQueryBasePriorityThread (ordinal 124, 1 arg).
 *
 * The thread argument is a guest KTHREAD (thobj_alloc's object, which XAPI's
 * SetThreadPriority gets from ObReferenceObjectByHandle), not a host handle.
 * Its host thread is the caller's own, or the handle the KE shadow keeps for
 * the object (workers at spawn, the main thread in thobj_current). Passed on
 * as a handle, as it used to be, the call failed on Windows and every guest
 * thread ran at normal priority: SSX 3's raised sound threads then lost the
 * one guest core to its main thread and the music crackled.
 * Only where the host makes a time-critical thread run alone, though
 * (xbox_GuestPriorityOn): elsewhere a title that locks by priority loses
 * the lock and the value it reads back sends it round a loop.
 * With guest_sched the guest CPU is what makes it run alone: the value is
 * kept there, by the object, and the host threads are left alone. */
static HANDLE bridge_thread_host(uint32_t thread_va)
{
    if (!thread_va || !xbox_GuestPriorityOn())
        return NULL;
    if (thread_va == g_thread_obj_va)
        return GetCurrentThread();
    return ke_shadow_lookup(thread_va);
}

static void bridge_KeQueryBasePriorityThread(void)
{
    HANDLE host;

    if (xbox_GuestSchedOn()) {
        g_eax = (uint32_t)xbox_GuestSchedQueryBase(STACK_ARG(0));
        return;
    }
    host = bridge_thread_host(STACK_ARG(0));
    g_eax = host ? (uint32_t)xbox_KeQueryBasePriorityThread(host) : 0;
}

static void bridge_KeSetBasePriorityThread(void)
{
    HANDLE host;

    if (xbox_GuestSchedOn()) {
        g_eax = (uint32_t)xbox_GuestSchedSetBase(STACK_ARG(0), (LONG)STACK_ARG(1));
        return;
    }
    host = bridge_thread_host(STACK_ARG(0));

    g_eax = host ? (uint32_t)xbox_KeSetBasePriorityThread(
                       host, (LONG)STACK_ARG(1))
                 : 0;
}

/* ── KeStallExecutionProcessor (ordinal 151, 1 arg) */
static void bridge_KeStallExecutionProcessor(void)
{
    xbox_KeStallExecutionProcessor(STACK_ARG(0));
    g_eax = 0;
}

/* ── MmLockUnlockBufferPages (ordinal 175, 3 args) */
static void bridge_MmLockUnlockBufferPages(void)
{
    xbox_MmLockUnlockBufferPages(XBOX_TO_NATIVE(STACK_ARG(0)),
                                 STACK_ARG(1), (BOOLEAN)STACK_ARG(2));
    g_eax = 0;
}

/* ── MmQueryAllocationSize (ordinal 180, 1 arg)
 *
 * Answered from the guest heap's block table, NOT from xbox_MmQueryAllocationSize.
 * That one calls VirtualQuery, which on a translated guest address reports the
 * size of the whole 64 MB guest mapping -- a confidently wrong answer where the
 * title expects the size of the block it allocated. This is the memory-model
 * check the parked-bridge list below asks for, done: the question is about
 * guest memory, so only the guest allocator can answer it.
 */
static void bridge_MmQueryAllocationSize(void)
{
    /* Contiguous blocks live in their own arena now; ask it first. */
    uint32_t va = STACK_ARG(0);
    uint32_t n = xbox_ContiguousBlockSize(va);

    g_eax = n ? n : xbox_HeapBlockSize(va);
}

/* ── NtCreateMutant (ordinal 192, 3 args) */
static void bridge_NtCreateMutant(void)
{
    uint32_t handle_va = STACK_ARG(0);
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_ANSI_STRING name;
    HANDLE h = NULL;
    NTSTATUS st;

    bridge_build_oa(STACK_ARG(1), &oa, &name);
    st = xbox_NtCreateMutant(&h, STACK_ARG(1) ? &oa : NULL,
                             (BOOLEAN)STACK_ARG(2));
    if (st >= 0 && handle_va) bridge_write_handle(handle_va, h);
    g_eax = (uint32_t)st;
}

/* ── NtReleaseMutant (ordinal 221, 2 args)
 *
 * NTSTATUS NtReleaseMutant(HANDLE MutantHandle, PLONG PreviousCount);
 *
 * The partner of NtCreateMutant above, and routing one without the other is a
 * deadlock generator: the create succeeds, the release silently does nothing,
 * and the mutex stays held forever by a thread that has already exited.
 *
 * That is what the Xbox Dashboard's audio streaming did. Each ambient WAV gets
 * five events, a worker thread and a mutant; the worker finished, failed to
 * release, and terminated. The next attempt could not take the mutex, so the
 * dashboard reopened the same file and spawned another worker with another
 * 512 KB stack, forever -- visible only as a heap that climbed and a tick that
 * never returned.
 *
 * Memory model: a handle token in, an optional 4-byte LONG out through a guest
 * address. Nothing allocates, frees, or hands back a host pointer.
 */
static void bridge_NtReleaseMutant(void)
{
    uint32_t count_va = STACK_ARG(1);

    g_eax = (uint32_t)xbox_NtReleaseMutant(
        bridge_resolve_handle(STACK_ARG(0)),
        count_va ? (PLONG)XBOX_TO_NATIVE(count_va) : NULL);
}

/* -- NtSuspendThread (ordinal 231, 2 args) --------------------------------
 *
 * NTSTATUS NtSuspendThread(HANDLE ThreadHandle, PULONG PreviousSuspendCount);
 *
 * The implementation was already here and only the dispatch entry was missing,
 * which is worse than an outright stub: the call returned 0, so a thread that
 * parked itself believed it had stopped and carried straight on. Wreckless
 * does that on a worker, and the "suspended" thread spun through 289 million
 * kernel calls while the title thought it was idle.
 */
/* With guest_sched, the guest thread object another guest thread's suspend
 * or resume names (a handle, or the KTHREAD for the Ke forms): the guest
 * CPU counts it (xbox_GuestSchedSuspend). 0 for the caller itself (*self
 * set), which parks on the host as before, and for anything that is not a
 * thread. */
static uint32_t bridge_sched_target(uint32_t arg, int *self)
{
    uint32_t obj;

    *self = 0;
    if (!xbox_GuestSchedOn() && !xbox_GuestDetOn())
        return 0;
    if (arg == 0xFFFFFFFEu) {
        *self = 1;
        return 0;
    }
    obj = thobj_from_token(arg);
    if (!obj) {
        thobj_lock();
        if (thobj_slot(arg) >= 0)
            obj = arg;
        thobj_unlock();
    }
    if (obj && obj == g_thread_obj_va) {
        *self = 1;
        return 0;
    }
    return obj;
}

/* A self-suspend parks on the host for as long as another thread wants: the
 * guest CPU let go of at the call is free for any level meanwhile. In the
 * deterministic ring it is counted and parks there instead (a host suspend
 * would keep the token): 1 then, with *prev the count before. */
static int bridge_sched_self_suspend(int self, ULONG *prev)
{
    if (self && xbox_GuestDetThread())
        return xbox_GuestDetSuspendSelf(prev);
    if (self)
        xbox_GuestCpuBlocked();
    return 0;
}

/* A resume the guest CPU cannot tie to a guest thread goes to the host.
 * Under guest_sched, if it was meant for a thread created suspended, that
 * thread stays held at its join (and says so after 5 s); name the handle
 * once so the hang has a cause in the log. Without guest_sched the start
 * gate (thobj_gate_count) has taken every resume it could tie to one. */
static void bridge_sched_resume_unknown(uint32_t arg, int self)
{
    static volatile LONG said;

    if (!xbox_GuestSchedOn() || self || InterlockedExchange(&said, 1))
        return;
    fprintf(stderr, "[GUEST] resume of 0x%08x, which is not a guest thread"
            " object or handle: the host resumes it (first only)\n", arg);
}

/* RECOMP_TRACE=suspend (kernel_suspend_trace.c): the host path's previous
 * count, which the call writes to the guest only when it asked for it.
 * Read through a local only with the trace on, so stock passes the guest's
 * pointer as before. */
static NTSTATUS bridge_host_suspend(int kind, uint32_t arg, uint32_t count_va)
{
    HANDLE h = bridge_resolve_handle(arg);
    PULONG out = count_va ? (PULONG)XBOX_TO_NATIVE(count_va) : NULL;
    ULONG prev = 0;
    NTSTATUS st;

    if (!xbox_SuspendTraceOn())
        return kind ? xbox_NtResumeThread(h, out) : xbox_NtSuspendThread(h, out);
    st = kind ? xbox_NtResumeThread(h, &prev) : xbox_NtSuspendThread(h, &prev);
    if (st == STATUS_SUCCESS && out)
        *out = prev;
    xbox_SuspendTraceNote(kind, arg, st, prev);
    return st;
}

static void bridge_NtSuspendThread(void)
{
    uint32_t count_va = STACK_ARG(1);
    int self;
    uint32_t obj = bridge_sched_target(STACK_ARG(0), &self);
    ULONG prev = 0;

    if ((obj && xbox_GuestSchedSuspend(obj, 1, &prev))
            || thobj_gate_count(thobj_target(STACK_ARG(0)), 1, &prev)) {
        if (count_va)
            BRIDGE_MEM32(count_va) = prev;
        xbox_SuspendTraceNote(0, STACK_ARG(0), STATUS_SUCCESS, prev);
        g_eax = 0;
        return;
    }
    if (self) {
        /* Noted before the park, since a self-suspend returns only once
         * resumed; a running thread's previous count is 0. */
        xbox_SuspendTraceNote(0, 0xFFFFFFFEu, STATUS_SUCCESS, 0);
        if (!bridge_sched_self_suspend(self, &prev))
            g_eax = (uint32_t)xbox_NtSuspendThread(
                bridge_resolve_handle(STACK_ARG(0)),
                count_va ? (PULONG)XBOX_TO_NATIVE(count_va) : NULL);
        else {
            if (count_va)
                BRIDGE_MEM32(count_va) = prev;
            g_eax = 0;
        }
        return;
    }
    g_eax = (uint32_t)bridge_host_suspend(0, STACK_ARG(0), count_va);
}

/* ── NtResumeThread (ordinal 224, 2 args) */
static void bridge_NtResumeThread(void)
{
    int self;
    uint32_t obj = bridge_sched_target(STACK_ARG(0), &self);
    ULONG prev = 0;

    if ((obj && xbox_GuestSchedSuspend(obj, -1, &prev))
            || thobj_gate_count(thobj_target(STACK_ARG(0)), -1, &prev)) {
        if (STACK_ARG(1))
            BRIDGE_MEM32(STACK_ARG(1)) = prev;
        xbox_SuspendTraceNote(1, STACK_ARG(0), STATUS_SUCCESS, prev);
        g_eax = 0;
        return;
    }
    if (!obj)
        bridge_sched_resume_unknown(STACK_ARG(0), self);
    g_eax = (uint32_t)bridge_host_suspend(1, STACK_ARG(0), STACK_ARG(1));
}

/* ── ObfDereferenceObject (ordinal 250, fastcall: object in ecx)
 * Not STACK_ARG(0). Xbox uses __fastcall here, so the argument never reaches
 * the stack and the arg-size entry is 0. Reading it off the stack would
 * dereference whatever the caller happened to leave there. */
static void bridge_ObfDereferenceObject(void)
{
    thobj_unref(g_ecx);   /* no-op unless ecx is a thread object */
    xbox_ObfDereferenceObject(XBOX_TO_NATIVE(g_ecx));
    g_eax = 0;
}

/* ══════════════════════════════════════════════════════════════════════════
 * More wrappers for xbox_* implementations that had no route. Same rule as
 * the block above: each one was checked against the memory-model bar --
 * reads/writes only happen at caller-supplied guest addresses, XBOX_TO_NATIVE
 * maps guest NULL to host NULL, and none of them allocates, frees, or hands
 * back a host pointer. Any exception is noted in place.
 * ══════════════════════════════════════════════════════════════════════════ */

/* ── ObfReferenceObject (ordinal 251, fastcall: object in ecx)
 * Mirror of 250. Xbox uses __fastcall here too, so the argument never reaches
 * the stack and the arg-size entry is 0; reading it off the stack would
 * dereference whatever the caller happened to leave there. */
static void bridge_ObfReferenceObject(void)
{
    thobj_ref(g_ecx);     /* no-op unless ecx is a thread object */
    xbox_ObfReferenceObject(XBOX_TO_NATIVE(g_ecx));
    g_eax = 0;
}

/* ── HalReadSMBusValue / HalWriteSMBusValue (ordinals 45 / 50, 4 args)
 *
 * The SMC side of the AV-pack / temperature queries titles make at init.
 * Unrouted they read 0 -- "no AV pack connected" -- which made D3D pick the
 * lowest common denominator display mode and 40C sensors read as 0C.
 *
 * HalReadSMBusValue writes one ULONG through a caller-supplied DataValue and
 * nothing else; HalWriteSMBusValue is all scalars. Both are the safe kind the
 * note below names.
 */
static void bridge_HalReadSMBusValue(void)
{
    uint32_t data_va = STACK_ARG(3);

    g_eax = (uint32_t)xbox_HalReadSMBusValue(
        (UCHAR)STACK_ARG(0), (UCHAR)STACK_ARG(1),
        (BOOLEAN)STACK_ARG(2), (PULONG)XBOX_TO_NATIVE(data_va));
}

static void bridge_HalWriteSMBusValue(void)
{
    g_eax = (uint32_t)xbox_HalWriteSMBusValue(
        (UCHAR)STACK_ARG(0), (UCHAR)STACK_ARG(1),
        (BOOLEAN)STACK_ARG(2), STACK_ARG(3));
}

/* ── HalReadWritePCISpace (ordinal 46, 6 args)
 *
 * PCI config space for the NV2A/southbridge; on reads the kernel serves a
 * zeroed buffer, so only a memset at a caller-supplied address happens. */
static void bridge_HalReadWritePCISpace(void)
{
    xbox_HalReadWritePCISpace(
        STACK_ARG(0), STACK_ARG(1), STACK_ARG(2),
        XBOX_TO_NATIVE(STACK_ARG(3)), STACK_ARG(4), (BOOLEAN)STACK_ARG(5));
    g_eax = 0;
}

/* ── HalRequestSoftwareInterrupt / HalClearSoftwareInterrupt (48 / 38, 1 arg)
 * DPC/APC delivery hooks with no interrupt-driven machinery behind them here;
 * both xbox_* versions are documented no-ops. */
static void bridge_HalRequestSoftwareInterrupt(void)
{
    xbox_HalRequestSoftwareInterrupt((KIRQL)STACK_ARG(0));
    g_eax = 0;
}

static void bridge_HalClearSoftwareInterrupt(void)
{
    xbox_HalClearSoftwareInterrupt((KIRQL)STACK_ARG(0));
    g_eax = 0;
}

/* ── ExSaveNonVolatileSetting (ordinal 29, 4 args)
 *
 * The write half of the EEPROM pair whose read side is already routed.
 * xbox_ExSaveNonVolatileSetting logs and returns success without ever reading
 * the Value buffer, so marshalling it across is cosmetic but keeps the write
 * path out of the unknowable-stub category. */
static void bridge_ExSaveNonVolatileSetting(void)
{
    g_eax = (uint32_t)xbox_ExSaveNonVolatileSetting(
        STACK_ARG(0), STACK_ARG(1), XBOX_TO_NATIVE(STACK_ARG(2)),
        STACK_ARG(3));
}

/* ── MmUnmapIoSpace (ordinal 183, 2 args)
 *
 * Deliberately does NOT call xbox_MmUnmapIoSpace: that one VirtualFrees its
 * argument, but the mapping coming back out of bridge_MmMapIoSpace was carved
 * from the guest heap, so only the guest heap can release it. xbox_HeapFree
 * matches against the block table and takes the raw 32-bit guest VA. */
static void bridge_MmUnmapIoSpace(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* ── IoDeleteDevice (ordinal 68, 1 arg)
 *
 * Same memory model as MmUnmapIoSpace: bridge_IoCreateDevice allocates the
 * device object on the guest heap, so deletion has to answer there too --
 * HeapFree (what xbox_IoDeleteDevice calls) would free a pointer that heap
 * never saw. */
static void bridge_IoDeleteDevice(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* ── KeQueryInterruptTime (ordinal 125, void)
 * Returns a 64-bit tick count; the caller reads it as edx:eax, so the high
 * half goes to g_edx exactly like the performance-counter bridges. */
static void bridge_KeQueryInterruptTime(void)
{
    uint64_t t = xbox_KeQueryInterruptTime();

    g_eax = (uint32_t)t;
    g_edx = (uint32_t)(t >> 32);
}

/* ── KeSaveFloatingPointState / KeRestoreFloatingPointState (142 / 139, 1 arg)
 *
 * D3D brackets its fixed-function transform code with these on hardware. Both
 * xbox_* implementations are successful no-ops -- Windows user mode preserves
 * FP state across context switches -- so marshalling is a pass-through of one
 * address. */
static void bridge_KeSaveFloatingPointState(void)
{
    g_eax = (uint32_t)xbox_KeSaveFloatingPointState(
        XBOX_TO_NATIVE(STACK_ARG(0)));
}

static void bridge_KeRestoreFloatingPointState(void)
{
    g_eax = (uint32_t)xbox_KeRestoreFloatingPointState(
        XBOX_TO_NATIVE(STACK_ARG(0)));
}

/* ── NtCreateSemaphore (ordinal 193, 4 args)
 *
 * Handle-shaped twin of NtCreateEvent/NtCreateMutant. The native HANDLE is
 * 8 bytes and the guest slot is 4, so the create goes through a local and the
 * result lands via bridge_write_handle. */
static void bridge_NtCreateSemaphore(void)
{
    uint32_t handle_va = STACK_ARG(0);
    HANDLE h = NULL;
    NTSTATUS st;

    st = xbox_NtCreateSemaphore(
        &h, XBOX_TO_NATIVE(STACK_ARG(1)),
        (LONG)STACK_ARG(2), (LONG)STACK_ARG(3));
    if (st >= 0 && handle_va)
        bridge_write_handle(handle_va, h);
    g_eax = (uint32_t)st;
}

/* ── NtReleaseSemaphore (ordinal 222, 3 args)
 * Handle token in, LONG by value, optional 4-byte PLONG out. */
static void bridge_NtReleaseSemaphore(void)
{
    uint32_t count_va = STACK_ARG(2);

    g_eax = (uint32_t)xbox_NtReleaseSemaphore(
        bridge_resolve_handle(STACK_ARG(0)), (LONG)STACK_ARG(1),
        count_va ? (PLONG)XBOX_TO_NATIVE(count_va) : NULL);
}

/* ── KeAlertThread (ordinal 93, 2 args)
 * Thread passed as an object; resolves through the handle table the way the
 * Nt* thread calls do, degrading to a pass-through for synthetic handles. */
static void bridge_KeAlertThread(void)
{
    g_eax = (uint32_t)xbox_KeAlertThread(
        bridge_resolve_handle(STACK_ARG(0)), (KPROCESSOR_MODE)STACK_ARG(1));
}

/* ── KeWaitForMultipleObjects (ordinal 158, 8 args)
 *
 * KeWaitForSingleObject is routed; the multiple-object sibling was not. Like
 * NtWaitForMultipleObjectsEx, the Objects[] array in guest memory holds 32-bit
 * handle tokens or guest dispatcher-object addresses, so each is resolved
 * before the native wait sees it. */
#define BRIDGE_MAXIMUM_WAIT_OBJECTS 64

static void bridge_KeWaitForMultipleObjects(void)
{
    uint32_t count      = STACK_ARG(0);
    uint32_t objects_va = STACK_ARG(1);
    uint32_t wait_type  = STACK_ARG(2);
    uint32_t alertable  = STACK_ARG(5);   /* 3=WaitReason, 4=WaitMode */
    uint32_t timeout_va = STACK_ARG(6);
    HANDLE handles[BRIDGE_MAXIMUM_WAIT_OBJECTS];
    uint32_t guest_events[BRIDGE_MAXIMUM_WAIT_OBJECTS] = {0};
    int event_types[BRIDGE_MAXIMUM_WAIT_OBJECTS];
    uint32_t i;
    int apc;
    LARGE_INTEGER zero;
    PLARGE_INTEGER timeout;

    if (count == 0) {
        g_eax = (uint32_t)STATUS_INVALID_PARAMETER;
        return;
    }
    apc = bridge_user_apc_pending(STACK_ARG(4), alertable);
    timeout = bridge_user_apc_timeout(apc, timeout_va, &zero);
    if (count > BRIDGE_MAXIMUM_WAIT_OBJECTS)
        count = BRIDGE_MAXIMUM_WAIT_OBJECTS;
    for (i = 0; i < count; i++) {
        uint32_t object = objects_va ? BRIDGE_MEM32(objects_va + i * 4) : 0;
        handles[i] = ke_guest_event_prepare(object, &event_types[i]);
        if (handles[i]) {
            guest_events[i] = object;
        } else {
            handles[i] = thobj_det_wait_handle(object);
            if (!handles[i])
                handles[i] = ke_shadow_lookup(object);
            if (!handles[i])
                handles[i] = bridge_resolve_wait(object);
        }
    }

    g_eax = (uint32_t)xbox_KeWaitForMultipleObjects(
        count, (PVOID *)handles, wait_type,
        STACK_ARG(3), (KPROCESSOR_MODE)STACK_ARG(4),
        (BOOLEAN)alertable, timeout, XBOX_TO_NATIVE(STACK_ARG(7)));

    /* Only a successful wait consumes synchronization events. WaitAny's
     * result selects one member; WaitAll consumes every signalled member. */
    for (i = 0; i < count; i++) {
        if (guest_events[i] && event_types[i] == 1 &&
            ((wait_type == 0 && g_eax == 0) ||
             (wait_type != 0 && g_eax < count && g_eax == i)))
            BRIDGE_MEM32(guest_events[i] + 4) = 0;
    }
    bridge_user_apc_finish(apc);
}

#undef BRIDGE_MAXIMUM_WAIT_OBJECTS

/* ── NtSetSystemTime (ordinal 228, 2 args)
 * Accepts the new time, ignores it, reports the old one through the optional
 * PreviousTime out-parameter (8-byte FILETIME at a guest address). */
static void bridge_NtSetSystemTime(void)
{
    uint32_t prev_va = STACK_ARG(1);

    g_eax = (uint32_t)xbox_NtSetSystemTime(
        XBOX_TO_NATIVE(STACK_ARG(0)),
        prev_va ? (PLARGE_INTEGER)XBOX_TO_NATIVE(prev_va) : NULL);
}

/* ── ObReferenceObjectByName (ordinal 247, 5 args)
 *
 * The ANSI_STRING is rebuilt by hand (native struct has a 64-bit Buffer at
 * offset 8, the guest one a 32-bit Buffer at offset 4) and the Object
 * out-parameter is filled through a local so the 8-byte NULL store lands in a
 * local instead of spilling past a 4-byte guest slot. */
static void bridge_ObReferenceObjectByName(void)
{
    uint32_t name_va   = STACK_ARG(0);
    uint32_t object_va = STACK_ARG(4);
    XBOX_ANSI_STRING name;
    PVOID object_local = NULL;

    if (!name_va) {
        g_eax = (uint32_t)STATUS_INVALID_PARAMETER;
        return;
    }
    name.Length        = BRIDGE_MEM16(name_va);
    name.MaximumLength = BRIDGE_MEM16(name_va + 2);
    name.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(name_va + 4));

    g_eax = (uint32_t)xbox_ObReferenceObjectByName(
        &name, STACK_ARG(1), XBOX_TO_NATIVE(STACK_ARG(2)),
        XBOX_TO_NATIVE(STACK_ARG(3)), &object_local);
    if (object_va)
        BRIDGE_MEM32(object_va) = (uint32_t)(uintptr_t)object_local;
}

/* ── RtlInitUnicodeString (ordinal 290, 2 args)
 *
 * Mirror of the RtlInitAnsiString bridge: the guest UNICODE_STRING is
 * { USHORT Length; USHORT MaximumLength; 32-bit Buffer; } and the Buffer field
 * must carry the guest VA of the source, so the fields are written by hand
 * rather than letting the native xbox_* write a 64-bit host pointer into a
 * 4-byte guest slot. Lengths are in bytes (wide chars x2). */
static void bridge_RtlInitUnicodeString(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);

    if (!dest_va) {
        g_eax = 0;
        return;
    }
    if (src_va) {
        const uint16_t *wp = (const uint16_t *)XBOX_TO_NATIVE(src_va);
        size_t bytes = 0;

        while (wp[bytes / 2])
            bytes += sizeof(uint16_t);
        if (bytes > 0xFFFE)
            bytes = 0xFFFE;
        BRIDGE_MEM16(dest_va + 0) = (uint16_t)bytes;
        BRIDGE_MEM16(dest_va + 2) = (uint16_t)(bytes + sizeof(uint16_t));
        BRIDGE_MEM32(dest_va + 4) = src_va;
    } else {
        BRIDGE_MEM16(dest_va + 0) = 0;
        BRIDGE_MEM16(dest_va + 2) = 0;
        BRIDGE_MEM32(dest_va + 4) = 0;
    }
    g_eax = 0;
}

/* ── RtlTimeFieldsToTime (ordinal 304, 2 args)
 * Counterpart of the routed RtlTimeToTimeFields: reads a XBOX_TIME_FIELDS and
 * writes a LARGE_INTEGER, both at caller-supplied guest addresses. */
static void bridge_RtlTimeFieldsToTime(void)
{
    g_eax = (uint32_t)xbox_RtlTimeFieldsToTime(
        (PXBOX_TIME_FIELDS)XBOX_TO_NATIVE(STACK_ARG(0)),
        (PLARGE_INTEGER)XBOX_TO_NATIVE(STACK_ARG(1)));
}

/* ── PhyGetLinkState (ordinal 252, 1 arg) */
static void bridge_PhyGetLinkState(void)
{
    g_eax = (uint32_t)xbox_PhyGetLinkState((BOOLEAN)STACK_ARG(0));
}

/* ── PhyInitialize (ordinal 253, 2 args) */
static void bridge_PhyInitialize(void)
{
    g_eax = (uint32_t)xbox_PhyInitialize((BOOLEAN)STACK_ARG(0),
                                         XBOX_TO_NATIVE(STACK_ARG(1)));
}

/* ── RtlTimeToTimeFields (ordinal 305, 2 args) */
static void bridge_RtlTimeToTimeFields(void)
{
    xbox_RtlTimeToTimeFields(
        (PLARGE_INTEGER)XBOX_TO_NATIVE(STACK_ARG(0)),
        (PXBOX_TIME_FIELDS)XBOX_TO_NATIVE(STACK_ARG(1)));
    g_eax = 0;
}

/* ── XcSHAInit / XcSHAUpdate / XcSHAFinal (ordinals 335-337) */
static void bridge_XcSHAInit(void)
{
    xbox_XcSHAInit((PXBOX_SHA_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)));
    g_eax = 0;
}

static void bridge_XcSHAUpdate(void)
{
    xbox_XcSHAUpdate((PXBOX_SHA_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)),
                     (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(1)),
                     STACK_ARG(2));
    g_eax = 0;
}

static void bridge_XcSHAFinal(void)
{
    xbox_XcSHAFinal((PXBOX_SHA_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)),
                    (UCHAR*)XBOX_TO_NATIVE(STACK_ARG(1)));
    g_eax = 0;
}

/* ── XcRC4Key / XcRC4Crypt (ordinals 338-339) */
static void bridge_XcRC4Key(void)
{
    xbox_XcRC4Key((PXBOX_RC4_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)),
                  STACK_ARG(1),
                  (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(2)));
    g_eax = 0;
}

static void bridge_XcRC4Crypt(void)
{
    xbox_XcRC4Crypt((PXBOX_RC4_CONTEXT)XBOX_TO_NATIVE(STACK_ARG(0)),
                    STACK_ARG(1),
                    (UCHAR*)XBOX_TO_NATIVE(STACK_ARG(2)));
    g_eax = 0;
}

/* ── XcHMAC (ordinal 340, 7 args) */
static void bridge_XcHMAC(void)
{
    xbox_XcHMAC((const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(0)), STACK_ARG(1),
                (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
                (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(4)), STACK_ARG(5),
                (UCHAR*)XBOX_TO_NATIVE(STACK_ARG(6)));
    g_eax = 0;
}

/* ── XcDESKeyParity (ordinal 346, 2 args) */
static void bridge_XcDESKeyParity(void)
{
    xbox_XcDESKeyParity((PUCHAR)XBOX_TO_NATIVE(STACK_ARG(0)), STACK_ARG(1));
    g_eax = 0;
}

/* ══════════════════════════════════════════════════════════════════════════
 * The rest of the xbox_* implementations that had no route. Each was checked
 * against the memory-model bar: reads or writes only happen at
 * caller-supplied guest addresses, XBOX_TO_NATIVE maps guest NULL to host
 * NULL, and nothing allocates, frees, or hands back a host pointer unless the
 * exception is stated in place. I/O Manager and HAL entries are mostly
 * documented stubs whose whole contract is a return value; the Xc* crypto
 * entries are stubs and guest-buffer operations.
 * ══════════════════════════════════════════════════════════════════════════ */

/* ── DbgBreakPoint (ordinal 5, void) */
static void bridge_DbgBreakPoint(void)
{
    xbox_DbgBreakPoint();
    g_eax = 0;
}

/* ── AvSetSavedDataAddress (ordinal 4, 1 arg) */
static void bridge_AvSetSavedDataAddress(void)
{
    xbox_AvSetSavedDataAddress(STACK_ARG(0));
    g_eax = 0;
}

/* ── HalDisableSystemInterrupt (ordinal 39, 2 args) */
static void bridge_HalDisableSystemInterrupt(void)
{
    xbox_HalDisableSystemInterrupt(STACK_ARG(0), (KIRQL)STACK_ARG(1));
    g_eax = 0;
}

/* ── HalInitiateShutdown (ordinal 360, void)
 * The implementation calls ExitProcess, so this never actually returns. */
static void bridge_HalInitiateShutdown(void)
{
    xbox_HalInitiateShutdown();
    g_eax = 0;
}

/* ── HalIsResetOrShutdownPending (ordinal 358, void) */
static void bridge_HalIsResetOrShutdownPending(void)
{
    g_eax = (uint32_t)xbox_HalIsResetOrShutdownPending();
}

/* ── WRITE_PORT_BUFFER_ULONG / WRITE_PORT_BUFFER_USHORT (334 / 333, 3 args)
 * Port I/O stubs that ignore every argument, so pointers pass through without
 * translation -- nothing dereferences them. */
static void bridge_WRITE_PORT_BUFFER_ULONG(void)
{
    xbox_WRITE_PORT_BUFFER_ULONG((PULONG)(uintptr_t)STACK_ARG(0),
        (PULONG)(uintptr_t)STACK_ARG(1), STACK_ARG(2));
    g_eax = 0;
}

static void bridge_WRITE_PORT_BUFFER_USHORT(void)
{
    xbox_WRITE_PORT_BUFFER_USHORT((PUSHORT)(uintptr_t)STACK_ARG(0),
        (PUSHORT)(uintptr_t)STACK_ARG(1), STACK_ARG(2));
    g_eax = 0;
}

/* ── I/O Manager stubs (ordinals 61, 62, 69, 73, 74, 79, 81-87, 359)
 *
 * The Xbox I/O manager is used internally by the XDK libraries we replace, so
 * these are all stubs whose contract is a return value plus occasional writes
 * to caller-supplied guest structures (IRP, IO_STATUS_BLOCK, symlink table).
 * None of them hands back a pointer the title dereferences.
 *
 * IofCallDriver / IofCompleteRequest are __fastcall on Xbox, so their
 * arguments live in ecx/edx, never on the stack -- the arg-size entries are 0
 * and reading STACK_ARG would dereference whatever the caller left there.
 */
static void bridge_IoBuildDeviceIoControlRequest(void)
{
    g_eax = (uint32_t)xbox_IoBuildDeviceIoControlRequest(
        STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
        XBOX_TO_NATIVE(STACK_ARG(4)), STACK_ARG(5),
        (BOOLEAN)STACK_ARG(6), bridge_resolve_handle(STACK_ARG(7)),
        (PXBOX_IO_STATUS_BLOCK)XBOX_TO_NATIVE(STACK_ARG(8)));
}

static void bridge_IoBuildSynchronousFsdRequest(void)
{
    g_eax = (uint32_t)(uintptr_t)xbox_IoBuildSynchronousFsdRequest(
        STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
        XBOX_TO_NATIVE(STACK_ARG(4)), bridge_resolve_handle(STACK_ARG(5)),
        (PXBOX_IO_STATUS_BLOCK)XBOX_TO_NATIVE(STACK_ARG(6)));
}

static void bridge_IoDeleteSymbolicLink(void)
{
    uint32_t name_va = STACK_ARG(0);
    XBOX_ANSI_STRING name;

    if (!name_va) {
        g_eax = 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
        return;
    }
    name.Length        = BRIDGE_MEM16(name_va + 0);
    name.MaximumLength = BRIDGE_MEM16(name_va + 2);
    name.Buffer        = (PCHAR)XBOX_TO_NATIVE(BRIDGE_MEM32(name_va + 4));

    g_eax = (uint32_t)xbox_IoDeleteSymbolicLink(&name);
}

static void bridge_IoInitializeIrp(void)
{
    xbox_IoInitializeIrp(XBOX_TO_NATIVE(STACK_ARG(0)),
        (USHORT)STACK_ARG(1), (CCHAR)STACK_ARG(2));
    g_eax = 0;
}

static void bridge_IoInvalidDeviceRequest(void)
{
    g_eax = (uint32_t)xbox_IoInvalidDeviceRequest(
        XBOX_TO_NATIVE(STACK_ARG(0)), XBOX_TO_NATIVE(STACK_ARG(1)));
}

static void bridge_IoMarkIrpMustComplete(void)
{
    xbox_IoMarkIrpMustComplete(XBOX_TO_NATIVE(STACK_ARG(0)));
    g_eax = 0;
}

static void bridge_IoSetIoCompletion(void)
{
    g_eax = (uint32_t)xbox_IoSetIoCompletion(
        XBOX_TO_NATIVE(STACK_ARG(0)), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), (NTSTATUS)STACK_ARG(3),
        (ULONG_PTR)STACK_ARG(4));
}

static void bridge_IoStartNextPacket(void)
{
    xbox_IoStartNextPacket(XBOX_TO_NATIVE(STACK_ARG(0)),
        (BOOLEAN)STACK_ARG(1));
    g_eax = 0;
}

static void bridge_IoStartNextPacketByKey(void)
{
    xbox_IoStartNextPacketByKey(XBOX_TO_NATIVE(STACK_ARG(0)),
        (BOOLEAN)STACK_ARG(1), STACK_ARG(2));
    g_eax = 0;
}

static void bridge_IoStartPacket(void)
{
    xbox_IoStartPacket(XBOX_TO_NATIVE(STACK_ARG(0)),
        XBOX_TO_NATIVE(STACK_ARG(1)), (PULONG)XBOX_TO_NATIVE(STACK_ARG(2)),
        XBOX_TO_NATIVE(STACK_ARG(3)));
    g_eax = 0;
}

static void bridge_IoSynchronousDeviceIoControlRequest(void)
{
    g_eax = (uint32_t)xbox_IoSynchronousDeviceIoControlRequest(
        STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
        XBOX_TO_NATIVE(STACK_ARG(4)), STACK_ARG(5),
        (PULONG)XBOX_TO_NATIVE(STACK_ARG(6)), (BOOLEAN)STACK_ARG(7));
}

static void bridge_IoSynchronousFsdRequest(void)
{
    g_eax = (uint32_t)xbox_IoSynchronousFsdRequest(
        STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), STACK_ARG(3),
        XBOX_TO_NATIVE(STACK_ARG(4)));
}

static void bridge_IofCallDriver(void)
{
    g_eax = (uint32_t)xbox_IofCallDriver(XBOX_TO_NATIVE(g_ecx),
                                        XBOX_TO_NATIVE(g_edx));
}

static void bridge_IofCompleteRequest(void)
{
    xbox_IofCompleteRequest(XBOX_TO_NATIVE(g_ecx), (CCHAR)g_edx);
    g_eax = 0;
}

/* ── MmLockUnlockPhysicalPage (ordinal 176, 2 args)
 * Page locking is a no-op in user mode; the physical address is a value,
 * never dereferenced. */
static void bridge_MmLockUnlockPhysicalPage(void)
{
    xbox_MmLockUnlockPhysicalPage(STACK_ARG(0), (BOOLEAN)STACK_ARG(1));
    g_eax = 0;
}

/* ── MmFreeSystemMemory (ordinal 172, 2 args)
 * Guest-heap twin of the allocator above; nothing on the host heap has ever
 * seen this address. */
static void bridge_MmFreeSystemMemory(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* ── MmCreateKernelStack / MmDeleteKernelStack (169 / 170, 2 args)
 *
 * Same memory model as the pair above. The Xbox convention is that
 * MmCreateKernelStack returns the TOP of the stack and the delete call
 * receives (StackBase=top, StackLimit=base). Both halves of that come from the
 * guest heap here: create returns base+size, delete frees the base (arg 1). */
static void bridge_MmCreateKernelStack(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t base_va = xbox_HeapAlloc(size, 16);

    g_eax = base_va ? base_va + size : 0;
}

static void bridge_MmDeleteKernelStack(void)
{
    xbox_HeapFree(STACK_ARG(1));
    g_eax = 0;
}

/* ── Xc* remaining crypto (ordinals 341-345, 347-351)
 *
 * Split into two kinds, both of which clear the memory-model bar:
 *  - the public-key / DES / ModExp entries are documented stubs that ignore
 *    their arguments (no Xbox Live, no on-console key derivation), so the
 *    pointers pass through without being dereferenced;
 *  - XcBlockCrypt/XcKeyTable/XcCryptService/XcUpdateCrypto are the same shape.
 * XcVerifyPKCS1Signature is worth singling out: it returns TRUE so that
 * signature checks succeed instead of rebooting the dashboard. */
static void bridge_XcPKGetKeyLen(void)
{
    g_eax = (uint32_t)xbox_XcPKGetKeyLen(XBOX_TO_NATIVE(STACK_ARG(0)));
}

static void bridge_XcPKDecPrivate(void)
{
    g_eax = (uint32_t)xbox_XcPKDecPrivate(XBOX_TO_NATIVE(STACK_ARG(0)),
        XBOX_TO_NATIVE(STACK_ARG(1)), XBOX_TO_NATIVE(STACK_ARG(2)));
}

static void bridge_XcPKEncPublic(void)
{
    g_eax = (uint32_t)xbox_XcPKEncPublic(XBOX_TO_NATIVE(STACK_ARG(0)),
        XBOX_TO_NATIVE(STACK_ARG(1)), XBOX_TO_NATIVE(STACK_ARG(2)));
}

static void bridge_XcVerifyPKCS1Signature(void)
{
    g_eax = (uint32_t)xbox_XcVerifyPKCS1Signature(
        XBOX_TO_NATIVE(STACK_ARG(0)), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)));
}

static void bridge_XcModExp(void)
{
    g_eax = (uint32_t)xbox_XcModExp((PULONG)XBOX_TO_NATIVE(STACK_ARG(0)),
        (PULONG)XBOX_TO_NATIVE(STACK_ARG(1)),
        (PULONG)XBOX_TO_NATIVE(STACK_ARG(2)),
        (PULONG)XBOX_TO_NATIVE(STACK_ARG(3)), STACK_ARG(4));
}

static void bridge_XcKeyTable(void)
{
    xbox_XcKeyTable(STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        (const UCHAR*)XBOX_TO_NATIVE(STACK_ARG(2)));
    g_eax = 0;
}

static void bridge_XcBlockCrypt(void)
{
    xbox_XcBlockCrypt(STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)),
        XBOX_TO_NATIVE(STACK_ARG(2)), XBOX_TO_NATIVE(STACK_ARG(3)),
        STACK_ARG(4));
    g_eax = 0;
}

static void bridge_XcBlockCryptCBC(void)
{
    xbox_XcBlockCryptCBC(STACK_ARG(0), STACK_ARG(1),
        XBOX_TO_NATIVE(STACK_ARG(2)), XBOX_TO_NATIVE(STACK_ARG(3)),
        XBOX_TO_NATIVE(STACK_ARG(4)), STACK_ARG(5),
        XBOX_TO_NATIVE(STACK_ARG(6)));
    g_eax = 0;
}

static void bridge_XcCryptService(void)
{
    xbox_XcCryptService(STACK_ARG(0), XBOX_TO_NATIVE(STACK_ARG(1)));
    g_eax = 0;
}

static void bridge_XcUpdateCrypto(void)
{
    xbox_XcUpdateCrypto(XBOX_TO_NATIVE(STACK_ARG(0)),
        XBOX_TO_NATIVE(STACK_ARG(1)));
    g_eax = 0;
}

/* ── RtlRip (ordinal 352, 3 args)
 * The CRT rip/assert path. All three pointers are guest C strings, so each is
 * translated; nothing is written. */
static void bridge_RtlRip(void)
{
    xbox_RtlRip((PCHAR)XBOX_TO_NATIVE(STACK_ARG(0)),
        (PCHAR)XBOX_TO_NATIVE(STACK_ARG(1)),
        (PCHAR)XBOX_TO_NATIVE(STACK_ARG(2)));
    g_eax = 0;
}

/* ── RtlAnsiStringToUnicodeString (ordinal 260, 3 args) ──────────────────
 *
 * NOT a call into xbox_RtlAnsiStringToUnicodeString. That one HeapAllocs on
 * the host heap and stores the resulting 64-bit host pointer into the guest
 * string's 4-byte Buffer field -- the memory-model mismatch. This bridge does
 * the whole conversion by hand:
 *
 *  - Source fields are read from the guest struct (Buffer at offset 4);
 *  - the destination stays wherever the title put it (non-allocating), or is
 *    carved from the guest heap (allocating) and its guest VA stored at
 *    offset 4;
 *  - conversion writes only at guest addresses.
 */
static void bridge_RtlAnsiStringToUnicodeString(void)
{
    uint32_t dst_va  = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);
    uint32_t do_alloc = STACK_ARG(2);
    uint32_t s_len, s_buf_va, d_max, d_buf_va = 0;
    uint32_t unicode_bytes;
    int result;

    if (!dst_va || !src_va) {
        g_eax = 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
        return;
    }
    s_len   = BRIDGE_MEM16(src_va + 0);
    s_buf_va = BRIDGE_MEM32(src_va + 4);
    if (!s_buf_va) {
        g_eax = 0xC000000Du;
        return;
    }
    unicode_bytes = (uint32_t)(s_len + 1) * sizeof(WCHAR);

    d_max = BRIDGE_MEM16(dst_va + 2);
    if (do_alloc) {
        d_buf_va = xbox_HeapAlloc(unicode_bytes, 16);
        if (!d_buf_va) {
            g_eax = 0xC0000017u;   /* STATUS_NO_MEMORY */
            return;
        }
        BRIDGE_MEM16(dst_va + 2) = (uint16_t)unicode_bytes;
        BRIDGE_MEM32(dst_va + 4) = d_buf_va;
    } else {
        if (d_max < unicode_bytes) {
            g_eax = 0xC0000205u;   /* STATUS_BUFFER_OVERFLOW */
            return;
        }
        d_buf_va = BRIDGE_MEM32(dst_va + 4);
        if (!d_buf_va) {
            g_eax = 0xC000000Du;
            return;
        }
    }

    result = MultiByteToWideChar(CP_ACP, 0,
        (const char*)XBOX_TO_NATIVE(s_buf_va), (int)s_len,
        (WCHAR*)XBOX_TO_NATIVE(d_buf_va), (int)(unicode_bytes / sizeof(WCHAR)));
    if (result > 0) {
        BRIDGE_MEM16(dst_va + 0) = (uint16_t)(result * sizeof(WCHAR));
        ((WCHAR*)XBOX_TO_NATIVE(d_buf_va))[result] = 0;
        g_eax = 0;
    } else {
        g_eax = 0xC0000001u;   /* STATUS_UNSUCCESSFUL */
    }
}

/* ── RtlUnicodeStringToAnsiString (ordinal 308, 3 args)
 * Mirror of the ANSI→Unicode bridge above. */
static void bridge_RtlUnicodeStringToAnsiString(void)
{
    uint32_t dst_va  = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);
    uint32_t do_alloc = STACK_ARG(2);
    uint32_t s_len, s_buf_va, d_max, d_buf_va = 0;
    uint32_t ansi_bytes;
    int result;

    if (!dst_va || !src_va) {
        g_eax = 0xC000000Du;
        return;
    }
    s_len   = BRIDGE_MEM16(src_va + 0);
    s_buf_va = BRIDGE_MEM32(src_va + 4);
    if (!s_buf_va) {
        g_eax = 0xC000000Du;
        return;
    }
    ansi_bytes = s_len / sizeof(WCHAR) + 1;

    d_max = BRIDGE_MEM16(dst_va + 2);
    if (do_alloc) {
        d_buf_va = xbox_HeapAlloc(ansi_bytes, 16);
        if (!d_buf_va) {
            g_eax = 0xC0000017u;
            return;
        }
        BRIDGE_MEM16(dst_va + 2) = (uint16_t)ansi_bytes;
        BRIDGE_MEM32(dst_va + 4) = d_buf_va;
    } else {
        if (d_max < ansi_bytes) {
            g_eax = 0xC0000205u;
            return;
        }
        d_buf_va = BRIDGE_MEM32(dst_va + 4);
        if (!d_buf_va) {
            g_eax = 0xC000000Du;
            return;
        }
    }

    result = WideCharToMultiByte(CP_ACP, 0,
        (const WCHAR*)XBOX_TO_NATIVE(s_buf_va), (int)(s_len / sizeof(WCHAR)),
        (char*)XBOX_TO_NATIVE(d_buf_va), (int)ansi_bytes, NULL, NULL);
    if (result > 0) {
        BRIDGE_MEM16(dst_va + 0) = (uint16_t)result;
        if ((uint16_t)result < d_max)
            ((char*)XBOX_TO_NATIVE(d_buf_va))[result] = 0;
        g_eax = 0;
    } else {
        g_eax = 0xC0000001u;
    }
}

/* ── NtDuplicateObject (ordinal 197, 3 args)
 *
 * Xbox NtDuplicateObject has one process, and the handle table is ours: a
 * by-value source token in, a 4-byte guest slot for the duplicated target.
 * The source resolves through the table, DuplicateHandle produces a real
 * native handle, and the target lands via bridge_write_handle as a fresh
 * token -- same shape as NtCreateEvent. DUPLICATE_CLOSE_SOURCE also closes
 * the native handle behind the source token, which is why the source token is
 * NOT consumed here (the OS handle it wraps is gone after this call). */
static void bridge_NtDuplicateObject(void)
{
    uint32_t target_va = STACK_ARG(1);
    HANDLE src = bridge_resolve_handle(STACK_ARG(0));
    HANDLE dup = NULL;
    DWORD opts = 0;

    if (!target_va) {
        g_eax = 0xC000000Du;   /* STATUS_INVALID_PARAMETER */
        return;
    }
    if (STACK_ARG(2) & 0x1) opts |= DUPLICATE_CLOSE_SOURCE;
    if (STACK_ARG(2) & 0x2) opts |= DUPLICATE_SAME_ACCESS;

    /* A RAM cache handle is an event to the host: duplicating that would
     * give an event the store does not know. The store makes the handle. */
    if (xbox_ramfs_active()
            && xbox_ramfs_duplicate(src, &dup, (opts & DUPLICATE_CLOSE_SOURCE) != 0)) {
        if (!dup) {
            g_eax = 0xC0000001u;   /* STATUS_UNSUCCESSFUL */
            return;
        }
    } else if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(),
                                &dup, 0, FALSE, opts)) {
        static int logged = 0;
        if (logged++ < 8) {
            fprintf(stderr, "  [KERNEL] NtDuplicateObject: token=0x%08X "
                    "handle=%p failed (error %lu)\n",
                    STACK_ARG(0), src, (unsigned long)GetLastError());
            fflush(stderr);
        }
        g_eax = 0xC0000001u;   /* STATUS_UNSUCCESSFUL */
        return;
    }
    /* The Saves page's busy table: CLOSE_SOURCE closes the source without
     * an xbox_NtClose. */
    xbox_saves_duplicated(src, dup == (HANDLE)(intptr_t)-1 ? NULL : dup,
                          (opts & DUPLICATE_CLOSE_SOURCE) != 0);
    /* A host may hand back the current-process pseudo-handle itself as the
     * duplicate (the POSIX shim does). It is not a table handle -- the token
     * allocator would read it as INVALID_HANDLE_VALUE -- so give the guest
     * its own NtCurrentProcess() value, which resolves back to it. */
    if (dup == (HANDLE)(intptr_t)-1) {
        BRIDGE_MEM32(target_va) = 0xFFFFFFFFu;
        g_eax = 0;
        return;
    }
    BRIDGE_MEM32(target_va) = bridge_handle_token_ex(dup, 1);
    thobj_attach_token(BRIDGE_MEM32(target_va), thobj_from_token(STACK_ARG(0)));
    if (opts & DUPLICATE_CLOSE_SOURCE)
        thobj_detach_token(STACK_ARG(0));
    g_eax = 0;
}

/* ── Dispatch table: ordinal → bridge function + stack arg bytes ── */

typedef void (*bridge_func_t)(void);

/**
 * stdcall arg byte count for each kernel ordinal.
 * On x86 stdcall, the callee cleans (ret N). Our bridges must do the same
 * via g_esp += N after execution so the simulated stack stays balanced.
 *
 * Special cases:
 *   - KfRaiseIrql/KfLowerIrql: fastcall (arg in ecx), 0 stack bytes
 *   - KeSetTimer: DueTime is LARGE_INTEGER (8 bytes on stack) + Timer + Dpc
 */
/* ---- Section B: Rtl* bridge functions (ordinals 261-321) ----
 * Drawn from bridges_Rtl.c and spliced here at byte level. Macro and status
 * definitions inside remain #ifndef-guarded so the block still compiles
 * standalone. Routing lives in the two dispatch tables below. */
/* NTSTATUS values kernel.h does not define. */
#ifndef STATUS_BUFFER_TOO_SMALL
#define STATUS_BUFFER_TOO_SMALL    ((NTSTATUS)0xC0000023L)
#endif
#ifndef STATUS_INTEGER_OVERFLOW
#define STATUS_INTEGER_OVERFLOW    ((NTSTATUS)0xC0000095L)
#endif

/* ── Guest string helpers ─────────────────────────────────── */

/* Byte length (in UTF-16 bytes) of the guest C string at src_va, capped so the
 * caller can always add a terminator without overflowing USHORT Length. */
static uint32_t bridge_guest_wcslen_bytes(uint32_t src_va)
{
    const uint16_t *wp = (const uint16_t *)XBOX_TO_NATIVE(src_va);
    uint32_t bytes = 0;

    while (wp[bytes / 2]) {
        bytes += sizeof(uint16_t);
        if (bytes > 0xFFFE)
            return 0xFFFE;
    }
    return bytes;
}

/* ── Rtl Append (ordinals 261, 262, 263) ────────────────────
 * Each appends a source to a destination XBOX_*_STRING, honouring the
 * destination MaximumLength; the source bump and the destination length both
 * live in guest memory. Returns STATUS_SUCCESS or STATUS_BUFFER_TOO_SMALL. */

/* 261: NTSTATUS RtlAppendStringToString(PXBOX_ANSI_STRING, PXBOX_ANSI_STRING) */
static void bridge_RtlAppendStringToString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_len = 0, d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    d_len = BRIDGE_MEM16(dst_va + 0);
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    if (!d_buf || !s_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if ((uint32_t)d_len + s_len > d_max) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
    memcpy((char *)XBOX_TO_NATIVE(d_buf) + d_len, XBOX_TO_NATIVE(s_buf), s_len);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)(d_len + s_len);
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* 262: NTSTATUS RtlAppendUnicodeStringToString(PXBOX_UNICODE_STRING, PXBOX_UNICODE_STRING) */
static void bridge_RtlAppendUnicodeStringToString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_len = 0, d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    d_len = BRIDGE_MEM16(dst_va + 0);
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    if (!d_buf || !s_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if ((uint32_t)d_len + s_len > d_max) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
    memcpy((char *)XBOX_TO_NATIVE(d_buf) + d_len, XBOX_TO_NATIVE(s_buf), s_len);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)(d_len + s_len);
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* 263: NTSTATUS RtlAppendUnicodeToString(PXBOX_UNICODE_STRING, PCWSTR) */
static void bridge_RtlAppendUnicodeToString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_len = 0, d_max = 0;
    uint32_t d_buf = 0, add_bytes;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    d_len = BRIDGE_MEM16(dst_va + 0);
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    if (!d_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    add_bytes = bridge_guest_wcslen_bytes(src_va);
    if ((uint32_t)d_len + add_bytes > d_max) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
    memcpy((char *)XBOX_TO_NATIVE(d_buf) + d_len, XBOX_TO_NATIVE(src_va), add_bytes);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)(d_len + add_bytes);
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* ── Rtl Compare (ordinals 270, 271, 280) ───────────────────
 * <0 / 0 / >0 against the string bodies (not just the prefix), matching the
 * NT RtlCompare* contract: compare up to the common length, then lengths. */

/* 270: LONG RtlCompareString(PXBOX_ANSI_STRING, PXBOX_ANSI_STRING, BOOLEAN) */
static void bridge_RtlCompareString(void)
{
    uint32_t s1_va = STACK_ARG(0);
    uint32_t s2_va = STACK_ARG(1);
    uint32_t nocase = STACK_ARG(2);
    uint32_t l1, l2, common, i;
    const uint8_t *p1, *p2;
    int diff;

    if (!s1_va || !s2_va) { g_eax = 0; return; }
    l1 = BRIDGE_MEM16(s1_va + 0);
    l2 = BRIDGE_MEM16(s2_va + 0);
    p1 = (const uint8_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s1_va + 4));
    p2 = (const uint8_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s2_va + 4));
    if (!p1 || !p2) { g_eax = 0; return; }

    common = l1 < l2 ? l1 : l2;
    diff = 0;
    for (i = 0; i < common; i++) {
        int a = p1[i], b = p2[i];
        if (nocase) { a = tolower(a); b = tolower(b); }
        if (a != b) { diff = a - b; break; }
    }
    if (!diff)
        diff = (int)l1 - (int)l2;
    g_eax = (uint32_t)(int32_t)diff;
}

/* 271: LONG RtlCompareUnicodeString(PXBOX_UNICODE_STRING, PXBOX_UNICODE_STRING, BOOLEAN) */
static void bridge_RtlCompareUnicodeString(void)
{
    uint32_t s1_va = STACK_ARG(0);
    uint32_t s2_va = STACK_ARG(1);
    uint32_t nocase = STACK_ARG(2);
    uint32_t b1, b2, common, i;
    const uint16_t *p1, *p2;
    int diff;

    if (!s1_va || !s2_va) { g_eax = 0; return; }
    b1 = BRIDGE_MEM16(s1_va + 0);
    b2 = BRIDGE_MEM16(s2_va + 0);
    p1 = (const uint16_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s1_va + 4));
    p2 = (const uint16_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s2_va + 4));
    if (!p1 || !p2) { g_eax = 0; return; }

    common = b1 < b2 ? b1 : b2;
    diff = 0;
    for (i = 0; i < common / 2; i++) {
        int a = p1[i], b = p2[i];
        if (nocase) { a = towlower((wint_t)a); b = towlower((wint_t)b); }
        if (a != b) { diff = a - b; break; }
    }
    if (!diff)
        diff = (int)b1 - (int)b2;
    g_eax = (uint32_t)(int32_t)diff;
}

/* 280: BOOLEAN RtlEqualUnicodeString(PXBOX_UNICODE_STRING, PXBOX_UNICODE_STRING, BOOLEAN) */
static void bridge_RtlEqualUnicodeString(void)
{
    uint32_t s1_va = STACK_ARG(0);
    uint32_t s2_va = STACK_ARG(1);
    uint32_t nocase = STACK_ARG(2);
    uint32_t b1, b2, i;
    const uint16_t *p1, *p2;

    if (!s1_va || !s2_va) { g_eax = 0; return; }
    b1 = BRIDGE_MEM16(s1_va + 0);
    b2 = BRIDGE_MEM16(s2_va + 0);
    if (b1 != b2) { g_eax = 0; return; }
    p1 = (const uint16_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s1_va + 4));
    p2 = (const uint16_t *)XBOX_TO_NATIVE(BRIDGE_MEM32(s2_va + 4));
    if ((!p1 || !p2) && b1) { g_eax = 0; return; }

    for (i = 0; i < b1 / 2; i++) {
        int a = p1[i], b = p2[i];
        if (nocase) {
            a = towlower((wint_t)a);
            b = towlower((wint_t)b);
        }
        if (a != b) { g_eax = 0; return; }
    }
    g_eax = 1;
}

/* ── Rtl Copy (ordinals 272, 273, 317) ────────────────────── */

/* 272: VOID RtlCopyString(PXBOX_ANSI_STRING Dest, PXBOX_ANSI_STRING Src) */
static void bridge_RtlCopyString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0, copy;

    if (!dst_va || !src_va) { g_eax = 0; return; }
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    copy = s_len < d_max ? s_len : d_max;
    if (copy && d_buf && s_buf)
        memcpy(XBOX_TO_NATIVE(d_buf), XBOX_TO_NATIVE(s_buf), copy);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)copy;
    g_eax = 0;
}

/* 273: VOID RtlCopyUnicodeString(PXBOX_UNICODE_STRING Dest, PXBOX_UNICODE_STRING Src) */
static void bridge_RtlCopyUnicodeString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0, copy;

    if (!dst_va || !src_va) { g_eax = 0; return; }
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    copy = s_len < d_max ? s_len : d_max;
    if (copy && d_buf && s_buf)
        memcpy(XBOX_TO_NATIVE(d_buf), XBOX_TO_NATIVE(s_buf), copy);
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)copy;
    g_eax = 0;
}

/* 317: VOID RtlUpperString(PXBOX_ANSI_STRING Dest, PXBOX_ANSI_STRING Src) */
static void bridge_RtlUpperString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint16_t d_max = 0, s_len = 0;
    uint32_t d_buf = 0, s_buf = 0, copy, i;
    const uint8_t *sp;
    uint8_t *dp;

    if (!dst_va || !src_va) { g_eax = 0; return; }
    d_max = BRIDGE_MEM16(dst_va + 2);
    d_buf = BRIDGE_MEM32(dst_va + 4);
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    copy = s_len < d_max ? s_len : d_max;
    if (copy && d_buf && s_buf) {
        sp = (const uint8_t *)XBOX_TO_NATIVE(s_buf);
        dp = (uint8_t *)XBOX_TO_NATIVE(d_buf);
        for (i = 0; i < copy; i++)
            dp[i] = (uint8_t)toupper(sp[i]);
    }
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)copy;
    g_eax = 0;
}

/* ── Rtl Create / Free string (ordinals 274, 287) ─────────── */

/* 274: BOOLEAN RtlCreateUnicodeString(PXBOX_UNICODE_STRING Dest, PCWSTR Src)
 * The buffer is carved from the guest heap so the Buffer field stays a guest
 * VA the title can dereference.  Returns TRUE on success. */
static void bridge_RtlCreateUnicodeString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint32_t bytes, buf_va;

    if (!dst_va || !src_va) { g_eax = 0; return; }
    bytes = bridge_guest_wcslen_bytes(src_va);
    buf_va = xbox_HeapAlloc(bytes + sizeof(uint16_t), 16);
    if (!buf_va) { g_eax = 0; return; }
    memcpy(XBOX_TO_NATIVE(buf_va), XBOX_TO_NATIVE(src_va), bytes);
    ((uint16_t *)XBOX_TO_NATIVE(buf_va))[bytes / 2] = 0;
    BRIDGE_MEM16(dst_va + 0) = (uint16_t)bytes;
    BRIDGE_MEM16(dst_va + 2) = (uint16_t)(bytes + sizeof(uint16_t));
    BRIDGE_MEM32(dst_va + 4) = buf_va;
    g_eax = 1;
}

/* 287: VOID RtlFreeUnicodeString(PXBOX_UNICODE_STRING Str) */
static void bridge_RtlFreeUnicodeString(void)
{
    uint32_t str_va = STACK_ARG(0);
    uint32_t buf_va;

    if (!str_va) { g_eax = 0; return; }
    buf_va = BRIDGE_MEM32(str_va + 4);
    if (buf_va)
        xbox_HeapFree(buf_va);
    BRIDGE_MEM16(str_va + 0) = 0;
    BRIDGE_MEM16(str_va + 2) = 0;
    BRIDGE_MEM32(str_va + 4) = 0;
    g_eax = 0;
}

/* ── Rtl Control characters (ordinals 275, 296, 313, 316) ── */

/* 275: WCHAR RtlDowncaseUnicodeChar(WCHAR Ch) */
static void bridge_RtlDowncaseUnicodeChar(void)
{
    uint32_t ch = STACK_ARG(0);
    g_eax = (uint32_t)(uint16_t)towlower((wint_t)(uint16_t)ch);
}

/* 296: CHAR RtlLowerChar(CHAR Ch) */
static void bridge_RtlLowerChar(void)
{
    uint32_t ch = STACK_ARG(0);
    g_eax = (uint32_t)(uint8_t)tolower((int)(uint8_t)ch);
}

/* 313: WCHAR RtlUpcaseUnicodeChar(WCHAR Ch) */
static void bridge_RtlUpcaseUnicodeChar(void)
{
    uint32_t ch = STACK_ARG(0);
    g_eax = (uint32_t)(uint16_t)towupper((wint_t)(uint16_t)ch);
}

/* 316: CHAR RtlUpperChar(CHAR Ch) */
static void bridge_RtlUpperChar(void)
{
    uint32_t ch = STACK_ARG(0);
    g_eax = (uint32_t)(uint8_t)toupper((int)(uint8_t)ch);
}

/* ── Rtl Upcase/Downcase string (ordinals 276, 314) ─────────
 * NT name suggests (2 args) but the real signature takes a third
 * BOOLEAN AllocateDestString (12 stack bytes).  If AllocateDest is set the
 * destination buffer is carved from the guest heap and its guest VA stored in
 * Dest->Buffer; otherwise the caller's existing buffer must fit. */

/* 276: NTSTATUS RtlDowncaseUnicodeString(Dest, Src, AllocDest) */
static void bridge_RtlDowncaseUnicodeString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint32_t do_alloc = STACK_ARG(2);
    uint16_t s_len, d_max = 0;
    uint32_t s_buf, d_buf = 0, i;
    const uint16_t *sp;
    uint16_t *dp;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    if (s_len && !s_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }

    if (do_alloc) {
        d_buf = xbox_HeapAlloc((uint32_t)s_len + sizeof(uint16_t), 16);
        if (!d_buf) { g_eax = (uint32_t)STATUS_NO_MEMORY; return; }
        BRIDGE_MEM16(dst_va + 2) = (uint16_t)(s_len + sizeof(uint16_t));
        BRIDGE_MEM32(dst_va + 4) = d_buf;
    } else {
        d_max = BRIDGE_MEM16(dst_va + 2);
        d_buf = BRIDGE_MEM32(dst_va + 4);
        if (d_max < s_len) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
        if (s_len && !d_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    }

    sp = (const uint16_t *)XBOX_TO_NATIVE(s_buf);
    dp = (uint16_t *)XBOX_TO_NATIVE(d_buf);
    for (i = 0; i < (uint32_t)(s_len / 2); i++)
        dp[i] = (uint16_t)towlower((wint_t)sp[i]);
    dp[(uint32_t)(s_len / 2)] = 0;
    BRIDGE_MEM16(dst_va + 0) = s_len;
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* 314: NTSTATUS RtlUpcaseUnicodeString(Dest, Src, AllocDest) */
static void bridge_RtlUpcaseUnicodeString(void)
{
    uint32_t dst_va = STACK_ARG(0);
    uint32_t src_va = STACK_ARG(1);
    uint32_t do_alloc = STACK_ARG(2);
    uint16_t s_len, d_max = 0;
    uint32_t s_buf, d_buf = 0, i;
    const uint16_t *sp;
    uint16_t *dp;

    if (!dst_va || !src_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    s_len = BRIDGE_MEM16(src_va + 0);
    s_buf = BRIDGE_MEM32(src_va + 4);
    if (s_len && !s_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }

    if (do_alloc) {
        d_buf = xbox_HeapAlloc((uint32_t)s_len + sizeof(uint16_t), 16);
        if (!d_buf) { g_eax = (uint32_t)STATUS_NO_MEMORY; return; }
        BRIDGE_MEM16(dst_va + 2) = (uint16_t)(s_len + sizeof(uint16_t));
        BRIDGE_MEM32(dst_va + 4) = d_buf;
    } else {
        d_max = BRIDGE_MEM16(dst_va + 2);
        d_buf = BRIDGE_MEM32(dst_va + 4);
        if (d_max < s_len) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }
        if (s_len && !d_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    }

    sp = (const uint16_t *)XBOX_TO_NATIVE(s_buf);
    dp = (uint16_t *)XBOX_TO_NATIVE(d_buf);
    for (i = 0; i < (uint32_t)(s_len / 2); i++)
        dp[i] = (uint16_t)towupper((wint_t)sp[i]);
    dp[(uint32_t)(s_len / 2)] = 0;
    BRIDGE_MEM16(dst_va + 0) = s_len;
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* ── Rtl Integer conversion (ordinals 292, 293) ─────────────
 * NT pads RtlIntegerToChar's output to Length with leading zeros and expects
 * Length+1 bytes of buffer (the NUL goes at [Length]). */

/* 292: NTSTATUS RtlIntegerToChar(ULONG Value, ULONG Base, ULONG Length, PCHAR String) */
static void bridge_RtlIntegerToChar(void)
{
    static const char digs[] = "0123456789ABCDEF";
    uint32_t value = STACK_ARG(0);
    uint32_t base  = STACK_ARG(1);
    uint32_t len   = STACK_ARG(2);
    uint32_t str_va = STACK_ARG(3);
    char tmp[40];
    uint32_t i, n;

    if (!str_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (base < 2 || base > 16) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }

    n = 0;
    {
        uint32_t v = value;
        if (v == 0)
            tmp[n++] = '0';
        while (v) {
            tmp[n++] = digs[v % base];
            v /= base;
        }
        for (i = 0; i < n / 2; i++) {
            char t = tmp[i];
            tmp[i] = tmp[n - 1 - i];
            tmp[n - 1 - i] = t;
        }
    }
    if (n > len) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }

    for (i = 0; i < len - n; i++)
        BRIDGE_MEM8(str_va + i) = (uint8_t)'0';
    for (i = 0; i < n; i++)
        BRIDGE_MEM8(str_va + (len - n + i)) = (uint8_t)tmp[i];
    BRIDGE_MEM8(str_va + len) = 0;
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* 293: NTSTATUS RtlIntegerToUnicodeString(ULONG Value, ULONG Base, PXBOX_UNICODE_STRING String) */
static void bridge_RtlIntegerToUnicodeString(void)
{
    static const uint16_t digs[] = { '0','1','2','3','4','5','6','7','8','9',
                                     'A','B','C','D','E','F' };
    uint32_t value = STACK_ARG(0);
    uint32_t base  = STACK_ARG(1);
    uint32_t str_va = STACK_ARG(2);
    uint16_t body[32], d_max;
    uint32_t d_buf, i, n_body = 0, total;
    uint32_t v;
    int neg = 0;
    uint16_t *dst;

    if (!str_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (base < 2 || base > 16) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    d_max = BRIDGE_MEM16(str_va + 2);
    d_buf = BRIDGE_MEM32(str_va + 4);
    if (!d_buf) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }

    if (base == 10 && (LONG)value < 0) {
        neg = 1;
        v = (uint32_t)(0u - value);
    } else {
        v = value;
    }
    if (v == 0)
        body[n_body++] = digs[0];
    while (v) {
        body[n_body++] = digs[v % base];
        v /= base;
    }
    for (i = 0; i < n_body / 2; i++) {
        uint16_t t = body[i];
        body[i] = body[n_body - 1 - i];
        body[n_body - 1 - i] = t;
    }

    total = n_body + (uint32_t)neg;
    if (total * 2 > d_max) { g_eax = (uint32_t)STATUS_BUFFER_TOO_SMALL; return; }

    dst = (uint16_t *)XBOX_TO_NATIVE(d_buf);
    {
        uint32_t k = 0;
        if (neg)
            dst[k++] = (uint16_t)L'-';
        for (i = 0; i < n_body; i++)
            dst[k++] = body[i];
        dst[k] = 0;
    }
    BRIDGE_MEM16(str_va + 0) = (uint16_t)(total * 2);
    g_eax = 0;   /* STATUS_SUCCESS */
}

/* ── Rtl Memory (ordinals 284, 298, 320) ──────────────────── */

/* 284: VOID RtlFillMemory(PVOID Dest, SIZE_T Len, UCHAR Fill) */
static void bridge_RtlFillMemory(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t len     = STACK_ARG(1);
    uint32_t fill    = STACK_ARG(2);

    if (dest_va && len)
        memset(XBOX_TO_NATIVE(dest_va), (int)(UCHAR)fill, (size_t)len);
    g_eax = 0;
}

/* 298: VOID RtlMoveMemory(PVOID Dest, PVOID Src, SIZE_T Len) */
static void bridge_RtlMoveMemory(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t src_va  = STACK_ARG(1);
    uint32_t len     = STACK_ARG(2);

    if (dest_va && src_va && len)
        memmove(XBOX_TO_NATIVE(dest_va), XBOX_TO_NATIVE(src_va), (size_t)len);
    g_eax = 0;
}

/* 320: VOID RtlZeroMemory(PVOID Dest, SIZE_T Len) */
static void bridge_RtlZeroMemory(void)
{
    uint32_t dest_va = STACK_ARG(0);
    uint32_t len     = STACK_ARG(1);

    if (dest_va && len)
        memset(XBOX_TO_NATIVE(dest_va), 0, (size_t)len);
    g_eax = 0;
}

/* ── Rtl MultiByte <-> Unicode (ordinals 299, 300, 310, 311, 315) ──
 * All buffers are guest VAs.  MultiByteToWideChar / WideCharToMultiByte are
 * available on both host platforms.  UNICODE_STRING lengths are byte counts. */

/* 299: NTSTATUS RtlMultiByteToUnicodeN(PWCH UnicodeString, ULONG MaxBytesInUnicodeString,
 *       PULONG BytesInUnicodeString, PCCH MultiByteString, ULONG BytesInMultiByteString) */
static void bridge_RtlMultiByteToUnicodeN(void)
{
    uint32_t uni_va    = STACK_ARG(0);
    uint32_t max_bytes = STACK_ARG(1);
    uint32_t bytes_va  = STACK_ARG(2);
    uint32_t mb_va     = STACK_ARG(3);
    uint32_t mb_bytes  = STACK_ARG(4);
    int chars, result;

    if (!uni_va && max_bytes) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    chars = (int)(max_bytes / sizeof(WCHAR));
    result = MultiByteToWideChar(CP_ACP, 0,
        (const char *)XBOX_TO_NATIVE(mb_va), (int)mb_bytes,
        uni_va ? (WCHAR *)XBOX_TO_NATIVE(uni_va) : NULL, chars);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)(result * sizeof(WCHAR)) : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* 300: NTSTATUS RtlMultiByteToUnicodeSize(PULONG BytesInUnicodeString,
 *       PCCH MultiByteString, ULONG BytesInMultiByteString) */
static void bridge_RtlMultiByteToUnicodeSize(void)
{
    uint32_t bytes_va = STACK_ARG(0);
    uint32_t mb_va    = STACK_ARG(1);
    uint32_t mb_bytes = STACK_ARG(2);
    int result;

    result = MultiByteToWideChar(CP_ACP, 0,
        (const char *)XBOX_TO_NATIVE(mb_va), (int)mb_bytes, NULL, 0);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)(result * sizeof(WCHAR)) : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* 310: NTSTATUS RtlUnicodeToMultiByteN(PCHAR MultiByteString, ULONG MaxBytesInMultiByteString,
 *       PULONG BytesInMultiByteString, PCWCH UnicodeString, ULONG BytesInUnicodeString) */
static void bridge_RtlUnicodeToMultiByteN(void)
{
    uint32_t mb_va    = STACK_ARG(0);
    uint32_t max_bytes = STACK_ARG(1);
    uint32_t bytes_va = STACK_ARG(2);
    uint32_t uni_va   = STACK_ARG(3);
    uint32_t uni_bytes = STACK_ARG(4);
    int result;

    if (!mb_va && max_bytes) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    result = WideCharToMultiByte(CP_ACP, 0,
        (const WCHAR *)XBOX_TO_NATIVE(uni_va), (int)(uni_bytes / sizeof(WCHAR)),
        mb_va ? (char *)XBOX_TO_NATIVE(mb_va) : NULL, (int)max_bytes,
        NULL, NULL);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)result : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* 311: NTSTATUS RtlUnicodeToMultiByteSize(PULONG BytesInMultiByteString,
 *       PCWCH UnicodeString, ULONG BytesInUnicodeString) */
static void bridge_RtlUnicodeToMultiByteSize(void)
{
    uint32_t bytes_va = STACK_ARG(0);
    uint32_t uni_va   = STACK_ARG(1);
    uint32_t uni_bytes = STACK_ARG(2);
    int result;

    result = WideCharToMultiByte(CP_ACP, 0,
        (const WCHAR *)XBOX_TO_NATIVE(uni_va), (int)(uni_bytes / sizeof(WCHAR)),
        NULL, 0, NULL, NULL);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)result : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* 315: NTSTATUS RtlUpcaseUnicodeToMultiByteN(PCHAR MultiByteString,
 *       ULONG MaxBytesInUnicodeString, PULONG BytesInMultiByteString,
 *       PCWCH UnicodeString, ULONG BytesInUnicodeString)
 * WideCharToMultiByte has no case flag, so the source is upcased into a
 * temporary host buffer first. */
static void bridge_RtlUpcaseUnicodeToMultiByteN(void)
{
    uint32_t mb_va     = STACK_ARG(0);
    uint32_t max_bytes = STACK_ARG(1);
    uint32_t bytes_va  = STACK_ARG(2);
    uint32_t uni_va    = STACK_ARG(3);
    uint32_t uni_bytes = STACK_ARG(4);
    uint32_t wc = uni_bytes / sizeof(WCHAR);
    uint16_t *tmp = NULL;
    int result;
    uint32_t i;

    if (!mb_va && max_bytes) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (wc) {
        tmp = (uint16_t *)malloc(((size_t)wc + 1) * sizeof(uint16_t));
        if (!tmp) { g_eax = (uint32_t)STATUS_NO_MEMORY; return; }
        {
            const uint16_t *sp = (const uint16_t *)XBOX_TO_NATIVE(uni_va);
            for (i = 0; i < wc; i++)
                tmp[i] = (uint16_t)towupper((wint_t)sp[i]);
            tmp[wc] = 0;
        }
    }
    result = WideCharToMultiByte(CP_ACP, 0,
        tmp, (int)wc,
        mb_va ? (char *)XBOX_TO_NATIVE(mb_va) : NULL, (int)max_bytes,
        NULL, NULL);
    free(tmp);
    if (bytes_va)
        BRIDGE_MEM32(bytes_va) = result > 0 ? (uint32_t)result : 0;
    g_eax = result > 0 ? 0 : (uint32_t)STATUS_UNSUCCESSFUL;
}

/* ── Rtl String -> Integer (ordinals 267, 309) ────────────── */

/* 267: NTSTATUS RtlCharToInteger(PCSTR Str, ULONG Base, PULONG Value)
 * Base 0 autodetects (0x -> 16, 0 -> 8, else 10), mirroring strtoul. */
static void bridge_RtlCharToInteger(void)
{
    uint32_t str_va = STACK_ARG(0);
    uint32_t base   = STACK_ARG(1);
    uint32_t val_va = STACK_ARG(2);
    const char *p;
    unsigned long long acc = 0;
    uint32_t base_ = base;
    int neg = 0;
    uint32_t st = 0;   /* STATUS_SUCCESS */

    if (!val_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (base_ != 0 && (base_ < 2 || base_ > 16)) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (!str_va) { BRIDGE_MEM32(val_va) = 0; g_eax = 0; return; }
    p = (const char *)XBOX_TO_NATIVE(str_va);

    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
           *p == '\f' || *p == '\v')
        p++;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') p++;

    if (base_ == 0) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base_ = 16; p += 2; }
        else if (p[0] == '0') { base_ = 8; }
        else base_ = 10;
    }

    for (; *p; p++) {
        int d, c = (unsigned char)*p;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        if (d >= (int)base_) break;
        if (acc > (0xFFFFFFFFULL - (unsigned)d) / base_) {
            st = (uint32_t)STATUS_INTEGER_OVERFLOW;
            acc = 0xFFFFFFFFULL;
            break;
        }
        acc = acc * base_ + (unsigned)d;
    }
    if (neg)
        acc = (unsigned long long)(uint32_t)(0u - (uint32_t)acc);
    BRIDGE_MEM32(val_va) = (uint32_t)acc;
    g_eax = st;
}

/* 309: NTSTATUS RtlUnicodeStringToInteger(PXBOX_UNICODE_STRING Str, ULONG Base, PULONG Value) */
static void bridge_RtlUnicodeStringToInteger(void)
{
    uint32_t str_va = STACK_ARG(0);
    uint32_t base   = STACK_ARG(1);
    uint32_t val_va = STACK_ARG(2);
    uint16_t s_len;
    uint32_t s_buf;
    const uint16_t *wp;
    unsigned long long acc = 0;
    uint32_t base_ = base;
    int neg = 0, i, nch;
    uint32_t st = 0;   /* STATUS_SUCCESS */

    if (!val_va) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (base_ != 0 && (base_ < 2 || base_ > 16)) { g_eax = (uint32_t)STATUS_INVALID_PARAMETER; return; }
    if (!str_va) { BRIDGE_MEM32(val_va) = 0; g_eax = 0; return; }
    s_len = BRIDGE_MEM16(str_va + 0);
    s_buf = BRIDGE_MEM32(str_va + 4);
    if (!s_buf) { BRIDGE_MEM32(val_va) = 0; g_eax = 0; return; }
    wp = (const uint16_t *)XBOX_TO_NATIVE(s_buf);
    nch = s_len / 2;

    i = 0;
    while (i < nch && (wp[i] == (uint16_t)' ' || wp[i] == (uint16_t)'\t' ||
                       wp[i] == (uint16_t)'\n' || wp[i] == (uint16_t)'\r'))
        i++;
    if (i < nch && wp[i] == (uint16_t)'-') { neg = 1; i++; }
    else if (i < nch && wp[i] == (uint16_t)'+') i++;

    if (base_ == 0) {
        if (i + 1 < nch && wp[i] == (uint16_t)'0' &&
            (wp[i + 1] == (uint16_t)'x' || wp[i + 1] == (uint16_t)'X')) {
            base_ = 16;
            i += 2;
        } else if (i < nch && wp[i] == (uint16_t)'0') {
            base_ = 8;
        } else {
            base_ = 10;
        }
    }

    for (; i < nch; i++) {
        uint16_t c = wp[i];
        int d;
        if (c >= (uint16_t)'0' && c <= (uint16_t)'9') d = c - (uint16_t)'0';
        else if (c >= (uint16_t)'a' && c <= (uint16_t)'f') d = c - (uint16_t)'a' + 10;
        else if (c >= (uint16_t)'A' && c <= (uint16_t)'F') d = c - (uint16_t)'A' + 10;
        else break;
        if (d >= (int)base_) break;
        if (acc > (0xFFFFFFFFULL - (unsigned)d) / base_) {
            st = (uint32_t)STATUS_INTEGER_OVERFLOW;
            acc = 0xFFFFFFFFULL;
            break;
        }
        acc = acc * base_ + (unsigned)d;
    }
    if (neg)
        acc = (unsigned long long)(uint32_t)(0u - (uint32_t)acc);
    BRIDGE_MEM32(val_va) = (uint32_t)acc;
    g_eax = st;
}

/* ── Rtl Byte swaps (ordinals 307, 318) ─────────────────────
 * Hand-rolled rather than MSVC _byteswap_* so the file stays portable. */

/* 307: ULONG RtlUlongByteSwap(ULONG Value) */
static void bridge_RtlUlongByteSwap(void)
{
    uint32_t v = STACK_ARG(0);
    g_eax = ((v & 0x000000FFu) << 24) |
            ((v & 0x0000FF00u) << 8)  |
            ((v & 0x00FF0000u) >> 8)  |
            ((v & 0xFF000000u) >> 24);
}

/* 318: USHORT RtlUshortByteSwap(USHORT Value) */
static void bridge_RtlUshortByteSwap(void)
{
    uint32_t v = STACK_ARG(0);
    g_eax = (uint32_t)(uint16_t)(((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu));
}

/* ── Rtl Critical sections (ordinals 278, 295, 306) ─────────
 * 277/294/306 go through the xbox_Rtl* wrappers, which share one lock. */

/* 278: VOID RtlEnterCriticalSectionAndRegion(PRTL_CRITICAL_SECTION) */
static void bridge_RtlEnterCriticalSectionAndRegion(void)
{
    xbox_RtlEnterCriticalSection((PRTL_CRITICAL_SECTION)XBOX_TO_NATIVE(STACK_ARG(0)));
    g_eax = 0;
}

/* 295: VOID RtlLeaveCriticalSectionAndRegion(PRTL_CRITICAL_SECTION) */
static void bridge_RtlLeaveCriticalSectionAndRegion(void)
{
    xbox_RtlLeaveCriticalSection((PRTL_CRITICAL_SECTION)XBOX_TO_NATIVE(STACK_ARG(0)));
    g_eax = 0;
}

/* 306: BOOLEAN RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION) */
static void bridge_RtlTryEnterCriticalSection(void)
{
    g_eax = xbox_RtlTryEnterCriticalSection(
        (PRTL_CRITICAL_SECTION)XBOX_TO_NATIVE(STACK_ARG(0))) ? 1 : 0;
}

/* ── Rtl Misc stubs (ordinals 288, 297, 319, 321) ─────────── */

/* 288: VOID RtlGetCallersAddress(PVOID *CallersAddress, PVOID *CallersCaller) */
static void bridge_RtlGetCallersAddress(void)
{
    uint32_t a_va = STACK_ARG(0);
    uint32_t c_va = STACK_ARG(1);

    if (a_va) BRIDGE_MEM32(a_va) = 0;
    if (c_va) BRIDGE_MEM32(c_va) = 0;
    g_eax = 0;
}

/* 297: VOID RtlMapGenericMask(PACCESS_MASK AccessMask, PRTL_GENERIC_MAPPING) */
static void bridge_RtlMapGenericMask(void)
{
    g_eax = 0;
}

/* 319: ULONG RtlWalkFrameChain(PVOID *Callers, ULONG Count, ULONG Flags) */
static void bridge_RtlWalkFrameChain(void)
{
    g_eax = 0;
}

/* 321: XboxEEPROMKey (data export, 0 args)
 * Not in the kernel_data_va_for_ordinal table, so it needs a bridge that hands
 * the caller a guest-addressable 16-byte key.  Carved from the guest heap once. */
static void bridge_XboxEEPROMKey(void)
{
    static uint32_t eeprom_va = 0;

    if (!eeprom_va) {
        eeprom_va = xbox_HeapAlloc(16, 16);
        if (eeprom_va)
            memset(XBOX_TO_NATIVE(eeprom_va), 0, 16);
    }
    g_eax = eeprom_va;
}

/* ── Rtl Exception (ordinals 264, 265, 266, 303) ──────────── */

/* 264: VOID RtlAssert(PVOID FailedAssertion, PVOID FileName, ULONG LineNumber) */
static void bridge_RtlAssert(void)
{
    uint32_t assert_va = STACK_ARG(0);
    uint32_t file_va   = STACK_ARG(1);
    uint32_t line      = STACK_ARG(2);
    const char *a = assert_va ? (const char *)XBOX_TO_NATIVE(assert_va) : NULL;
    const char *f = file_va   ? (const char *)XBOX_TO_NATIVE(file_va) : NULL;

    xbox_log(XBOX_LOG_ERROR, XBOX_LOG_RTL, "RtlAssert: %s:%u %s",
             f ? f : "?", line, a ? a : "?");
#ifdef _DEBUG
    DebugBreak();
#endif
    g_eax = 0;
}

/* 265: VOID RtlCaptureContext(PCONTEXT Context) - stub: zero the x86 CONTEXT. */
static void bridge_RtlCaptureContext(void)
{
    uint32_t ctx_va = STACK_ARG(0);

    if (ctx_va)
        memset(XBOX_TO_NATIVE(ctx_va), 0, 0x2CC);
    g_eax = 0;
}

/* 266: ULONG RtlCaptureStackBackTrace(FramesToSkip, FramesToCapture,
 *       BackTrace, BackTraceHash) - stub, returns 0 frames. Stack is cleaned
 *       up per stdcall_args_for_ordinal (20 bytes in kernel_bridge.c). */
static void bridge_RtlCaptureStackBackTrace(void)
{
    g_eax = 0;
}


/* --- Ke Object Shadow Table --- */
#define KE_SHADOW_SIZE 4096
typedef struct { uint32_t guest_va; HANDLE host_handle; uint32_t in_use; } KE_SHADOW_SLOT;
static KE_SHADOW_SLOT g_ke_shadow[KE_SHADOW_SIZE];
static CRITICAL_SECTION g_ke_shadow_cs;
static int g_ke_shadow_init;
/* One past the highest slot ever used. Slots are taken lowest-first, so the
 * searches stop here instead of walking all 4096: KeSetEvent and
 * KeWaitForSingleObject look a VA up on every call, and a title that signals
 * its worker threads every frame (JSRF) spent whole host cores in a scan of
 * 64 KB of mostly empty slots. Read and written under g_ke_shadow_cs. */
static uint32_t g_ke_shadow_top;

static void ke_shadow_init(void)
{
    if (g_ke_shadow_init)
        return;
    InitializeCriticalSection(&g_ke_shadow_cs);
    /* Wipe any stale pointers from a prior lifecycle (defensive). */
    memset(g_ke_shadow, 0, sizeof(g_ke_shadow));
    g_ke_shadow_init = 1;
}

/* Insert a mapping guest_va -> host HANDLE. Replaces any prior mapping for
 * the same guest_va (closing the old handle and inserting the new one). */
static void ke_shadow_insert(uint32_t guest_va, HANDLE host)
{
    uint32_t i;

    if (!guest_va || !host)
        return;

    ke_shadow_init();

    EnterCriticalSection(&g_ke_shadow_cs);

    /* Reuse an existing slot for this VA, if present. */
    for (i = 0; i < g_ke_shadow_top; i++) {
        if (g_ke_shadow[i].in_use && g_ke_shadow[i].guest_va == guest_va) {
            if (g_ke_shadow[i].host_handle && g_ke_shadow[i].host_handle != host)
                CloseHandle(g_ke_shadow[i].host_handle);
            g_ke_shadow[i].host_handle = host;
            LeaveCriticalSection(&g_ke_shadow_cs);
            return;
        }
    }

    /* Otherwise find a free slot. */
    for (i = 0; i < KE_SHADOW_SIZE; i++) {
        if (!g_ke_shadow[i].in_use) {
            g_ke_shadow[i].in_use      = 1;
            g_ke_shadow[i].guest_va    = guest_va;
            g_ke_shadow[i].host_handle = host;
            if (i >= g_ke_shadow_top)
                g_ke_shadow_top = i + 1;
            LeaveCriticalSection(&g_ke_shadow_cs);
            return;
        }
    }

    /* Table full -- log and drop the new object. The caller's subsequent
     * waits will fall back to XBOX_TO_NATIVE and fail gracefully. */
    fprintf(stderr, "  [KERNEL] Ke shadow table full; dropping VA 0x%08X\n",
            guest_va);
    LeaveCriticalSection(&g_ke_shadow_cs);
    CloseHandle(host);
}

/* Look up the host HANDLE for a guest object VA. Returns NULL if not found. */
static HANDLE ke_shadow_lookup(uint32_t guest_va)
{
    uint32_t i;
    HANDLE h = NULL;

    if (!guest_va)
        return NULL;

    ke_shadow_init();

    EnterCriticalSection(&g_ke_shadow_cs);
    for (i = 0; i < g_ke_shadow_top; i++) {
        if (g_ke_shadow[i].in_use && g_ke_shadow[i].guest_va == guest_va) {
            h = g_ke_shadow[i].host_handle;
            break;
        }
    }
    LeaveCriticalSection(&g_ke_shadow_cs);
    return h;
}

/* Remove (and close) the mapping for a guest object VA. */
static void ke_shadow_remove(uint32_t guest_va)
{
    uint32_t i;

    if (!guest_va)
        return;

    ke_shadow_init();

    EnterCriticalSection(&g_ke_shadow_cs);
    for (i = 0; i < g_ke_shadow_top; i++) {
        if (g_ke_shadow[i].in_use && g_ke_shadow[i].guest_va == guest_va) {
            if (g_ke_shadow[i].host_handle)
                CloseHandle(g_ke_shadow[i].host_handle);
            g_ke_shadow[i].in_use      = 0;
            g_ke_shadow[i].guest_va    = 0;
            g_ke_shadow[i].host_handle = NULL;
            break;
        }
    }
    LeaveCriticalSection(&g_ke_shadow_cs);
}

/* Events a title initialises itself (RECOMP_TITLE_KEVENTS=1, off by default).
 *
 * Shadows are made by KeInitializeEvent, but XDK code can build a KEVENT by
 * writing its header directly: one title (T()NY) does not even import
 * KeInitializeEvent, and its D3D waits on the event at miniport + 0x1A4, which
 * the graphics interrupt sets for software method 5. With no shadow, the guest
 * address itself went to Win32 as a HANDLE: SetEvent failed silently, and every
 * wait failed at once with STATUS_UNSUCCESSFUL, which BlockOnTime's
 * "while (KeWaitForSingleObject(...))" retried forever -- the menu froze.
 *
 * So on first use, an object whose header reads as an event (Type 0 notification
 * or 1 synchronization, Size 4 dwords) gets a host event with the same type and
 * state, marked in_use = 2. For those the bridges keep SignalState in guest
 * memory up to date, because XDK code resets it by writing 0 there.
 * Returns NULL for anything else (the old paths apply).
 *
 * Opt-in because it changes what every such wait does: a wait that failed at
 * once now blocks until the event is set, and on a title whose setter the
 * runtime does not model yet (a GPU interrupt, say) that turns a spin into a
 * hang. Turn it on for a title that waits on events it built itself. */
static HANDLE ke_guest_event(uint32_t guest_va, int *type)
{
    static int enabled = -1;
    uint32_t hdr, i;
    HANDLE h = NULL;

    if (enabled < 0) {
        const char *e = recomp_env(RENV_TITLE_KEVENTS);
        enabled = e && *e == '1';
    }
    if (!enabled)
        return NULL;
    if (guest_va < 0x10000u || (guest_va & 3u))
        return NULL;
    if (guest_va >= 0x04000000u && (guest_va < 0x80000000u || guest_va >= 0x84000000u))
        return NULL;                               /* RAM or the contiguous window */
    hdr = BRIDGE_MEM32(guest_va);
    if (((hdr & 0xFFu) != 0 && (hdr & 0xFFu) != 1) || ((hdr >> 16) & 0xFFu) != 4)
        return NULL;
    *type = (int)(hdr & 0xFFu);

    ke_shadow_init();
    EnterCriticalSection(&g_ke_shadow_cs);
    for (i = 0; i < g_ke_shadow_top; i++) {
        if (g_ke_shadow[i].in_use && g_ke_shadow[i].guest_va == guest_va) {
            h = g_ke_shadow[i].in_use == 2 ? g_ke_shadow[i].host_handle : NULL;
            LeaveCriticalSection(&g_ke_shadow_cs);
            return h;                              /* a KeInitializeEvent shadow: old path */
        }
    }
    for (i = 0; i < KE_SHADOW_SIZE; i++) {
        if (!g_ke_shadow[i].in_use) {
            h = CreateEventA(NULL, *type == 0, BRIDGE_MEM32(guest_va + 4) != 0, NULL);
            if (h) {
#ifndef _WIN32
                /* XDK code resets these by writing SignalState, often right
                 * after its own wait ends; a set must still release every
                 * thread that was waiting (see w32_event_release_on_set). */
                w32_event_release_on_set(h);
#endif
                g_ke_shadow[i].in_use      = 2;
                g_ke_shadow[i].guest_va    = guest_va;
                g_ke_shadow[i].host_handle = h;
                if (i >= g_ke_shadow_top)
                    g_ke_shadow_top = i + 1;
            }
            break;
        }
    }
    LeaveCriticalSection(&g_ke_shadow_cs);
    if (h) {
        static int shown;
        if (shown++ < 16)
            fprintf(stderr, "  [KERNEL] event 0x%08X built by the title: host event created "
                            "(%s)\n", guest_va, *type ? "synchronization" : "notification");
    }
    return h;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Data Exports (102, 120, 154, 240, 245, 249)
 *
 * These ordinals are DATA exports, not functions. The bridge returns a guest
 * VA inside the kernel data page so the title can dereference it. The offsets
 * below (0x510-0x558) are free in xbox_memory_layout.h's KDATA block (existing
 * slots end at 0x4B0+64, KiBugCheckData uses 0x500, page is 4 KB). Prefer
 * moving them into xbox_memory_layout.h and dropping the guarded defines here.
 * ═══════════════════════════════════════════════════════════════════════════
 */
#ifndef KDATA_MMGLOBAL
#define KDATA_MMGLOBAL          0x510  /* MmGlobalData (4 bytes) */
#endif
#ifndef KDATA_INTERRUPT_TIME
#define KDATA_INTERRUPT_TIME    0x520  /* KeInterruptTime (LARGE_INTEGER, 8 bytes) */
#endif
#ifndef KDATA_SYSTEM_TIME
#define KDATA_SYSTEM_TIME       0x530  /* KeSystemTime (LARGE_INTEGER, 8 bytes) */
#endif
#ifndef KDATA_OBJ_DIR_TYPE
#define KDATA_OBJ_DIR_TYPE      0x540  /* ObDirectoryObjectType (4 bytes) */
#endif
#ifndef KDATA_OBJ_HANDLE_TABLE
#define KDATA_OBJ_HANDLE_TABLE  0x548  /* ObpObjectHandleTable (4 bytes) */
#endif
#ifndef KDATA_OBJ_SYM_LINK_TYPE
#define KDATA_OBJ_SYM_LINK_TYPE 0x550  /* ObSymbolicLinkObjectType (4 bytes) */
#endif

/* --- MmGlobalData (ordinal 102, 0 args) --- */
static void bridge_MmGlobalData(void)
{
    /* Titles rarely dereference this; give it a stable, mapped address that
     * reads back the address itself (self-referential placeholder). */
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_MMGLOBAL) =
        XBOX_KERNEL_DATA_BASE + KDATA_MMGLOBAL;
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_MMGLOBAL;
}

/* --- KeInterruptTime (ordinal 120, 0 args) --- */
static void bridge_KeInterruptTime(void)
{
    /* Refresh the 100ns-since-boot counter before handing out the pointer. */
    ULONGLONG t = (ULONGLONG)xbox_GuestInterruptTime();
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_INTERRUPT_TIME + 0) = (uint32_t)t;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_INTERRUPT_TIME + 4) = (uint32_t)(t >> 32);
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_INTERRUPT_TIME;
}

/* --- KeSystemTime (ordinal 154, 0 args) --- */
static void bridge_KeSystemTime(void)
{
    /* Refresh the 100ns-since-1601 clock before handing out the pointer. */
    ULONGLONG t = (ULONGLONG)xbox_GuestSystemTimeCoarse();
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_SYSTEM_TIME + 0) = (uint32_t)t;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_SYSTEM_TIME + 4) = (uint32_t)(t >> 32);
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_SYSTEM_TIME;
}

/* Virtual time: the three clock exports as they stand after a step. On a
 * console the kernel's clock interrupt keeps them current; here they are
 * written once when the title resolves them, except in virtual mode, where
 * a frozen value would be the one clock that does not follow the others. */
static void kernel_guest_time_publish(void)
{
    uint64_t it = xbox_GuestInterruptTime();
    uint64_t st = xbox_GuestSystemTime();

    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT) = xbox_GuestTickCount();
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_INTERRUPT_TIME + 4) = (uint32_t)(it >> 32);
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_INTERRUPT_TIME + 0) = (uint32_t)it;
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_SYSTEM_TIME + 4) = (uint32_t)(st >> 32);
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_SYSTEM_TIME + 0) = (uint32_t)st;
}

/* --- ObDirectoryObjectType (ordinal 240, 0 args) --- */
static void bridge_ObDirectoryObjectType(void)
{
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_OBJ_DIR_TYPE) =
        XBOX_KERNEL_DATA_BASE + KDATA_OBJ_DIR_TYPE;
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_OBJ_DIR_TYPE;
}

/* --- ObpObjectHandleTable (ordinal 245, 0 args) --- */
static void bridge_ObpObjectHandleTable(void)
{
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_OBJ_HANDLE_TABLE) =
        XBOX_KERNEL_DATA_BASE + KDATA_OBJ_HANDLE_TABLE;
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_OBJ_HANDLE_TABLE;
}

/* --- ObSymbolicLinkObjectType (ordinal 249, 0 args) --- */
static void bridge_ObSymbolicLinkObjectType(void)
{
    BRIDGE_MEM32(XBOX_KERNEL_DATA_BASE + KDATA_OBJ_SYM_LINK_TYPE) =
        XBOX_KERNEL_DATA_BASE + KDATA_OBJ_SYM_LINK_TYPE;
    g_eax = XBOX_KERNEL_DATA_BASE + KDATA_OBJ_SYM_LINK_TYPE;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Dbg (6, 7, 8, 10, 11)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- DbgBreakPointWithStatus (ordinal 6, 1 arg = 4 bytes) --- */
static void bridge_DbgBreakPointWithStatus(void)
{
    (void)STACK_ARG(0);
    DebugBreak();
    g_eax = 0;
}

/* --- DbgLoadImageSymbols (ordinal 7, 3 args = 12 bytes) --- */
static void bridge_DbgLoadImageSymbols(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* --- DbgPrint (ordinal 8, __cdecl varargs, 0 fixed args) --- */
static void bridge_DbgPrint(void)
{
    /* First vararg is a guest format string. Log it verbatim (never treat it
     * as a format, it is guest-owned); caller cleans the stack (__cdecl). */
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(0));
    if (fmt && KERNEL_LOG_ON()) {
        size_t i, n = 0;
        for (i = 0; i < 512 && fmt[i]; i++)
            n++;
        fwrite(fmt, 1, n, stderr);
        fputc('\n', stderr);
        fflush(stderr);
    }
    g_eax = 0;
}

/* --- DbgPrompt (ordinal 10, 2 args = 8 bytes) --- */
static void bridge_DbgPrompt(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- DbgUnLoadImageSymbols (ordinal 11, 3 args = 12 bytes) --- */
static void bridge_DbgUnLoadImageSymbols(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Ex (12, 13, 18, 19, 20, 21, 25, 26, 27, 28)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- ExAcquireReadWriteLockExclusive (ordinal 12, 1 arg = 4 bytes) --- */
static void bridge_ExAcquireReadWriteLockExclusive(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- ExAcquireReadWriteLockShared (ordinal 13, 1 arg = 4 bytes) --- */
static void bridge_ExAcquireReadWriteLockShared(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- ExInitializeReadWriteLock (ordinal 18, 1 arg = 4 bytes) --- */
static void bridge_ExInitializeReadWriteLock(void)
{
    uint32_t lock_va = STACK_ARG(0);
    if (lock_va)
        memset(XBOX_TO_NATIVE(lock_va), 0, 24);
    g_eax = 0;
}

/* --- ExInterlockedAddLargeInteger (ordinal 19, 3 args = 12 bytes)
 * LARGE_INTEGER ExInterlockedAddLargeInteger(PLARGE_INTEGER Addend,
 *                                            LARGE_INTEGER Increment);
 * Addend (4) + Increment.Low (4) + Increment.High (4). Returns the PREVIOUS
 * value of Addend in edx:eax. */
static void bridge_ExInterlockedAddLargeInteger(void)
{
    uint32_t addend_va = STACK_ARG(0);
    LONGLONG increment = ((LONGLONG)(uint32_t)STACK_ARG(2) << 32)
                       | (LONGLONG)(uint32_t)STACK_ARG(1);
    volatile LONG *p = (volatile LONG *)XBOX_TO_NATIVE(addend_va);
    LONGLONG old = 0;

    if (p) {
        if (((uintptr_t)p & 7) == 0) {
            volatile LONGLONG *qp = (volatile LONGLONG *)p;
            LONGLONG cmp = *qp;
            for (;;) {
                LONGLONG desired = cmp + increment;
                LONGLONG actual = InterlockedCompareExchange64(qp, desired, cmp);
                if (actual == cmp)
                    break;
                cmp = actual;
            }
            old = cmp;
        } else {
            /* Unaligned: single-threaded guest, plain RMW is good enough. */
            old = ((LONGLONG)(uint32_t)p[1] << 32) | (uint32_t)p[0];
            {
                LONGLONG newv = old + increment;
                p[0] = (LONG)(uint32_t)newv;
                p[1] = (LONG)(uint32_t)((uint64_t)newv >> 32);
            }
        }
    }

    g_eax = (uint32_t)old;
    g_edx = (uint32_t)((uint64_t)old >> 32);
}

/* --- ExInterlockedAddLargeStatistic (ordinal 20, 2 args = 8 bytes)
 * LARGE_INTEGER ExInterlockedAddLargeStatistic(PLARGE_INTEGER Addend,
 *                                              ULONG Increment);
 * Addend (4) + Increment (4). Atomic add; per task spec, returns 0. */
static void bridge_ExInterlockedAddLargeStatistic(void)
{
    uint32_t addend_va = STACK_ARG(0);
    LONG increment = (LONG)STACK_ARG(1);
    volatile LONG *p = (volatile LONG *)XBOX_TO_NATIVE(addend_va);

    if (p) {
        if (((uintptr_t)p & 7) == 0) {
            volatile LONGLONG *qp = (volatile LONGLONG *)p;
            LONGLONG cmp = *qp;
            for (;;) {
                LONGLONG desired = cmp + (LONGLONG)increment;
                LONGLONG actual = InterlockedCompareExchange64(qp, desired, cmp);
                if (actual == cmp)
                    break;
                cmp = actual;
            }
        } else {
            LONGLONG val = ((LONGLONG)(uint32_t)p[1] << 32) | (uint32_t)p[0];
            LONGLONG newv = val + (LONGLONG)increment;
            p[0] = (LONG)(uint32_t)newv;
            p[1] = (LONG)(uint32_t)((uint64_t)newv >> 32);
        }
    }
    g_eax = 0;
}

/* --- ExInterlockedCompareExchange64 (ordinal 21, 4 args = 16 bytes)
 * LONGLONG ExInterlockedCompareExchange64(PLONGLONG Destination,
 *                                         LONGLONG Exchange,
 *                                         PLONGLONG Comparand);
 * Arg layout on a 32-bit stack is Destination (4) + Exchange (8) +
 * Comparand.Low (4) -- the Comparand high dword is not passed, so the
 * comparison is against a zero-extended 32-bit value. Returns the old value
 * in edx:eax. */
static void bridge_ExInterlockedCompareExchange64(void)
{
    LONGLONG old = 0;
    volatile LONGLONG *qp;
    LONGLONG exchange;
    LONGLONG comparand;

    exchange  = ((LONGLONG)(uint32_t)STACK_ARG(2) << 32)
              | (LONGLONG)(uint32_t)STACK_ARG(1);
    comparand = (LONGLONG)(uint32_t)STACK_ARG(3);
    qp = (volatile LONGLONG *)XBOX_TO_NATIVE(STACK_ARG(0));

    if (qp)
        old = InterlockedCompareExchange64(qp, exchange, comparand);

    g_eax = (uint32_t)old;
    g_edx = (uint32_t)((uint64_t)old >> 32);
}

/* --- ExReadWriteRefurbInfo (ordinal 25, 3 args = 12 bytes) --- */
static void bridge_ExReadWriteRefurbInfo(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* --- ExRaiseException (ordinal 26, 1 arg = 4 bytes) --- */
static void bridge_ExRaiseException(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- ExRaiseStatus (ordinal 27, 1 arg = 4 bytes) --- */
static void bridge_ExRaiseStatus(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- ExReleaseReadWriteLock (ordinal 28, 1 arg = 4 bytes) --- */
static void bridge_ExReleaseReadWriteLock(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * ExfInterlocked linked-list operations (32, 33, 34)
 *
 * The Xbox ABI keeps a spin-lock around these; with a single-threaded guest
 * the two-pointer fix-up after the atomic head swap is sufficient.
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- ExfInterlockedInsertHeadList (ordinal 32, 2 args = 8 bytes)
 * PLIST_ENTRY ExfInterlockedInsertHeadList(ListHead, Entry);
 * Returns the entry's old Flink (the previous first entry, or ListHead
 * itself for an empty list). */
static void bridge_ExfInterlockedInsertHeadList(void)
{
    uint32_t entry_va = STACK_ARG(0);
    uint32_t head_va  = STACK_ARG(1);
    volatile LONG *h_flink = (volatile LONG *)XBOX_TO_NATIVE(head_va);
    uint32_t old_flink = 0;

    if (h_flink) {
        /* Atomically seat the new head; remember what used to be first. */
        old_flink = (uint32_t)InterlockedExchange(h_flink, (LONG)entry_va);
        BRIDGE_MEM32(entry_va + 0) = old_flink;  /* Entry->Flink = old first */
        BRIDGE_MEM32(entry_va + 4) = head_va;    /* Entry->Blink = head       */
        if (old_flink)
            BRIDGE_MEM32(old_flink + 4) = entry_va; /* old first->Blink = Entry */
    }
    g_eax = old_flink;
}

/* --- ExfInterlockedInsertTailList (ordinal 33, 2 args = 8 bytes)
 * PLIST_ENTRY ExfInterlockedInsertTailList(ListHead, Entry);
 * Returns the previous tail. NT semantics return the old Blink (the entry
 * that was last, or ListHead for an empty list); note the task brief said
 * "old Flink" but the canonical Xbox/NT behaviour is the old Blink. */
static void bridge_ExfInterlockedInsertTailList(void)
{
    uint32_t entry_va = STACK_ARG(0);
    uint32_t head_va  = STACK_ARG(1);
    volatile LONG *h_blink = (volatile LONG *)XBOX_TO_NATIVE(head_va + 4);
    uint32_t old_blink = 0;

    if (h_blink) {
        /* Atomically seat the new tail; remember what used to be last. */
        old_blink = (uint32_t)InterlockedExchange(h_blink, (LONG)entry_va);
        BRIDGE_MEM32(entry_va + 0) = head_va;     /* Entry->Flink = head      */
        BRIDGE_MEM32(entry_va + 4) = old_blink;   /* Entry->Blink = old last  */
        if (old_blink)
            BRIDGE_MEM32(old_blink + 0) = entry_va; /* old last->Flink = Entry */
    }
    g_eax = old_blink;
}

/* --- ExfInterlockedRemoveHeadList (ordinal 34, 1 arg = 4 bytes)
 * PLIST_ENTRY ExfInterlockedRemoveHeadList(ListHead);
 * Returns the removed first entry, or 0 when the list is empty. */
static void bridge_ExfInterlockedRemoveHeadList(void)
{
    uint32_t head_va = STACK_ARG(0);
    volatile LONG *h_flink = (volatile LONG *)XBOX_TO_NATIVE(head_va);
    uint32_t removed = 0;

    if (h_flink) {
        for (;;) {
            uint32_t first = (uint32_t)*h_flink;
            if (first == head_va) {   /* empty list */
                removed = 0;
                break;
            }
            /* Pull Entry = first; Entry's Flink becomes the new head, but only
             * if the head still points at first (single-threaded: it does). */
            {
                uint32_t entry_flink = BRIDGE_MEM32(first + 0);
                if (InterlockedCompareExchange(h_flink,
                                              (LONG)entry_flink,
                                              (LONG)first) == (LONG)first) {
                    if (entry_flink)
                        BRIDGE_MEM32(entry_flink + 4) = head_va;
                    removed = first;
                    break;
                }
            }
        }
    }
    g_eax = removed;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Fsc (36)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- FscInvalidateIdleBlocks (ordinal 36, 0 args = 0 bytes) --- */
static void bridge_FscInvalidateIdleBlocks(void)
{
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Hal (43, 365, 366)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- HalEnableSystemInterrupt (ordinal 43, 2 args = 8 bytes) --- */
static void bridge_HalEnableSystemInterrupt(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- HalEnableSecureTrayEject (ordinal 365, 0 args = 0 bytes) --- */
static void bridge_HalEnableSecureTrayEject(void)
{
    g_eax = 0;
}

/* --- HalWriteSMCScratchRegister (ordinal 366, 1 arg = 4 bytes) --- */
static void bridge_HalWriteSMCScratchRegister(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Interlocked (51-58) -- __fastcall: args travel in ecx/edx/eax, never on
 * the guest stack, so the arg-size entries are all 0 for these. The guest VA
 * in ecx/edx must go through XBOX_TO_NATIVE, exactly like the existing
 * bridge_ObfDereferenceObject.
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- InterlockedCompareExchange (ordinal 51)
 * LONG InterlockedCompareExchange(PLONG Destination, LONG Exchange,
 *                                 LONG Comparand);
 * fastcall: ecx=Destination, edx=Exchange, eax=Comparand-in/old-out. */
static void bridge_InterlockedCompareExchange(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedCompareExchange(dst, (LONG)g_edx, (LONG)g_eax);
}

/* --- InterlockedDecrement (ordinal 52)
 * fastcall: ecx=Destination. */
static void bridge_InterlockedDecrement(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedDecrement(dst);
}

/* --- InterlockedIncrement (ordinal 53)
 * fastcall: ecx=Destination. */
static void bridge_InterlockedIncrement(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedIncrement(dst);
}

/* --- InterlockedExchange (ordinal 54)
 * fastcall: ecx=Destination, edx=Value. */
static void bridge_InterlockedExchange(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedExchange(dst, (LONG)g_edx);
}

/* --- InterlockedExchangeAdd (ordinal 55)
 * fastcall: ecx=Destination, edx=Value. */
static void bridge_InterlockedExchangeAdd(void)
{
    LONG *dst = (LONG *)XBOX_TO_NATIVE(g_ecx);
    if (!dst) {
        g_eax = 0;
        return;
    }
    g_eax = (uint32_t)InterlockedExchangeAdd(dst, (LONG)g_edx);
}

/* --- InterlockedFlushSList (ordinal 56, fastcall) --- */
static void bridge_InterlockedFlushSList(void)
{
    (void)g_ecx;
    g_eax = 0;
}

/* --- InterlockedPopEntrySList (ordinal 57, fastcall) --- */
static void bridge_InterlockedPopEntrySList(void)
{
    (void)g_ecx;
    g_eax = 0;
}

/* --- InterlockedPushEntrySList (ordinal 58, fastcall) --- */
static void bridge_InterlockedPushEntrySList(void)
{
    (void)g_ecx;
    (void)g_edx;
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Io (59, 60, 63, 72, 75, 76, 77, 78, 80, 90, 91)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- IoAllocateIrp (ordinal 59, 2 args = 8 bytes)
 * PIRP IoAllocateIrp(CCHAR StackSize, BOOLEAN ChargeQuota);
 * Allocates an IRP header plus StackSize IO_STACK_LOCATIONs from the guest
 * heap. Pair with IoFreeIrp (ordinal 72), which frees through the same heap. */
static void bridge_IoAllocateIrp(void)
{
    uint32_t stack_size = STACK_ARG(0);
    uint32_t charge_quota = STACK_ARG(1);
    uint32_t total = 0x28 + stack_size * 0x20;  /* header + stack locations */
    uint32_t va;

    (void)charge_quota;
    va = xbox_HeapAlloc(total, 16);
    if (va)
        memset((void *)((uintptr_t)va + g_xbox_mem_offset), 0, total);
    else
        fprintf(stderr, "  [KERNEL] IoAllocateIrp: %u bytes REFUSED\n", total);
    g_eax = va;
}

/* --- IoBuildAsynchronousFsdRequest (ordinal 60, 7 args = 28 bytes) --- */
static void bridge_IoBuildAsynchronousFsdRequest(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    (void)STACK_ARG(6);
    g_eax = 0;
}

/* --- IoCheckShareAccess (ordinal 63, 5 args = 20 bytes) --- */
static void bridge_IoCheckShareAccess(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- IoFreeIrp (ordinal 72, 1 arg = 4 bytes) --- */
static void bridge_IoFreeIrp(void)
{
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* --- IoQueryFileInformation (ordinal 75, 5 args = 20 bytes) --- */
static void bridge_IoQueryFileInformation(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0xC000000D;  /* STATUS_INVALID_PARAMETER */
}

/* --- IoQueryVolumeInformation (ordinal 76, 5 args = 20 bytes) --- */
static void bridge_IoQueryVolumeInformation(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0xC000000D;  /* STATUS_INVALID_PARAMETER */
}

/* --- IoQueueThreadIrp (ordinal 77, 1 arg = 4 bytes) --- */
static void bridge_IoQueueThreadIrp(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- IoRemoveShareAccess (ordinal 78, 2 args = 8 bytes) --- */
static void bridge_IoRemoveShareAccess(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
}

/* --- IoSetShareAccess (ordinal 80, 5 args = 20 bytes) --- */
static void bridge_IoSetShareAccess(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
}

/* --- IoDismountVolume (ordinal 90, 1 arg = 4 bytes) --- */
static void bridge_IoDismountVolume(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- IoDismountVolumeByName (ordinal 91, 1 arg = 4 bytes) --- */
static void bridge_IoDismountVolumeByName(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Kd (88, 89)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- KdDebuggerEnabled (ordinal 88, 0 args = 0 bytes) --- */
static void bridge_KdDebuggerEnabled(void)
{
    g_eax = 0;  /* not connected */
}

/* --- KdDebuggerNotPresent (ordinal 89, 0 args = 0 bytes) --- */
static void bridge_KdDebuggerNotPresent(void)
{
    g_eax = 1;  /* true: no debugger present */
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Ke -- shadow-table object bridges (92-163)
 *
 * The KeInitialize* family creates a real Win32 object, records guest-VA ->
 * host-HANDLE in the shadow table, and zeroes/initialises the guest dispatcher
 * header. The KePulse/Release/Reset/Set family resolves back through the
 * shadow table (with XBOX_TO_NATIVE as a fallback for legacy callers).
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- KeInitializeEvent (ordinal 108, 3 args = 12 bytes) --- */
static void bridge_KeInitializeEvent(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t event_type = STACK_ARG(1); /* 0=Notification(manual-reset), 1=Synchronization(auto-reset) */
    uint32_t initial_state = STACK_ARG(2);

    BOOL manual_reset = (event_type == 0) ? TRUE : FALSE;
    HANDLE h = CreateEventW(NULL, manual_reset, initial_state ? TRUE : FALSE, NULL);
    if (!h) {
        fprintf(stderr, "  [KERNEL] KeInitializeEvent: CreateEventW failed (error %u)\n",
                GetLastError());
        g_eax = 0;
        return;
    }

    ke_shadow_insert(guest_va, h);

    /* Also zero the guest KEVENT struct (16 bytes) and set SignalState.
     * KEVENT layout: +0x00 Type(UCHAR), +0x01 Absolute(UCHAR),
     *                +0x02 Size(UCHAR), +0x03 Inserted(UCHAR)
     *                +0x04 SignalState(LONG), +0x08 WaitListHead.Flink,
     *                +0x0C WaitListHead.Blink */
    BRIDGE_MEM8(guest_va + 0)  = (uint8_t)(event_type ? 1 : 0);
    BRIDGE_MEM8(guest_va + 1)  = 0;
    BRIDGE_MEM8(guest_va + 2)  = 16;
    BRIDGE_MEM8(guest_va + 3)  = 1;
    BRIDGE_MEM32(guest_va + 4) = initial_state ? 1 : 0; /* SignalState */
    BRIDGE_MEM32(guest_va + 8) = 0;  /* WaitListHead.Flink (self/empty) */
    BRIDGE_MEM32(guest_va + 12) = 0; /* WaitListHead.Blink (self/empty) */

    g_eax = 0;
}

/* --- KeInitializeMutant (ordinal 110, 2 args = 8 bytes) --- */
static void bridge_KeInitializeMutant(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t initial_owner = STACK_ARG(1);

    HANDLE h = CreateMutexW(NULL, initial_owner ? TRUE : FALSE, NULL);
    if (!h) {
        fprintf(stderr, "  [KERNEL] KeInitializeMutant: CreateMutexW failed (error %u)\n",
                GetLastError());
        g_eax = 0;
        return;
    }

    ke_shadow_insert(guest_va, h);

    /* Mutant dispatcher header. SignalState semantics differ from events:
     * a mutant is SIGNALLED (owned count 0) when its SignalState is 0.
     * Win32 CreateMutex(initialOwner=TRUE) is owned, so SignalState=1. */
    BRIDGE_MEM8(guest_va + 0)  = 19;   /* DispatcherObjectType */
    BRIDGE_MEM8(guest_va + 1)  = 0;
    BRIDGE_MEM8(guest_va + 2)  = 16;
    BRIDGE_MEM8(guest_va + 3)  = 1;
    BRIDGE_MEM32(guest_va + 4) = initial_owner ? 1 : 0; /* SignalState */
    BRIDGE_MEM32(guest_va + 8) = 0;   /* WaitListHead */
    BRIDGE_MEM32(guest_va + 12) = 0;

    g_eax = 0;
}

/* --- KeInitializeSemaphore (ordinal 112, 3 args = 12 bytes) --- */
static void bridge_KeInitializeSemaphore(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t count = STACK_ARG(1);
    uint32_t limit = STACK_ARG(2);

    HANDLE h = CreateSemaphoreW(NULL, (LONG)count, (LONG)limit, NULL);
    if (!h) {
        fprintf(stderr, "  [KERNEL] KeInitializeSemaphore: CreateSemaphoreW failed (error %u)\n",
                GetLastError());
        g_eax = 0;
        return;
    }

    ke_shadow_insert(guest_va, h);

    BRIDGE_MEM8(guest_va + 0)  = 18;   /* DispatcherObjectType */
    BRIDGE_MEM8(guest_va + 1)  = 0;
    BRIDGE_MEM8(guest_va + 2)  = 16;
    BRIDGE_MEM8(guest_va + 3)  = 1;
    BRIDGE_MEM32(guest_va + 4) = (LONG)count; /* SignalState = count */
    BRIDGE_MEM32(guest_va + 8) = 0;   /* WaitListHead */
    BRIDGE_MEM32(guest_va + 12) = 0;

    g_eax = 0;
}

/* --- KePulseEvent (ordinal 123, 3 args = 12 bytes) --- */
static void bridge_KePulseEvent(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    uint32_t wait = STACK_ARG(2);
    HANDLE h;

    (void)increment;
    (void)wait;

    {
        int type;
        HANDLE ge = ke_guest_event(guest_va, &type);
        if (ge) {
            PulseEvent(ge);
            BRIDGE_MEM32(guest_va + 4) = 0;
            g_eax = 0;
            return;
        }
    }
    h = ke_shadow_lookup(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h)
        PulseEvent(h);

    g_eax = 0; /* previous state unknown */
}

/* --- KeReleaseMutant (ordinal 131, 4 args = 16 bytes) --- */
static void bridge_KeReleaseMutant(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    uint32_t wait = STACK_ARG(2);
    uint32_t abandoned = STACK_ARG(3);
    HANDLE h;

    (void)increment;
    (void)wait;
    (void)abandoned;

    h = ke_shadow_lookup(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h)
        ReleaseMutex(h);

    g_eax = 0;
}

/* --- KeReleaseSemaphore (ordinal 132, 4 args = 16 bytes) --- */
static void bridge_KeReleaseSemaphore(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    uint32_t adjustment = STACK_ARG(2);  /* LONG */
    uint32_t wait = STACK_ARG(3);
    HANDLE h;

    (void)increment;
    (void)wait;

    h = ke_shadow_lookup(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h)
        ReleaseSemaphore(h, (LONG)adjustment, NULL);

    g_eax = 0;
}

/* --- KeResetEvent (ordinal 138, 1 arg = 4 bytes) --- */
static void bridge_KeResetEvent(void)
{
    uint32_t guest_va = STACK_ARG(0);
    HANDLE h;

    {
        int type;
        HANDLE ge = ke_guest_event(guest_va, &type);
        if (ge) {
            BRIDGE_MEM32(guest_va + 4) = 0;
            ResetEvent(ge);
            g_eax = 0;
            return;
        }
    }
    h = ke_shadow_lookup(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h)
        ResetEvent(h);

    g_eax = 0;
}

/* --- KeResumeThread (ordinal 140, 1 arg = 4 bytes) --- */
static void bridge_KeResumeThread(void)
{
    int self;
    uint32_t obj = bridge_sched_target(STACK_ARG(0), &self);
    ULONG prev = 0;
    HANDLE hThread;

    if ((obj && xbox_GuestSchedSuspend(obj, -1, &prev))
            || thobj_gate_count(thobj_target(STACK_ARG(0)), -1, &prev)) {
        xbox_SuspendTraceNote(1, STACK_ARG(0), STATUS_SUCCESS, prev);
        g_eax = prev;
        return;
    }
    if (!obj)
        bridge_sched_resume_unknown(STACK_ARG(0), self);
    hThread = bridge_resolve_handle(STACK_ARG(0));
    if (!hThread)
        hThread = XBOX_TO_NATIVE(STACK_ARG(0));

    if (hThread)
        g_eax = (uint32_t)ResumeThread(hThread);
    else
        g_eax = 0;
    if (hThread)
        xbox_SuspendTraceNote(1, STACK_ARG(0),
                              g_eax == 0xFFFFFFFFu ? STATUS_UNSUCCESSFUL
                                                   : STATUS_SUCCESS, g_eax);
}

/* --- KeSuspendThread (ordinal 152, 1 arg = 4 bytes) --- */
static void bridge_KeSuspendThread(void)
{
    int self;
    uint32_t obj = bridge_sched_target(STACK_ARG(0), &self);
    ULONG prev = 0;
    HANDLE hThread;

    if ((obj && xbox_GuestSchedSuspend(obj, 1, &prev))
            || thobj_gate_count(thobj_target(STACK_ARG(0)), 1, &prev)) {
        xbox_SuspendTraceNote(0, STACK_ARG(0), STATUS_SUCCESS, prev);
        g_eax = prev;
        return;
    }
    if (self)
        xbox_SuspendTraceNote(0, 0xFFFFFFFEu, STATUS_SUCCESS, 0);
    if (bridge_sched_self_suspend(self, &prev)) {
        g_eax = prev;
        return;
    }
    hThread = bridge_resolve_handle(STACK_ARG(0));
    if (!hThread)
        hThread = XBOX_TO_NATIVE(STACK_ARG(0));

    if (hThread)
        g_eax = (uint32_t)SuspendThread(hThread);
    else
        g_eax = 0;
    if (hThread && !self)
        xbox_SuspendTraceNote(0, STACK_ARG(0),
                              g_eax == 0xFFFFFFFFu ? STATUS_UNSUCCESSFUL
                                                   : STATUS_SUCCESS, g_eax);
}

/* --- KeAlertResumeThread (ordinal 92, 1 arg = 4 bytes) --- */
static void bridge_KeAlertResumeThread(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KeBoostPriorityThread (ordinal 94, 2 args = 8 bytes) --- */
static void bridge_KeBoostPriorityThread(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeEnterCriticalRegion (ordinal 101, 0 args = 0 bytes) --- */
static void bridge_KeEnterCriticalRegion(void)
{
    g_eax = 0;
}

/* --- KeInitializeApc (ordinal 105, 6 args = 24 bytes) --- */
static void bridge_KeInitializeApc(void)
{
    uint32_t apc_va = STACK_ARG(0);

    if (apc_va) {
        BRIDGE_MEM8(apc_va + 0)  = 0;
        BRIDGE_MEM8(apc_va + 1)  = 0;
        BRIDGE_MEM8(apc_va + 2)  = 0;
        BRIDGE_MEM8(apc_va + 3)  = 0;
        BRIDGE_MEM32(apc_va + 4) = 0;
        BRIDGE_MEM32(apc_va + 8) = 0;
        BRIDGE_MEM32(apc_va + 12) = 0;
        BRIDGE_MEM32(apc_va + 16) = 0;
        BRIDGE_MEM32(apc_va + 20) = 0;
    }
    g_eax = 0;
}

/* --- KeInitializeDeviceQueue (ordinal 106, 1 arg = 4 bytes) --- */
static void bridge_KeInitializeDeviceQueue(void)
{
    uint32_t queue_va = STACK_ARG(0);

    if (queue_va) {
        BRIDGE_MEM8(queue_va + 0)  = 0;
        BRIDGE_MEM8(queue_va + 1)  = 0;
        BRIDGE_MEM8(queue_va + 2)  = 0;
        BRIDGE_MEM8(queue_va + 3)  = 0;
        BRIDGE_MEM32(queue_va + 4) = 0;  /* DeviceLock */
        BRIDGE_MEM32(queue_va + 8) = 0;  /* DeviceListHead.Flink */
        BRIDGE_MEM32(queue_va + 12) = 0; /* DeviceListHead.Blink */
    }
    g_eax = 0;
}

/* --- KeInitializeQueue (ordinal 111, 2 args = 8 bytes) --- */
static void bridge_KeInitializeQueue(void)
{
    uint32_t queue_va = STACK_ARG(0);
    uint32_t count = STACK_ARG(1);

    if (queue_va) {
        BRIDGE_MEM8(queue_va + 0)  = 0;
        BRIDGE_MEM8(queue_va + 1)  = 0;
        BRIDGE_MEM8(queue_va + 2)  = 0;
        BRIDGE_MEM8(queue_va + 3)  = 1;
        BRIDGE_MEM32(queue_va + 4) = 0;  /* Count */
        BRIDGE_MEM32(queue_va + 8) = 0;  /* EntryCount */
        BRIDGE_MEM32(queue_va + 12) = (LONG)count; /* MaximumCount */
        BRIDGE_MEM32(queue_va + 16) = 0; /* ThreadListHead */
        BRIDGE_MEM32(queue_va + 20) = 0; /* ThreadListHead */
        BRIDGE_MEM32(queue_va + 24) = 0; /* Lock */
        BRIDGE_MEM32(queue_va + 28) = 0; /* Lock */
    }
    g_eax = queue_va;
}

/* --- KeInsertByKeyDeviceQueue (ordinal 114, 3 args = 12 bytes) --- */
static void bridge_KeInsertByKeyDeviceQueue(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* --- KeInsertDeviceQueue (ordinal 115, 2 args = 8 bytes) --- */
static void bridge_KeInsertDeviceQueue(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeInsertHeadQueue (ordinal 116, 2 args = 8 bytes) --- */
static void bridge_KeInsertHeadQueue(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeInsertQueue (ordinal 117, 2 args = 8 bytes) --- */
static void bridge_KeInsertQueue(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeInsertQueueApc (ordinal 118, 4 args = 16 bytes) --- */
static void bridge_KeInsertQueueApc(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    g_eax = 1;
}

/* --- KeInsertQueueDpc (ordinal 119) ---
 * BOOLEAN KeInsertQueueDpc(PKDPC Dpc, PVOID SystemArgument1,
 *                          PVOID SystemArgument2)
 *
 * Enqueues a DPC for the timer thread to drain. See the queue above. */

/* --- KeIsExecutingDpc (ordinal 121, 0 args = 0 bytes) --- */
static void bridge_KeIsExecutingDpc(void)
{
    g_eax = 0;
}

/* --- KeLeaveCriticalRegion (ordinal 122, 0 args = 0 bytes) --- */
static void bridge_KeLeaveCriticalRegion(void)
{
    g_eax = 0;
}

/* --- KeRaiseIrqlToSynchLevel (ordinal 130, 0 args = 0 bytes) --- */
static void bridge_KeRaiseIrqlToSynchLevel(void)
{
    g_eax = 0;  /* PASSIVE_LEVEL; IRQL is not modelled */
}

/* --- KeRemoveByKeyDeviceQueue (ordinal 133, 2 args = 8 bytes) --- */
static void bridge_KeRemoveByKeyDeviceQueue(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeRemoveDeviceQueue (ordinal 134, 1 arg = 4 bytes) --- */
static void bridge_KeRemoveDeviceQueue(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KeRemoveEntryDeviceQueue (ordinal 135, 2 args = 8 bytes) --- */
static void bridge_KeRemoveEntryDeviceQueue(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeRemoveQueue (ordinal 136, 1 arg = 4 bytes) --- */
static void bridge_KeRemoveQueue(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KeRemoveQueueDpc (ordinal 137, 1 arg = 4 bytes) ---
 * BOOLEAN KeRemoveQueueDpc(PKDPC Dpc)
 *
 * Removes a queued DPC. See the queue above. */

/* --- KeRundownQueue (ordinal 141, 1 arg = 4 bytes) --- */
static void bridge_KeRundownQueue(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KeSetEventBoostPriority (ordinal 146, 2 args = 8 bytes) --- */
static void bridge_KeSetEventBoostPriority(void)
{
    uint32_t guest_va = STACK_ARG(0);
    uint32_t increment = STACK_ARG(1);
    HANDLE h;

    (void)increment;

    {   /* An event the title built itself, as in KeSetEvent. */
        int type;
        HANDLE ge = ke_guest_event(guest_va, &type);
        if (ge) {
            BRIDGE_MEM32(guest_va + 4) = 1;
            SetEvent(ge);
            g_eax = 0;
            return;
        }
    }
    h = ke_shadow_lookup(guest_va);
    if (!h)
        h = XBOX_TO_NATIVE(guest_va);
    if (h)
        SetEvent(h);

    g_eax = 0;
}

/* --- KeSetPriorityProcess (ordinal 147, 2 args = 8 bytes) --- */
static void bridge_KeSetPriorityProcess(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeSetPriorityThread (ordinal 148, 2 args = 8 bytes) --- */
static void bridge_KeSetPriorityThread(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- KeTestAlertThread (ordinal 155, 1 arg = 4 bytes) --- */
static void bridge_KeTestAlertThread(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KiBugCheckData (ordinal 162, 0 args = 0 bytes) --- */
static void bridge_KiBugCheckData(void)
{
    g_eax = XBOX_KERNEL_DATA_BASE + 0x500;
}

/* --- KiUnlockDispatcherDatabase (ordinal 163, 1 arg = 4 bytes) --- */
static void bridge_KiUnlockDispatcherDatabase(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- KeGetCurrentIrql (ordinal 103, 0 args = 0 bytes)
 * Stack-based with 0 args (not the Kf* fastcall form). IRQL is unmounted, so
 * report PASSIVE_LEVEL. */
static void bridge_KeGetCurrentIrql(void)
{
    g_eax = 0;  /* PASSIVE_LEVEL */
}

/* --- KeGetCurrentThread (ordinal 104, 0 args = 0 bytes) --- */
static void bridge_KeGetCurrentThread(void)
{
    g_eax = 0;
}

/* --- KeSetDisableBoostThread (ordinal 144, 2 args = 8 bytes) --- */
static void bridge_KeSetDisableBoostThread(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Mm (174, 374, 375, 376, 377, 378)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- MmIsAddressValid (ordinal 174, 1 arg = 4 bytes) --- */
static void bridge_MmIsAddressValid(void)
{
    (void)STACK_ARG(0);
    g_eax = 1;  /* assume every guest address is valid */
}

/* --- MmDbgAllocateMemory (ordinal 374, 2 args = 8 bytes)
 * PVOID MmDbgAllocateMemory(ULONG Size, ULONG AllocationTag);
 * Allocates zeroed guest memory. */
static void bridge_MmDbgAllocateMemory(void)
{
    uint32_t size = STACK_ARG(0);
    uint32_t tag = STACK_ARG(1);
    uint32_t va;

    (void)tag;
    if (!size) {
        g_eax = 0;
        return;
    }
    va = xbox_HeapAlloc(size, 16);
    if (va)
        memset((void *)((uintptr_t)va + g_xbox_mem_offset), 0, size);
    g_eax = va;
}

/* --- MmDbgFreeMemory (ordinal 375, 2 args = 8 bytes)
 * VOID MmDbgFreeMemory(PVOID BaseAddress, ULONG Size); */
static void bridge_MmDbgFreeMemory(void)
{
    (void)STACK_ARG(1);
    xbox_HeapFree(STACK_ARG(0));
    g_eax = 0;
}

/* --- MmDbgQueryAvailablePages (ordinal 376, 0 args = 0 bytes) --- */
static void bridge_MmDbgQueryAvailablePages(void)
{
    g_eax = 0x10000;  /* large made-up free-page count */
}

/* --- MmDbgReleaseAddress (ordinal 377, 2 args = 8 bytes) --- */
static void bridge_MmDbgReleaseAddress(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* --- MmDbgWriteCheck (ordinal 378, 2 args = 8 bytes)
 * Passthrough: returns the first argument (the guest VA). */
static void bridge_MmDbgWriteCheck(void)
{
    (void)STACK_ARG(1);
    g_eax = STACK_ARG(0);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Nt (185, 191, 194, 201, 204, 206, 208, 209, 212, 213, 214, 216, 220, 223,
 *      227, 229, 230, 237)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- NtCancelTimer (ordinal 185, 2 args = 8 bytes)
 * NTSTATUS NtCancelTimer(HANDLE TimerHandle);
 * Resolves the handle token (the pair created by NtCreateTimer) and cancels
 * the waitable timer. (No xbox_NtCancelTimer() exists in kernel.h; done
 * inline with the Win32 API.) */
static void bridge_NtCancelTimer(void)
{
    HANDLE h = bridge_resolve_handle(STACK_ARG(0));
    (void)STACK_ARG(1);

    if (h)
        CancelWaitableTimer(h);
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* --- NtCreateIoCompletion (ordinal 191, 4 args = 16 bytes) --- */
static void bridge_NtCreateIoCompletion(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    g_eax = 0;
}

/* --- NtCreateTimer (ordinal 194, 3 args = 12 bytes)
 * NTSTATUS NtCreateTimer(PHANDLE TimerHandle, POBJECT_ATTRIBUTES
 *                        ObjectAttributes, TIMER_TYPE TimerType);
 * Creates a waitable timer of the asked type and hands its token out through
 * the handle table, matching the NtCreateEvent/NtCreateMutant pattern. */
static void bridge_NtCreateTimer(void)
{
    HANDLE h;

    (void)STACK_ARG(1);

    if (STACK_ARG(0) && !bridge_buf_ok(STACK_ARG(0), 4, "NtCreateTimer")) {
        g_eax = 0xC0000005u;                /* STATUS_ACCESS_VIOLATION */
        return;
    }
    /* TimerType 0 = NotificationTimer (stays signalled), 1 =
     * SynchronizationTimer (released waiter resets it): XAPI's
     * CreateWaitableTimer(bManualReset = FALSE) asks for the second. */
    h = CreateWaitableTimerW(NULL, STACK_ARG(2) == 0, NULL);
    if (!h) {
        fprintf(stderr, "  [KERNEL] NtCreateTimer: CreateWaitableTimerW failed (error %u)\n",
                GetLastError());
        g_eax = 0xC000009Au;  /* STATUS_INSUFFICIENT_RESOURCES */
        return;
    }
    if (STACK_ARG(0))
        bridge_write_handle(STACK_ARG(0), h);
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* --- NtOpenDirectoryObject (ordinal 201, 3 args = 12 bytes) --- */
static void bridge_NtOpenDirectoryObject(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

/* --- NtProtectVirtualMemory (ordinal 204, 4 args = 16 bytes)
 * NTSTATUS NtProtectVirtualMemory(PVOID* BaseAddress, PSIZE_T RegionSize,
 *                                 ULONG NewProtect, PULONG OldProtect);
 * Both pointers live in guest memory; translate and let VirtualProtect do the
 * work. (No xbox_NtProtectVirtualMemory() exists in kernel.h; done inline.) */
static void bridge_NtProtectVirtualMemory(void)
{
    uint32_t base_ptr = STACK_ARG(0);
    uint32_t size_ptr = STACK_ARG(1);
    uint32_t new_prot = STACK_ARG(2);
    uint32_t old_ptr  = STACK_ARG(3);
    uint32_t base_va = base_ptr ? BRIDGE_MEM32(base_ptr) : 0;
    uint32_t size    = size_ptr ? BRIDGE_MEM32(size_ptr) : 0;
    uint32_t old = 0;

    if (base_va && xbox_GuestProtect(base_va, size, new_prot, &old)) {
        if (old_ptr)
            BRIDGE_MEM32(old_ptr) = old;
        g_eax = 0;  /* STATUS_SUCCESS */
    } else {
        g_eax = 0xC0000005u;  /* STATUS_ACCESS_VIOLATION */
    }
}

/* --- NtQueueApcThread (ordinal 206, 5 args = 20 bytes) --- */
static void bridge_NtQueueApcThread(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtQueryDirectoryObject (ordinal 208, 7 args = 28 bytes) --- */
static void bridge_NtQueryDirectoryObject(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    (void)STACK_ARG(6);
    g_eax = 0;
}

/* --- NtQueryEvent (ordinal 209, 4 args = 16 bytes) --- */
static void bridge_NtQueryEvent(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    g_eax = 0;
}

/* --- NtQueryIoCompletion (ordinal 212, 5 args = 20 bytes) --- */
static void bridge_NtQueryIoCompletion(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtQueryMutant (ordinal 213, 5 args = 20 bytes) --- */
static void bridge_NtQueryMutant(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtQuerySemaphore (ordinal 214, 5 args = 20 bytes) --- */
static void bridge_NtQuerySemaphore(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtQueryTimer (ordinal 216, 5 args = 20 bytes) --- */
static void bridge_NtQueryTimer(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtReadFileScatter (ordinal 220, 8 args = 32 bytes) --- */
static void bridge_NtReadFileScatter(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    (void)STACK_ARG(6);
    (void)STACK_ARG(7);
    g_eax = 0;
}

/* --- NtRemoveIoCompletion (ordinal 223, 5 args = 20 bytes) --- */
static void bridge_NtRemoveIoCompletion(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtSetIoCompletion (ordinal 227, 5 args = 20 bytes) --- */
static void bridge_NtSetIoCompletion(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtSetTimerEx (ordinal 229, 8 args = 32 bytes) --- */
/* NTSTATUS NtSetTimerEx(HANDLE TimerHandle, PLARGE_INTEGER DueTime,
 *                       PTIMER_APC_ROUTINE TimerApcRoutine, KPROCESSOR_MODE
 *                       ApcMode, PVOID TimerContext, BOOLEAN WakeTimer,
 *                       LONG Period, PBOOLEAN PreviousState);
 * XAPI's SetWaitableTimer. It used to succeed without arming anything, so a
 * title clocked by a waitable timer never ticked: SSX On Tour's 60 Hz frame
 * clock thread (guest 0x00222E71) waits on one and re-arms it each time,
 * and the "Saving..." screen waits on that clock for its 3 s minimum, so
 * every save hung. A timer APC is not delivered (none seen yet). */
static void bridge_NtSetTimerEx(void)
{
    HANDLE   h       = bridge_resolve_handle(STACK_ARG(0));
    uint32_t due_va  = STACK_ARG(1);
    uint32_t apc     = STACK_ARG(2);
    LONG     period  = (LONG)STACK_ARG(6);
    uint32_t prev_va = STACK_ARG(7);
    LARGE_INTEGER due;

    if (!h) {
        g_eax = 0xC0000008u;                /* STATUS_INVALID_HANDLE */
        return;
    }
    if (!bridge_buf_ok(due_va, 8, "NtSetTimerEx")
            || (prev_va && !bridge_buf_ok(prev_va, 1, "NtSetTimerEx"))) {
        g_eax = 0xC0000005u;                /* STATUS_ACCESS_VIOLATION */
        return;
    }
    due.QuadPart = (LONGLONG)((uint64_t)BRIDGE_MEM32(due_va)
                              | ((uint64_t)BRIDGE_MEM32(due_va + 4) << 32));
    if (apc) {
        static int warned;
        if (!warned++)
            fprintf(stderr, "  [KERNEL] NtSetTimerEx: timer APC 0x%08X not delivered\n", apc);
    }
    if (prev_va)                    /* the prior state is not tracked: "was not signalled" */
        BRIDGE_MEM8(prev_va) = 0;
    g_eax = SetWaitableTimer(h, &due, period, NULL, NULL, FALSE) ? 0 : 0xC000000Du;
}

/* --- NtSignalAndWaitForSingleObjectEx (ordinal 230, 5 args = 20 bytes) --- */
static void bridge_NtSignalAndWaitForSingleObjectEx(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- NtWriteFileGather (ordinal 237, 8 args = 32 bytes) --- */
static void bridge_NtWriteFileGather(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    (void)STACK_ARG(6);
    (void)STACK_ARG(7);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Ob (239, 241, 242, 243, 244, 248)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- ObCreateObject (ordinal 239, 7 args = 28 bytes) --- */
static void bridge_ObCreateObject(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    (void)STACK_ARG(6);
    g_eax = 0;
}

/* --- ObInsertObject (ordinal 241, 6 args = 24 bytes) --- */
static void bridge_ObInsertObject(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    (void)STACK_ARG(5);
    g_eax = 0;
}

/* --- ObMakeTemporaryObject (ordinal 242, 1 arg = 4 bytes) --- */
static void bridge_ObMakeTemporaryObject(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* --- ObOpenObjectByName (ordinal 243, 4 args = 16 bytes) --- */
static void bridge_ObOpenObjectByName(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    g_eax = 0;
}

/* --- ObOpenObjectByPointer (ordinal 244, 5 args = 20 bytes) --- */
static void bridge_ObOpenObjectByPointer(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    (void)STACK_ARG(3);
    (void)STACK_ARG(4);
    g_eax = 0;
}

/* --- ObReferenceObjectByPointer (ordinal 248, 1 arg = 4 bytes) --- */
static void bridge_ObReferenceObjectByPointer(void)
{
    (void)STACK_ARG(0);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Ps (254, 256, 257)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- PsCreateSystemThread (ordinal 254)
 * The real prototype has five arguments (Cxbx-Reloaded's ps.h):
 * NTSTATUS PsCreateSystemThread(PHANDLE ThreadHandle, PHANDLE ThreadId,
 *                               PKSTART_ROUTINE StartRoutine,
 *                               PVOID StartContext, BOOLEAN DebuggerThread);
 * This bridge still reads it with the seven-argument layout of
 * PsCreateSystemThreadEx (ordinal 255) minus ThreadExtraSize, so the
 * argument indices below are not the console's; only ThreadHandle lines up.
 * Same first-call-inline / worker-spawn behaviour as 255.
 * Requires bridge_spawn_thread/bridge_run_thread_inline/g_thread_mode from
 * Section A of kernel_bridge.c. */
static void bridge_PsCreateSystemThread(void)
{
    uint32_t xbox_handle_ptr = STACK_ARG(0);
    /* No ThreadId out parameter here: the real ordinal 254 takes five
     * arguments (ThreadHandle, ThreadId, StartRoutine, StartContext,
     * DebuggerThread), so what a title passes as STACK_ARG(3) is
     * StartContext. Writing an id there would clobber the title's context.
     * The thread objects still get their ids. */
    const uint32_t thread_id_ptr = 0;
    uint32_t start_context1  = STACK_ARG(4);
    uint32_t start_context2  = STACK_ARG(5);
    uint32_t start_routine   = STACK_ARG(6);
    int is_first_call = (g_thread_mode == XBOX_THREAD_MODE_INLINE)
                        && (g_thread_call_count == 0);

    g_thread_call_count++;

    /* Fake handle until the worker path can write a real one. */
    if (xbox_handle_ptr)
        BRIDGE_MEM32(xbox_handle_ptr) = 0xBEEF0002;

    if (start_routine) {
        recomp_func_t fn = recomp_lookup(start_routine);
        if (!fn)
            fn = recomp_lookup_manual(start_routine);
        if (fn) {
            if (is_first_call) {
                xbox_log_thread_role("guest-main", start_routine);
                bridge_assign_thread_id(BRIDGE_MEM32(g_fs_base + 0x28),
                                        thread_id_ptr);
                g_esp -= 4; BRIDGE_MEM32(g_esp) = start_context2;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = start_context1;
                g_esp -= 4; BRIDGE_MEM32(g_esp) = 0;
                {   /* the main thread holds the guest CPU: see the ordinal 255 bridge */
                    int took = xbox_GuestCpuEnterCallback();
                    fn();
                    xbox_GuestCpuLeaveCallback(took);
                }
                g_esp += 12;
            } else {
                const char *inline_workers = recomp_env(RENV_WORKERS);
                uint32_t stack_top;

                if (inline_workers && !strcmp(inline_workers, "inline")) {
                    bridge_run_thread_inline(fn, start_context1, start_context2);
                    g_eax = 0;
                    return;
                }
                stack_top = xbox_AllocThreadStack();
                if (!stack_top) {
                    bridge_no_thread_stack("PsCreateSystemThread", start_routine);
                } else {
                    bridge_spawn_guest_thread(fn, start_context1, start_context2,
                                              stack_top, start_routine,
                                              xbox_handle_ptr, 0, 0,
                                              thread_id_ptr);
                }
            }
        } else {
            fprintf(stderr, "  [KERNEL] PsCreateSystemThread: start routine 0x%08X not found in dispatch!\n",
                    start_routine);
        }
    }
    g_eax = 0;  /* STATUS_SUCCESS */
}

/* --- PsQueryStatistics (ordinal 256, 1 arg = 4 bytes)
 * Zeroes the caller's statistics structure. */
static void bridge_PsQueryStatistics(void)
{
    uint32_t stats_va = STACK_ARG(0);
    if (stats_va)
        memset(XBOX_TO_NATIVE(stats_va), 0, 0x80);
    g_eax = 0;
}

/* --- PsSetCreateThreadNotifyRoutine (ordinal 257, 2 args = 8 bytes) --- */
static void bridge_PsSetCreateThreadNotifyRoutine(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    g_eax = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Rtl (281, 282, 283, 285, 286, 303, 361, 362, 363, 364)
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- RtlExtendedIntegerMultiply (ordinal 281, 3 args = 12 bytes)
 * LARGE_INTEGER RtlExtendedIntegerMultiply(LARGE_INTEGER Multiplicand,
 *                                          LONG Multiplier);
 * Multiplicand.Low (4) + Multiplicand.High (4) + Multiplier (4). C's int64
 * multiply wraps mod 2^64, which is exactly what the x86 imul pair produces
 * for the low 64 bits the API returns. */
static void bridge_RtlExtendedIntegerMultiply(void)
{
    int32_t mult = (int32_t)STACK_ARG(2);
    int64_t multi = ((int64_t)(int32_t)STACK_ARG(1) << 32)
                  | (uint32_t)STACK_ARG(0);
    int64_t result = multi * (int64_t)mult;

    g_eax = (uint32_t)result;
    g_edx = (uint32_t)((uint64_t)result >> 32);
}

/* --- RtlExtendedLargeIntegerDivide (ordinal 282, 4 args = 16 bytes)
 * LARGE_INTEGER RtlExtendedLargeIntegerDivide(LARGE_INTEGER Dividend,
 *                                             ULONG Divisor,
 *                                             PULONG Remainder);
 * Dividend.Low (4) + Dividend.High (4) + Divisor (4) + Remainder-ptr (4). */
static void bridge_RtlExtendedLargeIntegerDivide(void)
{
    uint64_t dividend = ((uint64_t)(uint32_t)STACK_ARG(1) << 32)
                      | (uint32_t)STACK_ARG(0);
    uint32_t divisor = STACK_ARG(2);
    uint32_t rem_ptr = STACK_ARG(3);
    uint32_t remainder;
    uint64_t quotient;

    if (divisor == 0) {
        /* Division by zero: report 0/*; Real hardware faults here. */
        if (rem_ptr)
            BRIDGE_MEM32(rem_ptr) = 0;
        g_eax = 0;
        g_edx = 0;
        return;
    }

    quotient  = dividend / divisor;
    remainder = (uint32_t)(dividend % divisor);

    if (rem_ptr)
        BRIDGE_MEM32(rem_ptr) = remainder;
    g_eax = (uint32_t)quotient;
    g_edx = (uint32_t)(quotient >> 32);
}

/* --- RtlExtendedMagicDivide (ordinal 283, 4 args = 16 bytes)
 * RtlExtendedMagicDivide(Dividend.Low, Dividend.High, Divisor, Remainder-ptr)
 * per the 16-byte stack layout. The precomputed magic multiplier is not
 * available, so a real division produces the identical quotient. */
static void bridge_RtlExtendedMagicDivide(void)
{
    uint64_t dividend = ((uint64_t)(uint32_t)STACK_ARG(1) << 32)
                      | (uint32_t)STACK_ARG(0);
    uint32_t divisor = STACK_ARG(2);
    uint32_t rem_ptr = STACK_ARG(3);
    uint32_t remainder;
    uint64_t quotient;

    if (divisor == 0) {
        if (rem_ptr)
            BRIDGE_MEM32(rem_ptr) = 0;
        g_eax = 0;
        g_edx = 0;
        return;
    }

    quotient  = dividend / divisor;
    remainder = (uint32_t)(dividend % divisor);

    if (rem_ptr)
        BRIDGE_MEM32(rem_ptr) = remainder;
    g_eax = (uint32_t)quotient;
    g_edx = (uint32_t)(quotient >> 32);
}

/* --- RtlFillMemoryUlong (ordinal 285, 3 args = 12 bytes)
 * VOID RtlFillMemoryUlong(PVOID Destination, ULONG Length, ULONG Pattern);
 * Length is multiples of 4 by contract. */
static void bridge_RtlFillMemoryUlong(void)
{
    volatile uint32_t *dst = (volatile uint32_t *)XBOX_TO_NATIVE(STACK_ARG(0));
    uint32_t length = STACK_ARG(1);
    uint32_t pattern = STACK_ARG(2);
    uint32_t i;

    if (!dst)
        return;
    for (i = 0; i < length / 4; i++)
        dst[i] = pattern;
    g_eax = 0;
}

/* --- RtlFreeAnsiString (ordinal 286, 1 arg = 4 bytes)
 * VOID RtlFreeAnsiString(PANSI_STRING AnsiString);
 * Frees AnsiString->Buffer (a guest-heap allocation) and clears the struct.
 * ANSI_STRING layout: +0 Length(USHORT), +2 MaximumLength(USHORT), +4 Buffer. */
static void bridge_RtlFreeAnsiString(void)
{
    uint32_t str_va = STACK_ARG(0);
    uint32_t buf;

    if (!str_va) {
        g_eax = 0;
        return;
    }
    buf = BRIDGE_MEM32(str_va + 4);
    if (buf)
        xbox_HeapFree(buf);
    BRIDGE_MEM16(str_va + 0) = 0;
    BRIDGE_MEM16(str_va + 2) = 0;
    BRIDGE_MEM32(str_va + 4) = 0;
    g_eax = 0;
}

/* --- RtlRaiseStatus (ordinal 303, 1 arg = 4 bytes) --- */
static void bridge_RtlRaiseStatus(void)
{
    uint32_t status = STACK_ARG(0);
    fprintf(stderr, "  [KERNEL] RtlRaiseStatus: 0x%08X (swallowed)\n", status);
    g_eax = 0;
}

/* --- Rtl* printf family (ordinals 361-364) ---
 *
 * int RtlSnprintf(char*, size_t count, const char* fmt, ...)
 * int RtlSprintf(char*, const char* fmt, ...)
 * int RtlVsnprintf(char*, size_t count, const char* fmt, va_list)
 * int RtlVsprintf(char*, const char* fmt, va_list)
 *
 * All four are __cdecl on the console, so the stdcall table pops nothing
 * ("caller cleans", like DbgPrint) and the varargs stay readable on the guest
 * stack while the bridge runs. The V* variants take an x86 va_list, which is
 * just a guest pointer to where the argument slots begin.
 *
 * The x64 CRT's vsnprintf cannot consume an x86 va_list, so these bridges used
 * to copy the format string verbatim ("%d" came out as the literal text) and
 * read the wrong fixed arguments for the two non-counted variants: RtlSprintf's
 * "count" was the format pointer, and the vararg list started one slot early.
 * This walks the format itself and formats each conversion with the host CRT,
 * reading 32-bit argument slots from guest memory (64-bit args 8-aligned, as
 * on x86).
 */

/* Guest cursor over the variadic argument slots. */
static uint32_t bridge_va_next32(uint32_t *pos)
{
    uint32_t v = BRIDGE_MEM32(*pos);
    *pos += 4;
    return v;
}

static uint64_t bridge_va_next64(uint32_t *pos)
{
    uint32_t p = (*pos + 7) & ~7u;
    uint32_t lo = BRIDGE_MEM32(p);
    uint32_t hi = BRIDGE_MEM32(p + 4);
    *pos = p + 8;
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

/* Format fmt, pulling varargs from guest memory at `pos`, into out (at most
 * cap-1 chars, NUL-terminated). Returns the number of characters written. */
static int bridge_format_printf(char *out, size_t cap, const char *fmt,
                                uint32_t pos)
{
    size_t used = 0;
    size_t i = 0;

    if (!out || cap == 0)
        return 0;

    while (fmt[i] && used + 1 < cap) {
        if (fmt[i] != '%') {
            out[used++] = fmt[i++];
            continue;
        }
        i++;
        if (fmt[i] == '%') {
            out[used++] = '%';
            i++;
            continue;
        }

        {
            char flags[8];
            int  nflags = 0;
            char conv[32];
            char *cp = conv;
            int  width = 0, have_width = 0, width_star = 0;
            int  prec  = 0, have_prec  = 0, prec_star  = 0;
            char len = 0;          /* 0 none, 1 h, 2 hh, 3 l, 4 ll */
            char spec;
            char tmp[512];
            size_t tlen;

            while (fmt[i] && strchr("-+ 0#", fmt[i]) && nflags < 7)
                flags[nflags++] = fmt[i++];
            flags[nflags] = 0;

            if (fmt[i] == '*') { width_star = 1; have_width = 1; i++; }
            else if (fmt[i] >= '0' && fmt[i] <= '9') {
                have_width = 1;
                while (fmt[i] >= '0' && fmt[i] <= '9') {
                    width = width * 10 + (fmt[i] - '0');
                    i++;
                }
            }

            if (fmt[i] == '.') {
                i++;
                have_prec = 1;
                if (fmt[i] == '*') { prec_star = 1; i++; }
                else while (fmt[i] >= '0' && fmt[i] <= '9') {
                    prec = prec * 10 + (fmt[i] - '0');
                    i++;
                }
            }

            if (fmt[i] == 'h') { len = 1; i++; if (fmt[i] == 'h') { len = 2; i++; } }
            else if (fmt[i] == 'l') { len = 3; i++; if (fmt[i] == 'l') { len = 4; i++; } }
            else if (fmt[i] == 'q') { len = 4; i++; }
            else if (fmt[i] == 'I' && fmt[i+1] == '6' && fmt[i+2] == '4') {
                len = 4; i += 3;
            }

            spec = fmt[i];
            if (!spec)
                break;
            i++;

            *cp++ = '%';
            if (nflags) { memcpy(cp, flags, (size_t)nflags); cp += nflags; }

            if (width_star) {
                int w = (int32_t)bridge_va_next32(&pos);
                if (w < 0) { *cp++ = '-'; w = -w; }
                cp += sprintf(cp, "%d", w);
            } else if (have_width) {
                cp += sprintf(cp, "%d", width);
            }
            if (have_prec) {
                *cp++ = '.';
                if (prec_star) {
                    int p = (int32_t)bridge_va_next32(&pos);
                    if (p < 0) p = 0;
                    cp += sprintf(cp, "%d", p);
                } else {
                    cp += sprintf(cp, "%d", prec);
                }
            }
            /* Single 'l' is a 32-bit long on the console; the host long is 32
             * bits too, so 'l' is passed through for the d/i/u/o/x/X paths. */
            if (len == 2) { *cp++ = 'h'; *cp++ = 'h'; }
            else if (len == 1) { *cp++ = 'h'; }
            else if (len == 4) { *cp++ = 'l'; *cp++ = 'l'; }

            switch (spec) {
            case 'd': case 'i': {
                if (len == 4) {
                    long long v = (long long)bridge_va_next64(&pos);
                    *cp++ = 'd'; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                } else {
                    int v = (int)(int32_t)bridge_va_next32(&pos);
                    *cp++ = 'd'; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                }
                break;
            }
            case 'u': {
                if (len == 4) {
                    unsigned long long v = bridge_va_next64(&pos);
                    *cp++ = 'u'; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                } else {
                    unsigned int v = bridge_va_next32(&pos);
                    *cp++ = 'u'; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                }
                break;
            }
            case 'o': case 'x': case 'X': {
                if (len == 4) {
                    unsigned long long v = bridge_va_next64(&pos);
                    *cp++ = spec; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                } else {
                    unsigned int v = bridge_va_next32(&pos);
                    *cp++ = spec; *cp = 0;
                    snprintf(tmp, sizeof tmp, conv, v);
                }
                break;
            }
            case 'c': {
                int v = (int)bridge_va_next32(&pos);
                *cp++ = 'c'; *cp = 0;
                snprintf(tmp, sizeof tmp, conv, v);
                break;
            }
            case 's': {
                uint32_t sva = bridge_va_next32(&pos);
                const char *gs = sva ? (const char *)XBOX_TO_NATIVE(sva)
                                     : "(null)";
                *cp++ = 's'; *cp = 0;
                snprintf(tmp, sizeof tmp, conv, gs);
                break;
            }
            case 'p': {
                /* 32-bit pointer as padded lower-case hex, like the x86 CRT */
                unsigned int v = bridge_va_next32(&pos);
                const char *pfx = strchr(flags, '#') ? "%#08x" : "%08x";
                snprintf(tmp, sizeof tmp, pfx, v);
                break;
            }
            case 'n': {
                uint32_t tva = bridge_va_next32(&pos);
                if (tva)
                    BRIDGE_MEM32(tva) = (uint32_t)used;   /* int written */
                tlen = 0;
                break;
            }
            case 'f': case 'e': case 'g': case 'E': case 'G': {
                double v = (double)bridge_va_next64(&pos);
                *cp++ = spec; *cp = 0;
                snprintf(tmp, sizeof tmp, conv, v);
                break;
            }
            default:
                /* Unsupported conversion: keep '%' and the specifier */
                out[used++] = '%';
                out[used++] = spec;
                continue;
            }

            tlen = (spec == 'n') ? 0 : strlen(tmp);
            {
                size_t k;
                for (k = 0; k < tlen && used + 1 < cap; k++)
                    out[used++] = tmp[k];
            }
        }
    }

    if (used + 1 >= cap)
        used = cap - 1;
    out[used] = 0;
    return (int)used;
}

/* --- RtlSnprintf (ordinal 361, __cdecl, caller cleans) --- */
static void bridge_RtlSnprintf(void)
{
    char     *dst  = (char *)XBOX_TO_NATIVE(STACK_ARG(0));
    uint32_t  count = STACK_ARG(1);
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(2));

    if (!dst || !fmt) {
        g_eax = 0;
        return;
    }
    /* Varargs start after buffer/count/format on the guest stack. */
    g_eax = bridge_format_printf(dst, count, fmt, g_esp + 12);
}

/* --- RtlSprintf (ordinal 362, __cdecl, caller cleans) --- */
static void bridge_RtlSprintf(void)
{
    char     *dst  = (char *)XBOX_TO_NATIVE(STACK_ARG(0));
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(1));

    if (!dst || !fmt) {
        g_eax = 0;
        return;
    }
    /* Unbounded like the CRT's vsprintf; a wide cap prevents a wild write. */
    g_eax = bridge_format_printf(dst, 65536, fmt, g_esp + 8);
}

/* --- RtlVsnprintf (ordinal 363, __cdecl, caller cleans) --- */
static void bridge_RtlVsnprintf(void)
{
    char     *dst  = (char *)XBOX_TO_NATIVE(STACK_ARG(0));
    uint32_t  count = STACK_ARG(1);
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(2));
    uint32_t  list = STACK_ARG(3);   /* x86 va_list = guest pointer to args */

    if (!dst || !fmt || !list) {
        g_eax = 0;
        return;
    }
    g_eax = bridge_format_printf(dst, count, fmt, list);
}

/* --- RtlVsprintf (ordinal 364, __cdecl, caller cleans) --- */
static void bridge_RtlVsprintf(void)
{
    char     *dst  = (char *)XBOX_TO_NATIVE(STACK_ARG(0));
    const char *fmt = (const char *)XBOX_TO_NATIVE(STACK_ARG(1));
    uint32_t  list = STACK_ARG(2);   /* x86 va_list = guest pointer to args */

    if (!dst || !fmt || !list) {
        g_eax = 0;
        return;
    }
    g_eax = bridge_format_printf(dst, 65536, fmt, list);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Port I/O (329, 330, 331, 332)
 *
 * The port argument is an I/O window the title mapped with MmMapIoSpace, so
 * it is an ordinary guest VA in the memory model. The READ variants copy the
 * requested element count from the mapped window into the caller's buffer;
 * the WRITE variants are no-ops (mirroring the existing 333/334 bridges).
 * ═══════════════════════════════════════════════════════════════════════════
 */

/* --- READ_PORT_BUFFER_UCHAR (ordinal 329, 3 args = 12 bytes) --- */
static void bridge_READ_PORT_BUFFER_UCHAR(void)
{
    void *src = XBOX_TO_NATIVE(STACK_ARG(0));
    void *dst = XBOX_TO_NATIVE(STACK_ARG(1));
    uint32_t count = STACK_ARG(2);

    if (src && dst)
        memcpy(dst, src, count);
    g_eax = 0;
}

/* --- READ_PORT_BUFFER_USHORT (ordinal 330, 3 args = 12 bytes) --- */
static void bridge_READ_PORT_BUFFER_USHORT(void)
{
    void *src = XBOX_TO_NATIVE(STACK_ARG(0));
    void *dst = XBOX_TO_NATIVE(STACK_ARG(1));
    uint32_t count = STACK_ARG(2);

    if (src && dst)
        memcpy(dst, src, count * sizeof(uint16_t));
    g_eax = 0;
}

/* --- READ_PORT_BUFFER_ULONG (ordinal 331, 3 args = 12 bytes) --- */
static void bridge_READ_PORT_BUFFER_ULONG(void)
{
    void *src = XBOX_TO_NATIVE(STACK_ARG(0));
    void *dst = XBOX_TO_NATIVE(STACK_ARG(1));
    uint32_t count = STACK_ARG(2);

    if (src && dst)
        memcpy(dst, src, count * sizeof(uint32_t));
    g_eax = 0;
}

/* --- WRITE_PORT_BUFFER_UCHAR (ordinal 332, 3 args = 12 bytes) --- */
static void bridge_WRITE_PORT_BUFFER_UCHAR(void)
{
    (void)STACK_ARG(0);
    (void)STACK_ARG(1);
    (void)STACK_ARG(2);
    g_eax = 0;
}

static int stdcall_args_for_ordinal(ULONG ordinal)
{
    switch (ordinal) {
    /* ── Display / AV ── */
    case   1: return  0;  /* AvGetSavedDataAddress (void) */
    case   2: return 16;  /* AvSendTVEncoderOption (4) */
    case   3: return 24;  /* AvSetDisplayMode (6) */
    case   4: return  4;  /* AvSetSavedDataAddress (1) */
    case   5: return  0;  /* DbgBreakPoint (void) */
    case   8: return  0;  /* DbgPrint - __cdecl varargs, caller cleans */
    case   9: return  8;  /* HalReadSMCTrayState (2) */
    case  14: return  4;  /* ExAllocatePool (1) */
    case  15: return  8;  /* ExAllocatePoolWithTag (2) */
    case  17: return  4;  /* ExFreePool (1) */
    case  23: return  4;  /* ExQueryPoolBlockSize (1) */
    case  24: return 20;  /* ExQueryNonVolatileSetting (5) */
    case  29: return 16;  /* ExSaveNonVolatileSetting (4) */
    case  35: return  0;  /* FscGetCacheSize (void) */
    case  37: return  4;  /* FscSetCacheSize (1) */
    case  38: return  4;  /* HalClearSoftwareInterrupt (1) */
    case  39: return  8;  /* HalDisableSystemInterrupt (2) */
    case  42: return  0;  /* HalDiskSerialNumber - data export */
    case  44: return  8;  /* HalGetInterruptVector (2) */
    case  47: return  8;  /* HalRegisterShutdownNotification (2) */
    case  46: return 24;  /* HalReadWritePCISpace (6) */
    case  45: return 16;  /* HalReadSMBusValue (4) */
    case  50: return 16;  /* HalWriteSMBusValue (4) */
    case  48: return  4;  /* HalRequestSoftwareInterrupt (1) */
    case  49: return  4;  /* HalReturnToFirmware (1) */
    case  61: return 36;  /* IoBuildDeviceIoControlRequest (9) */
    case  62: return 28;  /* IoBuildSynchronousFsdRequest (7) */
    case  65: return 24;  /* IoCreateDevice (6) */
    case  66: return 40;  /* IoCreateFile (10) */
    case  67: return  8;  /* IoCreateSymbolicLink (2) */
    case  68: return  4;  /* IoDeleteDevice (1) */
    case  69: return  4;  /* IoDeleteSymbolicLink (1) */
    case  73: return 12;  /* IoInitializeIrp (3) */
    case  74: return  8;  /* IoInvalidDeviceRequest (2) */
    case  79: return 20;  /* IoSetIoCompletion (5) */
    case  81: return  8;  /* IoStartNextPacket (2) */
    case  82: return 12;  /* IoStartNextPacketByKey (3) */
    case  83: return 16;  /* IoStartPacket (4) */
    case  84: return 32;  /* IoSynchronousDeviceIoControlRequest (8) */
    case  85: return 20;  /* IoSynchronousFsdRequest (5) */
    case  86: return  0;  /* IofCallDriver (fastcall: args in ecx/edx) */
    case  87: return  0;  /* IofCompleteRequest (fastcall: args in ecx/edx) */
    /* Missing this entry cost the Xbox Dashboard its whole boot. Ordinal 91 has
     * no bridge, so the generic stub ran -- and with no arg count it left the
     * one pushed argument on the guest stack. The caller (sub_00032859) then
     * ran `pop edi; pop esi; pop ebx` four bytes low and came back with its
     * registers rotated, which destroyed the XApp `this` pointer two frames up.
     * Its scene manager was never created, its scene never loaded, and it
     * returned to firmware -- reported as nothing more than "returning 0". */
    case  90: return  4;  /* IoDismountVolume (1) */
    case  91: return  4;  /* IoDismountVolumeByName (1) */
    case  93: return  8;  /* KeAlertThread (2) */
    case  95: return  4;  /* KeBugCheck (1) */
    case  96: return 20;  /* KeBugCheckEx (5) */
    case  97: return  4;  /* KeCancelTimer (1) */
    case  98: return  4;  /* KeConnectInterrupt (1) */
    case  99: return 12;  /* KeDelayExecutionThread (3) */
    case 100: return  4;  /* KeDisconnectInterrupt (1) */
    case 107: return 12;  /* KeInitializeDpc (3) */
    case 109: return 28;  /* KeInitializeInterrupt (7) */
    case 113: return  8;  /* KeInitializeTimerEx (2) */
    case 119: return 12;  /* KeInsertQueueDpc (3) */
    case 124: return  4;  /* KeQueryBasePriorityThread (1) */
    case 125: return  0;  /* KeQueryInterruptTime (void) */
    case 126: return  0;  /* KeQueryPerformanceCounter (void) */
    case 127: return  0;  /* KeQueryPerformanceFrequency (void) */
    case 128: return  4;  /* KeQuerySystemTime (1) */
    case 129: return  0;  /* KeRaiseIrqlToDpcLevel (void) */
    case 137: return  4;  /* KeRemoveQueueDpc (1) */
    case 139: return  4;  /* KeRestoreFloatingPointState (1) */
    case 142: return  4;  /* KeSaveFloatingPointState (1) */
    case 143: return  8;  /* KeSetBasePriorityThread (2) */
    case 144: return  8;  /* KeSetDisableBoostThread (2) */
    case 145: return 12;  /* KeSetEvent (3) */
    case 149: return 16;  /* KeSetTimer (Timer+DueTime[8]+Dpc) */
    case 150: return 20;  /* KeSetTimerEx (Timer+DueTime[8]+Period+Dpc) */
    case 151: return  4;  /* KeStallExecutionProcessor (1) */
    case 153: return 12;  /* KeSynchronizeExecution (3) */
    case 158: return 32;  /* KeWaitForMultipleObjects (8) */
    case 159: return 20;  /* KeWaitForSingleObject (5) */
    case 160: return  0;  /* KfRaiseIrql (fastcall: arg in ecx) */
    case 161: return  0;  /* KfLowerIrql (fastcall: arg in ecx) */
    case 165: return  4;  /* MmAllocateContiguousMemory (1) */
    case 166: return 20;  /* MmAllocateContiguousMemoryEx (5) */
    case 167: return  8;  /* MmAllocateSystemMemory (2) */
    case 168: return  8;  /* MmClaimGpuInstanceMemory (2) */
    case 169: return  8;  /* MmCreateKernelStack (2) */
    case 170: return  8;  /* MmDeleteKernelStack (2) */
    case 171: return  4;  /* MmFreeContiguousMemory (1) */
    case 172: return  8;  /* MmFreeSystemMemory (2) */
    case 173: return  4;  /* MmGetPhysicalAddress (1) */
    case 175: return 12;  /* MmLockUnlockBufferPages (3) */
    case 176: return  8;  /* MmLockUnlockPhysicalPage (2) */
    case 177: return 12;  /* MmMapIoSpace (3) */
    case 178: return 12;  /* MmPersistContiguousMemory (3) */
    case 179: return  4;  /* MmQueryAddressProtect (1) */
    case 180: return  4;  /* MmQueryAllocationSize (1) */
    case 181: return  4;  /* MmQueryStatistics (1) */
    case 182: return 12;  /* MmSetAddressProtect (3) */
    case 183: return  8;  /* MmUnmapIoSpace (2) */
    case 184: return 20;  /* NtAllocateVirtualMemory (5) */
    case 185: return  8;  /* NtCancelTimer (2) */
    case 186: return  4;  /* NtClearEvent (1) */
    case 187: return  4;  /* NtClose (1) */
    case 188: return  8;  /* NtCreateDirectoryObject (2) */
    case 189: return 16;  /* NtCreateEvent (4) */
    case 190: return 36;  /* NtCreateFile (9) */
    case 191: return 16;  /* NtCreateIoCompletion (4) */
    case 192: return 12;  /* NtCreateMutant (3) */
    case 193: return 16;  /* NtCreateSemaphore (4) */
    case 194: return 12;  /* NtCreateTimer (3) */
    case 195: return  4;  /* NtDeleteFile (1) */
    case 196: return 40;  /* NtDeviceIoControlFile (10) */
    case 197: return 12;  /* NtDuplicateObject (3) */
    case 198: return  8;  /* NtFlushBuffersFile (2) */
    case 199: return 12;  /* NtFreeVirtualMemory (3) */
    case 200: return 40;  /* NtFsControlFile (10) */
    case 202: return 24;  /* NtOpenFile (6) */
    case 203: return  8;  /* NtOpenSymbolicLinkObject (2) */
    case 204: return 16;  /* NtProtectVirtualMemory (4) */
    case 205: return  8;  /* NtPulseEvent (2) */
    case 206: return 20;  /* NtQueueApcThread (5) */
    case 207: return 40;  /* NtQueryDirectoryFile (10) */
    case 210: return  8;  /* NtQueryFullAttributesFile (2) */
    case 211: return 20;  /* NtQueryInformationFile (5) */
    case 215: return 12;  /* NtQuerySymbolicLinkObject (3) */
    case 217: return 8;   /* NtQueryVirtualMemory (2) -- Xbox takes
                             BaseAddress and Info only, not NT's four */
    case 218: return 20;  /* NtQueryVolumeInformationFile (5) */
    case 219: return 32;  /* NtReadFile (8) */
    case 220: return 32;  /* NtReadFileScatter (8) */
    case 221: return  8;  /* NtReleaseMutant (2) */
    case 222: return 12;  /* NtReleaseSemaphore (3) */
    case 223: return 20;  /* NtRemoveIoCompletion (5) */
    case 224: return  8;  /* NtResumeThread (2) */
    case 225: return  8;  /* NtSetEvent (2) */
    case 226: return 20;  /* NtSetInformationFile (5) */
    case 227: return 20;  /* NtSetIoCompletion (5) */
    case 228: return  8;  /* NtSetSystemTime (2) */
    case 229: return 32;  /* NtSetTimerEx (8) */
    case 230: return 20;  /* NtSignalAndWaitForSingleObjectEx (5) */
    case 231: return  8;  /* NtSuspendThread (2) */
    case 232: return 12;  /* NtUserIoApcDispatcher (3) */
    case 233: return 12;  /* NtWaitForSingleObject (3) */
    case 234: return 16;  /* NtWaitForSingleObjectEx (4) */
    case 235: return 24;  /* NtWaitForMultipleObjectsEx (6) */
    case 236: return 32;  /* NtWriteFile (8) */
    case 237: return 32;  /* NtWriteFileGather (8) */
    case 238: return  0;  /* NtYieldExecution (void) */
    case 243: return 16;  /* ObOpenObjectByName (4) */
    case 247: return 20;  /* ObReferenceObjectByName (5) */
    case 250: return  0;  /* ObfDereferenceObject (fastcall: arg in ecx) */
    case 251: return  0;  /* ObfReferenceObject (fastcall: arg in ecx) */
    case 252: return  4;  /* PhyGetLinkState (1) */
    case 253: return  8;  /* PhyInitialize (2) */
    case 255: return 40;  /* PsCreateSystemThreadEx (10) */
    case 258: return  4;  /* PsTerminateSystemThread (1) */
    case 260: return 12;  /* RtlAnsiStringToUnicodeString (3) */
    case 268: return 12;  /* RtlCompareMemory (3) */
    case 269: return 12;  /* RtlCompareMemoryUlong (3) */
    case 270: return 12;  /* RtlCompareString (3) */
    case 261: return  8;  /* RtlAppendStringToString (2) */
    case 262: return  8;  /* RtlAppendUnicodeStringToString (2) */
    case 263: return  8;  /* RtlAppendUnicodeToString (2) */
    case 264: return 12;  /* RtlAssert (3) */
    case 265: return  4;  /* RtlCaptureContext (1) */
    case 266: return 20;  /* RtlCaptureStackBackTrace (5) */
    case 267: return 12;  /* RtlCharToInteger (3) */
    case 271: return 12;  /* RtlCompareUnicodeString (3) */
    case 272: return  8;  /* RtlCopyString (2) */
    case 273: return  8;  /* RtlCopyUnicodeString (2) */
    case 274: return  8;  /* RtlCreateUnicodeString (2) */
    case 275: return  4;  /* RtlDowncaseUnicodeChar (1) */
    case 276: return 12;  /* RtlDowncaseUnicodeString (3) */
    case 278: return  4;  /* RtlEnterCriticalSectionAndRegion (1) */
    case 280: return 12;  /* RtlEqualUnicodeString (3) */
    case 284: return 12;  /* RtlFillMemory (3) */
    case 287: return  4;  /* RtlFreeUnicodeString (1) */
    case 288: return  8;  /* RtlGetCallersAddress (2) */
    case 292: return 16;  /* RtlIntegerToChar (4) */
    case 293: return 12;  /* RtlIntegerToUnicodeString (3) */
    case 295: return  4;  /* RtlLeaveCriticalSectionAndRegion (1) */
    case 296: return  4;  /* RtlLowerChar (1) */
    case 297: return  8;  /* RtlMapGenericMask (2) */
    case 298: return 12;  /* RtlMoveMemory (3) */
    case 299: return 20;  /* RtlMultiByteToUnicodeN (5) */
    case 300: return 12;  /* RtlMultiByteToUnicodeSize (3) */
    case 306: return  4;  /* RtlTryEnterCriticalSection (1) */
    case 307: return  4;  /* RtlUlongByteSwap (1) */
    case 309: return 12;  /* RtlUnicodeStringToInteger (3) */
    case 310: return 20;  /* RtlUnicodeToMultiByteN (5) */
    case 311: return 12;  /* RtlUnicodeToMultiByteSize (3) */
    case 313: return  4;  /* RtlUpcaseUnicodeChar (1) */
    case 314: return 12;  /* RtlUpcaseUnicodeString (3) */
    case 315: return 20;  /* RtlUpcaseUnicodeToMultiByteN (5) */
    case 316: return  4;  /* RtlUpperChar (1) */
    case 317: return  8;  /* RtlUpperString (2) */
    case 318: return  4;  /* RtlUshortByteSwap (1) */
    case 319: return 12;  /* RtlWalkFrameChain (3) */
    case 320: return  8;  /* RtlZeroMemory (2) */
    case 321: return  0;  /* XboxEEPROMKey (void) */
    case 277: return  4;  /* RtlEnterCriticalSection (1) */
    case 279: return 12;  /* RtlEqualString (3) */
    case 285: return 12;  /* RtlFillMemoryUlong (3) */
    case 286: return  4;  /* RtlFreeAnsiString (1) */
    case 289: return  8;  /* RtlInitAnsiString (2) */
    case 290: return  8;  /* RtlInitUnicodeString (2) */
    case 291: return  4;  /* RtlInitializeCriticalSection (1) */
    case 294: return  4;  /* RtlLeaveCriticalSection (1) */
    case 301: return  4;  /* RtlNtStatusToDosError (1) */
    case 302: return  4;  /* RtlRaiseException (1) */
    case 304: return  8;  /* RtlTimeFieldsToTime (2) */
    case 305: return  8;  /* RtlTimeToTimeFields (2) */
    case 308: return 12;  /* RtlUnicodeStringToAnsiString (3) */
    case 312: return 16;  /* RtlUnwind (4) */
    case 327: return  4;  /* XeLoadSection (1) */
    case 328: return  4;  /* XeUnloadSection (1) */
    case 333: return 12;  /* WRITE_PORT_BUFFER_USHORT (3) */
    case 334: return 12;  /* WRITE_PORT_BUFFER_ULONG (3) */
    case 335: return  4;  /* XcSHAInit (1) */
    case 336: return 12;  /* XcSHAUpdate (3) */
    case 337: return  8;  /* XcSHAFinal (2) */
    case 338: return 12;  /* XcRC4Key (3) */
    case 339: return 12;  /* XcRC4Crypt (3) */
    case 340: return 28;  /* XcHMAC (7) */
    case 341: return 12;  /* XcPKEncPublic (3) */
    case 342: return 12;  /* XcPKDecPrivate (3) */
    case 343: return  4;  /* XcPKGetKeyLen (1) */
    case 344: return 12;  /* XcVerifyPKCS1Signature (3) */
    case 345: return 20;  /* XcModExp (5) */
    case 346: return  8;  /* XcDESKeyParity (2) */
    case 347: return 12;  /* XcKeyTable (3) */
    case 348: return 20;  /* XcBlockCrypt (5) */
    case 349: return 28;  /* XcBlockCryptCBC (7) */
    case 350: return  8;  /* XcCryptService (2) */
    case 351: return  8;  /* XcUpdateCrypto (2) */
    case 352: return 12;  /* RtlRip (3) */
    case 358: return  0;  /* HalIsResetOrShutdownPending (void) */
    case 359: return  4;  /* IoMarkIrpMustComplete (1) */

    /* ── Unknown stubs ── */

    /* ── Pool Allocator ── */
    /* ordinal 16 is the ExEventObjectType data export; see
     * kernel_thunks.c, which points its thunk at kernel data.
     * 17 is ExFreePool and is a real function. */

    /* ── HAL ── */

    /* ── I/O Manager ── */
    /* ordinal 64 is the IoCompletionObjectType data export; see
     * kernel_thunks.c. 65 is IoCreateDevice, a real function. */
    /* case  71: DATA export - IoDeviceObjectType */

    /* ── Kernel Synchronization ── */
    /* case 156: DATA export - KeTickCount */

    /* ── Launch Data ── */
    /* case 164: DATA export - LaunchDataPage */

    /* ── Memory Management ── */

    /* ── NT Virtual Memory ── */

    /* ── NT File I/O & Handle ── */

    /* ── Object Manager ── */
    case 246: return 12;  /* ObReferenceObjectByHandle(3) - Xbox: Handle,Type,Object* */
    case 360: return  0;  /* HalInitiateShutdown (void) */

    /* ── Network / PHY ── */

    /* ── Threading ── */
    /* case 259: DATA export - PsThreadObjectType */

    /* ── Runtime Library ── */

    /* ── Xbox Identity (data exports) ── */
    /* cases 322-328, 355-357: DATA exports */

    /* ── Port I/O ── */

    /* ── Crypto ── */

    /* Data exports */
    case 102: return 0;  /* MmGlobalData (void/data) */
    case 120: return 0;  /* KeInterruptTime (void/data) */
    case 154: return 0;  /* KeSystemTime (void/data) */
    case 240: return 0;  /* ObDirectoryObjectType (void/data) */
    case 245: return 0;  /* ObpObjectHandleTable (void/data) */
    case 249: return 0;  /* ObSymbolicLinkObjectType (void/data) */

    /* Dbg */
    case   6: return  4;  /* DbgBreakPointWithStatus (1) */
    case   7: return 12;  /* DbgLoadImageSymbols (3) */
    case  10: return  8;  /* DbgPrompt (2) */
    case  11: return 12;  /* DbgUnLoadImageSymbols (3) */

    /* Ex */
    case  12: return  4;  /* ExAcquireReadWriteLockExclusive (1) */
    case  13: return  4;  /* ExAcquireReadWriteLockShared (1) */
    case  18: return  4;  /* ExInitializeReadWriteLock (1) */
    case  19: return 12;  /* ExInterlockedAddLargeInteger (3) */
    case  20: return  8;  /* ExInterlockedAddLargeStatistic (2) */
    case  21: return 16;  /* ExInterlockedCompareExchange64 (4) */
    case  25: return 12;  /* ExReadWriteRefurbInfo (3) */
    case  26: return  4;  /* ExRaiseException (1) */
    case  27: return  4;  /* ExRaiseStatus (1) */
    case  28: return  4;  /* ExReleaseReadWriteLock (1) */

    /* ExfInterlocked */
    case  32: return  8;  /* ExfInterlockedInsertHeadList (2) */
    case  33: return  8;  /* ExfInterlockedInsertTailList (2) */
    case  34: return  4;  /* ExfInterlockedRemoveHeadList (1) */

    /* Fsc */
    case  36: return  0;  /* FscInvalidateIdleBlocks (void) */

    /* Hal */
    case  43: return  8;  /* HalEnableSystemInterrupt (2) */
    case 365: return  0;  /* HalEnableSecureTrayEject (void) */
    case 366: return  4;  /* HalWriteSMCScratchRegister (1) */

    /* Interlocked (fastcall, args in ecx/edx) */
    case  51: return  0;  /* InterlockedCompareExchange (fastcall) */
    case  52: return  0;  /* InterlockedDecrement (fastcall) */
    case  53: return  0;  /* InterlockedIncrement (fastcall) */
    case  54: return  0;  /* InterlockedExchange (fastcall) */
    case  55: return  0;  /* InterlockedExchangeAdd (fastcall) */
    case  56: return  0;  /* InterlockedFlushSList (fastcall) */
    case  57: return  0;  /* InterlockedPopEntrySList (fastcall) */
    case  58: return  0;  /* InterlockedPushEntrySList (fastcall) */

    /* Io */
    case  59: return  8;  /* IoAllocateIrp (2) */
    case  60: return 28;  /* IoBuildAsynchronousFsdRequest (7) */
    case  63: return 20;  /* IoCheckShareAccess (5) */
    case  72: return  4;  /* IoFreeIrp (1) */
    case  75: return 20;  /* IoQueryFileInformation (5) */
    case  76: return 20;  /* IoQueryVolumeInformation (5) */
    case  77: return  4;  /* IoQueueThreadIrp (1) */
    case  78: return  8;  /* IoRemoveShareAccess (2) */
    case  80: return 20;  /* IoSetShareAccess (5) */

    /* Kd */
    case  88: return  0;  /* KdDebuggerEnabled (void) */
    case  89: return  0;  /* KdDebuggerNotPresent (void) */

    /* Ke (new) */
    case  92: return  4;  /* KeAlertResumeThread (1) */
    case  94: return  8;  /* KeBoostPriorityThread (2) */
    case 101: return  0;  /* KeEnterCriticalRegion (void) */
    case 103: return  0;  /* KeGetCurrentIrql (void) */
    case 104: return  0;  /* KeGetCurrentThread (void) */
    case 105: return 24;  /* KeInitializeApc (6) */
    case 106: return  4;  /* KeInitializeDeviceQueue (1) */
    case 108: return 12;  /* KeInitializeEvent (3) */
    case 110: return  8;  /* KeInitializeMutant (2) */
    case 111: return  8;  /* KeInitializeQueue (2) */
    case 112: return 12;  /* KeInitializeSemaphore (3) */
    case 114: return 12;  /* KeInsertByKeyDeviceQueue (3) */
    case 115: return  8;  /* KeInsertDeviceQueue (2) */
    case 116: return  8;  /* KeInsertHeadQueue (2) */
    case 117: return  8;  /* KeInsertQueue (2) */
    case 118: return 16;  /* KeInsertQueueApc (4) */
    case 121: return  0;  /* KeIsExecutingDpc (void) */
    case 122: return  0;  /* KeLeaveCriticalRegion (void) */
    case 123: return 12;  /* KePulseEvent (3) */
    case 130: return  0;  /* KeRaiseIrqlToSynchLevel (void) */
    case 131: return 16;  /* KeReleaseMutant (4) */
    case 132: return 16;  /* KeReleaseSemaphore (4) */
    case 133: return  8;  /* KeRemoveByKeyDeviceQueue (2) */
    case 134: return  4;  /* KeRemoveDeviceQueue (1) */
    case 135: return  8;  /* KeRemoveEntryDeviceQueue (2) */
    case 136: return  4;  /* KeRemoveQueue (1) */
    case 138: return  4;  /* KeResetEvent (1) */
    case 140: return  4;  /* KeResumeThread (1) */
    case 141: return  4;  /* KeRundownQueue (1) */
    case 146: return  8;  /* KeSetEventBoostPriority (2) */
    case 147: return  8;  /* KeSetPriorityProcess (2) */
    case 148: return  8;  /* KeSetPriorityThread (2) */
    case 152: return  4;  /* KeSuspendThread (1) */
    case 155: return  4;  /* KeTestAlertThread (1) */
    case 162: return  0;  /* KiBugCheckData (void/data) */
    case 163: return  4;  /* KiUnlockDispatcherDatabase (1) */

    /* Mm */
    case 174: return  4;  /* MmIsAddressValid (1) */
    case 374: return  8;  /* MmDbgAllocateMemory (2) */
    case 375: return  8;  /* MmDbgFreeMemory (2) */
    case 376: return  0;  /* MmDbgQueryAvailablePages (void) */
    case 377: return  8;  /* MmDbgReleaseAddress (2) */
    case 378: return  8;  /* MmDbgWriteCheck (2) */

    /* Nt */
    case 201: return 12;  /* NtOpenDirectoryObject (3) */
    case 208: return 28;  /* NtQueryDirectoryObject (7) */
    case 209: return 16;  /* NtQueryEvent (4) */
    case 212: return 20;  /* NtQueryIoCompletion (5) */
    case 213: return 20;  /* NtQueryMutant (5) */
    case 214: return 20;  /* NtQuerySemaphore (5) */
    case 216: return 20;  /* NtQueryTimer (5) */

    /* Ob */
    case 239: return 28;  /* ObCreateObject (7) */
    case 241: return 24;  /* ObInsertObject (6) */
    case 242: return  4;  /* ObMakeTemporaryObject (1) */
    case 244: return 20;  /* ObOpenObjectByPointer (5) */
    case 248: return  4;  /* ObReferenceObjectByPointer (1) */

    /* Ps */
    case 254: return 28;  /* PsCreateSystemThread (7) */
    case 256: return  4;  /* PsQueryStatistics (1) */
    case 257: return  8;  /* PsSetCreateThreadNotifyRoutine (2) */

    /* Rtl */
    case 281: return 12;  /* RtlExtendedIntegerMultiply (3) */
    case 282: return 16;  /* RtlExtendedLargeIntegerDivide (4) */
    case 283: return 16;  /* RtlExtendedMagicDivide (4) */
    case 303: return  4;  /* RtlRaiseStatus (1) */
    case 361: return  0;  /* RtlSnprintf - __cdecl, caller cleans */
    case 362: return  0;  /* RtlSprintf - __cdecl, caller cleans */
    case 363: return  0;  /* RtlVsnprintf - __cdecl, caller cleans */
    case 364: return  0;  /* RtlVsprintf - __cdecl, caller cleans */

    /* Port I/O */
    case 329: return 12;  /* READ_PORT_BUFFER_UCHAR (3) */
    case 330: return 12;  /* READ_PORT_BUFFER_USHORT (3) */
    case 331: return 12;  /* READ_PORT_BUFFER_ULONG (3) */
    case 332: return 12;  /* WRITE_PORT_BUFFER_UCHAR (3) */

    /* Not 0: a genuine zero-argument function and an ordinal nobody has
     * written down are both "pop nothing", but only one of them is a
     * problem, and the warning below could not tell them apart -- it
     * accused FscGetCacheSize, which really does take no arguments. */
    default:  return -1;  /* DATA exports or truly unknown */
    }
}

static bridge_func_t bridge_for_ordinal(ULONG ordinal)
{
    switch (ordinal) {
    /* Threading */
    case 255: return bridge_PsCreateSystemThreadEx;
    case 258: return bridge_PsTerminateSystemThread;

    /* File/Handle */
    case 187: return bridge_NtClose;
    case 190: return bridge_NtCreateFile;
    case 279: return bridge_RtlEqualString;
    case 289: return bridge_RtlInitAnsiString;
    case 195: return bridge_NtDeleteFile;
    case 196: return bridge_NtDeviceIoControlFile;
    case 198: return bridge_NtFlushBuffersFile;
    case 200: return bridge_NtFsControlFile;
    case 202: return bridge_NtOpenFile;
    case 203: return bridge_NtOpenSymbolicLinkObject;
    case 207: return bridge_NtQueryDirectoryFile;
    case 210: return bridge_NtQueryFullAttributesFile;
    case 211: return bridge_NtQueryInformationFile;
    case 218: return bridge_NtQueryVolumeInformationFile;
    case 219: return bridge_NtReadFile;
    case 312: return bridge_RtlUnwind;
    case 327: return bridge_XeLoadSection;
    case 328: return bridge_XeUnloadSection;
    case 226: return bridge_NtSetInformationFile;
    case 236: return bridge_NtWriteFile;

    /* Memory - contiguous */
    case 165: return bridge_MmAllocateContiguousMemory;
    case 166: return bridge_MmAllocateContiguousMemoryEx;
    case 171: return bridge_MmFreeContiguousMemory;
    case 173: return bridge_MmGetPhysicalAddress;
    case 182: return bridge_MmSetAddressProtect;
    case 181: return bridge_MmQueryStatistics;

    /* Memory - virtual */
    case 184: return bridge_NtAllocateVirtualMemory;
    case 199: return bridge_NtFreeVirtualMemory;
    case 215: return bridge_NtQuerySymbolicLinkObject;
    case 217: return bridge_NtQueryVirtualMemory;

    /* Pool */
    case  14: return bridge_ExAllocatePool;
    case  15: return bridge_ExAllocatePoolWithTag;
    case  23: return bridge_ExQueryPoolBlockSize;
    case 268: return bridge_RtlCompareMemory;
    case 269: return bridge_RtlCompareMemoryUlong;
    case  35: return bridge_FscGetCacheSize;
    case  37: return bridge_FscSetCacheSize;
    case  24: return bridge_ExQueryNonVolatileSetting;

    /* IRQL */
    case 160: return bridge_KfRaiseIrql;
    case 161: return bridge_KfLowerIrql;
    case 129: return bridge_KeRaiseIrqlToDpcLevel;

    /* Critical sections */
    case 291: return bridge_RtlInitializeCriticalSection;
    /* Wreckless asks for the AV pack during D3D device creation; unbridged it
     * read 0, which is "no pack connected". Writes one ULONG through a guest
     * pointer it is given and nothing else, and XBOX_TO_NATIVE turns a guest
     * NULL into a host NULL so xbox_AvSendTVEncoderOption's own !Result guard
     * still fires. */
    case   2: return bridge_AvSendTVEncoderOption;
    /* Reads a LARGE_INTEGER and fills a TIME_FIELDS, both at caller-supplied
     * guest addresses -- the case the NOT ROUTED note below names as fine. */
    case 305: return bridge_RtlTimeToTimeFields;
    case 277: return bridge_RtlEnterCriticalSection;
    case 294: return bridge_RtlLeaveCriticalSection;

    /* Timing */
    case 126: return bridge_KeQueryPerformanceCounter;
    case 127: return bridge_KeQueryPerformanceFrequency;
    case 128: return bridge_KeQuerySystemTime;
    case 149: return bridge_KeSetTimer;
    case 150: return bridge_KeSetTimerEx;

    /* DPC / Timer init */
    case 107: return bridge_KeInitializeDpc;
    case 119: return bridge_KeInsertQueueDpc;
    case 137: return bridge_KeRemoveQueueDpc;
    case 153: return bridge_KeSynchronizeExecution;
    case 113: return bridge_KeInitializeTimerEx;

    /* NV2A interrupt plumbing */
    case  44: return bridge_HalGetInterruptVector;
    case  98: return bridge_KeConnectInterrupt;
    case 109: return bridge_KeInitializeInterrupt;
    case  47: return bridge_HalRegisterShutdownNotification;
    case 168: return bridge_MmClaimGpuInstanceMemory;

    /* Synchronization */
    case 189: return bridge_NtCreateEvent;
    case 145: return bridge_KeSetEvent;
    case 159: return bridge_KeWaitForSingleObject;
    case  99: return bridge_KeDelayExecutionThread;
    case 179: return bridge_MmQueryAddressProtect;
    case 232: return bridge_NtUserIoApcDispatcher;
    case  95: return bridge_KeBugCheck;
    case  96: return bridge_KeBugCheckEx;
    case 186: return bridge_NtClearEvent;
    case 205: return bridge_NtPulseEvent;
    case 225: return bridge_NtSetEvent;
    case 233: return bridge_NtWaitForSingleObject;
    case 234: return bridge_NtWaitForSingleObjectEx;
    case 235: return bridge_NtWaitForMultipleObjectsEx;
    case 238: return bridge_NtYieldExecution;

    /* Hardware */
    case   9: return bridge_HalReadSMCTrayState;
    case  49: return bridge_HalReturnToFirmware;

    /* Display */
    case   3: return bridge_AvSetDisplayMode;

    /* I/O */
    case  66: return bridge_IoCreateFile;
    case  65: return bridge_IoCreateDevice;
    case  67: return bridge_IoCreateSymbolicLink;
    case 188: return bridge_NtCreateDirectoryObject;
    case 246: return bridge_ObReferenceObjectByHandle;

    /* Memory - I/O mapping */
    case 177: return bridge_MmMapIoSpace;
    case 178: return bridge_MmPersistContiguousMemory;

    /* RTL */
    case 301: return bridge_RtlNtStatusToDosError;
    case 302: return bridge_RtlRaiseException;

    /* Section B: per-ordinal bridges (261-321), defined in the splice above. */
    case 261: return bridge_RtlAppendStringToString;
    case 262: return bridge_RtlAppendUnicodeStringToString;
    case 263: return bridge_RtlAppendUnicodeToString;
    case 264: return bridge_RtlAssert;
    case 265: return bridge_RtlCaptureContext;
    case 266: return bridge_RtlCaptureStackBackTrace;
    case 267: return bridge_RtlCharToInteger;
    case 270: return bridge_RtlCompareString;
    case 271: return bridge_RtlCompareUnicodeString;
    case 272: return bridge_RtlCopyString;
    case 273: return bridge_RtlCopyUnicodeString;
    case 274: return bridge_RtlCreateUnicodeString;
    case 275: return bridge_RtlDowncaseUnicodeChar;
    case 276: return bridge_RtlDowncaseUnicodeString;
    case 278: return bridge_RtlEnterCriticalSectionAndRegion;
    case 280: return bridge_RtlEqualUnicodeString;
    case 284: return bridge_RtlFillMemory;
    case 287: return bridge_RtlFreeUnicodeString;
    case 288: return bridge_RtlGetCallersAddress;
    case 292: return bridge_RtlIntegerToChar;
    case 293: return bridge_RtlIntegerToUnicodeString;
    case 295: return bridge_RtlLeaveCriticalSectionAndRegion;
    case 296: return bridge_RtlLowerChar;
    case 297: return bridge_RtlMapGenericMask;
    case 298: return bridge_RtlMoveMemory;
    case 299: return bridge_RtlMultiByteToUnicodeN;
    case 300: return bridge_RtlMultiByteToUnicodeSize;
    case 306: return bridge_RtlTryEnterCriticalSection;
    case 307: return bridge_RtlUlongByteSwap;
    case 309: return bridge_RtlUnicodeStringToInteger;
    case 310: return bridge_RtlUnicodeToMultiByteN;
    case 311: return bridge_RtlUnicodeToMultiByteSize;
    case 313: return bridge_RtlUpcaseUnicodeChar;
    case 314: return bridge_RtlUpcaseUnicodeString;
    case 315: return bridge_RtlUpcaseUnicodeToMultiByteN;
    case 316: return bridge_RtlUpperChar;
    case 317: return bridge_RtlUpperString;
    case 318: return bridge_RtlUshortByteSwap;
    case 319: return bridge_RtlWalkFrameChain;
    case 320: return bridge_RtlZeroMemory;
    case 321: return bridge_XboxEEPROMKey;


    /* Routed. The XcRC4 pair was turned OFF mid-bisect and never turned back
     * on. Both pass the memory-model bar: a guest RC4_CONTEXT and a guest data
     * buffer, every access translated through XBOX_TO_NATIVE, no allocation
     * and no host pointer returned. Unrouted, savegame/EEPROM code that used
     * RC4 silently did nothing. */
    case 338: return bridge_XcRC4Key;
    case 339: return bridge_XcRC4Crypt;

    /* Routed. The lesson of the block that used to sit here was that an
     * xbox_* existence does not make a wrapper mechanical: each candidate has
     * to be checked for which side owns the allocation and whether an
     * out-pointer must carry a guest VA. IoCreateDevice was fixed by
     * allocating the device object in guest memory; ExFreePool below answers
     * through the guest heap; MmUnmapIoSpace/IoDeleteDevice do the same.
     *
     * The three beside them were parked, never broken: AvGetSavedDataAddress
     * returns a ULONG value, KeCancelTimer takes a guest KTIMER through
     * XBOX_TO_NATIVE, KeDisconnectInterrupt takes a guest KINTERRUPT the same
     * way. None of them allocates, frees, or hands back a host pointer. */
    case   1: return bridge_AvGetSavedDataAddress;
    case  17: return bridge_ExFreePool;
    case  97: return bridge_KeCancelTimer;
    case 100: return bridge_KeDisconnectInterrupt;
    /* Routed: thread base priority, queried and set. Neither allocates,
     * frees, nor returns a pointer -- each takes a thread handle and a
     * LONG. Half-Life 2 calls both while starting its worker threads,
     * and unbridged they returned 0, so every thread read its own base
     * priority as 0 and any priority the title set was discarded. */
    case 124: return bridge_KeQueryBasePriorityThread;
    case 143: return bridge_KeSetBasePriorityThread;
    /* Routed. Both clear the memory-model bar above: neither allocates,
     * frees, nor hands back a host pointer. KeStallExecutionProcessor takes a
     * microsecond count and busy-waits -- no pointers at all.
     * MmLockUnlockBufferPages takes (BaseAddress, Length, UnlockPages) and
     * pins physical pages, which is a no-op on the host; XBOX_TO_NATIVE is the
     * correct marshalling for its one address argument, and it writes nothing
     * through it.
     *
     * Half-Life 2 calls both during C++ static initialisation. Unbridged they
     * returned 0 without stalling or locking anything -- harmless in isolation,
     * but they are exactly the kind of silent no-op that makes a later failure
     * unattributable. */
    case 151: return bridge_KeStallExecutionProcessor;
    case 175: return bridge_MmLockUnlockBufferPages;
    /* Routed, both checked against the memory-model bar above.
     *
     * MmQueryAllocationSize now answers from the guest heap's block table
     * instead of the host's VirtualQuery, so nothing crosses the two worlds.
     *
     * NtCreateMutant creates a host mutex and hands it back through
     * bridge_write_handle, which is a guest token -- the same shape as
     * NtCreateEvent, which has been routed all along. It allocates no guest
     * memory and returns no host pointer.
     *
     * The Xbox Dashboard needs the mutant: its audio thread creates one during
     * the first tick, and unbridged the call returned STATUS_SUCCESS without
     * writing a handle, so the main thread waited on five events that nothing
     * would ever signal. */
    case 180: return bridge_MmQueryAllocationSize;
    case 192: return bridge_NtCreateMutant;
    case 221: return bridge_NtReleaseMutant;
    /* Routed. Checked against the memory-model warning above rather than
     * assumed mechanical: NtResumeThread takes a handle token and writes a
     * 4-byte suspend count through an optional out-parameter. Guest ULONG and
     * host ULONG are both 4 bytes, XBOX_TO_NATIVE already maps NULL to NULL,
     * and xbox_NtResumeThread checks the pointer before writing. Nothing
     * allocates, frees, or hands back a host pointer -- which is what
     * disqualified IoCreateDevice and ExFreePool.
     *
     * Halo 2276 calls this immediately before its first camera frustum build;
     * unbridged it returned 0 (STATUS_SUCCESS) without resuming anything, so a
     * thread the title had created suspended never started. */
    case 224: return bridge_NtResumeThread;
    case 231: return bridge_NtSuspendThread;
    /* Routed. ObfDereferenceObject is the fastcall partner of 251 (see its
     * wrapper) and only touches the object's reference count; PhyGetLinkState
     * reports link-up and PhyInitialize is a successful no-op. None of the
     * three allocates, frees, or hands back a host pointer; PhyGetLinkState is
     * what titles poll for Ethernet presence before selecting their network
     * path. */
    case 250: return bridge_ObfDereferenceObject;
    case 252: return bridge_PhyGetLinkState;
    case 253: return bridge_PhyInitialize;
    /* Routed. The memory-model note above already names this group as the
     * safe kind: each one reads or writes bytes at an address the caller
     * supplied, and none allocates, frees, or hands back a host pointer.
     *
     * Unbridged they returned 0 without hashing anything, which is invisible
     * until something checks a digest. The Xbox Dashboard verifies each XIP
     * archive it loads against a 20-byte digest in its own table
     * (sub_00034924) and calls HalReturnToFirmware(4) when the compare fails
     * -- so a no-op SHA does not corrupt anything, it reboots the console. */
    case 335: return bridge_XcSHAInit;
    case 336: return bridge_XcSHAUpdate;
    case 337: return bridge_XcSHAFinal;
    case 340: return bridge_XcHMAC;
    case 346: return bridge_XcDESKeyParity;

    /* Routed. Each of these was checked against the memory-model bar
     * described above before being added: reads or writes only happen at
     * caller-supplied guest addresses, and nothing allocates, frees, or hands
     * back a host pointer. Two of them (MmUnmapIoSpace, IoDeleteDevice) free
     * guest memory, so they deliberately answer through the guest heap rather
     * than calling the xbox_* host-heap version -- see the wrappers. */
    case  29: return bridge_ExSaveNonVolatileSetting;
    case  38: return bridge_HalClearSoftwareInterrupt;
    case  45: return bridge_HalReadSMBusValue;
    case  46: return bridge_HalReadWritePCISpace;
    case  48: return bridge_HalRequestSoftwareInterrupt;
    case  50: return bridge_HalWriteSMBusValue;
    case  68: return bridge_IoDeleteDevice;
    case  93: return bridge_KeAlertThread;
    case 125: return bridge_KeQueryInterruptTime;
    case 139: return bridge_KeRestoreFloatingPointState;
    case 142: return bridge_KeSaveFloatingPointState;
    case 158: return bridge_KeWaitForMultipleObjects;
    case 183: return bridge_MmUnmapIoSpace;
    case 193: return bridge_NtCreateSemaphore;
    case 222: return bridge_NtReleaseSemaphore;
    case 228: return bridge_NtSetSystemTime;
    case 247: return bridge_ObReferenceObjectByName;
    case 251: return bridge_ObfReferenceObject;
    case 290: return bridge_RtlInitUnicodeString;
    case 304: return bridge_RtlTimeFieldsToTime;

    /* Routed. The next batch is every remaining xbox_* implementation that
     * clears the memory-model bar, split by category:
     *
     *  - HAL/AV/port-I/O and the I/O Manager stubs all take or produce value
     *    arguments and caller-supplied guest structures; none of them returns
     *    a pointer the title dereferences. IofCallDriver/IofCompleteRequest
     *    are __fastcall (ns in ecx/edx).
     *  - The Xc* entries are documented stubs (no Xbox Live, no on-console key
     *    derivation); pointers are translated but never dereferenced.
     *  - MmAllocateSystemMemory/MmCreateKernelStack answer through the guest
     *    heap rather than VirtualAlloc so the title sees a 32-bit guest VA;
     *    their frees pair with them.
     *  - NtDuplicateObject dups a real native handle and hands it back as a
     *    fresh guest token; RtlRip logs guest strings; the ANSI<->Unicode
     *    conversion bridges do the whole conversion in guest memory (their
     *    xbox_* versions write host pointers into 4-byte guest slots).
     */
    case   4: return bridge_AvSetSavedDataAddress;
    case   5: return bridge_DbgBreakPoint;
    case  39: return bridge_HalDisableSystemInterrupt;
    case 360: return bridge_HalInitiateShutdown;
    case 358: return bridge_HalIsResetOrShutdownPending;
    case 333: return bridge_WRITE_PORT_BUFFER_USHORT;
    case 334: return bridge_WRITE_PORT_BUFFER_ULONG;

    case  61: return bridge_IoBuildDeviceIoControlRequest;
    case  62: return bridge_IoBuildSynchronousFsdRequest;
    case  69: return bridge_IoDeleteSymbolicLink;
    case  73: return bridge_IoInitializeIrp;
    case  74: return bridge_IoInvalidDeviceRequest;
    case  79: return bridge_IoSetIoCompletion;
    case  81: return bridge_IoStartNextPacket;
    case  82: return bridge_IoStartNextPacketByKey;
    case  83: return bridge_IoStartPacket;
    case  84: return bridge_IoSynchronousDeviceIoControlRequest;
    case  85: return bridge_IoSynchronousFsdRequest;
    case  86: return bridge_IofCallDriver;
    case  87: return bridge_IofCompleteRequest;
    case 359: return bridge_IoMarkIrpMustComplete;

    case 176: return bridge_MmLockUnlockPhysicalPage;
    /* Allocator and free together: both answer from the guest heap, and the
     * allocator page-aligns and zeroes because that is what the console's
     * page allocator returns and callers assume it. */
    case 167: return bridge_MmAllocateSystemMemory;
    case 172: return bridge_MmFreeSystemMemory;
    case 169: return bridge_MmCreateKernelStack;
    case 170: return bridge_MmDeleteKernelStack;

    case 341: return bridge_XcPKEncPublic;
    case 342: return bridge_XcPKDecPrivate;
    case 343: return bridge_XcPKGetKeyLen;
    case 344: return bridge_XcVerifyPKCS1Signature;
    case 345: return bridge_XcModExp;
    case 347: return bridge_XcKeyTable;
    case 348: return bridge_XcBlockCrypt;
    case 349: return bridge_XcBlockCryptCBC;
    case 350: return bridge_XcCryptService;
    case 351: return bridge_XcUpdateCrypto;

    case 352: return bridge_RtlRip;
    case 260: return bridge_RtlAnsiStringToUnicodeString;
    case 308: return bridge_RtlUnicodeStringToAnsiString;
    case 197: return bridge_NtDuplicateObject;

    /* Data exports */
    case 102: return bridge_MmGlobalData;
    case 120: return bridge_KeInterruptTime;
    case 154: return bridge_KeSystemTime;
    case 240: return bridge_ObDirectoryObjectType;
    case 245: return bridge_ObpObjectHandleTable;
    case 249: return bridge_ObSymbolicLinkObjectType;

    /* Dbg */
    case   6: return bridge_DbgBreakPointWithStatus;
    case   7: return bridge_DbgLoadImageSymbols;
    case   8: return bridge_DbgPrint;
    case  10: return bridge_DbgPrompt;
    case  11: return bridge_DbgUnLoadImageSymbols;

    /* Ex */
    case  12: return bridge_ExAcquireReadWriteLockExclusive;
    case  13: return bridge_ExAcquireReadWriteLockShared;
    case  18: return bridge_ExInitializeReadWriteLock;
    case  19: return bridge_ExInterlockedAddLargeInteger;
    case  20: return bridge_ExInterlockedAddLargeStatistic;
    case  21: return bridge_ExInterlockedCompareExchange64;
    case  25: return bridge_ExReadWriteRefurbInfo;
    case  26: return bridge_ExRaiseException;
    case  27: return bridge_ExRaiseStatus;
    case  28: return bridge_ExReleaseReadWriteLock;

    /* ExfInterlocked */
    case  32: return bridge_ExfInterlockedInsertHeadList;
    case  33: return bridge_ExfInterlockedInsertTailList;
    case  34: return bridge_ExfInterlockedRemoveHeadList;

    /* Fsc */
    case  36: return bridge_FscInvalidateIdleBlocks;

    /* Hal */
    case  43: return bridge_HalEnableSystemInterrupt;
    case 365: return bridge_HalEnableSecureTrayEject;
    case 366: return bridge_HalWriteSMCScratchRegister;

    /* Interlocked */
    case  51: return bridge_InterlockedCompareExchange;
    case  52: return bridge_InterlockedDecrement;
    case  53: return bridge_InterlockedIncrement;
    case  54: return bridge_InterlockedExchange;
    case  55: return bridge_InterlockedExchangeAdd;
    case  56: return bridge_InterlockedFlushSList;
    case  57: return bridge_InterlockedPopEntrySList;
    case  58: return bridge_InterlockedPushEntrySList;

    /* Io */
    case  59: return bridge_IoAllocateIrp;
    case  60: return bridge_IoBuildAsynchronousFsdRequest;
    case  63: return bridge_IoCheckShareAccess;
    case  72: return bridge_IoFreeIrp;
    case  75: return bridge_IoQueryFileInformation;
    case  76: return bridge_IoQueryVolumeInformation;
    case  77: return bridge_IoQueueThreadIrp;
    case  78: return bridge_IoRemoveShareAccess;
    case  80: return bridge_IoSetShareAccess;
    case  90: return bridge_IoDismountVolume;
    case  91: return bridge_IoDismountVolumeByName;

    /* Kd */
    case  88: return bridge_KdDebuggerEnabled;
    case  89: return bridge_KdDebuggerNotPresent;

    /* Ke (new) */
    case  92: return bridge_KeAlertResumeThread;
    case  94: return bridge_KeBoostPriorityThread;
    case 101: return bridge_KeEnterCriticalRegion;
    case 103: return bridge_KeGetCurrentIrql;
    case 104: return bridge_KeGetCurrentThread;
    case 105: return bridge_KeInitializeApc;
    case 106: return bridge_KeInitializeDeviceQueue;
    case 108: return bridge_KeInitializeEvent;
    case 110: return bridge_KeInitializeMutant;
    case 111: return bridge_KeInitializeQueue;
    case 112: return bridge_KeInitializeSemaphore;
    case 114: return bridge_KeInsertByKeyDeviceQueue;
    case 115: return bridge_KeInsertDeviceQueue;
    case 116: return bridge_KeInsertHeadQueue;
    case 117: return bridge_KeInsertQueue;
    case 118: return bridge_KeInsertQueueApc;
    case 121: return bridge_KeIsExecutingDpc;
    case 122: return bridge_KeLeaveCriticalRegion;
    case 123: return bridge_KePulseEvent;
    case 130: return bridge_KeRaiseIrqlToSynchLevel;
    case 131: return bridge_KeReleaseMutant;
    case 132: return bridge_KeReleaseSemaphore;
    case 133: return bridge_KeRemoveByKeyDeviceQueue;
    case 134: return bridge_KeRemoveDeviceQueue;
    case 135: return bridge_KeRemoveEntryDeviceQueue;
    case 136: return bridge_KeRemoveQueue;
    case 138: return bridge_KeResetEvent;
    case 140: return bridge_KeResumeThread;
    case 141: return bridge_KeRundownQueue;
    case 144: return bridge_KeSetDisableBoostThread;
    case 146: return bridge_KeSetEventBoostPriority;
    case 147: return bridge_KeSetPriorityProcess;
    case 148: return bridge_KeSetPriorityThread;
    case 152: return bridge_KeSuspendThread;
    case 155: return bridge_KeTestAlertThread;
    case 162: return bridge_KiBugCheckData;
    case 163: return bridge_KiUnlockDispatcherDatabase;

    /* Mm */
    case 174: return bridge_MmIsAddressValid;
    case 374: return bridge_MmDbgAllocateMemory;
    case 375: return bridge_MmDbgFreeMemory;
    case 376: return bridge_MmDbgQueryAvailablePages;
    case 377: return bridge_MmDbgReleaseAddress;
    case 378: return bridge_MmDbgWriteCheck;

    /* Nt */
    case 185: return bridge_NtCancelTimer;
    case 191: return bridge_NtCreateIoCompletion;
    case 194: return bridge_NtCreateTimer;
    case 201: return bridge_NtOpenDirectoryObject;
    case 204: return bridge_NtProtectVirtualMemory;
    case 206: return bridge_NtQueueApcThread;
    case 208: return bridge_NtQueryDirectoryObject;
    case 209: return bridge_NtQueryEvent;
    case 212: return bridge_NtQueryIoCompletion;
    case 213: return bridge_NtQueryMutant;
    case 214: return bridge_NtQuerySemaphore;
    case 216: return bridge_NtQueryTimer;
    case 220: return bridge_NtReadFileScatter;
    case 223: return bridge_NtRemoveIoCompletion;
    case 227: return bridge_NtSetIoCompletion;
    case 229: return bridge_NtSetTimerEx;
    case 230: return bridge_NtSignalAndWaitForSingleObjectEx;
    case 237: return bridge_NtWriteFileGather;

    /* Ob */
    case 239: return bridge_ObCreateObject;
    case 241: return bridge_ObInsertObject;
    case 242: return bridge_ObMakeTemporaryObject;
    case 243: return bridge_ObOpenObjectByName;
    case 244: return bridge_ObOpenObjectByPointer;
    case 248: return bridge_ObReferenceObjectByPointer;

    /* Ps */
    case 254: return bridge_PsCreateSystemThread;
    case 256: return bridge_PsQueryStatistics;
    case 257: return bridge_PsSetCreateThreadNotifyRoutine;

    /* Rtl */
    case 281: return bridge_RtlExtendedIntegerMultiply;
    case 282: return bridge_RtlExtendedLargeIntegerDivide;
    case 283: return bridge_RtlExtendedMagicDivide;
    case 285: return bridge_RtlFillMemoryUlong;
    case 286: return bridge_RtlFreeAnsiString;
    case 303: return bridge_RtlRaiseStatus;
    case 361: return bridge_RtlSnprintf;
    case 362: return bridge_RtlSprintf;
    case 363: return bridge_RtlVsnprintf;
    case 364: return bridge_RtlVsprintf;

    /* Port I/O */
    case 329: return bridge_READ_PORT_BUFFER_UCHAR;
    case 330: return bridge_READ_PORT_BUFFER_USHORT;
    case 331: return bridge_READ_PORT_BUFFER_ULONG;
    case 332: return bridge_WRITE_PORT_BUFFER_UCHAR;

    default:  return NULL;
    }
}

/* ── Per-slot bridge functions (resolved at init) ────────── */

static bridge_func_t g_slot_bridges[XBOX_KERNEL_THUNK_TABLE_SIZE];
static int g_slot_arg_bytes[XBOX_KERNEL_THUNK_TABLE_SIZE];
static uint8_t g_slot_arg_unknown[XBOX_KERNEL_THUNK_TABLE_SIZE];

/* Xbox VA to sample around each bridge call; 0 = off. See dispatch. */
uint32_t g_kernel_watch_va = 0;

/* Arm the watch from the environment.
 *
 * The facility existed but nothing set it, so it was unreachable.
 * RECOMP_KERNEL_WATCH=<guest addr> samples that dword either side of every
 * bridge call and names the ordinal that changed it -- which is the one fact
 * a hardware watchpoint cannot give, because a bridge corrupting Xbox memory
 * faults inside ntdll with no recompiled frame to blame.
 *
 * A change seen between the previous call's "after" and this call's "before"
 * is guest code, not a bridge, which is just as useful to know. */
static void kernel_watch_arm_once(void)
{
    static int done;
    const char *env;
    if (done)
        return;
    done = 1;
    env = recomp_env(RENV_KERNEL_WATCH);
    if (env)
        g_kernel_watch_va = (uint32_t)strtoul(env, NULL, 0);
}

/* Current dispatching slot */
static RECOMP_TLS int g_kernel_dispatch_slot = -1;

static void kernel_thunk_dispatch_body(void);

/* The guest CPU lock (RECOMP_GUEST_LOCK=1).
 *
 * The Xbox has one CPU: two guest threads never run guest code at the same
 * instant, and titles lean on that without knowing it -- a worker fills a
 * buffer and sets a flag with plain stores, and the reader trusts the order.
 * Here every guest thread runs on its own host core, and the lifted C gives
 * no ordering either. T()NY crashes somewhere different on every run
 * once its loader workers start.
 *
 * With the lock on, a guest thread holds it while it runs guest code and
 * lets go for the length of every kernel call -- the waits, sleeps and I/O
 * where the console's scheduler would switch threads anyway. Host threads
 * that only run a guest callback (vblank, interrupts) never take it.
 *
 * The lock itself, its hand-off to a waiting thread, the yield a lowered
 * spin-wait makes and the preemption at the lifted code's loop back edges
 * are kernel_guest_cpu.c; these are the bridge's entry points. */

/* Called once on each host thread that runs a guest thread, before its first
 * guest instruction. */
void guest_cpu_join(void)
{
    xbox_GuestCpuJoin();
}

void guest_cpu_part(void)
{
    xbox_GuestCpuPart();
}

/* A guest thread lets go of the guest CPU for the length of every kernel
 * call, and takes it back when it had it. A guest routine a bridge runs (an
 * APC, an unwind handler) makes its own kernel calls through here too: they
 * find the CPU as the bridge's callback entry left it and restore that, so
 * the routine returns into the bridge holding what it held. */
static void kernel_thunk_dispatch(void)
{
    int slot = g_kernel_dispatch_slot;
    uint32_t ordinal = slot >= 0 && slot < XBOX_KERNEL_THUNK_TABLE_SIZE
                       ? g_slot_ordinals[slot] : 0;
    int held;

    /* The bridge entry and exit are stop points (RECOMP_DEBUG=reset_probe);
     * the state says a wait in between is a thread already stopped. */
    xbox_GuestUnwindPoint(XBOX_UNWIND_BRIDGE, ordinal);
    xbox_ResetProbeHit(XBOX_RESET_STOP_BRIDGE, ordinal);
    xbox_ResetProbeState(XBOX_RESET_IN_BRIDGE, ordinal);
    held = xbox_GuestCpuRelease(XBOX_GUEST_CPU_KERNEL, ordinal);
    kernel_thunk_dispatch_body();
    xbox_ResetProbeState(XBOX_RESET_RUN, 0);
    xbox_ResetProbeHit(XBOX_RESET_STOP_BRIDGE, ordinal);
    xbox_GuestUnwindPoint(XBOX_UNWIND_BRIDGE, ordinal);
    if (xbox_GuestDetOn())
        xbox_GuestDetTraceCall(ordinal, g_xbox_kernel_caller, g_eax);
    if (held)
        xbox_GuestCpuAcquire();
}

/* The [KERNEL] summary block: the cumulative call count, the call this one
 * happened to be, and the six most-called ordinals since boot. */
static void kernel_summary_print(const char *why, ULONG ordinal, int slot,
                                 uint32_t esp)
{
    /* On the stack: the periodic block and an exit report can run at once,
     * on different threads. */
    unsigned char shown_ord[XBOX_KERNEL_THUNK_TABLE_SIZE];
    int r, shown;

    fprintf(stderr, "  [KERNEL] summary%s%s%s: %lld total calls, latest ordinal %u (slot %d) esp=0x%08X\n",
            why ? " (" : "", why ? why : "", why ? ")" : "",
            g_kernel_call_count, (unsigned)ordinal, slot, esp);
    /* And which ones, ranked. "Latest" names whatever the sample
     * happened to land on; the question behind this line is what a
     * title sitting still is actually asking the kernel for, and
     * that wants counting rather than sampling. The counters are read
     * unsynchronised, a deliberate snapshot: the watchdog calls this for
     * a wedged thread that may hold any lock there could be. */
    memset(shown_ord, 0, sizeof shown_ord);
    for (shown = 0; shown < 6; shown++) {
        int best = -1;
        for (r = 0; r < XBOX_KERNEL_THUNK_TABLE_SIZE; r++)
            if (g_ordinal_calls[r] && !shown_ord[r]
                && (best < 0 || g_ordinal_calls[r] > g_ordinal_calls[best]))
                best = r;
        if (best < 0)
            break;
        shown_ord[best] = 1;
        fprintf(stderr, "  [KERNEL]   ordinal %3d x%llu\n", best,
                (unsigned long long)g_ordinal_calls[best]);
    }
    fflush(stderr);
}

/* Every 2 s the block repeated the same six ordinals for the whole run, on
 * whichever guest thread's call landed on the tick; once at exit and in the
 * watchdog's hang report says the same. RECOMP_TRACE=kernel_summary brings
 * the periodic form back. */
static int kernel_summary_trace(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_KERNEL_SUMMARY) ? 1 : 0;
    return on;
}

/* The call the latest dispatch was, for the exit and watchdog reports, which
 * run on threads that are not the caller's (g_esp is thread-local). */
static ULONG    s_last_ordinal;
static int      s_last_slot;
static uint32_t s_last_esp;
static int      s_summary_hooked;
static int      s_summary_done;

/* Once, by whichever exit gets there first: on POSIX a firmware exit also
 * runs atexit, and a window close can race the main thread's exit. */
void xbox_kernel_summary_report(const char *why)
{
    if (g_kernel_call_count == 0 || __atomic_exchange_n(&s_summary_done, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    kernel_summary_print(why,
                         __atomic_load_n(&s_last_ordinal, __ATOMIC_RELAXED),
                         __atomic_load_n(&s_last_slot, __ATOMIC_RELAXED),
                         __atomic_load_n(&s_last_esp, __ATOMIC_RELAXED));
}

static void kernel_summary_at_exit(void)
{
    xbox_kernel_summary_report("exit");
}

static void kernel_thunk_dispatch_body(void)
{
    int slot = g_kernel_dispatch_slot;
    bridge_func_t bridge;
    ULONG ordinal;

    /* A kernel call is the gate holder's safe point: an interrupt posted
     * while it held the gate runs here, before the bridge reads its
     * arguments or takes any lock (xbox_IrqPost). After the slot is read,
     * since a kernel call in the routine sets it again. */
    xbox_IrqSafePoint();

    if (slot < 0 || slot >= XBOX_KERNEL_THUNK_TABLE_SIZE) {
        fprintf(stderr, "  [KERNEL] bad slot %d\n", slot);
        g_eax = 0;
        g_esp += 4;  /* pop dummy return address */
        return;
    }

    ordinal = g_slot_ordinals[slot];
    bridge = g_slot_bridges[slot];

    g_kernel_call_count++;
    if (ordinal < XBOX_KERNEL_THUNK_TABLE_SIZE)
        g_ordinal_calls[ordinal]++;
    if (xbox_ProfOn())
        xbox_ProfKernelCall(ordinal);

    if (KERNEL_LOG_ON()) {
        /* The guest return address sits at the top of the guest stack: the
         * caller pushed it before dispatching here. Logging it turns "some
         * function is calling this" into "this call site is", which is the
         * difference between guessing and knowing when a title recurses. */
        fprintf(stderr,
                "  [KERNEL] #%lld: ordinal %u (slot %d) esp=0x%08X ret=0x%08X\n",
                g_kernel_call_count, ordinal, slot, g_esp,
                g_esp ? BRIDGE_MEM32(g_esp) : 0);
        fflush(stderr);
    }

    __atomic_store_n(&s_last_ordinal, ordinal, __ATOMIC_RELAXED);
    __atomic_store_n(&s_last_slot, slot, __ATOMIC_RELAXED);
    __atomic_store_n(&s_last_esp, g_esp, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&s_summary_hooked, __ATOMIC_RELAXED)
        && !__atomic_exchange_n(&s_summary_hooked, 1, __ATOMIC_ACQ_REL)) {
        atexit(kernel_summary_at_exit);
        recomp_exit_hook_add(xbox_kernel_summary_report);  /* the windows' ExitProcess */
    }

    if (kernel_summary_trace()) {
        static DWORD last_summary_tick = 0;
        DWORD now = GetTickCount();
        if (last_summary_tick == 0) last_summary_tick = now;
        if (now - last_summary_tick >= 2000 && g_kernel_call_count > 200) {
            kernel_summary_print(NULL, ordinal, slot, g_esp);
            last_summary_tick = now;
        }
    }

    /* Pop the dummy return address that PUSH32(esp, 0) pushed before RECOMP_ICALL.
     * On real x86, "call [thunk]" pushes a real return address and "ret" pops it.
     * In our model, the bridge is called directly (not via the simulated stack),
     * so we must manually consume the dummy return address. */
    /* Keep the caller before popping it. A bridge that blocks -- a critical
     * section above all -- can then say which guest call site is holding the
     * lock, which is the one fact a deadlock report otherwise lacks. */
    g_xbox_kernel_caller = g_esp ? BRIDGE_MEM32(g_esp) : 0;
    g_esp += 4;

    /* Name the bridge that corrupts a watched dword.
     *
     * A bridge hands Xbox pointers to real Win32 calls, so a bad one has
     * Windows write into Xbox memory -- the resulting wild write has a stack
     * inside ntdll with no recompiled frame to blame, and a watchpoint just
     * says "something changed". Sampling either side of the call names the
     * ordinal directly, which is the one fact those tools cannot give.
     *
     * Set g_kernel_watch_va to arm; zero (the default) costs one compare. */
    uint32_t _watch_before = 0;
    kernel_watch_arm_once();
    if (g_kernel_watch_va) {
        _watch_before = BRIDGE_MEM32(g_kernel_watch_va);
        /* Reporting only on change misses the case that matters most: a value
         * that was already wrong before the first call sampled it. Printing
         * every sample under RECOMP_KERNEL_WATCH_ALL shows when it changed
         * even if no single bridge did it. */
        if (recomp_env(RENV_KERNEL_WATCH_ALL)) {
            static uint32_t seen = 0xDEADBEEFu;
            if (_watch_before != seen) {
                seen = _watch_before;
                fprintf(stderr, "  [KWATCH] 0x%08X = %08X before ordinal %u"
                                " (call #%lld)\n",
                        g_kernel_watch_va, _watch_before, ordinal,
                        g_kernel_call_count);
                fflush(stderr);
            }
        }
    }

    if (bridge) {
        bridge();
    } else {
        /* No specific bridge - return 0. Warn once per ordinal rather than
         * gating on g_kernel_call_count: a missing bridge is rare and is
         * usually the reason a game misbehaves, so it must not be swallowed
         * by the general call-trace throttle. Bounded to one line per slot. */
        static uint8_t warned[XBOX_KERNEL_THUNK_TABLE_SIZE];
        if (!warned[slot]) {
            warned[slot] = 1;
            fprintf(stderr, "  [KERNEL] WARNING: no bridge for ordinal %u (slot %d), returning 0\n",
                    ordinal, slot);
            /* "Returning 0" is the harmless half. The damaging half is the
             * stack: the Xbox kernel is stdcall, so the callee owes the caller
             * its arguments back, and an ordinal missing from
             * stdcall_args_for_ordinal() returns 0 bytes and leaves them
             * there. The caller's own `pop`s then run low by that much and it
             * returns with its callee-saved registers rotated -- silently,
             * frames away from here. Say so, because a title that dies of this
             * looks nothing like a title that is missing a kernel function. */
            if (g_slot_arg_unknown[slot])
                fprintf(stderr, "  [KERNEL]   ordinal %u has no entry in "
                        "stdcall_args_for_ordinal(). If it takes arguments, "
                        "this call is corrupting the caller's stack -- add its "
                        "argument size there before anything else.\n", ordinal);
            fflush(stderr);
        }
        g_eax = 0;
    }

    /* Clean stdcall args from the simulated stack.
     * On real x86, stdcall callee does "ret N" to pop the return address
     * and N bytes of arguments. We already popped the dummy return address
     * above; now pop the args. */
    g_esp += g_slot_arg_bytes[slot];

    if (g_kernel_watch_va) {
        uint32_t _after = BRIDGE_MEM32(g_kernel_watch_va);
        if (_after != _watch_before) {
            fprintf(stderr,
                    "  [KWATCH] ordinal %u changed Xbox VA 0x%08X: "
                    "%08X -> %08X\n",
                    ordinal, g_kernel_watch_va, _watch_before, _after);
            fflush(stderr);
        }
    }

    if (KERNEL_LOG_ON()) {
        fprintf(stderr, "  [KERNEL] → returned 0x%08X\n", g_eax);
        fflush(stderr);
    }
}

/* ── Dispatch lookup ────────────────────────────────────── */

/**
 * Look up a kernel thunk by synthetic VA.
 * Called as a fallback when recomp_lookup() returns NULL.
 */
recomp_func_t recomp_lookup_kernel(uint32_t xbox_va)
{
    if (xbox_va >= KERNEL_VA_BASE && xbox_va < KERNEL_VA_END) {
        int slot = (xbox_va - KERNEL_VA_BASE) / 4;
        if (slot >= 0 && slot < XBOX_KERNEL_THUNK_TABLE_SIZE) {
            g_kernel_dispatch_slot = slot;
            return kernel_thunk_dispatch;
        }
    }
    return NULL;
}

/* ── Initialization ─────────────────────────────────────── */

/*
 * Where this title's kernel thunk table lives. Defaults to the compile-time
 * constant, but every XBE puts it somewhere different (it comes from the
 * header's KernelImageThunkAddress), so xbox_MemoryLayoutInit() parses the
 * real address out of the binary and overrides it here.
 *
 * Halo build 2276 puts it at 0x00253090 against the default's 0x0036B7C0 --
 * without the override the bridge patches ordinals into whatever happens to
 * live at the wrong address and every kernel call goes somewhere arbitrary.
 */
static uint32_t g_thunk_table_base  = XBOX_KERNEL_THUNK_TABLE_BASE;
static uint32_t g_thunk_table_count = XBOX_KERNEL_THUNK_TABLE_SIZE;

/**
 * Return the kernel thunk table address and entry count currently in effect.
 * The address is parsed from the XBE header during memory layout init, so the
 * values are per-title, not hardcoded. *base/*count are set to 0 if unavailable.
 */
void xbox_kernel_get_thunk_address(uint32_t *xbox_va, uint32_t *count)
{
    if (xbox_va) *xbox_va = g_thunk_table_base;
    if (count)  *count  = g_thunk_table_count;
}

void xbox_kernel_set_thunk_address(uint32_t xbox_va, uint32_t count)
{
    if (!xbox_va) {
        return;
    }

    g_thunk_table_base = xbox_va;

    /* count indexes g_slot_* arrays, which are sized by the macro. A title
     * importing more slots than the real kernel exports would run off them. */
    if (count && count <= XBOX_KERNEL_THUNK_TABLE_SIZE) {
        g_thunk_table_count = count;
    } else if (count > XBOX_KERNEL_THUNK_TABLE_SIZE) {
        fprintf(stderr,
                "  Kernel thunk bridge: XBE declares %u thunk slots, clamping to %d\n",
                count, XBOX_KERNEL_THUNK_TABLE_SIZE);
        g_thunk_table_count = XBOX_KERNEL_THUNK_TABLE_SIZE;
    }
}

/**
 * Resolve the kernel thunk table in Xbox memory.
 *
 * Must be called AFTER xbox_MemoryLayoutInit() so Xbox memory is mapped.
 *
 * Reads the actual ordinals from the XBE memory thunk table (0x80000000|ordinal),
 * resolves each to a per-ordinal bridge function, and replaces the entry
 * with a synthetic VA for dispatch.
 */
/* Per-title ordinal remap; NULL = identity (the kernel's own XDK). Set by
 * xbox_kernel_set_ordinal_remap before init. See kernel.h. */
static const unsigned short *g_ordinal_remap = NULL;
static int g_ordinal_remap_count = 0;

void xbox_kernel_set_ordinal_remap(const unsigned short *map, int count)
{
    g_ordinal_remap = map;
    g_ordinal_remap_count = count;
}

void xbox_kernel_bridge_init(void)
{
    int i;
    int resolved = 0;
    int bridged = 0;
    int unbridged = 0;
    DWORD old_protect;

    /* The caller goes on to run the title's entry point: a guest thread
     * from here, so its raises drain queued DPCs before it creates any
     * other thread. */
    xbox_DpcMarkGuestThread();
    guest_cpu_join();
    xbox_SuspendTraceStart();
    fprintf(stderr, "  Kernel thunk bridge: resolving %d entries at 0x%08X\n",
            g_thunk_table_count, g_thunk_table_base);

    /* The thunk table lives in .rdata which is marked PAGE_READONLY.
     * Temporarily make it writable so we can patch the ordinals. */
    VirtualProtect(
        (LPVOID)((uintptr_t)g_thunk_table_base + g_xbox_mem_offset),
        g_thunk_table_count * 4,
        PAGE_READWRITE,
        &old_protect
    );

    /* Initialize kernel data export values first */
    kernel_data_init();

    for (i = 0; i < g_thunk_table_count; i++) {
        uint32_t va = g_thunk_table_base + i * 4;
        uint32_t current = BRIDGE_MEM32(va);

        if (current & 0x80000000) {
            /* Read the actual ordinal from Xbox memory, then translate it into
             * the kernel's canonical ordinal space. Identity unless the title
             * set a remap (a different XDK). Every routing decision below --
             * data export, bridge, arg size -- keys off the canonical ordinal,
             * so one translation here covers all three. */
            ULONG ordinal = current & 0x7FFFFFFF;
            if (g_ordinal_remap && ordinal < (ULONG)g_ordinal_remap_count
                && g_ordinal_remap[ordinal]) {
                ordinal = g_ordinal_remap[ordinal];
            }
            g_slot_ordinals[i] = ordinal;

            /* Check if this is a data export */
            uint32_t data_va = kernel_data_va_for_ordinal(ordinal);
            if (data_va) {
                /* DATA export: point thunk to actual data in mapped memory.
                 * This allows the game to dereference the thunk entry. */
                BRIDGE_MEM32(va) = data_va;
                resolved++;
                bridged++;
                continue;
            }

            /* FUNCTION export: use synthetic VA for dispatch */
            g_slot_bridges[i] = bridge_for_ordinal(ordinal);
            { int _n = stdcall_args_for_ordinal(ordinal);
              g_slot_arg_unknown[i] = (uint8_t)(_n < 0);
              g_slot_arg_bytes[i] = (_n < 0) ? 0 : _n; }
            if (g_slot_bridges[i]) {
                bridged++;
            } else {
                unbridged++;
                fprintf(stderr, "  [KERNEL] unbridged function thunk: ordinal %lu"
                        " (slot %u, VA 0x%08X)\n",
                        (unsigned long)ordinal, i, KERNEL_VA_BASE + i * 4);
            }

            /* Replace Xbox memory entry with synthetic VA */
            uint32_t synthetic = KERNEL_VA_BASE + i * 4;
            BRIDGE_MEM32(va) = synthetic;
            resolved++;
        }
    }

    /*
     * Thunk entries below the header-declared base.
     *
     * KernelImageThunkAddress points at the main import run, but the linker can
     * emit further runs just before it, separated by a NULL. Halo has three at
     * base-0x10 (ordinals 52, 51 and 5). Those stay unpatched, so game code
     * doing "mov ebx,[thunk]; call ebx" jumps to the raw 0x8000xxxx marker
     * instead of a kernel function. The indirect call cannot resolve it, yields
     * 0, and a caller looping until it sees an error code never sees one - in
     * Halo that hung main() in a file-enumeration loop before it reached any
     * initialisation.
     *
     * A preceding run ends in its own NULL terminator, so the word just below
     * the base must be NULL or there is no run to find. The scan then stops at
     * the first word that is neither a NULL separator nor a marker with an
     * ordinal the kernel exports. The table often opens its section, so the
     * words below it belong to whatever precedes: on BLiNX 1 and Spartan the
     * tail of the XPP code section, whose bytes (C3 5B C9 C3, ret / pop ebx /
     * leave / ret) carry the high bit. Taking those for ordinals parked two
     * garbage thunks above the run and overwrote the title's own bytes with
     * synthetic VAs.
     */
    {
        const int LOOKBEHIND = 16;   /* entries, i.e. 64 bytes */
        DWORD scan_protect;
        uint32_t low = g_thunk_table_base - LOOKBEHIND * 4;

        VirtualProtect((LPVOID)((uintptr_t)low + g_xbox_mem_offset),
                       LOOKBEHIND * 4, PAGE_READWRITE, &scan_protect);

        /* i = 1 is the terminator itself; the loop runs only when it is NULL. */
        for (i = 2; BRIDGE_MEM32(g_thunk_table_base - 4) == 0 && i <= LOOKBEHIND; i++) {
            uint32_t va = g_thunk_table_base - i * 4;
            uint32_t current = BRIDGE_MEM32(va);
            uint32_t ordinal = current & 0x7FFFFFFF;
            int slot;

            if (current == 0) {
                continue;            /* NULL separator between runs */
            }
            if (!(current & 0x80000000) || ordinal == 0
                || ordinal >= XBOX_KERNEL_THUNK_TABLE_SIZE) {
                break;               /* not a thunk: the runs end here */
            }
            slot = g_thunk_table_count + i;   /* park these above the main run */
            if (slot >= XBOX_KERNEL_THUNK_TABLE_SIZE) {
                break;
            }

            g_slot_ordinals[slot] = current & 0x7FFFFFFF;
            g_slot_bridges[slot] = bridge_for_ordinal(g_slot_ordinals[slot]);
            { int _n = stdcall_args_for_ordinal(g_slot_ordinals[slot]);
              g_slot_arg_unknown[slot] = (uint8_t)(_n < 0);
              g_slot_arg_bytes[slot] = (_n < 0) ? 0 : _n; }
            BRIDGE_MEM32(va) = KERNEL_VA_BASE + slot * 4;
            resolved++;
            if (g_slot_bridges[slot]) bridged++; else unbridged++;

            fprintf(stderr, "  [KERNEL] extra thunk at 0x%08X: ordinal %u (slot %d)\n",
                    va, g_slot_ordinals[slot], slot);
        }

        VirtualProtect((LPVOID)((uintptr_t)low + g_xbox_mem_offset),
                       LOOKBEHIND * 4, scan_protect, &scan_protect);
    }

    /* Restore original protection */
    VirtualProtect(
        (LPVOID)((uintptr_t)g_thunk_table_base + g_xbox_mem_offset),
        g_thunk_table_count * 4,
        old_protect,
        &old_protect
    );

    fprintf(stderr, "  Kernel thunk bridge: %d/%d resolved (%d bridged, %d stub)\n",
            resolved, g_thunk_table_count, bridged, unbridged);
    fprintf(stderr, "  Synthetic VA range: 0x%08X-0x%08X\n",
            KERNEL_VA_BASE, KERNEL_VA_BASE + (resolved - 1) * 4);

    /* Virtual time: start the clock's stepper now (a no-op in real mode). */
    xbox_GuestTimeSetStepper(kernel_timer_start);
}
