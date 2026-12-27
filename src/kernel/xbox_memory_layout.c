/**
 * Xbox Memory Layout Implementation
 *
 * Maps the XBE data sections to their expected virtual addresses on Windows.
 * This is critical for the recompiled code which references globals by
 * absolute address (e.g., mov eax, [0x004D532C]).
 *
 * Implementation:
 * 1. VirtualAlloc a contiguous region at XBOX_BASE_ADDRESS
 * 2. Copy .rdata and initialized .data from the XBE
 * 3. Zero-fill the BSS region
 * 4. Set memory protection (read-only for .rdata)
 */

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* glibc declares dladdr/Dl_info (RECOMP_WATCH) only under it */
#endif
#include "xbox_memory_layout.h"
#include "../platform/host_thread.h"
#include "recomp_env.h"
#include "kernel.h"
#include "kernel_missing.h"
#include "kernel_pacing.h"
#include "guest_time.h"
#include "nv2a_flip_hold.h"
#include "nv2a_kick_wake.h"
#include "nv2a_gr_notify.h"
#include "nv2a_backend_common.h"   /* the HUD capture's kernel view */
#include "apu/apu_wav.h"  /* the watchdog finalises the WAV dump */
#include "guest_vmem.h"
#include "xbe_sections.h"
#include "platform/host_time.h"
#include "platform/recomp_fatal.h"   /* the watchdog runs the last words */
#include "platform/recomp_stdio.h"   /* the watchdog's bounded flush */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <setjmp.h>
#if !defined(_WIN32)
#include <unistd.h>   /* _exit */
#endif

/* XBE header field offsets (per xboxdevwiki.net/Xbe) */
#define XBE_MAGIC_OFFSET        0x0000
#define XBE_BASE_ADDR_OFFSET    0x0104
#define XBE_HEADER_SIZE_OFFSET  0x0108
#define XBE_SECTION_COUNT_OFFSET 0x011C
#define XBE_SECTION_HEADERS_OFFSET 0x0120
#define XBE_TLS_ADDR_OFFSET     0x012C

/* XBE section header layout (56 bytes each) */
#define SECTHDR_FLAGS       0x00
#define SECTHDR_VA          0x04
#define SECTHDR_VSIZE       0x08
#define SECTHDR_RAW_OFFSET  0x0C
#define SECTHDR_RAW_SIZE    0x10
#define SECTHDR_NAME_ADDR   0x14
#define SECTHDR_SIZE        56

static void *g_memory_base = NULL;
static size_t g_memory_size = 0;
static ptrdiff_t g_memory_offset = 0;  /* actual_base - XBOX_BASE_ADDRESS */

/* Actual mapped RAM for this run; see the header. Default retail 64 MB. */
size_t g_xbox_total_ram = XBOX_TOTAL_RAM;
size_t g_xbox_map_size = 0;   /* 0 = same as RAM */
uint32_t g_xbox_heap_cap = 0; /* 0 = the heap runs to the top of the map */

void xbox_SetTotalRam(size_t bytes)
{
    g_xbox_total_ram = bytes;
}


void xbox_SetMapSize(size_t bytes)
{
    g_xbox_map_size = bytes;
}

void xbox_SetSectionPaging(int on)
{
    xbe_sections_set_paging(on);
}

/*
 * With section paging, the address space the image claims and the RAM it
 * occupies come apart: every section keeps its VA, but only the preload ones
 * hold RAM at boot. The heap still has to sit above the whole image, so the
 * mapping grows until the heap above it can hold what RAM has left after the
 * preload sections -- what the console's allocator would have -- rounded up
 * to a whole number of RAM sizes so the mirrors keep their usual stride.
 * Returns the map size to use, or 0 to keep the configured one; *heap_top
 * gets the unrounded end, where the heap stops (xbox_ReserveAlloc).
 */
static size_t paging_map_size(const uint8_t *xbe, size_t xbe_size, uint32_t *heap_top)
{
    DWORD base_addr, num_sections, off;
    uint64_t image_hi = 0, preload = 0, need, ram = g_xbox_total_ram;
    size_t have = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    if (xbe_size < XBE_SECTION_HEADERS_OFFSET + 4) return 0;
    base_addr = *(const DWORD *)(xbe + XBE_BASE_ADDR_OFFSET);
    num_sections = *(const DWORD *)(xbe + XBE_SECTION_COUNT_OFFSET);
    off = *(const DWORD *)(xbe + XBE_SECTION_HEADERS_OFFSET) - base_addr;
    for (DWORD si = 0; si < num_sections; si++) {
        const uint8_t *sh;
        DWORD va, vsize;
        if ((uint64_t)off + (si + 1) * SECTHDR_SIZE > xbe_size) break;
        sh = xbe + off + si * SECTHDR_SIZE;
        va = *(const DWORD *)(sh + SECTHDR_VA);
        vsize = *(const DWORD *)(sh + SECTHDR_VSIZE);
        if (va < XBOX_BASE_ADDRESS || (uint64_t)va + vsize > XBOX_TOTAL_RAM)
            continue;
        if ((uint64_t)va + vsize > image_hi) image_hi = (uint64_t)va + vsize;
        if (*(const DWORD *)(sh + SECTHDR_FLAGS) & XBE_SECTION_FLAG_PRELOAD)
            preload += vsize;
    }
    image_hi = (image_hi + 0xFFFFu) & ~(uint64_t)0xFFFFu;
    if (image_hi < XBOX_REGION_MIN) image_hi = XBOX_REGION_MIN;
    need = image_hi + XBOX_REGION_STACK_OFF + 8ull * 1024 * 1024
         + (ram > preload ? ram - preload : 0);
    need = (need + 0xFFFFu) & ~(uint64_t)0xFFFFu;
    *heap_top = (uint32_t)need;
    need = (need + ram - 1) / ram * ram;
    return need > have ? (size_t)need : 0;
}

/* File mapping handle for the Xbox memory region.
 * Using CreateFileMapping + MapViewOfFileEx allows mirror views to alias
 * the same physical pages as the base region, so writes to mirror addresses
 * (which wrap modulo 64 MB on real Xbox hardware) correctly modify the
 * underlying data. */
static HANDLE g_mapping_handle = NULL;

/* Mirror view pointers for cleanup */
static void *g_mirror_views[XBOX_NUM_MIRRORS] = {0};

/* The base view and its 28 mirrors occupy one contiguous span. Reserving that
 * span up front is what makes the mirrors placeable at all: each one sits at
 * base + N * 64 MB, and on a host that chose the base for us, those addresses
 * run through whatever the loader already owns. Placing them one at a time
 * means ~3 of 28 collide, and *which* three changes with ASLR. Claiming the
 * whole range first, then carving views out of ground we hold, removes the
 * question. */
static void *g_span_base = NULL;
static size_t g_span_size = 0;
/* POSIX: always on Linux and Darwin, elsewhere with RECOMP_EXT_VMA, the span
 * holds the whole 4 GB guest window, and every fixed-address window is carved out of it
 * (layout_map_view, layout_commit_at). See the span reservation in
 * xbox_MemoryLayoutInit. */
static int g_span_whole_window = 0;
/* The window xbox_MemoryReserveWindowEarly held before layout init, waiting
 * to be adopted as the span. NULL once adopted or when nothing reserved it. */
static void *g_early_window = NULL;
/* POSIX: what the span reservation turned out to be, for the method line. */
static const char *g_span_method = "none (fixed base list, nothing held)";

/* POSIX: whether [addr, addr + size) lies inside our span reservation. Only
 * there is releasing a range safe: outside it the addresses belong to someone
 * else, and munmap would take their mapping with it. */
static int span_holds(void *addr, size_t size)
{
    uintptr_t a = (uintptr_t)addr, lo = (uintptr_t)g_span_base;
    return g_span_base && a >= lo && a + size <= lo + g_span_size;
}

/* POSIX: hand back the part of our span reservation a fixed-address window is
 * about to take. Only when the span holds the whole window; the stock span
 * covers RAM and the mirrors alone, whose loop frees its own slices. Not
 * atomic: the slice is unmapped, then mapped again with MAP_FIXED_NOREPLACE
 * (or Mach's VM_FLAGS_FIXED), and another thread's mmap could land in
 * between. The window's map then fails and says so, as it did before the span
 * held it. Linux and Android no longer come here for a slice of the span:
 * layout_map_view and layout_commit_at replace it in one MAP_FIXED step. */
static void span_release_for(void *addr, size_t size)
{
#if !defined(_WIN32)
    if (g_span_whole_window && span_holds(addr, size))
        VirtualFree(addr, size, MEM_RELEASE);
#else
    (void)addr; (void)size;
#endif
}
static void *g_tiled_view = NULL;

/* Contiguous / physical memory window (see MemoryLayoutInit).
 * XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE come from kernel.h - the bridges need
 * the same numbers for MmClaimGpuInstanceMemory. */
static void *g_contig_memory = NULL;

/* NV2A GPU register aperture (see MemoryLayoutInit). Backed as plain RAM so
 * that D3D8 code linked into the title can poke it without faulting. */
#define XBOX_NV2A_BASE 0xFD000000u
#define XBOX_NV2A_SIZE (16u * 1024u * 1024u)
static void *g_nv2a_memory = NULL;

/* MCPX southbridge register span: APU 0xFE800000 through NIC 0xFEF00000. */
#define XBOX_MCPX_BASE 0xFE800000u
#define XBOX_MCPX_SIZE (8u * 1024u * 1024u)
static void *g_mcpx_memory = NULL;

/* Flash ROM. The console's 256 KB flash is mirrored through the top of the
 * address space, and the MCPX span above stops one page short of it -- so a
 * title that touches it faulted on an address that is perfectly ordinary on
 * hardware.
 *
 * The Xbox Dashboard does, from two directions at once: its XIP workers hash
 * 64 KB from 0xFF000000 (it verifies archives against digests), and its render
 * path writes to 0xFF000040. Both are hard faults today, and they kill the
 * process a few dozen lines after its first frame clears.
 *
 * Plain memory, like the other two apertures, and mapped for the same stated
 * reason: a read of zero is survivable, a fault is not. Zeros are not the
 * console's BIOS, so a digest taken over this will not match one taken over
 * real flash -- that is a separate question from whether the access should
 * fault, and this is the half that has an obviously right answer. */
#define XBOX_FLASH_BASE 0xFF000000u
#define XBOX_FLASH_SIZE (1u * 1024u * 1024u)
static void *g_flash_memory = NULL;
/* The contiguous window's backing section. It is a file mapping rather than
 * plain committed memory for one reason: the tiled aperture has to be a
 * second view of the very same bytes, and only a mapping can be mapped
 * twice. See the tiled aperture below for why that matters.
 */
static HANDLE g_contig_mapping = NULL;

/* Windows: one reservation for the whole guest address space.
 *
 * Every guest window lives at host g_memory_offset + guest VA: RAM at 0, its
 * mirrors, the contiguous window at 0x80000000, the tiled aperture at
 * 0xF0000000, and the NV2A, MCPX and flash apertures near the top. Reserving
 * only RAM and its mirrors, and letting the OS pick the base, leaves the rest
 * to luck. Under Wine the base landed at host 0x7FFF0000, so the contiguous
 * window fell on host 0xFFFF0000, which was taken (error 487). The kernel page
 * inside it went with it, and the title faulted reading guest 0x8000FFF0.
 *
 * So reserve 4 GB (or base + mirrors, if that is more) as one placeholder
 * (VirtualAlloc2 + MEM_RESERVE_PLACEHOLDER). Each window is then carved out of
 * it: split the placeholder (VirtualFree MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)
 * and replace that piece with a view (MapViewOfFile3) or with private memory
 * (VirtualAlloc2), both with MEM_REPLACE_PLACEHOLDER. Nothing else in the
 * process can be placed inside the window in between. One exception, opt-in:
 * under RECOMP_EXT_VMA the range above the mirrors is released outright for
 * guest_vmem, which reserves it with a plain VirtualAlloc. Another
 * thread could take it in that gap; guest_vmem then reports the reservation
 * failed and stays off, which is detectable, not corrupting.
 *
 * Both functions are resolved at run time from kernelbase.dll: they need
 * Windows 10 1803 or later, and Wine has them too. Without them, the fallback
 * looks for a free 4 GB hole and maps into it without holding it (see
 * win_reserve_guest_window).
 *
 * POSIX hosts do not use any of this. They keep the base + mirrors span in
 * xbox_MemoryLayoutInit, which works there because munmap can release part of
 * a mapping. */
#if defined(_WIN32)
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER  0x00004000
#endif
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER  0x00040000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#define WIN_GUEST_WINDOW 0x100000000ULL   /* the guest's 32-bit address space */

/* Our own prototypes, so this does not depend on how a given SDK gates the
 * declarations (_WIN32_WINNT, API families). The extended-parameter argument is
 * always NULL here. */
typedef PVOID (WINAPI *pfn_VirtualAlloc2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                          void *, ULONG);
typedef PVOID (WINAPI *pfn_MapViewOfFile3)(HANDLE, HANDLE, PVOID, ULONG64,
                                           SIZE_T, ULONG, ULONG, void *, ULONG);
static pfn_VirtualAlloc2  s_VirtualAlloc2;
static pfn_MapViewOfFile3 s_MapViewOfFile3;

/* Non-zero while the window is held as placeholders. */
static uintptr_t g_win_window_base;
static size_t    g_win_window_size;
static const char *g_win_reserve_method = "none (fixed base list, nothing held)";

static int win_in_window(uintptr_t addr, size_t size)
{
    return g_win_window_size && addr >= g_win_window_base
        && addr + size <= g_win_window_base + g_win_window_size;
}

/* Make [addr, addr + size) a placeholder of its own. This fails when the range
 * already is exactly one placeholder, which is fine. The replace call that
 * follows reports any real problem. */
static void win_split_placeholder(uintptr_t addr, size_t size)
{
    VirtualFree((LPVOID)addr, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
}

/* Release every region still inside the window: placeholders, and the
 * reservations they were turned into. Views and committed apertures must be
 * released before this is called. */
static void win_release_window(void)
{
    uintptr_t a = g_win_window_base;
    uintptr_t end = g_win_window_base + g_win_window_size;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) || !mbi.RegionSize)
            break;
        if (mbi.State == MEM_RESERVE && (uintptr_t)mbi.AllocationBase == a)
            VirtualFree((LPVOID)a, 0, MEM_RELEASE);
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    g_win_window_base = 0;
    g_win_window_size = 0;
}

/* Turn the placeholders left over after init into ordinary reservations.
 *
 * Unmapped guest ranges still fault, as before. But code that later commits
 * memory at a fixed guest address with plain VirtualAlloc(MEM_COMMIT) works
 * again; the NV2A VRAM fault hook does this. A placeholder accepts only
 * MEM_REPLACE_PLACEHOLDER calls. Best effort: a failure leaves a placeholder,
 * which is still ours and still faults. */
static void win_settle_placeholders(void)
{
    uintptr_t a = g_win_window_base;
    uintptr_t end = g_win_window_base + g_win_window_size;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) || !mbi.RegionSize)
            break;
        if (mbi.State == MEM_RESERVE && (uintptr_t)mbi.AllocationBase == a)
            s_VirtualAlloc2(GetCurrentProcess(), (PVOID)a, mbi.RegionSize,
                            MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                            PAGE_NOACCESS, NULL, 0);
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
}
#endif /* _WIN32 */

/* RECOMP_EXT_VMA (guest_vmem): the guest range from the top of the
 * RAM mirrors to GUEST_VMEM_TOP, or 0 when the switch is off or the mirrors
 * already reach past it. Only when this is non-zero does the layout below
 * differ from the stock one. */
static uint64_t ext_vma_span(uint64_t mirror_top)
{
    if (!recomp_env(RENV_EXT_VMA) || mirror_top >= GUEST_VMEM_TOP)
        return 0;
    return GUEST_VMEM_TOP - mirror_top;
}

/* Map a view of `mapping` at a fixed host address. On Windows, inside the
 * reserved window, the view replaces the placeholder there. Elsewhere this is
 * the MapViewOfFileEx call it always was. */
static void *layout_map_view(HANDLE mapping, size_t size, void *addr)
{
#if defined(_WIN32)
    if (win_in_window((uintptr_t)addr, size)) {
        win_split_placeholder((uintptr_t)addr, size);
        return s_MapViewOfFile3(mapping, GetCurrentProcess(), addr, 0, size,
                                MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                NULL, 0);
    }
#elif !defined(__APPLE__)
    /* Linux and Android: replace our own reservation in one mmap. Released
     * first, the slice was a hole another thread's mmap could take (the
     * phone lost one or two RAM mirrors that way on most inits). */
    if (g_span_whole_window && span_holds(addr, size))
        return w32_map_view_over(mapping, size, addr);
#endif
    span_release_for(addr, size);
    return MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size, addr);
}

/* Commit zeroed read-write memory at a fixed host address. Same split as
 * layout_map_view. Replace the placeholder with a reservation, then commit it.
 * Two steps, because MEM_COMMIT together with MEM_REPLACE_PLACEHOLDER is not
 * documented to work. */
static void *layout_commit_at(void *addr, size_t size)
{
#if defined(_WIN32)
    if (win_in_window((uintptr_t)addr, size)) {
        win_split_placeholder((uintptr_t)addr, size);
        if (!s_VirtualAlloc2(GetCurrentProcess(), addr, size,
                             MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                             PAGE_NOACCESS, NULL, 0))
            return NULL;
        return VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE);
    }
#elif !defined(__APPLE__)
    if (g_span_whole_window && span_holds(addr, size))
        return w32_alloc_over(addr, size, PAGE_READWRITE);
#endif
    span_release_for(addr, size);
    return VirtualAlloc(addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

#if defined(_WIN32)
/* Reserve the guest window and map RAM at its base. Returns the RAM view, or
 * NULL. On NULL the caller falls back to the fixed try_bases list.
 *
 * 1. Placeholders (see above): the whole window is ours before anything is
 *    mapped into it.
 * 2. No placeholder API, or it failed: reserve a window to find a free hole,
 *    release it, and map RAM at its base. The later windows are mapped at
 *    fixed addresses without a reservation. That is racy, but at init nothing
 *    else is likely to allocate 4 GB of address space in between. */
static void *win_reserve_guest_window(HANDLE mapping, size_t ram_size)
{
    size_t span = ram_size * (size_t)(1 + XBOX_NUM_MIRRORS);
    size_t window = span > WIN_GUEST_WINDOW ? span : (size_t)WIN_GUEST_WINDOW;
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    void *ram;

    window = (window + 0xFFFF) & ~(size_t)0xFFFF;
    if (kb) {
        s_VirtualAlloc2 = (pfn_VirtualAlloc2)(void (*)(void))
            GetProcAddress(kb, "VirtualAlloc2");
        s_MapViewOfFile3 = (pfn_MapViewOfFile3)(void (*)(void))
            GetProcAddress(kb, "MapViewOfFile3");
    }

    if (s_VirtualAlloc2 && s_MapViewOfFile3) {
        void *base = s_VirtualAlloc2(GetCurrentProcess(), NULL, window,
                                     MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                     PAGE_NOACCESS, NULL, 0);
        if (base) {
            g_win_window_base = (uintptr_t)base;
            g_win_window_size = window;
            ram = layout_map_view(mapping, ram_size, base);
            if (ram == base) {
                g_win_reserve_method = "placeholder (VirtualAlloc2 + MapViewOfFile3)";
                return ram;
            }
            fprintf(stderr, "xbox_MemoryLayoutInit: placeholder reservation at %p"
                    " could not take the RAM view (error %lu); falling back\n",
                    base, GetLastError());
            if (ram)
                UnmapViewOfFile(ram);
            win_release_window();
        } else {
            fprintf(stderr, "xbox_MemoryLayoutInit: VirtualAlloc2 placeholder"
                    " reservation of %zu MB failed (error %lu); falling back\n",
                    window >> 20, GetLastError());
        }
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: VirtualAlloc2/MapViewOfFile3 not"
                " found in kernelbase.dll; falling back to an unreserved"
                " 4 GB window\n");
    }

    {
        void *probe = VirtualAlloc(NULL, window, MEM_RESERVE, PAGE_NOACCESS);
        if (probe) {
            VirtualFree(probe, 0, MEM_RELEASE);
            ram = MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                  ram_size, probe);
            if (ram) {
                g_win_reserve_method = "probed free window (not held; racy)";
                return ram;
            }
        }
    }
    return NULL;
}
#endif /* _WIN32 */
/* How much of the tiled aperture can exist.
 *
 * Two ceilings, both below the mapped RAM size once that is large:
 *
 *   - it starts at 0xF0000000 in a 32-bit guest address space, so it can
 *     never reach past 0x100000000; and
 *   - the NV2A register aperture sits at 0xFD000000, which is where the
 *     window really ends on hardware.
 *
 * Asking for the full RAM size overlapped both and MapViewOfFileEx failed
 * with ERROR_INVALID_ADDRESS -- a warning at startup and then a fault on the
 * title's first surface write, with nothing connecting the two. */
/* How much guest address space is mapped.
 *
 * For anything that dereferences an address it read out of guest memory --
 * a descriptor pointer a device model follows, say. Those are attacker-ish
 * input in the only sense that matters here: the title can leave one
 * uninitialised, and 0xCCCCCCCC dereferenced is a crash in the runtime
 * rather than a fault the title would have taken. */
size_t xbox_GetMappedSize(void)
{
    return g_memory_size;
}

static size_t xbox_TiledApertureSize(void)
{
    uint64_t end = XBOX_NV2A_BASE < 0x100000000ULL
                 ? XBOX_NV2A_BASE : 0x100000000ULL;
    size_t max = (size_t)(end - XBOX_TILED_BASE);
    return g_memory_size < max ? g_memory_size : max;
}

static HANDLE g_nv2a_ack_thread = NULL;
static volatile LONG g_nv2a_ack_stop = 0;

/*
 * NV2A busy-bit acknowledgement.
 *
 * D3D8 talks to the GPU through set-a-bit / wait-for-hardware-to-clear-it
 * handshakes. Against plain RAM the bit is set and nothing ever clears it, so
 * the title spins forever. Halo hangs in the push-buffer kick at 0x001EF930:
 *
 *     mov  [eax+0x100410], edx     ; set 0x10000
 *   L: test [eax+0x100410], 0x10000
 *     jne  L                       ; wait for the GPU
 *
 * Clearing those bits from a thread is not a hack around the handshake, it is
 * the handshake: on hardware the GPU clears them asynchronously, which is
 * exactly what this does. Work that would have been submitted is being done by
 * the D3D11 layer instead, so acknowledging immediately is honest.
 *
 * Only registers listed here are touched. Blanket-zeroing the aperture would
 * also wipe registers holding real state.
 *
 * ponytail: table-driven, extend as more handshakes turn up. A spin on a bit
 * that is not listed still hangs -- run the title and the watchdog sample will
 * name the register.
 */
static const struct { uint32_t offset; uint32_t busy_mask; } NV2A_ACK[] = {
    { 0x100410, 0x00010000u },  /* PFB flush kick, Halo 0x001EF930 */

    /* Interrupt status registers. These are write-1-to-clear on hardware, so
     * an ISR "clearing" one writes the pending bit back -- against plain RAM
     * that sets it instead, the interrupt stays pending forever, and the
     * service routine re-enters until the stack is gone. Halo dies exactly
     * that way: CMiniport::ServiceGrInterrupt writes 0x1000 to PGRAPH_INTR to
     * acknowledge, reads it back still pending, and recurses into a native
     * stack overflow.
     *
     * Holding them at zero is correct rather than convenient: nothing here
     * ever raises a GPU interrupt, so "none pending" is the truth. */
    { 0x000100, 0xFFFFFFFFu },  /* PMC_INTR_0    */
    { 0x001100, 0xFFFFFFFFu },  /* PBUS_INTR_0   */
    { 0x002100, 0xFFFFFFFFu },  /* PFIFO_INTR_0  */
    { 0x400100, 0xFFFFFFFFu },  /* PGRAPH_INTR   */
    { 0x600100, 0xFFFFFFFFu },  /* PCRTC_INTR_0  */
};

/*
 * Bits that must always read as SET. The mirror image of the table above:
 * where an interrupt-pending bit is false because nothing raises interrupts,
 * a queue-empty bit is true because nothing is queued.
 *
 * Halo's CMiniport::TilingUpdateIdle spins until the PFIFO caches report
 * empty (0x001F5CD1). Zeroed RAM says "not empty" forever, so tile setup
 * during CDevice::InitializeFrameBuffers never completes.
 *
 * Note 0x003220 is deliberately absent -- that one exits on the bit being
 * CLEAR, which zeroed memory already gives.
 */
static const struct { uint32_t offset; uint32_t idle_mask; } NV2A_IDLE[] = {
    { 0x002400, 0x00000010u },  /* PFIFO_RUNOUT_STATUS  LOW_MARK (empty) */
    { 0x003214, 0x00000010u },  /* PFIFO_CACHE1_STATUS  LOW_MARK (empty) */
};

/*
 * PFIFO channel DMA pointers. Software writes DMA_PUT and spins until the GPU
 * advances DMA_GET to match -- "you have consumed everything I submitted".
 * Halo's wait is at 0x001F3948:
 *
 *   L: call BusyLoop
 *      ecx = [[dev+0x2304] + 0x44]   ; DMA_GET
 *      edx = [dev]                   ; DMA_PUT
 *      test (edx ^ ecx), 0xfffffff
 *      jne L
 *
 * [dev+0x2304] is 0xFD800000, so the channel's USER area sits at aperture
 * offset 0x800000 and the two pointers are at +0x40 / +0x44. Copying PUT to
 * GET is the acknowledgement; the commands are not executed from the push
 * buffer here -- the D3D11 layer draws -- so reporting them consumed is the
 * truthful answer.
 *
 * This was written once, removed, and restored. It was removed because
 * [dev+0x2304] read as 0x0080F7FF, i.e. no register to acknowledge -- but that
 * garbage was a downstream symptom of ordinal 47 having no stdcall arg size,
 * which walked esp 8 bytes off and made D3D initialise the DMA channel with
 * `this` = 1. With that fixed the pointer is correct and so is this.
 */
#define NV2A_USER_DMA_PUT 0x800040u
#define NV2A_USER_DMA_GET 0x800044u

/*
 * The same channel's pointers on the PFIFO side of the aperture.
 *
 * The USER area above is the window software writes through; PFIFO holds the
 * engine's own copy, and D3D reads it back on the path where the USER pointer
 * is not usable. The title's channel context switch saves and restores all
 * four of these as one block (DDS9 0x002FE2xx), which is what identifies them:
 *
 *   0x3240 CACHE1_DMA_PUT          0x3248 CACHE1_REF
 *   0x3244 CACHE1_DMA_GET          0x324C CACHE1_DMA_SUBROUTINE
 *
 * DMA_SUBROUTINE matters because it is not a flag: bits 31:1 are the offset
 * the engine returns to when a pushbuffer subroutine ends, and bit 0 says
 * whether one is running. DDS9's free-space calculation (sub_002F6CC0) reads
 * the USER GET first and falls back to this register's return offset when
 * that lands outside the ring -- i.e. "the GPU is off in a subroutine, so ask
 * where it will come back to". Zeroed RAM answers 0 to both, which is below
 * the ring base, and the free-space subtraction then goes negative and is
 * clamped to zero. The reserve wants 0x2000 bytes, gets 0, and spins.
 *
 * Not acknowledged here, only reported. DDS9 reads the USER pair and never
 * reaches the fallback, so every value in this block is zero for the one
 * title that was traced -- mirroring PUT to GET would be a guess dressed as
 * a handshake. The watchdog prints them so the next title to spin here is
 * diagnosed from data instead.
 */
#define NV2A_PFIFO_DMA_PUT        0x003240u
#define NV2A_PFIFO_DMA_GET        0x003244u
#define NV2A_PFIFO_REF            0x003248u
#define NV2A_PFIFO_DMA_SUBROUTINE 0x00324Cu

/*
 * Free-running counters in the MCPX aperture.
 *
 * Some hardware registers are clocks, not flags: software reads them and waits
 * until the value passes a target. Against zeroed RAM the value never moves and
 * the wait is forever. DirectSound's CMcpxCore::SetupVoiceProcessor spins on
 * the APU sample counter at 0xFE820010 exactly this way, which is where Halo
 * stopped once input initialisation started working.
 *
 * Ticking it is the honest model: on hardware this counter advances on its own
 * whether or not anything is listening.
 *
 * ponytail: the rate is "as fast as this thread loops", not 48 kHz. Nothing
 * paces audio off it yet. Derive it from a real clock if timing starts to
 * matter.
 */
/*
 * AC'97 bus-master reset, modelled by trapping the write rather than by
 * clearing the bit afterwards.
 *
 * Each of the three DMA channels -- PCM In, PCM Out, Mic In -- has a one-byte
 * control register at NABM + 0x0B, and bit 1 is RR, "Reset Registers".
 * Software sets it and waits for the controller to clear it. DDS9 does that
 * inside DirectSoundCreate, and the wait is worth quoting because it is not a
 * poll:
 *
 *     mov  cl, [eax+0xFEC0010B]
 *     and  cl, 2
 *   L: test cl, cl
 *     jne  L
 *
 * MSVC hoisted the load out of the loop -- the pointer was not volatile -- so
 * the title reads the register exactly ONCE, a few instructions after writing
 * it, and spins forever on whatever that single read returned. On hardware
 * the reset has long completed by then.
 *
 * That rules out the NV2A_ACK approach. A thread that clears the bit
 * afterwards is racing a window a few instructions wide and gets only one
 * attempt; measured, it loses, and the title sits on a stale cl = 2 while the
 * register itself reads 0. The bit has to be clear at the moment of the read,
 * which means the write must never deposit it.
 *
 * So the page is PAGE_READONLY: reads run at full speed and see plain memory,
 * writes fault. The fault handler makes the page writable, single-steps the
 * faulting instruction, then masks RR out of the three control bytes and
 * re-protects. No instruction decoding, which matters because the write forms
 * a compiler emits here are not worth enumerating -- and being wrong about
 * one would corrupt a register rather than fail visibly.
 *
 * Only RR. Bit 0 is RPBM, run/pause bus master, which software owns.
 */
#define AC97_NABM_OFFSET  0x400000u   /* 0xFEC00000 within the MCPX aperture */
#define AC97_TRAP_BYTES   0x1000u
#define AC97_RR           0x02u

static void *g_ac97_page = NULL;      /* host address of the trapped page */
static void *g_ac97_veh  = NULL;
#if defined(_WIN32)
static RECOMP_TLS int s_ac97_stepping = 0;   /* the VEH's single-step state */
#endif

static void ac97_clear_reset_bits(void)
{
    /* Every bus-master channel, not the three a PC AC'97 has.
     *
     * The generic controller has PCM In, PCM Out and Mic In at NABM +0x00,
     * +0x10 and +0x20; the MCPX has more, and DDS9 walks a table of channel
     * offsets rather than naming them. It reset the channel at +0x00 first
     * and then one at +0x60 -- which a three-entry list did not cover, so it
     * spun on the second exactly as it had on the first. Sweeping the whole
     * NABM block is both simpler and right: +0x0B is the control byte of
     * whatever channel lives there, and RR is the same bit in all of them. */
    uint32_t off;

    for (off = 0x10B; off < 0x180; off += 0x10) {
        volatile uint8_t *r = (volatile uint8_t *)((char *)g_ac97_page + off);
        if (*r & AC97_RR)
            *r = (uint8_t)(*r & ~AC97_RR);
    }
}

static LONG CALLBACK ac97_write_veh(PEXCEPTION_POINTERS ep)
{
#if defined(_WIN32)
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_ac97_page)
        return EXCEPTION_CONTINUE_SEARCH;

    /* Second half: the faulting write has now executed. Apply what the
     * controller would have done and close the page again. Thread-local,
     * because another thread must not mistake its own single-step for this
     * one -- and re-protecting from the wrong thread would strand this one
     * mid-step. */
    if (code == EXCEPTION_SINGLE_STEP && s_ac97_stepping) {
        s_ac97_stepping = 0;
        ac97_clear_reset_bits();
        VirtualProtect(g_ac97_page, AC97_TRAP_BYTES, PAGE_READONLY, &old);
        ep->ContextRecord->EFlags &= ~0x100u;   /* clear TF */
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if (fault >= (uintptr_t)g_ac97_page
                && fault < (uintptr_t)g_ac97_page + AC97_TRAP_BYTES) {
            if (!VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                                PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_ac97_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;   /* TF: step the write */
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
#else
    /* The non-Windows VEH shim never fires and EXCEPTION_POINTERS is
     * opaque there, so there is nothing to decode. */
    (void)ep;
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

#if !defined(_WIN32)
#include "../platform/mmio_decode.h"
#include "../platform/mmio_decode_a64.h"
#endif
/* POSIX hosts with a decoder for their own stores: arm64 (A64) and x86-64
 * Linux (the Windows decoder over the signal's gregs). */
#if !defined(_WIN32) && (defined(__aarch64__) || defined(MMIO_DECODE_X64))
#define XBOX_MMIO_TRAP_POSIX 1
#endif

#if defined(XBOX_MMIO_TRAP_POSIX)
#include <sys/mman.h>
#include <unistd.h>
static size_t g_ac97_hsize;    /* host page: 16 KB on arm64 Darwin */

static uint64_t ac97_posix_rd(void *dev, uint32_t off, int size)
{
    uint64_t v = 0;
    memcpy(&v, (char *)dev + off, size > 8 ? 8 : size);
    return v;
}

static void ac97_posix_wr(void *dev, uint32_t off, uint64_t v, int size)
{
    memcpy((char *)dev + off, &v, size > 8 ? 8 : size);
}

/* POSIX half of the AC'97 write trap: the page is PROT_READ, so a
 * write arrives as SIGBUS/SIGSEGV; the title's fault handler reaches this
 * through xbox_PosixMmioFault before reporting. The store is emulated onto
 * the page (open for the moment), the controller's reaction applied, and the
 * page closed again. Returns 1 when the fault was this trap and the access
 * was serviced. */
static volatile int g_ac97_posix_lock;

int xbox_Ac97PosixFault(void *ucv, uintptr_t fault)
{
    int ok;

    if (!g_ac97_page || fault < (uintptr_t)g_ac97_page
            || fault >= (uintptr_t)g_ac97_page + g_ac97_hsize)
        return 0;
    /* One trap at a time. The page is open process-wide while the store is
     * emulated, so a second thread trapping in that window would have its
     * page closed under it by the first thread's mprotect and fault inside
     * the emulation. Spin: the window is a few hundred instructions, and a
     * plain store from another thread while the page is open is still
     * caught by the sweep below if it lands before it; one landing between
     * the sweep and the close keeps its RR bit until the next trap. That
     * residual needs two threads resetting channels at once, which
     * DirectSound's single-threaded init never does. */
    while (__atomic_exchange_n(&g_ac97_posix_lock, 1, __ATOMIC_ACQUIRE))
        ;
    /* Not opened: the emulated store would fault again on this thread,
     * which holds the lock it would then spin on. Let it be reported. */
    if (mprotect(g_ac97_page, g_ac97_hsize, PROT_READ | PROT_WRITE) != 0) {
        __atomic_store_n(&g_ac97_posix_lock, 0, __ATOMIC_RELEASE);
        return 0;
    }
#if defined(__aarch64__)
    ok = mmio_emulate_a64((ucontext_t *)ucv, (uint32_t)(fault - (uintptr_t)g_ac97_page),
                          g_ac97_page, ac97_posix_rd, ac97_posix_wr);
#else
    ok = mmio_emulate((ucontext_t *)ucv, (uint32_t)(fault - (uintptr_t)g_ac97_page),
                      g_ac97_page, ac97_posix_rd, ac97_posix_wr);
#endif
    if (ok)
        ac97_clear_reset_bits();
    mprotect(g_ac97_page, g_ac97_hsize, PROT_READ);
    __atomic_store_n(&g_ac97_posix_lock, 0, __ATOMIC_RELEASE);
    return ok;
}
#endif

/* Arm the trap. Called once the MCPX aperture exists, and only alongside the
 * rest of RECOMP_AC97_READY: a title that never gets as far as resetting a
 * channel has nothing to gain from it, and the page fault costs something. */
static void ac97_arm_write_trap(void)
{
    DWORD old;

    if (!g_mcpx_memory || g_ac97_page)
        return;
#if !defined(_WIN32) && !defined(XBOX_MMIO_TRAP_POSIX)
    /* No POSIX decoder for this host's stores: a trapped write would be a
     * fault nothing services. Leave the page writable. */
    (void)old;
    fprintf(stderr, "  AC97: bus-master write trap not available on this"
                    " host; a channel reset will spin\n");
    return;
#endif
    g_ac97_page = (char *)g_mcpx_memory + AC97_NABM_OFFSET;
#if defined(XBOX_MMIO_TRAP_POSIX)
    (void)old;
    g_ac97_hsize = (size_t)sysconf(_SC_PAGESIZE);
    if (g_ac97_hsize < AC97_TRAP_BYTES)
        g_ac97_hsize = AC97_TRAP_BYTES;
    if (mprotect(g_ac97_page, g_ac97_hsize, PROT_READ) != 0) {
        g_ac97_page = NULL;
        fprintf(stderr, "  AC97: could not arm the bus-master write trap;"
                        " a channel reset will spin\n");
        return;
    }
    fprintf(stderr, "  AC97: bus-master writes trapped at 0x%08X"
                    " (POSIX; channel reset completes on write)\n",
            XBOX_MCPX_BASE + AC97_NABM_OFFSET);
    return;
#endif
    /* First, so it runs before the game target's own crash reporter, which
     * would otherwise print the write as an access violation. */
    g_ac97_veh = AddVectoredExceptionHandler(1, ac97_write_veh);
    if (!g_ac97_veh
            || !VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                               PAGE_READONLY, &old)) {
        if (g_ac97_veh) {
            RemoveVectoredExceptionHandler(g_ac97_veh);
            g_ac97_veh = NULL;
        }
        g_ac97_page = NULL;
        fprintf(stderr, "  AC97: could not arm the bus-master write trap;"
                        " a channel reset will spin\n");
        return;
    }
    fprintf(stderr, "  AC97: bus-master writes trapped at 0x%08X"
                    " (channel reset completes on write)\n",
            XBOX_MCPX_BASE + AC97_NABM_OFFSET);
}

/*
 * Trapped-MMIO dispatch: one call for a title's fault handler.
 *
 * Three models answer hardware registers by faulting on them -- the APU, the
 * AC'97 bus-master page and the USB OHCI controllers -- and each has its own
 * handler. A title's fault handler had to call them one by one, and one whose
 * handler missed a model died at that device's first register access. These
 * route the fault to whichever model owns the address and return 1 when it
 * was serviced, so the caller resumes the thread instead of reporting a
 * crash. They only re-route: each model's own handler does the work.
 */
#include "apu/apu.h"
#include "usb/ohci.h"

#define MMIO_APU_BASE 0xFE800000u   /* what MemoryLayoutInit unmaps for the APU */
#define MMIO_APU_END  0xFE880000u
/* The part of that window MemoryLayoutInit actually traps: registers and the
 * voice processor. The GP and EP DSP memories above stay RAM (see there).
 * tools/recomp/lifter.py APU_MMIO_TRAP_HI is the same bound. */
#define APU_TRAP_BYTES 0x00030000u

extern MCPXAPUState *g_apu_state;   /* apu_mmio_hook.c; NULL until audio is up */
static int g_apu_mmio_trapped;      /* defined with the MCPX state below */

/* The guest VA a host fault address names. Only an address inside the 4 GB
 * guest window names one: truncating the offset to 32 bits would let a host
 * address far above it alias into a device range. */
static int mmio_fault_va(uintptr_t fault, uint32_t *va)
{
    uintptr_t base = (uintptr_t)xbox_GetMemoryOffset();
    uint64_t rel = (uint64_t)fault - (uint64_t)base;

    if (fault < base || rel >= 0x100000000ull)
        return 0;
    *va = (uint32_t)rel;
    return 1;
}

/* A constant-address mov into the trapped APU window, called from generated
 * code (XBOX_MMIO_R and _W in recomp_types.h) instead of faulting. Under Proton
 * each fault is a Wine exception dispatch of about 51 us, and DirectSound
 * makes thousands of these accesses a second in play. The model is called
 * under exactly the conditions in which the same access would fault and be
 * serviced; otherwise (audio off, the model not up yet, an offset the trap
 * does not cover) this is the plain access the generated code made before,
 * at the same width, faulting just as it did. */
uint32_t xbox_MmioRead(uint32_t va, int size)
{
    uint32_t off = va - MMIO_APU_BASE;

    if (g_apu_mmio_trapped && off < APU_TRAP_BYTES && g_apu_state)
        return apu_hook_direct_rd(off, size);
    switch (size) {
    case 1:  return *(volatile uint8_t *)((uintptr_t)va + g_memory_offset);
    case 2:  return *(volatile uint16_t *)((uintptr_t)va + g_memory_offset);
    default: return *(volatile uint32_t *)((uintptr_t)va + g_memory_offset);
    }
}

void xbox_MmioWrite(uint32_t va, uint32_t value, int size)
{
    uint32_t off = va - MMIO_APU_BASE;

    if (g_apu_mmio_trapped && off < APU_TRAP_BYTES && g_apu_state) {
        apu_hook_direct_wr(off, value, size);
        return;
    }
    switch (size) {
    case 1:  *(volatile uint8_t *)((uintptr_t)va + g_memory_offset) = (uint8_t)value; break;
    case 2:  *(volatile uint16_t *)((uintptr_t)va + g_memory_offset) = (uint16_t)value; break;
    default: *(volatile uint32_t *)((uintptr_t)va + g_memory_offset) = value; break;
    }
}

#if defined(_WIN32)
extern bool apu_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                                 uint32_t fault_xbox_va, int is_write);

/* Win32: call from the title's VEH for an access violation; on 1, return
 * EXCEPTION_CONTINUE_EXECUTION. APU, then OHCI. The AC'97 page needs no call
 * here: its trap is a VEH of its own, installed first, because it single-steps
 * the write and so has to see the EXCEPTION_SINGLE_STEP that follows. */
int xbox_VehMmioFault(void *exception_pointers)
{
    PEXCEPTION_POINTERS ep = (PEXCEPTION_POINTERS)exception_pointers;
    uintptr_t fault;
    uint32_t va;

    if (!ep || ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return 0;
    fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (!mmio_fault_va(fault, &va))
        return 0;
    if (va >= MMIO_APU_BASE && va < MMIO_APU_END)
        return g_apu_state
            && apu_hook_handle_mmio(ep->ContextRecord, fault, va,
                   ep->ExceptionRecord->ExceptionInformation[0] ? 1 : 0);
    if (xbox_OhciOwnsAddress(va))
        return xbox_OhciHandleMmio(ep->ContextRecord, va);
    return 0;
}
#else
#if defined(XBOX_MMIO_TRAP_POSIX)
extern bool apu_hook_handle_mmio_posix(void *ucv, uintptr_t fault_addr,
                                       uint32_t fault_xbox_va, int is_write);
#endif

/* POSIX: call from the title's SIGBUS/SIGSEGV handler (SA_SIGINFO) with its
 * ucontext_t * and si_addr; on 1, return from the handler and the thread
 * resumes after the emulated instruction. APU, then AC'97, then OHCI. Only
 * arm64 hosts and x86-64 Linux have a decoder; elsewhere nothing is trapped
 * and this returns 0. */
int xbox_PosixMmioFault(void *ucv, uintptr_t fault)
{
#if defined(XBOX_MMIO_TRAP_POSIX)
    uint32_t va;

    if (!mmio_fault_va(fault, &va))
        return 0;
    /* The APU decodes the direction from the opcode; is_write is advisory. */
    if (va >= MMIO_APU_BASE && va < MMIO_APU_END)
        return g_apu_state
            && apu_hook_handle_mmio_posix(ucv, fault, va, 0);
    if (xbox_Ac97PosixFault(ucv, fault))
        return 1;
    if (xbox_OhciOwnsAddress(va))
        return xbox_OhciHandleMmio(ucv, va);
#else
    (void)ucv; (void)fault;
#endif
    return 0;
}
#endif

/*
 * Command words the DSP stub completes instantly. A bring-up probe, not a
 * model.
 *
 * The GP and EP DSPs in src/apu are stubs -- effects bypass, encode
 * passthrough -- and a stub that never completes is worse for a title than
 * one that completes at once, because the title cannot get past it at all.
 * DDS9 posts a command and waits for the DSP to clear it:
 *
 *     mov  [ebx], 3            ; ebx = scratch + 0x810
 *   L: cmp  dword [ebx], 0
 *     jne  L
 *
 * Unlike the AC'97 reset bit, this one re-reads every iteration, so clearing
 * it from here is a race this side wins rather than loses.
 *
 * Why an environment variable rather than a registration API: the word's
 * address is reached as *(*(*(this+8)+0x10)) + 0x810 from an object with no
 * global anchor, and the APU never sees that address directly -- it reaches
 * the block through the scatter-gather descriptors the title programmed. So
 * the honest fix is for the GP stub to follow those descriptors, which is DSP
 * work. This exists to answer, in one run and without that work, whether
 * completing the command is in fact all the title is waiting for.
 *
 * RECOMP_DSP_ACK=0x804A8810[,...] -- up to 8 words, zeroed whenever non-zero.
 */
#define XBOX_MAX_DSP_ACK 8
static uint32_t g_dsp_ack[XBOX_MAX_DSP_ACK];
static int g_dsp_ack_count = 0;

static void dsp_ack_init(void)
{
    const char *spec = recomp_env(RENV_DSP_ACK);
    char buf[128], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_dsp_ack_count < XBOX_MAX_DSP_ACK; ) {
        unsigned long va = strtoul(q, &end, 0);
        if (end == q)
            break;
        g_dsp_ack[g_dsp_ack_count++] = (uint32_t)va;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_dsp_ack_count)
        fprintf(stderr, "  DSP ack: %d command word(s) will be completed"
                        " immediately\n", g_dsp_ack_count);
}

static int fence_readable(uint32_t va, uint32_t bytes);  /* defined below */

/* Hold a guest global at a value. A bring-up probe, like the DSP ack.
 *
 * There is exactly one reason this exists: to answer "is the title waiting on
 * this?" in one run, before spending a day making the thing that would set it
 * honestly. It is not a fix and must not be mistaken for one -- whatever it
 * holds, nothing in the guest is producing, so the state it fakes is
 * inconsistent with everything downstream of it by construction.
 *
 * RECOMP_POKE=0x30F234:1,0x30F238:1
 */
#define XBOX_MAX_POKE 8
static struct { uint32_t va, value; } g_poke[XBOX_MAX_POKE];
static int g_poke_count;

static void poke_init(void)
{
    const char *spec = recomp_env(RENV_POKE);
    char buf[192], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_poke_count < XBOX_MAX_POKE; ) {
        unsigned long va = strtoul(q, &end, 0);
        unsigned long val = 0;
        if (end == q)
            break;
        if (*end == ':')
            val = strtoul(end + 1, &end, 0);
        g_poke[g_poke_count].va    = (uint32_t)va;
        g_poke[g_poke_count].value = (uint32_t)val;
        g_poke_count++;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_poke_count)
        fprintf(stderr, "  POKE: holding %d guest global(s) -- bring-up probe,"
                        " not a fix\n", g_poke_count);
}

static void poke_tick(void)
{
    int i;

    for (i = 0; i < g_poke_count; i++) {
        if (!fence_readable(g_poke[i].va, 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_poke[i].va + g_memory_offset);
            if (*w != g_poke[i].value)
                *w = g_poke[i].value;
        }
    }
}

static void dsp_ack_tick(void)
{
    int i;

    for (i = 0; i < g_dsp_ack_count; i++) {
        /* fence_readable rather than a bare bounds test: these land in the
         * contiguous window, which a plain size check against the main map
         * rejects. */
        if (!fence_readable(g_dsp_ack[i], 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_dsp_ack[i] + g_memory_offset);
            if (*w)
                *w = 0;
        }
    }
}

static const uint32_t MCPX_COUNTERS[] = {
    0x020010,   /* APU GP sample counter, DirectSound SetupVoiceProcessor */
};

static void *g_mcpx_regs = NULL;
/* Set when the APU's registers are unmapped so they can be routed to the
 * emulated APU. Once that happens they are no longer plain memory, and the
 * counter ticking below must leave them alone -- writing through the pointer
 * faults, and the emulated APU owns those registers anyway. */
static int g_apu_mmio_trapped = 0;   /* declared above, with xbox_MmioRead */

/*
 * GPU completion fences the title waits on in guest memory rather than in the
 * aperture. See xbox_Nv2aMirrorFence in the header for why this is the same
 * acknowledgement the NV2A_ACK table makes, and why the address has to be
 * followed through the device struct instead of being a constant.
 */
#define XBOX_MAX_FENCE_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t put_off;
    uint32_t get_ptr_off;
} g_fence_mirrors[XBOX_MAX_FENCE_MIRRORS];
static int g_fence_mirror_count = 0;

int xbox_Nv2aMirrorFence(uint32_t device_ptr_va,
                         uint32_t put_off, uint32_t get_ptr_off)
{
    if (g_fence_mirror_count >= XBOX_MAX_FENCE_MIRRORS)
        return -1;
    g_fence_mirrors[g_fence_mirror_count].device_ptr_va = device_ptr_va;
    g_fence_mirrors[g_fence_mirror_count].put_off = put_off;
    g_fence_mirrors[g_fence_mirror_count].get_ptr_off = get_ptr_off;
    g_fence_mirror_count++;
    fprintf(stderr, "  NV2A fence mirror: device at 0x%08X,"
            " PUT +0x%X -> *(GET +0x%X)\n",
            device_ptr_va, put_off, get_ptr_off);
    return 0;
}
/* A guest address is usable only once the window is mapped and it lands
 * inside it; the chain is followed fresh every poll because the title may not
 * have built it yet. */
static int fence_readable(uint32_t va, uint32_t bytes)
{
    /* Page zero is unmapped, so the bound is the first mapped page rather than
     * just "not null": the device pointer is zero until the title creates the
     * device, and this thread polls from before that. Rejecting only 0 let
     * dev + get_ptr_off through as 0x34 and faulted on the very first tick. */
    if (g_memory_base == NULL || va < XBOX_FS_BASE)
        return 0;
    /* The contiguous window is mapped separately and sits far above the main
     * range, so a size check against g_memory_size rejects it. The fence a
     * title waits on is exactly the kind of block that lives there --
     * MmAllocateContiguousMemory is where a GPU-written semaphore comes
     * from -- so a chain ending in that window has to be followed, not
     * discarded. */
    if (va >= XBOX_CONTIG_BASE
            && (uint64_t)va + bytes <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return g_contig_memory != NULL;
    return (size_t)va + bytes <= g_memory_size;
}

/*
 * Two counters inside the device, one of which the GPU owns.
 *
 * D3D's swap throttle is a pair: the title bumps "frames submitted" itself and
 * waits for "frames completed", which on hardware only the GPU moves. The Xbox
 * dashboard's is exactly that, at guest 0x000AF121 --
 *
 *     eax = [esi+0x2518]        ; completed
 *     ecx = [esi+0x2B60]        ; submitted
 *     ecx = ecx - eax
 *     if (ecx < 2) proceed      ; else spin on a 400-iteration delay loop
 *
 * -- and with nothing moving completed it spins there forever once two frames
 * are outstanding. That delay loop was 99.8 million of the dashboard's calls,
 * against 35 thousand for the next function down.
 *
 * This differs from xbox_Nv2aFrameCounter, which advances a counter on a 60 Hz
 * clock, in the way that matters for this pair: a free-running counter can
 * pass submitted, and then submitted - completed underflows to about four
 * billion, which is >= 2, and the spin never ends again. Mirroring cannot do
 * that, because completed is only ever whatever submitted already is.
 *
 * It is also simply true here. The pushbuffer is executed at submit, so by the
 * time the title asks whether the frame is finished, it is.
 */
#define XBOX_MAX_COUNTER_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t src_off, dst_off;
} g_counter_mirrors[XBOX_MAX_COUNTER_MIRRORS];
static int g_counter_mirror_count = 0;

int xbox_Nv2aMirrorCounter(uint32_t device_ptr_va,
                           uint32_t src_off, uint32_t dst_off)
{
    if (g_counter_mirror_count >= XBOX_MAX_COUNTER_MIRRORS)
        return -1;
    g_counter_mirrors[g_counter_mirror_count].device_ptr_va = device_ptr_va;
    g_counter_mirrors[g_counter_mirror_count].src_off = src_off;
    g_counter_mirrors[g_counter_mirror_count].dst_off = dst_off;
    g_counter_mirror_count++;
    fprintf(stderr, "  NV2A counter mirror: device at 0x%08X,"
            " +0x%X -> +0x%X\n", device_ptr_va, src_off, dst_off);
    return 0;
}

static void counter_mirrors_tick(void)
{
    for (int i = 0; i < g_counter_mirror_count; i++) {
        uint32_t dev;

        if (!fence_readable(g_counter_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_counter_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_counter_mirrors[i].src_off, 4)
                || !fence_readable(dev + g_counter_mirrors[i].dst_off, 4))
            continue;
        {
            volatile uint32_t *dst =
                (volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].dst_off)
                                      + g_memory_offset);
            uint32_t src =
                *(volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].src_off)
                                       + g_memory_offset);
            if (*dst != src)
                *dst = src;
        }
    }
}

/*
 * Frame counters the title polls to pace itself.
 *
 * D3D keeps a swap count inside the device and bumps it once per presented
 * frame; a title that wants to wait a frame reads it and spins until it moves.
 * Wreckless does exactly that at guest 0x000DC5E0 -- "loop while the counter
 * has advanced by less than 2" -- so a counter that never moves is not a
 * dropped frame, it is a hang with a full asset load behind it.
 *
 * Nothing here presents, so nothing would ever move it. Advancing it on a
 * clock is what makes the wait terminate, and 60 Hz is the rate the title
 * expects the display to run at. Followed through the device pointer for the
 * same reason the fence is: the device is allocated at runtime.
 */
#define XBOX_MAX_FRAME_COUNTERS 4
#define XBOX_FRAME_PERIOD_MS    16      /* ~60 Hz */

/* A counter can belong to the title after all. A title may register the
 * miniport's own vblank count, which D3D's vblank DPC bumps itself once
 * vblanks reach the title (RECOMP_VBLANK); bumped here per flip as well, it
 * ran at 60 Hz plus the flip rate, and video and loads timed on it played
 * several times too fast. So under the flip hold each bump first checks
 * whether something else moved the counter since the last one; one that
 * keeps moving on its own is the title's and is left alone for as long as
 * it keeps moving (nv2a_flip_hold.h). The first bump only seeds: a field
 * D3D initialised is not the title counting. */
static struct {
    uint32_t device_ptr_va;
    uint32_t counter_off;
    XboxFrameCounterBump bump;
} g_frame_counters[XBOX_MAX_FRAME_COUNTERS];
static int   g_frame_counter_count = 0;
static DWORD g_frame_counter_last_ms = 0;
static uint32_t g_frame_counters_owned;

extern int nv2a_pb_exec_flip_pacing(void);
extern void nv2a_pb_exec_put_read(uint32_t vbl, uint32_t put);
extern uint32_t nv2a_pb_exec_flip_vblanks(void);

/* Registered counters the title is moving itself right now. */
uint32_t xbox_Nv2aFrameCountersOwned(void) { return g_frame_counters_owned; }

static void frame_counter_bump(int i)
{
    uint32_t dev;
    volatile uint32_t *p;
    int r;

    if (!fence_readable(g_frame_counters[i].device_ptr_va, 4))
        return;
    dev = *(volatile uint32_t *)((uintptr_t)g_frame_counters[i].device_ptr_va
                                 + g_memory_offset);
    if (!fence_readable(dev + g_frame_counters[i].counter_off, 4))
        return;
    p = (volatile uint32_t *)((uintptr_t)(dev + g_frame_counters[i].counter_off)
                              + g_memory_offset);
    r = xbox_FrameCounterBump(&g_frame_counters[i].bump, p,
                              nv2a_pb_exec_flip_pacing(), xbox_GuestTickCount());
    if (r == XBOX_FRAME_COUNTER_HANDED_OVER) {
        g_frame_counters_owned++;
        fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X keeps"
                " moving on its own (0x%08X): the title counts it, the"
                " toolkit stops\n", g_frame_counters[i].device_ptr_va,
                g_frame_counters[i].counter_off, *p);
    } else if (r == XBOX_FRAME_COUNTER_HANDED_BACK) {
        g_frame_counters_owned--;
        fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X has"
                " stopped moving on its own: the toolkit bumps it again\n",
                g_frame_counters[i].device_ptr_va,
                g_frame_counters[i].counter_off);
    }
}

int xbox_Nv2aFrameCounter(uint32_t device_ptr_va, uint32_t counter_off)
{
    if (g_frame_counter_count >= XBOX_MAX_FRAME_COUNTERS)
        return -1;
    g_frame_counters[g_frame_counter_count].device_ptr_va = device_ptr_va;
    g_frame_counters[g_frame_counter_count].counter_off   = counter_off;
    g_frame_counter_count++;
    fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X @ %d Hz\n",
            device_ptr_va, counter_off, 1000 / XBOX_FRAME_PERIOD_MS);
    return 0;
}

/* A real swap happened: advance every registered counter, and remember when.
 *
 * The timer below exists for a title nothing presents for. Once the
 * pushbuffer executor is actually running flips, the timer is the wrong
 * clock and an actively harmful one: Half-Life 2's loader paces its intro on
 * this count, so a 62 Hz timer against an executor managing a fraction of a
 * frame per second ran the video forward in virtual time far faster than it
 * could be drawn. Only every few hundredth frame was ever presented, each one
 * sampled part way through its own decode -- which looks exactly like a
 * stalling, blocky video rather than a clock running away.
 */
static DWORD g_frame_counter_flip_ms;

void xbox_Nv2aFrameCounterFlip(void)
{
    int i;

    xbox_GuestDetProfileFlip();

    /* Both stamps here and in frame_counters_tick read the guest clock, so
     * in the deterministic mode the "is something presenting" test is a
     * function of emulated vblanks, not of host speed. Off the mode
     * xbox_GuestTickCount is GetTickCount. */
    g_frame_counter_flip_ms = xbox_GuestTickCount();
    if (!g_frame_counter_flip_ms)
        g_frame_counter_flip_ms = 1;          /* 0 means "never" */
    for (i = 0; i < g_frame_counter_count; i++)
        frame_counter_bump(i);
}

static void frame_counters_tick(void)
{
    DWORD now = xbox_GuestTickCount();
    int i;

    /* 0 means "never" in both stamps. The virtual clock reads 0 for the
     * whole of the first vblank, so it counts as 1 here as it does in the
     * flip stamp: otherwise every pass of that vblank would bump, and
     * now - flip_ms would wrap. */
    if (!now)
        now = 1;
    if (!g_frame_counter_count)
        return;
    if (g_frame_counter_last_ms
            && (now - g_frame_counter_last_ms) < XBOX_FRAME_PERIOD_MS)
        return;
    /* Something is presenting: let it drive the count instead. Two seconds,
     * because the executor's flips are not evenly spaced and a title that
     * genuinely stops presenting still has to be got moving again. */
    if (g_frame_counter_flip_ms && (now - g_frame_counter_flip_ms) < 2000) {
        g_frame_counter_last_ms = now;
        return;
    }
    g_frame_counter_last_ms = now;

    for (i = 0; i < g_frame_counter_count; i++)
        frame_counter_bump(i);
}

/* Set with RECOMP_PB_EXEC: the executor is consuming the pushbuffer, so it
 * can write the fence itself when it reaches the release (nv2a_pb_exec.c). */
static int s_pb_exec = 0;

extern uint32_t nv2a_pb_exec_semaphore_releases(void);
extern uint32_t nv2a_pb_scan_catchups(void);
extern uint32_t nv2a_pb_exec_semaphore_last_va(void);
extern uint32_t nv2a_pb_exec_semaphore_written_value(void);

/* Mirror "submitted" into "completed" -- now only the fallback.
 *
 * With the executor running, the title's fence word is written by
 * NV097_BACK_END_WRITE_SEMAPHORE_RELEASE at the point the executor consumes
 * it, which is the only honest moment. This tick runs at the top of the ack
 * loop, before the scan, so mirroring here as well would report work as done
 * before it had been read -- the same race the DMA_GET comment below
 * describes. So a mirror steps aside once the executor has released a
 * semaphore onto that same word, and keeps going otherwise: with RECOMP_PB_EXEC
 * off, before the first release, or if the title's releases land somewhere
 * else (said once). The executor places releases at the semaphore context
 * DMA's base plus offset, so a mismatch means either the handle was not in
 * RAMHT and the release fell back to the bare offset (the bind logs "not in
 * RAMHT"), or the title releases into a different object than the word it
 * waits on. */
static void fence_mirrors_tick(void)
{
    uint32_t releases = s_pb_exec ? nv2a_pb_exec_semaphore_releases() : 0;
    /* A walk that stopped short of PUT never runs the rest of its segment,
     * and a semaphore release there would leave the title's next fence wait
     * spinning for ever. The walker runs the release itself when it can find
     * it; when it cannot (the rest wraps or is unreadable) it asks for a
     * catch-up, and the mirror then does its write once even where the
     * executor owns the fence: everything submitted counts as done, and the
     * title goes on. */
    static uint32_t last_catchups, missed;
    uint32_t catchups = nv2a_pb_scan_catchups();
    int caught_up = catchups != last_catchups, wrote = 0;
    last_catchups = catchups;

    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4)
                || !fence_readable(dev + g_fence_mirrors[i].put_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (!fence_readable(get_ptr, 4))
            continue;
        if (releases) {
            static int said[XBOX_MAX_FENCE_MIRRORS];
            uint32_t sema = nv2a_pb_exec_semaphore_last_va();
            int same = sema == get_ptr
                    || sema == (XBOX_CONTIG_BASE | (get_ptr & 0x0FFFFFFFu));
            if (!said[i]) {
                said[i] = 1;
                fprintf(stderr, "  NV2A fence mirror: device 0x%08X fence word "
                        "0x%08X %s (semaphore releases land at 0x%08X)\n",
                        g_fence_mirrors[i].device_ptr_va, get_ptr,
                        same ? "now written by the executor; mirror off"
                             : "NOT the semaphore target; mirror stays on",
                        sema);
                fflush(stderr);
            }
            if (same && !caught_up)
                continue;
            if (same)
                wrote = 1;
        }
        {
            volatile uint32_t *fence =
                (volatile uint32_t *)((uintptr_t)get_ptr + g_memory_offset);
            uint32_t put =
                *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].put_off)
                                       + g_memory_offset);
            if (*fence != put)
                *fence = put;
            if (wrote == 1) {
                static unsigned said;
                wrote = 2;
                if (said++ < 8)
                    fprintf(stderr, "  NV2A fence caught up to 0x%08X\n", put);
            }
        }
    }
    if (caught_up && wrote != 2) {
        static unsigned said;
        missed++;
        if (said++ < 8)
            fprintf(stderr, "  NV2A fence catch-up missed (%u so far): no fence"
                    " mirror the executor owns\n", missed);
    }
}

/* PGRAPH 0x400B10 follows the completed fence.
 *
 * XDK D3D's wait-for-idle (reached from the Swap path
 * after a PFB flush) spins until bits 2..6 of this register equal the low five
 * bits of the fence word:
 *
 *   L: mov eax, [regs+0x400B10]
 *      mov ecx, [fence]       ; re-read each pass
 *      shl ecx, 2
 *      xor ecx, eax
 *      test cl, 0x7c
 *      jne L
 *
 * That reads as "the GPU's own copy of the last semaphore value has reached
 * memory". The fence word is written only when the release is consumed (by the
 * executor, or the mirror above), so tracking it here, after the work has been
 * done, gives the same answer the hardware would. The value is read through
 * a registered fence mirror's device; a title that registers none gets the
 * executor's last released semaphore value instead, which is the same
 * number once the executor writes the fence. Against plain RAM the
 * register stays 0 and the wait only passes when the fence happens to be a
 * multiple of 32. The name is not confirmed; the behaviour is what the wait
 * needs. That is 5849's wait; 5558's compares bits 0..4 instead, see
 * xbox_Nv2aPgraphFenceTick. */
#define NV2A_PGRAPH_FENCE_MIRROR 0x400B10u

/* What the title reads as "the GPU has finished through here": the
 * completed-fence word of the first readable fence-mirror device. With no
 * mirror registered at all, the executor's last released semaphore value,
 * once it has released one. 0 (nothing to report) otherwise: before the
 * first release, or while every registered mirror's device is unreadable. */
static int fence_completed(uint32_t *out)
{
    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (!fence_readable(get_ptr, 4))
            continue;
        *out = *(volatile uint32_t *)((uintptr_t)get_ptr + g_memory_offset);
        return 1;   /* one device drives the GPU */
    }
    /* No mirror registered: the executor's last released value is the
     * GPU's own copy of the last semaphore, which is what the register
     * means. Without this a title that registers no mirror (a fresh
     * scaffold) spins in D3D's wait-for-idle for ever. A registered mirror
     * whose device is not readable yet is not this case: the register waits
     * for it, as before (Burnout 3 registers before device creation). */
    if (g_fence_mirror_count == 0 && nv2a_pb_exec_semaphore_releases()) {
        static volatile LONG said;
        if (!InterlockedExchange(&said, 1)) {
            fprintf(stderr, "  NV2A PGRAPH fence: no fence mirror registered;"
                            " 0x400B10 follows the executor's semaphore releases\n");
            fflush(stderr);
        }
        /* What is in memory: a release occ_sema_defer still queues has not
         * completed, so the register must not say it has. */
        *out = nv2a_pb_exec_semaphore_written_value();
        return 1;
    }
    return 0;
}

/* Bits 2..6 is 5849's place for the fence. An older XDK keeps it lower
 * (5558: bits 0..4); the executor reads the place off the 0x0310 word D3D
 * writes next to each release (nv2a_pb_exec_fence_shift). */
extern int nv2a_pb_exec_fence_shift(void);

void xbox_Nv2aPgraphFenceTick(void)
{
    static uint32_t s_last_mask;   /* the ack loop's thread only */
    uint32_t v, mask, old, want;
    volatile uint32_t *r;
    int shift;

    if (!g_nv2a_memory)
        return;
    r = (volatile uint32_t *)((char *)g_nv2a_memory + NV2A_PGRAPH_FENCE_MIRROR);
    if (!fence_completed(&v))
        return;
    shift = nv2a_pb_exec_fence_shift();
    if (shift < 0)
        shift = 2;
    mask = 0x1Fu << shift;
    /* A moved field clears the old one too: 5558's D3D reads reg >> 5 as
     * how far the GPU has read, and the default shift's bits 5..6 would
     * stay in it for the rest of the run. */
    old = *r;
    want = (old & ~(mask | s_last_mask)) | ((v << shift) & mask);
    if (want != old) {
        *r = want;
        xbox_SpinWake();   /* the wait-for-idle above may be sleeping */
    }
    s_last_mask = mask;
}

static int s_nv2a_trace = 0;
/* The periodic [GPU]/[PB] report: set by RECOMP_TRACE=nv2a, pb_scan, or
 * any key that is only ever read inside the report (peek, find_nan,
 * tex_state...). Without it those keys would be accepted and do nothing. */
static int s_pb_report = 0;

/* The display framebuffer, as reported by AvSetDisplayMode. Checksummed once a
 * second so a run can answer the only question that matters before building a
 * presenter: is the guest putting pixels anywhere at all, and do they change
 * from frame to frame. */
static uint32_t s_fb_va, s_fb_pitch;
/* The mode's frame size (0x0 for an unknown word or a pitch that disagrees
 * with it) and AV format, beside the address. Everything that used to assume
 * 480 lines reads these. */
static uint32_t s_fb_mode_w, s_fb_mode_h, s_fb_format;
/* A sequence count around the record: the title's thread sets it, the
 * executor (the ack thread) reads it at every flip, and a half-written
 * record would pair a new address with an old size. Odd while a write is
 * in flight; a reader retries until it saw the same even count on both
 * sides of its copy. */
static uint32_t s_fb_seq;

static void fb_record(uint32_t fb_va, uint32_t pitch, uint32_t w, uint32_t h,
                      uint32_t format)
{
    uint32_t seq = __atomic_load_n(&s_fb_seq, __ATOMIC_RELAXED);

    __atomic_store_n(&s_fb_seq, seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&s_fb_va, fb_va, __ATOMIC_RELAXED);
    __atomic_store_n(&s_fb_pitch, pitch, __ATOMIC_RELAXED);
    __atomic_store_n(&s_fb_mode_w, w, __ATOMIC_RELAXED);
    __atomic_store_n(&s_fb_mode_h, h, __ATOMIC_RELAXED);
    __atomic_store_n(&s_fb_format, format, __ATOMIC_RELAXED);
    __atomic_store_n(&s_fb_seq, seq + 2, __ATOMIC_RELEASE);
}

/* Address and pitch alone, with no size: what a caller without a mode word
 * (the backend smoke's older cases) sets, so the present keeps the clip. */
void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch)
{
    fb_record(fb_va, pitch, 0, 0, 0);
}

/* Bytes per pixel of the linear AV formats D3D passes AvSetDisplayMode (it
 * maps its D3DFORMAT to these codes); 0 for anything else, which is not
 * cross-checked. */
static uint32_t av_format_bpp(uint32_t format)
{
    switch (format) {
    case 0x12: case 0x1E:            return 4;   /* LIN_A8R8G8B8, LIN_X8R8G8B8 */
    case 0x11: case 0x1C: case 0x10: return 2;   /* LIN_R5G6B5, LIN_X1R5G5B5, LIN_A1R5G5B5 */
    default:                         return 0;
    }
}

void xbox_SetDisplayMode(uint32_t fb_va, uint32_t pitch, uint32_t mode, uint32_t format)
{
    ULONG w = 0, h = 0;
    uint32_t bpp = av_format_bpp(format);

    if (!xbox_AvModeSize(mode, &w, &h)) {
        fprintf(stderr, "  [AV] mode 0x%08X: unknown timing 0x%02X, no display size"
                        " (the present keeps the clip extent)\n",
                mode, (mode >> 8) & 0xFF);
    } else if (bpp && pitch && pitch / bpp != w && pitch / bpp != w / 2) {
        /* D3D halves the pitch it passes for a field mode (its buffers are
         * at twice the display pitch), so half the width is a field title,
         * not a disagreement. Any other width is: presenting the mode's
         * width at this pitch would make a row of pitch / w bytes, a pixel
         * size no format has, so record no size and keep the clip. */
        fprintf(stderr, "  [AV] mode 0x%08X is %lux%lu but pitch %u is %u pixels"
                        " of format 0x%02X; no display size (the present keeps the"
                        " clip extent)\n",
                mode, (unsigned long)w, (unsigned long)h, pitch, pitch / bpp, format);
        w = h = 0;
    }
    fb_record(fb_va, pitch, (uint32_t)w, (uint32_t)h, format);
}

uint32_t xbox_GetDisplayMode(uint32_t *pitch, uint32_t *w, uint32_t *h)
{
    uint32_t seq, va, p, mw, mh, spins = 0;

    do {
        /* A writer preempted mid-record would keep a spinning reader from
         * ever seeing an even count on a busy host: let it run. */
        if (++spins > 64)
            SwitchToThread();
        seq = __atomic_load_n(&s_fb_seq, __ATOMIC_ACQUIRE);
        va = __atomic_load_n(&s_fb_va, __ATOMIC_RELAXED);
        p = __atomic_load_n(&s_fb_pitch, __ATOMIC_RELAXED);
        mw = __atomic_load_n(&s_fb_mode_w, __ATOMIC_RELAXED);
        mh = __atomic_load_n(&s_fb_mode_h, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
    } while ((seq & 1) || seq != __atomic_load_n(&s_fb_seq, __ATOMIC_RELAXED));
    if (pitch) *pitch = p;
    if (w) *w = mw;
    if (h) *h = mh;
    return va;
}

/* Where the title last said its framebuffer is, for anything that wants to read
 * guest pixels directly. There was only a setter, so every such reader carried
 * its own hardcoded address instead -- and a title that moves its framebuffer
 * (which is most of them, once it owns one) left that constant pointing at
 * uninitialised memory. A dump taken there is not empty, it is noise, which
 * reads as "the title drew garbage" rather than "you read the wrong page".
 *
 * This is the resolved address, not the physical one AvSetDisplayMode states:
 * the caller resolves before storing, because a physical framebuffer address
 * read directly lands in the loaded image. Getting that wrong is the same bug
 * twice over -- once in the probe below, once in a caller of this. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch)
{
    return xbox_GetDisplayMode(pitch, NULL, NULL);
}

static uint32_t s_display_mode_gen;

void xbox_DisplayModeBump(void)
{
    __atomic_fetch_add(&s_display_mode_gen, 1, __ATOMIC_RELEASE);
}

uint32_t xbox_DisplayModeGeneration(void)
{
    return __atomic_load_n(&s_display_mode_gen, __ATOMIC_ACQUIRE);
}

static void framebuffer_probe_tick(void)
{
    static DWORD last_ms;
    static uint32_t last_sum;
    DWORD now = GetTickCount();
    uint32_t sum = 0, nonzero = 0, i, n, fb_pitch = 0, fb_h = 0, fb_va;
    const uint32_t *p;

    if (!s_nv2a_trace)
        return;
    /* The record through its reader: the title's thread may be setting a
     * mode as this runs. */
    fb_va = xbox_GetDisplayMode(&fb_pitch, NULL, &fb_h);
    if (!fb_h)
        fb_h = 480;
    if (!fb_va || !fb_pitch)
        return;
    if (last_ms && (now - last_ms) < 1000)
        return;
    last_ms = now;
    if ((size_t)fb_va + fb_pitch * fb_h > g_memory_size)
        return;
    p = (const uint32_t *)((uintptr_t)fb_va + g_memory_offset);
    n = (fb_pitch * fb_h) / 4;
    for (i = 0; i < n; i++) {
        sum = sum * 33u + p[i];
        if (p[i]) nonzero++;
    }
    fprintf(stderr, "  [FB] 0x%08X sum=%08X nonzero=%u/%u %s\n",
            fb_va, sum, nonzero, n,
            sum != last_sum ? "CHANGED" : "same");
    last_sum = sum;
    fflush(stderr);
}


/*
 * The KickOff flush, and how long the title waits on it.
 *
 * D3D's KickOff sets PFB 0x100410 bit 16 (flush the write-combine buffers),
 * spins until it clears, and only then writes DMA_PUT. The ack loop below
 * clears it at the top of each tick, and a tick was the scan of the last
 * segment plus a Sleep(1). A title can kick ~16 times a frame, so on macOS it
 * spent ~19 ms of every 33 ms frame in that spin with nothing drawn -- and
 * whatever the walker's draws cost was added on top (a simulated 9.5 ms of
 * draw per frame made it 28.6 ms).
 *
 * Acknowledging the flush on another thread at once does not work: the
 * title then runs a segment or more ahead, its MakeSpace finds
 * more than 8 KB outstanding, puts a NOP-with-notify in the pushbuffer and
 * blocks on the GPU interrupt that would answer it -- which nothing here
 * raises, so it waits forever. The flush wait is what keeps the title within
 * one segment of the walker.
 *
 * So the ack loop keeps the job, but polls every ~50 us between ticks while
 * the title is kicking (RECOMP_FAST_KICK, default on; =0 is the old
 * Sleep(1)). A kick then waits for the walker to finish the segment before
 * it, not for a timer, and the walker starts on a new PUT within ~50 us.
 * Native Windows has no 50 us timed wait (host_time.h): there the naps spin
 * while the loop is within KICK_NAP_SPIN_BUDGET_NS of its last kick, PUT or
 * flip hold, which covers the title's gaps between kicks in a frame, and
 * take the timer beyond it, so a menu or an idle frame does not hold a core.
 *
 * The polls themselves cost a third of a core on the Deck (Wine's 50 us nap
 * is ~110 us) and a quarter on the Mac, so RECOMP_DEBUG=kick_event=1 has
 * the loop sleep between ticks until the guest says it has work
 * (nv2a_kick_wake.h): the KickOff's lowered spin pokes it, it watches PUT
 * for a moment after each ack (and polls as above when the store does not
 * come, until PUT moves, at most 16 ms), and a vblank or the tick ends any
 * sleep.
 * The tick is 1 ms on POSIX and under Wine, and one clock interval later
 * at most on native Windows (the waker's high-resolution timer, 0.5-1 ms).
 * Three kicks in a row found by the tick rather than a poke (a KickOff
 * spin that is not lowered, or one whose poke came too late) turn the sleep
 * off and the loop polls as above.
 * Off by default (see kick_wake_init).
 *
 * With RECOMP_FLIP_LOG an observer thread watches the bit, so the [PB-PERF]
 * line can say how many kicks a frame made and how long they waited. It
 * naps cold: on native Windows it may see a kick up to a clock interval
 * (0.5 ms) late, and kickwait under-reads by that much.
 */
#define NV2A_KICK_REG  0x100410u
#define NV2A_KICK_BIT  0x00010000u
static HANDLE g_nv2a_kick_thread;
static int g_kick_fast;                      /* RECOMP_FAST_KICK */
static uint64_t g_kick_seen_ns;              /* first seen set, 0 = not set */
static uint32_t g_kick_count;
/* DMA_PUT the walker has executed up to. Written by the walker only; a
 * guest pass reads it to decide whether to poke. */
static volatile uint32_t g_scanned_put;
static uint64_t g_kick_wait_ns;

uint64_t nv2a_pb_now_ns(void);

#define KICK_NAP_SPIN_BUDGET_NS 2000000ull

/* RECOMP_DEBUG=kick_nap=spindelay[:US]: the naps spin for US
 * (default 500) after the walker's last work -- a walk, or a kick it acked
 * -- and sleep beyond. A flip hold is not work, so a held wait sleeps. 0
 * when the mode is not on. */
static uint64_t g_kick_spin_ns;
/* The tick walked a new segment: the ack loop's next pass dates its last
 * work from there. Ack thread only. */
static int g_kick_walked;

/* The event wait (nv2a_kick_wake.h). After an ack the guest stores PUT a
 * few instructions on, or after its wake from a sleeping spin (tens of us
 * under Wine): the watch spins this long for it before the walker sleeps. */
#define KICK_WATCH_NS 100000ull
static int g_kick_event;                     /* RECOMP_DEBUG=kick_event */
static XboxKickWake g_kick_wake;

void xbox_Nv2aKickPoke(void)
{
    if (g_kick_wake.waker)
        xbox_KickWakePoke(&g_kick_wake);
}

int xbox_Nv2aKickEventOn(void)
{
    return g_kick_event && !__atomic_load_n(&g_kick_wake.off, __ATOMIC_RELAXED);
}

void xbox_Nv2aKickNudge(void)
{
    if (g_kick_wake.waker)
        xbox_KickWakeNudge(&g_kick_wake);
}

static void kick_wake_init(void *regs)
{
    const char *e = recomp_env(RENV_KICK_EVENT);

    /* Off unless asked for (design.md in openspec pb-event-kick): it waits
     * on spin-wait coverage of the KickOff waits, a title that gains from it, and a
     * soak run with no flip-hold slip. */
    g_kick_event = g_kick_fast && e && *e == '1';
    if (!g_kick_event)
        return;
    g_kick_wake.armed = &g_xbox_kick_armed;
    g_kick_wake.kick = (volatile uint32_t *)((char *)regs + NV2A_KICK_REG);
    g_kick_wake.kick_bit = NV2A_KICK_BIT;
    g_kick_wake.put = (volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
    g_kick_wake.done_put = &g_scanned_put;
    /* The count the ack loop hands to the nudged sleep: in the deterministic
     * mode that is the virtual clock's (nv2a_pb_exec_flip_vblanks), and the
     * host's count would never match it. */
    g_kick_wake.vblank_count = xbox_GuestTimeVirtual()
                             ? nv2a_pb_exec_flip_vblanks : xbox_VblankCount;
    g_kick_wake.waker = xbox_HostWakerCreate();
    if (!g_kick_wake.waker)
        g_kick_event = 0;
}

static void run_ahead_report(void);

/* The walker's CPU since the last window, and how its waits went. Printed
 * in poll mode too, so the two modes compare on one line. */
void xbox_Nv2aKickReport(double window_s)
{
    static uint64_t last_cpu;
    XboxKickWake *k = &g_kick_wake;
    uint64_t cpu = xbox_ThreadCpuNs();
    double pct = last_cpu && window_s > 0
               ? (double)(cpu - last_cpu) / 1e9 / window_s * 100.0 : 0;
    long hits;

    last_cpu = cpu;
    run_ahead_report();
    if (!g_kick_fast)
        return;
    if (!g_kick_event || k->off) {
        fprintf(stderr, "[PACING]   kick wait: %s; walker cpu %.0f%%\n",
                !g_kick_event ? "poll" : "poll (event wait off: the KickOff"
                " spin does not poke)", pct);
        return;
    }
    hits = __atomic_exchange_n(&k->watch_hits, 0, __ATOMIC_RELAXED);
    fprintf(stderr, "[PACING]   kick wait: event; sleeps %ld poked %ld early %ld"
            " timeouts %ld held %ld (pokes %ld nudges %ld) misses %ld; put watch hits %ld"
            " (avg %.1f us) misses %ld; walker cpu %.0f%%\n",
            __atomic_exchange_n(&k->sleeps, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&k->poked, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&k->early, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&k->timeouts, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&k->held_sleeps, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&k->pokes, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&k->nudges, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&k->misses, 0, __ATOMIC_RELAXED),
            hits, hits ? (double)__atomic_exchange_n(&k->watch_ns, 0,
                                                     __ATOMIC_RELAXED)
                         / (double)hits / 1000.0 : 0.0,
            __atomic_exchange_n(&k->watch_misses, 0, __ATOMIC_RELAXED), pct);
}

/* host_time.h says how each host takes a nap this short; `hot` is the
 * caller's "activity within the spin budget". */
static void kick_nap_us(unsigned us, int hot)
{
    xbox_HostNapNs((uint64_t)us * 1000u, hot);
}

/* The bit was seen clear by whoever cleared it: account the wait. */
static void kick_cleared(uint64_t now)
{
    uint64_t seen = __atomic_exchange_n(&g_kick_seen_ns, 0, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&g_kick_count, 1, __ATOMIC_RELAXED);
    if (seen && now > seen)
        __atomic_fetch_add(&g_kick_wait_ns, now - seen, __ATOMIC_RELAXED);
    /* The title's KickOff spin is a lowered spin-wait site (spin_waits.json):
     * under present.pacing=sleep it is asleep, and behind a flip hold it
     * waits up to a vblank. Wake it now rather than at its 1 ms timeout. */
    xbox_SpinWake();
}

/*
 * RECOMP_DEBUG=run_ahead (on, depth 64, unless =0, a game default of 0
 * or the deterministic mode): the walker no longer holds the
 * title to the segment it is executing.
 *
 * The flush ack above is what serialises the frame: the title waits at each
 * KickOff until the walker has finished the segment before it, so a frame
 * costs the title's time plus the walker's. On the console the GPU acks the
 * flush at once (xemu pfb.c and Cxbx-Reloaded EmuNV2A_PFB.cpp read
 * NV_PFB_WBC as 0) and the two overlap; what bounds the CPU is D3D's own
 * MakeSpace and BlockOnTime, reading GET and the fence.
 *
 * So, with the key on:
 *   - every ~4 KB of a walk (nv2a_pb_scan's checkpoint, at a top-level
 *     method header) GET says how far it has got, so the title's ring and
 *     fence waits see the walk's progress rather than its end;
 *   - at the same checkpoint the flush is acked when the title is waiting
 *     to submit another segment and fewer than N (run_ahead=N, default 64)
 *     are already submitted past this walk (nv2a_run_ahead_may_ack), so the
 *     title fills them while the walker draws this one, and never past a
 *     held flip;
 *   - BlockOnTime, finding the walker more than 8 KB behind its fence,
 *     sleeps on an event its NOP-with-notify sets through the PGRAPH
 *     interrupt: xbox_Nv2aGrNotify raises it (nv2a_gr_notify.h) and the
 *     walk stalls, as PFIFO does, until the handler has run or for at most
 *     GR_NOTIFY_STALL_NS; one that finds another still pending is queued
 *     behind it, and the ack thread watches a pending one to its end.
 * Off, nothing here runs and the walk acks only when caught up.
 *
 * The lockstep was the default before run-ahead. In BLiNX 1's stage 1-3 on
 * the Deck it cost the title 24 ms of every 36-38 ms frame in the KickOff
 * spin while the walker sat idle 6-8 ms of it; at depth 64 the spin is
 * 3 ms and the stage holds 30 fps on the walker alone.
 */
static int g_run_ahead;                       /* RECOMP_DEBUG=run_ahead */
static uint32_t g_gr_notify_mask = NV2A_GR_NOTIFY_DEFAULT_MASK;
/* Segments the title may submit past the walk in progress (run_ahead=N),
 * and the acks this walk has given so far. The walker's alone. */
static uint32_t g_run_ahead_depth = 1, g_walk_acks;
/* The notify raised and not yet serviced, and those queued behind it
 * (nv2a_gr_notify.h). */
static Nv2aGrState g_gr;
/* Trace counters: the walker's thread adds, the report reads and resets. */
static struct {
    long checkpoints, early_acks, notifies, serviced, timeouts, relatched,
         late, deferred;
    uint64_t stall_ns, held_words;
} g_ra;
#define RA_ADD(f, n) __atomic_fetch_add(&g_ra.f, (n), __ATOMIC_RELAXED)
#define RA_TAKE(f) __atomic_exchange_n(&g_ra.f, 0, __ATOMIC_RELAXED)

/* A stalled walk waits this long for the handler, then goes on with the
 * notify still pending: the timer thread keeps delivering it and the ack
 * thread keeps watching for its end. Long enough for a DPC behind the
 * one-CPU gate, short of a hang. */
#define GR_NOTIFY_STALL_NS 50000000ull
/* How long the ack thread's pass watches a handler that has started
 * (PGRAPH_FIFO no longer the raise's value) for its exit. */
#define GR_WATCH_NS 200000ull

int xbox_Nv2aRunAheadOn(void) { return g_run_ahead; }

/* InsertCallback's methods delivered (RECOMP_DEBUG=gr_callbacks or the
 * game's default); the ack thread's watch and the report run for them with
 * the run-ahead off. */
static int g_gr_callbacks;

/* The executor's clear-value methods, kept where PGRAPH keeps them: D3D's
 * InsertCallback passes the callback and its context through them and the
 * handler of software method 6/7 reads them back (nv2a_gr_notify.h). */
void xbox_Nv2aGrMirrorClear(int zstencil, uint32_t value)
{
    if (g_nv2a_memory)
        nv2a_gr_mirror_clear(&g_gr, g_nv2a_memory, zstencil, value);
}

int xbox_Nv2aGrPending(void)
{
    return nv2a_gr_pending(&g_gr);
}

/* Take a serviced notify down: 1 when this call did. The timer thread's,
 * by the plain level. */
int xbox_Nv2aGrServicedPoll(void)
{
    if (!g_nv2a_memory || !nv2a_gr_poll(&g_gr, g_nv2a_memory, 0))
        return 0;
    RA_ADD(serviced, 1);
    return 1;
}

/* The walker's thread's (the ack thread's), by the edge. */
static int gr_poll_watch(void)
{
    if (!g_nv2a_memory || !nv2a_gr_poll(&g_gr, g_nv2a_memory, 1))
        return 0;
    RA_ADD(serviced, 1);
    return 1;
}

/* Whether the ISR would take a delivery now (kernel_gr_tick): raised, not
 * being taken down by another thread, and the enable on. */
int xbox_Nv2aGrDeliverable(void)
{
    return g_nv2a_memory
        && __atomic_load_n(&g_gr.pending, __ATOMIC_ACQUIRE) == 1
        && nv2a_gr_notify_deliverable(g_nv2a_memory);
}

/* The handler writes back the status it read, which plain RAM keeps: a DPC
 * pass that read it before the clear sets it again after, and its DPC
 * calls it again. Watch a moment and take it down; the ack table does it
 * later otherwise. */
static void gr_relatch_watch(void)
{
    volatile uint32_t *intr =
        (volatile uint32_t *)((char *)g_nv2a_memory + NV2A_GR_PGRAPH_INTR);
    uint64_t t0 = nv2a_pb_now_ns();

    while (!xbox_Nv2aGrPending() && nv2a_pb_now_ns() - t0 < GR_WATCH_NS) {
        if (*intr & NV2A_GR_PGRAPH_INTR_ERROR) {
            nv2a_gr_notify_clear(g_nv2a_memory);
            RA_ADD(relatched, 1);
        }
    }
}

/* Raise the next queued notify once the line is free. The walker's thread:
 * between walks or at a stalled walk's NOP, so what it has drawn is
 * settled first, as for a notify raised in line. */
static int gr_raise_due(void)
{
    extern void xbox_Nv2aGrRequest(void);
    extern void nv2a_pb_exec_checkpoint(void);

    if (!nv2a_gr_due(&g_gr))
        return 0;
    nv2a_pb_exec_checkpoint();
    xbox_Nv2aPgraphFenceTick();
    nv2a_gr_raise_next(&g_gr, g_nv2a_memory);
    RA_ADD(notifies, 1);
    xbox_Nv2aGrRequest();
    return 1;
}

/* Every pass of the ack thread, walking or not. The walk gives up on a
 * handler after GR_NOTIFY_STALL_NS; a DPC that runs after that (the timer
 * thread behind the gate) loops on the latched bits until a clear lands
 * between its write-back and its re-read, and the thread running it cannot
 * poll. This thread never runs guest code, so it is the one that always
 * can: once the handler has started, watch for its exit a moment, and on
 * every later pass until it is seen (with nothing watching after the walk
 * gave up, a late DPC looped for good). */
static void gr_ack_tick(void)
{
    /* Also with the run-ahead off when callbacks are delivered: one is
     * raised at any pacing, and its handler is watched the same way. */
    if (!g_nv2a_memory || (!g_run_ahead && !g_gr_callbacks))
        return;
    if (xbox_Nv2aGrPending()) {
        uint64_t t0 = nv2a_pb_now_ns();
        do {
            if (gr_poll_watch()) {
                RA_ADD(late, 1);
                gr_relatch_watch();
                break;
            }
        } while (NV2A_GR_REG(g_nv2a_memory, NV2A_GR_PGRAPH_FIFO)
                     != NV2A_GR_FIFO_RAISED
                 && nv2a_pb_now_ns() - t0 < GR_WATCH_NS);
    } else if (NV2A_GR_REG(g_nv2a_memory, NV2A_GR_PGRAPH_INTR)
               & NV2A_GR_PGRAPH_INTR_ERROR) {
        /* Serviced, and a pass's write-back put the bits up again: its DPC
         * goes round once more, and a clear that lands before that pass's
         * write-back is undone by it. Only this runtime's notify raises
         * ERROR, so a watch spanning many passes ends it here rather than
         * by the ack table's once-a-pass clear landing in the window. */
        gr_relatch_watch();
    }
    gr_raise_due();
}

static void run_ahead_checkpoint(uint32_t va)
{
    volatile uint32_t *regs = (volatile uint32_t *)g_nv2a_memory;
    volatile uint32_t *kr = (volatile uint32_t *)((char *)regs + NV2A_KICK_REG);
    extern int nv2a_pb_exec_checkpoint_try(int notify_due);
    extern void nv2a_pb_exec_checkpoint(void);
    extern uint32_t nv2a_pb_exec_report_owed_va(void);
    extern int nv2a_pb_exec_flip_held(void);

    RA_ADD(checkpoints, 1);
    /* The walk's reports first, as at its end: the title may read them
     * once GET passes them. One still on the GPU under occ_ckpt_defer
     * (nv2a_ckpt_defers): GET goes up to the oldest owed report and no
     * further, and the ack waits for a later checkpoint, the notify raise,
     * a semaphore release, the walk end or the flip to settle it. GET
     * keeps moving so the title's MakeSpace never waits on a walk that has
     * long passed its space (the KickOff lockstep run-ahead removed); the
     * held words say what the hold costs. */
    if (!nv2a_pb_exec_checkpoint_try(nv2a_gr_due(&g_gr))) {
        volatile uint32_t *get =
            (volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET);
        uint32_t owed = nv2a_pb_exec_report_owed_va() & 0x0FFFFFFFu;
        uint32_t at = va & 0x0FFFFFFFu;
        uint32_t held = nv2a_ckpt_held_get(owed, at, *get);

        RA_ADD(deferred, 1);
        if (held) {
            __atomic_thread_fence(__ATOMIC_RELEASE);
            *get = held;
        }
        if (owed && owed <= at)
            RA_ADD(held_words, (at - owed) / 4u);
        xbox_Nv2aPgraphFenceTick();
        (void)gr_poll_watch();
        /* A notify that came due meanwhile: settle as the stock checkpoint
         * does and go on in its order, GET first, then the raise. */
        if (!nv2a_gr_due(&g_gr))
            return;
        nv2a_pb_exec_checkpoint();
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET) = va & 0x0FFFFFFFu;
    xbox_Nv2aPgraphFenceTick();
    (void)gr_poll_watch();
    gr_raise_due();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (nv2a_run_ahead_may_ack((*kr & NV2A_KICK_BIT) != 0,
                               nv2a_pb_exec_flip_held(), g_walk_acks,
                               g_run_ahead_depth)) {
        g_walk_acks++;
        InterlockedAnd((volatile LONG *)kr, (LONG)~NV2A_KICK_BIT);
        kick_cleared(nv2a_pb_now_ns());
        RA_ADD(early_acks, 1);
    }
}

/* Wait for the notify pending (and any queued before this one) to be
 * serviced, up to GR_NOTIFY_STALL_NS from now: 1 when the line is free. */
static int gr_wait_free(void)
{
    uint64_t t0 = nv2a_pb_now_ns();

    for (;;) {
        if (!xbox_Nv2aGrPending() || gr_poll_watch()) {
            if (!gr_raise_due())
                return 1;
        }
        if (nv2a_pb_now_ns() - t0 >= GR_NOTIFY_STALL_NS)
            return 0;
        kick_nap_us(20, 1);
    }
}

int xbox_Nv2aGrNotify(uint32_t subch, uint32_t param)
{
    extern void xbox_Nv2aGrRequest(void);
    extern void nv2a_pb_exec_checkpoint(void);
    extern void nv2a_pb_exec_sema_settle(void);
    uint64_t t0;
    int r;

    if (!g_nv2a_memory || !nv2a_gr_notify_wanted(param, g_gr_notify_mask))
        return 0;
    /* BlockOnTime's event (5) matters only to a walker running ahead; a
     * callback (6, 7) is the title's to wait on at either pacing. */
    if (!g_run_ahead && !nv2a_gr_notify_is_callback(param))
        return 0;
    t0 = nv2a_pb_now_ns();
    /* Releases queued behind a report (occ_sema_defer) reach memory before
     * the walk waits on the title's handler below. */
    nv2a_pb_exec_sema_settle();
    /* One trap at a time, as on the console: PFIFO stops at the first. A
     * walk that gave up on the last one waits for it here first, and past
     * that queues this one behind it: each far-path BlockOnTime waits on
     * its own notify, so one dropped is a title asleep for good. */
    if (!gr_wait_free())
        RA_ADD(timeouts, 1);
    /* The title wakes into a fence spin: the reports and the fence mirror
     * the walk owes it, before it can run. */
    nv2a_pb_exec_checkpoint();
    xbox_Nv2aPgraphFenceTick();
    r = nv2a_gr_post(&g_gr, g_nv2a_memory, subch, param);
    if (r != NV2A_GR_RAISED) {
        /* Its own count each: a drop is a waiter that never wakes, so
         * the queued lines must not use up its lines. */
        static volatile LONG said_queued, said_dropped;
        if (r == NV2A_GR_QUEUED
            ? InterlockedIncrement(&said_queued) <= 4
            : InterlockedIncrement(&said_dropped) <= 4)
            fprintf(stderr, "  [NV2A] notify 0x%08X: %s\n", param,
                    r == NV2A_GR_QUEUED
                    ? "queued behind one not yet serviced; raised after it"
                    : "dropped, the queue behind an unserviced one is full");
        RA_ADD(stall_ns, nv2a_pb_now_ns() - t0);
        return 1;
    }
    RA_ADD(notifies, 1);
    xbox_Nv2aGrRequest();
    {
        /* Its own bound, not what the wait above used up. */
        uint64_t t1 = nv2a_pb_now_ns();
        while (!gr_poll_watch() && xbox_Nv2aGrPending()) {
            if (nv2a_pb_now_ns() - t1 >= GR_NOTIFY_STALL_NS) {
                static int said;
                RA_ADD(timeouts, 1);
                if (said++ < 4)
                    fprintf(stderr, "  [NV2A] notify 0x%08X: no handler in"
                            " %llu ms; the walk goes on, the timer keeps"
                            " raising it and the ack thread watches for"
                            " it\n", param, GR_NOTIFY_STALL_NS / 1000000ull);
                break;
            }
            kick_nap_us(20, 1);
        }
    }
    RA_ADD(stall_ns, nv2a_pb_now_ns() - t0);
    gr_relatch_watch();
    return 1;
}

static void run_ahead_init(void)
{
    const char *e = recomp_env(RENV_RUN_AHEAD);
    uint32_t depth;

    /* On by default, off in the deterministic mode unless asked;
     * =0 off, =N up to N segments past the walk (nv2a_run_ahead_depth). The
     * deterministic key, not xbox_GuestDetOn: the mode is decided at the
     * first guest join, after this. */
    depth = nv2a_run_ahead_depth(e, recomp_env_on(RENV_DETERMINISTIC));
    g_run_ahead = depth != 0;
    /* InsertCallback's methods, delivered whatever the pacing once a game
     * or an A/B asks (RECOMP_DEBUG=gr_callbacks; off by default,
     * nv2a_gr_callbacks_on). */
    g_gr_callbacks = nv2a_gr_callbacks_on(recomp_env(RENV_GR_CALLBACKS));
    if (g_gr_callbacks) {
        g_gr_notify_mask |= NV2A_GR_NOTIFY_CALLBACK_MASK;
        fprintf(stderr, "  [NV2A] gr_callbacks: D3D's InsertCallback methods"
                " (6, 7) delivered as the PGRAPH notify%s\n",
                g_run_ahead ? "" : " with the run-ahead off");
    }
    if (!g_run_ahead) {
        if (e && *e)
            fprintf(stderr, "  [NV2A] run ahead: off (run_ahead=%s, RECOMP_DEBUG or the game default);"
                    " the walk acks the KickOff flush only when caught up\n", e);
        return;
    }
    g_run_ahead_depth = depth;
    {
        extern void nv2a_pb_scan_set_checkpoint(void (*fn)(uint32_t));
        nv2a_pb_scan_set_checkpoint(run_ahead_checkpoint);
    }
    fprintf(stderr, "  [NV2A] run ahead: GET at ~4 KB checkpoints, flush acked"
            " with up to %u segment(s) outstanding, notify methods 0x%08X\n",
            g_run_ahead_depth, g_gr_notify_mask);
}

static void run_ahead_report(void)
{
    extern void xbox_Nv2aGrDeliveryStats(long *delivered, long *claimed);
    long delivered, claimed;

    if (!g_run_ahead && !g_gr_callbacks)
        return;
    xbox_Nv2aGrDeliveryStats(&delivered, &claimed);
    fprintf(stderr, "[PACING]   run ahead: checkpoints %ld early_acks %ld"
            " notifies %ld delivered %ld claimed %ld serviced %ld (late %ld)"
            " timeouts %ld queued %ld dropped %ld relatched %ld stall_ms %.1f"
            " pending %d deferred %ld held_kwords %.1f\n",
            RA_TAKE(checkpoints), RA_TAKE(early_acks), RA_TAKE(notifies),
            delivered, claimed, RA_TAKE(serviced), RA_TAKE(late),
            RA_TAKE(timeouts),
            __atomic_exchange_n(&g_gr.queued, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&g_gr.dropped, 0, __ATOMIC_RELAXED),
            RA_TAKE(relatched), RA_TAKE(stall_ns) / 1e6,
            xbox_Nv2aGrPending(), RA_TAKE(deferred),
            RA_TAKE(held_words) / 1e3);
}

uint32_t xbox_Nv2aKickStats(uint64_t *wait_ns)
{
    if (wait_ns)
        *wait_ns = __atomic_exchange_n(&g_kick_wait_ns, 0, __ATOMIC_RELAXED);
    return __atomic_exchange_n(&g_kick_count, 0, __ATOMIC_RELAXED);
}

static DWORD WINAPI nv2a_kick_thread(LPVOID param)
{
    volatile uint32_t *r = (volatile uint32_t *)((char *)param + NV2A_KICK_REG);
    uint64_t last_kick = 0;
    xbox_log_thread_role("nv2a-kick", 0);
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        uint64_t now = nv2a_pb_now_ns();
        if (*r & NV2A_KICK_BIT) {
            uint64_t zero = 0;
            __atomic_compare_exchange_n(&g_kick_seen_ns, &zero, now, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            last_kick = now;
        }
        /* Fine-grained while the title is kicking, 1 ms when it is not.
         * Never a spin: this observer runs for the flip log only, and an A/B
         * nap mode is meant for the walker. */
        xbox_HostNapColdNs((now - last_kick < 200000000ull ? 50u : 1000u)
                           * 1000ull);
    }
    return 0;
}

static int nap_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* The p50 of 32 naps of 50 us on the calling thread, in us. */
static unsigned kick_nap_p50_us(int hot)
{
    uint64_t t[32];
    int i;

    for (i = 0; i < 32; i++) {
        uint64_t t0 = xbox_HostNowNs();
        xbox_HostNapNs(50000u, hot);
        t[i] = xbox_HostNowNs() - t0;
    }
    qsort(t, 32, sizeof t[0], nap_cmp);
    return (unsigned)(t[16] / 1000u);
}

/* Before the ack thread exists, so no thread naps on an unresolved mode:
 * the fast-kick switch, the nap mode, and the startup line with what each
 * nap the mode uses measures here (a native Windows log has to show whether
 * 50 us is 50 us or a clock interval). */
static void kick_nap_init(void)
{
    const char *e = recomp_env(RENV_FAST_KICK);
    const char *n = recomp_env(RENV_KICK_NAP);
    XboxNapMode asked = XBOX_NAP_AUTO;
    unsigned spin_us;
    int ok;
    char nap[160];

    g_kick_fast = !(e && *e == '0');
    ok = xbox_HostNapModeParse(n, &asked, &spin_us);
    if (ok < 0)
        fprintf(stderr, "  NV2A KickOff flush: kick_nap=%s: the spin is"
                " 1-1000000 us; using %u us\n", n, spin_us);
    else if (!ok) {
        asked = XBOX_NAP_AUTO;
        if (n && *n)
            fprintf(stderr, "  NV2A KickOff flush: kick_nap=%s unknown"
                    " (hybrid | timer | delay | spin | yield | spindelay[:US]);"
                    " the host default\n", n);
    }
    if (asked == XBOX_NAP_SPINDELAY)
        g_kick_spin_ns = (uint64_t)spin_us * 1000u;
    xbox_HostNapModeSet(asked);

    if (xbox_HostNapMode() == XBOX_NAP_HYBRID) {
        unsigned spin = kick_nap_p50_us(1), cold = kick_nap_p50_us(0);
#ifdef _WIN32
        const char *cname = xbox_HostNapHasTimer() ? "timer" : "delay";
#else
        const char *cname = "nanosleep";
#endif
        snprintf(nap, sizeof nap, "nap hybrid (%s%s within %u ms of activity,"
                 " then %s): spin p50 %u us, %s p50 %u us",
                 xbox_HostNapHasTimer() ? "" : "no high-resolution timer: ",
                 "spin", (unsigned)(KICK_NAP_SPIN_BUDGET_NS / 1000000u),
                 cname, spin, cname, cold);
    } else {
        unsigned p50 = kick_nap_p50_us(0);
        const char *name;
        char sd[64];
        switch (xbox_HostNapMode()) {
        case XBOX_NAP_SPIN:
            name = "spin";
            break;
        case XBOX_NAP_YIELD:
            name = "yield";
            break;
        case XBOX_NAP_SPINDELAY:
            /* p50 below is the cold nap, the delay. */
            snprintf(sd, sizeof sd, "spindelay (spin %u us after work, then"
                     " delay)", (unsigned)(g_kick_spin_ns / 1000u));
            name = sd;
            break;
#ifdef _WIN32
        case XBOX_NAP_TIMER:
            name = "timer";
            break;
        default:
            name = !xbox_HostNapHasTimer() && asked == XBOX_NAP_TIMER
                 ? "delay (no high-resolution timer)"
                 : asked == XBOX_NAP_DELAY ? "delay"
                 : xbox_HostUnderWine() ? "delay (wine)" : "delay";
            break;
#else
        default:
            name = "nanosleep";
            break;
#endif
        }
        snprintf(nap, sizeof nap, "nap %s: 50 us -> p50 %u us", name, p50);
    }
    fprintf(stderr, "  NV2A KickOff flush: %s; %s\n", g_kick_fast
            ? "ack loop polls at ~50 us while kicking (RECOMP_DEBUG=fast_kick=0: Sleep(1))"
            : "ack loop ticks at Sleep(1) (RECOMP_DEBUG=fast_kick=0)", nap);
}

/* After kick_nap_init (fast_kick decides) and before the ack thread. */
static void kick_wake_report_start(void)
{
    if (g_kick_fast)
        fprintf(stderr, "  NV2A KickOff flush: %s\n", g_kick_event
                ? "between polls the ack loop sleeps until the guest's KickOff"
                  " pokes it (RECOMP_DEBUG=kick_event=1; put watch 100 us,"
                  " 1 ms tick)"
                : "the ~50 us poll (RECOMP_DEBUG=kick_event=1: sleep until"
                  " the guest pokes)");
}

static void xbox_Nv2aKickStart(void *regs)
{
    if (recomp_env(RENV_FLIP_LOG))
        g_nv2a_kick_thread = CreateThread(NULL, 0, nv2a_kick_thread, regs, 0, NULL);
}

/* The vblank's two status bits, which the vblank-ack thread owns. */
#define NV2A_ACK_PMC_INTR_0         0x000100u
#define NV2A_ACK_PMC_INTR_PCRTC     (1u << 24)
#define NV2A_ACK_PCRTC_INTR_0       0x600100u
#define NV2A_ACK_PCRTC_INTR_VBLANK  (1u << 0)

/* The ring granted no pass for a while: the backend may show the overlay
 * (a netplay "waiting for your partner" note) over the last frame. */
int nv2a_pb_pipe_busy(void);

static void nv2a_ack_idle(void)
{
    const struct nv2a_pb_backend *b = nv2a_pb_get_backend();
    /* det_pipe: the backend is the pipe thread's until the next drain. */
    if (nv2a_pb_pipe_busy())
        return;
    if (b && b->on_idle)
        b->on_idle();
}

static DWORD WINAPI nv2a_ack_thread(LPVOID param)
{
    xbox_log_thread_role("nv2a-ack", 0);
    volatile uint32_t *regs = (volatile uint32_t *)param;
    /* The deterministic mode (xbox_GuestDetOn): a pass only when the guest
     * ring grants one, which it does when every guest thread is idle, so
     * what the title reads back (GET, the kick ack, the busy bits) changes
     * at the same point of its progress on every run. worked tells the
     * ring whether the pass changed anything the title could be waiting
     * on; when it did not, the ring steps the clock instead. */
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        /* Per pass: the mode is decided at the first guest join, after
         * this thread starts (xbox_GuestDetArm). Undecided first, then the
         * mode: the other order let a join between the two reads run a
         * stock pass with the mode on, outside any grant. */
        int det, det_worked = 0;
        if (xbox_GuestDetUndecided()) {
            /* The deterministic key is set and the first guest join has
             * not come: no pass, which the join could find half done. */
            Sleep(1);
            continue;
        }
        det = xbox_GuestDetOn();        /* decided now: final for the run */
        if (det) {
            extern void nv2a_pb_pipe_drain(void);
            xbox_GuestDetDeviceWaitIdle(XBOX_DET_DEV_NV2A, nv2a_ack_idle);
            /* det_pipe: the last segment's render half done (its
             * write-backs land now, every guest thread parked) before
             * anything here reads the executor or calls the backend. */
            nv2a_pb_pipe_drain();
        }
        /* A flip held for its vblank (nv2a_flip_hold.h): this pass walks
         * nothing and acknowledges no KickOff, which is how the title feels
         * the console's FLIP_STALL. Nothing is held while it waits; the
         * release depends only on the vblank count and the clock. */
        extern int nv2a_pb_exec_flip_poll(void);
        int flip_held = nv2a_pb_exec_flip_poll();
        if (det)
            xbox_GuestDetProfileFlipHeld(flip_held);
        gr_ack_tick();                  /* run_ahead's notify, before its mask */
        for (size_t i = 0; i < sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_ACK[i].offset);
            uint32_t mask = NV2A_ACK[i].busy_mask;
            if (NV2A_ACK[i].offset == NV2A_KICK_REG
                    && ((g_kick_fast && !det) || flip_held))
                continue;               /* kick_ack, below; or held */
            /* Once the vblank is delivered its two bits belong to the
             * vblank-ack thread (kernel_bridge.c), which clears them on the
             * DPC's ack. Cleared here too, a pass that landed between the
             * vblank and the DPC's read of PMC_INTR_0 took the vblank away
             * from the DPC: no ack, no count, and the title's present at
             * vblank slipped a frame. */
            /* A notify in flight (run_ahead) owns its two bits until its
             * handler has run. */
            if (xbox_Nv2aGrPending()) {
                if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
                    mask &= ~NV2A_GR_PMC_INTR_PGRAPH;
                else if (NV2A_ACK[i].offset == NV2A_GR_PGRAPH_INTR)
                    mask &= ~NV2A_GR_PGRAPH_INTR_ERROR;
            }
            if (xbox_VblankAckHeld()) {
                if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
                    mask &= ~NV2A_ACK_PMC_INTR_PCRTC;
                else if (NV2A_ACK[i].offset == NV2A_ACK_PCRTC_INTR_0)
                    mask &= ~NV2A_ACK_PCRTC_INTR_VBLANK;
            }
            /* Interlocked: the vblank-ack thread and the guest change other
             * bits of the same word meanwhile. */
            if (*r & mask) {
                InterlockedAnd((volatile LONG *)r, (LONG)~mask);
                det_worked = 1;
                if (NV2A_ACK[i].offset == NV2A_KICK_REG)
                    kick_cleared(nv2a_pb_now_ns());
            }
        }
        for (size_t i = 0; i < sizeof(NV2A_IDLE) / sizeof(NV2A_IDLE[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_IDLE[i].offset);
            if ((*r & NV2A_IDLE[i].idle_mask) != NV2A_IDLE[i].idle_mask) {
                *r |= NV2A_IDLE[i].idle_mask;
            }
        }
        /* DMA_GET used to be set to DMA_PUT here, at the top of the tick,
         * before the scan below had executed anything.
         *
         * GET is what tells the title how far the GPU has consumed, and D3D
         * waits on it before reusing the ring. Reporting "all consumed"
         * while the commands were still unread gave the title permission to
         * overwrite them, and it took it: the executor then read whatever
         * part of the segment had survived, so each pass drew a different
         * subset of the frame. It looks like unstable geometry and is a
         * lost-command race.
         *
         * The advance now happens after the scan, further down, which is
         * also the only ordering that gives the title real back-pressure. */
        fence_mirrors_tick();
        dsp_ack_tick();
        poke_tick();
        counter_mirrors_tick();
        frame_counters_tick();
        framebuffer_probe_tick();
        {
            extern void nv2a_pb_poll(void);
            nv2a_pb_poll();                /* deferred GPU reports */
        }

        /* Which framebuffer the display would be scanning out.
         *
         * PCRTC_START holds the address the CRTC reads pixels from, so
         * whatever the title last set there is the frame it believes is on
         * screen. Nothing here scans out, so this is the one place that says
         * whether the guest is producing an image at all -- and where it is.
         * Gated, because it is a bring-up question, not a runtime one. */
        /* Not gated on the trace flag: nv2a_pb_scan is what drives the
         * executor, and it already returns unless RECOMP_PB_SCAN or
         * RECOMP_PB_EXEC asked for it. Gating the call as well meant
         * RECOMP_PB_EXEC on its own did nothing at all, and the executor
         * only ran when someone happened to also be tracing. */
        {
            /* Is the title submitting GPU work at all? PUT is where the
             * title's pushbuffer writer has got to; if it never moves, nothing
             * is being drawn and the missing piece is upstream of the GPU. */
            static DWORD  last_put_ms;
            DWORD now_ms = GetTickCount();
            /* Read before PUT: the last read that saw the old PUT bounds
             * the kick's vblank from below (nv2a_pb_exec_put_read). */
            uint32_t idle_vbl = nv2a_pb_exec_flip_vblanks();
            uint32_t put;
            __atomic_thread_fence(__ATOMIC_ACQUIRE);   /* the count first */
            put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
            /* The title wrote its commands before PUT: acquire, so the walk
             * reads them and not older data (arm64 reorders loads). */
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            nv2a_pb_exec_put_read(idle_vbl, put);
            if (!flip_held
                    && (put != g_scanned_put
                        || (!det && (now_ms - last_put_ms) > 2000))) {
                if (put != g_scanned_put) {
                    det_worked = 1;
                    g_kick_walked = 1;
                }
                /* Survey the segment the title just submitted, once. */
                {
                    extern void nv2a_pb_scan(uint32_t, uint32_t);
                    extern void nv2a_pb_scan_report(void);
                    extern void nv2a_pb_exec_report_dump(void);
                    static DWORD last_report;

                    /* DMA_PUT holds a PHYSICAL address -- Xbox D3D writes
                     * `VA & 0x0FFFFFFF` and reads the GPU's position back as
                     * `GET | 0x80000000`. nv2a_pb_scan reads guest VAs, so
                     * handing it the raw register value pointed it at low
                     * memory: for the Xbox Dashboard, whose pushbuffer is at
                     * 0x80001000, PUT reads 0x1000 and the survey walked the
                     * fake TIB. It reported a plausible-looking inventory of
                     * nothing, which is worse than reporting none -- the
                     * conclusion drawn was "the title submits no methods"
                     * while it was submitting them the whole time.
                     *
                     * The contiguous window IS the physical-address view, so
                     * OR-ing its base is the documented round trip, not a
                     * guess. */
                    /* The pushbuffer is a ring, so PUT coming back below
                     * where it was is a wrap, not a rewind. The walk follows
                     * the title's own jump back to the start (nv2a_pb_scan
                     * goes from GET to PUT through jumps), so one call covers
                     * a wrap too.
                     *
                     * It used to scan to the highest PUT seen and then from
                     * the lowest, guessing the ring's bounds. Each lap ends
                     * at a different place, so that dropped the tail of a
                     * lap that ended past the guess, and ran old words from
                     * an earlier lap when it ended short of it. In one
                     * title those old words wrote -9999 into c26, which the title
                     * never leaves there; whether it happened went with
                     * timing. */
                    if (g_scanned_put && put != g_scanned_put) {
                        extern void nv2a_pb_scan_det(uint32_t, uint32_t);
                        g_walk_acks = 0;
                        (det ? nv2a_pb_scan_det : nv2a_pb_scan)(
                            XBOX_CONTIG_BASE | (g_scanned_put & 0x0FFFFFFFu),
                            XBOX_CONTIG_BASE | (put      & 0x0FFFFFFFu));
                        if (put < g_scanned_put && recomp_env(RENV_PB_WRAP_TRACE)) {
                            static unsigned wraps;
                            if (wraps++ < 8)
                                fprintf(stderr, "  [NV2A] pushbuffer wrapped "
                                        "(0x%08X -> 0x%08X)\n", g_scanned_put, put);
                        }
                    }
                    /* Periodic, because what the title submits at init is not
                     * what it submits once it is drawing a menu, and the
                     * question the survey answers is about the latter. */
                    /* RECOMP_PB_REPORT_MS shortens it: the report is also
                     * when RECOMP_FB_DUMP writes a frame, and stepping a
                     * scripted pad through a menu needs a picture per
                     * press rather than one every ten seconds. */
                    static long report_ms = -1;
                    if (report_ms < 0) {
                        const char *e = recomp_env(RENV_PB_REPORT_MS);
                        report_ms = e ? atol(e) : 10000;
                        if (report_ms < 100) report_ms = 100;
                    }
                    /* The [GPU]/[PB] text is a bring-up report, so it waits
                     * for a key that asks for it; RECOMP_FB_DUMP on its own
                     * still gets its picture every interval. */
                    /* Not while det_pipe's render half has the backend. */
                    if (now_ms - last_report > (uint64_t)report_ms
                            && !nv2a_pb_pipe_busy()) {
                        last_report = now_ms;
                        if (s_pb_report)
                            nv2a_pb_scan_report();
                        else if (s_pb_exec && recomp_env(RENV_FB_DUMP))
                            nv2a_pb_exec_report_dump();
                    }
                }
                /* Consumed, now that it has actually been executed. */
                {
                    volatile uint32_t *get =
                        (volatile uint32_t *)((char *)regs
                                              + NV2A_USER_DMA_GET);
                    /* Release: the title may reuse the buffer once it sees
                     * GET, so every read of it must be done first. */
                    __atomic_thread_fence(__ATOMIC_RELEASE);
                    *get = put;
                }
                xbox_Nv2aPgraphFenceTick();
                g_scanned_put = put; last_put_ms = now_ms;
                /* GET as well as PUT. A title that stops submitting has either
                 * finished or is spinning on the GPU catching up, and only GET
                 * tells those apart -- D3D waits for GET to reach PUT before it
                 * reuses the buffer, so GET stuck behind PUT is the shape of a
                 * pushbuffer-full hang. Also show the same pair as the Xbox
                 * Dashboard reads them: its D3D holds a register-block pointer
                 * in its device struct rather than assuming 0xFD800000, and
                 * mirroring the wrong block leaves it spinning on a GET that
                 * never moves. */
                /* Prefixed with ms since the first such line (GetTickCount, monotonic) and suffixed
                 * with the completed fence, so two hosts' logs can be lined up
                 * by time and by GPU progress (Proton's fence was seen
                 * advancing ~100x slower than macOS's). */
                /* One write for the whole line: on an unbuffered stderr
                 * (a console, POSIX) four calls were four writes, each of
                 * which another thread's line could land between. */
                if (s_nv2a_trace) {
                    uint32_t g = *(volatile uint32_t *)
                                 ((char *)regs + NV2A_USER_DMA_GET);
                    uint32_t fv = 0;
                    char fence[16], line[128];
                    if (fence_completed(&fv))
                        snprintf(fence, sizeof fence, "0x%08X", fv);
                    else
                        snprintf(fence, sizeof fence, "-");
                    snprintf(line, sizeof line, "  [NV2A] %8lu ms  DMA_PUT = 0x%08X"
                             "  DMA_GET = 0x%08X  fence %s%s\n", xbox_log_ms(),
                             put, g, fence, g == put ? "" : "  (GPU behind)");
                    fputs(line, stderr);
                    fflush(stderr);
                }
            }
        }
        if (s_nv2a_trace) {
            static uint32_t last_start = 0xFFFFFFFFu;
            uint32_t start = *(volatile uint32_t *)((char *)regs + 0x600800);
            if (start != last_start) {
                last_start = start;
                fprintf(stderr, "  [NV2A] PCRTC_START = 0x%08X\n", start);
                fflush(stderr);
            }
        }

        if (g_mcpx_regs && !g_apu_mmio_trapped) {
            for (size_t i = 0; i < sizeof(MCPX_COUNTERS) / sizeof(MCPX_COUNTERS[0]); i++) {
                volatile uint32_t *c =
                    (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_COUNTERS[i]);
                *c += 1;
            }
        }

        /* Advance KeTickCount. It was written once at init and left frozen,
         * which silently breaks every timeout that polls it: Halo's DHCP setup
         * waits on a tick deadline that never arrives and spins forever bringing
         * up XNet. A live clock is also just the truth -- KeTickCount ticks on
         * hardware whether or not anyone is asleep. GetTickCount() shares the
         * millisecond unit, so the rate matches. The virtual clock's step
         * writes it itself (guest_time.h); a write here could land a step
         * late, read before the step and stored after it, and move the
         * count back. */
        if (!xbox_GuestTimeVirtual())
            *(volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                                   + g_memory_offset) = xbox_GuestTickCount();

        /* Sleep, don't yield. Sleep(0) is sched_yield on macOS and under
         * Wine, and it returns at once when a core is free, so this loop
         * held a whole core (99% in top on both). A 1 ms tick bounds how
         * long a guest poller waits for an ack. On macOS it also doubled the
         * executor's flip rate (20 -> 41 per s, RECOMP_PB_EXEC=1), with the
         * thread at ~14%. A native Windows host needs the 1 ms timer
         * period for this, which xbox_kernel_init asks for
         * (xbox_HostTimerResolutionInit). */
        if (det) {
            xbox_GuestDetDeviceDone(XBOX_DET_DEV_NV2A, det_worked);
            continue;
        }
        if (!g_kick_fast) {
            Sleep(1);
            continue;
        }
        /* RECOMP_FAST_KICK: until the next tick is due (1 ms), poll the
         * KickOff flush and PUT every ~50 us, so a kick is acknowledged as
         * soon as the walker is idle and a new PUT is scanned at once. The
         * rest of the tick keeps its ~1 ms rate or slower. Idle for 200 ms,
         * it is a plain Sleep(1) again. */
        {
            static uint64_t last_active, last_work;
            uint64_t t0 = nv2a_pb_now_ns(), now = t0;
            if (g_kick_walked) {        /* the tick just walked */
                last_work = t0;
                g_kick_walked = 0;
            }
            volatile uint32_t *kr =
                (volatile uint32_t *)((char *)regs + NV2A_KICK_REG);
            for (;;) {
                /* Before the hold's poll, and before PUT: as at the scan. */
                uint32_t vbl = nv2a_pb_exec_flip_vblanks();
                uint32_t put;
                int held, acked = 0;
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);   /* as at the scan */
                nv2a_pb_exec_put_read(vbl, put);
                held = nv2a_pb_exec_flip_poll();
                gr_ack_tick();
                if (held) {
                    /* Held: no walk and no kick ack, even with nothing to
                     * walk, or the title would get a segment ahead and
                     * reach MakeSpace's notify. Poll at the fine rate (or
                     * sleep to the vblank's nudge) so the release follows
                     * the vblank closely. */
                    last_active = now;
                } else if (put != g_scanned_put) {
                    last_active = now;
                    break;              /* new work: tick now */
                } else if (*kr & NV2A_KICK_BIT) {
                    /* Everything submitted has been executed: the next kick
                     * may go. Never earlier -- see the comment at
                     * NV2A_KICK_REG. */
                    *kr &= ~NV2A_KICK_BIT;
                    kick_cleared(now);
                    last_active = now;
                    last_work = now;
                    acked = 1;
                }
                if (now - t0 >= 1000000ull)
                    break;
                /* The KickOff stores PUT right after its spin sees the ack,
                 * and no pass of a lowered loop follows that store: catch it
                 * here, or it waits for the next kick. A watch that runs out
                 * (the guest thread preempted between its spin and the
                 * store) drops to the ~50 us poll until PUT moves, across
                 * ticks (xbox_KickWakePolling): no poke follows that store,
                 * and a walk started up to a tick late can cross a vblank
                 * and hold the next flip a whole frame. */
                if (g_kick_event && !g_kick_wake.off && acked) {
                    xbox_KickWakeWatchPut(&g_kick_wake, put, KICK_WATCH_NS);
                    now = nv2a_pb_now_ns();
                    continue;
                }
                if (g_kick_event && !g_kick_wake.off
                    && !xbox_KickWakePolling(&g_kick_wake, put)) {
                    if (held) {
                        xbox_KickWakeSleepNudge(&g_kick_wake,
                                                t0 + 1000000ull - now, vbl);
                    } else if (xbox_KickWakeSleep(&g_kick_wake,
                                                  t0 + 1000000ull - now)) {
                        xbox_KickWakeHit(&g_kick_wake);
                    } else if (((*kr & NV2A_KICK_BIT)
                                || *(volatile uint32_t *)((char *)regs
                                       + NV2A_USER_DMA_PUT) != g_scanned_put)
                               && xbox_KickWakeMiss(&g_kick_wake)) {
                        /* Not held (that branch is above), and work the
                         * tick found rather than a poke: a kick or a PUT. */
                        fprintf(stderr, "  NV2A KickOff flush: %d kicks in a"
                                " row were found by the 1 ms tick, not a poke"
                                " (the title's KickOff spin did not poke):"
                                " the ack loop polls from now on\n", XBOX_KICK_WAKE_MISS_LIMIT);
                    }
                    now = nv2a_pb_now_ns();
                    continue;
                }
                if (now - last_active > 200000000ull) {
                    Sleep(1);
                    break;
                }
                kick_nap_us(50, g_kick_spin_ns
                                ? now - last_work < g_kick_spin_ns
                                : now - last_active < KICK_NAP_SPIN_BUDGET_NS);
                now = nv2a_pb_now_ns();
            }
        }
    }
    return 0;
}

#ifdef XBOXRECOMP_ENHANCE
/* The HUD capture's view of the kernel (nv2a_backend_common.h): the walker
 * has executed what the guest kicked when DMA_PUT is the PUT it scanned to;
 * when not, it is poked so a sleeping ack loop looks now. */
static int cap_walk_idle(void)
{
    uint32_t put;

    if (!g_nv2a_memory)
        return 1;
    put = *(volatile uint32_t *)((char *)g_nv2a_memory + NV2A_USER_DMA_PUT);
    if (put == g_scanned_put)
        return 1;
    xbox_Nv2aKickPoke();
    return 0;
}

static void cap_code_range(uint32_t *lo, uint32_t *hi)
{
    *lo = g_xbox_code_lo;
    *hi = g_xbox_code_hi;
}

static const struct nv2a_cap_kernel s_cap_kernel = { cap_walk_idle, cap_code_range };
#endif

static void xbox_Nv2aAckStart(void)
{
#ifdef XBOXRECOMP_ENHANCE
    nv2a_cap_set_kernel(&s_cap_kernel);
#endif
    dsp_ack_init();
    poke_init();
    g_nv2a_ack_stop = 0;
    kick_nap_init();
    kick_wake_init(g_nv2a_memory);
    run_ahead_init();
    kick_wake_report_start();
    xbox_GuestDetDeviceAdd(XBOX_DET_DEV_NV2A);   /* used only when on */
    g_nv2a_ack_thread = CreateThread(NULL, 0, nv2a_ack_thread,
                                     g_nv2a_memory, 0, NULL);
    xbox_Nv2aKickStart(g_nv2a_memory);
    if (g_nv2a_ack_thread) {
        fprintf(stderr, "  NV2A busy-bit ack: %zu register(s) acknowledged\n",
                sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]));
    }
}

/* Separate allocation for Xbox kernel address space (0x80010000+).
 * Some RenderWare code reads the kernel PE header to detect features. */
static void *g_kernel_memory = NULL;

/* Global offset accessible by recompiled code (via recomp_types.h) */
ptrdiff_t g_xbox_mem_offset = 0;

/* Bounds of the title's executable sections, from its own XBE section table.
 *
 * RECOMP_ICALL uses these to decide whether an indirect-call target is code
 * before dispatching it. This used to be a hardcoded "0x00400000..0xFE000000 is
 * not code" test, which is true for Burnout 3 -- its .text ends at 0x002CC200,
 * so everything above 0x400000 really is data -- and false for any title with
 * more code than that. Half-Life 2's .text runs to 0x005F4A6C, so the constant
 * silently discarded every indirect call into the top two thirds of the game,
 * including the one that enters its main. No log, no crash: eax = 0 and carry
 * on, which looks exactly like a function that returned early.
 *
 * Zero until the layout is initialised, which the macro treats as "allow" so
 * nothing breaks before the title is loaded. */
uint32_t g_xbox_image_lo = 0;
uint32_t g_xbox_image_hi = 0;

/* Toolkit region placement (xbox_memory_layout.h). The initial values are the
 * small-image layout; xbox_MemoryLayoutInit recomputes them from the image. */
uint32_t g_xbox_region_base = XBOX_REGION_MIN;
uint32_t g_xbox_stack_base  = XBOX_REGION_MIN + XBOX_REGION_STACK_OFF;
uint32_t g_xbox_stack_size  = 8u * 1024 * 1024;
uint32_t g_xbox_code_lo = 0;
uint32_t g_xbox_code_hi = 0;

/* Global registers for recompiled code (via recomp_types.h) */
/* Each guest thread's TIB. The first thread uses the one the loader built;
 * a spawned thread gets its own from xbox_AllocThreadTib(). */
RECOMP_TLS uint32_t g_fs_base = XBOX_TIB_MAIN;

/* The shape of the TLS block the loader built, so a new thread can be
 * given one just like it: where the initialised image data starts, how
 * big the block is, and how big the per-thread structure slot 0 points
 * at is. Zero total means the image had no TLS directory. */
static uint32_t g_tls_template_va, g_tls_total, g_tls_thread_size = 64;

RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0;

#ifdef RECOMP_ABI_CHECK
/* Report a lifted function that returned without restoring ebx/esi/edi.
 *
 * Those are callee-saved on x86, and the recompiler keeps them in globals, so
 * a function whose epilogue was never lifted corrupts its caller rather than
 * itself -- an error with no crash and no message, just less work silently
 * done. Ranked by hit count so the routine breaking a hot loop stands out from
 * the one-offs; -DRECOMP_ABI_CHECK only, since it costs three compares on
 * every indirect call.
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0)
{
    enum { SLOTS = 32, ESP_SLOTS = 256 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    /* esp coming back low gets its own table, keyed by call site as well as
     * callee. A short epilogue is rare and travels: every fpo caller between
     * it and the next frame-pointer restore comes back low too, so the first
     * line of a burst names the culprit and the rest are its callers. Keyed
     * by callee alone, an offender already seen on a harmless path (under a
     * caller that restores esp from ebp) would stay silent on the path that
     * matters, and the 32 clobber slots fill up at boot long before. */
    if (g_esp < esp0 + 4) {
        static uint32_t esp_seen[ESP_SLOTS][2];
        static int esp_count;
        static uint64_t seq;
        uint32_t ret = *(const uint32_t *)((const uint8_t *)g_memory_offset
                                           + esp0);
        int k, same_va = 0;

        seq++;
        /* The SEH and alloca helpers lower esp on purpose and are called
         * from everywhere; a few sites each is enough to recognise them. */
        for (k = 0; k < esp_count; k++) {
            if (esp_seen[k][0] != va)
                continue;
            if (esp_seen[k][1] == ret)
                break;
            same_va++;
        }
        if (k == esp_count && esp_count < ESP_SLOTS && same_va < 4) {
            esp_seen[esp_count][0] = va;
            esp_seen[esp_count][1] = ret;
            esp_count++;
            fprintf(stderr, "[ABI] esp short: sub_%08X returning to %08X"
                            " esp %08X->%08X (%+d) #%llu\n",
                    va, ret, esp0, g_esp, (int)(g_esp - esp0) - 4,
                    (unsigned long long)seq);
            fflush(stderr);
        }
    }

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
        fprintf(stderr, "[ABI] sub_%08X:%s%s%s%s\n"
                        "      ebx %08X->%08X esi %08X->%08X"
                        " edi %08X->%08X esp %08X->%08X\n",
                va,
                g_ebx != ebx0 ? " ebx" : "",
                g_esi != esi0 ? " esi" : "",
                g_edi != edi0 ? " edi" : "",
                g_esp < esp0 + 4 ? " esp(epilogue never ran)" : "",
                ebx0, g_ebx, esi0, g_esi, edi0, g_edi, esp0, g_esp);
        /* esp coming back too HIGH means some callee popped arguments that
         * were never pushed -- a convention mismatch the one-sided invariant
         * above cannot see. The most recent indirect targets are the usual
         * suspects, so name them. */
        {
            int t;
            fprintf(stderr, "      esp delta %+d, recent icall targets:",
                    (int)(g_esp - esp0));
            for (t = 4; t >= 1; t--)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx - t) & 15]);
            fputc('\n', stderr);
        }
        fflush(stderr);
    }
    hits[i]++;
}
#endif

/* SEH frame pointer bridge (see recomp_types.h for explanation) */
RECOMP_TLS uint32_t g_seh_ebp = 0;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top = 0;

/* Set once at startup. The generated code reads it at the ret of every
 * --force-return function, so it has to be cheap and it has to default to
 * off: a build carrying forced functions behaves normally until the
 * variable is set. */
int g_force_return = 0;
/* x87 control and status. The reset default masks every exception and
 * rounds to nearest, which is what the CRT expects before _control87. */
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS int g_fp_cmp = 0;
RECOMP_TLS uint16_t g_fp_cc = 0x4000;

/* Defined below, with the other guest registers. */
extern RECOMP_TLS uint32_t g_ebp;
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi;

/* ---- non-local jumps ---------------------------------------------------
 *
 * The native half of the guest's setjmp/longjmp. See recomp_types.h for why a
 * guest-only longjmp is not enough; in short, the recompiled frames are C
 * frames and something has to unwind them.
 *
 * Keyed by guest buffer address, per thread. Buffers nest, so jumping to an
 * outer one discards every inner entry -- those frames are gone.
 */
#define RECOMP_JMPBUF_SLOTS 32

typedef struct {
    uint32_t buf_va;
    jmp_buf  native;
} recomp_jmp_slot;

static RECOMP_TLS recomp_jmp_slot s_jmp[RECOMP_JMPBUF_SLOTS];
static RECOMP_TLS int             s_jmp_used;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va)
{
    int i;

    for (i = 0; i < s_jmp_used; i++)
        if (s_jmp[i].buf_va == buf_va)
            return &s_jmp[i].native;      /* the same buffer, re-armed */
    if (s_jmp_used >= RECOMP_JMPBUF_SLOTS)
        s_jmp_used = RECOMP_JMPBUF_SLOTS - 1;   /* keep the deepest */
    s_jmp[s_jmp_used].buf_va = buf_va;
    return &s_jmp[s_jmp_used++].native;
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    int i;

    for (i = s_jmp_used - 1; i >= 0; i--) {
        if (s_jmp[i].buf_va != buf_va)
            continue;

        /* The callee-saved registers and the stack, exactly as the CRT's
         * longjmp restores them: esp is the setjmp-time esp plus the return
         * address that setjmp's own ret would have popped. */
        g_ebx = *(const uint32_t *)(mem + buf_va + 0x04);
        g_edi = *(const uint32_t *)(mem + buf_va + 0x08);
        g_esi = *(const uint32_t *)(mem + buf_va + 0x0C);
        g_esp = *(const uint32_t *)(mem + buf_va + 0x10) + 4;

        /* ebp is a C local in every translated function, and a local modified
         * after setjmp is indeterminate once longjmp lands. Hand the resumed
         * frame its saved value back through the globals it already reads. */
        g_seh_ebp = *(const uint32_t *)(mem + buf_va + 0x00);
        g_ebp     = g_seh_ebp;

        s_jmp_used = i + 1;   /* the inner buffers died with their frames */
        longjmp(s_jmp[i].native, value ? (int)value : 1);
    }
    return 0;
}

/* Watchdog: dump the guest call stack if the title stops making progress.
 *
 * A hang gives nothing to work from -- no crash, no last log line, no native
 * stack that means anything, because the guest frames live in guest memory and
 * the native one only shows whichever translated function is spinning. Sampling
 * the guest stack from a second thread is the one view that says where the
 * title actually is. Same GS format the crash handler uses, so tools/
 * stackwalk.py reads either.
 *
 * Off unless RECOMP_WATCHDOG_SECS is set, so it costs a getenv in normal runs.
 */
/* Defined below, after the watchdog. */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

static uint32_t *s_watchdog_esp;
/* The other guest registers are thread-local too, so the watchdog has to be
 * handed the guest thread's copies rather than reading its own -- which are
 * always zero, and read as "every register is null" at exactly the moment the
 * registers are the thing being asked about. */
static uint32_t *s_watchdog_regs[6];
static unsigned  s_watchdog_secs;

/* Can RECOMP_PEEK dereference this guest address?
 *
 * It used to accept only the first 64 MB, which reads as "RAM" but is not the
 * question -- every window this file maps is mapped at va + g_memory_offset,
 * so the register apertures are just as dereferenceable as RAM is. Rejecting
 * them silently printed nothing for an address that was perfectly readable,
 * and a hang spinning on a GPU register is exactly the case where the value
 * that matters lives at 0xFD......  Peeking one is how the busy-wait in
 * DDS9's pushbuffer reserve was pinned to a DMA pointer rather than a flag.
 *
 * Every window is checked against its own pointer, because they are mapped
 * independently and any of them can be absent for this run. The 4 is the
 * width of the read below: an address one or two bytes short of the end is
 * inside the window and still faults. */
static int peek_readable(uint32_t va)
{
    struct { const void *mapped; uint32_t base; uint64_t size; } win[] = {
        { g_memory_base,   XBOX_BASE_ADDRESS, (uint64_t)g_memory_size },
        { g_contig_memory, XBOX_CONTIG_BASE,  XBOX_CONTIG_SIZE },
        /* The tiled aperture is the contiguous window again, and the view
         * D3D hands out for vertex buffers and surfaces: a watch on a
         * 0xF... address is the only one that sees those writes, since a
         * protection on one view does not trap writes through another. */
        { g_tiled_view,    XBOX_TILED_BASE,
          xbox_TiledApertureSize() < XBOX_CONTIG_SIZE
              ? (uint64_t)xbox_TiledApertureSize() : XBOX_CONTIG_SIZE },
        { g_nv2a_memory,   XBOX_NV2A_BASE,    XBOX_NV2A_SIZE },
        { g_mcpx_memory,   XBOX_MCPX_BASE,    XBOX_MCPX_SIZE },
        { g_flash_memory,  XBOX_FLASH_BASE,   XBOX_FLASH_SIZE },
    };
    size_t i;

    for (i = 0; i < sizeof(win) / sizeof(win[0]); i++) {
        if (!win[i].mapped || !win[i].size)
            continue;
        if (va >= win[i].base
                && (uint64_t)va + 4 <= (uint64_t)win[i].base + win[i].size)
            return 1;
    }
    return 0;
}

/* ---- RECOMP_WATCH: name the guest code that changes a guest dword -------
 *
 * A peek says a value changed between two samples. It does not say who
 * changed it, and for a value produced deep inside a middleware layer that
 * is the only question that matters -- reading the lifted C outwards from
 * the write is guesswork, and reading it inwards from the caller is worse.
 *
 * Same mechanism as the AC'97 trap above: make the page read-only, catch the
 * write, single-step it, then report. What it adds is the guest call chain,
 * scanned off the guest stack the way the watchdog does, which turns "the
 * mask became 4" into a list of addresses to go and read.
 *
 * Off unless RECOMP_WATCH is set. Costs a page fault per write to that page,
 * so it is a bring-up tool and says so.
 */
static uint32_t g_watch_va;
static void    *g_watch_page;
static uint32_t g_watch_last;
static void    *g_watch_veh;
static RECOMP_TLS int s_watch_stepping;
/* The contiguous window and the tiled aperture are two views of one set of
 * pages, and a title writes a vertex buffer through whichever pointer D3D
 * gave it. A protection sits on one view only, so the dword's page in the
 * other view is protected too (Win32). */
#if defined(_WIN32)
static void    *g_watch_alias;
/* Threads between the fault and its single-step, when the pages are open:
 * the re-arm thread leaves them alone then. */
static volatile LONG s_watch_open;
#endif

/* A plausible guest code address: inside the image's executable sections,
 * as recorded from the section headers at load. */
static int watch_is_code(uint32_t va)
{
    return va >= g_xbox_code_lo && va < g_xbox_code_hi;
}

static void watch_report(void)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t now = *(const uint32_t *)(mem + g_watch_va);
    uint32_t esp = g_esp, i, shown = 0;

    if (now == g_watch_last)
        return;
    fprintf(stderr, "[WATCH] [%08X] %08X -> %08X  (esp=%08X)\n",
            g_watch_va, g_watch_last, now, esp);
    g_watch_last = now;

    /* Return addresses the recompiled code pushed, innermost first. Values
     * that merely look like code get printed too -- the chain is a lead, not
     * a proof, and saying so is cheaper than a stack walk that cannot be
     * done without frame information the lift does not keep. */
    for (i = 0; esp && i < 256u && shown < 12u; i++) {
        uint32_t slot = esp + i * 4u;
        uint32_t v;
        if (!peek_readable(slot))
            break;
        v = *(const uint32_t *)(mem + slot);
        if (watch_is_code(v)) {
            fprintf(stderr, "         [esp+%-4u] %08X\n", i * 4u, v);
            shown++;
        }
    }

    /* RECOMP_WATCH_RAW also prints the frame unfiltered. The filtered chain
     * answers "who wrote this"; the raw frame answers "to what object", which
     * is the next question every time -- saved registers and pointer
     * arguments live there and look nothing like code. */
    if (recomp_env(RENV_WATCH_RAW)) {
        for (i = 0; esp && i < 24u; i++) {
            uint32_t slot = esp + i * 4u;
            if (!peek_readable(slot))
                break;
            fprintf(stderr, "         raw[esp+%-4u] %08X\n", i * 4u,
                    *(const uint32_t *)(mem + slot));
        }
    }
    /* The RECOMP_PEEK globals, sampled at the write: a writer that stores a
     * value computed from shared state (a vertex light baked from the light
     * list) is only explained by what that state held at the moment, and the
     * chain alone cannot say. */
    xbox_PeekSample("watch");
    fflush(stderr);
}

#if defined(_WIN32)
static int watch_protect_pages(DWORD prot)
{
    DWORD old;
    int ok = VirtualProtect(g_watch_page, 4096, prot, &old) != 0;
    if (g_watch_alias && !VirtualProtect(g_watch_alias, 4096, prot, &old))
        ok = 0;
    return ok;
}

/* MmSetAddressProtect (D3D sets write-combining on a new vertex buffer) and
 * a title's own NtProtectVirtualMemory go through VirtualProtect and take
 * the trap off the page, silently: a watch armed at init then saw none of
 * the writes that mattered. Put it back every 20 ms, and say so, since a
 * write in the window went unreported. */
static DWORD WINAPI watch_rearm_thread(LPVOID unused)
{
    static int said, stuck;
    (void)unused;
    while (g_watch_page) {
        void *pages[2];
        int i, reset = 0;
        uint32_t now;
        Sleep(20);
        /* A write that reached the dword with no trap: through a view the
         * watch does not cover, or while a faulting thread held the pages
         * open. Reported without a chain, so it is at least not silent. */
        now = *(const uint32_t *)((const uint8_t *)g_memory_offset
                                  + g_watch_va);
        if (now != g_watch_last) {
            fprintf(stderr, "[WATCH] [%08X] %08X -> %08X  (untrapped, seen"
                            " by the re-arm thread; pages %s)\n",
                    g_watch_va, g_watch_last, now,
                    s_watch_open ? "open" : "closed");
            fflush(stderr);
            g_watch_last = now;
        }
        /* A thread between its fault and its step keeps the pages open; one
         * that never steps (its trap flag lost to a context switch or a
         * nested exception) would keep them open for good. Close them. */
        if (s_watch_open) {
            if (++stuck == 50) {
                fprintf(stderr, "  WATCH: the pages have been open for 1 s"
                                " (%ld threads mid-step); closing them\n",
                        (long)s_watch_open);
                fflush(stderr);
                InterlockedExchange(&s_watch_open, 0);
                stuck = 0;
            }
        } else {
            stuck = 0;
        }
        pages[0] = g_watch_page;
        pages[1] = g_watch_alias;
        for (i = 0; i < 2; i++) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!pages[i] || s_watch_open)
                continue;
            if (VirtualQuery(pages[i], &mbi, sizeof mbi)
                    && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY
                                       | PAGE_EXECUTE_READWRITE
                                       | PAGE_EXECUTE_WRITECOPY))) {
                DWORD old;
                if (VirtualProtect(pages[i], 4096, PAGE_READONLY, &old))
                    reset++;
            }
        }
        if (reset && said++ < 8) {
            fprintf(stderr, "  WATCH: the page protection was taken off"
                            " (%d view%s); re-armed, value now %08X\n",
                    reset, reset > 1 ? "s" : "",
                    *(const uint32_t *)((const uint8_t *)g_memory_offset
                                        + g_watch_va));
            fflush(stderr);
        }
    }
    return 0;
}
#endif

static LONG CALLBACK watch_veh(PEXCEPTION_POINTERS ep)
{
#if defined(_WIN32)
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_watch_page)
        return EXCEPTION_CONTINUE_SEARCH;

    if (code == EXCEPTION_SINGLE_STEP && s_watch_stepping) {
        s_watch_stepping = 0;
        watch_report();
        watch_protect_pages(PAGE_READONLY);
        InterlockedDecrement(&s_watch_open);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if ((fault >= (uintptr_t)g_watch_page
                && fault < (uintptr_t)g_watch_page + 4096)
            || (g_watch_alias && fault >= (uintptr_t)g_watch_alias
                && fault < (uintptr_t)g_watch_alias + 4096)) {
            InterlockedIncrement(&s_watch_open);
            if (!watch_protect_pages(PAGE_READWRITE)) {
                InterlockedDecrement(&s_watch_open);
                return EXCEPTION_CONTINUE_SEARCH;
            }
            s_watch_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
#else
    /* The non-Windows VEH shim never fires and EXCEPTION_POINTERS is
     * opaque there, so there is nothing to decode. POSIX arms its own
     * signal handler below and reports from it. */
    (void)ep;
    (void)watch_report;
    (void)s_watch_stepping;
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

#if !defined(_WIN32)
/* POSIX: no single-step from a signal handler on arm64, so the trap is
 * "fault, unprotect, re-protect later". The fault names the writer: lifted
 * calls are native calls, so the host stack at the fault is the guest call
 * chain (the lifted functions' frames). A helper thread re-protects the page a moment
 * later and prints which watched dwords changed in that window. A write by
 * another thread inside the window is seen in the diff but not attributed.
 *
 * RECOMP_WATCH_LEN=<bytes> (default 4, clamped to the host page) widens the range,
 * so the fields of one heap object can be watched at once. Writes through
 * the contiguous-window alias go to a different host mapping and are not
 * trapped. */
#include <signal.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>

static uint32_t g_watch_len = 4;
static uintptr_t g_watch_hpage, g_watch_hsize;   /* host page (16 KB on arm64 Darwin) */
static uint32_t g_watch_snap[4096];
static volatile int g_watch_open;     /* page is RW, re-protect pending */
static struct sigaction g_watch_prev_bus, g_watch_prev_segv;

static void watch_sym(void *pc, const char *tag, int n)
{
    Dl_info di;
    if (pc && dladdr(pc, &di) && di.dli_sname)
        fprintf(stderr, "         %s%-2d %s+0x%lX\n", tag, n, di.dli_sname,
                (unsigned long)((uintptr_t)pc - (uintptr_t)di.dli_saddr));
    else
        fprintf(stderr, "         %s%-2d %p\n", tag, n, pc);
}

static void watch_posix_stack(void *ucv)
{
#if defined(__APPLE__) && defined(__aarch64__)
    ucontext_t *uc = (ucontext_t *)ucv;
    uintptr_t fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
    uintptr_t prev = 0;
    int n = 0, reps = 0, depth = 0;
    watch_sym((void *)(uintptr_t)uc->uc_mcontext->__ss.__pc, "#", n++);
    watch_sym((void *)(uintptr_t)uc->uc_mcontext->__ss.__lr, "#", n++);
    /* RECOMP_WATCH_DEPTH frames (default 14); identical consecutive return
     * addresses (recursion) are folded into one line with a count. */
    {
        const char *dv = recomp_env(RENV_WATCH_DEPTH);
        depth = dv && *dv ? atoi(dv) : 14;
    }
    while (n < depth && fp && (fp & 7) == 0) {
        uintptr_t next = ((const uintptr_t *)fp)[0];
        uintptr_t ret = ((const uintptr_t *)fp)[1];
        if (ret && ret == prev) {
            reps++;
        } else if (ret) {
            if (reps)
                fprintf(stderr, "            (previous frame x%d more)\n",
                        reps);
            reps = 0;
            watch_sym((void *)ret, "#", n++);
            prev = ret;
        }
        if (next <= fp)
            break;
        fp = next;
    }
    if (reps)
        fprintf(stderr, "            (previous frame x%d more)\n", reps);
#else
    (void)ucv;
    fprintf(stderr, "         (host stack not available on this host)\n");
#endif
}

static void watch_posix_handler(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t fault = (uintptr_t)si->si_addr;
    uintptr_t page = g_watch_hpage;
    struct sigaction *prev;

    if (g_watch_page && fault >= page && fault < page + g_watch_hsize) {
        uintptr_t lo = (uintptr_t)g_memory_offset + g_watch_va;
        if (fault >= lo && fault < lo + g_watch_len) {
            fprintf(stderr, "[WATCH] write to %08X (+0x%X) esp=%08X\n",
                    (uint32_t)(fault - (uintptr_t)g_memory_offset),
                    (unsigned)(fault - lo), g_esp);
            watch_posix_stack(ucv);
            fflush(stderr);
        }
        mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ | PROT_WRITE);
        g_watch_open = 1;
        return;   /* re-executes the store, now allowed */
    }

    prev = sig == SIGBUS ? &g_watch_prev_bus : &g_watch_prev_segv;
    if (prev->sa_flags & SA_SIGINFO) {
        if (prev->sa_sigaction) {
            prev->sa_sigaction(sig, si, ucv);
            return;
        }
    } else if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
        prev->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);   /* returning re-faults and dies by the signal */
}

static void watch_posix_diff(void)
{
    const uint32_t *cur = (const uint32_t *)((const uint8_t *)g_memory_offset
                                             + g_watch_va);
    uint32_t i, n = (g_watch_len + 3) / 4;
    for (i = 0; i < n; i++) {
        if (cur[i] != g_watch_snap[i]) {
            fprintf(stderr, "[WATCH] [%08X] %08X -> %08X\n",
                    g_watch_va + i * 4, g_watch_snap[i], cur[i]);
            g_watch_snap[i] = cur[i];
        }
    }
    fflush(stderr);
}

static void *watch_posix_reprotect(void *unused)
{
    struct timespec ts = { 0, 200 * 1000 };   /* 200 us window */
    (void)unused;
    xbox_HostThreadStart();   /* not its creator's CPUs (host_thread.h) */
    for (;;) {
        nanosleep(&ts, NULL);
        if (!g_watch_open)
            continue;
        mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ);
        g_watch_open = 0;
        watch_posix_diff();
    }
    return NULL;
}

static int watch_posix_arm(void)
{
    struct sigaction sa;
    pthread_t th;
    const char *len = recomp_env(RENV_WATCH_LEN);
    uint32_t room;

    g_watch_hsize = (uintptr_t)sysconf(_SC_PAGESIZE);
    g_watch_hpage = ((uintptr_t)g_memory_offset + g_watch_va)
                    & ~(g_watch_hsize - 1);
    room = (uint32_t)(g_watch_hpage + g_watch_hsize
                      - ((uintptr_t)g_memory_offset + g_watch_va));
    if (room > sizeof g_watch_snap)
        room = sizeof g_watch_snap;
    if (len && *len)
        g_watch_len = (uint32_t)strtoul(len, NULL, 0);
    if (!g_watch_len)
        g_watch_len = 4;
    if (g_watch_len > room)
        g_watch_len = room;
    memcpy(g_watch_snap, (const uint8_t *)g_memory_offset + g_watch_va,
           (g_watch_len + 3) & ~3u);

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = watch_posix_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGBUS, &sa, &g_watch_prev_bus) != 0
            || sigaction(SIGSEGV, &sa, &g_watch_prev_segv) != 0)
        return 0;
    if (pthread_create(&th, NULL, watch_posix_reprotect, NULL) != 0)
        return 0;
    pthread_detach(th);
    if (mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ) != 0)
        return 0;
    fprintf(stderr, "  WATCH: writes to %u bytes at 0x%08X are trapped "
                    "(POSIX, current %08X)\n", g_watch_len, g_watch_va,
            g_watch_last);
    fflush(stderr);
    return 1;
}
#endif /* !_WIN32 */

/* The target, which may be reached through pointers that do not exist yet.
 *
 * "[[0x006DF414]]+0x14" is two dereferences and an offset: the interesting
 * field of a heap object whose address changes run to run, but which is
 * always reachable from a static one. Without this the only way to watch such
 * a field is to learn its address from one run and hope the allocator repeats
 * it, which it does not. */
static unsigned g_watch_derefs;
static uint32_t g_watch_root;
static uint32_t g_watch_off;

static int watch_resolve(uint32_t *out)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t a = g_watch_root;
    unsigned k;

    for (k = 0; k < g_watch_derefs; k++) {
        if (!peek_readable(a))
            return 0;
        a = *(const uint32_t *)(mem + a);
        if (!a)
            return 0;
    }
    a += g_watch_off;
    if (!peek_readable(a))
        return 0;
    *out = a;
    return 1;
}

static int watch_arm(uint32_t va);

/* Poll until the chain resolves, then arm. Twenty milliseconds, because the
 * object appears once during bring-up and never again -- this thread exists
 * for a few seconds and then does nothing for the rest of the run. */
static DWORD WINAPI watch_resolver(LPVOID unused)
{
    unsigned tries;

    (void)unused;
    for (tries = 0; tries < 15000u && !g_watch_page; tries++) {
        uint32_t va;
        if (watch_resolve(&va) && watch_arm(va))
            return 0;
        Sleep(20);
    }
    if (!g_watch_page)
        fprintf(stderr, "  WATCH: %u-deep chain from 0x%08X never resolved\n",
                g_watch_derefs, g_watch_root);
    return 0;
}

void xbox_WatchInit(void)
{
    const char *spec = recomp_env(RENV_WATCH);
    const char *q;
    char *endp;

    if (!spec || !*spec || g_memory_base == NULL || g_watch_page)
        return;

    for (q = spec; *q == '['; q++)
        g_watch_derefs++;
    g_watch_root = (uint32_t)strtoul(q, &endp, 0);
    while (*endp == ']')
        endp++;
    if (*endp == '+')
        g_watch_off = (uint32_t)strtoul(endp + 1, NULL, 0);

    if (g_watch_derefs) {
        fprintf(stderr, "  WATCH: resolving %u-deep chain from 0x%08X "
                        "+0x%X\n", g_watch_derefs, g_watch_root, g_watch_off);
        CloseHandle(CreateThread(NULL, 0, watch_resolver, NULL, 0, NULL));
        return;
    }
    watch_arm(g_watch_root + g_watch_off);
}

static int watch_arm(uint32_t va)
{
    DWORD old;

    g_watch_va = va;
    if (!peek_readable(g_watch_va)) {
        fprintf(stderr, "  WATCH: 0x%08X is not in a mapped window; "
                        "not armed\n", g_watch_va);
        return 0;
    }
    g_watch_last = *(const uint32_t *)((const uint8_t *)g_memory_offset
                                       + g_watch_va);
    /* The page holding the guest dword, in host terms. */
    g_watch_page = (void *)(((uintptr_t)((const uint8_t *)g_memory_offset
                                         + g_watch_va)) & ~(uintptr_t)4095);
#if !defined(_WIN32)
    (void)old;
    if (!watch_posix_arm()) {
        g_watch_page = NULL;
        fprintf(stderr, "  WATCH: cannot trap 0x%08X; not armed\n",
                g_watch_va);
        return 0;
    }
    return 1;
#else
    /* The same page in the other view of the contiguous pages. */
    g_watch_alias = NULL;
    if (g_tiled_view && g_contig_memory) {
        uint32_t tiled_size = xbox_TiledApertureSize() < XBOX_CONTIG_SIZE
                            ? (uint32_t)xbox_TiledApertureSize()
                            : (uint32_t)XBOX_CONTIG_SIZE;
        if (va >= XBOX_CONTIG_BASE && va - XBOX_CONTIG_BASE < tiled_size)
            g_watch_alias = (uint8_t *)g_tiled_view + (va - XBOX_CONTIG_BASE);
        else if (va >= XBOX_TILED_BASE && va - XBOX_TILED_BASE < tiled_size)
            g_watch_alias = (uint8_t *)g_contig_memory + (va - XBOX_TILED_BASE);
        g_watch_alias = (void *)((uintptr_t)g_watch_alias & ~(uintptr_t)4095);
    }
    g_watch_veh = AddVectoredExceptionHandler(1, watch_veh);
    if (!g_watch_veh || !watch_protect_pages(PAGE_READONLY)) {
        if (g_watch_veh) {
            RemoveVectoredExceptionHandler(g_watch_veh);
            g_watch_veh = NULL;
        }
        g_watch_page = NULL;
        g_watch_alias = NULL;
        fprintf(stderr, "  WATCH: cannot trap 0x%08X; not armed\n",
                g_watch_va);
        return 0;
    }
    (void)old;
    fprintf(stderr, "  WATCH: writes to the page of 0x%08X are trapped "
                    "(current %08X%s)\n", g_watch_va, g_watch_last,
            g_watch_alias ? ", both views of the contiguous pages" : "");
    fflush(stderr);
    CloseHandle(CreateThread(NULL, 0, watch_rearm_thread, NULL, 0, NULL));
    return 1;
#endif
}

int xbox_PeekRead32(uint32_t va, uint32_t *out)
{
    if (!peek_readable(va))
        return 0;
    *out = *(const volatile uint32_t *)((const uint8_t *)g_memory_offset + va);
    return 1;
}

/* Print the RECOMP_PEEK globals. Shared, because the two moments worth
 * sampling are a hang and an early exit, and only the first had it: a title
 * whose main() returns during init never reaches the watchdog, so the one
 * question that mattered -- which of its init calls failed -- was the one the
 * tooling could not answer. Silent unless RECOMP_PEEK is set. */
void xbox_PeekSample(const char *label)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    const char *spec = recomp_env(RENV_PEEK);
    char buf[256], *q, *end;

    if (!spec || !*spec || g_memory_base == NULL)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    fprintf(stderr, "  %s:", label ? label : "peek");
    for (q = buf; *q; ) {
        /* "[[0x006DF414]]+0x14" follows two pointers and adds an offset.
         * The fields worth watching during bring-up are usually inside heap
         * objects whose addresses change run to run but which are always
         * reachable from a static one, and a peek that cannot follow a
         * pointer cannot see them at all. */
        unsigned derefs = 0, k;
        unsigned long va;
        uint32_t a;
        int ok = 1;

        while (*q == '[') { derefs++; q++; }
        va = strtoul(q, &end, 0);
        if (end == q)
            break;
        while (*end == ']')
            end++;
        a = (uint32_t)va;
        for (k = 0; k < derefs && ok; k++) {
            if (!peek_readable(a) || !(a = *(const uint32_t *)(mem + a)))
                ok = 0;
        }
        if (*end == '+')
            a += (uint32_t)strtoul(end + 1, &end, 0);
        if (ok && peek_readable(a))
            fprintf(stderr, " [%08X]=%08X", a, *(const uint32_t *)(mem + a));
        else
            fprintf(stderr, " [%08X]=??", a);
        q = (*end == ',') ? end + 1 : end;
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

static DWORD WINAPI xbox_watchdog_thread(LPVOID unused)
{
    xbox_log_thread_role("watchdog", 0);
    const uint8_t *mem;
    uint32_t esp, i;

    (void)unused;
    Sleep(s_watchdog_secs * 1000u);

    mem = (const uint8_t *)g_memory_offset;
    esp = s_watchdog_esp ? *s_watchdog_esp : 0;
    fprintf(stderr, "[WATCHDOG] no exit after %us; guest esp=0x%08X\n"
            "  regs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X\n",
            s_watchdog_secs, esp,
            s_watchdog_regs[0] ? *s_watchdog_regs[0] : 0,
            s_watchdog_regs[1] ? *s_watchdog_regs[1] : 0,
            s_watchdog_regs[2] ? *s_watchdog_regs[2] : 0,
            s_watchdog_regs[3] ? *s_watchdog_regs[3] : 0,
            s_watchdog_regs[4] ? *s_watchdog_regs[4] : 0,
            s_watchdog_regs[5] ? *s_watchdog_regs[5] : 0);
    /* The recent indirect-call targets name whatever is spinning: a stuck loop
     * inside a function reached through a pointer leaves no clue on the stack
     * beyond the return address of the call that entered it. */
    {
        uint32_t k;
        /* The running indirect-call total separates a hang from mere
         * slowness. Kernel calls cannot: a pure CPU loop makes none, so
         * "same count at 20s and 60s" proves nothing about it. */
        fprintf(stderr, "  icalls so far: %llu\n",
                (unsigned long long)g_icall_count);
        fprintf(stderr, "  recent ICALL targets:");
        for (k = 0; k < 16; k++)
            fprintf(stderr, " %08X",
                    g_icall_trace[(g_icall_trace_idx + k) & 15]);
        fprintf(stderr, "\n");
    }
    /* What the title has been asking the kernel for, and the call it made
     * last: the hang question, which the periodic block only answered by
     * being repeated every two seconds. */
    xbox_kernel_summary_report("watchdog");
    /* Guest globals worth seeing at the moment of the hang.
     *
     * RECOMP_PEEK is otherwise only sampled by the pushbuffer reporter, which
     * a title that hangs before rendering never reaches -- and a spin that
     * makes no kernel calls is invisible to RECOMP_KERNEL_WATCH too. A pure
     * CPU loop polling a global is exactly the case neither of those covers.
     */
    xbox_PeekSample("peek");
    /* The pushbuffer pointers, unconditionally.
     *
     * "Extend the table as more handshakes turn up -- run the title and the
     * watchdog sample will name the register" is only true if the sample
     * actually shows them. It did not: a title spinning on a DMA pointer made
     * no kernel calls and no indirect calls, so every other line the watchdog
     * prints was identical between two samples taken 40 seconds apart, and the
     * register that was stuck did not appear at all.
     *
     * Both sides of the channel, because which one the title consults is a
     * property of its D3D and not of the hardware: Halo waits on the USER
     * pair, DDS9 reads USER first and falls back to PFIFO's DMA_SUBROUTINE.
     * Printing only the pair that some other title used is how this stayed
     * invisible. */
    if (g_nv2a_memory) {
        const char *r = (const char *)g_nv2a_memory;
#define WD_NV2A(off) (*(const volatile uint32_t *)(r + (off)))
        fprintf(stderr, "  NV2A USER  PUT=%08X GET=%08X\n"
                        "  NV2A PFIFO PUT=%08X GET=%08X REF=%08X SUBR=%08X\n",
                WD_NV2A(NV2A_USER_DMA_PUT), WD_NV2A(NV2A_USER_DMA_GET),
                WD_NV2A(NV2A_PFIFO_DMA_PUT), WD_NV2A(NV2A_PFIFO_DMA_GET),
                WD_NV2A(NV2A_PFIFO_REF), WD_NV2A(NV2A_PFIFO_DMA_SUBROUTINE));
#undef WD_NV2A
    }

    for (i = 0; i < 400 && esp; i++) {
        uint32_t a = esp + i * 4;
        if (a < XBOX_STACK_BASE || a >= XBOX_STACK_TOP) break;
        fprintf(stderr, "    GS %08X %08X\n", a,
                *(const uint32_t *)(mem + a));
    }
    fflush(stderr);
    /* _exit skips atexit: finalise a RECOMP_AUDIO_WAV dump here, or up to
     * its last second is past the header. Bounded, in case the frame
     * thread is wedged inside a write. */
    apu_wav_close_nowait(500);
    /* Counts only, without the report's lock: the thread being reported
     * on may be wedged anywhere, inside that lock included. */
    {
        uint32_t hi, lo;
        xbox_missing_counts(&hi, &lo, NULL);
        if (hi + lo)
            fprintf(stderr, "  [FILE] missing at watchdog: %u high, %u low\n",
                    (unsigned)hi, (unsigned)lo);
        /* What the buffered streams hold (recomp_stdio.h), stdout then
         * stderr, written by the backstop thread and waited on a bounded
         * time: the wedged thread may hold a stream's lock, and _exit must
         * still come. */
        recomp_stdio_flush_from_backstop(250);
    }
    /* And the debug writers' last words (the store trace's rings). */
    recomp_fatal_run_on_death();
    _exit(3);
    return 0;
}

void xbox_WatchdogStart(void)
{
    const char *secs = recomp_env(RENV_WATCHDOG_SECS);
    HANDLE h;

    if (!secs || !*secs)
        return;
    s_watchdog_secs = (unsigned)atoi(secs);
    if (!s_watchdog_secs)
        return;

    /* Taken on the guest thread: g_esp is thread-local, so the watchdog has to
     * be handed the address of the one that matters rather than reading its
     * own, which is always zero. */
    s_watchdog_esp = &g_esp;
    s_watchdog_regs[0] = &g_eax; s_watchdog_regs[1] = &g_ecx;
    s_watchdog_regs[2] = &g_edx; s_watchdog_regs[3] = &g_ebx;
    s_watchdog_regs[4] = &g_esi; s_watchdog_regs[5] = &g_edi;
    h = CreateThread(NULL, 0, xbox_watchdog_thread, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
}

/* SSE. 128 bits of architectural state, per-thread like the rest. */
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
/* Last frame established by `mov ebp, esp`. Read by frameless functions
 * that address their caller's frame through ebp. */
RECOMP_TLS uint32_t g_ebp = 0;

/* EFLAGS.DF. Zero means the string instructions walk forwards, which is the
 * ABI's resting state and what almost every one of them does -- so this is
 * almost always 0 and costs a predictable branch. The exceptions are the ones
 * that matter: MSVC's strrchr/wcsrchr scan backwards from the terminator with
 * `std; repne scasb`, and memmove goes backwards when its regions overlap the
 * wrong way. Thread-local, because `std` and the `cld` that undoes it can land
 * in different lifted bodies of the same guest routine. */
RECOMP_TLS int g_df = 0;
/* EFLAGS: the image pushfd and popfd use (see recomp_types.h). Bit 1 is
 * always set and IF is on, as in any guest thread the kernel schedules. */
RECOMP_TLS uint32_t g_eflags = 0x00000202u;

/* ICALL trace ring buffer */
volatile uint32_t g_icall_trace[16] = {0};
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;

static void xbox_heap_reset_base(void);

BOOL xbox_MemoryReserveWindowEarly(void)
{
#if defined(_WIN32)
    return FALSE;
#else
    if (g_early_window || g_span_base)
        return TRUE;
    /* The same reservation layout init makes for itself, only sooner. */
    g_early_window = VirtualAlloc(NULL, (size_t)1 << 32, MEM_RESERVE,
                                  PAGE_NOACCESS);
    if (!g_early_window) {
        fprintf(stderr, "xbox_MemoryReserveWindowEarly: could not reserve the"
                " 4096 MB guest window\n");
        return FALSE;
    }
    fprintf(stderr, "xbox_MemoryReserveWindowEarly: 4096 MB guest window held"
            " at %p\n", g_early_window);
    return TRUE;
#endif
}

int xbox_MemoryPageSizeOk(long page_size, int android)
{
    /* The mirrors, the traps and the guest's own page protections are laid
     * out in 4 KB host pages. Android 15 devices may run 16 KB pages; the
     * other hosts (Apple silicon's 16 KB included) carve their views at
     * 64 KB boundaries already and are not refused here. */
    return !android || page_size == 4096;
}

static uint64_t s_xbe_hash;

uint64_t xbox_XbeContentHash(void)
{
    return s_xbe_hash;
}

BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size)
{
    g_force_return = recomp_env(RENV_FORCE_RETURN) != NULL;
    DWORD old_protect;
    const uint8_t *xbe = (const uint8_t *)xbe_data;

    /* The XBE as loaded, for a netplay session's build check: the exe's own
     * bytes differ between a Mac and a PC build of one commit, the game
     * image they run does not. FNV-1a, once, about 4 ms for BLiNX 2. */
    {
        uint64_t h = 0xCBF29CE484222325ull;
        for (size_t i = 0; i < xbe_size; i++) {
            h ^= xbe[i];
            h *= 0x100000001B3ull;
        }
        s_xbe_hash = h;
    }

    /* Decide the clock mode, and with it the portable float helpers
     * (guest_time.c), before any guest code can call recomp_sin. */
    (void)xbox_GuestTimeVirtual();

    if (g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: already initialized\n");
        return FALSE;
    }
#if defined(__ANDROID__)
    if (!xbox_MemoryPageSizeOk(sysconf(_SC_PAGESIZE), 1)) {
        fprintf(stderr, "xbox_MemoryLayoutInit: this device runs %ld KB memory pages;"
                " the guest layout needs 4 KB pages (16 KB-page devices are not"
                " supported yet)\n", sysconf(_SC_PAGESIZE) / 1024);
        return FALSE;
    }
#endif

    /*
     * Calculate the full range we need to map.
     * From XBOX_MAP_START (0x0) to the end of the furthest section.
     * This includes low memory (KPCR at 0x0-0xFF) which game code reads
     * from, the XBE sections, and the simulated stack.
     */
    /* Map the full Xbox address space (covers all sections + stack + heap).
     * Size is runtime-configurable: retail 64 MB, devkit debug builds 128 MB. */
    /* The mapped range, which is not necessarily RAM. Mirrors are placed
     * at multiples of this, so growing it is what stops a title's
     * above-RAM allocations from aliasing low memory. */
    {
        const char *pg = recomp_env(RENV_XBE_PAGING);
        if (pg && *pg) xbe_sections_set_paging(*pg != '0');
    }
    g_xbox_heap_cap = 0;
    if (xbe_sections_paging()) {
        uint32_t heap_top = 0;
        size_t grown = paging_map_size(xbe, xbe_size, &heap_top);
        xbe_sections_reset();
        if (grown) {
            /* The heap stops at the unrounded end, which is what RAM can
             * back; the rounding slack above it is xbox_ReserveAlloc's. With
             * both reaching the top of the map, a large MEM_RESERVE in a
             * fragmented heap would be granted over live heap blocks. */
            fprintf(stderr, "  XBE section paging: mapping %zu MB for %zu MB of RAM "
                    "so the heap sits above the whole image (heap to 0x%08X, "
                    "reservations above)\n",
                    grown >> 20, g_xbox_total_ram >> 20, heap_top);
            g_xbox_map_size = grown;
            g_xbox_heap_cap = heap_top;
        }
    }
    g_memory_size = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    /*
     * Create a file mapping backed by the page file.
     *
     * Using file mapping instead of VirtualAlloc allows us to map the same
     * physical pages at multiple virtual addresses via MapViewOfFileEx.
     * This is critical for the Xbox RAM mirror: the Xbox memory controller
     * uses a 26-bit address bus, so ALL addresses wrap modulo 64 MB.
     * Code that writes to address 0x20000448 is really writing to 0x00000448.
     * With file mapping views, we create aliased mappings at 64 MB intervals
     * that all point to the same physical memory.
     */
    g_mapping_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE,   /* page file backed */
        NULL,                   /* default security */
        PAGE_READWRITE,         /* read-write access */
        0,                      /* high DWORD of size */
        (DWORD)g_memory_size,   /* low DWORD of size (64 MB) */
        NULL                    /* unnamed mapping */
    );
    if (!g_mapping_handle) {
        fprintf(stderr, "xbox_MemoryLayoutInit: CreateFileMapping failed (error %lu)\n",
                GetLastError());
        return FALSE;
    }

    /*
     * Map the base view at the desired virtual address.
     * Try the original Xbox base address first. If that fails (common on
     * Windows 11 where low addresses are often reserved), try page-aligned
     * addresses upward until we find a free region.
     */
    {
        static const uintptr_t try_bases[] = {
            XBOX_BASE_ADDRESS,      /* 0x00010000 - original Xbox address */
            0x00800000,             /* 8 MB - above typical PEB/TEB region */
            0x01000000,             /* 16 MB */
            0x02000000,             /* 32 MB */
            0x10000000,             /* 256 MB */
            0,                      /* sentinel - let OS choose */
        };

        /* Iterate the whole array, sentinel included. The old condition
         * (try_bases[i] != 0 || i == 0) stopped *at* the zero rather than
         * using it, so the "let the OS choose" fallback never ran: the loop
         * tried the fixed addresses and gave up. Invisible on Windows, where
         * one of the low bases succeeds -- fatal on arm64 macOS, where all of
         * them sit inside the 4 GB __PAGEZERO segment and none can. */
#if defined(_WIN32)
        /* Windows reserves the whole guest window instead; see
         * win_reserve_guest_window. The span below depends on releasing part
         * of a reservation, which VirtualFree(MEM_RELEASE) refuses on Windows
         * and on Wine: a non-zero size fails with ERROR_INVALID_PARAMETER. */
        g_memory_base = win_reserve_guest_window(g_mapping_handle,
                                                 g_memory_size);
#else
        /* Reserve base + mirrors as one range, and map the base at its head.
         * VirtualFree releases just the slice about to be used, so each view
         * replaces our own reservation rather than racing for free space.
         *
         * POSIX only. Win32 VirtualFree cannot release part of a reservation:
         * MEM_RELEASE with a nonzero size is ERROR_INVALID_PARAMETER, so both
         * frees below fail, the base view never maps, and the whole span stays
         * reserved. At a 64 MB map that is 1.8 GB the OS tends to place at
         * 0x80000000 -- exactly the host range the contiguous window (guest
         * 0x80000000) needs, which then fails with error 487 and the first
         * touch of the kernel page faults. Larger map sizes push the span
         * above 4 GB, which is why Half-Life 2 (768 MB) never saw it. Doing
         * this on Windows needs placeholder reservations (VirtualAlloc2).
         * (Upstream 9547d39 guards this with #ifndef _WIN32; here the whole
         * branch is already the non-Windows side of the #if above, and
         * Windows reserves through win_reserve_guest_window.) */
        g_span_size = g_memory_size * (size_t)(1 + XBOX_NUM_MIRRORS);
        /* Stop below the contiguous window: at 128 MB the span would
         * otherwise run to 0xE8000000 and hold 0x80000000 against it. */
        if (g_span_size > XBOX_CONTIG_BASE)
            g_span_size = XBOX_CONTIG_BASE;
        /* RECOMP_EXT_VMA: hold the whole 4 GB guest window, as Windows does
         * with its placeholder. Linux places mappings top-down, so the host
         * range just above a fresh span is usually already taken: guest_vmem's
         * fixed reservation there failed (ENOMEM), and a span grown only to
         * GUEST_VMEM_TOP pushed the contiguous window onto the neighbour
         * instead. Each fixed window is carved out of the span as it is
         * mapped, and guest_vmem's range is handed over just before
         * guest_vmem_init. Off by default; the stock span is unchanged.
         *
         * Linux always holds the whole window. Its top-down placement puts a
         * fresh 2 GB span directly under other mappings, so the contiguous
         * window right above it (guest 0x80000000) failed with EEXIST and the
         * first touch of the kernel page faulted.
         *
         * Darwin holds it too. Claiming each window at base + VA without
         * holding the range first works only while nothing sits there: Mac
         * Catalyst lost that race in one of two ipados-spike runs, and on iOS
         * UIKit, Metal and SDL map memory before the title gets here. One
         * shape on both also means Mac runs test the layout an iPad runs. */
#if defined(__linux__) || defined(__APPLE__)
        const int whole_window = 1;
#else
        const int whole_window = ext_vma_span(g_span_size) != 0;
#endif
        if (whole_window) {
            g_span_size = (size_t)1 << 32;
            g_span_whole_window = 1;
        }
        if (whole_window && g_early_window) {
            /* The host held the window before its frameworks started; a
             * second 4 GB reservation now could find no gap left. */
            g_span_base = g_early_window;
            g_early_window = NULL;
            g_span_method = "early window adopted";
        } else {
            /* A host without the whole window cannot use an early one: give
             * it back rather than hold 4 GB beside the span. */
            if (g_early_window) {
                VirtualFree(g_early_window, (size_t)1 << 32, MEM_RELEASE);
                g_early_window = NULL;
            }
            g_span_base = VirtualAlloc(NULL, g_span_size, MEM_RESERVE,
                                       PAGE_NOACCESS);
            g_span_method = whole_window ? "held window" : "span";
        }
        if (g_span_base) {
#if !defined(__APPLE__)
            /* Linux and Android: map RAM over the head of our own span in one
             * MAP_FIXED step, as layout_map_view does for the other windows.
             * Releasing the slice first left a hole another thread's mmap
             * could take, and the release of the whole span below would then
             * have unmapped that thread's mapping. Mapped over, a failure is
             * a plain mmap error and the span is still all ours to free. */
            if (g_span_whole_window)
                g_memory_base = w32_map_view_over(g_mapping_handle,
                                                  g_memory_size, g_span_base);
            else
#endif
            {
                VirtualFree(g_span_base, g_memory_size, MEM_RELEASE);
                g_memory_base = MapViewOfFileEx(g_mapping_handle,
                                                FILE_MAP_ALL_ACCESS, 0, 0,
                                                g_memory_size, g_span_base);
            }
            if (!g_memory_base) {
                VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
                g_span_base = NULL;
                g_span_size = 0;
                g_span_whole_window = 0;
                g_span_method = "none (fixed base list, nothing held)";
            }
        } else {
            g_span_whole_window = 0;
            g_span_method = "none (fixed base list, nothing held)";
        }
#endif

        const size_t n_bases = sizeof(try_bases) / sizeof(try_bases[0]);
        for (size_t i = 0; !g_memory_base && i < n_bases; i++) {
            LPVOID hint = try_bases[i] ? (LPVOID)try_bases[i] : NULL;
            g_memory_base = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,           /* offset into mapping */
                g_memory_size,  /* size */
                hint            /* desired base address */
            );
            if (g_memory_base) {
                if (try_bases[i] != 0 && (uintptr_t)g_memory_base != try_bases[i]) {
                    /* OS gave us a different address, retry */
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                break;
            }
        }
    }

    if (!g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: failed to map base view (%zu KB)\n",
                g_memory_size / 1024);
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
        return FALSE;
    }

    g_memory_offset = (uintptr_t)g_memory_base - XBOX_MAP_START;
#if defined(_WIN32)
    fprintf(stderr, "xbox_MemoryLayoutInit: guest window reservation: %s,"
            " base %p", g_win_reserve_method, g_memory_base);
    if (g_win_window_size)
        fprintf(stderr, ", %zu MB held\n", g_win_window_size >> 20);
    else
        fprintf(stderr, "\n");
#endif
#if !defined(_WIN32)
    fprintf(stderr, "xbox_MemoryLayoutInit: guest window reservation: %s,"
            " base %p, %zu MB held\n", g_span_method, g_memory_base,
            g_span_base ? g_span_size >> 20 : (size_t)0);
#endif
#if !defined(_WIN32)
    /* The iOS sandbox refuses shm_open, and RAM then lives in a Mach memory
     * entry; an Android vendor policy may refuse memfd_create, and RAM then
     * lives in ASharedMemory (win32_compat.c): say which one this run's
     * views alias. */
    fprintf(stderr, "xbox_MemoryLayoutInit: RAM backing: %s\n",
            w32_filemap_backing(g_mapping_handle));
#endif

    /* Guest page zero: no access.
     *
     * Nothing legitimate lives there -- every XBE's image base is 0x00010000
     * and the TIB now sits at XBOX_FS_BASE -- so any access is a null pointer
     * the title dereferenced. Left readable it did quiet damage: a null check
     * of the form `cmp byte [ecx], 0` read whatever happened to be at 0 and
     * decided the pointer was fine, and a store through a null pointer landed
     * on real memory and surfaced as corruption somewhere unrelated. Faulting
     * here turns both into one access violation at the instruction that made
     * the mistake, which the crash handler can name.
     *
     * Opt-in through RECOMP_TRAP_NULL, because it converts a class of bug the
     * title currently survives into a hard stop: a guest that dereferences null
     * and ignores the result keeps running while page zero reads as zero, and
     * stops dead once it faults. That is the right default for hunting one of
     * these and the wrong one for making progress past the rest, so it is a
     * switch rather than a policy.
     *
     * Note this is separate from moving the TIB off page zero, which is not
     * optional: with the TIB gone, address 0 reads as plain zero, so a null
     * check written as a load through the pointer now gets the answer it
     * expects whether or not the page is trapped.
     *
     * Best-effort: failing to protect it costs only the diagnostic. */
    if (XBOX_MAP_START == 0 && recomp_env(RENV_TRAP_NULL)) {
        DWORD old_protect;
        /* Protection is applied at host page granularity, and the host page
         * is not always the guest's 4 KB -- Apple Silicon uses 16 KB, so this
         * 0x1000 request actually covers guest 0..0x3FFF. That is why
         * XBOX_TIB_MAIN sits at 0x4000: the widest page any supported host
         * uses fits below the TIB, so the rounding costs nothing and the
         * guard installs everywhere.
         *
         * The check below is what remains of an earlier bug rather than dead
         * code. With the TIB at 0x1000 the rounding reached it, init wrote the
         * TIB moments later, and every run that asked for the guard died at
         * startup -- so the guard disabled itself on all of Apple Silicon and
         * the diagnostic silently did nothing. It stays as a floor for a host
         * with pages wider than the TIB offset, where skipping really is
         * better than breaking the run. */
#if defined(_WIN32)
        SYSTEM_INFO si;
        long host_page;
        GetSystemInfo(&si);
        host_page = (long)si.dwPageSize;
#else
        long host_page = sysconf(_SC_PAGESIZE);
#endif
        if (host_page > 0 && (uint32_t)host_page > XBOX_TIB_MAIN) {
            fprintf(stderr, "  trap_null: not available -- the host page "
                    "is %ld bytes, so trapping guest page zero would also trap "
                    "the TIB at 0x%08X\n", host_page, XBOX_TIB_MAIN);
        } else {
            if (VirtualProtect(g_memory_base, 0x1000, PAGE_NOACCESS, &old_protect)) {
                fprintf(stderr, "  guest page 0 is PAGE_NOACCESS"
                                " (null dereferences fault)\n");
            }
        }
    }

    if (g_memory_offset == 0) {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%08X (original Xbox address)\n",
                g_memory_size / 1024, XBOX_MAP_START);
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%p (offset %+td from Xbox base)\n",
                g_memory_size / 1024, g_memory_base, g_memory_offset);
    }

    /*
     * Helper macro: convert Xbox VA to actual mapped address.
     * When g_memory_offset == 0 (ideal case), this is identity.
     */
    #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))

    /*
     * Copy XBE header to base address.
     * The Xbox kernel maps the XBE image header at 0x00010000.
     * Game code reads kernel thunk table, certificate data, and
     * section info from this region.
     */
    {
        /* XBE header size is at file offset 0x0108 (SizeOfImageHeader) */
        DWORD header_size = 0;
        if (xbe_size >= 0x10C) {
            header_size = *(const DWORD *)(xbe + 0x0108);
        }
        if (header_size == 0 || header_size > 0x10000)
            header_size = 0x1000;  /* fallback: 4KB */
        if (header_size > xbe_size)
            header_size = (DWORD)xbe_size;
        memcpy(XBOX_VA(XBOX_BASE_ADDRESS), xbe, header_size);
        fprintf(stderr, "  XBE header: %u bytes at %p (Xbox VA 0x%08X)\n",
                header_size, XBOX_VA(XBOX_BASE_ADDRESS), XBOX_BASE_ADDRESS);
        /* The utility drive's cluster size lives in the init flags; the
         * file layer reports it for the cache partitions. */
        if (xbe_size >= 0x128)
            xbox_file_set_init_flags(*(const DWORD *)(xbe + 0x0124));
    }

    /*
     * Dynamically load ALL XBE sections by parsing the section headers.
     *
     * This replaces the old approach of hardcoding section addresses for
     * a specific game (Burnout 3). By reading the section table from the
     * XBE header, any game's sections are loaded automatically.
     *
     * Every section is copied to its original Xbox VA:
     * - .text: needed because memory walkers may scan code pages
     * - .rdata: constants, vtables, kernel thunk table
     * - .data: global variables (initialized portion from XBE, BSS zeroed)
     * - XDK library sections (D3D, DSOUND, WMADEC, XPP, etc.)
     * - DOLBY, BINK, XTIMAGE, etc.
     */
    {
        DWORD base_addr = *(const DWORD *)(xbe + XBE_BASE_ADDR_OFFSET);
        DWORD num_sections = *(const DWORD *)(xbe + XBE_SECTION_COUNT_OFFSET);
        DWORD sect_headers_va = *(const DWORD *)(xbe + XBE_SECTION_HEADERS_OFFSET);
        DWORD sect_headers_off = sect_headers_va - base_addr;
        int sections_loaded = 0;
        /* The certificate's title name (UTF-16, 40 chars at +0x0C), for
         * the framebuffer window's title bar. */
        DWORD cert_off = *(const DWORD *)(xbe + 0x118) - base_addr;
        if (cert_off + 0x0C + 80 <= xbe_size) {
            extern void xbox_FramebufferWindowSetTitle(const uint16_t *, int);
            xbox_FramebufferWindowSetTitle(
                (const uint16_t *)(xbe + cert_off + 0x0C), 40);
            /* The title id (+0x08) names the default hard disk root, so
             * games that pass no hdd dir stop sharing one (kernel_path.c). */
            xbox_path_set_title_id(*(const uint32_t *)(xbe + cert_off + 0x08));
            xbox_path_set_title_name((const uint16_t *)(xbe + cert_off + 0x0C), 40);
        }
        int sections_short = 0;
        size_t total_bytes = 0;

        fprintf(stderr, "  XBE sections: %u (headers at file offset 0x%08X)\n",
                num_sections, sect_headers_off);

        for (DWORD si = 0; si < num_sections; si++) {
            if (sect_headers_off + (si + 1) * SECTHDR_SIZE > xbe_size) break;

            const uint8_t *sh = xbe + sect_headers_off + si * SECTHDR_SIZE;
            DWORD sec_va       = *(const DWORD *)(sh + SECTHDR_VA);
            DWORD sec_vsize    = *(const DWORD *)(sh + SECTHDR_VSIZE);
            DWORD sec_raw_off  = *(const DWORD *)(sh + SECTHDR_RAW_OFFSET);
            DWORD sec_raw_size = *(const DWORD *)(sh + SECTHDR_RAW_SIZE);
            DWORD sec_name_va  = *(const DWORD *)(sh + SECTHDR_NAME_ADDR);

            /* Read section name from XBE header */
            const char *sec_name = "?";
            DWORD name_off = sec_name_va - base_addr;
            if (name_off < xbe_size && name_off + 8 <= xbe_size)
                sec_name = (const char *)(xbe + name_off);

            /* Validate: section must fit within our 64MB mapped region */
            if (sec_va < XBOX_BASE_ADDRESS || sec_va + sec_vsize > XBOX_TOTAL_RAM)
                continue;

            /* Determine copy size (raw_size may exceed vsize due to alignment) */
            DWORD copy_size = (sec_raw_size < sec_vsize) ? sec_raw_size : sec_vsize;
            DWORD sec_flags = *(const DWORD *)(sh + SECTHDR_FLAGS);
            int have_data = (copy_size == 0) ||
                            (sec_raw_off + copy_size <= xbe_size);

            /* Paging: every section is registered with its bytes; only the
             * preload ones are copied now. The others keep their VA (they
             * still count in the image range below) and stay zeroed until
             * the title's XeLoadSection, as on the console. */
            int deferred = 0;
            if (xbe_sections_paging()) {
                DWORD hdr_va = sect_headers_va + si * SECTHDR_SIZE;
                if (xbe_sections_add(hdr_va, sec_flags, sec_va, sec_vsize,
                                     have_data && copy_size ? xbe + sec_raw_off : NULL,
                                     have_data ? copy_size : 0) != 0)
                    fprintf(stderr, "  WARNING: section %u (%s) not registered for "
                            "paging -- loaded at boot\n", si, sec_name);
                else if (!(sec_flags & XBE_SECTION_FLAG_PRELOAD))
                    deferred = 1;
            }

            /* Zero the full virtual size first (handles BSS) */
            if (!deferred)
                memset(XBOX_VA(sec_va), 0, sec_vsize);

            /*
             * Copy initialized data from XBE.
             *
             * A section whose raw data runs past the end of the buffer is a
             * truncated or corrupt image, not a BSS section, and it must not
             * be counted among the sections loaded. Reporting it as loaded is
             * how a 4MB title read through a 1MB buffer produced "Loaded
             * 17/17 sections" with every byte of every section still zero --
             * including the kernel thunk table, which then resolved 0 imports
             * and looked like a title that calls no kernel functions.
             */
            if (!have_data) {
                /* Deferred or not: a paged section registered without its
                 * bytes would load as zeroes later, with nothing said. */
                fprintf(stderr,
                        "  WARNING: section %u (%s) raw data 0x%08X+%u runs past "
                        "the %zu-byte image -- left zeroed\n",
                        si, sec_name, sec_raw_off, copy_size, xbe_size);
                sections_short++;
            } else if (deferred) {
                /* Copied on XeLoadSection. */
            } else if (copy_size > 0) {
                memcpy(XBOX_VA(sec_va), xbe + sec_raw_off, copy_size);
            }

            /* Every loaded section, executable or not. Anything that writes
             * guest memory from outside the title -- the pushbuffer executor
             * clearing a surface, say -- needs to know where the title itself
             * lives, because scribbling on it is not a rendering artefact, it
             * is the title's code and globals gone. */
            if (!g_xbox_image_lo || sec_va < g_xbox_image_lo)
                g_xbox_image_lo = sec_va;
            if (sec_va + sec_vsize > g_xbox_image_hi)
                g_xbox_image_hi = sec_va + sec_vsize;

            /* Executable sections define the range indirect calls may target.
             * XBE section flag 0x04 is EXECUTABLE. */
            if (sec_flags & 0x00000004u) {
                if (!g_xbox_code_lo || sec_va < g_xbox_code_lo)
                    g_xbox_code_lo = sec_va;
                if (sec_va + sec_vsize > g_xbox_code_hi)
                    g_xbox_code_hi = sec_va + sec_vsize;
            }

            if (have_data) {
                sections_loaded++;
                total_bytes += copy_size;
            }

            fprintf(stderr, "  [%2u] %-12s VA=0x%08X vsize=%-8u raw=0x%08X rsize=%-8u%s%s\n",
                    si, sec_name, sec_va, sec_vsize, sec_raw_off, sec_raw_size,
                    (sec_raw_size < sec_vsize) ? " (BSS)" : "",
                    deferred ? " (on load)" : "");
        }

        fprintf(stderr, "  Loaded %d/%u sections (%zu bytes total)\n",
                sections_loaded, num_sections, total_bytes);
        if (xbe_sections_paging()) {
            /* The console's loader runs XeLoadSection on each preload section
             * at boot: refcount 1, shared pages counted. Before the thunk
             * table is patched below, since the copy rewrites .rdata. */
            xbe_sections_load_preload((uint8_t *)g_memory_base, g_memory_size);
            fprintf(stderr, "  XBE section paging: %u/%u sections resident at boot "
                    "(%llu KB of %zu MB RAM), the rest on XeLoadSection\n",
                    xbe_sections_resident(), xbe_sections_count(),
                    (unsigned long long)(xbe_sections_resident_bytes() >> 10),
                    g_xbox_total_ram >> 20);
        }
        if (sections_short) {
            fprintf(stderr,
                    "  ERROR: %d section(s) had no data in the image -- the XBE "
                    "is truncated or was read short; the title will not run\n",
                    sections_short);
        }
    }

    /*
     * Place the toolkit region above the image (xbox_memory_layout.h). Has to
     * come after the section loop -- that is what sets g_xbox_image_hi -- and
     * before anything below writes the scratch structures, the stack or the
     * heap.
     */
    {
        const uint32_t MB = 1024u * 1024u;
        uint32_t image_end = (g_xbox_image_hi + 0xFFFFu) & ~0xFFFFu;
        uint32_t region = image_end > XBOX_REGION_MIN ? image_end : XBOX_REGION_MIN;
        uint32_t stack_base = region + XBOX_REGION_STACK_OFF;
        uint32_t top = XBOX_HEAP_TOP;
        uint32_t avail = top > stack_base ? top - stack_base : 0;
        uint32_t stack_size = 8 * MB;

        if (avail < 2 * MB) {
            fprintf(stderr,
                    "  ERROR: the title image ends at 0x%08X; with the toolkit "
                    "region at 0x%08X that leaves %u KB below the end of RAM "
                    "(0x%08X), less than the 1 MB stack + 1 MB heap minimum\n",
                    g_xbox_image_hi, region, avail / 1024, top);
            return FALSE;
        }
        if (avail - stack_size < 16 * MB) {
            stack_size = avail > 17 * MB ? (avail - 16 * MB) & ~0xFFFFu : 1 * MB;
            if (stack_size < 1 * MB) stack_size = 1 * MB;
        }

        g_xbox_region_base = region;
        g_xbox_stack_base  = stack_base;
        g_xbox_stack_size  = stack_size;
        xbox_heap_reset_base();

        fprintf(stderr, "  Toolkit region: 0x%08X (image ends 0x%08X)%s\n",
                region, g_xbox_image_hi,
                region != XBOX_REGION_MIN ? " -- moved above the image" : "");
        if (stack_size != 8 * MB)
            fprintf(stderr, "  Stack shrunk to %u KB so the heap keeps %u MB\n",
                    stack_size / 1024, (avail - stack_size) / MB);
    }

    /*
     * Parse the kernel thunk table address from the XBE header.
     * The XBE stores KernelImageThunkAddress at offset 0x0158, XOR-encrypted.
     * The key differs between retail and debug XBEs, and there is no flag
     * saying which was used -- decode with both and keep whichever lands in
     * the mapped address range (this is what tools/xbe_parser does).
     *
     * Debug XBEs are not an edge case here: they are the builds most worth
     * recompiling, since they still carry assert strings and symbols. Halo's
     * cachebeta.xbe is one, and assuming the retail key decoded its thunk
     * table to 0xB4F98174 instead of 0x00253090, which silently fell back to
     * the compile-time default and resolved 0 of 378 kernel imports.
     */
    if (xbe_size >= 0x015C) {
        uint32_t thunk_raw = *(const uint32_t *)(xbe + 0x0158);
        uint32_t thunk_retail = thunk_raw ^ 0x5B6D40B6;  /* retail XOR key */
        uint32_t thunk_debug  = thunk_raw ^ 0xEFB1F152;  /* debug XOR key  */
        uint32_t thunk_va;

        if (thunk_retail >= XBOX_BASE_ADDRESS && thunk_retail < XBOX_TOTAL_RAM) {
            thunk_va = thunk_retail;
        } else {
            thunk_va = thunk_debug;
        }

        /* Validate: thunk VA should be within our mapped region */
        if (thunk_va >= XBOX_BASE_ADDRESS && thunk_va < XBOX_TOTAL_RAM) {
            /* Count thunk entries by scanning until we hit 0 */
            uint32_t thunk_count = 0;
            /* XBOX_KERNEL_THUNK_TABLE_SIZE, not 366: the kernel exports 378
             * slots, and kernel.h notes 366 is short by 12. A title importing
             * a high ordinal would have had its table truncated here. */
            for (uint32_t t = 0; t < XBOX_KERNEL_THUNK_TABLE_SIZE; t++) {
                uint32_t entry = *(volatile uint32_t *)((uintptr_t)(thunk_va + t * 4) + g_memory_offset);
                if (entry == 0) break;
                thunk_count++;
            }
            xbox_kernel_set_thunk_address(thunk_va, thunk_count);
            fprintf(stderr, "  Kernel thunks: %u entries at Xbox VA 0x%08X\n",
                    thunk_count, thunk_va);
        } else {
            fprintf(stderr, "  WARNING: kernel thunk VA 0x%08X out of range (raw=0x%08X)\n",
                    thunk_va, thunk_raw);
        }
    }

    /*
     * NOTE: .rdata is NOT set read-only.
     * VirtualProtect rounds to page boundaries, and the .rdata end (0x003B2454)
     * and .data start (0x003B2360) share the same 4KB page (0x003B2000-0x003B2FFF).
     * Making .rdata read-only also makes the first ~0xCA0 bytes of .data read-only,
     * which causes game initialization code to fault when writing to .data globals
     * in that overlap range.
     */
    (void)old_protect;

    #undef XBOX_VA

    /* Set the global offset for recompiled code MEM macros */
    g_xbox_mem_offset = g_memory_offset;

    /*
     * Initialize the Xbox stack for recompiled code.
     * The stack area lives at XBOX_STACK_BASE in Xbox address space.
     * g_esp is the global stack pointer shared by all translated functions.
     */
    g_esp = XBOX_STACK_TOP;
    fprintf(stderr, "  Stack: %u KB at Xbox VA 0x%08X (ESP = 0x%08X)\n",
            XBOX_STACK_SIZE / 1024, XBOX_STACK_BASE, g_esp);

    /*
     * Populate the fake Thread Information Block (TIB) at Xbox VA 0x0.
     *
     * The original Xbox code uses fs:[offset] to read per-thread data,
     * but the recompiler drops the fs: segment prefix and generates
     * MEM32(offset) instead. Since we mapped low memory (0x0-0xFFFF),
     * we populate the TIB fields that game code accesses:
     *
     *   fs:[0x00] = SEH exception list (-1 = end of chain)
     *   fs:[0x04] = stack base (top of stack)
     *   fs:[0x08] = stack limit (bottom of stack)
     *   fs:[0x18] = self pointer (TIB address)
     *   fs:[0x20] = KPCR Prcb pointer (→ fake structure)
     *   fs:[0x28] = TLS / RW engine context pointer
     *
     * We use free space in the BSS area for the fake structures.
     */
    {
        #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
        #define MEM32_INIT(va, val) (*(uint32_t *)XBOX_VA(va) = (uint32_t)(val))

        /* Fake TIB at address 0x0 */
        MEM32_INIT(XBOX_FS_BASE + 0x00, 0xFFFFFFFF);       /* SEH: end of chain */
        MEM32_INIT(XBOX_FS_BASE + 0x04, XBOX_STACK_TOP);   /* Stack base (high address) */
        MEM32_INIT(XBOX_FS_BASE + 0x08, XBOX_STACK_BASE);  /* Stack limit (low address) */
        MEM32_INIT(XBOX_FS_BASE + 0x18, XBOX_FS_BASE);     /* Self pointer */

        /*
         * fs:[0x20] - On Xbox KPCR, this is the Prcb pointer.
         * Game code reads [fs:[0x20] + 0x250] which on the real Xbox
         * accesses a D3D cache structure. We set it to 0 so the read
         * at offset 0x250 returns 0, causing the cache init to be skipped.
         */
        /* A zeroed block rather than a null pointer. The read is
         * [fs:[0x20] + 0x250], and this used to be left at 0 so that read
         * landed on guest address 0x250 and returned zero by accident -- which
         * only worked while page zero was mapped. Pointing at real zeroed
         * memory says the same thing to the title and survives that page being
         * unmapped, which is what makes a genuine null dereference visible. */
        #define FAKE_PRCB_VA (g_xbox_region_base + XBOX_REGION_PRCB_OFF)  /* zeroed KPCR Prcb stand-in */
        memset(XBOX_VA(FAKE_PRCB_VA), 0, 0x400);
        MEM32_INIT(XBOX_FS_BASE + 0x20, FAKE_PRCB_VA);
        #undef FAKE_PRCB_VA

        /*
         * fs:[0x28] - Thread local storage / RW engine context.
         * The RW engine reads [fs:[0x28] + 0x28] to get a pointer
         * to its data area. We allocate a fake structure at region+0x60000
         * and a data buffer at the region base (0x00760000 / 0x00700000 for
         * small images).
         */
        #define FAKE_TLS_VA     (g_xbox_region_base + XBOX_REGION_TLS_OFF)  /* Fake TLS structure (in BSS) */
        #define FAKE_RWDATA_VA  (g_xbox_region_base)  /* RW engine data area (in BSS) */

        MEM32_INIT(XBOX_FS_BASE + 0x28, FAKE_TLS_VA);
        /* TLS[0x28] = pointer to RW data area */
        MEM32_INIT(FAKE_TLS_VA + 0x28, FAKE_RWDATA_VA);

        /*
         * XBE TLS directory.
         *
         * An image with __declspec(thread) data carries one, and on hardware
         * the loader acts on it. Nothing here did, so thread-local access read
         * whatever memory happened to be under fs:[4].
         *
         * Xbox reaches thread-local data through NtTib.StackBase -- fs:[4] --
         * not Win32's fs:[0x2C], and the block sits BELOW that pointer: the
         * image's entry point computes its own index, negative, as
         * -(blocksize/4). Wreckless does this at guest 0x000EB57E and arrives
         * at -5 for its 20-byte block, so [fs:[4] + index*4] is the block's
         * first dword. The rounding below mirrors that arithmetic exactly,
         * because fs:[4] has to land where the title's own index says it is.
         *
         * The index itself is deliberately NOT written here: the title
         * computes and stores it. What the loader owes it is a block in the
         * right place.
         *
         * Slot 0 holds a pointer to per-thread data -- XAPI's SetLastError is
         * [[fs:[4] + index*4] + 4] = err -- so it gets a zeroed block rather
         * than being left NULL, which had SetLastError writing the error code
         * over fs:[4] itself and the next call faulting at guest 0xFFFFFFEF.
         *
         * ponytail: one block for the whole process, not one per thread.
         * Every guest thread therefore shares LastError. Give this a per-thread
         * allocation when a title is observed to care.
         */
        #define FAKE_TLS_BLOCK_VA  (g_xbox_region_base + XBOX_REGION_TLSBLK_OFF)  /* image TLS data          */
        #define FAKE_TLS_THREAD_VA (g_xbox_region_base + XBOX_REGION_TLSBLK_OFF + 0x200)  /* what slot 0 points at   */
        {
            DWORD tls_dir_va = *(const DWORD *)(xbe + XBE_TLS_ADDR_OFFSET);

            if (tls_dir_va) {
                const uint32_t *tls = (const uint32_t *)XBOX_VA(tls_dir_va);
                uint32_t data_start = tls[0];
                uint32_t data_end   = tls[1];
                uint32_t zero_fill  = tls[4];
                uint32_t init_size  = (data_end > data_start)
                                    ? data_end - data_start : 0;
                uint32_t total      = ((init_size + zero_fill + 0xF) & ~0xFu) + 4;

                memset(XBOX_VA(FAKE_TLS_BLOCK_VA), 0, total);
                memset(XBOX_VA(FAKE_TLS_THREAD_VA), 0, 64);
                if (init_size)
                    memcpy(XBOX_VA(FAKE_TLS_BLOCK_VA),
                           XBOX_VA(data_start), init_size);

                MEM32_INIT(FAKE_TLS_BLOCK_VA, FAKE_TLS_THREAD_VA);
                MEM32_INIT(XBOX_FS_BASE + 0x04, FAKE_TLS_BLOCK_VA + total);

                g_tls_template_va = FAKE_TLS_BLOCK_VA;
                g_tls_total       = total;

                fprintf(stderr, "  TLS: %u-byte block at 0x%08X,"
                        " fs:[4] = 0x%08X (index will be %d)\n",
                        total, FAKE_TLS_BLOCK_VA, FAKE_TLS_BLOCK_VA + total,
                        -(int)(total / 4));
            }
        }
        #undef FAKE_TLS_BLOCK_VA
        #undef FAKE_TLS_THREAD_VA

        fprintf(stderr, "  TIB: fake TIB at VA 0x%X, TLS at 0x%08X, RW data at 0x%08X\n",
                XBOX_FS_BASE, FAKE_TLS_VA, FAKE_RWDATA_VA);

        #undef FAKE_TLS_VA
        #undef FAKE_RWDATA_VA
        #undef MEM32_INIT
        #undef XBOX_VA
    }

    /*
     * Contiguous / physical memory window at 0x80000000.
     *
     * MmAllocateContiguousMemory hands back addresses in this window: physical
     * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
     * physical addresses then use the whole range, so it has to be backed for
     * its full length - Halo pins 3.4 MB at 0x61000 and 22 MB at 0x3A6000, and
     * with only the fake kernel page mapped here a write walked off the end of
     * it a few pages in.
     *
     * Deliberately NOT a view of the 64 MB RAM mapping. On hardware this window
     * aliases physical RAM, but we load the XBE image into the low addresses of
     * that same region, so aliasing would put a title's pinned pools on top of
     * its own code. Separate storage costs an extra mapping and behaves
     * correctly; nothing here depends on the aliasing.
     *
     * Reserved before the kernel page below, which lives inside it.
     */
    {
        uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
        g_contig_mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
            0, (DWORD)XBOX_CONTIG_SIZE, NULL);
        g_contig_memory = g_contig_mapping
            ? layout_map_view(g_contig_mapping, XBOX_CONTIG_SIZE,
                              (LPVOID)contig_native)
            : NULL;
        if (!g_contig_memory)
            g_contig_memory = layout_commit_at((LPVOID)contig_native,
                                               XBOX_CONTIG_SIZE);
        if (g_contig_memory) {
            fprintf(stderr, "  Contiguous window: %u MB at Xbox VA 0x%08X\n",
                    XBOX_CONTIG_SIZE / (1024 * 1024), XBOX_CONTIG_BASE);
        } else {
            /* Say what is in the way. Under Wine the base view lands wherever
             * the loader left room, and 0x80000000 + offset can be taken. */
            DWORD err = GetLastError();
            MEMORY_BASIC_INFORMATION mbi;
            fprintf(stderr, "  WARNING: contiguous window at 0x%08X (native %p) "
                    "failed (error %lu); pinned physical allocations will fault\n",
                    XBOX_CONTIG_BASE, (void *)contig_native, err);
            if (VirtualQuery((LPCVOID)contig_native, &mbi, sizeof(mbi)))
                fprintf(stderr, "    occupant: base %p alloc-base %p size 0x%zx "
                        "state 0x%lx type 0x%lx\n",
                        mbi.BaseAddress, mbi.AllocationBase, mbi.RegionSize,
                        (unsigned long)mbi.State, (unsigned long)mbi.Type);
        }
    }

    /*
     * NV2A hardware register aperture at 0xFD000000 (16 MB).
     *
     * The GPU's registers are memory-mapped here on real hardware. A title
     * that only calls D3D never notices, but the D3D8 library is linked into
     * the XBE rather than provided by the kernel, so once execution is inside
     * it the register pokes are just loads and stores in recompiled code.
     * Halo faults reading 0xFD001804 during rasterizer_preinitialize, a few
     * instructions after Direct3DCreate8 returns.
     *
     * Backed as ordinary zeroed RAM. That is enough to get through
     * initialisation, and reads returning zero are the benign answer for the
     * status and capability registers touched here.
     *
     * ponytail: plain memory, no register semantics. A spin loop waiting for
     * a bit to *set* would hang rather than fault -- if that shows up, the fix
     * is to bridge the D3D8 entry point that owns the loop, not to start
     * emulating NV2A. Nothing has needed that yet.
     */
    {
        uintptr_t nv2a_native = XBOX_NV2A_BASE + g_memory_offset;
        g_nv2a_memory = layout_commit_at((LPVOID)nv2a_native, XBOX_NV2A_SIZE);
        s_pb_exec = recomp_env(RENV_PB_EXEC) != NULL;
        /* The trace follows RECOMP_TRACE=nv2a alone. RECOMP_PB_EXEC used to
         * arm it as well, from when the executor was opt-in; once the
         * executor defaulted on, that put a line per pushbuffer kick in
         * every run's log -- about 1,800 synchronous writes a second on the
         * walker, which native Windows' file filter made a third of this
         * thread's time while the title spun on the kick. The executor and
         * the survey read their own keys (nv2a_pb_scan). */
        s_nv2a_trace = recomp_env(RENV_NV2A_TRACE) != NULL;
        s_pb_report = s_nv2a_trace
                   || recomp_env(RENV_PB_SCAN) || recomp_env(RENV_PEEK)
                   || recomp_env(RENV_PEEK_CHAIN) || recomp_env(RENV_FIND_NAN)
                   || recomp_env(RENV_FIND_QUAD) || recomp_env(RENV_TEX_STATE)
                   || recomp_env(RENV_PB_UNHANDLED_ALL);
        if (g_nv2a_memory) {
            fprintf(stderr, "  NV2A register aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, no register semantics)\n",
                    XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE);
        } else {
            fprintf(stderr, "  WARNING: NV2A aperture at 0x%08X failed "
                    "(error %lu); D3D register access will fault\n",
                    XBOX_NV2A_BASE, GetLastError());
        }
    }

    /*
     * MCPX device apertures.
     *
     * The NV2A block above is not the only hardware the title touches
     * directly. The southbridge devices live higher up:
     *
     *   0xFE800000  APU (audio processing unit)
     *   0xFEC00000  AC97
     *   0xFED00000  USB0 / USB1
     *   0xFEF00000  NIC
     *
     * Halo faults reading 0xFED00000 during input initialisation -- the XDK's
     * USB code talks to the host controller's registers rather than going
     * through a driver. Back the whole span as plain RAM for the same reason
     * the NV2A aperture is backed: a read of zero is survivable, a fault is
     * not.
     *
     * ponytail: no register semantics anywhere in here. If something spins
     * waiting for a bit to set, extend the NV2A ack thread's table rather than
     * emulating the device.
     */
    {
        uintptr_t mcpx_native = XBOX_MCPX_BASE + g_memory_offset;
        g_mcpx_memory = layout_commit_at((LPVOID)mcpx_native, XBOX_MCPX_SIZE);
        g_mcpx_regs = g_mcpx_memory;
        if (g_mcpx_memory) {
            /* AC'97 codec ready.
             *
             * DirectSound resets the codec by setting a bit in 0xFEC0012C and
             * then polls 0xFEC00130 for bit 8 a thousand times waiting for the
             * codec to come up. On zeroed registers that bit never appears, so
             * the wait times out and DirectSoundCreate returns DSERR_NODRIVER
             * (0x88780078).
             *
             * That failure is not confined to audio. Wreckless initialises its
             * whole engine object behind `if (DirectSoundCreate() >= 0)`, so a
             * failed create skips the initialisation, leaves the object's table
             * pointer null, and the null propagates: a null-derived divisor
             * produces a NaN transform matrix, which produces a garbage index,
             * which crashes. Reporting the codec as present is what lets the
             * engine initialise at all.
             *
             * The aperture is plain memory, so setting the bit once is enough:
             * nothing clears it, and the poll reads it on the first pass. */
            #define MCPX_AC97_CODEC_STATUS 0x00400130u   /* 0xFEC00130 */
            #define MCPX_AC97_CODEC_READY  0x00000100u
            /* Opt-in, and not because it is wrong.
             *
             * Reporting the codec is the correct answer -- DSERR_NODRIVER is
             * not what hardware returns -- but it is only correct as far as it
             * goes. DirectSound then hands the audio DSP a command block in
             * RAM and spins until the DSP clears it, and there is no DSP here,
             * so the title trades a late crash for an early hang: 44 assets
             * loaded and then a fault, versus one asset and a stall in audio
             * init. Until the DSP handshake is answered, the honest default is
             * the failure that gets further, with the correct behaviour one
             * variable away. */
            if (recomp_env(RENV_AC97_READY)) {
                /* The APU's registers have to fault so they can be routed to
                 * the emulated APU, which is the half that answers the DSP
                 * handshake. Backed as plain memory the guest's writes go
                 * nowhere the APU can see, so it initialises and then waits
                 * forever. Only the APU's own 512K is unmapped: AC'97 above it
                 * stays plain memory, which is what the codec-ready bit needs.
                 *
                 * Enabled by the same variable, because neither half is any
                 * use without the other. */
                /* Registers and the VP only (0x00000-0x2FFFF). The GP and EP
                 * windows above them (0x30000-0x7FFFF) are the DSPs' own
                 * X/Y/P memories, which behave as RAM on hardware and which
                 * the APU model does not implement -- it drops writes there
                 * and reads back 0. Trapping them bought nothing, and cost a
                 * fault on any access the MMIO decoder cannot emulate:
                 * Burnout 3's DirectSound bulk-copies DSP memory with
                 * rep movsd, which the lifter lowers to a host memcpy, and
                 * that faulted at 0xFE830B78 with no way to resume. Plain
                 * memory keeps what the title writes.
                 *
                 * Shared with the POSIX hosts: VirtualProtect is the compat
                 * mprotect there, and the arm64 SIGBUS path
                 * (apu_hook_handle_mmio_posix) sees only this range. 0x30000
                 * is a multiple of 16 KB, so macOS arm64 pages split at the
                 * same place. */
                DWORD old_protect;
                if (VirtualProtect((char *)g_mcpx_memory, APU_TRAP_BYTES,
                                   PAGE_NOACCESS, &old_protect))
                    g_apu_mmio_trapped = 1;
                if (g_apu_mmio_trapped)
                    fprintf(stderr, "  APU: 0x%08X..0x%08X trapped for MMIO"
                                    " (GP/EP DSP memory left as RAM)\n",
                            XBOX_MCPX_BASE, XBOX_MCPX_BASE + APU_TRAP_BYTES);
                *(volatile uint32_t *)((char *)g_mcpx_memory
                                       + MCPX_AC97_CODEC_STATUS)
                    |= MCPX_AC97_CODEC_READY;
                /* Before the trap is armed: this write would otherwise be
                 * the first thing to fault. */
                ac97_arm_write_trap();
                fprintf(stderr, "  AC97: codec reported ready at 0x%08X"
                                " (DirectSound will initialise)\n",
                        XBOX_MCPX_BASE + MCPX_AC97_CODEC_STATUS);
            }
            fprintf(stderr, "  MCPX device aperture: %u MB at Xbox VA "
                    "0x%08X (APU/AC97/USB/NIC, zeroed)\n",
                    XBOX_MCPX_SIZE / (1024 * 1024), XBOX_MCPX_BASE);
        } else {
            fprintf(stderr, "  WARNING: MCPX aperture at 0x%08X failed "
                    "(error %lu); USB/audio register access will fault\n",
                    XBOX_MCPX_BASE, GetLastError());
        }
    }

    /* Flash ROM aperture -- see XBOX_FLASH_BASE for why. */
    {
        uintptr_t flash_native = XBOX_FLASH_BASE + g_memory_offset;

        g_flash_memory = layout_commit_at((LPVOID)flash_native,
                                          XBOX_FLASH_SIZE);
        if (g_flash_memory) {
            fprintf(stderr, "  Flash ROM aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, not a real BIOS image)\n",
                    XBOX_FLASH_SIZE / (1024 * 1024), XBOX_FLASH_BASE);
        } else {
            fprintf(stderr, "  WARNING: flash aperture at 0x%08X failed "
                    "(error %lu); a title reading flash will fault\n",
                    XBOX_FLASH_BASE, GetLastError());
        }
    }

    if (g_nv2a_memory) {
        xbox_Nv2aAckStart();
    }

    /*
     * Allocate a page at Xbox kernel address space (0x80010000).
     *
     * RenderWare's Xbox driver code (xbcache.c) reads MEM32(0x8001003C)
     * to parse the Xbox kernel's PE header and find the INIT section for
     * CPU cache line sizing. On PC, we provide a minimal fake PE header
     * with 0 sections so the function gracefully skips the cache init.
     *
     * The actual native address is 0x80010000 + g_memory_offset.
     */
    {
        #define XBOX_KERNEL_BASE 0x80010000u
        #define KERNEL_PAGE_SIZE 4096
        /* Windows reserves at 64 KB granularity, and a placeholder piece is
         * carved at the same granularity, so ask for what the OS gives. */
#if defined(_WIN32)
        #define KERNEL_ALLOC_SIZE 0x10000
#else
        #define KERNEL_ALLOC_SIZE KERNEL_PAGE_SIZE
#endif
        uintptr_t kernel_native = XBOX_KERNEL_BASE + g_memory_offset;
        /* Already committed if the contiguous window above succeeded -
         * 0x80010000 sits inside it - so just use that storage. */
        g_kernel_memory = g_contig_memory
            ? (void *)kernel_native
            : layout_commit_at((LPVOID)kernel_native, KERNEL_ALLOC_SIZE);
        if (g_kernel_memory) {
            /* Zero-fill then set e_lfanew = 0x80 (offset to PE header).
             * With the rest zeroed, NumberOfSections = 0 and the INIT
             * section search finds nothing, which is the safe path. */
            memset(g_kernel_memory, 0, KERNEL_PAGE_SIZE);
            *(uint32_t *)((uint8_t *)g_kernel_memory + 0x3C) = 0x80;  /* e_lfanew */
            fprintf(stderr, "  Kernel: fake PE header at Xbox VA 0x%08X (native %p)\n",
                    XBOX_KERNEL_BASE, g_kernel_memory);
        } else {
            fprintf(stderr, "  WARNING: could not map Xbox kernel VA 0x%08X\n",
                    XBOX_KERNEL_BASE);
        }
        #undef XBOX_KERNEL_BASE
        #undef KERNEL_PAGE_SIZE
        #undef KERNEL_ALLOC_SIZE
    }

    /* Initialize the dynamic heap. */
    fprintf(stderr, "  Heap: %u MB at Xbox VA 0x%08X-0x%08X\n",
            (unsigned)((XBOX_HEAP_TOP - XBOX_HEAP_BASE) / (1024 * 1024)),
            XBOX_HEAP_BASE, XBOX_HEAP_TOP);

    /*
     * Map mirror views of the 64 MB region.
     *
     * On retail Xbox, physical RAM wraps at 64 MB due to the 26-bit
     * address bus. Address 0x04070000 reads the same data as 0x00070000.
     * The RenderWare engine's memory walker crosses 64 MB and accesses
     * mirrored data for an extended walk covering 256+ MB of virtual
     * addresses. Game init code also writes large data structures past
     * 64 MB that on real hardware wrap into physical RAM.
     *
     * We map additional views of the SAME file mapping section at 64 MB
     * intervals. All views alias the same physical pages, so reads and
     * writes at any mirror address correctly access the base data.
     */
    {
        int mirrors_ok = 0;
        /* The tiled aperture is a specific architectural alias -- physical RAM
         * a second time at 0xF0000000, which is where titles render -- while
         * these mirrors are a generic emulation of the address wrap. When the
         * mapped size is large enough that a mirror would cover 0xF0000000,
         * the mirror wins the address and the tiled mapping fails with
         * ERROR_INVALID_ADDRESS; Half-Life 2 then faults on its first surface
         * write. The specific alias is worth more than one wrap mirror, so
         * skip any that would overlap it.
         *
         * Guest addresses, not host: mirror m covers guest
         * (m + 1) * g_memory_size. */
        uint64_t tiled_lo = XBOX_TILED_BASE;
        uint64_t tiled_hi = tiled_lo + xbox_TiledApertureSize();

        for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
            uintptr_t mirror_base = (uintptr_t)g_memory_base +
                                    (uintptr_t)(m + 1) * g_memory_size;
            uint64_t guest_lo = (uint64_t)(m + 1) * g_memory_size;
            uint64_t guest_hi = guest_lo + g_memory_size;

            if (guest_lo < tiled_hi && tiled_lo < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the tiled"
                                " aperture at 0x%08X\n",
                        m + 1, (unsigned)XBOX_TILED_BASE);
                continue;
            }
            /* The same goes for the contiguous window and the device
             * apertures, which are mapped above, before the mirrors. With
             * 128 MB (devkit) the 16th mirror lands on 0x80000000 exactly. */
            if (guest_lo < (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE
                    && XBOX_CONTIG_BASE < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the contiguous"
                                " window at 0x%08X\n",
                        m + 1, (unsigned)XBOX_CONTIG_BASE);
                continue;
            }
            if (guest_lo < (uint64_t)XBOX_FLASH_BASE + XBOX_FLASH_SIZE
                    && XBOX_NV2A_BASE < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the device"
                                " apertures at 0x%08X\n",
                        m + 1, (unsigned)XBOX_NV2A_BASE);
                continue;
            }
            /* Inside the reservation this hands back the slice we are about
             * to use. Outside it nothing is freed: at 128 MB the mirrors run
             * past the span (capped at the contiguous window), and on Linux,
             * which places top-down, the host range above the span is other
             * mappings. Freeing it there unmapped a thread's stack. When the
             * span holds the whole window, layout_map_view releases the slice
             * itself: freeing it here too would unmap it twice, and the
             * second munmap could take out another thread's mapping in the
             * gap. */
            if (!g_span_whole_window
                    && span_holds((LPVOID)mirror_base, g_memory_size))
                VirtualFree((LPVOID)mirror_base, g_memory_size, MEM_RELEASE);
            g_mirror_views[m] = layout_map_view(g_mapping_handle,
                                                g_memory_size,
                                                (LPVOID)mirror_base);
            if (g_mirror_views[m]) {
                mirrors_ok++;
            } else {
                fprintf(stderr, "  Mirror %d: FAILED at %p (error %lu)\n",
                        m + 1, (void *)mirror_base, GetLastError());
            }
        }
        fprintf(stderr, "  RAM mirror: %d/%d views mapped (covers %d MB)\n",
                mirrors_ok, XBOX_NUM_MIRRORS,
                (int)((mirrors_ok + 1) * g_memory_size / (1024 * 1024)));
    }

    /* Guest address space above the mirrors, for titles that ask for a specific
     * high address. RECOMP_EXT_VMA; a no-op without it. Straight after the
     * mirrors, while a fixed host address is still likely to be free. */
    {
        uint64_t mirror_top = (uint64_t)g_memory_size * (1u + XBOX_NUM_MIRRORS);
        uint64_t ext = ext_vma_span(mirror_top);

        /* guest_vmem reserves its range itself, with a plain fixed-address
         * reservation, and only where the host reports it free. Our own hold
         * on that range has to go first: on Windows the 4 GB placeholder
         * window covers it, on POSIX the span above. Nothing happens here
         * with the switch off. */
        if (ext) {
            uintptr_t host = (uintptr_t)(mirror_top + (uint64_t)g_memory_offset);
#if defined(_WIN32)
            if (win_in_window(host, (size_t)ext)) {
                win_split_placeholder(host, (size_t)ext);
                VirtualFree((LPVOID)host, 0, MEM_RELEASE);
            }
#else
            if (g_span_base && host >= (uintptr_t)g_span_base
                    && host + ext <= (uintptr_t)g_span_base + g_span_size)
                VirtualFree((LPVOID)host, (SIZE_T)ext, MEM_RELEASE);
#endif
        }
        guest_vmem_init(g_memory_offset, g_memory_size, mirror_top);
    }

    /*
     * Tiled / write-combined aperture at 0xF0000000.
     *
     * The NV2A exposes physical RAM a second time here and titles render
     * through it. Wreckless's first surface write goes to guest 0xF1954000 --
     * the tiled alias of physical 0x01954000, already inside our RAM -- and
     * faulted because nothing was mapped there.
     *
     * A view of the same section rather than fresh storage: the title writes a
     * surface through the tiled address and reads it back through the normal
     * one, so the two have to be the same bytes. That is the whole reason the
     * RAM lives in a file mapping.
     */
    {
        uintptr_t tiled_native = XBOX_TILED_BASE + g_memory_offset;
        size_t tiled_size = xbox_TiledApertureSize();
        /* A view of the CONTIGUOUS window, not of RAM.
         *
         * On hardware all three -- physical P, 0x80000000+P and 0xF0000000+P
         * -- are one and the same memory. Here they cannot be: the XBE image
         * is loaded at its own VA in the RAM mapping, so aliasing the
         * contiguous window onto RAM would drop a title's pinned physical
         * pools on top of its own code (Halo pins 3.4 MB at 0x61000, which is
         * inside its image). The contiguous window therefore has separate
         * storage, and the question becomes which of the two the tiled
         * aperture should be a view of.
         *
         * It is the contiguous one. A tiled address is a GPU surface address
         * by construction, and GPU surfaces come from
         * MmAllocateContiguousMemory -- so the pairing that has to hold is
         * tiled to contiguous. Against RAM instead, Half-Life 2's loader wrote
         * every decoded video frame through 0xF1C63000 while D3D sampled the
         * texture at 0x81C63000, and the sampler read zeros: 1.8 billion black
         * pixels rasterised, perfectly, from an empty texture.
         */
        if (tiled_size > XBOX_CONTIG_SIZE)
            tiled_size = XBOX_CONTIG_SIZE;
        g_tiled_view = g_contig_mapping
            ? layout_map_view(g_contig_mapping, tiled_size,
                              (LPVOID)tiled_native)
            : NULL;
        if (g_tiled_view) {
            /* Prove the alias rather than assert it. Everything the title
             * renders goes through this window and is read back through the
             * physical address, so if the two are not the same bytes the GPU
             * sees empty buffers and the screen stays black -- with nothing
             * anywhere to say why. One write and one read turns that into a
             * startup line. Only when the contiguous window is where it
             * should be: if it fell back or failed, reading it would fault. */
            if (g_contig_memory !=
                    (void *)(uintptr_t)(XBOX_CONTIG_BASE + g_memory_offset)) {
                fprintf(stderr, "  WARNING: tiled aperture alias not checked:"
                        " contiguous window is not mapped\n");
            } else {
                volatile uint32_t *via_tiled =
                    (volatile uint32_t *)((uintptr_t)(XBOX_TILED_BASE + 0x1000)
                                          + g_memory_offset);
                volatile uint32_t *via_contig =
                    (volatile uint32_t *)((uintptr_t)(XBOX_CONTIG_BASE + 0x1000)
                                          + g_memory_offset);
                uint32_t saved = *via_contig;

                *via_tiled = 0xA5C30F17u;
                if (*via_contig != 0xA5C30F17u)
                    fprintf(stderr, "  WARNING: tiled aperture does NOT alias"
                            " the contiguous window (wrote A5C30F17, read"
                            " %08X) -- the GPU will sample empty textures\n",
                            *via_contig);
                else
                    fprintf(stderr, "  Tiled aperture alias verified"
                            " (tiled 0x%08X == contiguous 0x%08X)\n",
                            XBOX_TILED_BASE, XBOX_CONTIG_BASE);
                *via_contig = saved;
            }
            fprintf(stderr, "  Tiled aperture: %u MB at Xbox VA 0x%08X"
                    " (aliases the contiguous window)\n",
                    (unsigned)(g_memory_size / (1024 * 1024)),
                    XBOX_TILED_BASE);
        } else {
            fprintf(stderr, "  WARNING: tiled aperture at 0x%08X failed"
                    " (error %lu); rendering writes will fault\n",
                    XBOX_TILED_BASE, GetLastError());
        }
    }

#if defined(_WIN32)
    if (g_win_window_size)
        win_settle_placeholders();
#endif
    xbox_WatchInit();
    fprintf(stderr, "xbox_MemoryLayoutInit: complete\n");
    return TRUE;
}

/*
 * Make every RAM mirror read-only, for finding writes that reach low memory
 * through an alias.
 *
 * Xbox RAM is visible at 28 virtual addresses that alias the same pages, so a
 * store to 0x04000004 changes Xbox VA 4 without ever touching VA 4. Both a
 * page-protection watchpoint and a DR0 hardware watchpoint on VA 4 therefore
 * report nothing while the memory demonstrably changes -- which is exactly
 * what happened chasing Halo's fs:[4] corruption.
 *
 * Debug aid, not part of normal startup: a title that legitimately writes
 * through a mirror will fault here too, and the fault address names the alias
 * and the code.
 */
void xbox_ProtectMirrorsForDebug(void)
{
    int n = 0;
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        DWORD old;
        if (g_mirror_views[m] &&
            VirtualProtect(g_mirror_views[m], g_memory_size,
                           PAGE_READONLY, &old)) {
            n++;
        }
    }
    fprintf(stderr, "  Mirrors: %d/%d made read-only (debug)\n",
            n, XBOX_NUM_MIRRORS);
}

void xbox_MemoryLayoutShutdown(void)
{
    if (g_kernel_memory) {
        VirtualFree(g_kernel_memory, 0, MEM_RELEASE);
        g_kernel_memory = NULL;
    }
    if (g_nv2a_ack_thread) {
        InterlockedExchange(&g_nv2a_ack_stop, 1);
        WaitForSingleObject(g_nv2a_ack_thread, 1000);
        {
            /* det.pipe's render half may still be drawing from guest memory
             * (nv2a_pb_scan.c): end it before the memory goes, and leave the
             * memory mapped (a leak at exit) when it did not end. */
            extern int nv2a_pb_pipe_shutdown(void);
            if (!nv2a_pb_pipe_shutdown())
                return;
        }
        if (g_nv2a_kick_thread) {
            WaitForSingleObject(g_nv2a_kick_thread, 1000);
            CloseHandle(g_nv2a_kick_thread);
            g_nv2a_kick_thread = NULL;
        }
        CloseHandle(g_nv2a_ack_thread);
        g_nv2a_ack_thread = NULL;
    }
    if (g_nv2a_memory) {
        VirtualFree(g_nv2a_memory, 0, MEM_RELEASE);
        g_nv2a_memory = NULL;
    }
    /* Unmap mirror views first */
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        if (g_mirror_views[m]) {
            UnmapViewOfFile(g_mirror_views[m]);
            g_mirror_views[m] = NULL;
        }
    }
    /* Unmap base view */
    if (g_memory_base) {
        UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
        g_memory_size = 0;
    }
    /* The apertures. Left mapped, a second init cannot place them: the first
     * run still owns 0x80000000, 0xFD000000, 0xFE800000, 0xFF000000 and the
     * tiled alias, and every one of those comes back as "failed" while init
     * still returns TRUE because they are best-effort. The result is a layout
     * that looks initialised and has no device apertures at all. */
    if (g_tiled_view) {
        UnmapViewOfFile(g_tiled_view);
        g_tiled_view = NULL;
    }
    if (g_contig_memory) {
#if defined(_WIN32)
        /* Usually a view of g_contig_mapping, which VirtualFree cannot
         * release. Committed memory only when that view failed. */
        if (!UnmapViewOfFile(g_contig_memory))
#endif
        VirtualFree(g_contig_memory, 0, MEM_RELEASE);
        g_contig_memory = NULL;
    }
    /* On every host: the POSIX shim backs it with an shm or memfd descriptor
     * (a Mach memory entry on iOS), and left open each init/shutdown cycle
     * kept another 64 MB object and descriptor alive. */
    if (g_contig_mapping) {
        CloseHandle(g_contig_mapping);
        g_contig_mapping = NULL;
    }
    if (g_mcpx_memory) {
        VirtualFree(g_mcpx_memory, 0, MEM_RELEASE);
        g_mcpx_memory = NULL;
    }
    /* xbox_MmioRead/Write route by this; a second init re-arms it. */
    g_apu_mmio_trapped = 0;
    if (g_flash_memory) {
        VirtualFree(g_flash_memory, 0, MEM_RELEASE);
        g_flash_memory = NULL;
    }

    /* Close file mapping handle */
    if (g_mapping_handle) {
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
    }

    guest_vmem_shutdown();

    /* Whatever is left of the base+mirrors reservation. The views carved out
     * of it are already unmapped above; this releases the range itself. */
    if (g_span_base) {
        VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
        g_span_base = NULL;
        g_span_size = 0;
        g_span_whole_window = 0;
    }
    /* An early window that layout init never adopted (init failed first). */
    if (g_early_window) {
        VirtualFree(g_early_window, (size_t)1 << 32, MEM_RELEASE);
        g_early_window = NULL;
    }
#if defined(_WIN32)
    /* The rest of the Windows guest window: the leftover placeholders and
     * reservations between the windows released above. */
    if (g_win_window_size)
        win_release_window();
#endif
    fprintf(stderr, "xbox_MemoryLayoutShutdown: released\n");
}

/* Bump allocator for pure address-space reservations, above RAM.
 *
 * A MEM_RESERVE costs no memory on real hardware -- it takes address space out
 * of a 4 GB range, not pages out of the 64 MB the console has -- so titles
 * reserve far more than exists and commit a fraction. Satisfying that out of
 * the RAM heap does not work: Half-Life 2 asks for 128 MB and then 200 MB, and
 * clamping those to what the heap can back left it sub-allocating across a
 * range it believed it owned, walking past the top of RAM and aliasing low
 * memory through the mirrors.
 *
 * So reservations come from the mapped space *above* RAM instead. Those pages
 * are already backed and distinct, nothing else hands them out, and a commit
 * inside one is a no-op because it is real memory already.
 *
 * Returns 0 when the mapping is no larger than RAM -- the default for titles
 * that never call xbox_SetMapSize -- which leaves the old behaviour untouched.
 * When section paging grew the map, the heap stops at g_xbox_heap_cap and
 * reservations start there, so the two never share a page.
 *
 * ponytail: a bump allocator with no free. A reservation is address space, the
 * range is large, and a title that reserves and releases repeatedly would need
 * a real allocator; none has yet.
 */
static uint32_t g_reserve_next;

uint32_t xbox_ReserveAlloc(uint32_t size, uint32_t align)
{
    uint32_t base;

    if (g_memory_size <= g_xbox_total_ram || size == 0)
        return 0;
    if (!align)
        align = 4096;
    if (!g_reserve_next)
        g_reserve_next = g_xbox_heap_cap > g_xbox_total_ram
                       ? g_xbox_heap_cap : (uint32_t)g_xbox_total_ram;
    else if (g_reserve_next < g_xbox_heap_cap)
        g_reserve_next = g_xbox_heap_cap;

    base = (g_reserve_next + align - 1) & ~(align - 1);
    if ((size_t)base + size > g_memory_size)
        return 0;
    g_reserve_next = base + size;
    return base;
}

BOOL xbox_IsXboxAddress(uintptr_t address)
{
    return (address >= XBOX_BASE_ADDRESS &&
            address < XBOX_BASE_ADDRESS + g_memory_size);
}

void *xbox_GetMemoryBase(void)
{
    return g_memory_base;
}

const volatile uint8_t *xbox_Nv2aAperture(void)
{
    return (const volatile uint8_t *)g_nv2a_memory;
}

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return g_memory_offset;
}

/* ── Guest page protection ─────────────────────────────────
 * A title changes guest page protection with NtProtectVirtualMemory and
 * MmSetAddressProtect, and the protection outlives the memory: on the
 * console, decommitted or released pages come back with fresh protection,
 * but here the heap hands freed memory out again and zeroes it. Two things
 * make that crash here where the console does not:
 *
 * - The host page can be larger than the guest's 4 KB (16 KB on Apple
 *   silicon). JSRF makes a 480-byte table read-only; the host protected the
 *   whole 16 KB around it, and the next heap block in that page faulted when
 *   NtAllocateVirtualMemory zeroed it. So each guest page keeps its own
 *   protection here, and a host page gets the most permissive protection of
 *   the guest pages in it. A guest page the host cannot protect alone keeps
 *   its neighbours' access; a title never relies on the fault, since a fault
 *   on the console is a crash.
 * - Freed memory keeps its protection. The heap and the contiguous arena
 *   make a block's pages read/write again when it is freed, and NtFree when
 *   it decommits, as the console's page tables are for that memory.
 *
 * Both tables are made the first time a title takes access away, so a
 * title that never does pays no system call. 1 MB each: one byte per 4 KB
 * of the 32-bit guest space. */
#define GUEST_PAGES (1u << 20)
static uint8_t *g_guest_prot;           /* the title's base protection, 0: never set */
static uint8_t *g_host_restrict;        /* per host page: 0 read/write, 1 read-only, 2 no access */
static SRWLOCK g_guest_prot_lock = SRWLOCK_INIT;

static uint32_t guest_host_page(void)
{
    static uint32_t page;
    if (!page) {
#if defined(_WIN32)
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        page = si.dwPageSize;
#else
        long n = sysconf(_SC_PAGESIZE);
        page = n > 0 ? (uint32_t)n : 4096u;
#endif
        if (page < 4096u)
            page = 4096u;
    }
    return page;
}

/* How much a guest protection takes away: 0 nothing, 1 write, 2 all.
 * Only the base protection counts. The cache attributes (PAGE_NOCACHE,
 * PAGE_WRITECOMBINE, which D3D sets on vertex buffers) mean nothing for host
 * memory, and neither does execute, since the host never runs guest bytes.
 * Write-copy is plain read/write: copy-on-write on the shared RAM view would
 * split it from its mirrors. No base protection at all is read/write, as in
 * xbox_protect_to_win32. */
static int guest_prot_restrict(uint32_t base)
{
    if (!base || (base & 0xCCu))        /* READWRITE, WRITECOPY, EXECUTE_READWRITE, EXECUTE_WRITECOPY */
        return 0;
    if (base & 0x32u)                   /* READONLY, EXECUTE, EXECUTE_READ */
        return 1;
    return 2;                           /* NOACCESS */
}

/* Re-derive the host protection of the host pages over guest pages
 * [first, last) and apply it where it changed, a run at a time. Caller holds
 * g_guest_prot_lock. Returns 0 if the host refused. */
static int guest_prot_apply(uint32_t first, uint32_t last)
{
    static const DWORD host[3] = { PAGE_READWRITE, PAGE_READONLY, PAGE_NOACCESS };
    uint32_t per = guest_host_page() >> 12;     /* guest pages per host page */
    uint32_t h = first / per, hend = (last + per - 1) / per, run = 0, run_r = 0;
    int ok = 1;

    for (; h <= hend; h++) {
        uint32_t r = 3;                         /* ends the last run */
        if (h < hend) {
            r = 2;
            for (uint32_t g = h * per; g < (h + 1) * per; g++) {
                uint32_t gr = guest_prot_restrict(g_guest_prot[g]);
                if (gr < r)
                    r = gr;
            }
            if (r == g_host_restrict[h])
                r = 3;                          /* unchanged: no call */
        }
        if (run && r != run_r) {
            uint32_t start = h - run;
            DWORD old;
            if (!VirtualProtect((void *)((uintptr_t)start * per * 4096u + g_memory_offset),
                                (SIZE_T)run * per * 4096u, host[run_r], &old))
                ok = 0;
            else
                memset(&g_host_restrict[start], (int)run_r, run);
            run = 0;
        }
        if (r < 3) {
            run_r = r;
            run++;
        }
    }
    return ok;
}

int xbox_GuestProtect(uint32_t va, uint32_t size, uint32_t xbox_protect,
                      uint32_t *old_protect)
{
    uint32_t base = xbox_protect & 0xFFu;
    uint32_t first = va >> 12;
    uint64_t end = ((uint64_t)va + size + 0xFFFu) >> 12;
    int ok = 1;

    if (!base)
        base = PAGE_READWRITE;
    if (end > GUEST_PAGES)
        end = GUEST_PAGES;
    AcquireSRWLockExclusive(&g_guest_prot_lock);
    if (!g_guest_prot && guest_prot_restrict(base)) {
        uint8_t *p = calloc(GUEST_PAGES, 1), *h = calloc(GUEST_PAGES, 1);
        if (p && h) {
            g_host_restrict = h;
            __atomic_store_n(&g_guest_prot, p, __ATOMIC_RELEASE);
        } else {
            free(p);
            free(h);
        }
    }
    if (old_protect)
        *old_protect = g_guest_prot && first < end && g_guest_prot[first]
                     ? g_guest_prot[first] : PAGE_READWRITE;
    /* No tables: nothing was ever taken away and nothing is now, so every
     * host page is already read/write. */
    if (g_guest_prot && first < end) {
        memset(&g_guest_prot[first], (int)base, (size_t)(end - first));
        ok = guest_prot_apply(first, (uint32_t)end);
    }
    ReleaseSRWLockExclusive(&g_guest_prot_lock);
    return ok;
}

void xbox_GuestUnprotect(uint32_t va, uint32_t size)
{
    uint32_t first = va >> 12, g;
    uint64_t end = ((uint64_t)va + size + 0xFFFu) >> 12;

    if (!__atomic_load_n(&g_guest_prot, __ATOMIC_ACQUIRE) || !size)
        return;
    if (end > GUEST_PAGES)
        end = GUEST_PAGES;
    AcquireSRWLockExclusive(&g_guest_prot_lock);
    /* Most freed memory was never protected: only call the host when some
     * page of it was. */
    for (g = first; g < end && !guest_prot_restrict(g_guest_prot[g]); g++)
        ;
    if (first < end)
        memset(&g_guest_prot[first], 0, (size_t)(end - first));
    if (g < end)
        guest_prot_apply(first, (uint32_t)end);
    ReleaseSRWLockExclusive(&g_guest_prot_lock);
}

/* ── Dynamic heap allocator ────────────────────────────────
 *
 * Simple bump allocator for MmAllocateContiguousMemory and similar.
 * Returns Xbox VAs within the mapped region so MEM32() works correctly.
 * No free support (bump-only for now).
 */
/* Not a static initializer: the heap base is only known once the image is
 * loaded (xbox_heap_reset_base, from xbox_MemoryLayoutInit). */
static uint32_t g_heap_next = 0;

static void xbox_heap_reset_base(void)
{
    g_heap_next = XBOX_HEAP_BASE;
}

static int g_heap_alloc_count = 0;

/* Block table backing xbox_HeapFree. A bump pointer alone never reclaims,
 * which is fine for a title that allocates once and fatal for a debug build
 * that churns. Flat array rather than an intrusive list: allocations come back
 * in bump order, so index order is address order and coalescing is a
 * neighbour check. */
#define XBOX_HEAP_MAX_BLOCKS 65536
/* req only feeds the exhaustion report: what was asked for, since a reused
 * block can be far larger. `named`: MmGetPhysicalAddress was given an address
 * inside this live block (xbox_PhysNoteRamName); cleared whenever the block is
 * handed out or freed. */
static struct { uint32_t addr; uint32_t size; uint32_t req; uint8_t free; uint8_t named; }
    g_heap_blocks[XBOX_HEAP_MAX_BLOCKS];
static int g_heap_block_count = 0;

/* Guest threads allocate at once (audio, movie and streaming threads next to
 * the main one), and the table above is shared state. */
static SRWLOCK g_heap_lock = SRWLOCK_INIT;

/* RECOMP_HEAP_RECLAIM: give memory back properly.
 *
 * Reuse below hands a whole freed block to whatever asks next, however small,
 * and freeing skips over the empty slots that merging leaves behind, so a
 * title that allocates and frees a lot drains the heap far faster than it
 * uses it. Fixing that changes which address every later allocation gets, in
 * every title that ever frees, so it is off unless asked for. A game that
 * needs it turns it on through its env defaults, so "0" must mean off for an
 * A/B run against that default. Read once: the heap is hit constantly and the
 * answer does not change. */
int xbox_HeapReclaimEnabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = recomp_env(RENV_HEAP_RECLAIM);
        on = v && *v && strcmp(v, "0") != 0;
    }
    return on;
}

/* Insert a free block at index `at`, keeping address order. Reuses an empty
 * slot (size 0, left behind by coalescing) when one is already there. */
static int heap_insert_free(int at, uint32_t addr, uint32_t size)
{
    if (!(at < g_heap_block_count && g_heap_blocks[at].size == 0)) {
        if (g_heap_block_count >= XBOX_HEAP_MAX_BLOCKS)
            return 0;
        memmove(&g_heap_blocks[at + 1], &g_heap_blocks[at],
                (size_t)(g_heap_block_count - at) * sizeof g_heap_blocks[0]);
        g_heap_block_count++;
    }
    g_heap_blocks[at].addr = addr;
    g_heap_blocks[at].size = size;
    g_heap_blocks[at].free = 1; g_heap_blocks[at].named = 0;
    /* The empty slots after a reused one kept addresses from inside the block
     * that was carved, which can be below `addr` now. Left there they break
     * the address order heap_block_at searches by: DOAX's replayed movie ring
     * sat at the front of such a block, lookups in its second half found the
     * free remainder (not named), and the APU read those pages from the
     * window instead of the RAM the title wrote. */
    for (int j = at + 1; j < g_heap_block_count && g_heap_blocks[j].size == 0 &&
                         g_heap_blocks[j].addr < addr; j++)
        g_heap_blocks[j].addr = addr;
    return 1;
}

/* Take exactly `size` bytes, aligned, out of free block `i`; what is left in
 * front of and behind the piece stays free. Returns 0 when the block has no
 * room for them. Caller holds g_heap_lock. */
static uint32_t heap_carve_block(int i, uint32_t size, uint32_t alignment)
{
    uint32_t a, start, end, front, back;
    if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size)
        return 0;
    a = g_heap_blocks[i].addr;
    start = (a + alignment - 1) & ~(alignment - 1);
    end = a + g_heap_blocks[i].size;
    if (start + size > end || start + size < start)
        return 0;   /* not enough room once aligned */
    front = start - a;
    back = end - (start + size);
    if (front && !heap_insert_free(i, a, front))
        return 0;   /* table full: leave this block alone */
    if (front)
        i++;        /* the taken piece moved up one slot */
    g_heap_blocks[i].addr = start;
    g_heap_blocks[i].size = size;
    g_heap_blocks[i].req = size;
    g_heap_blocks[i].free = 0; g_heap_blocks[i].named = 0;
    if (back && !heap_insert_free(i + 1, start + size, back))
        g_heap_blocks[i].size += back;   /* table full: keep it attached */
    memset((void *)((uintptr_t)start + g_memory_offset), 0, size);
    return start;
}

/* The same, out of the first free block that has room. */
static uint32_t heap_carve_free(uint32_t size, uint32_t alignment)
{
    for (int i = 0; i < g_heap_block_count; i++) {
        uint32_t r = heap_carve_block(i, size, alignment);
        if (r)
            return r;
    }
    return 0;
}

/*
 * Simulated stacks for spawned threads.
 *
 * The main thread owns the top of the XBOX_STACK region and grows down; worker
 * stacks are carved from the bottom upward so the two cannot meet until the
 * whole 8 MB is gone. Xbox VAs, not host memory: recompiled code addresses its
 * stack through MEM32() like any other Xbox pointer.
 */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

#define XBOX_THREAD_STACK_SIZE  (512 * 1024)
/* Live workers at once. The console has no such limit, only memory; this one
 * catches runaway thread creation, and a title past it stops with a message
 * (kernel_bridge.c). Eight was too few for an engine with a pool of I/O and
 * streaming workers (ten alive at boot). */
#define XBOX_MAX_THREAD_STACKS  32

static int g_thread_stacks_used = 0;

void xbox_ThreadStackCounts(int *live, int *cap)
{
    *live = g_thread_stacks_used;
    *cap = XBOX_MAX_THREAD_STACKS;
}

/* A TIB and TLS block for a newly spawned guest thread.
 *
 * A TIB is per-thread on the console and was per-process here: one address,
 * 0x1000, for everyone. Two things live in it that must not be shared. fs:[0]
 * is the SEH chain head, so two threads unwinding at once walk each other's
 * frames. fs:[4] points at the image's TLS block, whose slot 0 is the CRT's
 * per-thread data -- errno, the locale, and the bookkeeping _lock() uses to
 * decide who owns which lock.
 *
 * Half-Life 2 deadlocked on the last of those: two threads inside _lock(),
 * each holding the CRT lock the other was waiting for, because "which thread
 * am I" was a single shared answer.
 *
 * The new block is a copy of the template the loader built, so a thread starts
 * with the image's initialised thread-local data rather than zeros, and its
 * own per-thread structure behind slot 0.
 * An image without TLS still gets the TIB, for the SEH chain and the thread
 * object at fs:[0x28]: workers sharing the main TIB all read the main
 * thread's id (tests/kernel_thread_ids).
 */
uint32_t xbox_AllocThreadTib(void)
{
    /* XBOX_VA is scoped to the loader; the same arithmetic, spelled here. */
    #define TIB_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
    const uint32_t tib_size = 0x40;
    uint32_t tib, block, thread_data, total;

    /* No TLS to copy, but a TIB of its own all the same: the SEH chain and
     * fs:[0x28], the thread object GetCurrentThreadId reads the id from, are
     * per-thread whatever the image has. fs:[4] keeps the main thread's
     * (there is no TLS block to point it at). */
    if (!g_tls_total) {
        tib = xbox_HeapAlloc(tib_size, 16);
        if (!tib)
            return 0;
        memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), tib_size);
        *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain */
        *(uint32_t *)TIB_VA(tib + 0x18) = tib;           /* NtTib.Self    */
        return tib;
    }

    total = g_tls_total;
    tib = xbox_HeapAlloc(tib_size + total + g_tls_thread_size, 16);
    if (!tib)
        return 0;
    block       = tib + tib_size;
    thread_data = block + total;

    /* The TIB itself, copied so stack bounds and the fields the title filled
     * in are inherited, then the three that must not be. */
    memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), tib_size);
    memcpy(TIB_VA(block), TIB_VA(g_tls_template_va), total);
    memset(TIB_VA(thread_data), 0, g_tls_thread_size);

    *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain    */
    *(uint32_t *)TIB_VA(block)      = thread_data;   /* slot 0           */
    *(uint32_t *)TIB_VA(tib + 0x04) = block + total; /* fs:[4], see above*/
    /* NtTib.Self: code that reaches the TIB through fs:[0x18] must find this
     * thread's, not the main thread's SEH head and thread object. */
    *(uint32_t *)TIB_VA(tib + 0x18) = tib;
    /* KPCR.Irql is this thread's level, not the main thread's at the copy:
     * it is only rewritten when the level changes, so a thread that never
     * raises kept a raised level and CRT checks at fs:[0x24] bug-checked. */
    *(uint8_t  *)TIB_VA(tib + 0x24) = (uint8_t)xbox_IrqlCurrent();

    return tib;
    #undef TIB_VA
}

uint32_t xbox_AllocThreadStack(void)
{
    uint32_t base;

    if (g_thread_stacks_used >= XBOX_MAX_THREAD_STACKS) {
        return 0;
    }

    /* From the heap, not from XBOX_STACK_BASE.
     *
     * The stack region begins at 0x00780000, which is fine only while the
     * title's image ends below that. Half-Life 2's image runs to 0x009B68C0,
     * so the first thread stack (0x00780000..0x00800000) landed inside its
     * .rdata and .data: the worker spawned during engine init wrote its
     * frames over the game's own static data. Nothing faults -- the pages are
     * mapped and writable -- so it shows up later as globals that were
     * correct when written and wrong when read.
     *
     * The heap already starts above the image and knows how big it is, so
     * taking slices from it is correct for any image size instead of only
     * for small ones.
     */
    base = xbox_HeapAlloc(XBOX_THREAD_STACK_SIZE, 4096);
    if (!base)
        return 0;
    g_thread_stacks_used++;

    /* Top of the slice, 16-byte aligned, growing down. */
    return base + XBOX_THREAD_STACK_SIZE - 16;
}

/* Give a worker's stack back when the worker ends.
 *
 * The counter used to only ever go up, so a title that creates and destroys
 * threads ran the pool dry no matter how few were alive at once. The Xbox
 * Dashboard spawns one worker per ambient WAV and terminates it before loading
 * the next; after XBOX_MAX_THREAD_STACKS files the pool was empty and
 * PsCreateSystemThreadEx fell back to running the worker inline. That fallback
 * is a deadlock here rather than a slowdown: the worker ran to completion
 * before the caller reached its wait, so the main thread then waited forever on
 * events whose only signaller had already finished. It looked like an audio
 * hang, three layers away from the cause.
 *
 * Takes the value AllocThreadStack returned, so callers never do the arithmetic.
 */
void xbox_FreeThreadStack(uint32_t stack_top)
{
    if (!stack_top)
        return;
    xbox_HeapFree(stack_top + 16 - XBOX_THREAD_STACK_SIZE);
    if (g_thread_stacks_used > 0)
        g_thread_stacks_used--;
}

/* Page allocator over the contiguous window mapped at XBOX_CONTIG_BASE.
 *
 * MmAllocateContiguousMemory hands back physical memory, and on Xbox physical
 * page P is visible at 0x80000000 + P. Drivers rely on that being an exact
 * round trip: Xbox D3D writes its pushbuffer position to the NV2A as
 * `VA & 0x0FFFFFFF` and reads the GPU's position back as `GET | 0x80000000`,
 * then compares the two. That holds for any address in this window and for
 * nothing in the general heap, whose position depends on what the title
 * reserved first -- Half-Life 2 reserves 128 MB and then 200 MB before D3D
 * allocates its pushbuffer, which put the buffer at 0x15782000 and left the
 * engine comparing 0x857844C0 against it forever.
 *
 * This was a bump allocator on the theory that contiguous blocks are
 * framebuffers and pushbuffers, allocated once. They are also every texture
 * and vertex buffer a D3D title creates, and those come and go with the scene:
 * a title may free and reallocate them as each texture pack loads, and with
 * nothing reclaimed the 64 MB window ran out at about 119 s into one
 * title's run. MmFreeContiguousMemory meanwhile passed the address to
 * xbox_HeapFree, which never matched it.
 *
 * Now a first-fit page allocator: one byte of state per 4 KB page, plus the
 * length of each allocation at its first page. 16,384 pages, so a linear scan
 * is cheap next to the memset every allocation already does. Honours the
 * alignment and the physical [lowest, highest] range of
 * MmAllocateContiguousMemoryEx. XBOX_GPU_INSTANCE_DEFAULT stays carved off the
 * top for the GPU-instance bridge.
 *
 * Locked: textures are created from loader threads as well as the main one. */
#define CONTIG_PAGE       4096u
#define CONTIG_PAGES      (XBOX_CONTIG_SIZE / CONTIG_PAGE)
#define CONTIG_USABLE     ((XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT) / CONTIG_PAGE)

/* The last megabyte below 16 MB is kept for requests that must sit there.
 *
 * Some buffers have to be below 16 MB because the GPU addresses them with a
 * 24-bit offset. XDK D3D's EndVisibilityTest allocates its report pages with
 * MmAllocateContiguousMemoryEx(0x1000, 0, 0xFFFFFF, ...), the first time each
 * page of 256 tests is used. The console kernel fills contiguous memory from
 * the top, so low memory is still free when that call comes. This arena fills
 * it from the bottom, so a few minutes into one title the low 16 MB was full (26 MB
 * in use, all of it starting at 0). Every report-page call failed, 700 to 1,900
 * times a run, EndVisibilityTest returned E_OUTOFMEMORY, and
 * GetVisibilityTestResult read its results through a NULL page.
 *
 * Allocating from the top would match the console, but it would move every
 * surface and buffer the logs and tools name by address (a title's back
 * buffers, for one). Keeping one megabyte back
 * changes nothing that is placed below 15 MB. A request whose range ends
 * below 16 MB can use the reserve; any other request skips it. */
#define CONTIG_LOW_RESERVE_START ((15u << 20) / CONTIG_PAGE)
#define CONTIG_LOW_RESERVE_END   ((16u << 20) / CONTIG_PAGE)

/* Physical page 0 is never handed out. The real kernel keeps it, and the
 * XDK's USB stack relies on that: XPP carves its host controller structures
 * from a private 0xFE0-byte arena ending at 0x80001000, with no allocation
 * call at all. Handing that page to the
 * title's first MmAllocateContiguousMemory -- XAPI's launch data page --
 * let whichever wrote last win, and the pad enumerated or not depending on
 * timing. Page 0 starts marked CONTIG_RESERVED: no allocation, claim or
 * range request (lowest=0 included) gets it, and the page map still reports
 * it as window memory, which is what a device resolving XPP's physical
 * addresses needs. */
#define CONTIG_RESERVED   2u

static uint8_t  g_contig_used[CONTIG_PAGES] = { CONTIG_RESERVED };
                                               /* 1 = page belongs to a block */
static uint32_t g_contig_len[CONTIG_PAGES];    /* pages, at a block's first page */
static uint32_t g_contig_pages_in_use;
static uint32_t g_contig_high = CONTIG_PAGE;   /* high-water mark, bytes */
static uint32_t g_contig_first_free = 1;       /* no free page below this */
static uint32_t g_contig_allocs, g_contig_frees;
static uint32_t g_contig_peak_pages;
static DWORD    g_contig_t0;
static volatile LONG g_contig_lock;

static void contig_lock(void)
{
    while (InterlockedCompareExchange(&g_contig_lock, 1, 0) != 0)
        SwitchToThread();
}

static void contig_unlock(void)
{
    InterlockedExchange(&g_contig_lock, 0);
}

/* Usage over time, at most a line per 2 MB of movement or per 1024 calls --
 * enough to see the arena breathe without a line per texture. Lock held. */
static void contig_report(const char *what, uint32_t va, uint32_t pages)
{
    static uint32_t last_pages, ops;
    uint32_t delta = g_contig_pages_in_use > last_pages
                   ? g_contig_pages_in_use - last_pages
                   : last_pages - g_contig_pages_in_use;

    if (!g_contig_t0)
        g_contig_t0 = GetTickCount();
    if (++ops > 16 && delta < 512 && (ops & 1023) != 0)
        return;
    last_pages = g_contig_pages_in_use;
    fprintf(stderr, "  [CONTIG] t=%.1fs %s 0x%08X %u KB: in use %u KB, "
            "peak %u KB, high-water %u KB (allocs=%u frees=%u)\n",
            (GetTickCount() - g_contig_t0) / 1000.0, what, va,
            pages * (CONTIG_PAGE / 1024),
            g_contig_pages_in_use * (CONTIG_PAGE / 1024),
            g_contig_peak_pages * (CONTIG_PAGE / 1024),
            g_contig_high / 1024, g_contig_allocs, g_contig_frees);
    fflush(stderr);
}

static void contig_take(uint32_t first, uint32_t n)
{
    uint32_t end = (first + n) * CONTIG_PAGE;

    memset(&g_contig_used[first], 1, n);
    g_contig_len[first] = n;
    g_contig_pages_in_use += n;
    if (g_contig_pages_in_use > g_contig_peak_pages)
        g_contig_peak_pages = g_contig_pages_in_use;
    if (end > g_contig_high)
        g_contig_high = end;
    while (g_contig_first_free < CONTIG_PAGES
           && g_contig_used[g_contig_first_free])
        g_contig_first_free++;
}

/* Image pages MmGetPhysicalAddress has named (see the definition below). */
static volatile uint8_t g_phys_image_named[CONTIG_PAGES];

/* Whether page q may start or extend a new block.
 *
 * The first pass keeps out of the loaded image's physical range. Here the
 * window and the RAM the image sits in are separate storage, so a block
 * placed at an image page gives one physical number two meanings, and a
 * device model holding only the number has to guess. The guesses were wrong
 * more than once:
 * - Darkwatch's XPP: a 1200 KB block at 0x0045C000 covered its .data
 *   control-transfer buffer (0x004C20D4), its OHCI descriptors, allocated
 *   inside the block, resolved to the image and read back zero, and the pad
 *   never enumerated.
 * - Jet Set Radio Future: the second framebuffer at window 0x8011C000 got
 *   the page of DirectSound's zero buffer (0x001A77B0, in DSOUND), and after
 *   a render-scale change wrote the framebuffer back the APU played pixels
 *   into every mixbin.
 * The console never has the overlap: its kernel keeps the image's pages out
 * of the pool. So this is the default; RECOMP_CONTIG_AVOID_IMAGE=0 (or off,
 * false, no) restores the old bottom-up fill through the image exactly, for
 * an A/B. Any other value keeps it on: with the default on, a stray "on" or
 * "true" read as a number would have turned the fix off.
 *
 * The second pass allows image pages, because an image whose sections run
 * past 48 MB (BLiNX 2: 73 sections, all resident here, where the console
 * loads them on demand) leaves too little window above it. Even then it
 * never takes a page the title has already named through
 * MmGetPhysicalAddress: that number is the image's for good. A page named
 * after a block took it is still shared, and xbox_PhysNoteRamName reports
 * it. */
static int contig_avoid_image(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = recomp_env(RENV_CONTIG_AVOID_IMAGE);
        int c = v ? tolower((unsigned char)v[0]) : 0;
        on = !(c == '0' || c == 'f' || c == 'n'
               || (c == 'o' && tolower((unsigned char)v[1]) == 'f'));
    }
    return on;
}

static int contig_in_image(uint32_t q)
{
    return g_xbox_image_hi
        && q >= g_xbox_image_lo / CONTIG_PAGE
        && q < (g_xbox_image_hi + CONTIG_PAGE - 1) / CONTIG_PAGE;
}

/* The first page past the image: where the first pass resumes instead of
 * testing every image page (12,000 of them for BLiNX 2) on each call. */
static uint32_t contig_image_end(void)
{
    return (g_xbox_image_hi + CONTIG_PAGE - 1) / CONTIG_PAGE;
}

/* With the switch off the named-page refusal goes too, so =0 is the old
 * order bit for bit. */
static int contig_page_free(uint32_t q, int avoid_image)
{
    if (g_contig_used[q])
        return 0;
    if (!contig_in_image(q))
        return 1;
    return !avoid_image && !(contig_avoid_image() && g_phys_image_named[q]);
}

uint32_t xbox_ContiguousAllocEx(uint32_t size, uint32_t alignment,
                                uint32_t phys_lo, uint32_t phys_hi)
{
    uint32_t n, align_pages, lo_page, limit, p, q, pass, result = 0;

    if (alignment < CONTIG_PAGE) alignment = CONTIG_PAGE;
    if (alignment & (alignment - 1)) {            /* round up to a power of 2 */
        uint32_t a = CONTIG_PAGE;
        while (a && a < alignment) a <<= 1;
        alignment = a ? a : 0x80000000u;
    }
    if (size == 0) size = 1;
    n = (uint32_t)(((uint64_t)size + CONTIG_PAGE - 1) / CONTIG_PAGE);
    align_pages = alignment / CONTIG_PAGE;

    /* Physical range -> page range. Highest is inclusive. */
    lo_page = (uint32_t)(((uint64_t)phys_lo + CONTIG_PAGE - 1) / CONTIG_PAGE);
    limit = (uint32_t)(((uint64_t)phys_hi + 1) / CONTIG_PAGE);
    if (limit > CONTIG_USABLE) limit = CONTIG_USABLE;

    contig_lock();
    if (lo_page < g_contig_first_free) lo_page = g_contig_first_free;
    for (pass = contig_avoid_image() ? 0 : 1; pass < 2 && !result; pass++) {
        int avoid = pass == 0;
        p = (lo_page + align_pages - 1) & ~(align_pages - 1);
        while ((uint64_t)p + n <= limit) {
            /* A request free to go above 16 MB steps over the low reserve. */
            if (limit > CONTIG_LOW_RESERVE_END && p < CONTIG_LOW_RESERVE_END
                    && p + n > CONTIG_LOW_RESERVE_START) {
                p = (CONTIG_LOW_RESERVE_END + align_pages - 1) & ~(align_pages - 1);
                continue;
            }
            if (avoid && g_xbox_image_hi && p < contig_image_end()
                    && p + n > g_xbox_image_lo / CONTIG_PAGE) {
                p = (contig_image_end() + align_pages - 1) & ~(align_pages - 1);
                continue;
            }
            for (q = p; q < p + n && contig_page_free(q, avoid); q++)
                ;
            if (q == p + n) {
                contig_take(p, n);
                result = XBOX_CONTIG_BASE + p * CONTIG_PAGE;
                break;
            }
            /* Skip the run that stopped us, then realign. */
            while (q < limit && !contig_page_free(q, avoid))
                q = avoid && contig_in_image(q) ? contig_image_end() : q + 1;
            p = (q + align_pages - 1) & ~(align_pages - 1);
        }
    }
    /* Too big for either side of the low reserve: place it the way the
     * console kernel does, from the top down, which crosses the reserve but
     * leaves the low pages free. Test Drive: Eve of Destruction's memory
     * manager asks for one 50 MB block at boot; with the 1 MB reserve at
     * 15 MB the largest run above it is ~48 MB, the request failed, and the
     * title panicked with "Can't alloc 51200K".
     *
     * Only for a request that could never fit beside the reserve, even in
     * an empty arena (alignment aside). An ordinary request that failed
     * because the arena is full or fragmented stays refused: letting it
     * into 15-16 MB would take the pages the reserve keeps for the
     * low-memory GPU buffers (the EndVisibilityTest out-of-memory it was
     * made for). */
    if (!result && limit > CONTIG_LOW_RESERVE_END && n <= limit) {
        /* The room each side of the reserve has in an empty arena. From
         * the caller's bound, not lo_page: g_contig_first_free moves with
         * the arena's use. Page 0 is never free. */
        uint32_t bottom = (uint32_t)(((uint64_t)phys_lo + CONTIG_PAGE - 1) / CONTIG_PAGE);
        uint32_t below, above = limit - CONTIG_LOW_RESERVE_END;

        if (bottom < 1) bottom = 1;
        below = bottom < CONTIG_LOW_RESERVE_START
                ? CONTIG_LOW_RESERVE_START - bottom : 0;

        p = (limit - n) & ~(align_pages - 1);
        while (n > below && n > above && p >= lo_page) {
            for (q = p; q < p + n && contig_page_free(q, 0); q++)
                ;
            if (q == p + n) {
                contig_take(p, n);
                result = XBOX_CONTIG_BASE + p * CONTIG_PAGE;
                fprintf(stderr, "  [CONTIG] %u KB placed top-down at 0x%08X "
                        "(does not fit beside the low reserve)\n",
                        n * (CONTIG_PAGE / 1024), result);
                fflush(stderr);
                break;
            }
            /* q is the used page that stopped us: retry ending below it. */
            if (q < n + lo_page)
                break;
            p = (q - n) & ~(align_pages - 1);
        }
    }
    if (result) {
        g_contig_allocs++;
        contig_report("alloc", result, n);
    } else {
        uint32_t best = 0, run = 0;
        for (q = 0; q < CONTIG_USABLE; q++) {
            run = g_contig_used[q] ? 0 : run + 1;
            if (run > best) best = run;
        }
        fprintf(stderr, "  [CONTIG] arena exhausted (%u requested, align %u, "
                "phys 0x%08X..0x%08X; %u of %u KB in use, largest free run "
                "%u KB)\n", size, alignment, phys_lo, phys_hi,
                g_contig_pages_in_use * (CONTIG_PAGE / 1024),
                (unsigned)(CONTIG_USABLE * (CONTIG_PAGE / 1024)),
                best * (CONTIG_PAGE / 1024));
        fflush(stderr);
    }
    contig_unlock();

    /* Freed pages keep any protection the title gave them (MmSetAddressProtect):
     * make them writable before zeroing. Callers then apply what they asked for. */
    if (result) {
        DWORD old;
        VirtualProtect((void *)((uintptr_t)result + g_memory_offset),
                       (size_t)n * CONTIG_PAGE, PAGE_READWRITE, &old);
        memset((void *)((uintptr_t)result + g_memory_offset), 0,
               (size_t)n * CONTIG_PAGE);
    }
    return result;
}

uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment)
{
    return xbox_ContiguousAllocEx(size, alignment, 0, 0xFFFFFFFFu);
}

/* A block the caller placed itself (MmAllocateContiguousMemoryEx with a range
 * exactly one allocation wide). Recorded so nothing else is handed the same
 * pages and so the matching free releases them. Pages already in use are
 * left to their owner, since the caller has been given them regardless; each
 * run of pages still free is claimed as its own block, so a partly overlapped
 * placement still keeps the rest from being handed out again. */
void xbox_ContiguousClaim(uint32_t va, uint32_t size)
{
    uint32_t first, n, q, run;

    if (va < XBOX_CONTIG_BASE || size == 0)
        return;
    first = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;
    n = (uint32_t)(((uint64_t)(va & (CONTIG_PAGE - 1)) + size + CONTIG_PAGE - 1)
                   / CONTIG_PAGE);
    if ((uint64_t)first + n > CONTIG_PAGES)
        return;
    contig_lock();
    for (q = first; q < first + n; q += run) {
        if (g_contig_used[q]) { run = 1; continue; }
        for (run = 0; q + run < first + n && !g_contig_used[q + run]; run++)
            ;
        contig_take(q, run);
        g_contig_allocs++;
        contig_report("claim", XBOX_CONTIG_BASE + q * CONTIG_PAGE, run);
    }
    contig_unlock();
}

/* Release a block. Returns 1 if va is the start of one, 0 if this arena never
 * handed it out -- the caller decides whether that is someone else's. */
int xbox_ContiguousFree(uint32_t va)
{
    static int warned;
    uint32_t first, n;

    if (va < XBOX_CONTIG_BASE
            || (uint64_t)va >= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    first = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;

    contig_lock();
    n = (va & (CONTIG_PAGE - 1)) ? 0 : g_contig_len[first];
    if (!n) {
        contig_unlock();
        if (warned++ < 8) {
            fprintf(stderr, "  [CONTIG] free of 0x%08X: not the start of a "
                    "block, ignored\n", va);
            fflush(stderr);
        }
        return 0;
    }
    xbox_GuestUnprotect(va, n * CONTIG_PAGE);
    memset(&g_contig_used[first], 0, n);
    g_contig_len[first] = 0;
    g_contig_pages_in_use -= n;
    if (first < g_contig_first_free)
        g_contig_first_free = first;
    g_contig_frees++;
    contig_report("free", va, n);
    contig_unlock();
    return 1;
}

/* Bytes from va to the end of the block containing it, or 0 if va is not in
 * an allocated block -- the same convention as xbox_HeapBlockSize, and for
 * the same caller, MmQueryAllocationSize. */
uint32_t xbox_ContiguousBlockSize(uint32_t va)
{
    uint32_t page, first, result = 0;

    if (va < XBOX_CONTIG_BASE
            || (uint64_t)va >= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    page = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;
    contig_lock();
    if (g_contig_used[page] == 1) {             /* not the reserved page 0 */
        first = page;
        while (first > 0 && !g_contig_len[first])
            first--;
        result = XBOX_CONTIG_BASE + (first + g_contig_len[first]) * CONTIG_PAGE
               - va;
    }
    contig_unlock();
    return result;
}

/* High-water mark of the window: everything below it was, at some point,
 * memory a MmAllocateContiguousMemory call returned.
 *
 * Lets a caller holding a physical address decide whether it names contiguous
 * memory this runtime allocated. The pushbuffer executor needs exactly that:
 * a surface offset is physical, and only the window makes it addressable.
 * Never decreases, so a freed-and-reused texture stays addressable. */
uint32_t xbox_ContiguousAllocatedBytes(void)
{
    return g_contig_high;
}

/* The in-use map, one byte per 4 KB page of the window: for a device model
 * (the APU) deciding whether a physical address names the window or RAM. */
const volatile uint8_t *xbox_ContiguousPageMap(void)
{
    return g_contig_used;
}

/* Bytes in use right now. */
uint32_t xbox_ContiguousInUseBytes(void)
{
    return g_contig_pages_in_use * CONTIG_PAGE;
}

/* Physical pages below 64 MB that MmGetPhysicalAddress has handed out for a
 * heap address, whose physical number is its virtual address.
 *
 * On the console a physical page is one page of RAM. Here the window and the
 * RAM below 64 MB are separate storage, and the arena above hands out
 * physical numbers that the heap and the image also use. So one number can
 * name two different pages, and a device given only the number cannot tell
 * which the title meant. A title that loads its sound effects and music
 * stream into the heap has DirectSound put each page's MmGetPhysicalAddress
 * into the voice's scatter-gather list; when those numbers fall inside a
 * block the arena has handed out, the APU read the window copy and played
 * whatever the window held there as PCM.
 *
 * MmGetPhysicalAddress is the one moment the runtime sees which copy the title
 * means, so it records RAM names here. Heap pages only: the image, its BSS and
 * the stacks are never freed, so a record there would never clear, and a
 * title's DirectSound voice array can sit at a window address whose number
 * falls inside a large image (see mcpx_apu_phys). The record is kept until the
 * heap frees the page. A window name does not clear it, because D3D names its
 * window pages all the time and the effect buffer in RAM is still live. If one
 * page holds live sound data in both copies, the APU picks RAM; this record
 * cannot tell them apart.
 *
 * Plain byte stores and loads. The APU thread may see a mark a voice-processor
 * pass late (or a cleared one a pass early); the title fills a buffer after
 * naming it and frees it after stopping the voice, so a stale read costs at
 * most one pass of one voice. */
static volatile uint8_t g_phys_ram_named[CONTIG_PAGES];

/* Image pages MmGetPhysicalAddress has handed out, kept apart from the heap
 * record above. (Declared above the arena, which reads it.)
 *
 * The arena keeps blocks off the image's pages (contig_page_free), so for
 * most titles no window page ever has an image page's number and this
 * record decides nothing. It matters where the image is too large for that:
 * the arena's second pass may then place a block inside the image's range,
 * and while RECOMP_CONTIG_AVOID_IMAGE is on it skips every page recorded
 * here (at =0 it takes them, as before). A page the title names only after
 * a block took it is still shared; xbox_PhysNoteRamName reports it, and the
 * APU reads sample data on such a page from the image (mcpx_apu_phys_data).
 * That rule came first (Jet Set Radio Future): DirectSound's
 * buffer of digital zero for the mixbin voices sat at 0x001A77B0, in
 * DSOUND, under the second framebuffer at window 0x8011C000, and after a
 * render-scale change wrote the framebuffer back, the four voices looped
 * 32 samples of pixels into every mixbin. The voice array and other APU
 * structures do not consult it: they are arena blocks, and a window page
 * inside a large image's range is theirs (see mcpx_apu_phys).
 *
 * Never cleared, which is safe only because no image page is ever handed to
 * another owner. On the console XeUnloadSection frees a section's pages and
 * the allocator can give them out again, which would leave the mark naming
 * memory the image no longer holds. Here every section keeps its range for
 * the whole session: by default XeLoadSection and XeUnloadSection only count
 * references, and with section paging (xbe_sections.c) unload drops the
 * charge but keeps the bytes and the VA, and the heap sits above the whole
 * image. If XeUnloadSection ever frees pages, it must clear their marks
 * here. */

/* The heap block holding `va`, live or free, or -1 when none does. Index
 * order is address order (empty slots keep the address they had), so the
 * search finds the last slot starting at or below `va` and steps back over
 * empty ones. Caller holds g_heap_lock (shared is enough). */
static int heap_block_at(uint32_t va)
{
    int lo = 0, hi = g_heap_block_count - 1, at = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (g_heap_blocks[mid].addr <= va) {
            at = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    for (; at >= 0; at--) {
        if (!g_heap_blocks[at].size)
            continue;
        return (uint64_t)va < (uint64_t)g_heap_blocks[at].addr + g_heap_blocks[at].size ? at : -1;
    }
    return -1;
}

void xbox_PhysNoteRamName(uint32_t va)
{
    if (va >= XBOX_HEAP_BASE && va < XBOX_HEAP_TOP && va < XBOX_CONTIG_SIZE) {
        int i;
        g_phys_ram_named[va / CONTIG_PAGE] = 1;
        /* The block too: a page can hold the end of a window buffer and the
         * start of a heap block the title named, and only the block says
         * which bytes the name covers (xbox_PhysRamNamedAt). A byte store
         * under the shared lock: nothing moves the table meanwhile. */
        AcquireSRWLockShared(&g_heap_lock);
        i = heap_block_at(va);
        if (i >= 0 && !g_heap_blocks[i].free)
            g_heap_blocks[i].named = 1;
        ReleaseSRWLockShared(&g_heap_lock);
    } else if (va >= g_xbox_image_lo && va < g_xbox_image_hi
               && va < XBOX_CONTIG_SIZE) {
        uint32_t q = va / CONTIG_PAGE;
        static int reported;
        int shared;

        if (g_phys_image_named[q])
            return;
        /* Under the arena's lock, so a block being placed either sees the
         * mark or is already live here and gets reported. */
        contig_lock();
        g_phys_image_named[q] = 1;
        shared = g_contig_used[q] == 1;
        contig_unlock();
        if (shared && reported++ < 8) {
            fprintf(stderr, "  [CONTIG] image page 0x%08X named while a window "
                    "block holds its number: two owners for one physical "
                    "page\n", q * CONTIG_PAGE);
            fflush(stderr);
        }
    }
}

/* Whether physical byte `pa` is RAM the title named, at byte precision.
 *
 * The page map says a heap page was named; a page is 4 KB and is shared.
 * Def Jam: Fight for NY's six-channel mix buffer is a window allocation
 * whose last 344 bytes share their physical page with a heap block that
 * starts after them and that the title named (MmGetPhysicalAddress), so the
 * page map sent those bytes to RAM: the last 28 frames of every lap of the
 * buffer played whatever RAM held there, a click 20 times a second in the
 * opening scene. Here a named page only counts for the bytes inside a live
 * block that was named. Bytes the heap table does not place in a block keep
 * the page's answer, as before. */
int xbox_PhysRamNamedAt(uint32_t pa)
{
    int i, named;
    if (pa >= XBOX_CONTIG_SIZE || !g_phys_ram_named[pa / CONTIG_PAGE])
        return 0;
    AcquireSRWLockShared(&g_heap_lock);
    i = heap_block_at(pa);
    named = i < 0 || (!g_heap_blocks[i].free && g_heap_blocks[i].named);
    ReleaseSRWLockShared(&g_heap_lock);
    return named;
}

/* A heap page's physical number in the first RAM mirror.
 *
 * The record above cannot settle one case: a live heap block the title named
 * and a live window buffer on the same physical numbers. Whichever copy the
 * APU picks, one of the two plays the other's bytes. In Def Jam: Fight for NY
 * the music stream is a window buffer; a string table 21 KB larger (a
 * translation) moved a named heap page over its numbers, and the stream read
 * RAM for those pages: about 1,300 one-slice gaps a minute in the opening
 * scene, heard as crackling.
 *
 * So the heap is not given those numbers at all. A heap page below 64 MB is
 * named va + the RAM size, which is where the first mirror shows the same
 * bytes; the console's memory controller wraps such an address back onto the
 * page too. The window keeps every number below 64 MB to itself, and each
 * device reads the right copy without a guess: the APU and the OHCI wrap the
 * alias (mcpx_apu_phys, bus_resolve), and the NV2A executor, finding it above
 * the window's high-water mark, reads it as a guest address in the mirror. The
 * OHCI cannot read it there: its bounds check admits RAM only below the mapped
 * size, so without the wrap XAPI's pad report buffer (a heap block) got no
 * reports and Splinter Cell's pad was dead from the first menu. With no
 * first mirror (a map too large for one) or RECOMP_PHYS_RAM_ALIAS=0 the name
 * is the identity and the record above decides, as before. */
uint32_t xbox_PhysRamAlias(void)
{
    static int alias = -1;
    if (alias < 0) {
        const char *e = recomp_env(RENV_PHYS_RAM_ALIAS);
        alias = (e && e[0] == '0' && !e[1]) ? 0 : 1;
        if (alias)
            fprintf(stderr, "  Physical names: heap pages below 64 MB alias"
                            " into the first RAM mirror\n");
    }
    return alias && g_mirror_views[0] && g_memory_size >= XBOX_CONTIG_SIZE &&
           g_memory_size <= 2u * XBOX_CONTIG_SIZE ? (uint32_t)g_memory_size : 0;
}

uint32_t xbox_PhysRamName(uint32_t va)
{
    if (va >= XBOX_HEAP_BASE && va < XBOX_HEAP_TOP && va < XBOX_CONTIG_SIZE) {
        uint32_t alias = xbox_PhysRamAlias();
        if (alias)
            return va + alias;
    }
    /* The identity: recorded for a heap page, and for an image page the
     * arena must keep off (xbox_PhysImageNameMap). */
    xbox_PhysNoteRamName(va);
    return va;
}

/* Heap block m is free (and merged with any free neighbours): its pages name
 * nothing now, except an edge page it shares with a live block. Index order is
 * address order, so the blocks that can share an edge page are the nearest
 * ones on either side; empty slots (size 0) and free blocks are stepped over.
 * Caller holds g_heap_lock. */
static void heap_forget_ram_names(int m)
{
    uint32_t lo = g_heap_blocks[m].addr;
    int64_t first, last;

    if (!g_heap_blocks[m].size)
        return;
    first = lo / CONTIG_PAGE;
    last = ((uint64_t)lo + g_heap_blocks[m].size - 1) / CONTIG_PAGE;
    for (int j = m - 1; j >= 0; j--) {
        if (!g_heap_blocks[j].size)
            continue;
        if ((uint64_t)g_heap_blocks[j].addr + g_heap_blocks[j].size <=
                (uint64_t)first * CONTIG_PAGE)
            break;
        if (!g_heap_blocks[j].free) {
            first++;
            break;
        }
    }
    for (int j = m + 1; j < g_heap_block_count; j++) {
        if (!g_heap_blocks[j].size)
            continue;
        if ((uint64_t)g_heap_blocks[j].addr >= (uint64_t)(last + 1) * CONTIG_PAGE)
            break;
        if (!g_heap_blocks[j].free) {
            last--;
            break;
        }
    }
    if (last >= (int64_t)CONTIG_PAGES)
        last = (int64_t)CONTIG_PAGES - 1;
    for (int64_t p = first; p <= last; p++)
        g_phys_ram_named[p] = 0;
}

/* Readers (the APU and OHCI threads) take no lock and no acquire: a mark is
 * a plain byte store by the naming thread and a clear is one under
 * g_heap_lock, so on arm64 a reader can see either a little late. The title
 * names a buffer before it hands the number to a device and frees it after
 * the device is done, so the stale window costs at most one transfer. */
const volatile uint8_t *xbox_PhysRamNameMap(void)
{
    return g_phys_ram_named;
}

const volatile uint8_t *xbox_PhysImageNameMap(void)
{
    return g_phys_image_named;
}

void *xbox_McpxHost(void)
{
    return g_mcpx_memory;
}


/* Who ate the heap? Printed once, at the first failure.
 *
 * "used" in the failure line is the bump cursor, not what is live: freed
 * blocks below it count as used until something reuses them. So say how the
 * range splits -- live, held as slack (a reused block larger than its
 * request), free in blocks, free above the cursor -- and the largest free
 * run, which is what a big request needs. Then the live blocks grouped by
 * block size with what their requests add up to: an exhausted heap is nearly
 * always one size repeated, or a few big blocks holding small requests.
 * (No caller address: kernel thunks reach the bridge with a dummy return
 * address.) Caller holds g_heap_lock. */
static void heap_report_exhaustion(void)
{
    static int dumped = 0;
    static struct { uint32_t size; uint32_t n; uint64_t req; } by[256];
    uint64_t live = 0, slack = 0, free_b = 0, run = 0, best = 0;
    uint32_t nlive = 0, nfree = 0, prev_end = 0;
    int used = 0;

    if (dumped)
        return;
    dumped = 1;
    for (int i = 0; i < g_heap_block_count; i++) {
        int j = 0;
        if (!g_heap_blocks[i].size)
            continue;
        if (g_heap_blocks[i].free) {
            nfree++;
            free_b += g_heap_blocks[i].size;
            /* Neighbours that never merged still make one run. */
            run = (prev_end == g_heap_blocks[i].addr ? run : 0)
                + g_heap_blocks[i].size;
            if (run > best)
                best = run;
        } else {
            run = 0;
            nlive++;
            live += g_heap_blocks[i].req;
            slack += g_heap_blocks[i].size - g_heap_blocks[i].req;
            while (j < used && by[j].size != g_heap_blocks[i].size) j++;
            if (j == used) {
                if (used == 256) continue;   /* 256 distinct sizes is plenty */
                by[used].size = g_heap_blocks[i].size;
                by[used].n = 0;
                by[used++].req = 0;
            }
            by[j].n++;
            by[j].req += g_heap_blocks[i].req;
        }
        prev_end = g_heap_blocks[i].addr + g_heap_blocks[i].size;
    }
    /* A free run that reaches the cursor goes on above it; a longer run
     * lower down still wins. */
    if (run && prev_end == g_heap_next) {
        if (run + (XBOX_HEAP_TOP - g_heap_next) > best)
            best = run + (XBOX_HEAP_TOP - g_heap_next);
    } else if (XBOX_HEAP_TOP - g_heap_next > best) {
        best = XBOX_HEAP_TOP - g_heap_next;
    }
    fprintf(stderr, "  [HEAP] exhausted: %u live blocks %llu KB (+%llu KB slack "
            "in reused blocks), %u free blocks %llu KB, %u KB above the "
            "cursor; largest free run %llu KB; reclaim %s\n",
            nlive, (unsigned long long)(live / 1024),
            (unsigned long long)(slack / 1024), nfree,
            (unsigned long long)(free_b / 1024),
            (unsigned)((XBOX_HEAP_TOP - g_heap_next) / 1024),
            (unsigned long long)(best / 1024),
            xbox_HeapReclaimEnabled() ? "on" : "off");
    /* Biggest holders first, without sorting the table. */
    for (int k = 0; k < 24; k++) {
        int m = -1;
        for (int j = 0; j < used; j++)
            if (by[j].n && (m < 0 || (uint64_t)by[j].n * by[j].size >
                                     (uint64_t)by[m].n * by[m].size))
                m = j;
        if (m < 0 || (uint64_t)by[m].n * by[m].size < 256 * 1024)
            break;
        fprintf(stderr, "  [HEAP]   %u live blocks of %u bytes (%llu KB) "
                "holding %llu KB of requests\n", by[m].n, by[m].size,
                (unsigned long long)((uint64_t)by[m].n * by[m].size / 1024),
                (unsigned long long)(by[m].req / 1024));
        by[m].n = 0;
    }
    fflush(stderr);
}

static uint32_t heap_alloc_locked(uint32_t size, uint32_t alignment);
static int heap_quarantine_drain(void);

static uint32_t heap_alloc(uint32_t size, uint32_t alignment)
{
    uint32_t r;

    AcquireSRWLockExclusive(&g_heap_lock);
    r = heap_alloc_locked(size, alignment);
    ReleaseSRWLockExclusive(&g_heap_lock);
    return r;
}

/* Under reclaim, free blocks that end at the bump cursor go back to it, so
 * the cursor starts at the lowest of them. Returns 1 if the cursor moved.
 *
 * Only for a bump that would not fit: a free block at the cursor too small
 * for the request, plus the room above it, is one run that can hold it. KUF
 * frees a 32 MB block at the cursor and asks for 33558528 bytes: the room
 * above was 11.9 MB, the run 44.7 MB, and the request failed. A bump that
 * fits leaves the tail alone, so a title that works today keeps the
 * addresses it gets (JSRF depends on which address a free hands back). */
static int heap_fold_free_tail(void)
{
    int t = g_heap_block_count - 1, moved = 0;

    if (!g_heap_next)
        return 0;
    for (;;) {
        /* Empty slots left by merges sit between blocks; skip them, and
         * the count drops past them with the block below. */
        while (t >= 0 && g_heap_blocks[t].size == 0) t--;
        if (t < 0 || !g_heap_blocks[t].free ||
            g_heap_blocks[t].addr + g_heap_blocks[t].size != g_heap_next)
            break;
        /* Its pages were forgotten when it was freed. */
        g_heap_next = g_heap_blocks[t].addr;
        g_heap_block_count = t--;
        moved = 1;
    }
    return moved;
}

static uint32_t heap_alloc_locked(uint32_t size, uint32_t alignment)
{
    uint32_t result;

    if (alignment < 4) alignment = 4;

    /* Enforce minimum allocation size.
     * The Xbox D3D8 code sometimes computes resource sizes from GPU
     * capabilities that return 0 (since we don't have real NV2A hardware),
     * resulting in zero-size allocations. With a bump allocator, these all
     * return the same address, causing overlapping structures. Enforce a
     * minimum of 4096 bytes so each allocation gets its own memory. */
    if (size < 16) size = 16;

    /* A page-aligned request is a page allocation (NtAllocateVirtualMemory,
     * MmAllocateSystemMemory): it owns whole pages, as on the console, so the
     * next small block cannot start in its last page. Sharing that page broke
     * JSRF under Proton: it makes a 0x46500-byte buffer read-only, and the
     * page protection rounds out over the start of the next allocation, which
     * the game then zeroes. Hosts with larger pages hid it. */
    if (alignment >= 4096 && size <= 0xFFFFF000u)
        size = (size + 4095) & ~4095u;

    /* Reuse a freed block first. Without this the heap only ever grows: Halo's
     * debug build allocates and releases heavily through init, exhausted all
     * 48 MB in 4,726 allocations, and its second D3D CreateDevice then failed
     * with E_OUTOFMEMORY -- which the title reports by clearing
     * global_d3d_device, so the rasterizer asserts and startup stops. */
    if (xbox_HeapReclaimEnabled()) {
        /* Take only what the request needs; see xbox_HeapReclaimEnabled(). */
        size = (size + 15) & ~15u;
        result = heap_carve_free(size, alignment);
        if (result)
            return result;
    } else {
        for (int i = 0; i < g_heap_block_count; i++) {
            if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size) {
                continue;
            }
            if (g_heap_blocks[i].addr & (alignment - 1)) {
                continue;   /* wrong alignment for this request */
            }
            /* A freed block far bigger than the request is split, not handed
             * out whole. Kung Fu Chaos frees a level's 6.8 MB buffers when it
             * leaves a match load with B; the next small requests each took one
             * of them whole (15 MB of slack in reused blocks), and reloading
             * the menu then found no room for its own 6.8 MB buffer: malloc
             * returned 0, the asset stayed empty and the game crashed. Small
             * slack keeps the old behaviour, so most reuse is unchanged.
             * RECOMP_HEAP_SPLIT=0 hands blocks out whole again. */
            static int split = -1;
            if (split < 0) {
                const char *e = recomp_env(RENV_HEAP_SPLIT);
                split = !(e && e[0] == '0');
            }
            if (split && g_heap_blocks[i].size - size >= 0x10000u) {
                result = heap_carve_block(i, (size + 15) & ~15u, alignment);
                if (result)
                    return result;
            }
            g_heap_blocks[i].free = 0; g_heap_blocks[i].named = 0;
            g_heap_blocks[i].req = size;
            result = g_heap_blocks[i].addr;
            memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
            return result;
        }
    }

    /* Align the next pointer */
    if (!g_heap_next) xbox_heap_reset_base();
    result = (g_heap_next + alignment - 1) & ~(alignment - 1);

    if (result + size > XBOX_HEAP_TOP) {
        /* A free tail and the room above it may hold what neither does alone. */
        if (xbox_HeapReclaimEnabled() && heap_fold_free_tail())
            return heap_alloc_locked(size, alignment);
        /* Held blocks are free memory the title already gave back. */
        if (heap_quarantine_drain())
            return heap_alloc_locked(size, alignment);
        fprintf(stderr, "xbox_HeapAlloc: out of memory (requested %u, used %u/%u)\n",
                size, g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        heap_report_exhaustion();
        return 0;
    }

    g_heap_next = result + size;

    /* Zero-fill the allocated block (Xbox memory is always zeroed) */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
        g_heap_blocks[g_heap_block_count].addr = result;
        g_heap_blocks[g_heap_block_count].size = size;
        g_heap_blocks[g_heap_block_count].req = size;
        g_heap_blocks[g_heap_block_count].free = 0; g_heap_blocks[g_heap_block_count].named = 0;
        g_heap_block_count++;
    }

    g_heap_alloc_count++;
    /* Rate-limited: a debug title makes thousands of these and the log is a
     * diagnostic, not a transaction record. */
    if (g_heap_alloc_count <= 32 || (g_heap_alloc_count % 512) == 0) {
        fprintf(stderr, "  [HEAP] #%d: size=%u align=%u → 0x%08X..0x%08X (used %u/%u)\n",
                g_heap_alloc_count, size, alignment, result, result + size,
                g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        fflush(stderr);
    }

    return result;
}

/* How big is the block at this guest address?
 *
 * MmQueryAllocationSize and ExQueryPoolBlockSize both ask this, and both used
 * to answer 0 -- ExQueryPoolBlockSize by returning a literal, and
 * MmQueryAllocationSize by having no bridge at all. The host cannot answer it:
 * VirtualQuery on the translated address reports the size of the whole 64 MB
 * guest mapping, which is a worse answer than none. The block table already
 * has the real one, and it is the same table xbox_HeapFree matches against.
 *
 * Interior addresses count: a title that asks about a pointer it has walked
 * forward is asking about the block that contains it. Returns 0 for an address
 * this heap never handed out, which is what "not one of mine" has to look like.
 */
static uint32_t heap_block_size(uint32_t xbox_va)
{
    int i;
    uint32_t r = 0;

    if (!xbox_va)
        return 0;
    AcquireSRWLockShared(&g_heap_lock);
    for (i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].free)
            continue;
        if (xbox_va >= g_heap_blocks[i].addr &&
            xbox_va <  g_heap_blocks[i].addr + g_heap_blocks[i].size) {
            r = g_heap_blocks[i].size - (xbox_va - g_heap_blocks[i].addr);
            break;
        }
    }
    ReleaseSRWLockShared(&g_heap_lock);
    return r;
}

/* Caller holds g_heap_lock. */
static void heap_free_locked(uint32_t xbox_va)
{
    static int frees = 0, matched = 0;

    frees++;
    if (frees <= 8) {
        fprintf(stderr, "  [HEAP] free #%d va=0x%08X blocks=%d\n",
                frees, xbox_va, g_heap_block_count);
        fflush(stderr);
    }
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr != xbox_va || g_heap_blocks[i].free) {
            continue;
        }
        g_heap_blocks[i].free = 1; g_heap_blocks[i].named = 0;
        /* Under the lock, so the block cannot be handed out again (and
         * zeroed) while it is still read-only. Heap blocks are not
         * page-aligned, so this rounds out to whole guest pages and also
         * clears the recorded protection of a live neighbour sharing an
         * edge page. That only loosens it, which is safe; rounding inward
         * would leave a read-only edge on the freed block and bring back
         * the faults when the heap reuses it. */
        xbox_GuestUnprotect(g_heap_blocks[i].addr, g_heap_blocks[i].size);
        if (++matched % 512 == 0) {
            fprintf(stderr, "  [HEAP] frees=%d matched=%d blocks=%d\n",
                    frees, matched, g_heap_block_count);
            fflush(stderr);
        }

        /* Coalesce with neighbours. Blocks are recorded in bump order, so
         * index order is address order and adjacency is a simple end==start
         * test. Keeps large contiguous requests satisfiable after a lot of
         * small churn. Under RECOMP_HEAP_RECLAIM the neighbour search steps
         * over the empty slots (size 0) earlier merges leave behind; without
         * that, one merge stops every later one dead.
         *
         * An emptied slot keeps its address: heap_block_at binary-searches
         * the table by address. */
        {
            int n = i + 1, p = i - 1, m = i;
            if (xbox_HeapReclaimEnabled()) {
                while (n < g_heap_block_count && g_heap_blocks[n].size == 0) n++;
                while (p >= 0 && g_heap_blocks[p].size == 0) p--;
            }
            if (n < g_heap_block_count && g_heap_blocks[n].free &&
                g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_blocks[n].addr) {
                g_heap_blocks[i].size += g_heap_blocks[n].size;
                g_heap_blocks[n].size = 0;
            }
            if (p >= 0 && g_heap_blocks[p].free &&
                g_heap_blocks[p].addr + g_heap_blocks[p].size == g_heap_blocks[i].addr) {
                g_heap_blocks[p].size += g_heap_blocks[i].size;
                g_heap_blocks[i].size = 0;
                m = p;
            }
            /* After the merge, so a page this block shared with a neighbour
             * that is free too is forgotten. Under the lock, so a block
             * reused at once is named afresh after this, not wiped by it. */
            heap_forget_ram_names(m);
        }
        return;
    }
}

/* RECOMP_HEAP_QUARANTINE=<KiB>: hold freed blocks back from reuse, oldest
 * first out, until that much is held.
 *
 * Reclaim hands a freed block to the next request at once, so a title that
 * reads through a pointer it has already freed reads whatever was loaded over
 * it. JSRF does that with an event record: it frees the record, the
 * next stage load lands se_pple.dat on top of it, and the record's stale word
 * sends the game to the wrong stage. Holding freed blocks a while keeps the
 * old contents in place for such a read. Bounded, because a heap that never
 * reuses drains (JSRF's "problem with the disc" at New Game), and drained in
 * full before the heap reports exhaustion. Every later address moves, so it is
 * off unless asked for. */
#define HEAP_QUARANTINE_SLOTS 1024
static uint32_t g_quar_va[HEAP_QUARANTINE_SLOTS];
static uint32_t g_quar_size[HEAP_QUARANTINE_SLOTS];
static int g_quar_head, g_quar_n;
static uint32_t g_quar_bytes;

static uint32_t heap_quarantine_limit(void)
{
    static int init;
    static uint32_t limit;
    if (!init) {
        const char *v = recomp_env(RENV_HEAP_QUARANTINE);
        unsigned long kib = v ? strtoul(v, NULL, 0) : 0;
        limit = kib > 0x3FFFFFul ? 0xFFFFFC00u : (uint32_t)kib * 1024u;
        if (limit) {
            fprintf(stderr, "  [HEAP] quarantine on: up to %u KiB of freed "
                    "blocks held back from reuse\n", limit / 1024);
            fflush(stderr);
        }
        init = 1;
    }
    return limit;
}

/* Gives the oldest held block back to the heap. Caller holds g_heap_lock. */
static void heap_quarantine_pop(void)
{
    uint32_t va = g_quar_va[g_quar_head];
    g_quar_bytes -= g_quar_size[g_quar_head];
    g_quar_head = (g_quar_head + 1) % HEAP_QUARANTINE_SLOTS;
    g_quar_n--;
    heap_free_locked(va);
}

/* Empties the quarantine; returns how many blocks it gave back. Caller holds
 * g_heap_lock. */
static int heap_quarantine_drain(void)
{
    int n = g_quar_n;
    while (g_quar_n)
        heap_quarantine_pop();
    return n;
}

/* Holds a live block instead of freeing it. A block already held stays held
 * once: freeing it twice must not give back whatever reuses it later. */
static void heap_quarantine_push(uint32_t xbox_va, uint32_t limit)
{
    int i, live = -1;

    for (i = 0; i < g_quar_n; i++)
        if (g_quar_va[(g_quar_head + i) % HEAP_QUARANTINE_SLOTS] == xbox_va)
            return;
    for (i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr == xbox_va && !g_heap_blocks[i].free &&
            g_heap_blocks[i].size) {
            live = i;
            break;
        }
    }
    if (live < 0)
        return;     /* not one of ours: heap_free would ignore it too */
    if (g_heap_blocks[live].size > limit) {
        /* Holding it would evict every older block, the stale one among
         * them: a scene teardown frees its big buffers next to the small
         * record the quarantine is there to keep. */
        heap_free_locked(xbox_va);
        return;
    }
    if (g_quar_n == HEAP_QUARANTINE_SLOTS)
        heap_quarantine_pop();
    i = (g_quar_head + g_quar_n) % HEAP_QUARANTINE_SLOTS;
    g_quar_va[i] = xbox_va;
    g_quar_size[i] = g_heap_blocks[live].size;
    g_quar_n++;
    g_quar_bytes += g_heap_blocks[live].size;
    while (g_quar_bytes > limit && g_quar_n)
        heap_quarantine_pop();
}

static void heap_free(uint32_t xbox_va)
{
    uint32_t limit;

    if (!xbox_va)
        return;
    AcquireSRWLockExclusive(&g_heap_lock);
    limit = heap_quarantine_limit();
    if (limit)
        heap_quarantine_push(xbox_va, limit);
    else
        heap_free_locked(xbox_va);
    ReleaseSRWLockExclusive(&g_heap_lock);
}

/* RECOMP_HEAP_TRACE=<va>: log every allocation and free of the block that
 * holds that guest address, with the guest return address of the caller.
 * For "who else owns this memory" questions; off unless set. */
static uint32_t heap_trace_va(void)
{
    static int init;
    static uint32_t va;
    if (!init) {
        const char *e = recomp_env(RENV_HEAP_TRACE);
        va = e ? (uint32_t)strtoul(e, NULL, 0) : 0;
        init = 1;
    }
    return va;
}

static uint32_t heap_trace_caller(void)
{
    if (g_esp < 0x1000)
        return 0;
    return *(uint32_t *)((uintptr_t)g_esp + g_memory_offset);
}

uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t r, t = heap_trace_va();
    r = heap_alloc(size, alignment);
    if (t && r && t >= r && t < r + (size < 16 ? 16 : size)) {
        fprintf(stderr, "  [HEAP-TRACE] alloc 0x%08X size %u align %u"
                " (caller 0x%08X, esp 0x%08X)\n",
                r, size, alignment, heap_trace_caller(), g_esp);
        fflush(stderr);
    }
    return r;
}

uint32_t xbox_HeapBlockSize(uint32_t xbox_va)
{
    return heap_block_size(xbox_va);
}

void xbox_HeapFree(uint32_t xbox_va)
{
    uint32_t t = heap_trace_va(), sz = 0;
    if (t)
        sz = heap_block_size(xbox_va);
    heap_free(xbox_va);
    if (t && xbox_va && t >= xbox_va && t < xbox_va + sz) {
        fprintf(stderr, "  [HEAP-TRACE] free 0x%08X size %u"
                " (caller 0x%08X, esp 0x%08X)\n",
                xbox_va, sz, heap_trace_caller(), g_esp);
        fflush(stderr);
    }
}

HANDLE xbox_GetMappingHandle(void)
{
    return g_mapping_handle;
}
