/*
 * Kernel exports take their arguments where the title puts them.
 *
 * A stdcall export pops its own arguments, so a wrong size shifts the
 * caller's stack and its saved registers come back one slot off, far from the
 * call. A fastcall export gets its first two arguments in ecx and edx; a
 * bridge that reads those from the stack works on whatever the caller had
 * there. tools/kernel_audit/test_bridge_ordinals.py checks the size of every
 * export; this calls the ones with an effect through the thunk, as a title
 * does.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*guest_fn)(void);
extern guest_fn recomp_lookup_kernel(uint32_t);
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

enum { THUNKS = 0x10000, STACK = 0x20000, DATA = 0x30000, ROUTINE = 0x40000 };

static uint8_t *memory;
static unsigned imports;
static int failures;
static uint32_t thread_context;

#define G32(va) (*(uint32_t *)(memory + (va)))

/* The title's thread routine: keeps the one argument it was given. */
static void thread_routine(void) { thread_context = G32(g_esp + 4); g_esp += 8; }

guest_fn recomp_lookup(uint32_t va);
guest_fn recomp_lookup(uint32_t va) { return va == ROUTINE ? thread_routine : NULL; }
guest_fn recomp_lookup_manual(uint32_t va);
guest_fn recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

/* Every export called below, so that the thunk table can be built once. */
static const unsigned ordinals[] = { 19, 20, 21, 32, 33, 34, 51, 254, 283, 307, 318 };
#define COUNT (sizeof ordinals / sizeof ordinals[0])

/* Call an export with ecx, edx and n stack arguments. */
static uint32_t call(unsigned ordinal, uint32_t ecx, uint32_t edx, int n, const uint32_t *args)
{
    unsigned i;

    for (i = 0; ordinals[i] != ordinal; i++)
        ;
    G32(STACK) = 0x12345678u;                       /* return address */
    for (int k = 0; k < n; k++)
        G32(STACK + 4 + 4 * k) = args[k];
    G32(STACK + 4 + 4 * n) = 0xA5A5A507u;           /* the caller's next slot */
    g_esp = STACK;
    g_ecx = ecx;
    g_edx = edx;
    g_eax = 0xDEADDEADu;
    recomp_lookup_kernel(G32(THUNKS + 4 * i))();
    if (g_esp != STACK + 4u + 4u * n || G32(STACK + 4 + 4 * n) != 0xA5A5A507u) {
        printf("FAIL ordinal %u: esp %+d, expected %+d\n", ordinal,
               (int)(g_esp - STACK), 4 + 4 * n);
        failures++;
    }
    return g_eax;
}

static void check(int ok, const char *what)
{
    if (!ok) { printf("FAIL %s\n", what); failures++; }
}

static uint64_t g64(uint32_t va) { return G32(va) | (uint64_t)G32(va + 4) << 32; }
static void set64(uint32_t va, uint64_t v) { G32(va) = (uint32_t)v; G32(va + 4) = (uint32_t)(v >> 32); }

/* RtlExtendedMagicDivide, the way a compiler or a title uses it. */
static int64_t magic_divide(int64_t dividend, uint64_t magic, int shift)
{
    uint32_t a[5] = { (uint32_t)dividend, (uint32_t)((uint64_t)dividend >> 32),
                      (uint32_t)magic, (uint32_t)(magic >> 32), (uint32_t)shift };

    call(283, 0, 0, 5, a);
    return (int64_t)(g_eax | (uint64_t)g_edx << 32);
}

int main(void)
{
    const uint32_t head = DATA + 0x40, one = DATA + 0x50, two = DATA + 0x60;
    uint32_t a[5];

    memory = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory)
        return 10;
    g_xbox_mem_offset = (ptrdiff_t)memory;
    for (imports = 0; imports < COUNT; imports++)
        G32(THUNKS + 4 * imports) = 0x80000000u | ordinals[imports];
    xbox_kernel_set_thunk_address(THUNKS, COUNT);
    xbox_kernel_bridge_init();

    /* InterlockedCompareExchange(ecx = destination, edx = exchange, comparand) */
    G32(DATA) = 5;
    a[0] = 5;
    check(call(51, DATA, 9, 1, a) == 5 && G32(DATA) == 9, "compare-exchange that matches");
    check(call(51, DATA, 1, 1, a) == 9 && G32(DATA) == 9, "compare-exchange that does not");

    /* ExInterlockedCompareExchange64(ecx = destination, edx = &exchange, &comparand) */
    set64(DATA, 0x1122334455667788u);
    set64(DATA + 8, 0x99AABBCCDDEEFF00u);
    set64(DATA + 16, 0x1122334455667788u);
    a[0] = DATA + 16;
    call(21, DATA, DATA + 8, 1, a);
    check(g_eax == 0x55667788u && g_edx == 0x11223344u, "64-bit compare-exchange, old value");
    check(g64(DATA) == 0x99AABBCCDDEEFF00u, "64-bit compare-exchange, new value");

    /* ExInterlockedAddLargeInteger(addend, increment, lock) */
    set64(DATA, 0xFFFFFFFFu);
    a[0] = DATA; a[1] = 2; a[2] = 1; a[3] = DATA + 0x20;
    call(19, 0, 0, 4, a);
    check(g_eax == 0xFFFFFFFFu && g_edx == 0 && g64(DATA) == 0x200000001u, "64-bit add");

    /* ExInterlockedAddLargeStatistic(ecx = addend, edx = unsigned increment) */
    set64(DATA, 1);
    call(20, DATA, 0xFFFFFFFFu, 0, NULL);
    check(g64(DATA) == 0x100000000u, "statistic add");

    /* The interlocked lists: ecx = head, edx = entry. */
    G32(head) = G32(head + 4) = head;
    check(call(34, head, 0, 0, NULL) == 0, "remove from an empty list");
    check(call(32, head, one, 0, NULL) == 0, "insert at the head of an empty list");
    check(call(33, head, two, 0, NULL) == one, "insert at the tail");
    check(G32(head) == one && G32(one) == two && G32(two) == head
          && G32(head + 4) == two && G32(two + 4) == one && G32(one + 4) == head,
          "links after two inserts");
    check(call(34, head, 0, 0, NULL) == one && G32(head) == two && G32(two + 4) == head,
          "remove the first");
    check(call(34, head, 0, 0, NULL) == two && G32(head) == head && G32(head + 4) == head,
          "remove the last");

    check(call(307, 0x11223344u, 0, 0, NULL) == 0x44332211u, "RtlUlongByteSwap");
    check((call(318, 0xABCD1122u, 0, 0, NULL) & 0xFFFFu) == 0x2211u, "RtlUshortByteSwap");

    /* 10,000,000 (seconds to 100 ns units) and 10,000 (milliseconds), the two
     * constants the console's own time conversions use. */
    check(magic_divide(123456789012345678, 0xD6BF94D5E57A42BDu, 23) == 12345678901,
          "divide by 10,000,000");
    check(magic_divide(-123456789012345678, 0xD6BF94D5E57A42BDu, 23) == -12345678901,
          "divide a negative by 10,000,000");
    check(magic_divide(987654321, 0xD1B71758E219652Cu, 13) == 98765, "divide by 10,000");

    /* PsCreateSystemThread(&handle, &id, routine, context, debugger thread).
     * The first thread is the title's main one and runs inside the call. */
    a[0] = DATA; a[1] = 0; a[2] = ROUTINE; a[3] = 0xCAFE0001u; a[4] = 0;
    call(254, 0, 0, 5, a);
    check(thread_context == 0xCAFE0001u, "the thread routine ran with its context");

    if (!failures)
        puts("PASS kernel arguments: stack sizes, fastcall registers, results");
    return failures != 0;
}
