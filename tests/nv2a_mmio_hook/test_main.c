/* The NV2A MMIO hook, driven the way a fault handler drives it: a CONTEXT
 * whose Rip points at real x86-64 instruction bytes, and the guest address of
 * a PVIDEO register. Nothing faults and the bytes are never executed.
 *
 * tests/mmio_decode covers the decoder itself; this covers that the hook uses
 * it, and that the access reaches the register model.
 *
 * Run with: ctest --test-dir <build> */
#include "nv2a_state.h"
#include "nv2a_mmio_hook.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

static int s_failures;

#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); s_failures++; } } while (0)

#define PVIDEO_VA 0xFD008000u               /* PVIDEO's block, guest address */
#define PLAIN     NV_PVIDEO_COLOR_KEY       /* a register that only stores   */

#define F_CF 0x0001u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_OF 0x0800u
#define F_ALL (F_CF | F_ZF | F_SF | F_OF)

static CONTEXT s_ctx;
static uint8_t s_code[16];

/* Hand the hook one instruction accessing PVIDEO register `reg`. NOPs follow
 * it, as the next instructions would. Returns how far Rip moved, or -1 when
 * the hook declined the instruction. */
static int step(uint32_t reg, int is_write, const char *code, int len)
{
    int moved;
    bool handled;

    memset(s_code, 0x90, sizeof(s_code));
    memcpy(s_code, code, len);
    s_ctx.Rip = (DWORD64)(uintptr_t)s_code;
    handled = nv2a_hook_handle_mmio(&s_ctx, 0, PVIDEO_VA + reg, is_write);
    moved = (int)(s_ctx.Rip - (DWORD64)(uintptr_t)s_code);
    if (handled)
        return moved;
    CHECK(moved == 0, "a declined instruction moved Rip by %d", moved);
    return -1;
}

/* Through the scanout's snapshot, which takes the PVIDEO lock: a hook that
 * kept the lock would hang here. */
static uint32_t reg_get(uint32_t reg)
{
    static uint32_t regs[0x1000 / 4];

    CHECK(nv2a_hook_pvideo_snapshot(regs), "no snapshot with a model");
    return regs[reg / 4];
}

static void reg_set(uint32_t reg, uint32_t val)
{
    nv2a_mmio_write(nv2a_get_state(), 0x8000u + reg, val, 4);
}

static void mov_reads_and_writes(void)
{
    int n;

    s_ctx.Rcx = 0xFFFFFFFF12345678ull;
    n = step(PLAIN, 1, "\x89\x08", 2);              /* mov [rax], ecx */
    CHECK(n == 2 && reg_get(PLAIN) == 0x12345678u,
          "mov [reg], ecx: step %d, want 2; register %08X", n, reg_get(PLAIN));

    s_ctx.R9 = ~0ull;
    n = step(PLAIN, 0, "\x44\x8B\x48\x10", 4);      /* mov r9d, [rax+16] */
    CHECK(n == 4 && s_ctx.R9 == 0x12345678u,
          "mov r9d, [reg]: step %d, want 4; r9 %016llX", n, s_ctx.R9);
}

/* A compiler folds `x &= REG` into AND with a memory source. */
static void and_from_register(void)
{
    int n;

    reg_set(PLAIN, 0x80F0F0F0u);
    s_ctx.R14 = 0xFFFFFFFFF0FF0000ull;
    s_ctx.EFlags = F_CF | F_ZF | F_OF;
    n = step(PLAIN, 0, "\x44\x23\x34\x19", 4);      /* and r14d, [rcx+rbx] */
    CHECK(n == 4, "and r14d, [reg]: step %d, want 4", n);
    CHECK(s_ctx.R14 == 0x80F00000u, "and r14d, [reg]: r14 %016llX", s_ctx.R14);
    CHECK((s_ctx.EFlags & F_ALL) == F_SF,
          "and r14d, [reg], negative: flags %03lX", s_ctx.EFlags & F_ALL);
    CHECK(reg_get(PLAIN) == 0x80F0F0F0u,
          "and r14d, [reg] changed the register to %08X", reg_get(PLAIN));

    s_ctx.Rax = 0x0F0F0F0Fu;
    s_ctx.EFlags = F_CF | F_SF | F_OF;
    n = step(PLAIN, 0, "\x23\x01", 2);              /* and eax, [rcx] */
    CHECK(n == 2 && s_ctx.Rax == 0,
          "and eax, [reg]: step %d, want 2; rax %016llX", n, s_ctx.Rax);
    CHECK((s_ctx.EFlags & F_ALL) == F_ZF,
          "and eax, [reg], zero: flags %03lX", s_ctx.EFlags & F_ALL);
}

/* The immediate is two bytes under a 66 prefix, not four. */
static void mov_imm16(void)
{
    int n;

    reg_set(PLAIN, 0);
    n = step(PLAIN, 1, "\x66\xC7\x01\x34\x12", 5);  /* mov word [rcx], 1234h */
    CHECK(n == 5, "mov word [reg], 1234h: step %d, want 5", n);
    CHECK(reg_get(PLAIN) == 0x1234u,
          "mov word [reg], 1234h stored %08X", reg_get(PLAIN));
}

/* Without a REX prefix, byte registers 4-7 are AH, CH, DH and BH. */
static void high_byte_registers(void)
{
    reg_set(PLAIN, 0);
    s_ctx.Rax = 0x1234u;
    s_ctx.Rsp = 0x7799u;
    step(PLAIN, 1, "\x88\x21", 2);                  /* mov [rcx], ah */
    CHECK(reg_get(PLAIN) == 0x12u, "mov [reg], ah stored %08X", reg_get(PLAIN));

    reg_set(PLAIN, 0x56u);
    step(PLAIN, 0, "\x8A\x21", 2);                  /* mov ah, [rcx] */
    CHECK(s_ctx.Rax == 0x5634u && s_ctx.Rsp == 0x7799u,
          "mov ah, [reg]: rax %016llX, rsp %016llX", s_ctx.Rax, s_ctx.Rsp);
}

static void flags_of_cmp_and_or(void)
{
    reg_set(PLAIN, 1);
    s_ctx.Rax = 0x80000000u;
    s_ctx.EFlags = 0;
    step(PLAIN, 0, "\x3B\x01", 2);                  /* cmp eax, [rcx] */
    CHECK((s_ctx.EFlags & F_ALL) == F_OF,
          "cmp 80000000h, 1: flags %03lX", s_ctx.EFlags & F_ALL);

    s_ctx.EFlags = F_CF | F_ZF | F_OF;
    step(PLAIN, 1, "\x09\x01", 2);                  /* or [rcx], eax */
    CHECK(reg_get(PLAIN) == 0x80000001u,
          "or [reg], eax stored %08X", reg_get(PLAIN));
    CHECK((s_ctx.EFlags & F_ALL) == F_SF,
          "or [reg], eax: flags %03lX", s_ctx.EFlags & F_ALL);
}

/* STOP is a command: the model drops the pending banks and stores nothing. */
static void stop_reaches_the_model(void)
{
    int n;

    reg_set(NV_PVIDEO_BUFFER, NV_PVIDEO_BUFFER_0_USE | NV_PVIDEO_BUFFER_1_USE);
    n = step(NV_PVIDEO_STOP, 1, "\xC7\x01\x01\0\0\0", 6);  /* mov [rcx], 1 */
    CHECK(n == 6 && reg_get(NV_PVIDEO_BUFFER) == 0 &&
          reg_get(NV_PVIDEO_STOP) == 0,
          "STOP: step %d, want 6; BUFFER %08X, STOP %08X", n,
          reg_get(NV_PVIDEO_BUFFER), reg_get(NV_PVIDEO_STOP));
}

/* ADC is not decoded: declining it leaves the fault to name the opcode. */
static void unknown_opcode_is_declined(void)
{
    int n;

    reg_set(PLAIN, 5);
    s_ctx.Rax = 7;
    n = step(PLAIN, 0, "\x13\x01", 2);              /* adc eax, [rcx] */
    CHECK(n == -1, "adc eax, [reg] was handled: step %d", n);
    CHECK(s_ctx.Rax == 7 && reg_get(PLAIN) == 5,
          "a declined adc left rax %016llX, register %08X",
          s_ctx.Rax, reg_get(PLAIN));
}

int main(void)
{
    static uint8_t vram[0x10000], ramin[0x10000];

    if (!nv2a_init_standalone(vram, sizeof(vram), ramin, sizeof(ramin))) {
        fprintf(stderr, "no NV2A model\n");
        return 2;
    }
    mov_reads_and_writes();
    and_from_register();
    mov_imm16();
    high_byte_registers();
    flags_of_cmp_and_or();
    stop_reaches_the_model();
    unknown_opcode_is_declined();

    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("PASS: the NV2A hook decodes, serves and steps over register accesses.");
    return 0;
}
