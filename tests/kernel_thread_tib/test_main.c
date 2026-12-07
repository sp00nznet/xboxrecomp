/*
 * A new thread's TIB starts at that thread's own IRQL.
 *
 * xbox_AllocThreadTib copies the main thread's TIB, and KPCR.Irql
 * (fs:[0x24]) lies inside the copy. The new thread runs alongside the main
 * one, so a copy made while the main thread was at DISPATCH_LEVEL gave it a
 * raised level, and the byte is only rewritten when the thread's own level
 * changes. Code that reads fs:[0x24] directly (a CRT's thread-data free)
 * then took the thread as raised: MechAssault bug-checked 0xA at a worker's
 * exit with the thread at PASSIVE_LEVEL.
 *
 * Checked, with the main TIB's byte at DISPATCH_LEVEL:
 *   - the new TIB's IRQL byte is the allocating thread's level (PASSIVE);
 *   - the rest of the copy is unchanged: a field the title filled in is
 *     inherited, and the SEH chain is the new thread's own.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* Zero bytes in the stand-in XBE's header page, mapped at its base: a TLS
 * directory with no data, so the image has TLS and threads get a TIB. */
#define TLS_DIR_VA  0x00010F00u
#define XBE_TLS_ADDR_OFFSET 0x012C

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static uint8_t *G8(uint32_t va) { return (uint8_t *)(xbox_GetMemoryOffset() + (ptrdiff_t)va); }
static uint32_t *G32(uint32_t va) { return (uint32_t *)G8(va); }

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "test.xbe";
    char detail[96];
    uint8_t *xbe;
    long xbe_len;
    uint32_t tib;
    FILE *f;

    setvbuf(stdout, NULL, _IONBF, 0);
    f = fopen(path, "rb");
    if (!f) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    xbe_len = ftell(f);
    fseek(f, 0, SEEK_SET);
    xbe = malloc((size_t)xbe_len);
    if (!xbe || fread(xbe, 1, (size_t)xbe_len, f) != (size_t)xbe_len) {
        printf("cannot read %s\n", path);
        return 2;
    }
    fclose(f);
    *(uint32_t *)(xbe + XBE_TLS_ADDR_OFFSET) = TLS_DIR_VA;

    if (!xbox_MemoryLayoutInit(xbe, (size_t)xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }

    /* The main thread caught at DISPATCH_LEVEL, and a field it filled in. */
    *G8(XBOX_TIB_MAIN + 0x24) = 2;
    *G32(XBOX_TIB_MAIN + 0x08) = 0x12345678u;

    tib = xbox_AllocThreadTib();
    if (!tib) {
        puts("xbox_AllocThreadTib returned 0: the image has no TLS");
        return 2;
    }

    snprintf(detail, sizeof detail, "byte %u, thread at %d",
             *G8(tib + 0x24), xbox_IrqlCurrent());
    check(*G8(tib + 0x24) == (uint8_t)xbox_IrqlCurrent(),
          "new TIB's KPCR.Irql is the allocating thread's level", detail);
    check(*G32(tib + 0x08) == 0x12345678u,
          "other TIB fields are still copied from the main thread", NULL);
    check(*G32(tib + 0x00) == 0xFFFFFFFFu,
          "new TIB has its own, empty SEH chain", NULL);
    check(*G8(XBOX_TIB_MAIN + 0x24) == 2,
          "main thread's TIB is left alone", NULL);

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
