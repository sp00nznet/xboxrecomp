/*
 * The kernel exports a title reads as variables: their import slot must hold
 * the address of the variable, never the address of a function thunk, no two
 * may share storage, and the two clocks must run.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef void (*guest_fn)(void);
extern ptrdiff_t g_xbox_mem_offset;
guest_fn recomp_lookup(uint32_t va);
guest_fn recomp_lookup(uint32_t va) { (void)va; abort(); }
guest_fn recomp_lookup_manual(uint32_t va);
guest_fn recomp_lookup_manual(uint32_t va) { (void)va; abort(); }

/* Every data export, with the size of what a title finds there. An object type
 * is only ever compared by address. */
static const struct { unsigned ordinal, size; } exports[] = {
    {  16,   4 }, {  22,   4 }, {  30,   4 }, {  31,   4 }, {  40,   4 }, {  41,   8 },
    {  42,   8 }, {  64,   4 }, {  70,   4 }, {  71,   4 }, {  88,   1 }, {  89,   1 },
    { 102,  32 }, { 120,  12 }, { 154,  12 }, { 156,   4 }, { 157,   4 }, { 162,  20 },
    { 164,   4 }, { 240,   4 }, { 245,  48 }, { 249,   4 }, { 259,   4 }, { 321,  16 },
    { 322,   8 }, { 323,  16 }, { 324,   8 }, { 325,  16 }, { 326,   8 }, { 353,  16 },
    { 354, 256 }, { 355, 284 }, { 356,   4 }, { 357, 512 },
};
#define COUNT (sizeof exports / sizeof exports[0])
enum { THUNKS = 0x10000 };

static uint8_t *memory;
static int failures;
#define G32(va) (*(volatile uint32_t *)(memory + (va)))

static uint32_t address_of(unsigned ordinal)
{
    unsigned i;
    for (i = 0; exports[i].ordinal != ordinal; i++)
        ;
    return G32(THUNKS + 4 * i);
}

static void check(int ok, const char *what)
{
    if (!ok) { printf("FAIL %s\n", what); failures++; }
}

/* The way a title reads a KSYSTEM_TIME. */
static uint64_t read_time(uint32_t va)
{
    uint32_t low, high;
    do {
        high = G32(va + 4);
        low = G32(va);
    } while (high != G32(va + 8));
    return (uint64_t)high << 32 | low;
}

int main(void)
{
    uint64_t system, interrupt;
    LARGE_INTEGER now;

    memory = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory)
        return 10;
    g_xbox_mem_offset = (ptrdiff_t)memory;
    for (unsigned i = 0; i < COUNT; i++)
        G32(THUNKS + 4 * i) = 0x80000000u | exports[i].ordinal;
    xbox_kernel_set_thunk_address(THUNKS, COUNT);
    xbox_kernel_bridge_init();

    for (unsigned i = 0; i < COUNT; i++) {
        uint32_t a = G32(THUNKS + 4 * i);

        if (a < XBOX_KERNEL_DATA_BASE
            || a + exports[i].size > XBOX_KERNEL_DATA_BASE + XBOX_KERNEL_DATA_SIZE) {
            printf("FAIL ordinal %u: %08X is not in the kernel data page\n", exports[i].ordinal, a);
            failures++;
        }
        for (unsigned j = 0; j < i; j++) {
            uint32_t b = G32(THUNKS + 4 * j);
            if (a < b + exports[j].size && b < a + exports[i].size) {
                printf("FAIL ordinals %u and %u share storage\n", exports[j].ordinal, exports[i].ordinal);
                failures++;
            }
        }
    }
    if (failures)
        return 1;

    check(memory[address_of(88)] == 0 && memory[address_of(89)] == 1, "no debugger is present");

    system = read_time(address_of(154));
    interrupt = read_time(address_of(120));
    xbox_KeQuerySystemTime(&now);
    check(system != 0 && (uint64_t)now.QuadPart - system < 10u * 10000000u,
          "KeSystemTime is the system time");
    Sleep(50);
    xbox_KernelClocksTick();
    check(read_time(address_of(154)) > system, "KeSystemTime runs");
    check(read_time(address_of(120)) > interrupt, "KeInterruptTime runs");

    if (!failures)
        puts("PASS kernel data exports: 34 variables in their own storage, both clocks run");
    return failures != 0;
}
