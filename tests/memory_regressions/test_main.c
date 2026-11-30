/*
 * Memory regressions: the guest heap and address space, checked against the
 * bugs they had.
 *
 * Runs the real memory layout on the small synthetic XBE from
 * tools/conformance, so no title and no game files are needed. The bridge is
 * called through the thunk dispatcher, the path a title's kernel calls take.
 *
 * One process per mode, because the switches are read once:
 *
 *   default       No switch set. Pins what every title gets today, so a change
 *                 that alters the default shows up here. A freed block with
 *                 64 KB or more to spare is split on reuse (check 1).
 *   reclaim-zero  RECOMP_HEAP_RECLAIM=0, which must mean off: a game can
 *                 default the switch on, and 0 is how a run turns it back off.
 *                 Same checks as default.
 *   heap-split-off RECOMP_HEAP_SPLIT=0: reuse hands a freed block over whole
 *                 again, as before the split.
 *   heap-reclaim  RECOMP_HEAP_RECLAIM=1. Each check fails without the fix:
 *
 *   1. A small request after a large free takes only what it needs. Reuse used
 *      to hand over the whole block, so a 16-byte request could take 2 MB.
 *   2. Small requests spread over several freed blocks still leave room for a
 *      large one inside them. Without the switch each small request takes a
 *      whole freed block, which is how JSRF ran out of heap loading Misc.dat
 *      with half the heap held as slack in reused blocks.
 *   3. Freeing three neighbours in an awkward order merges all three. Merging
 *      left an empty slot behind that later frees did not step over, so the
 *      third block never joined the other two.
 *   2b. A live block before a run of merged frees is still found by address.
 *      A merge zeroed the emptied slot's address, which broke the binary
 *      search, so naming the block (MmGetPhysicalAddress) was lost.
 *   2c. A block carved from the front of a merged run is found by address in
 *      its second half. The empty slots after the reused one kept addresses
 *      from inside the carved block, so lookups there found the free remainder.
 *   3b. (default too) Two freed blocks that end at the cursor, with too
 *      little room above it, hold a request larger than either: the tail
 *      folds back into the cursor. Reclaim used to fail it, as KUF's
 *      33558528-byte request failed with a 44.7 MB free run. With room
 *      above, a request still bumps past the free tail, in every mode.
 *   4. NtFreeVirtualMemory(MEM_RELEASE) on memory NtAllocateVirtualMemory took
 *      from the heap gives it back. It handed the 32-bit guest slot to the host
 *      VirtualFree as a pointer, which failed, so none of it ever returned.
 *   5. MEM_DECOMMIT then MEM_COMMIT on heap memory gives zeroed pages, as on
 *      the console. Both were no-ops, so the old contents came back.
 *   6. MmFreeContiguousMemory gives a contiguous block back and the next
 *      request of that size reuses it. In this fork that holds in every mode:
 *      the contiguous arena is first-fit whatever the switch says.
 *   7. (default too) MmAllocateContiguousMemoryEx's physical range is
 *      honoured. A request limited to the low 16 MB still succeeds once
 *      unconstrained requests have filled up to it -- XDK D3D's visibility
 *      test report pages ask for exactly that, and a bump pointer refused
 *      every one -- and a request for a range above the pointer lands in it.
 *   8. (every mode) NtAllocateVirtualMemory rounds the region to whole pages
 *      and reports the rounded size, and the next small allocation starts
 *      past them. It used to start in the last page, so when JSRF made its
 *      0x46500-byte buffer read-only, the next block it zeroed faulted on
 *      4 KB host pages (Proton).
 *
 *   heap-quarantine  RECOMP_HEAP_RECLAIM=1 with RECOMP_HEAP_QUARANTINE=64
 *                 (KiB). Freed blocks wait before reuse, so a title that reads
 *                 a record it has freed reads the record, not the next load
 *                 (JSRF's DJ scene). The held amount is bounded, the oldest
 *                 block goes back first, a block freed twice is held once, and
 *                 the heap empties the quarantine before it runs out.
 *   9. (default too) Contiguous pages a title made read-only (MmSetAddressProtect)
 *      and freed come back writable and zeroed, reused by the allocator or
 *      asked for by physical range. Zeroing them faulted.
 *  10. (default too) NtAllocateVirtualMemory with no base returns a 64 KB-
 *      aligned address, as on the console. It returned page-aligned ones.
 *
 *   nt-va-page    RECOMP_NT_VA_ALIGN=4096: kernel-chosen virtual memory is
 *                 page-aligned again, so small requests pack (check 10 the
 *                 other way round). Without it JSRF's page-sized requests each
 *                 took a 64 KB stride and its 3 MB stage buffer found no room.
 *
 *   ext-vma       RECOMP_EXT_VMA=1. A title that reserves a specific address
 *                 above the RAM mirrors gets it, can commit inside it and use
 *                 the memory, is told the truth when it asks, and is refused
 *                 cleanly for an address that would alias live memory.
 *   ext-vma-128   The same switch on a 128 MB map, where the mirrors already
 *                 reach past user space. The tracker must stay out of the way
 *                 rather than reserve a range of negative size.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "guest_vmem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern uint32_t g_xbox_image_lo, g_xbox_image_hi;

enum { S_ALLOC, S_FREE, S_QUERY, S_CALLOC, S_CFREE, S_PROTECT, N_SLOTS };
static const uint32_t ORD[N_SLOTS] = {
    184,   /* NtAllocateVirtualMemory */
    199,   /* NtFreeVirtualMemory */
    217,   /* NtQueryVirtualMemory */
    166,   /* MmAllocateContiguousMemoryEx */
    171,   /* MmFreeContiguousMemory */
    182,   /* MmSetAddressProtect */
};

static uint32_t scratch;                 /* guest VA of a 64 KB block */
#define THUNK_VA (scratch)
#define STACK_VA (scratch + 0x1000)
#define OUT_VA   (scratch + 0x2000)

static uint32_t slot_va[N_SLOTS];
static int failures;

static uint32_t *G(uint32_t va)
{
    return (uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static uint32_t call(int slot, int nargs, const uint32_t *args)
{
    uint32_t *sp = G(STACK_VA);
    int i;

    sp[0] = 0xBEEF0001u;
    for (i = 0; i < nargs; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(slot_va[slot])();
    return g_eax;
}

/* NtAllocateVirtualMemory(&base, 0, &size, type, RW). On return *base and *size
 * hold what the kernel wrote back. */
static uint32_t nt_alloc_at(uint32_t *base, uint32_t *size, uint32_t type)
{
    uint32_t args[5], st;

    *G(OUT_VA) = *base;
    *G(OUT_VA + 4) = *size;
    args[0] = OUT_VA; args[1] = 0; args[2] = OUT_VA + 4;
    args[3] = type; args[4] = 0x04;
    st = call(S_ALLOC, 5, args);
    *base = *G(OUT_VA);
    *size = *G(OUT_VA + 4);
    return st;
}

/* Reserve and commit `size` bytes anywhere. */
static uint32_t nt_alloc(uint32_t size, uint32_t *out_base)
{
    uint32_t base = 0;
    uint32_t st = nt_alloc_at(&base, &size, 0x3000);

    *out_base = base;
    return st;
}

/* NtFreeVirtualMemory(&base, &size = 0, MEM_RELEASE). */
static uint32_t nt_release(uint32_t base)
{
    uint32_t args[3];

    *G(OUT_VA) = base;
    *G(OUT_VA + 4) = 0;
    args[0] = OUT_VA; args[1] = OUT_VA + 4; args[2] = 0x8000;
    return call(S_FREE, 3, args);
}

/* NtQueryVirtualMemory(base, &info); fills mbi[7] with the guest
 * MEMORY_BASIC_INFORMATION fields. */
static uint32_t nt_query(uint32_t base, uint32_t mbi[7])
{
    uint32_t args[2], st, i;

    args[0] = base; args[1] = OUT_VA + 0x100;
    st = call(S_QUERY, 2, args);
    for (i = 0; i < 7; i++)
        mbi[i] = *G(OUT_VA + 0x100 + 4 * i);
    return st;
}

/* MmAllocateContiguousMemoryEx(size, low, high, align, PAGE_READWRITE). */
static uint32_t mm_contig_alloc(uint32_t size, uint32_t low, uint32_t high)
{
    uint32_t args[5] = { size, low, high, 4096, 0x04 };
    return call(S_CALLOC, 5, args);
}

/* MmSetAddressProtect(va, size, PAGE_READONLY), then MmFreeContiguousMemory(va). */
static void mm_contig_protect_and_free(uint32_t va, uint32_t size)
{
    uint32_t args[3] = { va, size, 0x02 };
    call(S_PROTECT, 3, args);
    args[0] = va;
    call(S_CFREE, 1, args);
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "default";
    const char *path = argc > 2 ? argv[2] : "tools/conformance/test.xbe";
    int reclaim = !strcmp(mode, "heap-reclaim");
    int quar = !strcmp(mode, "heap-quarantine");
    int zero = !strcmp(mode, "reclaim-zero");
    int ext128 = !strcmp(mode, "ext-vma-128");
    int ext = ext128 || !strcmp(mode, "ext-vma");
    int avoid = !strcmp(mode, "contig-avoid-image");
    int fill_image = !strcmp(mode, "contig-fill-image");
    int split_off = !strcmp(mode, "heap-split-off");
    int va_page = !strcmp(mode, "nt-va-page");
    size_t xbe_len = 0;
    unsigned char *xbe;
    char d[160];
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!reclaim && !zero && !ext && !quar && !avoid && !fill_image && !split_off
            && !va_page && strcmp(mode, "default")) {
        printf("unknown mode '%s'\n", mode);
        return 2;
    }
    if (reclaim)
        set_env("RECOMP_HEAP_RECLAIM", "1");
    if (zero)
        set_env("RECOMP_HEAP_RECLAIM", "0");
    if (ext)
        set_env("RECOMP_EXT_VMA", "1");
    if (quar) {
        set_env("RECOMP_HEAP_RECLAIM", "1");
        set_env("RECOMP_HEAP_QUARANTINE", "64");
    }
    if (avoid)
        set_env("RECOMP_CONTIG_AVOID_IMAGE", "1");
    if (fill_image)
        set_env("RECOMP_CONTIG_AVOID_IMAGE", "0");
    if (split_off)
        set_env("RECOMP_HEAP_SPLIT", "0");
    if (va_page)
        set_env("RECOMP_NT_VA_ALIGN", "4096");
    if (ext128)
        xbox_SetTotalRam(XBOX_DEVKIT_RAM);

    xbe = load_file(path, &xbe_len);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }

    scratch = xbox_HeapAlloc(0x10000, 4096);
    for (i = 0; i < N_SLOTS; i++)
        *G(THUNK_VA + 4 * i) = 0x80000000u | ORD[i];
    xbox_kernel_set_thunk_address(THUNK_VA, N_SLOTS);
    xbox_kernel_bridge_init();
    for (i = 0; i < N_SLOTS; i++) {
        slot_va[i] = *G(THUNK_VA + 4 * i);
        if (!recomp_lookup_kernel(slot_va[i])) {
            printf("ordinal %u did not resolve to a bridge entry point\n", ORD[i]);
            return 2;
        }
    }
    printf("mode: %s\n", mode);

    /* 0. A contiguous block stays off the loaded image's physical numbers;
     * RECOMP_CONTIG_AVOID_IMAGE=0 brings back the bottom-up fill through the
     * image (tests/contig_image_alias covers the rest). */
    if (!ext) {
        uint32_t c = xbox_ContiguousAlloc(1024u * 1024u, 4096);
        uint32_t phys = c - XBOX_CONTIG_BASE;
        int overlaps = phys < g_xbox_image_hi && phys + 1024u * 1024u > g_xbox_image_lo;
        snprintf(d, sizeof d, "block 0x%08X, image 0x%08X..0x%08X",
                 c, g_xbox_image_lo, g_xbox_image_hi);
        if (fill_image)
            check(c && overlaps, "fill-image: a 1 MB block fills from the bottom", d);
        else
            check(c && !overlaps, "a 1 MB block lands outside the image", d);
        xbox_ContiguousFree(c);
    }

    /* The quarantine runs on a heap nothing else has freed into yet, so where
     * each request lands is known. 64 KiB held at most. */
    if (quar) {
        const uint32_t K = 1024;
        uint32_t x, y, z, x2, a, b, c, o, p, fill, r;

        /* A block freed twice is held once. Held twice, its second entry
         * would leave the quarantine after the heap had handed the block out
         * again (x2 below) and free the new owner's memory. */
        x = xbox_HeapAlloc(16 * K, 4096);
        (void)xbox_HeapAlloc(4096, 16);
        xbox_HeapFree(x);
        xbox_HeapFree(x);
        y = xbox_HeapAlloc(40 * K, 4096);
        (void)xbox_HeapAlloc(4096, 16);
        xbox_HeapFree(y);
        x2 = xbox_HeapAlloc(16 * K, 4096);
        z = xbox_HeapAlloc(16 * K, 4096);
        (void)xbox_HeapAlloc(4096, 16);
        xbox_HeapFree(z);
        snprintf(d, sizeof d, "x 0x%08X, x2 0x%08X size %u", x, x2, xbox_HeapBlockSize(x2));
        check(xbox_HeapBlockSize(x2) == 16 * K,
              "a block freed twice is held once; its next owner keeps it", d);

        /* A freed block keeps its contents and is not handed out. */
        a = xbox_HeapAlloc(16 * K, 4096);
        (void)xbox_HeapAlloc(4096, 16);
        *G(a) = 0x5A5A5A5Au;
        xbox_HeapFree(a);
        b = xbox_HeapAlloc(16 * K, 4096);
        snprintf(d, sizeof d, "freed 0x%08X, next 0x%08X, word 0x%08X", a, b, *G(a));
        check(b != a && *G(a) == 0x5A5A5A5Au,
              "a freed block is held: not reused, its contents kept", d);

        /* Past the limit the oldest goes back first. */
        c = xbox_HeapAlloc(64 * K, 4096);
        (void)xbox_HeapAlloc(4096, 16);
        xbox_HeapFree(c);
        snprintf(d, sizeof d, "older 0x%08X size %u, newest 0x%08X size %u",
                 a, xbox_HeapBlockSize(a), c, xbox_HeapBlockSize(c));
        check(xbox_HeapBlockSize(a) == 0 && xbox_HeapBlockSize(c) == 64 * K,
              "over 64 KiB the oldest blocks go back, the newest stays held", d);

        /* A block larger than the limit is freed at once and the queue is
         * left alone. Held, it would evict every older block first: one big
         * teardown free would flush the record the quarantine keeps. 96 KiB,
         * so the 128 KiB request below still cannot fit in it. */
        o = xbox_HeapAlloc(96 * K, 4096);
        (void)xbox_HeapAlloc(4096, 16);
        xbox_HeapFree(o);
        snprintf(d, sizeof d, "big 0x%08X size %u, held 0x%08X size %u",
                 o, xbox_HeapBlockSize(o), c, xbox_HeapBlockSize(c));
        check(xbox_HeapBlockSize(o) == 0 && xbox_HeapBlockSize(c) == 64 * K,
              "a block over the limit is freed at once, the held ones stay", d);
        (void)xbox_HeapAlloc(96 * K, 4096);    /* its room, so only c can fit 64 KiB below */

        /* Out of heap, the quarantine is emptied before the request fails:
         * fill the heap to 32 KiB short of the top, then ask for 64. */
        p = xbox_HeapAlloc(128 * K, 4096);  /* larger than any free block: the top */
        fill = (XBOX_HEAP_TOP - (p + 128 * K) - 32 * K) & ~4095u;
        (void)xbox_HeapAlloc(fill, 4096);
        r = xbox_HeapAlloc(64 * K, 4096);
        snprintf(d, sizeof d, "got 0x%08X, held block 0x%08X", r, c);
        check(r == c, "out of heap, the held blocks are given back and reused", d);
        goto done;
    }

    /* 1. A small request after a large free. */
    if (!ext) {
        const uint32_t big = 2u * 1024 * 1024;
        uint32_t a = xbox_HeapAlloc(big, 4096);
        uint32_t guard = xbox_HeapAlloc(4096, 16);
        uint32_t s1, s2;

        (void)guard;
        xbox_HeapFree(a);
        s1 = xbox_HeapAlloc(16, 16);
        s2 = xbox_HeapAlloc(16, 16);

        if (reclaim || !split_off) {
            /* RECOMP_HEAP_RECLAIM carves every reuse; by default a freed block
             * with 64 KB or more to spare is split too. */
            snprintf(d, sizeof d, "block is %u bytes, expected 16", xbox_HeapBlockSize(s1));
            check(xbox_HeapBlockSize(s1) == 16, "16-byte request takes 16 bytes of a freed 2 MB", d);
            snprintf(d, sizeof d, "second request at 0x%08X, outside 0x%08X", s2, a);
            check(s2 >= a && s2 < a + big, "the rest of the block is still available", d);
        } else {
            snprintf(d, sizeof d, "block is %u bytes", xbox_HeapBlockSize(s1));
            check(s1 == a && xbox_HeapBlockSize(s1) == big,
                  "default: reuse hands over the whole freed block", d);
            check(s2 < a || s2 >= a + big,
                  "default: the second request cannot share it", NULL);
        }
    }

    snprintf(d, sizeof d, "switch reads %d", xbox_HeapReclaimEnabled());
    check(xbox_HeapReclaimEnabled() == reclaim, "the reclaim switch reads as the mode asks", d);

    /* 2. Freed blocks shared out to small requests keep room for a large one. */
    if (!ext) {
        enum { N = 4 };
        const uint32_t big = 1024u * 1024, want = 768u * 1024;
        uint32_t blk[N], lo, hi, g;
        int k;

        for (k = 0; k < N; k++) {
            blk[k] = xbox_HeapAlloc(big, 4096);
            (void)xbox_HeapAlloc(4096, 16);     /* keeps the freed blocks apart */
        }
        for (k = 0; k < N; k++)
            xbox_HeapFree(blk[k]);
        for (k = 0; k < N; k++)
            (void)xbox_HeapAlloc(256, 16);
        lo = blk[0];
        hi = blk[N - 1] + big;
        g = xbox_HeapAlloc(want, 4096);
        snprintf(d, sizeof d, "768 KB request at 0x%08X, freed blocks 0x%08X-0x%08X", g, lo, hi);
        /* Upstream's RECOMP_HEAP_SPLIT (on by default since v0.18.0) carves
         * a small request out of a freed 1 MB block too, so the default now
         * leaves room for the large one; only heap-split-off keeps the old
         * whole-block reuse. */
        if (reclaim || !split_off)
            check(g >= lo && g + want <= hi, "a large request fits in the freed blocks", d);
        else
            check(g >= hi, "split off: small requests hold every freed block", d);
    }

    /* 3. Three neighbours freed so that the third meets an empty slot. */
    if (reclaim) {
        uint32_t x = xbox_HeapAlloc(64, 16), y = xbox_HeapAlloc(64, 16);
        uint32_t z = xbox_HeapAlloc(64, 16), w = xbox_HeapAlloc(64, 16);
        uint32_t m;

        (void)w;
        xbox_HeapFree(x);
        xbox_HeapFree(y);        /* merges into x; y's slot is left empty */
        xbox_HeapFree(z);        /* must step over that slot to reach x */
        m = xbox_HeapAlloc(192, 16);
        snprintf(d, sizeof d, "got 0x%08X, expected 0x%08X", m, x);
        check(y == x + 64 && z == y + 64 && m == x,
              "three freed neighbours merge into one 192-byte block", d);
    }

    /* 2b. A run of merges after a live block leaves empty slots that must
     * keep their addresses, or lookups by address miss the block. */
    if (reclaim) {
        enum { RUN = 256 };
        uint32_t t = xbox_HeapAlloc(64, 16), run[RUN], guard;
        int k;

        for (k = 0; k < RUN; k++)
            run[k] = xbox_HeapAlloc(64, 16);
        guard = xbox_HeapAlloc(64, 16);
        (void)guard;
        for (k = 0; k < RUN; k++)
            xbox_HeapFree(run[k]);           /* each merges into run[0] */
        xbox_PhysNoteRamName(t);
        snprintf(d, sizeof d, "block 0x%08X, run 0x%08X..", t, run[0]);
        check(xbox_PhysRamNamedAt(t),
              "a named block before 255 merged-away slots stays named", d);
    }

    /* 2c. Carving the front of a merged run reuses the slot after it for the
     * free remainder; the empty slots further on must not stay below that
     * remainder's address, or lookups in the carved block find the remainder.
     * Pieces that land in holes earlier cases left stay allocated, filling
     * them, until RUN pieces in a row sit back to back: every free block
     * before the run is then too small for TAKE, so the carve takes its front. */
    if (reclaim) {
        enum { RUN = 512, PIECE = 64, TAKE = RUN * PIECE * 3 / 4 };
        uint32_t run[RUN], big, tail;
        int k = 0, tries;

        for (tries = 0; k < RUN && tries < 64 * RUN; tries++) {
            uint32_t p = xbox_HeapAlloc(PIECE, 16);
            if (k && p != run[k - 1] + PIECE)
                k = 0;
            run[k++] = p;
        }
        snprintf(d, sizeof d, "%d in a row after %d", k, tries);
        check(k == RUN, "a run of pieces back to back", d);
        if (k == RUN) {
            for (k = 0; k < RUN; k++)
                xbox_HeapFree(run[k]);       /* each merges into run[0] */
            big = xbox_HeapAlloc(TAKE, 16);
            snprintf(d, sizeof d, "got 0x%08X, expected 0x%08X", big, run[0]);
            check(big == run[0], "a large request carves the merged run's front", d);
            tail = big + TAKE - PIECE;
            xbox_PhysNoteRamName(tail);
            snprintf(d, sizeof d, "block 0x%08X+0x%X, looked up 0x%08X", big, TAKE, tail);
            check(xbox_PhysRamNamedAt(tail),
                  "the carved block's second half is found by address", d);
        }
    }

    /* 3b. A free tail joins the room above the cursor, and only when the
     * bump would not fit. 4 MB blocks, larger than anything the checks
     * above left free (t's 3 MB included), so they are bumped. */
    if (!ext) {
        const uint32_t MB = 1024u * 1024u;
        uint32_t t = xbox_HeapAlloc(3 * MB, 4096), p, f, fill, r, u, v;

        xbox_HeapFree(t);
        p = xbox_HeapAlloc(4 * MB, 4096);
        snprintf(d, sizeof d, "freed tail 0x%08X, 4 MB at 0x%08X", t, p);
        if (!reclaim) {
            check(p == t + 3 * MB, "default: a larger request bumps past the free tail", d);
            xbox_HeapFree(p);
        } else {
            /* A title that works today keeps its addresses: with room above
             * the cursor, the free tail is left where it is. */
            check(p == t + 3 * MB, "with room above, a larger request bumps past the free tail", d);
            /* Fill to 1 MB short of two more 4 MB blocks below the top. */
            fill = (XBOX_HEAP_TOP - (p + 4 * MB) - 8 * MB - 1 * MB) & ~4095u;
            f = xbox_HeapAlloc(fill, 4096);
            r = xbox_HeapAlloc(4 * MB, 4096);
            u = xbox_HeapAlloc(4 * MB, 4096);
            snprintf(d, sizeof d, "fill 0x%08X+%u, r 0x%08X, u 0x%08X", f, fill, r, u);
            check(r == f + fill && u == r + 4 * MB, "two 4 MB blocks bumped side by side", d);
            xbox_HeapFree(r);
            xbox_HeapFree(u);       /* merges into r: one 8 MB free tail */
            v = xbox_HeapAlloc(9 * MB, 4096);
            snprintf(d, sizeof d, "9 MB at 0x%08X, expected 0x%08X", v, r);
            check(v == r, "a request larger than the free tail and the room above alone starts at the tail", d);
            xbox_HeapFree(v);
            xbox_HeapFree(f);
            xbox_HeapFree(p);
        }
    }

    /* 4. Releasing NtAllocateVirtualMemory memory returns it. */
    if (reclaim) {
        const uint32_t size = 2u * 1024 * 1024;
        uint32_t b1, b2, st;

        st = nt_alloc(size, &b1);
        check(st == 0 && b1 != 0, "NtAllocateVirtualMemory takes 2 MB from the heap", NULL);
        st = nt_release(b1);
        snprintf(d, sizeof d, "status 0x%08X", st);
        check(st == 0, "NtFreeVirtualMemory(MEM_RELEASE) succeeds", d);
        check(xbox_HeapBlockSize(b1) == 0, "the block is no longer live", NULL);
        st = nt_alloc(size, &b2);
        snprintf(d, sizeof d, "got 0x%08X, expected 0x%08X", b2, b1);
        check(st == 0 && b2 == b1, "the next 2 MB request reuses it", d);
    }

    /* 5. Decommitted heap memory comes back zeroed. */
    if (reclaim) {
        const uint32_t size = 0x10000;
        uint32_t b1, base, sz, args[3], st;

        nt_alloc(size, &b1);
        memset(G(b1), 0xA5, size);
        *G(OUT_VA) = b1 + 0x1000;            /* decommit the second page only */
        *G(OUT_VA + 4) = 0x1000;
        args[0] = OUT_VA; args[1] = OUT_VA + 4; args[2] = 0x4000;   /* MEM_DECOMMIT */
        st = call(S_FREE, 3, args);
        base = b1 + 0x1000; sz = 0x1000;
        nt_alloc_at(&base, &sz, 0x1000);     /* MEM_COMMIT it again */
        snprintf(d, sizeof d, "status 0x%08X, page 0x%08X, neighbour 0x%08X",
                 st, *G(b1 + 0x1000), *G(b1 + 0x2000));
        check(st == 0 && *G(b1 + 0x1000) == 0 && *G(b1 + 0x1FFC) == 0 &&
              *G(b1) == 0xA5A5A5A5u && *G(b1 + 0x2000) == 0xA5A5A5A5u,
              "a decommitted page comes back zeroed, its neighbours kept", d);
    }

    /* 6. A block too big for either side of the low reserve (15-16 MB) is
     * placed from the top down, as the console kernel places it. TDEOD asks
     * for 50 MB at boot; the largest run above the reserve is about 48 MB,
     * so it was refused and the title panicked. The low pages stay free. */
    if (!ext) {
        const uint32_t MB = 1024u * 1024u;
        uint32_t big = xbox_ContiguousAlloc(50 * MB, 4096), lo;

        snprintf(d, sizeof d, "got 0x%08X", big);
        check(big != 0, "a 50 MB contiguous block is granted", d);
        lo = xbox_ContiguousAllocEx(0x1000, 4096, 0, 0x00FFFFFFu);
        snprintf(d, sizeof d, "big 0x%08X, low 0x%08X", big, lo);
        check(lo != 0 && (!big || lo + 0x1000 <= big || lo >= big + 50 * MB),
              "beside it, a low request still fits", d);
        if (lo)
            xbox_ContiguousFree(lo);
        if (big)
            xbox_ContiguousFree(big);
    }

    /* 6b. With a block already at the top, the top-down search steps below
     * it, unaligned and with a 1 MB alignment; the size gate's edge; and a
     * small request in a full arena is refused rather than handed the
     * reserve, which the low-memory GPU buffers need (the EndVisibilityTest
     * out-of-memory). */
    if (!ext) {
        const uint32_t MB = 1024u * 1024u;
        const uint32_t top = XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT;
        static uint32_t blocks[20000];
        uint32_t mark, big, n = 0, in_reserve = 0, low;
        int k;

        mark = xbox_ContiguousAllocEx(0x1000, 4096, top - 0x1000, top - 1);
        big = xbox_ContiguousAlloc(50 * MB, 4096);
        snprintf(d, sizeof d, "mark 0x%08X, big 0x%08X", mark, big);
        check(mark && big && big + 50 * MB <= mark,
              "with a block at the top, a 50 MB block ends below it", d);
        if (big)
            xbox_ContiguousFree(big);
        if (mark)
            xbox_ContiguousFree(mark);
        /* Aligned, the first candidate ends at the last MB boundary, 0x03F00000,
         * so the block at the top must sit inside [0x03D00000, 0x03F00000)
         * for the search to have to step down: one 2 MB below the top. */
        mark = xbox_ContiguousAllocEx(0x1000, 4096, top - 0x200000, top - 0x1FF001);
        big = xbox_ContiguousAlloc(50 * MB, MB);
        snprintf(d, sizeof d, "mark 0x%08X, big 0x%08X", mark, big);
        check(mark && big && big + 50 * MB <= mark && (big & (MB - 1)) == 0,
              "and with a 1 MB alignment, aligned and below it", d);
        if (big)
            xbox_ContiguousFree(big);
        if (mark)
            xbox_ContiguousFree(mark);

        /* The size gate's edge: under a 24 MB bound there are 8 MB above the
         * reserve and 15 MB less page 0 below it. One page past the larger
         * side goes top-down; one page fewer still fits below, bottom up. */
        big = xbox_ContiguousAllocEx(15 * MB, 4096, 0, 24 * MB - 1);
        snprintf(d, sizeof d, "got 0x%08X", big);
        check(big && big - XBOX_CONTIG_BASE + 15 * MB == 24 * MB,
              "15 MB under a 24 MB bound is placed top-down", d);
        if (big)
            xbox_ContiguousFree(big);
        big = xbox_ContiguousAllocEx(15 * MB - 0x1000, 4096, 0, 24 * MB - 1);
        snprintf(d, sizeof d, "got 0x%08X", big);
        check(big && big - XBOX_CONTIG_BASE + 15 * MB - 0x1000 <= 15 * MB,
              "and a page less fits below the reserve", d);
        if (big)
            xbox_ContiguousFree(big);

        /* Fill everything outside the reserve, 1 MB then a page at a time. */
        for (k = 0; k < 2; k++) {
            uint32_t sz = k ? 0x1000 : MB, c;
            while (n < sizeof blocks / sizeof blocks[0]
                   && (c = xbox_ContiguousAlloc(sz, 4096)) != 0) {
                uint32_t phys = c - XBOX_CONTIG_BASE;
                if (phys < 16 * MB && phys + sz > 15 * MB)
                    in_reserve++;
                blocks[n++] = c;
            }
        }
        snprintf(d, sizeof d, "%u blocks, %u of them in 15-16 MB", n, in_reserve);
        check(n < sizeof blocks / sizeof blocks[0] && in_reserve == 0,
              "a full arena refuses a small request, the reserve kept", d);
        low = xbox_ContiguousAllocEx(0x1000, 4096, 0, 0x00FFFFFFu);
        snprintf(d, sizeof d, "got 0x%08X", low);
        check(low && low - XBOX_CONTIG_BASE >= 15 * MB
              && low - XBOX_CONTIG_BASE < 16 * MB,
              "and the reserve still serves a low-16-MB request", d);
        if (low)
            xbox_ContiguousFree(low);
        while (n)
            xbox_ContiguousFree(blocks[--n]);
    }

    /* 7. Contiguous memory can be given back. */
    if (!ext) {
        uint32_t c1 = xbox_ContiguousAlloc(0x20000, 4096);
        uint32_t c2;

        snprintf(d, sizeof d, "free said %d", xbox_ContiguousFree(c1));
        c2 = xbox_ContiguousAlloc(0x20000, 4096);
        /* This fork's first-fit contiguous arena reuses freed blocks with or
         * without the switch (it honours MmAllocateContiguousMemoryEx's
         * physical range, which a title's visibility tests need). */
        {
            char d2[160];
            snprintf(d2, sizeof d2, "%s, got 0x%08X, expected 0x%08X", d, c2, c1);
            check(c1 && c2 == c1, "a freed contiguous block is reused", d2);
        }
    }

    /* 9. A title that marks its contiguous block read-only and frees it gets
     * the pages back writable and zeroed, by the allocator (reclaim reuses the
     * block) and by a request pinned to the same physical range. Both faulted
     * zeroing the read-only pages. */
    if (!ext) {
        const uint32_t size = 0x2000;
        uint32_t c1 = mm_contig_alloc(size, 0, 0xFFFFFFFFu), c2, c3;

        *G(c1) = 0x11111111u;
        mm_contig_protect_and_free(c1, size);
        c2 = mm_contig_alloc(size, 0, 0xFFFFFFFFu);
        if (reclaim) {
            snprintf(d, sizeof d, "got 0x%08X, expected 0x%08X", c2, c1);
            check(c1 && c2 == c1, "a read-only freed block is reused", d);
        }
        if (c2) {
            check(*G(c2) == 0 && *G(c2 + size - 4) == 0, "it comes back zeroed", NULL);
            *G(c2 + size - 4) = 0x22222222u;
            check(*G(c2 + size - 4) == 0x22222222u, "and writable", NULL);
        }

        mm_contig_protect_and_free(c2, size);
        c3 = mm_contig_alloc(size, c2 - XBOX_CONTIG_BASE, c2 - XBOX_CONTIG_BASE + size - 1);
        snprintf(d, sizeof d, "got 0x%08X, expected 0x%08X", c3, c2);
        check(c3 == c2, "a request pinned to its physical range gets it", d);
        if (c3 == c2) {
            *G(c3) = 0x33333333u;
            check(*G(c3) == 0x33333333u && *G(c3 + 4) == 0, "pinned: zeroed and writable", NULL);
        }
    }

    /* 8. The physical range of MmAllocateContiguousMemoryEx is honoured. */
    if (!ext) {
        const uint32_t MB = 1024u * 1024u;
        uint32_t c = 0, lo, hi;
        int k;

        /* Unconstrained 1 MB blocks until one lands at or above 16 MB. */
        for (k = 0; k < 32; k++) {
            c = xbox_ContiguousAlloc(MB, 4096);
            if (!c || c - XBOX_CONTIG_BASE >= 16 * MB)
                break;
        }
        lo = xbox_ContiguousAllocEx(0x1000, 4096, 0, 0x00FFFFFFu);
        snprintf(d, sizeof d, "last unconstrained 0x%08X, low request 0x%08X", c, lo);
        check(c && lo && lo + 0x1000 - XBOX_CONTIG_BASE <= 16 * MB,
              "a request limited to the low 16 MB still fits", d);

        hi = xbox_ContiguousAllocEx(0x10000, 0x10000, 0x02800000u, 0x02FFFFFFu);
        snprintf(d, sizeof d, "got 0x%08X", hi);
        check(hi && hi - XBOX_CONTIG_BASE >= 0x02800000u &&
              hi + 0x10000 - XBOX_CONTIG_BASE <= 0x03000000u &&
              (hi & 0xFFFFu) == 0,
              "a request for a range above the fill lands in it, aligned", d);

        /* A caller-placed block that overlaps hi's last page still claims
         * the free pages after it, so they are not handed out again. */
        if (hi) {
            uint32_t after = hi + 0x10000, again;
            xbox_ContiguousClaim(after - 0x1000, 0x3000);
            again = xbox_ContiguousAllocEx(0x1000, 4096, after - XBOX_CONTIG_BASE,
                                           after - XBOX_CONTIG_BASE + 0x1FFF);
            snprintf(d, sizeof d, "got 0x%08X", again);
            check(again == 0, "a partly overlapped claim keeps its free pages", d);
        }
    }

    /* 8. Kernel-chosen virtual memory is 64 KB-aligned. A page-sized block
     * first, so the next request would land on a page boundary. */
    if (!ext && !va_page) {
        uint32_t b1 = 0, b2 = 0, b3 = 0;

        nt_alloc(0x1000, &b1);
        nt_alloc(0x3000, &b2);
        nt_alloc(0x11000, &b3);
        snprintf(d, sizeof d, "got 0x%08X, 0x%08X, 0x%08X", b1, b2, b3);
        check(b1 && b2 && b3 && !(b1 & 0xFFFF) && !(b2 & 0xFFFF) && !(b3 & 0xFFFF),
              "NtAllocateVirtualMemory addresses are 64 KB-aligned", d);
    }
    /* The same under RECOMP_NT_VA_ALIGN=4096: page-sized requests pack, the
     * second one page after the first. */
    if (va_page) {
        uint32_t b1 = 0, b2 = 0, b3 = 0;

        nt_alloc(0x1000, &b1);
        nt_alloc(0x1000, &b2);
        nt_alloc(0x3000, &b3);
        snprintf(d, sizeof d, "got 0x%08X, 0x%08X, 0x%08X", b1, b2, b3);
        check(b1 && b2 && b3 && !(b1 & 0xFFF) && b2 == b1 + 0x1000 && b3 == b2 + 0x1000,
              "RECOMP_NT_VA_ALIGN=4096: NtAllocateVirtualMemory packs pages", d);
    }

    /* 4. Above the RAM mirrors: [0x74000000, 0x7FFE0000) at 64 MB. */
    /* 9. A page allocation owns whole pages. */
    {
        uint32_t b, sz = 0x46500, small, st, nb = 0;

        st = nt_alloc_at(&nb, &sz, 0x3000);
        b = nb;
        small = xbox_HeapAlloc(64, 16);
        snprintf(d, sizeof d, "status 0x%08X, block 0x%08X size 0x%X, next 0x%08X",
                 st, b, sz, small);
        check(st == 0 && sz == 0x47000 && small && (small < b || small >= b + 0x47000),
              "NtAllocateVirtualMemory rounds to pages; the next block starts past them", d);

        /* The heap rounds a page-aligned request itself, whoever calls it. */
        b = xbox_HeapAlloc(0x46500, 4096);
        small = xbox_HeapAlloc(64, 16);
        snprintf(d, sizeof d, "block 0x%08X, next 0x%08X", b, small);
        check(b && small && (small < b || small >= b + 0x47000),
              "a page-aligned heap block owns whole pages", d);
    }

    /* ext-vma. Above the RAM mirrors: [0x74000000, 0x7FFE0000) at 64 MB. */
    {
        const uint32_t hi = 0x76000000u;
        uint32_t base, size, st, mbi[7];

        if (ext128) {
            check(!guest_vmem_active(),
                  "128 MB: the mirrors reach past user space, tracker stays off", NULL);
        } else if (!ext && !reclaim) {
            base = hi; size = 0x100000;
            st = nt_alloc_at(&base, &size, 0x2000);
            snprintf(d, sizeof d, "status 0x%08X, base 0x%08X", st, base);
            check(base != hi, "default: an explicit high base is not honoured", d);
        } else if (ext) {
            /* The layout's own reservations (the Windows placeholder window,
             * the POSIX span) cover this range; it must hand it over, or the
             * tracker finds nothing free and stays off. */
            check(guest_vmem_active(),
                  "the tracker is on: the layout handed its range over",
                  "\"could not reserve host memory\": the placeholder window "
                  "or the span still held the range");
            /* And the windows above it are still mapped: on Linux a span
             * grown to make room pushed the contiguous window onto a
             * neighbouring mapping. Writing to it faults if it is missing. */
            {
                uint32_t c = xbox_ContiguousAlloc(0x1000, 4096);
                if (c)
                    *G(c) = 0x5A5A5A5Au;
                check(c && *G(c) == 0x5A5A5A5Au,
                      "the contiguous window is mapped beside the tracker", NULL);
            }
            /* Reserve the exact address. */
            base = hi; size = 0x100000;
            st = nt_alloc_at(&base, &size, 0x2000);
            snprintf(d, sizeof d, "status 0x%08X, base 0x%08X", st, base);
            check(st == 0 && base == hi && size == 0x100000,
                  "reserve at 0x76000000 returns that address", d);

            /* Commit the first 64 KB and use it. */
            base = hi; size = 0x10000;
            st = nt_alloc_at(&base, &size, 0x1000);
            check(st == 0 && base == hi, "commit inside the reservation succeeds", NULL);
            *G(hi) = 0xC0FFEE01u;
            *G(hi + 0xFFFC) = 0xC0FFEE02u;
            check(*G(hi) == 0xC0FFEE01u && *G(hi + 0xFFFC) == 0xC0FFEE02u,
                  "the committed memory is real", NULL);

            /* Ask about both halves. */
            st = nt_query(hi, mbi);
            snprintf(d, sizeof d, "state 0x%X size 0x%X base 0x%X", mbi[4], mbi[3], mbi[1]);
            check(st == 0 && mbi[0] == hi && mbi[1] == hi && mbi[3] == 0x10000 &&
                  mbi[4] == 0x1000, "query: the committed part is MEM_COMMIT, 64 KB", d);
            st = nt_query(hi + 0x10000, mbi);
            snprintf(d, sizeof d, "state 0x%X size 0x%X base 0x%X", mbi[4], mbi[3], mbi[1]);
            check(st == 0 && mbi[0] == hi + 0x10000 && mbi[1] == hi &&
                  mbi[3] == 0xF0000 && mbi[4] == 0x2000,
                  "query: the rest is MEM_RESERVE, 960 KB, same allocation base", d);

            /* The same range again is a conflict, not a second grant. */
            base = hi; size = 0x100000;
            st = nt_alloc_at(&base, &size, 0x2000);
            snprintf(d, sizeof d, "status 0x%08X", st);
            check(st == 0xC0000018u, "reserving it again is STATUS_CONFLICTING_ADDRESSES", d);

            /* An address inside the mirrors would alias live memory. */
            base = 0x10000000u; size = 0x100000;
            st = nt_alloc_at(&base, &size, 0x2000);
            snprintf(d, sizeof d, "status 0x%08X", st);
            check(st == 0xC0000018u, "an address inside the mirrors is refused", d);
            st = nt_query(0x10000000u, mbi);
            snprintf(d, sizeof d, "state 0x%X", mbi[4]);
            check(st == 0 && mbi[4] == 0x2000,
                  "query: the mirrors read as reserved, so a scanner moves on", d);

            /* base = 0 still comes from the heap, below the mirrors. */
            st = nt_alloc(0x10000, &base);
            snprintf(d, sizeof d, "status 0x%08X, base 0x%08X", st, base);
            check(st == 0 && base && base < 0x04000000u,
                  "base = 0 still comes from the heap", d);

            /* Release gives the range back. */
            st = nt_release(hi);
            snprintf(d, sizeof d, "status 0x%08X", st);
            check(st == 0, "release of the reservation succeeds", d);
            st = nt_query(hi, mbi);
            check(st == 0 && mbi[4] == 0x10000, "query: it reads as MEM_FREE again", NULL);
            base = hi; size = 0x100000;
            st = nt_alloc_at(&base, &size, 0x3000);
            check(st == 0 && base == hi && *G(hi) == 0,
                  "reserving it again works, and the memory is zero", NULL);
        }
    }

done:
    xbox_MemoryLayoutShutdown();
    free(xbe);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
