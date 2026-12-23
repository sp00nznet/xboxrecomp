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
 *   heap-split-off RECOMP_HEAP_SPLIT=0: reuse hands a freed block over whole
 *                 again, as before the split.
 *   heap-reclaim  RECOMP_HEAP_RECLAIM=1. Each check fails without the fix:
 *
 *   1. A small request after a large free takes only what it needs. Reuse used
 *      to hand over the whole block, so a 16-byte request could take 2 MB.
 *   2. Freeing three neighbours in an awkward order merges all three. Merging
 *      left an empty slot behind that later frees did not step over, so the
 *      third block never joined the other two.
 *   2b. A live block before a run of merged frees is still found by address.
 *      A merge zeroed the emptied slot's address, which broke the binary
 *      search, so naming the block (MmGetPhysicalAddress) was lost.
 *   2c. A block carved from the front of a merged run is found by address in
 *      its second half. The empty slots after the reused one kept addresses
 *      from inside the carved block, so lookups there found the free remainder.
 *   2d. The free piece an aligned request leaves in front of itself is found
 *      by address once it is a block again. The empty slots behind the aligned
 *      block kept addresses below it, so lookups in the front piece answered
 *      with the aligned block.
 *   3. NtFreeVirtualMemory(MEM_RELEASE) on memory NtAllocateVirtualMemory took
 *      from the heap gives it back. It handed the 32-bit guest slot to the host
 *      VirtualFree as a pointer, which failed, so none of it ever returned.
 *   5. MEM_DECOMMIT then MEM_COMMIT on heap memory gives zeroed pages, as on
 *      the console. Both were no-ops, so the old contents came back.
 *   6. MmFreeContiguousMemory gives a contiguous block back and the next
 *      request of that size reuses it; the default never reuses one.
 *   7. (default too) MmAllocateContiguousMemoryEx's physical range is
 *      honoured. A request limited to the low 16 MB still succeeds once
 *      unconstrained requests have filled up to it -- XDK D3D's visibility
 *      test report pages ask for exactly that, and a bump pointer refused
 *      every one -- and a request for a range above the pointer lands in it.
 *   9. (default too) Contiguous pages a title made read-only (MmSetAddressProtect)
 *      and freed come back writable and zeroed, reused by the allocator or
 *      asked for by physical range. Zeroing them faulted.
 *  10. (default too) NtAllocateVirtualMemory with no base returns a 64 KB-
 *      aligned address, as on the console. It returned page-aligned ones.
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
    int ext128 = !strcmp(mode, "ext-vma-128");
    int ext = ext128 || !strcmp(mode, "ext-vma");
    int avoid = !strcmp(mode, "contig-avoid-image");
    int split_off = !strcmp(mode, "heap-split-off");
    size_t xbe_len = 0;
    unsigned char *xbe;
    char d[160];
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!reclaim && !ext && !avoid && !split_off && strcmp(mode, "default")) {
        printf("unknown mode '%s'\n", mode);
        return 2;
    }
    if (reclaim)
        set_env("RECOMP_HEAP_RECLAIM", "1");
    if (ext)
        set_env("RECOMP_EXT_VMA", "1");
    if (avoid)
        set_env("RECOMP_CONTIG_AVOID_IMAGE", "1");
    if (split_off)
        set_env("RECOMP_HEAP_SPLIT", "0");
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

    /* 0. A contiguous block and the loaded image share physical numbers
     * unless RECOMP_CONTIG_AVOID_IMAGE keeps the block out of the image. */
    if (!ext) {
        uint32_t c = xbox_ContiguousAlloc(1024u * 1024u, 4096);
        uint32_t phys = c - XBOX_CONTIG_BASE;
        int overlaps = phys < g_xbox_image_hi && phys + 1024u * 1024u > g_xbox_image_lo;
        snprintf(d, sizeof d, "block 0x%08X, image 0x%08X..0x%08X",
                 c, g_xbox_image_lo, g_xbox_image_hi);
        if (avoid)
            check(c && !overlaps, "avoid-image: a 1 MB block lands outside the image", d);
        else
            check(c && overlaps, "a 1 MB block still fills from the bottom by default", d);
        xbox_ContiguousFree(c);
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

    /* 2. Three neighbours freed so that the third meets an empty slot. */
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

    /* 2d. An aligned request that takes the end of a merged run leaves a free
     * piece in front and empty slots behind it with addresses from inside that
     * piece. Every address of the piece, allocated again, must find it. As in
     * 2c the holes before the run are filled first; a live block right after
     * the run keeps the request from leaving a free piece behind it too. */
    if (reclaim) {
        enum { RUN = 512, PIECE = 64, PAGE = 4096 };
        uint32_t run[RUN], end, guard, start, aligned, front;
        int k = 0, first = 0, tries, missed = 0;

        for (tries = 0; k < RUN && tries < 64 * RUN; tries++) {
            uint32_t p = xbox_HeapAlloc(PIECE, 16);
            if (k && p != run[k - 1] + PIECE)
                k = 0;
            run[k++] = p;
        }
        snprintf(d, sizeof d, "%d in a row after %d", k, tries);
        check(k == RUN, "a second run of pieces back to back", d);
        if (k == RUN) {
            end = run[RUN - 1] + PIECE;
            guard = xbox_HeapAlloc(PIECE, 16);
            snprintf(d, sizeof d, "got 0x%08X, expected 0x%08X", guard, end);
            check(guard == end, "a live block follows the run", d);
            /* Free from about a quarter into a page: the front piece is then
             * most of that page, whatever the run's own alignment. */
            while (run[first] % PAGE < PAGE / 4 || run[first] % PAGE >= PAGE / 2)
                first++;
            for (k = first; k < RUN; k++)
                xbox_HeapFree(run[k]);       /* each merges into run[first] */
            start = (run[first] + PAGE - 1) & ~(uint32_t)(PAGE - 1);
            aligned = xbox_HeapAlloc(end - start, PAGE);
            front = xbox_HeapAlloc(start - run[first], 16);
            snprintf(d, sizeof d, "got 0x%08X and 0x%08X, expected 0x%08X and 0x%08X",
                     aligned, front, start, run[first]);
            check(aligned == start && front == run[first],
                  "an aligned request takes the run's end, the next its front", d);
            xbox_PhysNoteRamName(front);
            for (k = 0; k < (int)(start - front); k += 16)
                missed += !xbox_PhysRamNamedAt(front + (uint32_t)k);
            snprintf(d, sizeof d, "%d of %u lookups missed", missed, (start - front) / 16);
            check(missed == 0, "the front piece is found at every address", d);
        }
    }

    /* 3. Releasing NtAllocateVirtualMemory memory returns it. */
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

    /* 6. Contiguous memory can be given back. */
    if (!ext) {
        uint32_t c1 = xbox_ContiguousAlloc(0x20000, 4096);
        uint32_t c2;

        snprintf(d, sizeof d, "free said %d", xbox_ContiguousFree(c1));
        c2 = xbox_ContiguousAlloc(0x20000, 4096);
        if (reclaim) {
            char d2[160];
            snprintf(d2, sizeof d2, "%s, got 0x%08X, expected 0x%08X", d, c2, c1);
            check(c1 && c2 == c1, "a freed contiguous block is reused", d2);
        } else {
            check(c1 && c2 != c1, "default: contiguous memory is never reused", d);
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

    /* 7. The physical range of MmAllocateContiguousMemoryEx is honoured. */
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
    if (!ext) {
        uint32_t b1 = 0, b2 = 0, b3 = 0;

        nt_alloc(0x1000, &b1);
        nt_alloc(0x3000, &b2);
        nt_alloc(0x11000, &b3);
        snprintf(d, sizeof d, "got 0x%08X, 0x%08X, 0x%08X", b1, b2, b3);
        check(b1 && b2 && b3 && !(b1 & 0xFFFF) && !(b2 & 0xFFFF) && !(b3 & 0xFFFF),
              "NtAllocateVirtualMemory addresses are 64 KB-aligned", d);
    }

    /* 4. Above the RAM mirrors: [0x74000000, 0x7FFE0000) at 64 MB. */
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

    xbox_MemoryLayoutShutdown();
    free(xbe);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
