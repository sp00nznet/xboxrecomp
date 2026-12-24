/*
 * RtlUnwind runs the handlers between the caller and the target frame on
 * whatever stack the caller is on. A __finally block and the destructors a
 * C++ throw passes over depend on it.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef void (*guest_fn)(void);
extern guest_fn recomp_lookup_kernel(uint32_t);
extern RECOMP_TLS uint32_t g_esp;
extern ptrdiff_t g_xbox_mem_offset;

enum { THUNKS = 0x10000, HANDLER = 0x40000, FRAMES = 3 };

static uint8_t *memory;
static int failures, ran;
static uint32_t order[8];
#define G32(va) (*(uint32_t *)(memory + (va)))

/* The title's handler(record, frame, context, dispatcher): cdecl. */
static void handler(void)
{
    if (ran < 8 && (G32(G32(g_esp + 4) + 4) & 2))   /* EXCEPTION_UNWINDING */
        order[ran] = G32(g_esp + 8);
    ran++;
    g_esp += 4;
}

guest_fn recomp_lookup(uint32_t va);
guest_fn recomp_lookup(uint32_t va) { return va == HANDLER ? handler : NULL; }
guest_fn recomp_lookup_manual(uint32_t va);
guest_fn recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

/* Three frames, 0x100 apart, above esp; unwind to the one after them. */
static void unwind(const char *where, uint32_t esp, uint32_t corrupt, int expected)
{
    uint32_t frame[FRAMES + 1], i;

    for (i = 0; i <= FRAMES; i++)
        frame[i] = esp + 0x100 * (i + 1);
    for (i = 0; i <= FRAMES; i++) {
        G32(frame[i]) = i < FRAMES ? frame[i + 1] : 0xFFFFFFFFu;
        G32(frame[i] + 4) = HANDLER;
    }
    if (corrupt)
        G32(frame[1]) = corrupt;
    G32(XBOX_FS_BASE) = frame[0];

    ran = 0;
    g_esp = esp;
    G32(esp) = 0x12345678u;             /* return address */
    G32(esp + 4) = frame[FRAMES];       /* TargetFrame */
    G32(esp + 8) = G32(esp + 12) = G32(esp + 16) = 0;
    recomp_lookup_kernel(G32(THUNKS))();

    if (ran != expected) {
        printf("FAIL %s: %d handlers ran, expected %d\n", where, ran, expected);
        failures++;
    }
    for (i = 0; (int)i < ran && i < FRAMES; i++)
        if (order[i] != frame[i]) {
            printf("FAIL %s: handler %u got frame %08X, expected %08X\n",
                   where, i, order[i], frame[i]);
            failures++;
        }
    if (G32(XBOX_FS_BASE) != frame[FRAMES] || g_esp != esp + 20) {
        printf("FAIL %s: fs:[0] %08X, esp %+d\n", where, G32(XBOX_FS_BASE), (int)(g_esp - esp));
        failures++;
    }
}

int main(void)
{
    memory = VirtualAlloc(NULL, 32 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory)
        return 10;
    g_xbox_mem_offset = (ptrdiff_t)memory;
    G32(THUNKS) = 0x80000000u | 312;
    xbox_kernel_set_thunk_address(THUNKS, 1);
    xbox_kernel_bridge_init();

    unwind("main stack", XBOX_STACK_TOP - 0x8000, 0, 3);
    unwind("worker stack", XBOX_STACK_TOP + 0x40000, 0, 3);
    /* A chain that leaves the stack is cut there, on either. */
    unwind("main stack, broken chain", XBOX_STACK_TOP - 0x8000, 0x00012344u, 2);
    unwind("worker stack, broken chain", XBOX_STACK_TOP + 0x40000, 0x00012344u, 2);
    unwind("worker stack, chain far away", XBOX_STACK_TOP + 0x40000, 0x7FFF0000u, 2);

    if (!failures)
        puts("PASS RtlUnwind: handlers run on the main and on a worker stack");
    return failures != 0;
}
