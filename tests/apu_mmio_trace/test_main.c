/* The APU's MMIO hook runs on every trapped register access, on the title's
 * thread. It reads RECOMP_APU_TRACE once, not once per access: a getenv
 * searches the whole environment.
 *
 * Links the hook alone, with a register model and an environment reader that
 * count their calls. The argument is the switch's value. */
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apu.h"

extern MCPXAPUState *g_apu_state;
bool apu_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                          uint32_t fault_xbox_va, int is_write);

static int s_switch, s_env_reads, s_reg_reads;

int apu_env_on(const char *name)
{
    s_env_reads += strcmp(name, "RECOMP_APU_TRACE") == 0;
    return s_switch;
}

uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint32_t addr, unsigned int size)
{
    (void)d; (void)addr; (void)size;
    s_reg_reads++;
    return 0x1234;
}

void mcpx_apu_mmio_write(MCPXAPUState *d, uint32_t addr, uint64_t val, unsigned int size)
{
    (void)d; (void)addr; (void)val; (void)size;
}

int main(int argc, char **argv)
{
    static const uint8_t code[16] = { 0x8B, 0x01 };      /* mov eax, [rcx] */
    static uint32_t state[4];
    enum { ACCESSES = 1000, TRACED = 400 };
    int i, fail = 0, want;

    s_switch = argc > 1 && atoi(argv[1]);
    g_apu_state = (MCPXAPUState *)state;                 /* never looked into */
    for (i = 0; i < ACCESSES; i++) {
        CONTEXT ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.Rip = (DWORD64)(uintptr_t)code;
        if (!apu_hook_handle_mmio(&ctx, 0, 0xFE802000u, 0)
                || (uint32_t)ctx.Rax != 0x1234)
            fail = 1;
    }
    /* The trace reads the register again for each line it prints. */
    want = ACCESSES + (s_switch ? TRACED : 0);
    printf("%d accesses: served %s, %d register reads (expected %d), "
           "%d environment reads (expected 1)\n", ACCESSES, fail ? "FAIL" : "ok",
           s_reg_reads, want, s_env_reads);
    if (s_reg_reads != want || s_env_reads != 1)
        fail = 1;
    printf("%s\n", fail ? "FAIL" : "apu mmio trace: ok");
    return fail;
}
