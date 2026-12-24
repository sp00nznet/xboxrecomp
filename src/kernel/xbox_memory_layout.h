/**
 * Xbox Memory Layout Compatibility
 *
 * The Xbox has 64MB of unified memory shared between CPU and GPU.
 * Memory is identity-mapped (physical == virtual for most of it).
 * Game code and data are linked to specific address ranges which vary
 * per game. Section addresses are parsed dynamically from the XBE header
 * at runtime, so this module works with ANY Xbox game.
 *
 * On Windows, we:
 * 1. Create a 64MB file mapping (CreateFileMapping)
 * 2. Map the base view + 28 mirror views at 64MB intervals
 * 3. Parse the XBE section table and copy sections to their Xbox VAs
 * 4. Set up simulated stack, heap, TIB, and kernel data area
 *
 * The mirror views ensure Xbox RAM wrapping works correctly: the Xbox
 * memory controller uses a 26-bit address bus, so ALL addresses wrap
 * modulo 64MB. File mapping views backed by the same section give us
 * true aliases where writes at one address are visible at all mirrors.
 */

#ifndef XBOX_MEMORY_LAYOUT_H
#define XBOX_MEMORY_LAYOUT_H

#include "platform/xbox_winnt.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================
 * Xbox memory map constants
 * ================================================================ */

/* Base address of all XBE files in Xbox memory */
#define XBOX_BASE_ADDRESS       0x00010000

/* Start of mapped region - includes low memory (KPCR at 0x0) because
 * game code reads from addresses like 0x20 and 0x28 (Xbox kernel structures). */
#define XBOX_MAP_START          0x00000000

/* Xbox physical memory. 64 MB is the retail default; debug/beta builds ship for
 * 128 MB devkits and allocate accordingly (Halo's cachebeta pre-allocates ~57 MB
 * plus its debug arrays, which only fits on a devkit). Runtime-overridable via
 * xbox_SetTotalRam() before xbox_MemoryLayoutInit(); see g_xbox_total_ram. */
#define XBOX_TOTAL_RAM          (64 * 1024 * 1024)  /* 64 MB (default) */
#define XBOX_DEVKIT_RAM         (128 * 1024 * 1024) /* 128 MB (debug kit) */
#define XBOX_GPU_RESERVED       (4 * 1024 * 1024)   /* ~4 MB for GPU */

/* Actual mapped RAM for this run. Defaults to XBOX_TOTAL_RAM; a title with a
 * devkit build calls xbox_SetTotalRam(XBOX_DEVKIT_RAM) before init. Heap top and
 * mirror stride derive from this, not from the compile-time constant. */
extern size_t g_xbox_total_ram;

/* How much guest address space to map, when that must exceed RAM.
 *
 * These are not the same quantity and conflating them is a bug. RAM is what
 * the console has and what the heap is carved out of; the mapped range is how
 * much guest address space is backed by distinct host pages. The runtime
 * mirrors RAM at intervals of the mapped size, because a real Xbox wraps
 * addresses on a 26-bit bus -- so anything a title allocates above the mapped
 * range silently shares storage with low memory.
 *
 * Half-Life 2 needs this: its allocator sub-allocates past the top of RAM, and
 * at 64 MB its first commit past the boundary (0x04F80000) aliases the base of
 * the live heap (0x00F80000). A CUtlRBTree element array landed at 0x0CB80000,
 * aliasing 0x00B80000, and its links were overwritten between one insert and
 * the next search.
 *
 * Raising g_xbox_total_ram instead does not work: the heap top and anything
 * the guest is told about memory derive from that, so the title sizes itself
 * differently and faults during CRT init. Growing only the mapping leaves both
 * alone.
 *
 * Zero means "same as RAM", which is the existing behaviour for every title
 * that does not ask. Set before xbox_MemoryLayoutInit(). */
extern size_t g_xbox_map_size;
/* Where the heap stops when section paging grew the map (0: the map's top).
 * Set by xbox_MemoryLayoutInit; xbox_ReserveAlloc hands out VAs above it. */
extern uint32_t g_xbox_heap_cap;
void xbox_SetMapSize(size_t bytes);

/* XBE section paging (xbe_sections.h): load only the preload sections at
 * boot and the rest on the title's XeLoadSection, with the mapping grown so
 * the heap sits above the whole image. For a title whose sections add up to
 * more than RAM leaves for its heap (BLiNX 1). Off by default; the
 * RECOMP_XBE_PAGING key overrides either way. Set before
 * xbox_MemoryLayoutInit(). */
void xbox_SetSectionPaging(int on);

/* Carve a pure address-space reservation from the mapped range above RAM.
 * Returns 0 if the mapping is no larger than RAM, or if it is exhausted.
 * See the implementation for why reservations must not come from the heap. */
uint32_t xbox_ReserveAlloc(uint32_t size, uint32_t align);

/* Bounds of the guest's executable sections, derived from the XBE at load.
 *
 * recomp_types.h declares these too, for RECOMP_ICALL_IS_CODE. They are
 * repeated here so hand-written host code -- a fault handler wanting to tell a
 * guest return address on the stack from ordinary data, say -- can use them
 * without including the generated-code header, which redefines `eax` and
 * friends as macros.
 */
/* Full extent of the loaded XBE image -- every section, not just the
 * executable ones. Anything writing guest memory on the title's behalf must
 * stay out of this range. */
extern uint32_t g_xbox_image_lo;
extern uint32_t g_xbox_image_hi;

extern uint32_t g_xbox_code_lo;
extern uint32_t g_xbox_code_hi;
void xbox_SetTotalRam(size_t bytes);

/* NOTE: Section addresses (.text, .rdata, .data, etc.) are NOT hardcoded.
 * They are parsed from the XBE header at runtime in xbox_MemoryLayoutInit().
 * This allows the toolkit to work with ANY Xbox game without modification. */

/* ================================================================
 * Memory initialization
 * ================================================================ */

/**
 * Initialize the Xbox memory layout.
 *
 * Reserves the virtual address range 0x00010000 through 0x0076F000
 * and maps the XBE sections to their expected addresses:
 * - .rdata: copied from XBE, read-only
 * - .data: initialized portion copied from XBE, BSS zeroed
 *
 * Note: .text is NOT mapped here - the recompiled code is native
 * Windows code and doesn't need to be at the original address.
 * The data sections DO need to be at their original addresses
 * because the recompiled code references globals by absolute address.
 *
 * @param xbe_data  Pointer to the loaded XBE file contents.
 * @param xbe_size  Size of the XBE file.
 * @return TRUE on success, FALSE on failure.
 */
BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size);
/* A 64-bit FNV-1a of the XBE bytes xbox_MemoryLayoutInit was given; 0
 * before it ran. A netplay session compares it at the handshake. */
uint64_t xbox_XbeContentHash(void);

/**
 * Reserve the whole 4 GB guest window now, before layout init.
 *
 * A host whose frameworks map memory before the title reaches layout init
 * (UIKit, Metal and SDL on iOS) calls this first thing, so the window is held
 * while the address space still has a 4 GB gap. xbox_MemoryLayoutInit adopts
 * it instead of reserving its own. POSIX only; FALSE on Windows, whose window
 * is a placeholder reserved by layout init. Idempotent: a second call keeps
 * the first window. Returns FALSE when the 4 GB cannot be reserved.
 */
BOOL xbox_MemoryReserveWindowEarly(void);

/* Whether the guest layout can run on host pages of page_size bytes: on
 * Android (android != 0) only 4 KB pages; every other host is not refused
 * here. Pure, for the test; layout init asks it on Android. */
int xbox_MemoryPageSizeOk(long page_size, int android);

/**
 * Release the reserved Xbox memory layout.
 */
/**
 * Mirror a GPU completion fence the title spins on.
 *
 * The NV2A tables in xbox_memory_layout.c acknowledge handshakes that live at
 * fixed aperture offsets. Some titles instead wait on a semaphore the GPU
 * writes into contiguous memory: D3D seeds it, submits work, then spins until
 * it reaches the submitted count. Wreckless does this at guest 0x000FE920,
 * waiting on the 96-byte MmAllocateContiguousMemoryEx block its device struct
 * points at.
 *
 * Nothing executes the push buffer -- the D3D11 layer draws -- so everything
 * submitted is complete, and advancing the fence is the same honest
 * acknowledgement the register tables make.
 *
 * The fence has no fixed address; it is reached through the title's device
 * struct, so it is registered as the chain of indirections to follow:
 *
 *     device = MEM32(device_ptr_va)
 *     fence  = MEM32(device + get_ptr_off)
 *     MEM32(fence) = MEM32(device + put_off)
 *
 * Every step is bounds-checked each poll, so registering a chain that is not
 * yet initialised (or never becomes valid) is harmless.
 *
 * Returns 0 on success, -1 if the table is full.
 */
/* Advance a frame/swap counter inside the D3D device at ~60 Hz.
 *
 * A title that waits a frame reads the device's swap count and spins until it
 * moves. Nothing here presents, so without this the count never changes and
 * the wait never ends. Followed through the device pointer, like the fence,
 * because the device is allocated at runtime.
 *
 * Returns 0 on success, -1 if the table is full. */
/* Mirror one field of the device struct onto another, for the counter pair a
 * swap throttle waits on: the title bumps "frames submitted" itself and waits
 * for "frames completed", which only the GPU moves on hardware. Unlike
 * xbox_Nv2aFrameCounter this cannot run ahead of the title, so the unsigned
 * submitted - completed it gets compared against cannot underflow. */
int xbox_Nv2aMirrorCounter(uint32_t device_ptr_va,
                           uint32_t src_off, uint32_t dst_off);

int xbox_Nv2aFrameCounter(uint32_t device_ptr_va, uint32_t counter_off);
/* Advance those counters now, because a swap really completed. Called by the
 * pushbuffer executor on FLIP_STALL; while these arrive the 60 Hz fallback
 * stands down, so the count follows what was actually drawn. A counter the
 * title is seen to move itself is no longer bumped by either. */
void xbox_Nv2aFrameCounterFlip(void);
/* Registered counters the title turned out to move itself (its vblank DPC),
 * which the toolkit has stopped bumping; for RECOMP_TRACE=pacing. */
uint32_t xbox_Nv2aFrameCountersOwned(void);
/* KickOff flushes acknowledged since the last call, and (if measured) the
 * total time the title spun waiting for them. Resets both. */
uint32_t xbox_Nv2aKickStats(uint64_t *wait_ns);
/* The walker's event wait (nv2a_kick_wake.h). Poke: a lowered guest loop's
 * pass; wakes the walker when it sleeps and the guest has work for it.
 * Nudge: a vblank; wakes it when it sleeps (a held flip releases on the
 * count). Both no-ops until the ack loop starts, and one load while the
 * walker is awake. */
void xbox_Nv2aKickPoke(void);
void xbox_Nv2aKickNudge(void);
/* Non-zero while the event wait is on: RECOMP_DEBUG=kick_event=1, the ack
 * loop started, and it has not given up and gone back to polling. A
 * kick-gated spin-wait site sleeps only then (xbox_SpinWaitKick). */
int xbox_Nv2aKickEventOn(void);
/* The [PACING] window's kick-wait line, then reset (walker thread). */
void xbox_Nv2aKickReport(double window_s);

/* Tell the runtime where the display framebuffer is (from AvSetDisplayMode). */
void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch);
/* The whole display mode, from AvSetDisplayMode: the resolved address, the
 * pitch, the AV mode word (its frame size through xbox_AvModeSize) and the AV
 * format. An unknown word, or a pitch that is neither the mode's width nor
 * half of it (a field title) in the format's pixels, records no size. Safe
 * against a reader on another thread. Call before xbox_DisplayModeBump. */
void xbox_SetDisplayMode(uint32_t fb_va, uint32_t pitch, uint32_t mode, uint32_t format);
/* The display's pitch and frame size; w and h are 0 without a mode set or
 * for an unknown word. Returns the resolved address, as the getter below.
 * Any pointer may be NULL. */
uint32_t xbox_GetDisplayMode(uint32_t *pitch, uint32_t *w, uint32_t *h);
/* Read it back: 0 until the title sets a mode. Pitch is optional. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch);
/* A display-mode generation: AvSetDisplayMode bumps it (on the title's
 * thread), the walker's present pick reads it to notice a mode set even when
 * address and pitch stay the same. 0 until the first mode set. */
void xbox_DisplayModeBump(void);
uint32_t xbox_DisplayModeGeneration(void);

/* Allocate from the contiguous (physical-mirror) arena. Returns a guest VA
 * below 256 MB, or 0 when the arena is exhausted. Blocks stay off the loaded
 * image's physical numbers while there is room elsewhere, and never take an
 * image page the title has named (RECOMP_CONTIG_AVOID_IMAGE=0: the old
 * bottom-up fill through the image). */
uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment);
/* The same, constrained to physical addresses [phys_lo, phys_hi] (inclusive),
 * as MmAllocateContiguousMemoryEx asks. Alignment is rounded up to a page and
 * to a power of two. */
uint32_t xbox_ContiguousAllocEx(uint32_t size, uint32_t alignment,
                                uint32_t phys_lo, uint32_t phys_hi);
/* Record a block the caller placed itself, so it is not handed out again. */
void xbox_ContiguousClaim(uint32_t va, uint32_t size);
/* Release a block; 1 if va starts one this arena handed out, else 0. */
int xbox_ContiguousFree(uint32_t va);
/* Bytes from va to the end of its block, 0 if va is not allocated. */
uint32_t xbox_ContiguousBlockSize(uint32_t va);
/* High-water mark (never decreases) and current usage, in bytes. */
uint32_t xbox_ContiguousAllocatedBytes(void);
/* One byte per 4 KB page of the window, nonzero while the page is allocated
 * (or claimed). Read without the arena lock; a device model's view. */
const volatile uint8_t *xbox_ContiguousPageMap(void);
/* MmGetPhysicalAddress named this VA; recorded if it is a heap page below
 * 64 MB (xbox_PhysRamNameMap) or an image page (xbox_PhysImageNameMap,
 * kept apart); stacks are not recorded. */
void xbox_PhysNoteRamName(uint32_t va);
/* The physical number MmGetPhysicalAddress gives a RAM address (one outside
 * the window): a heap page below 64 MB gets its alias in the first RAM mirror
 * (va + xbox_PhysRamAlias()), so no window page shares the number; anything
 * else, or every address when there is no alias, is the identity, and a heap
 * page is then recorded with xbox_PhysNoteRamName. */
uint32_t xbox_PhysRamName(uint32_t va);
/* What xbox_PhysRamName adds to a heap page: the RAM size when the first
 * mirror is mapped and RECOMP_PHYS_RAM_ALIAS is not 0, else 0. */
uint32_t xbox_PhysRamAlias(void);
/* One byte per 4 KB physical page below 64 MB, nonzero while the title holds
 * a RAM name for a heap page there (see xbox_PhysNoteRamName); cleared when
 * no live heap block covers the page any more. Read without a lock; a device
 * model's view. */
const volatile uint8_t *xbox_PhysRamNameMap(void);
/* One byte per 4 KB physical page below 64 MB, nonzero once the title has
 * named an image page there through MmGetPhysicalAddress. Never cleared.
 * The arena never places a block on one (unless RECOMP_CONTIG_AVOID_IMAGE=0);
 * the APU reads sample data from RAM for these (mcpx_apu_phys_data), for a
 * page named after a block took it. */
const volatile uint8_t *xbox_PhysImageNameMap(void);
/* Host address of the MCPX window (guest 0xFE800000, the APU at +0), or NULL
 * before the layout is up. The APU's DSP device runs its GP and EP on their
 * pages of it (+0x30000, +0x50000), which the title writes untrapped. */
void *xbox_McpxHost(void);
/* Whether physical byte `pa` lies in a live heap block the title named:
 * the page map refined to the block (see xbox_PhysRamNamedAt). */
int xbox_PhysRamNamedAt(uint32_t pa);
uint32_t xbox_ContiguousInUseBytes(void);

int xbox_Nv2aMirrorFence(uint32_t device_ptr_va,
                         uint32_t put_off, uint32_t get_ptr_off);

/* The host mapping of the NV2A register aperture (guest VA 0xFD000000,
 * 16 MB) as the title has written it, or NULL when it could not be mapped.
 * The pushbuffer executor reads RAMHT and the context DMA objects in PRAMIN
 * through it when a SET_CONTEXT_DMA_* method binds an object. */
const volatile uint8_t *xbox_Nv2aAperture(void);

/* Set PGRAPH 0x400B10's fence field from the completed fence (a registered
 * fence mirror's completed word or, with none registered, the executor's
 * last semaphore release), which XDK D3D's wait-for-idle polls. The field is
 * five bits at the shift the executor learned from D3D's fence methods
 * (bits 0..4 for XDK 5558), bits 2..6 until it has seen one; a moved field
 * clears the old one's bits. A no-op while the
 * aperture is unmapped or there is no value yet. Called by the NV2A ack loop
 * after each pushbuffer walk; not static so tests/pgraph_fence can drive it.
 * It reads the executor's state without a lock: call it only from the ack
 * thread, or while the executor is idle (as the ctest does). */
void xbox_Nv2aPgraphFenceTick(void);

void xbox_MemoryLayoutShutdown(void);

/**
 * Check if an address falls within the Xbox memory map.
 */
BOOL xbox_IsXboxAddress(uintptr_t address);

/**
 * Get the base pointer for direct memory access.
 * Returns NULL if memory layout is not initialized.
 */
void *xbox_GetMemoryBase(void);

/**
 * Get the offset from Xbox VA to actual mapped address.
 * actual_address = xbox_va + offset
 * Returns 0 if memory is mapped at original Xbox addresses (ideal case).
 */
ptrdiff_t xbox_GetMemoryOffset(void);
/* Bytes of guest address space mapped, for bounds-checking a guest pointer
 * that came out of guest memory rather than from this side. */
size_t xbox_GetMappedSize(void);
void xbox_ProtectMirrorsForDebug(void);

/* Trapped hardware registers (APU, AC'97 bus master, USB OHCI). A title's
 * fault handler calls one of these first and resumes the thread when it
 * returns 1; only 0 is a crash. void * keeps windows.h and ucontext.h out of
 * here.
 *   xbox_VehMmioFault   Win32 VEH: the PEXCEPTION_POINTERS.
 *   xbox_PosixMmioFault POSIX SIGBUS/SIGSEGV handler: its ucontext_t * and
 *                       si_addr. Always 0 on a host with no decoder. */
/* A constant-address mov into the trapped APU window, from generated code
 * (XBOX_MMIO_R and _W): the APU model when the access would fault and be
 * serviced, else the plain guest access at that width. size is 1, 2 or 4. */
uint32_t xbox_MmioRead(uint32_t va, int size);
void xbox_MmioWrite(uint32_t va, uint32_t value, int size);

#if defined(_WIN32)
int xbox_VehMmioFault(void *exception_pointers);
#else
int xbox_PosixMmioFault(void *ucv, uintptr_t fault);
#endif

/* Dump the guest call stack and abort if the title has not exited within
 * RECOMP_WATCHDOG_SECS seconds. Call from the thread that runs guest code;
 * does nothing unless that variable is set. */
void xbox_WatchdogStart(void);

/* Print the globals named by RECOMP_PEEK, tagged with `label`. No-op when
 * RECOMP_PEEK is unset. Called at a hang and at an early exit. */
void xbox_PeekSample(const char *label);
/* The guest dword at va into *out, if va is in a mapped window (RAM, the
 * contiguous and tiled views, NV2A, MCPX, flash): 1, else 0. */
int xbox_PeekRead32(uint32_t va, uint32_t *out);
void xbox_WatchInit(void);

/* ================================================================
 * Xbox stack for recompiled code
 * ================================================================ */

/* ================================================================
 * Kernel data export area
 * ================================================================ */

/** Base VA for kernel data exports (XboxHardwareInfo, XboxKrnlVersion, etc.)
 *  These are kernel exports that are DATA, not functions. The game reads
 *  their thunk entries and dereferences them to access the data. */
/* Runtime, not a constant: the toolkit's own guest-side structures (this one,
 * the fake TIB/TLS data and the main stack) live in a region that starts above
 * the title image -- see g_xbox_region_base below. 0x00740000 for any image
 * that ends below 0x00700000. */
#define XBOX_KERNEL_DATA_BASE   (g_xbox_region_base + XBOX_REGION_KDATA_OFF)
#define XBOX_KERNEL_DATA_SIZE   4096   /* 4 KB - plenty for all data exports */

/* Offsets within the kernel data area */
#define KDATA_HARDWARE_INFO     0x000  /* XBOX_HARDWARE_INFO (8 bytes) */
#define KDATA_KRNL_VERSION      0x010  /* XBOX_KRNL_VERSION (8 bytes) */
#define KDATA_TICK_COUNT        0x020  /* KeTickCount (4 bytes) */
#define KDATA_LAUNCH_DATA_PAGE  0x030  /* LaunchDataPage (4 bytes, pointer) */
#define KDATA_THREAD_OBJ_TYPE   0x040  /* PsThreadObjectType (4 bytes) */
#define KDATA_EVENT_OBJ_TYPE    0x050  /* ExEventObjectType (4 bytes) */
#define KDATA_XE_IMAGE_FILENAME 0x060  /* XeImageFileName (ANSI_STRING) */
#define KDATA_IO_COMPLETION_TYPE 0x070 /* IoCompletionObjectType (4 bytes) */
#define KDATA_IO_DEVICE_TYPE    0x080  /* IoDeviceObjectType (4 bytes) */
/* Object-type exports a title may compare against each other, so each needs a
 * distinct non-zero value rather than a shared placeholder. */
#define KDATA_MUTANT_OBJ_TYPE   0x090  /* ExMutantObjectType (4 bytes) */
#define KDATA_SEMAPHORE_OBJ_TYPE 0x0A0 /* ExSemaphoreObjectType (4 bytes) */
#define KDATA_TIMER_OBJ_TYPE    0x0B0  /* ExTimerObjectType (4 bytes) */
#define KDATA_FILE_OBJ_TYPE     0x0C0  /* IoFileObjectType (4 bytes) */
#define KDATA_TIME_INCREMENT    0x0D0  /* KeTimeIncrement (4 bytes) */
#define KDATA_BOOT_SMC_VIDEO    0x0E0  /* HalBootSMCVideoMode (4 bytes) */
#define KDATA_IDEX_CHANNEL      0x500  /* IDE_CHANNEL_OBJECT (512-byte reserved region) */
#define KDATA_HD_KEY            0x100  /* XboxHDKey (16 bytes) */
#define KDATA_SIGNATURE_KEY     0x110  /* XboxSignatureKey (16 bytes) */
#define KDATA_LAN_KEY           0x120  /* XboxLANKey (16 bytes) */
#define KDATA_ALT_SIGNATURE_KEYS 0x130 /* XboxAlternateSignatureKeys (256 bytes) */
#define KDATA_XE_PUBLIC_KEY     0x300  /* XePublicKeyData (284 bytes) */
/* HAL disk identity strings (ordinals 41/42). Each is an XBOX_ANSI_STRING
 * (Length, MaximumLength, Buffer VA) followed by the string bytes it points to,
 * because HalRandGather dereferences Buffer to read the text as entropy. */
#define KDATA_DISK_MODEL_STR    0x420  /* XBOX_ANSI_STRING (8 bytes) */
#define KDATA_DISK_MODEL_BUF    0x430  /* model text (up to 48 bytes) */
#define KDATA_DISK_SERIAL_STR   0x460  /* XBOX_ANSI_STRING (8 bytes) */
#define KDATA_DISK_SERIAL_BUF   0x470  /* serial text (up to 32 bytes) */
#define KDATA_DISK_CACHE_PARTS  0x4A0  /* HalDiskCachePartitionCount (4 bytes) */
/* XeImageFileName's text. The exported symbol at KDATA_XE_IMAGE_FILENAME is
 * an XBOX_ANSI_STRING, and a title dereferences its Buffer -- the CRT reads
 * it to work out the running image's path. The struct was declared without
 * anything to point at, so Buffer held whatever was in that page. */
#define KDATA_XE_IMAGE_BUF      0x4B0  /* image path text (up to 64 bytes) */

/** Size of the simulated Xbox stack (8 MB).
 *  Increased from 1 MB because failed RECOMP_ICALL indirect calls
 *  can leak stdcall args onto the stack each frame. An 8 MB stack
 *  provides enough headroom for extended gameplay sessions. */

/* Thread-local storage class for the recompiled register set. Must match
 * templates/runtime/recomp_types.h -- a mismatch is a link-time surprise. */
#if defined(_MSC_VER)
#  define RECOMP_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define RECOMP_TLS __thread
#else
#  define RECOMP_TLS _Thread_local
#endif

/* SSE register storage, shared with the generated code. Defined in both this
 * header and templates/runtime/recomp_types.h -- a translation unit can end up
 * including both, so the guard keeps that from being a redefinition. Keep the
 * two identical: the generated code and the runtime have to agree on the
 * layout, and nothing else checks. */
#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
typedef union RecompMmx {
    int8_t   b[8];
    uint8_t  ub[8];
    int16_t  w[4];
    uint16_t uw[4];
    int32_t  d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;
#endif

#ifndef RECOMP_XMM_DEFINED
#define RECOMP_XMM_DEFINED
typedef union RecompXmm {
    float    f[4];
    double   d[2];
    uint32_t u[4];
    int32_t  i[4];
    uint64_t q[2];
} RecompXmm;
#endif

/* The toolkit region: scratch structures, then the main stack, then the heap.
 *
 * These used to be fixed -- scratch at 0x00700000, stack at 0x00780000, heap
 * at 0x00F80000 -- which is right only while the title's image ends below
 * 0x00700000. A title whose 70-odd sections run past 0x03000000 had the
 * stack, the kernel data exports and the heap inside its .data/BSS, and the
 * first zeroed heap allocation wiped its globals.
 *
 * xbox_MemoryLayoutInit now places the region at the first 64 KB boundary
 * above the highest loaded section, never below 0x00700000, so a title that
 * fit before sees exactly the old addresses. Offsets inside the region are
 * the old ones relative to 0x00700000. Valid once xbox_MemoryLayoutInit has
 * loaded the sections; nothing reads them earlier. */
#define XBOX_REGION_MIN         0x00700000u
#define XBOX_REGION_KDATA_OFF   0x00040000u  /* kernel data exports */
#define XBOX_REGION_TLS_OFF     0x00060000u  /* fake TLS structure (fs:[0x28]) */
#define XBOX_REGION_PRCB_OFF    0x00061000u  /* zeroed KPCR Prcb stand-in */
#define XBOX_REGION_TLSBLK_OFF  0x00070000u  /* image TLS block */
#define XBOX_REGION_STACK_OFF   0x00080000u  /* main stack */
extern uint32_t g_xbox_region_base;
extern uint32_t g_xbox_stack_base;
extern uint32_t g_xbox_stack_size;

/* 8 MB, unless that would leave less than 16 MB of heap -- then it shrinks,
 * to no less than 1 MB (hardware gives the main thread the XBE's stack
 * commit, typically 64 KB). */
#define XBOX_STACK_SIZE     g_xbox_stack_size

/** Base VA of the stack area (above last XBE section). */
/* Where the fake TIB lives -- the linear address fs: is based at.
 *
 * Deliberately not 0. The TIB used to sit on page zero, because the lifter
 * dropped the fs prefix and fs:[N] became linear [N]. That made a null
 * dereference read or write the TIB instead of faulting: a null check of the
 * form `cmp byte [ecx], 0` saw the exception-chain head's 0xFF and passed, and
 * a store through a null pointer quietly overwrote that head. Both then
 * surfaced somewhere else entirely. With the TIB up here, page zero is left
 * unmapped and either mistake faults where it happens.
 *
 * Sits below every XBE's image base (0x00010000), so it displaces nothing.
 *
 * 0x4000 rather than 0x1000 because protection is applied at *host* page
 * granularity. Apple Silicon pages are 16 KB, so RECOMP_TRAP_NULL asking to
 * protect guest page zero actually covers guest 0..0x3FFF -- which reached a
 * TIB at 0x1000 and killed the run, so the guard disabled itself on every
 * such host and the diagnostic quietly did nothing. At 0x4000 the largest
 * page any supported host uses fits below the TIB and the guard installs.
 * Nothing else lives in the low 64 KB, and no guest code names the address:
 * fs: resolves through g_fs_base.
 *
 * Per-thread, because a TIB is. It used to be one constant address for the
 * whole process, which meant every guest thread shared one SEH chain head
 * and -- through fs:[4] -- one CRT per-thread data block. Half-Life 2
 * deadlocked on that: two threads in _lock() each holding the CRT lock the
 * other wanted, because the bookkeeping that decides who owns what was
 * shared between them.
 *
 * XBOX_TIB_MAIN is where the first thread's TIB is built; every spawned
 * thread gets its own from xbox_AllocThreadTib() and points g_fs_base at
 * it. */
#define XBOX_TIB_MAIN       0x00004000
extern RECOMP_TLS uint32_t g_fs_base;
#define XBOX_FS_BASE        g_fs_base

#define XBOX_STACK_BASE     g_xbox_stack_base

/** Initial ESP value (top of stack, 16-byte aligned). */
#define XBOX_STACK_TOP      (XBOX_STACK_BASE + XBOX_STACK_SIZE - 16)

/* ================================================================
 * Worker stack slices (host-tick-driven titles)
 * ================================================================
 *
 * A second way to drive a recompiled title, ported from the Burnout 3 fork as
 * the runtimes reunite (see docs/technical/burnout3-reunification.md).
 *
 * The default model (Halo, Crimson Skies) runs the game's entry routine inline
 * and it drives its own main loop. Some titles instead return from their entry
 * after spawning an init thread, and expect the *host* to drive the per-frame
 * tick -- Burnout 3 is tick-driven, not main-loop-driven. To call recompiled
 * code from the host's own message-loop thread, that thread needs a guest stack
 * (its g_esp starts at 0), which is what a worker slice provides.
 *
 * These slices carve the low end of the same 8 MB stack region xbox_AllocThreadStack
 * uses, and a title uses one model or the other -- never both -- so they do not
 * coexist at runtime. For a title that never calls xbox_worker_stack_alloc
 * (every default-model title), this is unused address space and dead code, so
 * adding it changes nothing for them.
 */
#define XBOX_WORKER_STACK_SIZE   (256 * 1024)
#define XBOX_WORKER_STACK_BASE   XBOX_STACK_BASE             /* 0x00780000 for small images */
#define XBOX_WORKER_STACK_COUNT  16                          /* 4 MB total */
#define XBOX_WORKER_STACK_END    (XBOX_WORKER_STACK_BASE + \
                                  XBOX_WORKER_STACK_SIZE * XBOX_WORKER_STACK_COUNT)

/** Top (initial esp) of worker stack slice n, 16-byte aligned, growing down. */
#define XBOX_WORKER_STACK_TOP(n) (XBOX_WORKER_STACK_BASE + \
                                  XBOX_WORKER_STACK_SIZE * ((n) + 1) - 16)

/* ================================================================
 * Xbox dynamic heap (for MmAllocateContiguousMemory, etc.)
 * ================================================================ */

/** Base VA of the dynamic heap area (above stack). */
#define XBOX_HEAP_BASE      (XBOX_STACK_BASE + XBOX_STACK_SIZE)  /* 0x00F80000 for small images */

/** Exclusive top of the dynamic heap: the end of RAM for this run. Runtime,
 *  not a macro, because RAM size is now configurable (retail 64 MB vs devkit
 *  128 MB). The total mapped region (data + stack + heap) equals RAM so the
 *  engine's memory probing stops at the correct boundary. */
/* The heap runs to the end of the *mapped* range, not the end of RAM.
 *
 * When a title maps more address space than it has RAM, a large
 * MEM_RESERVE has to come from somewhere. Carving it out of a separate
 * arena above the heap looked tidy and was wrong: the guest CRT's own
 * bookkeeping never learns about that region, so realloc's block lookup
 * fails for a pointer in it and the copy is skipped -- a grown buffer
 * comes back empty with the old one still intact. Half-Life 2 loses a
 * 129-node CUtlRBTree that way, and the tree then self-cycles.
 *
 * Letting the ordinary heap serve the whole mapped range keeps every
 * allocation inside one allocator the guest already understands.
 */
#define XBOX_HEAP_TOP       ((uint32_t)(g_xbox_heap_cap ? g_xbox_heap_cap \
                                    : g_xbox_map_size ? g_xbox_map_size \
                                                      : g_xbox_total_ram))

/** No static mirror/guard region. RAM mirror is handled via file mapping
 *  views that alias the same physical pages as the base 64 MB region. */
#define XBOX_MIRROR_SIZE    0
#define XBOX_GUARD_SIZE     0

/** Number of 64 MB mirror views to pre-map (covers 1.75 GB of address space). */
#define XBOX_NUM_MIRRORS    28

/* Tiled / write-combined aperture. The NV2A shows physical RAM again here, and
 * titles render through it: physical page P is at XBOX_TILED_BASE + P. Aliases
 * the RAM mapping rather than getting its own storage, because a title writes a
 * surface through the tiled address and reads it back through the normal one. */
#define XBOX_TILED_BASE     0xF0000000u

/**
 * Allocate from the Xbox heap. Returns an Xbox VA, or 0 on failure.
 * Alignment must be a power of 2 (minimum 4).
 * Thread-safe: yes; a lock guards the block table.
 */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

/**
 * Free a block from the Xbox heap. Currently a no-op (bump allocator).
 */
void xbox_HeapFree(uint32_t xbox_va);

/**
 * Bytes remaining in the heap block containing this guest address, or 0 if the
 * heap never handed it out. Backs MmQueryAllocationSize and
 * ExQueryPoolBlockSize -- the host cannot answer either, since VirtualQuery on
 * the translated address describes the whole guest mapping.
 */
uint32_t xbox_HeapBlockSize(uint32_t xbox_va);

/**
 * True when RECOMP_HEAP_RECLAIM is set: freed heap blocks are split rather than
 * handed over whole, and NtFreeVirtualMemory returns heap memory to the heap.
 * Off by default; it changes which address later allocations get.
 */
int xbox_HeapReclaimEnabled(void);

/**
 * Set the guest protection (NtProtectVirtualMemory, MmSetAddressProtect) of
 * the 4 KB guest pages over [va, va + size). Each host page gets the most
 * permissive protection of the guest pages in it, so on a host with larger
 * pages a protected page never takes its neighbours with it. Only the base
 * protection counts (no cache flags, no execute, write-copy as read/write).
 * *old_protect gets the first page's previous guest protection. Returns 0 if
 * the host refused.
 */
int xbox_GuestProtect(uint32_t va, uint32_t size, uint32_t xbox_protect,
                      uint32_t *old_protect);

/**
 * Make the guest pages over [va, va + size) read/write again, as freed or
 * decommitted memory is on the console. The heap and the contiguous arena
 * call it when a block is freed. Costs nothing until a title has taken
 * access away somewhere.
 */
void xbox_GuestUnprotect(uint32_t va, uint32_t size);

/**
 * Get the file mapping handle for the Xbox memory region.
 * Used by the VEH handler to map additional mirror views on demand.
 * Returns NULL if file mapping is not available.
 */
HANDLE xbox_GetMappingHandle(void);

#ifdef __cplusplus
}
#endif


/* Carve a simulated stack for a spawned thread. Returns the Xbox VA of the
 * stack top, or 0 when the cap is reached or the heap is out. */
uint32_t xbox_AllocThreadStack(void);

/* Stacks in use and the cap, to tell which of the two a 0 above meant. */
void xbox_ThreadStackCounts(int *live, int *cap);

/* A TIB and TLS block for a newly spawned guest thread, copied from the
 * template the loader built. Returns the new TIB's Xbox VA, or 0. */
uint32_t xbox_AllocThreadTib(void);

/**
 * Return a worker's stack when the worker ends. Takes the value
 * xbox_AllocThreadStack returned. Without this the pool counts threads ever
 * created rather than threads alive, and a title that cycles workers exhausts
 * it, and the next worker gets no stack.
 */
void xbox_FreeThreadStack(uint32_t stack_top);

/* Worker stack slices for host-tick-driven titles (see XBOX_WORKER_STACK_* and
 * docs/technical/burnout3-reunification.md). Additive; unused by default-model
 * titles. */
int  xbox_worker_stack_alloc(void);   /* slice index, or -1 if none free */
void xbox_worker_stack_free(int slot);
void   xbox_set_game_thread(void *h);  /* HANDLE, recorded for the host watchdog */
void  *xbox_thread_debug_handle(void); /* the game thread, or NULL under inline model */

/* PsCreateSystemThreadEx behaviour. Default INLINE runs the first call as the
 * game (Halo, Crimson Skies). SPAWN makes every call a real thread so a
 * host-tick-driven title's entry can return and let the host drive -- call
 * xbox_SetThreadMode(XBOX_THREAD_MODE_SPAWN) before the game starts. */
#define XBOX_THREAD_MODE_INLINE 0
#define XBOX_THREAD_MODE_SPAWN  1
void xbox_SetThreadMode(int mode);

#endif /* XBOX_MEMORY_LAYOUT_H */
