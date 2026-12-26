/*
 * The kernel thunk walk (xbox_kernel_bridge_init, kernel_bridge.c).
 *
 * Besides the header-declared run, the walk looks up to 16 entries below the
 * base for further import runs the linker put there (Halo has one). It used to
 * take any word with the high bit set for an ordinal marker. On BLiNX 1 the
 * table opens .rdata and the words below it are the tail of the XPP code
 * section, so two code words (C3 5B C9 C3 and 00 5F 5E 8B) became "extra
 * thunks" with garbage ordinals, and the walk overwrote them with synthetic
 * VAs. The walk now needs the previous run's NULL terminator right below the
 * base, and stops at the first word that is neither a NULL separator nor a
 * marker carrying an ordinal the kernel exports.
 *
 *   kernel_thunk_walk_test halo|code_below|garbage_after_null
 *
 * Each case lays out a synthetic table in a buffer standing in for guest
 * memory, runs the walk once (it resolves once per process) and checks which
 * words it rewrote. Cross-platform; no title or game files.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern ptrdiff_t g_xbox_mem_offset;

#define BASE_VA   0x10040u      /* the header-declared table */
#define COUNT     3u
#define SYNTH_VA  0xFE000000u   /* KERNEL_VA_BASE: slot n sits at +4n */
#define MARK(o)   (0x80000000u | (uint32_t)(o))

static int failures;
static uint8_t *mem;

static uint32_t *word(int index)   /* index 0 = base, -1 = the word below */
{
    return (uint32_t *)(mem + BASE_VA + 4 * index);
}

static void check(int ok, const char *what)
{
    printf("  %-64s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

/* The main run: three function imports (173 MmGetPhysicalAddress, 219
 * NtReadFile, 1 AvGetSavedDataAddress) and the NULL that ends it. */
static void lay_main_run(void)
{
    *word(0) = MARK(173);
    *word(1) = MARK(219);
    *word(2) = MARK(1);
    *word(3) = 0;
}

static void check_main_run(void)
{
    int i, ok = 1;
    for (i = 0; i < (int)COUNT; i++)
        ok &= *word(i) == SYNTH_VA + 4u * (uint32_t)i;
    check(ok, "the main run is rewritten to slots 0..2");
    check(*word(3) == 0, "... and its terminator is left alone");
}

int main(int argc, char **argv)
{
    const char *which = argc > 1 ? argv[1] : "";
    uint32_t below[17];
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) { printf("no guest memory stand-in\n"); return 1; }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    lay_main_run();

    if (strcmp(which, "halo") == 0) {
        /* Halo 2276: a run of three at base-0x10 (52, 51, 5), its NULL at
         * base-4, then unrelated data with the high bit clear. */
        *word(-1) = 0;
        *word(-2) = MARK(5);
        *word(-3) = MARK(51);
        *word(-4) = MARK(52);
        *word(-5) = 0x3F800000u;   /* 1.0f */
    } else if (strcmp(which, "code_below") == 0) {
        /* BLiNX 1: the table opens .rdata, and XPP's code ends right below
         * it. No NULL terminator, so no run, whatever the high bits say. */
        *word(-1) = 0x90C3C95Bu;
        for (i = 2; i <= 16; i++)
            *word(-i) = (i & 1) ? 0xC3C95BC3u : 0x8B5E5F00u;
    } else if (strcmp(which, "garbage_after_null") == 0) {
        /* A NULL below the base, then a word with the high bit set but no
         * exported ordinal (0xFFFFFFFF), then a plausible marker:
         * the scan ends at the garbage and never reaches the marker. */
        *word(-1) = 0;
        *word(-2) = 0;
        *word(-3) = 0xFFFFFFFFu;
        *word(-4) = MARK(52);
        *word(-5) = 0xC3C95BC3u;
    } else {
        printf("usage: kernel_thunk_walk_test halo|code_below|garbage_after_null\n");
        return 2;
    }
    for (i = 1; i <= 16; i++)
        below[i] = *word(-i);

    xbox_kernel_set_thunk_address(BASE_VA, COUNT);
    xbox_kernel_bridge_init();
    printf("%s\n", which);
    check_main_run();

    if (strcmp(which, "halo") == 0) {
        /* Parked above the main run at slot COUNT + i for the word base-4i. */
        check(*word(-2) == SYNTH_VA + 4u * (COUNT + 2), "ordinal 5 at base-8 goes to slot 5");
        check(*word(-3) == SYNTH_VA + 4u * (COUNT + 3), "ordinal 51 at base-0xC goes to slot 6");
        check(*word(-4) == SYNTH_VA + 4u * (COUNT + 4), "ordinal 52 at base-0x10 goes to slot 7");
        check(recomp_lookup_kernel(*word(-4)) != NULL, "... and slot 7 dispatches");
        check(*word(-1) == 0 && *word(-5) == below[5], "the NULL and the data below are untouched");
    } else {
        int same = 1;
        for (i = 1; i <= 16; i++)
            same &= *word(-i) == below[i];
        check(same, "no word below the base is rewritten");
    }

    printf("%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
